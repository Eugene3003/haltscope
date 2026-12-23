/*
 * Watchpoints: "watch total" stops the program when total changes. The CPU does
 * the watching itself, with four debug registers that each thread has: an
 * address in DR0 to DR3, what to watch for in DR7, and which one fired in DR6.
 *
 * A local variable dies when its function returns. A spare register can trap the
 * return itself (running an address can be watched too, with no int3 put there).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vars.h"

#define SLOTS 4                 /* DR0 to DR3 */

struct Watch {
    char *name;                 /* what was typed */
    int slot, size;
    int raw;                    /* a bare address: no type to show it with */
    Value value;                /* where it is and what type it has */
    uint64_t old_bytes;
    char old_text[256];
    /* for a local variable: the call it belongs to */
    DWORD thread;
    DWORD64 cfa, function;      /* cfa 0: it is not on a stack */
    DWORD64 return_address;
    int guard;                  /* the debug register on the return, or -1 */
};

static int is_watch(const Breakpoint *bp)
{
    return bp->state == BP_WATCH;
}

/* ---- the debug registers ------------------------------------------------- */

static int watching(const Debugger *dbg)
{
    for (int i = 0; i < MAX_BREAKPOINTS; i++)
        if (is_watch(&dbg->breakpoints[i]))
            return 1;
    return 0;
}

/* The same watches for every thread: that is how one notices any of them. */
static void watch_thread(Debugger *dbg, const Thread *thread)
{
    DWORD64 address[SLOTS] = {0};
    DWORD64 control = 0;
    /* how DR7 writes a length of 1, 2, 4 and 8 bytes */
    static const unsigned length_code[9] = { 0, 0, 1, 0, 3, 0, 0, 0, 2 };

    for (int i = 0; i < MAX_BREAKPOINTS; i++) {
        const Breakpoint *bp = &dbg->breakpoints[i];
        if (!is_watch(bp))
            continue;
        int slot = bp->watch->slot;
        address[slot] = bp->address;
        control |= (DWORD64)1 << (2 * slot);                    /* on */
        control |= (DWORD64)(1 | length_code[bp->watch->size] << 2)     /* writes */
                   << (16 + 4 * slot);

        int guard = bp->watch->guard;
        if (guard >= 0 && bp->watch->thread == thread->id) {
            address[guard] = bp->watch->return_address;
            control |= (DWORD64)1 << (2 * guard);   /* kind 0: when it is run */
        }
    }

    if (dbg->bits == 32) {
        WOW64_CONTEXT c = { .ContextFlags = WOW64_CONTEXT_DEBUG_REGISTERS };
        if (!Wow64GetThreadContext(thread->handle, &c))
            return;
        c.Dr0 = (DWORD)address[0];
        c.Dr1 = (DWORD)address[1];
        c.Dr2 = (DWORD)address[2];
        c.Dr3 = (DWORD)address[3];
        c.Dr6 = 0;
        c.Dr7 = (DWORD)control;
        Wow64SetThreadContext(thread->handle, &c);
    } else {
        CONTEXT c = { .ContextFlags = CONTEXT_DEBUG_REGISTERS };
        if (!GetThreadContext(thread->handle, &c))
            return;
        c.Dr0 = address[0];
        c.Dr1 = address[1];
        c.Dr2 = address[2];
        c.Dr3 = address[3];
        c.Dr6 = 0;
        c.Dr7 = control;
        SetThreadContext(thread->handle, &c);
    }
}

static void watch_all_threads(Debugger *dbg)
{
    for (size_t i = 0; i < dbg->thread_count; i++)
        watch_thread(dbg, &dbg->threads[i]);
}

void watch_reapply(Debugger *dbg)
{
    if (watching(dbg))
        watch_all_threads(dbg);
}

void watch_new_thread(Debugger *dbg, DWORD thread_id)
{
    const Thread *thread = find_thread(dbg, thread_id);
    if (thread && watching(dbg))        /* its registers are its own otherwise */
        watch_thread(dbg, thread);
}

