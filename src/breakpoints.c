/*
 * Software breakpoints: replace one byte of the program with int3 (0xCC).
 * When the CPU runs it, Windows tells the debugger.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "haltscope.h"

#define INT3 0xCC

static int write_byte(HANDLE process, DWORD64 address, unsigned char byte)
{
    void *target = (void *)(uintptr_t)address;
    if (!WriteProcessMemory(process, target, &byte, 1, NULL))
        return 0;
    FlushInstructionCache(process, target, 1);
    return 1;
}

static int is_code(HANDLE process, DWORD64 address)
{
    MEMORY_BASIC_INFORMATION info;
    if (!VirtualQueryEx(process, (const void *)(uintptr_t)address, &info, sizeof info))
        return 0;
    return info.State == MEM_COMMIT &&
           (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
                            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
}

static int is_planted(const Breakpoint *bp)
{
    return bp->state == BP_SET || bp->state == BP_TEMPORARY || bp->state == BP_ENTRY;
}

Breakpoint *breakpoint_at(Debugger *dbg, DWORD64 address)
{
    for (int i = 0; i < BREAKPOINT_SLOTS; i++) {
        Breakpoint *bp = &dbg->breakpoints[i];
        if (is_planted(bp) && bp->address == address)
            return bp;
    }
    return NULL;
}

static int read_byte(HANDLE process, DWORD64 address, unsigned char *byte)
{
    return ReadProcessMemory(process, (const void *)(uintptr_t)address, byte, 1, NULL) != 0;
}

/*
 * A thread may still report an int3 that we removed a moment ago: there is no
 * int3 at that address any more.
 */
int breakpoint_is_gone(Debugger *dbg, DWORD64 address)
{
    unsigned char byte, before;

    if (!read_byte(dbg->process, address, &byte) || byte == INT3)
        return 0;
    /* in the two byte form, CD 03, Windows gives the address of the 03 */
    return !(byte == 0x03 && read_byte(dbg->process, address - 1, &before) &&
             before == 0xCD);
}

Breakpoint *breakpoint_slot(Debugger *dbg)
{
    /* unused slots first, so that numbers of deleted ones are not reused soon */
    for (int i = 0; i < MAX_BREAKPOINTS; i++)
        if (dbg->breakpoints[i].state == BP_FREE)
            return &dbg->breakpoints[i];
    for (int i = 0; i < MAX_BREAKPOINTS; i++)
        if (dbg->breakpoints[i].state == BP_DELETED)
            return &dbg->breakpoints[i];
    return NULL;
}

/* Puts an int3 at the address and notes it in the slot given. Says why not. */
int breakpoint_plant_into(Debugger *dbg, Breakpoint *bp, DWORD64 address)
{
    unsigned char original;

    if (address == dbg->entry)
        breakpoint_remove_entry(dbg);       /* this one will stop there */
    if (breakpoint_at(dbg, address)) {
        say("there is already a breakpoint there\n");
        return 0;
    }
    /* writing int3 into data would silently corrupt it */
    if (!is_code(dbg->process, address) ||
        !ReadProcessMemory(dbg->process, (const void *)(uintptr_t)address,
                           &original, 1, NULL)) {
        say("0x%llx is not code\n", (unsigned long long)address);
        return 0;
    }
    if (original == INT3) {
        say("there is already an int3 instruction there\n");
        return 0;
    }
    if (!write_byte(dbg->process, address, INT3)) {
        say("cannot write at 0x%llx (error %lu)\n",
               (unsigned long long)address, GetLastError());
        return 0;
    }

    bp->state = BP_SET;
    bp->address = address;
    bp->original = original;
    return 1;
}

int breakpoint_add(Debugger *dbg, DWORD64 address)
{
    Breakpoint *bp = breakpoint_slot(dbg);
    if (!bp) {
        say("too many breakpoints (%d at most)\n", MAX_BREAKPOINTS);
        return -1;
    }
    if (!breakpoint_plant_into(dbg, bp, address))
        return -1;
    return (int)(bp - dbg->breakpoints) + 1;
}

/*
 * The stepper's "run to here". Returns 1 if the program will now stop there:
 * either we planted it, or the user has a breakpoint there already.
 */
int breakpoint_add_temporary(Debugger *dbg, DWORD64 address)
{
    Breakpoint *bp = &dbg->breakpoints[MAX_BREAKPOINTS];
    unsigned char original;

    breakpoint_remove_temporary(dbg);
    dbg->plan.run_to = address;
    if (address == dbg->entry)
        breakpoint_remove_entry(dbg);
    if (breakpoint_at(dbg, address))
        return 1;
    if (!is_code(dbg->process, address) ||
        !ReadProcessMemory(dbg->process, (const void *)(uintptr_t)address,
                           &original, 1, NULL) ||
        original == INT3 || !write_byte(dbg->process, address, INT3))
        return 0;

    bp->state = BP_TEMPORARY;
    bp->address = address;
    bp->original = original;
    return 1;
}

/*
 * Windows gives the first thread fresh registers when its loader is done, and
 * watchpoints set before that are lost. One more stop, at the program's entry
 * point, puts them back.
 */
