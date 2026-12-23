/* The debug loop: start the program, wait for events, react to them. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "haltscope.h"

/*
 * Do what the user asked, with the thread they are looking at. The thread that
 * stopped may sit on a breakpoint it has already reported: if the command is
 * for another thread, that one is first stepped off it.
 */
static int resume(Debugger *dbg, DWORD stopped, Action action)
{
    DWORD chosen = dbg->current_thread;
    Registers registers;

    if (chosen != stopped && registers_read(dbg, stopped, &registers) &&
        breakpoint_at(dbg, registers.ip)) {
        dbg->has_pending = 1;
        dbg->pending_action = action;
        dbg->pending_thread = chosen;
        step_prepare(dbg, stopped, 0);
        return 1;
    }
    return plan_start(dbg, chosen, action);
}

/* The prompt. Ctrl+C does not pause a program that is already stopped. */
static Action prompt(Debugger *dbg)
{
    pause_allow(NULL);
    Action action = commands_prompt(dbg);
    pause_allow(dbg->process);
    return action;
}

/* Is this an answer that ends the session? */
static int session_over(Debugger *dbg, Action action)
{
    if (action != ACTION_QUIT && action != ACTION_DETACH && action != ACTION_RESTART)
        return 0;
    dbg->quit = 1;
    dbg->restart = action == ACTION_RESTART;
    /* a program we did not start is not ours to end */
    dbg->detach = action == ACTION_DETACH || dbg->attached;
    return 1;
}

/* Talk to the user, then do what they asked. */
static void stop_and_prompt(Debugger *dbg, DWORD thread_id)
{
    step_end(dbg);
    plan_cancel(dbg);
    dbg->has_pending = 0;
    dbg->waiting_thread = 0;
    dbg->current_thread = thread_id;
    watch_check_scopes(dbg);

    for (;;) {
        Action action = prompt(dbg);
        if (session_over(dbg, action) || resume(dbg, thread_id, action))
            return;
    }
}

/* A plan moved on. Stop here if it is complete. */
static void advance_plan(Debugger *dbg, DWORD thread_id, DWORD64 address)
{
    dbg->current_thread = thread_id;
    if (plan_advance(dbg, thread_id, address)) {
        print_location(dbg, address);
        stop_and_prompt(dbg, thread_id);
    }
}

/*
 * Let a thread get past a breakpoint that does not stop the program. Another
 * thread may be in the middle of a step: that one is set aside meanwhile. (Not
 * made to wait for it: its step may take as long as a system call does.)
 */
static void pass_breakpoint(Debugger *dbg, DWORD thread_id)
{
    if (dbg->stepping && thread_id != dbg->step_thread) {
        dbg->waiting_thread = dbg->step_thread;
        dbg->waiting_done = 0;
        step_end(dbg);
    }
    step_prepare(dbg, thread_id, 0);
}

/* The breakpoint is passed: back to the step that was set aside. */
static void resume_waiting_step(Debugger *dbg)
{
    DWORD thread_id = dbg->waiting_thread;
    Registers registers;

    dbg->waiting_thread = 0;
    if (!dbg->waiting_done)
        step_prepare(dbg, thread_id, 1);
    else if (registers_read(dbg, thread_id, &registers))
        advance_plan(dbg, thread_id, registers.ip);
}

/* The other thread is off its breakpoint: now the command that was waiting. */
static void start_pending(Debugger *dbg)
{
    DWORD chosen = dbg->pending_thread;

    dbg->has_pending = 0;
    dbg->current_thread = chosen;
    if (!plan_start(dbg, chosen, dbg->pending_action))
        stop_and_prompt(dbg, chosen);
}

/* ---- exceptions ------------------------------------------------------- */