/* Which of the four fired in this thread; then forget that they did. */
static unsigned take_fired(Debugger *dbg, const Thread *thread)
{
    unsigned fired = 0;

    if (dbg->bits == 32) {
        WOW64_CONTEXT c = { .ContextFlags = WOW64_CONTEXT_DEBUG_REGISTERS };
        if (Wow64GetThreadContext(thread->handle, &c) && (fired = c.Dr6 & 0xF)) {
            c.Dr6 = 0;
            Wow64SetThreadContext(thread->handle, &c);
        }
    } else {
        CONTEXT c = { .ContextFlags = CONTEXT_DEBUG_REGISTERS };
        if (GetThreadContext(thread->handle, &c) && (fired = (unsigned)(c.Dr6 & 0xF))) {
            c.Dr6 = 0;
            SetThreadContext(thread->handle, &c);
        }
    }
    return fired;
}

/* ---- local variables ----------------------------------------------------- */

/* One level of a thread's stack and its frame address (0: cannot be told). */
static int frame_of(Debugger *dbg, DWORD thread, int level, Context *context, DWORD64 *cfa)
{
    if (!context_open(dbg, thread, level, context))
        return 0;
    if (!context->module ||
        !frames_cfa(context->module, context->pc, &context->registers, cfa))
        *cfa = 0;
    return 1;
}

/*
 * Is this where the function keeps one of its arguments? Those can lie above its
 * frame address, in what is otherwise its caller's memory.
 */
static int is_argument_at(Context *context, DWORD64 address)
{
    static Variable list[MAX_VARIABLES];
    int count = variables_list(context, list, MAX_VARIABLES);

    for (int i = 0; i < count; i++) {
        Value value;
        const char *why;
        if (list[i].is_argument &&
            variable_value(context, context->module, &list[i].die, &value, &why) &&
            value.in_memory && address - value.address < value_size(context, &value))
            return 1;
    }
    return 0;
}

/* Notes the call a watched address belongs to, if it is on the stack. */
static void find_scope(Debugger *dbg, DWORD64 address, struct Watch *watch)
{
    MEMORY_BASIC_INFORMATION watched, stack;
    Registers registers;

    if (!registers_read(dbg, dbg->current_thread, &registers) ||
        !VirtualQueryEx(dbg->process, (const void *)(uintptr_t)address, &watched,
                        sizeof watched) ||
        !VirtualQueryEx(dbg->process, (const void *)(uintptr_t)registers.general[REG_SP],
                        &stack, sizeof stack) ||
        watched.AllocationBase != stack.AllocationBase)
        return;

    for (int level = 0; level < MAX_STACK; level++) {
        Context context;
        DWORD64 cfa;
        if (!frame_of(dbg, dbg->current_thread, level, &context, &cfa))
            break;
        if (cfa && (address < cfa || is_argument_at(&context, address))) {
            watch->thread = dbg->current_thread;
            watch->cfa = cfa;
            watch->function = symbols_function_start(context.address);
            break;
        }
    }
}

/* Is the call a local variable belongs to still running? */
static int still_running(Debugger *dbg, const struct Watch *watch)
{
    Registers registers;

    if (!registers_read(dbg, watch->thread, &registers) ||
        registers.general[REG_SP] >= watch->cfa)
        return 0;                   /* the thread ended, or the frame is popped */
    for (int level = 0; level < MAX_STACK; level++) {
        Context context;
        DWORD64 cfa;
        if (!frame_of(dbg, watch->thread, level, &context, &cfa))
            break;
        if (cfa == watch->cfa)
            return symbols_function_start(context.address) == watch->function;
        if (cfa > watch->cfa)
            return 0;               /* we are past it: another call is there now */
    }
    return 1;                       /* the stack cannot be followed: leave it */
}

/* ---- who has which register ---------------------------------------------- */

static unsigned slots_used(const Debugger *dbg)
{
    unsigned used = 0;
    for (int i = 0; i < MAX_BREAKPOINTS; i++) {
        const Breakpoint *bp = &dbg->breakpoints[i];
        if (!is_watch(bp))
            continue;
        used |= 1u << bp->watch->slot;
        if (bp->watch->guard >= 0)
            used |= 1u << bp->watch->guard;
    }
    return used;
}

