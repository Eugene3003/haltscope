/* Shared types and functions of haltscope. */
#ifndef HALTSCOPE_H
#define HALTSCOPE_H

#include <windows.h>
#include <stddef.h>

#define MAX_BREAKPOINTS 64

typedef struct {
    DWORD id;
    HANDLE handle;
    int suspended;              /* we paused it while another thread steps */
} Thread;

typedef enum { BP_FREE, BP_SET, BP_DELETED } BreakpointState;

typedef struct {
    BreakpointState state;
    DWORD64 address;
    unsigned char original;     /* the byte that int3 replaced */
} Breakpoint;

typedef struct {
    HANDLE process;

    Thread *threads;
    size_t thread_count;
    size_t thread_capacity;
    DWORD current_thread;       /* the thread the prompt talks about */

    Breakpoint breakpoints[MAX_BREAKPOINTS];

    /* single-step state */
    int stepping;               /* the trap flag is set on step_thread */
    DWORD step_thread;
    int stop_after_step;        /* the user asked for one step */
    Breakpoint *lifted;         /* breakpoint taken out during this step */

    int started;                /* Windows' own first breakpoint has passed */
    int stop_at_start;
    int crashed;
    int quit;
    int failed;
} Debugger;

typedef enum { ACTION_CONTINUE, ACTION_STEP, ACTION_QUIT } Action;

/* debugger.c */
int debugger_run(const char *program, char *command_line, int stop_at_start);
int read_context(Debugger *dbg, DWORD thread_id, CONTEXT *context);
Thread *find_thread(Debugger *dbg, DWORD id);

/* breakpoints.c */
int breakpoint_add(Debugger *dbg, DWORD64 address);     /* number, or -1 */
int breakpoint_delete(Debugger *dbg, int number);
Breakpoint *breakpoint_at(Debugger *dbg, DWORD64 address);
int breakpoint_was_deleted(const Debugger *dbg, DWORD64 address);
void breakpoint_plant(Debugger *dbg, const Breakpoint *bp);
void breakpoint_lift(Debugger *dbg, const Breakpoint *bp);
void breakpoint_mask(const Debugger *dbg, DWORD64 address,
                     unsigned char *bytes, size_t size);

/* disasm.c */
typedef struct {
    DWORD64 address;
    int length;                 /* in bytes */
    int is_call;
    char text[320];             /* "call 0x140001000  <square>" */
} Instruction;

int disasm_at(Debugger *dbg, DWORD64 address, Instruction *out);
void disasm_print(Debugger *dbg, DWORD64 address, int count);

/* symbols.c */
void symbols_load_program(HANDLE process, HANDLE file, DWORD64 base);
void symbols_add_module(HANDLE process, HANDLE file, DWORD64 base);
void symbols_remove_module(HANDLE process, DWORD64 base);
int symbols_find(HANDLE process, const char *name, DWORD64 *address);
int symbols_name(HANDLE process, DWORD64 address, char *name, size_t size);
void symbols_describe(HANDLE process, DWORD64 address, char *text, size_t size);
void symbols_close(HANDLE process);

/* commands.c */
Action commands_prompt(Debugger *dbg);
void print_location(Debugger *dbg, DWORD64 address);
void print_registers(Debugger *dbg);
void print_stack(Debugger *dbg);

#endif
