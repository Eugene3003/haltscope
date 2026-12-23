/* The debugged program: its threads, registers, memory and call stacks. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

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
    Thread *thread = &dbg->threads[dbg->thread_count++];
    *thread = (Thread){ .id = id, .handle = handle, .number = ++dbg->threads_seen };

    /* born while a breakpoint is out for a step: hold it like the others */
    if (dbg->lifted && SuspendThread(handle) != (DWORD)-1)
        thread->suspended = 1;
}

void remove_thread(Debugger *dbg, DWORD id)
{
    Thread *thread = find_thread(dbg, id);
    if (thread) {
        size_t after = dbg->thread_count - (size_t)(thread - dbg->threads) - 1;
        memmove(thread, thread + 1, after * sizeof *thread);   /* keep the order */
        dbg->thread_count--;
    }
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

/* A 32-bit program on 64-bit Windows has its registers behind other calls. */
static int get_context32(const Thread *thread, WOW64_CONTEXT *context)
{
    context->ContextFlags = WOW64_CONTEXT_FULL;
    return Wow64GetThreadContext(thread->handle, context) != 0;
}

static int get_context(const Thread *thread, CONTEXT *context)
{
    context->ContextFlags = CONTEXT_FULL;
    return GetThreadContext(thread->handle, context) != 0;
}

int registers_read(Debugger *dbg, DWORD thread_id, Registers *out)
{
    const Thread *thread = find_thread(dbg, thread_id);
    if (!thread)
        return 0;

    if (dbg->bits == 32) {
        WOW64_CONTEXT c = {0};
        if (!get_context32(thread, &c))
            return 0;
        const DWORD general[8] = {
            c.Eax, c.Ecx, c.Edx, c.Ebx, c.Esp, c.Ebp, c.Esi, c.Edi,
        };
        *out = (Registers){ .ip = c.Eip, .flags = c.EFlags };
        for (int i = 0; i < 8; i++)
            out->general[i] = general[i];
        return 1;
    }

    CONTEXT c = {0};
    if (!get_context(thread, &c))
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
    const Thread *thread = find_thread(dbg, thread_id);
    if (!thread)
        return 0;

    if (dbg->bits == 32) {
        WOW64_CONTEXT c = {0};
        if (!get_context32(thread, &c))
            return 0;
        DWORD *const general[8] = {
            &c.Eax, &c.Ecx, &c.Edx, &c.Ebx, &c.Esp, &c.Ebp, &c.Esi, &c.Edi,
        };
        for (int i = 0; i < 8; i++)
            *general[i] = (DWORD)in->general[i];
        c.Eip = (DWORD)in->ip;
        c.EFlags = (DWORD)in->flags;
        return Wow64SetThreadContext(thread->handle, &c) != 0;
    }

    CONTEXT c = {0};
    if (!get_context(thread, &c))
        return 0;

    DWORD64 *const general[16] = {
        &c.Rax, &c.Rcx, &c.Rdx, &c.Rbx, &c.Rsp, &c.Rbp, &c.Rsi, &c.Rdi,
        &c.R8,  &c.R9,  &c.R10, &c.R11, &c.R12, &c.R13, &c.R14, &c.R15,
    };
    for (int i = 0; i < 16; i++)
        *general[i] = in->general[i];
    c.Rip = in->ip;
    c.EFlags = (DWORD)in->flags;
    return SetThreadContext(thread->handle, &c) != 0;
}

void set_instruction_pointer(Debugger *dbg, DWORD thread_id, DWORD64 address)
{
    Registers registers;
    if (registers_read(dbg, thread_id, &registers)) {
        registers.ip = address;
        registers_write(dbg, thread_id, &registers);
    }
}

/* Register names in the order they are shown; NULL after the last. */
const char *register_name(int bits, int index)
{
    static const char *const wide[] = {
        "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rip", "rsp", "rbp",
        "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15",
    };
    static const char *const narrow[] = {
        "eax", "ebx", "ecx", "edx", "esi", "edi", "eip", "esp", "ebp",
    };
    int count = bits == 64 ? (int)(sizeof wide / sizeof *wide)
                           : (int)(sizeof narrow / sizeof *narrow);
    if (index < 0 || index >= count)
        return NULL;
    return bits == 64 ? wide[index] : narrow[index];
}

/* The register called name, inside a set read from a thread. */
DWORD64 *register_slot(Registers *registers, const char *name, int bits)
{
    static const char *const wide[16] = {
        "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
        "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15",
    };
    static const char *const narrow[8] = {
        "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
    };
    const char *const *names = bits == 64 ? wide : narrow;

    if (strcmp(name, bits == 64 ? "rip" : "eip") == 0)
        return &registers->ip;
    if (strcmp(name, "efl") == 0)
        return &registers->flags;
    for (int i = 0; i < (bits == 64 ? 16 : 8); i++)
        if (strcmp(name, names[i]) == 0)
            return &registers->general[i];
    return NULL;
}

/* ---- memory ----------------------------------------------------------- */

/* Writes the user asked for, even into pages the program cannot write. */
int memory_write(Debugger *dbg, DWORD64 address, const unsigned char *bytes, size_t size)
{
    void *target = (void *)(uintptr_t)address;

    if (!WriteProcessMemory(dbg->process, target, bytes, size, NULL)) {
        DWORD protection;
        if (!VirtualProtectEx(dbg->process, target, size, PAGE_EXECUTE_READWRITE,
                              &protection))
            return 0;
        BOOL written = WriteProcessMemory(dbg->process, target, bytes, size, NULL);
        VirtualProtectEx(dbg->process, target, size, protection, &protection);
        if (!written)
            return 0;
    }
    FlushInstructionCache(dbg->process, target, size);
    breakpoint_rewrite(dbg, address, bytes, size);
    return 1;
}

/* ---- call stack ------------------------------------------------------- */

/* One level of the call stack, with what is needed to find its variables. */
typedef struct {
    DWORD64 ip, sp, bp;
} Frame;

/*
 * On 32-bit x86 the walk follows the chain of saved ebp values. At the very
 * start or end of a function that chain does not include the function yet, so
 * its caller would be skipped. The return address is on the stack: add it.
 */
static int add_skipped_caller(Debugger *dbg, const Frame *top, DWORD64 current_bp,
                              Frame *frames, int count, int max)
{
    unsigned char code[3];              /* one byte before ip, two from it */
    DWORD64 ip = top->ip, sp = top->sp, where, caller = 0;

    if (count < 1 || max < 2 ||
        !ReadProcessMemory(dbg->process, (const void *)(uintptr_t)(ip - 1),
                           code, sizeof code, NULL))
        return count;
    breakpoint_mask(dbg, ip - 1, code, sizeof code);

    if (code[1] == 0x55 || code[1] == 0xC3 || code[1] == 0xC2 ||   /* push ebp, ret */
        symbols_function_start(ip) == ip)
        where = sp;
    else if (code[0] == 0x55 &&                                    /* mov ebp, esp */
             ((code[1] == 0x89 && code[2] == 0xE5) || (code[1] == 0x8B && code[2] == 0xEC)))
        where = sp + 4;
    else
        return count;

    if (!ReadProcessMemory(dbg->process, (const void *)(uintptr_t)where,
                           &caller, 4, NULL) || !caller)
        return count;
    if (count > 1 && frames[1].ip == caller)
        return count;
    if (count == max)
        count--;                        /* make room: drop the oldest */
    memmove(frames + 2, frames + 1, (size_t)(count - 1) * sizeof *frames);
    /* this caller has not been left: its ebp is still in the register */
    frames[1] = (Frame){ caller, where + 4, current_bp };
    return count + 1;
}

/* The chain of callers, newest first: frames[0] is where the thread is. */
static int walk_stack(Debugger *dbg, DWORD thread_id, Frame *frames, int max)
{
    const Thread *thread = find_thread(dbg, thread_id);
    union {
        CONTEXT wide;
        WOW64_CONTEXT narrow;
    } context = {0};
    STACKFRAME64 frame = {0};
    DWORD machine;
    int count = 0;

    if (!thread)
        return 0;
    if (dbg->bits == 32) {
        if (!get_context32(thread, &context.narrow))
            return 0;
        machine = IMAGE_FILE_MACHINE_I386;
        frame.AddrPC.Offset = context.narrow.Eip;
        frame.AddrFrame.Offset = context.narrow.Ebp;
        frame.AddrStack.Offset = context.narrow.Esp;
    } else {
        if (!get_context(thread, &context.wide))
            return 0;
        machine = IMAGE_FILE_MACHINE_AMD64;
        frame.AddrPC.Offset = context.wide.Rip;
        frame.AddrFrame.Offset = context.wide.Rbp;
        frame.AddrStack.Offset = context.wide.Rsp;
    }
    frame.AddrPC.Mode = frame.AddrFrame.Mode = frame.AddrStack.Mode = AddrModeFlat;

    Frame top = { frame.AddrPC.Offset, frame.AddrStack.Offset, frame.AddrFrame.Offset };
    while (count < max) {
        CONTEXT before = context.wide;
        if (!StackWalk64(machine, dbg->process, thread->handle, &frame, &context, NULL,
                         SymFunctionTableAccess64, SymGetModuleBase64, NULL) ||
            frame.AddrPC.Offset == 0)
            break;
        Frame *found = &frames[count++];
        found->ip = frame.AddrPC.Offset;
        if (dbg->bits == 32) {
            found->sp = frame.AddrStack.Offset;
            found->bp = frame.AddrFrame.Offset;
        } else {
            /*
             * The context now holds this level's registers. Compare it first:
             * in a recursion the level before has the same instruction.
             */
            const CONTEXT *mine = context.wide.Rip == found->ip ? &context.wide : &before;
            found->sp = mine->Rsp;
            found->bp = mine->Rbp;
        }
    }

    if (dbg->bits == 32)
        count = add_skipped_caller(dbg, &top, top.bp, frames, count, max);
    return count;
}

int stack_addresses(Debugger *dbg, DWORD thread_id, DWORD64 *addresses, int max)
{
    Frame frames[MAX_STACK];
    int count = walk_stack(dbg, thread_id, frames, max < MAX_STACK ? max : MAX_STACK);

    for (int i = 0; i < count; i++)
        addresses[i] = frames[i].ip;
    return count;
}

/*
 * The registers as they were in one level of the call stack, 0 being where the
 * thread is. For the callers only the instruction, stack and frame pointers are
 * right, which is all that is needed to find their variables.
 */
int stack_frame(Debugger *dbg, DWORD thread_id, int level, Registers *out)
{
    Frame frames[MAX_STACK];

    if (!registers_read(dbg, thread_id, out))
        return 0;
    if (level == 0)
        return 1;
    int count = walk_stack(dbg, thread_id, frames, MAX_STACK);
    if (level < 0 || level >= count)
        return 0;
    out->ip = frames[level].ip;
    out->general[REG_SP] = frames[level].sp;
    out->general[REG_BP] = frames[level].bp;
    return 1;
}