/* Gives up trapping a return, for all the watchpoints that share the register. */
static void drop_guard(Debugger *dbg, int guard)
{
    for (int i = 0; i < MAX_BREAKPOINTS; i++) {
        Breakpoint *bp = &dbg->breakpoints[i];
        if (is_watch(bp) && bp->watch->guard == guard)
            bp->watch->guard = -1;
    }
}

/* A register for the return of this call: a shared one, a free one, or none. */
static void find_guard(Debugger *dbg, struct Watch *watch)
{
    if (!ReadProcessMemory(dbg->process,
                           (const void *)(uintptr_t)(watch->cfa - (DWORD64)dbg->bits / 8),
                           &watch->return_address, (SIZE_T)dbg->bits / 8, NULL))
        return;
    for (int i = 0; i < MAX_BREAKPOINTS; i++) {
        const Breakpoint *bp = &dbg->breakpoints[i];
        if (is_watch(bp) && bp->watch->guard >= 0 && bp->watch->cfa == watch->cfa &&
            bp->watch->thread == watch->thread) {
            watch->guard = bp->watch->guard;
            return;
        }
    }
    unsigned used = slots_used(dbg) | 1u << watch->slot;
    for (int slot = 0; slot < SLOTS; slot++)
        if (!(used & (1u << slot))) {
            watch->guard = slot;
            return;
        }
}

/* ---- adding, showing, removing ------------------------------------------- */

static uint64_t read_watched(Debugger *dbg, DWORD64 address, int size, int *ok)
{
    uint64_t bytes = 0;
    *ok = ReadProcessMemory(dbg->process, (const void *)(uintptr_t)address, &bytes,
                            (SIZE_T)size, NULL) != 0;
    if (*ok)
        breakpoint_mask(dbg, address, (unsigned char *)&bytes, (size_t)size);
    return bytes;
}

static void describe_value(Context *context, const struct Watch *watch, uint64_t bytes,
                           char *text, size_t size)
{
    if (watch->raw)
        snprintf(text, size, "0x%llx (%llu)", (unsigned long long)bytes,
                 (unsigned long long)bytes);
    else
        value_format(context, &watch->value, text, size);
}

/* Reads and writes down what a watched place holds now. 0: it cannot be read. */
static int remember(Debugger *dbg, const Breakpoint *bp, DWORD thread_id)
{
    struct Watch *watch = bp->watch;
    Context context;
    int readable;
    uint64_t bytes = read_watched(dbg, bp->address, watch->size, &readable);

    if (!readable)
        return 0;
    if (!context_open(dbg, thread_id, 0, &context))
        context = (Context){ .dbg = dbg, .thread = thread_id };
    watch->old_bytes = bytes;
    describe_value(&context, watch, bytes, watch->old_text, sizeof watch->old_text);
    return 1;
}

/*
 * "watch count", "watch p->x" or "watch 0x1234 4". Returns the number of the new
 * watchpoint, or -1 after saying why not. It goes in the slot given, if one is.
 */
