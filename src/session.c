/*
 * Around the debug loop: Ctrl+C to pause the program, and the two ways of
 * ending a session while it is alive (let it go, or end it).
 */
#include <stdint.h>

#include "haltscope.h"

#define MAX_QUEUED_EVENTS 1000

static HANDLE volatile running;     /* the program, while it may be paused */
static volatile LONG requested;     /* a pause is on its way */
static volatile LONG pressed;       /* Ctrl+C, not yet seen by the prompt */

/* Windows runs this on a new thread when Ctrl+C or Ctrl+Break is pressed. */
static BOOL WINAPI on_console_key(DWORD type)
{
    if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT)
        return FALSE;               /* closing the window still ends us */
    InterlockedExchange(&pressed, 1);
    pause_now();
    return TRUE;
}

/* A new thread in the program runs an int3, which stops it. */
void pause_now(void)
{
    HANDLE process = running;
    if (process && !InterlockedExchange(&requested, 1))
        DebugBreakProcess(process);
}

void pause_setup(void)
{
    /* whoever started us may have switched Ctrl+C off, which we would inherit */
    SetConsoleCtrlHandler(NULL, FALSE);
    SetConsoleCtrlHandler(on_console_key, TRUE);
}

/* The process while it runs; NULL while it is stopped at the prompt. */
void pause_allow(HANDLE process)
{
    running = process;
    InterlockedExchange(&requested, 0);
    if (!process)
        InterlockedExchange(&pressed, 0);
}

int pause_was_requested(void)
{
    return InterlockedExchange(&requested, 0) != 0;
}

int pause_key_pressed(void)
{
    return InterlockedExchange(&pressed, 0) != 0;
}

/* ntdll sits at the same address in every process until the next reboot. */
static DWORD64 in_ntdll(const char *name)
{
    return (DWORD64)(uintptr_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), name);
}

/* Is this the start of a thread made to pause or to attach to the program? */
int pause_is_breakin(DWORD64 thread_start)
{
    return thread_start && thread_start == in_ntdll("DbgUiRemoteBreakin");
}

/* ---- letting the program go ------------------------------------------- */

/*
 * Events may be queued behind the current one, such as a thread that has
 * already run an int3 we just removed. Left alone they would crash the program
 * once we are gone, so deal with them first.
 */
static void drain_events(Debugger *dbg, DEBUG_EVENT *event, DWORD status)
{
    DWORD process_id = event->dwProcessId;
    int budget = MAX_QUEUED_EVENTS;     /* a program may never stop sending */

    while (ContinueDebugEvent(process_id, event->dwThreadId, status) &&
           budget-- > 0 && WaitForDebugEvent(event, 100)) {
        status = DBG_CONTINUE;
        if (event->dwDebugEventCode == CREATE_THREAD_DEBUG_EVENT) {
            add_thread(dbg, event->dwThreadId, event->u.CreateThread.hThread);
        } else if (event->dwDebugEventCode == LOAD_DLL_DEBUG_EVENT) {
            if (event->u.LoadDll.hFile)
                CloseHandle(event->u.LoadDll.hFile);
        } else if (event->dwDebugEventCode == EXCEPTION_DEBUG_EVENT) {
            const EXCEPTION_RECORD *record = &event->u.Exception.ExceptionRecord;
            DWORD64 address = (DWORD64)(uintptr_t)record->ExceptionAddress;
            DWORD code = record->ExceptionCode;

            if (code == EXCEPTION_BREAKPOINT || code == WOW64_BREAKPOINT) {
                if (breakpoint_is_gone(dbg, address))
                    set_instruction_pointer(dbg, event->dwThreadId, address);
                else if (address != in_ntdll("DbgBreakPoint"))
                    status = DBG_EXCEPTION_NOT_HANDLED;     /* the program's own */
            } else if (code != EXCEPTION_SINGLE_STEP && code != WOW64_SINGLE_STEP &&
                       code != DBG_CONTROL_C && code != DBG_CONTROL_BREAK) {
                status = DBG_EXCEPTION_NOT_HANDLED;
            }
        }
    }
}

/* Stop debugging and leave the program running, as if we had never been. */
void session_detach(Debugger *dbg, DEBUG_EVENT *event, DWORD status)
{
    DWORD process_id = event->dwProcessId;

    step_end(dbg);
    plan_cancel(dbg);
    breakpoint_remove_all(dbg);
    drain_events(dbg, event, status);
    DebugActiveProcessStop(process_id);
}

/*
 * End the program while an event is still pending. We wait until it is gone:
 * its .exe stays locked for a moment otherwise, and a rebuild would fail.
 */
void session_kill(Debugger *dbg, DEBUG_EVENT *event)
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
