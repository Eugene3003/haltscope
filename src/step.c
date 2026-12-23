/*
 * Running the program on from a stop: freely, by one instruction or source
 * line, over a call, or out of the current function.
 *
 * The CPU can only do two things for us: run one instruction (trap flag) or
 * run until it reaches an int3. A "plan" combines them.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "haltscope.h"

#define TRAP_FLAG 0x100             /* raise an exception after one instruction */
#define MAX_LINE_STEPS 200000       /* give up on a line that never ends */

/* ---- one instruction -------------------------------------------------- */

/*
 * Get a stopped thread ready to run again. If it sits on a breakpoint, the
 * int3 must come out for exactly one instruction and then go back in.
 * With report set, the trap after that instruction is told to the plan.
 */
void step_prepare(Debugger *dbg, DWORD thread_id, int report)
{
    Registers registers;
    if (!registers_read(dbg, thread_id, &registers))
        return;

    Breakpoint *bp = breakpoint_at(dbg, registers.ip);
    if (!bp && !report)
        return;

    if (bp) {
        breakpoint_lift(dbg, bp);
        suspend_other_threads(dbg, thread_id);  /* so none slips past the gap */
        dbg->lifted = bp;
    }
    registers.flags |= TRAP_FLAG;
    registers_write(dbg, thread_id, &registers);
    dbg->stepping = 1;
    dbg->step_thread = thread_id;
    dbg->report_step = report;
}

/* Undo whatever step_prepare did. */
void step_end(Debugger *dbg)
{
    Registers registers;

    if (!dbg->stepping)
        return;
    if (dbg->lifted) {
        breakpoint_plant(dbg, dbg->lifted);
        resume_threads(dbg);
        dbg->lifted = NULL;
    }
    if (registers_read(dbg, dbg->step_thread, &registers) &&
        (registers.flags & TRAP_FLAG)) {
        registers.flags &= ~(DWORD64)TRAP_FLAG;
        registers_write(dbg, dbg->step_thread, &registers);
    }
    dbg->stepping = 0;
}

/* ---- plans ------------------------------------------------------------ */

static int goes_over_calls(PlanKind kind)
{
    return kind == PLAN_OVER_INSTRUCTION || kind == PLAN_OVER_LINE;
}

/* The next move of a plan: one instruction, or run until a call returns. */
static void take_step(Debugger *dbg, DWORD thread_id)
{
    Plan *plan = &dbg->plan;
    Registers registers;
    Instruction instruction;

    if (!registers_read(dbg, thread_id, &registers))
        return;
    int known = disasm_at(dbg, registers.ip, &instruction);

    /*
     * A 32-bit program reaches Windows through a far jump into 64-bit code,
     * where a single step is lost: run to where the system call returns.
     */
    DWORD back = 0;
    if (known && dbg->bits == 32 && strncmp(instruction.text, "ljmp", 4) == 0 &&
        ReadProcessMemory(dbg->process,
                          (const void *)(uintptr_t)registers.general[REG_SP], &back,
                          sizeof back, NULL) &&
        breakpoint_add_temporary(dbg, back)) {
        plan->entered_call = 0;
        plan->return_stack = registers.general[REG_SP] + sizeof back;
        step_prepare(dbg, thread_id, 0);
        return;
    }

    /* a "rep" instruction traps once per repetition: treat it like a call */
    if (known && goes_over_calls(plan->kind) &&
        (instruction.is_call || instruction.is_repeat) &&
        breakpoint_add_temporary(dbg, registers.ip + (DWORD64)instruction.length)) {
        plan->entered_call = 0;
        plan->return_stack = registers.general[REG_SP];
        step_prepare(dbg, thread_id, 0);
        return;
    }
    plan->entered_call = known && instruction.is_call;
    step_prepare(dbg, thread_id, 1);
}

/* Set the program going as the user asked. */
int plan_start(Debugger *dbg, DWORD thread_id, Action action)
{
    Plan *plan = &dbg->plan;
    Registers registers;
    SourceLine here;

    memset(plan, 0, sizeof *plan);
    plan->thread = thread_id;
    if (action == ACTION_CONTINUE || !registers_read(dbg, thread_id, &registers)) {
        step_prepare(dbg, thread_id, 0);
        return 1;
    }

    if (action == ACTION_FINISH) {
        DWORD64 frames[2];
        if (stack_addresses(dbg, thread_id, frames, 2) < 2 ||
            !breakpoint_add_temporary(dbg, frames[1])) {
            say("cannot find where this function returns to\n");
            return 0;
        }
        plan->kind = PLAN_FINISH;
        /* anything at or below this belongs to deeper calls */
        plan->return_stack = registers.general[REG_SP] + 1;
        step_prepare(dbg, thread_id, 0);
        return 1;
    }

    int over = action == ACTION_NEXT || action == ACTION_NEXT_INSTRUCTION;
    plan->kind = over ? PLAN_OVER_INSTRUCTION : PLAN_INSTRUCTION;
    /* "s" and "n" work by line where there are lines, else by instruction */
    if ((action == ACTION_STEP || action == ACTION_NEXT) &&
        lines_at(dbg->process, registers.ip, &here)) {
        plan->kind = over ? PLAN_OVER_LINE : PLAN_LINE;
        plan->file = here.file;
        plan->line = here.line;
    }
    take_step(dbg, thread_id);
    return 1;
}