int watch_add(Context *context, const char *text, Breakpoint *slot)
{
    Debugger *dbg = context->dbg;
    char error[512], copy[512];
    int size = 0;

    snprintf(copy, sizeof copy, "%s", text);
    Expr *expr = expr_parse(copy, error, sizeof error);
    if (!expr) {                        /* "<address> <size>" does not parse whole */
        char *space = strrchr(copy, ' ');
        if (space && space[1] && !space[2] && strchr("1248", space[1])) {
            size = space[1] - '0';
            *space = '\0';
            expr = expr_parse(copy, error, sizeof error);
        }
    }
    if (!expr) {
        say("%s\n", error);
        return -1;
    }

    Value value;
    uint64_t number = 0;
    int ok = expr_evaluate(context, expr, &value, error, sizeof error);
    expr_free(expr);
    int raw = ok && !value.in_memory;
    if (raw)                                /* a number: that is the address */
        ok = value_number(context, &value, &number, error, sizeof error);
    if (!ok) {
        say("%s\n", error);
        return -1;
    }
    if (!raw && size) {
        say("a size goes with an address, for example: watch &%s %d\n", copy, size);
        return -1;
    }

    DWORD64 address = raw ? number : value.address;
    if (raw && !size)
        size = 4;
    if (!raw) {
        uint64_t whole = value_size(context, &value);
        size = !value.bit_size && whole <= 8 ? (int)whole : 0;
    }
    if (size != 1 && size != 2 && size != 4 && size != 8) {
        say("only 1, 2, 4 or 8 bytes can be watched: name one member or element\n");
        return -1;
    }
    if (size == 8 && dbg->bits == 32) {
        say("a 32-bit program can watch 1, 2 or 4 bytes\n");
        return -1;
    }
    if (address % (DWORD64)size) {
        say("0x%llx cannot be watched: it is not a multiple of %d\n",
            (unsigned long long)address, size);
        return -1;
    }

    int watched = 0;
    for (int i = 0; i < MAX_BREAKPOINTS; i++)
        watched += is_watch(&dbg->breakpoints[i]);
    if (watched == SLOTS) {
        say("the CPU watches %d places at most: delete a watchpoint first\n", SLOTS);
        return -1;
    }
    Breakpoint *bp = slot ? slot : breakpoint_slot(dbg);
    if (!bp) {
        say("too many breakpoints (%d at most)\n", MAX_BREAKPOINTS);
        return -1;
    }

    struct Watch *watch = calloc(1, sizeof *watch);
    if (watch)
        watch->name = strdup(copy);
    if (!watch || !watch->name) {
        free(watch);
        say("out of memory\n");
        return -1;
    }
    watch->guard = -1;
    watch->size = size;
    watch->raw = raw;
    if (!raw)
        watch->value = value;

    int readable;
    watch->old_bytes = read_watched(dbg, address, size, &readable);
    if (!readable) {
        say("there is no memory at 0x%llx\n", (unsigned long long)address);
        free(watch->name);
        free(watch);
        return -1;
    }
    describe_value(context, watch, watch->old_bytes, watch->old_text,
                   sizeof watch->old_text);

    /* watched places come first: take a register from a return if none is free */
    for (int i = 0; slots_used(dbg) == (1u << SLOTS) - 1 && i < MAX_BREAKPOINTS; i++)
        if (is_watch(&dbg->breakpoints[i]) && dbg->breakpoints[i].watch->guard >= 0)
            drop_guard(dbg, dbg->breakpoints[i].watch->guard);
    while (slots_used(dbg) & (1u << watch->slot))
        watch->slot++;
    if (!raw)
        find_scope(dbg, address, watch);
    if (watch->cfa)
        find_guard(dbg, watch);

    /* a local is gone after a restart; a bare address is kept as module+offset */
    char *where = watch->cfa ? NULL
                  : raw      ? place_to_remember(dbg, watch->name, address)
                             : strdup(watch->name);
    free(bp->where);
    *bp = (Breakpoint){ .state = BP_WATCH, .address = address, .watch = watch,
                        .where = where, .watch_size = raw ? size : 0 };
    watch_all_threads(dbg);
    return (int)(bp - dbg->breakpoints) + 1;
}

/* For example "total (4 bytes at 0x1234) = 12". */
void watch_describe(const Breakpoint *bp, char *text, size_t size)
{
    const struct Watch *watch = bp->watch;
    snprintf(text, size, "%s (%d byte%s at 0x%llx) = %s", watch->name, watch->size,
             watch->size == 1 ? "" : "s", (unsigned long long)bp->address, watch->old_text);
}

/* The same in two parts, for the window's list. */
void watch_columns(const Breakpoint *bp, char *what, size_t what_size,
                   char *value, size_t value_size)
{
    snprintf(what, what_size, "watch %s", bp->watch->name);
    snprintf(value, value_size, "= %s", bp->watch->old_text);
}

/* Keeps only how to set the watchpoint again, if it can be done at all. */
void watch_suspend(Breakpoint *bp)
{
    free(bp->watch->name);
    free(bp->watch);
    bp->watch = NULL;
    bp->state = bp->where ? BP_PENDING_WATCH : BP_DELETED;
}