static const char *exception_name(DWORD code)
{
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:        return "access violation";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:   return "array bounds exceeded";
    case EXCEPTION_DATATYPE_MISALIGNMENT:   return "misaligned data";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:      return "float divide by zero";
    case EXCEPTION_ILLEGAL_INSTRUCTION:     return "illegal instruction";
    case EXCEPTION_IN_PAGE_ERROR:           return "in-page error";
    case EXCEPTION_INT_DIVIDE_BY_ZERO:      return "integer divide by zero";
    case EXCEPTION_INT_OVERFLOW:            return "integer overflow";
    case EXCEPTION_PRIV_INSTRUCTION:        return "privileged instruction";
    case EXCEPTION_STACK_OVERFLOW:          return "stack overflow";
    case 0xC0000374:                        return "heap corruption";
    case 0xC0000409:                        return "fail-fast (abort or security check)";
    case 0xE06D7363:                        return "C++ exception";
    case 0x20474343:                        return "C++ exception (gcc)";
    default:                                return "exception";
    }
}

/* Faults raised by the CPU, worth a line even if the program survives them. */
static int is_fault(DWORD code)
{
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_DATATYPE_MISALIGNMENT:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_STACK_OVERFLOW:
        return 1;
    default:
        return 0;
    }
}

static void report_crash(Debugger *dbg, const EXCEPTION_RECORD *record)
{
    DWORD code = record->ExceptionCode;

    say("\n*** crash: %s (0x%08lX)", exception_name(code), code);
    if (code == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
        ULONG_PTR kind = record->ExceptionInformation[0];
        say(", %s address 0x%llx",
               kind == 1 ? "writing" : kind == 8 ? "running code at" : "reading",
               (unsigned long long)record->ExceptionInformation[1]);
    }

    say("\n    at ");
    print_location(dbg, (DWORD64)(uintptr_t)record->ExceptionAddress);
    say("\n");
    print_registers(dbg);
    say("\ncall stack:\n");
    print_stack(dbg);
}

/* The int3 of the thread Windows makes for attaching and for pausing. */
static void on_breakin(Debugger *dbg)
{
    Registers registers;
    const char *why;

    if (!dbg->started) {
        dbg->started = 1;
        why = "attached";
    } else if (pause_was_requested()) {
        why = "paused";
    } else {
        return;             /* too late: we have stopped since it was asked */
    }
    if (!dbg->thread_count)
        return;

    /* show the oldest thread, which is normally the main one */
    DWORD shown = dbg->threads[0].id;
    dbg->current_thread = shown;
    say("%s in thread %d: ", why, dbg->threads[0].number);
    if (registers_read(dbg, shown, &registers))
        print_location(dbg, registers.ip);
    else
        say("\n");
    stop_and_prompt(dbg, shown);
}

static void on_breakpoint(Debugger *dbg, DWORD thread_id, DWORD64 address)
{
    if (thread_id == dbg->breakin_thread) {
        on_breakin(dbg);
        return;
    }

    Breakpoint *bp = breakpoint_at(dbg, address);

    if (bp) {
        /* the int3 already ran: back up so the real instruction runs next */
        set_instruction_pointer(dbg, thread_id, address);
        /*
         * Another thread arrived while a breakpoint was out for a step: it
         * will hit this one again when it runs.
         */
        if (dbg->lifted && thread_id != dbg->step_thread)
            return;
        if (address == dbg->entry)
            watch_reapply(dbg);     /* the loader is done with the registers */
        if (bp->state == BP_ENTRY) {
            breakpoint_remove_entry(dbg);
            return;
        }
        if (bp->state == BP_TEMPORARY) {
            if (plan_is_back(dbg, thread_id)) {
                breakpoint_remove_temporary(dbg);
                advance_plan(dbg, thread_id, address);
            } else {                /* another thread, or a deeper call */
                pass_breakpoint(dbg, thread_id);
            }
            return;
        }
        if (bp->rule) {
            if (dbg->plan.kind != PLAN_NONE && address == dbg->plan.run_to &&
                plan_is_back(dbg, thread_id)) {
                advance_plan(dbg, thread_id, address);      /* it asks the rule */
                return;
            }
            if (!rule_check(dbg, thread_id, (int)(bp - dbg->breakpoints) + 1, bp->rule)) {
                pass_breakpoint(dbg, thread_id);            /* and on it goes */
                return;
            }
        }
        dbg->current_thread = thread_id;
        print_hit(dbg, thread_id, bp);
        print_location(dbg, address);
        stop_and_prompt(dbg, thread_id);
    } else if (!dbg->started) {
        /* Windows raises one breakpoint by itself before the program runs */
        dbg->started = 1;
        breakpoint_add_entry(dbg);
        commands_resolve_pending(dbg, thread_id, 1);
        if (dbg->stop_at_start) {
            say("paused before the program starts: "
                   "set breakpoints, then type c (h for help)\n");
            stop_and_prompt(dbg, thread_id);
        } else {
            pause_allow(dbg->process);      /* from here on Ctrl+C can pause it */
        }
    } else if (breakpoint_is_gone(dbg, address)) {
        /* a thread reporting an int3 that we removed a moment ago */
        set_instruction_pointer(dbg, thread_id, address);
    } else {
        dbg->current_thread = thread_id;
        say("the program ran its own int3 at ");
        print_location(dbg, address);
        stop_and_prompt(dbg, thread_id);
    }
}

