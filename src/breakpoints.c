/*
 * Software breakpoints: replace one byte of the program with int3 (0xCC).
 * When the CPU runs it, Windows tells the debugger.
 */
#include <stdint.h>
#include <stdio.h>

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

Breakpoint *breakpoint_at(Debugger *dbg, DWORD64 address)
{
    for (int i = 0; i < MAX_BREAKPOINTS; i++) {
        Breakpoint *bp = &dbg->breakpoints[i];
        if (bp->state == BP_SET && bp->address == address)
            return bp;
    }
    return NULL;
}

/* A thread may still report an int3 that we removed a moment ago. */
int breakpoint_was_deleted(const Debugger *dbg, DWORD64 address)
{
    for (int i = 0; i < MAX_BREAKPOINTS; i++) {
        const Breakpoint *bp = &dbg->breakpoints[i];
        if (bp->state == BP_DELETED && bp->address == address)
            return 1;
    }
    return 0;
}

static Breakpoint *free_slot(Debugger *dbg)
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

int breakpoint_add(Debugger *dbg, DWORD64 address)
{
    unsigned char original;

    if (breakpoint_at(dbg, address)) {
        printf("there is already a breakpoint there\n");
        return -1;
    }
    Breakpoint *bp = free_slot(dbg);
    if (!bp) {
        printf("too many breakpoints (%d at most)\n", MAX_BREAKPOINTS);
        return -1;
    }
    /* writing int3 into data would silently corrupt it */
    if (!is_code(dbg->process, address) ||
        !ReadProcessMemory(dbg->process, (const void *)(uintptr_t)address,
                           &original, 1, NULL)) {
        printf("0x%llx is not code\n", (unsigned long long)address);
        return -1;
    }
    if (original == INT3) {
        printf("there is already an int3 instruction there\n");
        return -1;
    }
    if (!write_byte(dbg->process, address, INT3)) {
        printf("cannot write at 0x%llx (error %lu)\n",
               (unsigned long long)address, GetLastError());
        return -1;
    }

    bp->state = BP_SET;
    bp->address = address;
    bp->original = original;
    return (int)(bp - dbg->breakpoints) + 1;
}

int breakpoint_delete(Debugger *dbg, int number)
{
    if (number < 1 || number > MAX_BREAKPOINTS ||
        dbg->breakpoints[number - 1].state != BP_SET)
        return 0;

    Breakpoint *bp = &dbg->breakpoints[number - 1];
    breakpoint_lift(dbg, bp);
    bp->state = BP_DELETED;
    return 1;
}

void breakpoint_plant(Debugger *dbg, const Breakpoint *bp)
{
    write_byte(dbg->process, bp->address, INT3);
}

void breakpoint_lift(Debugger *dbg, const Breakpoint *bp)
{
    write_byte(dbg->process, bp->address, bp->original);
}

/* Show the program's own bytes, not our int3, in memory dumps. */
void breakpoint_mask(const Debugger *dbg, DWORD64 address,
                     unsigned char *bytes, size_t size)
{
    for (int i = 0; i < MAX_BREAKPOINTS; i++) {
        const Breakpoint *bp = &dbg->breakpoints[i];
        if (bp->state == BP_SET && bp->address >= address && bp->address - address < size)
            bytes[bp->address - address] = bp->original;
    }
}
