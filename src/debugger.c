/* The debug loop: start the program, wait for events, react to them. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "haltscope.h"

#define TRAP_FLAG 0x100    /* CPU flag: raise an exception after one instruction */

/* ---- threads ---------------------------------------------------------- */

Thread *find_thread(Debugger *dbg, DWORD id)
{
    for (size_t i = 0; i < dbg->thread_count; i++)
        if (dbg->threads[i].id == id)
            return &dbg->threads[i];
    return NULL;
}

static void add_thread(Debugger *dbg, DWORD id, HANDLE handle)
{
    if (dbg->thread_count == dbg->thread_capacity) {
        size_t capacity = dbg->thread_capacity ? dbg->thread_capacity * 2 : 16;
        Thread *threads = realloc(dbg->threads, capacity * sizeof *threads);
        if (!threads)
            return;
        dbg->threads = threads;
        dbg->thread_capacity = capacity;
    }
    dbg->threads[dbg->thread_count++] = (Thread){ .id = id, .handle = handle };
}

static void remove_thread(Debugger *dbg, DWORD id)
{
    Thread *thread = find_thread(dbg, id);
    if (thread)
        *thread = dbg->threads[--dbg->thread_count];
}

static void suspend_other_threads(Debugger *dbg, DWORD keep)
{
    for (size_t i = 0; i < dbg->thread_count; i++) {
        Thread *thread = &dbg->threads[i];
        if (thread->id != keep && SuspendThread(thread->handle) != (DWORD)-1)
            thread->suspended = 1;
    }
}

static void resume_threads(Debugger *dbg)
{
    for (size_t i = 0; i < dbg->thread_count; i++) {
        Thread *thread = &dbg->threads[i];
        if (thread->suspended) {
            ResumeThread(thread->handle);
            thread->suspended = 0;
        }
    }
}

/* ---- registers -------------------------------------------------------- */

int read_context(Debugger *dbg, DWORD thread_id, CONTEXT *context)
{
    Thread *thread = find_thread(dbg, thread_id);
    if (!thread)
        return 0;
    context->ContextFlags = CONTEXT_FULL;
    return GetThreadContext(thread->handle, context) != 0;
}

static void write_context(Debugger *dbg, DWORD thread_id, const CONTEXT *context)
{
    Thread *thread = find_thread(dbg, thread_id);
    if (thread)
        SetThreadContext(thread->handle, context);
}

static void set_instruction_pointer(Debugger *dbg, DWORD thread_id, DWORD64 address)
{
    CONTEXT context = {0};
    if (read_context(dbg, thread_id, &context)) {
        context.Rip = address;
        write_context(dbg, thread_id, &context);
    }
}

/* ---- stepping --------------------------------------------------------- */

/*
 * Get the stopped thread ready to run again. If it sits on a breakpoint, the
 * int3 must come out for exactly one instruction and then go back in.
 */
static void prepare_resume(Debugger *dbg, DWORD thread_id, int single)
{
    CONTEXT context = {0};
    if (!read_context(dbg, thread_id, &context))
        return;

    Breakpoint *bp = breakpoint_at(dbg, context.Rip);
    if (!bp && !single)
        return;

    if (bp) {
        breakpoint_lift(dbg, bp);
        suspend_other_threads(dbg, thread_id);  /* so none slips past the gap */
        dbg->lifted = bp;
    }
    context.EFlags |= TRAP_FLAG;
    write_context(dbg, thread_id, &context);
    dbg->stepping = 1;
    dbg->step_thread = thread_id;
    dbg->stop_after_step = single;
}

static void end_step(Debugger *dbg)
{
    if (!dbg->stepping)
        return;

    if (dbg->lifted) {
        breakpoint_plant(dbg, dbg->lifted);
        resume_threads(dbg);
        dbg->lifted = NULL;
    }

    CONTEXT context = {0};
    if (read_context(dbg, dbg->step_thread, &context) && (context.EFlags & TRAP_FLAG)) {
        context.EFlags &= ~TRAP_FLAG;
        write_context(dbg, dbg->step_thread, &context);
    }
    dbg->stepping = 0;
}