static DWORD on_exception(Debugger *dbg, const DEBUG_EVENT *event)
{
    const EXCEPTION_RECORD *record = &event->u.Exception.ExceptionRecord;
    DWORD64 address = (DWORD64)(uintptr_t)record->ExceptionAddress;
    DWORD thread_id = event->dwThreadId;
    char where[512];

    DWORD code = record->ExceptionCode;
    if (code == EXCEPTION_SINGLE_STEP || code == WOW64_SINGLE_STEP) {
        /* one step is done, a watched value was written, or both */
        int stepped = dbg->stepping && thread_id == dbg->step_thread;
        int report = stepped && dbg->report_step;

        if (stepped)
            step_end(dbg);
        if (watch_fired(dbg, thread_id)) {
            dbg->current_thread = thread_id;
            print_location(dbg, address);
            stop_and_prompt(dbg, thread_id);
        } else if (stepped) {
            if (dbg->has_pending)
                start_pending(dbg);
            else if (report)
                advance_plan(dbg, thread_id, address);
            else if (dbg->waiting_thread)
                resume_waiting_step(dbg);
        } else if (dbg->waiting_thread && thread_id == dbg->waiting_thread) {
            dbg->waiting_done = 1;      /* it had stepped before we set it aside */
        }
        return DBG_CONTINUE;
    }

    if (code == EXCEPTION_BREAKPOINT || code == WOW64_BREAKPOINT) {
        /*
         * A 32-bit program starts with a 64-bit breakpoint, before its own
         * DLLs are loaded. The one of its own side comes later: wait for it.
         */
        if (code == EXCEPTION_BREAKPOINT && dbg->bits == 32 && !dbg->started &&
            thread_id != dbg->breakin_thread)
            return DBG_CONTINUE;
        on_breakpoint(dbg, thread_id, address);
        return DBG_CONTINUE;
    }

    /* Ctrl+C is for haltscope, which pauses: the program does not see it */
    if (code == DBG_CONTROL_C || code == DBG_CONTROL_BREAK)
        return DBG_CONTINUE;

    /* the instruction we were stepping raised something */
    int step_failed = dbg->stepping && thread_id == dbg->step_thread && dbg->report_step;
    if (dbg->stepping && thread_id == dbg->step_thread) {
        step_end(dbg);
        if (dbg->has_pending)
            start_pending(dbg);
        else if (dbg->waiting_thread)
            resume_waiting_step(dbg);
    }

    if (event->u.Exception.dwFirstChance) {
        /* the program may handle this itself, so hand it over */
        if (is_fault(record->ExceptionCode)) {
            symbols_describe(dbg->process, address, where, sizeof where);
            say("first-chance %s at %s (passed to the program)\n",
                   exception_name(record->ExceptionCode), where);
        }
        if (step_failed) {
            plan_cancel(dbg);
            say("the step is over: the program handles the exception and runs on\n");
        }
        return DBG_EXCEPTION_NOT_HANDLED;
    }

    /* second chance: nothing handled it and the program is about to die */
    step_end(dbg);
    plan_cancel(dbg);
    dbg->current_thread = thread_id;
    dbg->crashed = 1;
    report_crash(dbg, record);
    session_over(dbg, prompt(dbg));
    return DBG_EXCEPTION_NOT_HANDLED;
}