/* Deletes a watchpoint. Also used when the memory it is in goes away. */
void watch_remove(Debugger *dbg, Breakpoint *bp)
{
    free(bp->where);
    bp->where = NULL;
    watch_suspend(bp);
    watch_all_threads(dbg);
}

static void say_gone(Debugger *dbg, Breakpoint *bp)
{
    say("watchpoint %d is gone: the function of %s has returned\n",
        (int)(bp - dbg->breakpoints) + 1, bp->watch->name);
    watch_remove(dbg, bp);
}

/* Removes the watchpoints on the locals of functions that have returned. */
void watch_check_scopes(Debugger *dbg)
{
    for (int i = 0; i < MAX_BREAKPOINTS; i++) {
        Breakpoint *bp = &dbg->breakpoints[i];
        if (is_watch(bp) && bp->watch->cfa && !still_running(dbg, bp->watch))
            say_gone(dbg, bp);
    }
}

/* The user wrote into memory: that is not a change to report later. */
void watch_refresh(Debugger *dbg)
{
    for (int i = 0; i < MAX_BREAKPOINTS; i++)
        if (is_watch(&dbg->breakpoints[i]))
            remember(dbg, &dbg->breakpoints[i], dbg->current_thread);
}

/* A DLL is leaving: what was in it can no longer be watched or described. */
void watch_forget(Debugger *dbg, DWORD64 start, DWORD64 size)
{
    for (int i = 0; i < MAX_BREAKPOINTS; i++) {
        Breakpoint *bp = &dbg->breakpoints[i];
        if (!is_watch(bp))
            continue;
        if (bp->address - start < size && bp->where) {
            say("watchpoint %d waits for its DLL to be loaded again\n", i + 1);
            watch_suspend(bp);
            watch_all_threads(dbg);
        } else if (bp->address - start < size) {
            say("watchpoint %d is gone: its DLL was unloaded\n", i + 1);
            watch_remove(dbg, bp);
        } else if (!bp->watch->raw && bp->watch->value.type.module &&
                   bp->watch->value.type.module->base == start) {
            bp->watch->raw = 1;     /* its type was described by that DLL */
            remember(dbg, bp, dbg->current_thread);
        }
    }
}

/*
 * A thread trapped. 1: a watched value changed, or is no more, which has been
 * told, and the program should stay stopped. 0: nothing to stop for.
 */
int watch_fired(Debugger *dbg, DWORD thread_id)
{
    const Thread *thread = watching(dbg) ? find_thread(dbg, thread_id) : NULL;
    unsigned fired = thread ? take_fired(dbg, thread) : 0;
    int stop = 0;

    for (int i = 0; fired && i < MAX_BREAKPOINTS; i++) {
        Breakpoint *bp = &dbg->breakpoints[i];
        if (!is_watch(bp))
            continue;

        struct Watch *watch = bp->watch;
        if (watch->guard >= 0 && watch->thread == thread_id &&
            (fired & (1u << watch->guard))) {
            Registers registers;
            if (registers_read(dbg, thread_id, &registers) &&
                registers.general[REG_SP] >= watch->cfa) {
                /* a breakpoint at the same place will stop, or log, by itself */
                if (!breakpoint_at(dbg, watch->return_address))
                    stop = 1;
                say_gone(dbg, bp);
            } else {        /* a deeper call of the same function returned */
                drop_guard(dbg, watch->guard);
                watch_all_threads(dbg);
            }
            continue;
        }
        if (!(fired & (1u << watch->slot)))
            continue;

        int readable;
        uint64_t bytes = read_watched(dbg, bp->address, watch->size, &readable);
        if (!readable || bytes == watch->old_bytes)
            continue;                       /* written, but the same */
        if (watch->cfa && !still_running(dbg, watch)) {
            say_gone(dbg, bp);
            continue;
        }

        char before[sizeof watch->old_text];
        memcpy(before, watch->old_text, sizeof before);
        remember(dbg, bp, thread_id);
        say("watchpoint %d", i + 1);
        if (thread->number != 1)
            say(" in thread %d", thread->number);
        say(": %s changed from %s to %s\n", watch->name, before, watch->old_text);
        stop = 1;
    }
    return stop;
}