/* Talk to the user, then do what they asked. */
static void stop_and_prompt(Debugger *dbg, DWORD thread_id)
{
    end_step(dbg);
    dbg->current_thread = thread_id;

    Action action = commands_prompt(dbg);
    if (action == ACTION_QUIT)
        dbg->quit = 1;
    else
        prepare_resume(dbg, thread_id, action == ACTION_STEP);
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

    printf("\n*** crash: %s (0x%08lX)", exception_name(code), code);
    if (code == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
        ULONG_PTR kind = record->ExceptionInformation[0];
        printf(", %s address 0x%llx",
               kind == 1 ? "writing" : kind == 8 ? "running code at" : "reading",
               (unsigned long long)record->ExceptionInformation[1]);
    }

    printf("\n    at ");
    print_location(dbg, (DWORD64)(uintptr_t)record->ExceptionAddress);
    printf("\n");
    print_registers(dbg);
    printf("\ncall stack:\n");
    print_stack(dbg);
}

static void on_breakpoint(Debugger *dbg, DWORD thread_id, DWORD64 address)
{
    Breakpoint *bp = breakpoint_at(dbg, address);

    if (bp) {
        /* the int3 already ran: back up so the real instruction runs next */
        set_instruction_pointer(dbg, thread_id, address);
        /*
         * Another thread arrived while this breakpoint handling was half done
         * (one breakpoint is out, one thread is stepping): it will hit again.
         */
        if (dbg->lifted && thread_id != dbg->step_thread)
            return;
        dbg->current_thread = thread_id;
        printf("breakpoint %d hit: ", (int)(bp - dbg->breakpoints) + 1);
        print_location(dbg, address);
        stop_and_prompt(dbg, thread_id);
    } else if (!dbg->started) {
        /* Windows raises one breakpoint by itself before the program runs */
        dbg->started = 1;
        if (dbg->stop_at_start) {
            printf("paused before the program starts: "
                   "set breakpoints, then type c (h for help)\n");
            stop_and_prompt(dbg, thread_id);
        }
    } else if (breakpoint_was_deleted(dbg, address)) {
        set_instruction_pointer(dbg, thread_id, address);
    } else {
        dbg->current_thread = thread_id;
        printf("the program ran its own int3 at ");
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

    if (record->ExceptionCode == EXCEPTION_SINGLE_STEP) {
        if (dbg->stepping && thread_id == dbg->step_thread) {
            int stop = dbg->stop_after_step;
            end_step(dbg);
            if (stop) {
                dbg->current_thread = thread_id;
                print_location(dbg, address);
                stop_and_prompt(dbg, thread_id);
            }
        }
        return DBG_CONTINUE;
    }

    if (record->ExceptionCode == EXCEPTION_BREAKPOINT) {
        on_breakpoint(dbg, thread_id, address);
        return DBG_CONTINUE;
    }

    if (event->u.Exception.dwFirstChance) {
        /* the program may handle this itself, so hand it over */
        if (dbg->stepping && thread_id == dbg->step_thread)
            end_step(dbg);
        if (is_fault(record->ExceptionCode)) {
            symbols_describe(dbg->process, address, where, sizeof where);
            printf("first-chance %s at %s (passed to the program)\n",
                   exception_name(record->ExceptionCode), where);
        }
        return DBG_EXCEPTION_NOT_HANDLED;
    }

    /* second chance: nothing handled it and the program is about to die */
    end_step(dbg);
    dbg->current_thread = thread_id;
    dbg->crashed = 1;
    report_crash(dbg, record);
    if (commands_prompt(dbg) == ACTION_QUIT)
        dbg->quit = 1;
    return DBG_EXCEPTION_NOT_HANDLED;
}

/* ---- other events ----------------------------------------------------- */

static void on_process_start(Debugger *dbg, const DEBUG_EVENT *event)
{
    const CREATE_PROCESS_DEBUG_INFO *info = &event->u.CreateProcessInfo;
    BOOL is_32_bit = FALSE;

    dbg->process = info->hProcess;
    add_thread(dbg, event->dwThreadId, info->hThread);

    if (IsWow64Process(dbg->process, &is_32_bit) && is_32_bit) {
        fprintf(stderr, "haltscope: this is a 32-bit program; "
                        "only 64-bit programs are supported\n");
        dbg->quit = dbg->failed = 1;
    } else {
        symbols_init(dbg->process);
        symbols_add_module(dbg->process, info->hFile,
                           (DWORD64)(uintptr_t)info->lpBaseOfImage, 1);
    }
    if (info->hFile)
        CloseHandle(info->hFile);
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
        printf("debug output: %s%s", text, end && text[end - 1] == '\n' ? "" : "\n");
    }
}

/* ---- the loop --------------------------------------------------------- */