void breakpoint_add_entry(Debugger *dbg)
{
    Breakpoint *bp = &dbg->breakpoints[MAX_BREAKPOINTS + 1];
    unsigned char original;

    if (!dbg->entry || breakpoint_at(dbg, dbg->entry) ||
        !ReadProcessMemory(dbg->process, (const void *)(uintptr_t)dbg->entry,
                           &original, 1, NULL) ||
        original == INT3 || !write_byte(dbg->process, dbg->entry, INT3))
        return;
    bp->state = BP_ENTRY;
    bp->address = dbg->entry;
    bp->original = original;
}

void breakpoint_remove_entry(Debugger *dbg)
{
    Breakpoint *bp = &dbg->breakpoints[MAX_BREAKPOINTS + 1];
    if (bp->state == BP_ENTRY) {
        breakpoint_lift(dbg, bp);
        bp->state = BP_DELETED;
    }
}

void breakpoint_remove_temporary(Debugger *dbg)
{
    Breakpoint *bp = &dbg->breakpoints[MAX_BREAKPOINTS];
    if (bp->state == BP_TEMPORARY) {
        breakpoint_lift(dbg, bp);
        bp->state = BP_DELETED;
    }
}

/* Frees what a breakpoint owns and marks it deleted. */
static void discard(Breakpoint *bp)
{
    rule_free(bp->rule);
    bp->rule = NULL;
    free(bp->where);
    bp->where = NULL;
    bp->state = BP_DELETED;
}

int breakpoint_delete(Debugger *dbg, int number)
{
    if (number < 1 || number > MAX_BREAKPOINTS)
        return 0;

    Breakpoint *bp = &dbg->breakpoints[number - 1];
    if (bp->state == BP_WATCH) {
        watch_remove(dbg, bp);
        return 1;
    }
    if (bp->state == BP_SET)
        breakpoint_lift(dbg, bp);
    else if (bp->state != BP_PENDING && bp->state != BP_PENDING_WATCH)
        return 0;
    discard(bp);
    return 1;
}

/*
 * A DLL is leaving the program. Its breakpoints wait for it to come back. They
 * are not lifted: there is nothing to write into any more.
 */
void breakpoint_forget(Debugger *dbg, DWORD64 start, DWORD64 size)
{
    watch_forget(dbg, start, size);
    for (int i = 0; i < BREAKPOINT_SLOTS; i++) {
        Breakpoint *bp = &dbg->breakpoints[i];
        if (!is_planted(bp) || bp->address - start >= size)
            continue;
        if (bp->state != BP_SET) {
            bp->state = BP_DELETED;
        } else if (bp->where) {
            bp->state = BP_PENDING;
            say("%s %d waits for its DLL to be loaded again\n", rule_kind(bp->rule), i + 1);
        } else {
            say("breakpoint %d is gone: its DLL was unloaded\n", i + 1);
            discard(bp);
        }
    }
}

/* The program has ended and will be started again. */
void breakpoint_restart(Debugger *dbg)
{
    for (int i = 0; i < BREAKPOINT_SLOTS; i++) {
        Breakpoint *bp = &dbg->breakpoints[i];
        if (bp->state == BP_SET && bp->where) {
            bp->state = BP_PENDING;
        } else if (bp->state == BP_SET) {
            say("breakpoint %d is not kept: its place cannot be found again\n", i + 1);
            discard(bp);
        } else if (bp->state == BP_WATCH) {
            if (!bp->where)
                say("watchpoint %d is not kept: it was on a local variable, or on "
                    "memory that will not be there\n", i + 1);
            watch_suspend(bp);
        } else if (bp->state == BP_TEMPORARY || bp->state == BP_ENTRY) {
            bp->state = BP_FREE;
        }
    }
}

/* Before letting the program go: put all its own bytes back. */
void breakpoint_remove_all(Debugger *dbg)
{
    for (int i = 0; i < BREAKPOINT_SLOTS; i++) {
        Breakpoint *bp = &dbg->breakpoints[i];
        if (bp->state == BP_WATCH) {
            watch_remove(dbg, bp);      /* a trap without us would kill it */
        } else if (is_planted(bp)) {
            breakpoint_lift(dbg, bp);
            discard(bp);
        } else if (bp->state == BP_PENDING || bp->state == BP_PENDING_WATCH) {
            discard(bp);
        }
    }
}

void breakpoint_plant(Debugger *dbg, const Breakpoint *bp)
{
    write_byte(dbg->process, bp->address, INT3);
}

void breakpoint_lift(Debugger *dbg, const Breakpoint *bp)
{
    write_byte(dbg->process, bp->address, bp->original);
}

/* The user wrote over some code: keep our int3 and remember the new byte. */
void breakpoint_rewrite(Debugger *dbg, DWORD64 address,
                        const unsigned char *bytes, size_t size)
{
    for (int i = 0; i < BREAKPOINT_SLOTS; i++) {
        Breakpoint *bp = &dbg->breakpoints[i];
        if (is_planted(bp) && bp->address >= address && bp->address - address < size) {
            bp->original = bytes[bp->address - address];
            breakpoint_plant(dbg, bp);
        }
    }
}

/* Show the program's own bytes, not our int3, in memory dumps. */
void breakpoint_mask(const Debugger *dbg, DWORD64 address,
                     unsigned char *bytes, size_t size)
{
    for (int i = 0; i < BREAKPOINT_SLOTS; i++) {
        const Breakpoint *bp = &dbg->breakpoints[i];
        if (is_planted(bp) && bp->address >= address && bp->address - address < size)
            bytes[bp->address - address] = bp->original;
    }
}
