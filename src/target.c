/* The debugged program: its threads, their registers and call stacks. */
#include <stdlib.h>

#include "haltscope.h"
#include <dbghelp.h>        /* needs windows.h first, from haltscope.h */

/* ---- threads ---------------------------------------------------------- */

Thread *find_thread(Debugger *dbg, DWORD id)
{
    for (size_t i = 0; i < dbg->thread_count; i++)
        if (dbg->threads[i].id == id)
            return &dbg->threads[i];
    return NULL;
}

void add_thread(Debugger *dbg, DWORD id, HANDLE handle)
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

void remove_thread(Debugger *dbg, DWORD id)
{
    Thread *thread = find_thread(dbg, id);
    if (thread)
        *thread = dbg->threads[--dbg->thread_count];
}

void suspend_other_threads(Debugger *dbg, DWORD keep)
{
    for (size_t i = 0; i < dbg->thread_count; i++) {
        Thread *thread = &dbg->threads[i];
        if (thread->id != keep && SuspendThread(thread->handle) != (DWORD)-1)
            thread->suspended = 1;
    }
}

void resume_threads(Debugger *dbg)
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

static int get_context(Debugger *dbg, DWORD thread_id, CONTEXT *context)
{
    Thread *thread = find_thread(dbg, thread_id);
    if (!thread)
        return 0;
    context->ContextFlags = CONTEXT_FULL;
    return GetThreadContext(thread->handle, context) != 0;
}

int registers_read(Debugger *dbg, DWORD thread_id, Registers *out)
{
    CONTEXT c = {0};
    if (!get_context(dbg, thread_id, &c))
        return 0;

    /* the order the CPU numbers them in */
    const DWORD64 general[16] = {
        c.Rax, c.Rcx, c.Rdx, c.Rbx, c.Rsp, c.Rbp, c.Rsi, c.Rdi,
        c.R8,  c.R9,  c.R10, c.R11, c.R12, c.R13, c.R14, c.R15,
    };
    for (int i = 0; i < 16; i++)
        out->general[i] = general[i];
    out->ip = c.Rip;
    out->flags = c.EFlags;
    return 1;
}

int registers_write(Debugger *dbg, DWORD thread_id, const Registers *in)
{
    CONTEXT c = {0};
    if (!get_context(dbg, thread_id, &c))
        return 0;

    DWORD64 *const general[16] = {
        &c.Rax, &c.Rcx, &c.Rdx, &c.Rbx, &c.Rsp, &c.Rbp, &c.Rsi, &c.Rdi,
        &c.R8,  &c.R9,  &c.R10, &c.R11, &c.R12, &c.R13, &c.R14, &c.R15,
    };
    for (int i = 0; i < 16; i++)
        *general[i] = in->general[i];
    c.Rip = in->ip;
    c.EFlags = (DWORD)in->flags;
    return SetThreadContext(find_thread(dbg, thread_id)->handle, &c) != 0;
}

void set_instruction_pointer(Debugger *dbg, DWORD thread_id, DWORD64 address)
{
    Registers registers;
    if (registers_read(dbg, thread_id, &registers)) {
        registers.ip = address;
        registers_write(dbg, thread_id, &registers);
    }
}

/* ---- call stack ------------------------------------------------------- */

/* The chain of callers, newest first: addresses[0] is where the thread is. */
int stack_addresses(Debugger *dbg, DWORD thread_id, DWORD64 *addresses, int max)
{
    CONTEXT context = {0};
    Thread *thread = find_thread(dbg, thread_id);
    int count = 0;

    if (!thread || !get_context(dbg, thread_id, &context))
        return 0;

    STACKFRAME64 frame = {0};
    frame.AddrPC.Offset = context.Rip;
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrFrame.Offset = context.Rbp;
    frame.AddrFrame.Mode = AddrModeFlat;
    frame.AddrStack.Offset = context.Rsp;
    frame.AddrStack.Mode = AddrModeFlat;

    while (count < max &&
           StackWalk64(IMAGE_FILE_MACHINE_AMD64, dbg->process, thread->handle,
                       &frame, &context, NULL, SymFunctionTableAccess64,
                       SymGetModuleBase64, NULL) &&
           frame.AddrPC.Offset != 0)
        addresses[count++] = frame.AddrPC.Offset;
    return count;
}