/*
 * End the program while an event is still pending. We wait until it is gone:
 * its .exe stays locked for a moment otherwise, and a rebuild would fail.
 */
static void kill_program(Debugger *dbg, DEBUG_EVENT *event)
{
    TerminateProcess(dbg->process, 1);
    while (ContinueDebugEvent(event->dwProcessId, event->dwThreadId, DBG_CONTINUE) &&
           WaitForDebugEvent(event, 5000)) {
        if (event->dwDebugEventCode == LOAD_DLL_DEBUG_EVENT && event->u.LoadDll.hFile)
            CloseHandle(event->u.LoadDll.hFile);
        if (event->dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT) {
            ContinueDebugEvent(event->dwProcessId, event->dwThreadId, DBG_CONTINUE);
            break;
        }
    }
}

static void release_program(HANDLE process)
{
    WaitForSingleObject(process, 5000);
    CloseHandle(process);
}

static void report_start_error(const char *command_line, DWORD error)
{
    char reason[256] = "";
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   NULL, error, 0, reason, sizeof reason, NULL);
    reason[strcspn(reason, "\r\n")] = '\0';
    fprintf(stderr, "haltscope: cannot start %s: %s (error %lu)\n",
            command_line, reason, error);
}

int debugger_run(const char *program, char *command_line, int stop_at_start)
{
    Debugger dbg = { .stop_at_start = stop_at_start };
    STARTUPINFOA startup = { .cb = sizeof startup };
    PROCESS_INFORMATION started;
    DEBUG_EVENT event;
    int result = 0;

    if (!CreateProcessA(program, command_line, NULL, NULL, TRUE,
                        DEBUG_ONLY_THIS_PROCESS, NULL, NULL, &startup, &started)) {
        report_start_error(command_line, GetLastError());
        return 1;
    }
    /* the debug events hand us their own process and thread handles */
    CloseHandle(started.hThread);

    while (!dbg.quit) {
        DWORD status = DBG_CONTINUE;

        if (!WaitForDebugEvent(&event, INFINITE)) {
            fprintf(stderr, "haltscope: lost the program (error %lu)\n", GetLastError());
            dbg.failed = 1;
            break;
        }

        switch (event.dwDebugEventCode) {
        case CREATE_PROCESS_DEBUG_EVENT:
            on_process_start(&dbg, &event);
            break;
        case CREATE_THREAD_DEBUG_EVENT:
            add_thread(&dbg, event.dwThreadId, event.u.CreateThread.hThread);
            break;
        case EXIT_THREAD_DEBUG_EVENT:
            if (dbg.stepping && event.dwThreadId == dbg.step_thread)
                end_step(&dbg);
            remove_thread(&dbg, event.dwThreadId);
            break;
        case LOAD_DLL_DEBUG_EVENT:
            symbols_add_module(dbg.process, event.u.LoadDll.hFile,
                               (DWORD64)(uintptr_t)event.u.LoadDll.lpBaseOfDll, 0);
            if (event.u.LoadDll.hFile)
                CloseHandle(event.u.LoadDll.hFile);
            break;
        case UNLOAD_DLL_DEBUG_EVENT:
            symbols_remove_module(dbg.process,
                                  (DWORD64)(uintptr_t)event.u.UnloadDll.lpBaseOfDll);
            break;
        case OUTPUT_DEBUG_STRING_EVENT:
            on_debug_string(&dbg, &event.u.DebugString);
            break;
        case EXCEPTION_DEBUG_EVENT:
            status = on_exception(&dbg, &event);
            break;
        case EXIT_PROCESS_DEBUG_EVENT:
            result = (int)event.u.ExitProcess.dwExitCode;
            if (event.u.ExitProcess.dwExitCode > 0xFFFF)     /* an exception code */
                printf("program exited with code 0x%08lX\n", event.u.ExitProcess.dwExitCode);
            else
                printf("program exited with code %d\n", result);
            symbols_close(dbg.process);
            ContinueDebugEvent(event.dwProcessId, event.dwThreadId, DBG_CONTINUE);
            release_program(started.hProcess);
            free(dbg.threads);
            return result;
        }

        if (!dbg.quit)
            ContinueDebugEvent(event.dwProcessId, event.dwThreadId, status);
    }

    /* the user quit, or we cannot debug this program: end it */
    if (dbg.process)
        symbols_close(dbg.process);
    if (dbg.quit && dbg.process)
        kill_program(&dbg, &event);
    release_program(started.hProcess);
    free(dbg.threads);
    return dbg.failed;
}