/* Is this the thread and the depth of calls the temporary breakpoint is for? */
int plan_is_back(Debugger *dbg, DWORD thread_id)
{
    Registers registers;
    return dbg->plan.kind != PLAN_NONE && thread_id == dbg->plan.thread &&
           registers_read(dbg, thread_id, &registers) &&
           registers.general[REG_SP] >= dbg->plan.return_stack;
}

/*
 * "s" went into a call to code we cannot show a line of: let it run until it
 * comes back. Returns 1 if that is not possible.
 */
static int run_back(Debugger *dbg, DWORD thread_id, const Registers *registers)
{
    Instruction instruction;
    DWORD64 caller = 0;
    DWORD size = (DWORD)dbg->bits / 8;          /* of a return address */

    /* a jump stub, as used to reach other modules: see where it leads */
    if (disasm_at(dbg, registers->ip, &instruction) && instruction.is_jump) {
        dbg->plan.entered_call = 1;
        step_prepare(dbg, thread_id, 1);
        return 0;
    }
    if (!ReadProcessMemory(dbg->process,
                           (const void *)(uintptr_t)registers->general[REG_SP],
                           &caller, size, NULL) ||
        !breakpoint_add_temporary(dbg, caller))
        return 1;
    dbg->plan.return_stack = registers->general[REG_SP] + size;
    step_prepare(dbg, thread_id, 0);
    return 0;
}

/*
 * The plan's step is done, or its temporary breakpoint was reached. Returns 1
 * if the program should stay stopped here; otherwise it has been set going.
 */
int plan_advance(Debugger *dbg, DWORD thread_id, DWORD64 address)
{
    Plan *plan = &dbg->plan;
    Registers registers;
    SourceLine here;

    if (!registers_read(dbg, thread_id, &registers))
        return 1;
    if (plan->kind == PLAN_NONE)
        return 0;

    /* a breakpoint where the step arrived has its say first */
    const Breakpoint *bp = breakpoint_at(dbg, address);
    int line_step = plan->kind == PLAN_LINE || plan->kind == PLAN_OVER_LINE;
    if (bp && bp->state == BP_SET &&
        (!bp->rule || rule_check(dbg, thread_id, (int)(bp - dbg->breakpoints) + 1,
                                 bp->rule)) &&
        line_step) {                        /* the other plans stop here anyway */
        print_hit(dbg, thread_id, bp);
        return 1;
    }

    switch (plan->kind) {
    case PLAN_NONE:
        return 0;
    case PLAN_INSTRUCTION:
    case PLAN_OVER_INSTRUCTION:
        return 1;
    case PLAN_FINISH:
        say("returned: %s = 0x%llx (%lld)\n", dbg->bits == 64 ? "rax" : "eax",
               (unsigned long long)registers.general[REG_AX],
               dbg->bits == 64 ? (long long)registers.general[REG_AX]
                               : (long long)(int)registers.general[REG_AX]);
        return 1;
    case PLAN_LINE:
    case PLAN_OVER_LINE:
        break;
    }

    if (++plan->steps > MAX_LINE_STEPS) {
        say("still on the same line after %d instructions\n", MAX_LINE_STEPS);
        return 1;
    }

    int has_line = lines_at(dbg->process, address, &here);
    if (plan->entered_call) {
        plan->entered_call = 0;
        if (!has_line || !source_exists(here.file))
            return run_back(dbg, thread_id, &registers);
        plan->to_body = 1;
    } else if (plan->to_body) {
        /* the next place a line starts is past the function's prologue */
        if (has_line && here.is_start)
            return 1;
    } else if (!has_line) {
        return 1;
    } else if (here.is_start &&
               (here.line != plan->line || strcmp(here.file, plan->file) != 0)) {
        return 1;
    }
    take_step(dbg, thread_id);
    return 0;
}

void plan_cancel(Debugger *dbg)
{
    breakpoint_remove_temporary(dbg);
    dbg->plan.kind = PLAN_NONE;
}