/* ---- other events ----------------------------------------------------- */

static void on_process_start(Debugger *dbg, const DEBUG_EVENT *event)
{
    const CREATE_PROCESS_DEBUG_INFO *info = &event->u.CreateProcessInfo;
    BOOL is_32_bit = FALSE;

    dbg->process = info->hProcess;
    dbg->entry = (DWORD64)(uintptr_t)info->lpStartAddress;
    add_thread(dbg, event->dwThreadId, info->hThread);
    DuplicateHandle(GetCurrentProcess(), dbg->process, GetCurrentProcess(),
                    &dbg->keep_process, 0, FALSE, DUPLICATE_SAME_ACCESS);

    dbg->bits = IsWow64Process(dbg->process, &is_32_bit) && is_32_bit ? 32 : 64;
    symbols_init(dbg->process, dbg->bits);
    symbols_add_module(dbg->process, info->hFile,
                       (DWORD64)(uintptr_t)info->lpBaseOfImage, 1);
    if (info->hFile)
        CloseHandle(info->hFile);
}

static void on_thread_exit(Debugger *dbg, DWORD thread_id)
{
    int stepping = dbg->stepping && thread_id == dbg->step_thread;

    if (stepping)
        step_end(dbg);
    if (dbg->plan.kind != PLAN_NONE && thread_id == dbg->plan.thread)
        plan_cancel(dbg);
    if (thread_id == dbg->waiting_thread)
        dbg->waiting_thread = 0;
    if (thread_id == dbg->breakin_thread)
        dbg->breakin_thread = 0;    /* Windows gives ids out again */
    remove_thread(dbg, thread_id);
    if (stepping && dbg->waiting_thread)
        resume_waiting_step(dbg);
}

static void on_debug_string(Debugger *dbg, const OUTPUT_DEBUG_STRING_INFO *info)
{
    char text[1024] = {0};
    size_t length = info->nDebugStringLength;

    if (info->fUnicode)
        return;
    if (length >= sizeof text)
        length = sizeof text - 1;
    if (ReadProcessMemory(dbg->process, info->lpDebugStringData, text, length, NULL)) {
        size_t end = strlen(text);
        say("debug output: %s%s", text, end && text[end - 1] == '\n' ? "" : "\n");
    }
}

/* ---- the loop --------------------------------------------------------- */

static int report_exit(DWORD code)
{
    if (code > 0xFFFF)                  /* an exception code */
        say("program exited with code 0x%08lX\n", code);
    else
        say("program exited with code %lu\n", code);
    return (int)code;
}

/* Follow the program until it ends or the user is done with it. */
static int debug_loop(Debugger *dbg)
{
    DEBUG_EVENT event;
    DWORD status = DBG_CONTINUE;
    int result = 0, exited = 0;

    while (!exited && !dbg->quit) {
        if (!WaitForDebugEvent(&event, INFINITE)) {
            say_error("haltscope: lost the program (error %lu)\n", GetLastError());
            dbg->failed = 1;
            break;
        }
        status = DBG_CONTINUE;

        switch (event.dwDebugEventCode) {
        case CREATE_PROCESS_DEBUG_EVENT:
            on_process_start(dbg, &event);
            break;
        case CREATE_THREAD_DEBUG_EVENT:
            if (pause_is_breakin(
                    (DWORD64)(uintptr_t)event.u.CreateThread.lpStartAddress))
                dbg->breakin_thread = event.dwThreadId;
            else {
                add_thread(dbg, event.dwThreadId, event.u.CreateThread.hThread);
                watch_new_thread(dbg, event.dwThreadId);
            }
            break;
        case EXIT_THREAD_DEBUG_EVENT:
            on_thread_exit(dbg, event.dwThreadId);
            break;
        case LOAD_DLL_DEBUG_EVENT:
            symbols_add_module(dbg->process, event.u.LoadDll.hFile,
                               (DWORD64)(uintptr_t)event.u.LoadDll.lpBaseOfDll, 0);
            if (event.u.LoadDll.hFile)
                CloseHandle(event.u.LoadDll.hFile);
            if (dbg->started)
                commands_resolve_pending(dbg, event.dwThreadId, 0);
            break;
        case UNLOAD_DLL_DEBUG_EVENT: {
            DWORD64 base = (DWORD64)(uintptr_t)event.u.UnloadDll.lpBaseOfDll;
            breakpoint_forget(dbg, base, symbols_module_size(dbg->process, base));
            symbols_remove_module(dbg->process, base);
            break;
        }
        case OUTPUT_DEBUG_STRING_EVENT:
            on_debug_string(dbg, &event.u.DebugString);
            break;
        case EXCEPTION_DEBUG_EVENT:
            status = on_exception(dbg, &event);
            break;
        case EXIT_PROCESS_DEBUG_EVENT:
            result = report_exit(event.u.ExitProcess.dwExitCode);
            exited = 1;
            break;
        }

        /* when the user is done, the event stays pending for the code below */
        if (!dbg->quit)
            ContinueDebugEvent(event.dwProcessId, event.dwThreadId, status);
    }

    pause_allow(NULL);
    if (dbg->process) {
        if (dbg->quit && dbg->detach) {
            session_detach(dbg, &event, status);
            if (!dbg->failed)
                say("detached: the program runs on\n");
        } else if (dbg->quit) {
            session_kill(dbg, &event);
        }
        symbols_close(dbg->process);
    }
    if (dbg->keep_process) {
        if (!dbg->detach)
            WaitForSingleObject(dbg->keep_process, 5000);
        CloseHandle(dbg->keep_process);
    }
    free(dbg->threads);
    return dbg->failed ? 1 : result;
}

/* The message Windows has for an error code. */
static const char *error_text(DWORD error)
{
    static char reason[256];
    reason[0] = '\0';
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   NULL, error, 0, reason, sizeof reason, NULL);
    reason[strcspn(reason, "\r\n")] = '\0';
    return reason;
}

int debugger_run(const char *program, char *command_line, int stop_at_start)
{
    Debugger dbg = { .stop_at_start = stop_at_start };
    STARTUPINFOA startup = { .cb = sizeof startup };
    PROCESS_INFORMATION started;

    pause_setup();
    for (;;) {
        if (!CreateProcessA(program, command_line, NULL, NULL, TRUE,
                            DEBUG_ONLY_THIS_PROCESS, NULL, NULL, &startup, &started)) {
            DWORD error = GetLastError();
            say_error("haltscope: cannot start %s: %s (error %lu)\n",
                    command_line, error_text(error), error);
            return 1;
        }
        /* the debug events hand us their own process and thread handles */
        CloseHandle(started.hThread);
        CloseHandle(started.hProcess);
        int result = debug_loop(&dbg);
        if (!dbg.restart)
            return result;

        /* only the breakpoints go on to the next run */
        say("starting the program again\n");
        breakpoint_restart(&dbg);
        Debugger next = { .stop_at_start = stop_at_start };
        memcpy(next.breakpoints, dbg.breakpoints, sizeof next.breakpoints);
        dbg = next;
    }
}

int debugger_attach(DWORD process_id)
{
    Debugger dbg = { .stop_at_start = 1, .attached = 1 };

    pause_setup();
    if (!DebugActiveProcess(process_id)) {
        DWORD error = GetLastError();
        say_error("haltscope: cannot attach to process %lu: %s (error %lu)\n",
                process_id, error_text(error), error);
        return 1;
    }
    DebugSetProcessKillOnExit(FALSE);       /* it must survive us */
    return debug_loop(&dbg);
}
