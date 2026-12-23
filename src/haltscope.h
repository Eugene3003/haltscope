/* Shared types and functions of haltscope. */
#ifndef HALTSCOPE_H
#define HALTSCOPE_H

#include <windows.h>
#include <stddef.h>

#define MAX_BREAKPOINTS 64
#define BREAKPOINT_SLOTS (MAX_BREAKPOINTS + 2)  /* and two of our own */
#define MAX_STACK 64            /* levels of the call stack we look at */

/* what 32-bit code raises instead of the usual breakpoint and single step */
#define WOW64_BREAKPOINT 0x4000001Fu
#define WOW64_SINGLE_STEP 0x4000001Eu

typedef struct {
    DWORD id;
    HANDLE handle;
    int number;                 /* short name for the user; 1 is the first */
    int suspended;              /* we paused it while another thread steps */
} Thread;

typedef enum {
    BP_FREE, BP_SET, BP_DELETED, BP_TEMPORARY, BP_WATCH, BP_ENTRY,
    BP_PENDING,                 /* waiting for its code to be loaded */
    BP_PENDING_WATCH            /* the same, for a watchpoint */
} BreakpointState;

typedef struct HitRule HitRule;        /* rules.c */

typedef struct {
    BreakpointState state;
    DWORD64 address;
    unsigned char original;     /* the byte that int3 replaced */
    HitRule *rule;              /* when to stop, what to print; NULL: just stop */
    struct Watch *watch;        /* BP_WATCH: address is data, not code */
    char *where;                /* how to find the place again, or NULL */
    int watch_size;             /* bytes, when "where" is a bare address */
} Breakpoint;

/* What the user asked for at the prompt. */
typedef enum {
    ACTION_CONTINUE,
    ACTION_STEP,                /* one source line, into calls */
    ACTION_NEXT,                /* one source line, over calls */
    ACTION_STEP_INSTRUCTION,
    ACTION_NEXT_INSTRUCTION,
    ACTION_FINISH,              /* until this function returns */
    ACTION_DETACH,              /* let it run on without us */
    ACTION_RESTART,             /* end it and start it again */
    ACTION_QUIT
} Action;

/* How to carry it out (step.c). */
typedef enum {
    PLAN_NONE,
    PLAN_INSTRUCTION,
    PLAN_OVER_INSTRUCTION,
    PLAN_LINE,
    PLAN_OVER_LINE,
    PLAN_FINISH
} PlanKind;

typedef struct {
    PlanKind kind;
    DWORD thread;
    const char *file;           /* the line a line step started on */
    int line;
    DWORD64 return_stack;       /* the temporary breakpoint counts from here up */
    DWORD64 run_to;             /* where it is, or the user's one in its place */
    int entered_call;           /* the last step went into a call */
    int to_body;                /* stepping past a new function's prologue */
    int steps;
} Plan;

typedef struct {
    HANDLE process;
    int bits;                   /* 32 or 64: what the program was built for */

    Thread *threads;
    size_t thread_count;
    size_t thread_capacity;
    int threads_seen;
    DWORD current_thread;       /* the thread the prompt talks about */

    /* the last one is the stepper's own, temporary breakpoint */
    Breakpoint breakpoints[BREAKPOINT_SLOTS];
    DWORD64 entry;              /* where the program's own code starts */

    /* single-step state */
    int stepping;               /* the trap flag is set on step_thread */
    DWORD step_thread;
    int report_step;            /* the plan waits for this step */
    Breakpoint *lifted;         /* breakpoint taken out during this step */
    DWORD waiting_thread;       /* its step waits while another passes a bp */
    int waiting_done;           /* ...and turns out to have happened already */
    Plan plan;

    /* a command waiting for another thread to step off its breakpoint */
    int has_pending;
    Action pending_action;
    DWORD pending_thread;

    int started;                /* Windows' own first breakpoint has passed */
    int stop_at_start;
    int attached;               /* it was running before we came */
    DWORD breakin_thread;       /* made only to pause the program */
    HANDLE keep_process;        /* our own handle, to wait for its end */
    int crashed;
    int detach;
    int quit;
    int restart;
    int failed;
} Debugger;

/* Register numbers, in the order the CPU uses. */
enum { REG_AX, REG_CX, REG_DX, REG_BX, REG_SP, REG_BP, REG_SI, REG_DI };

typedef struct {
    DWORD64 ip, flags;
    DWORD64 general[16];
} Registers;

/* ui.c: the console, or the window in its place */
typedef struct {
    void (*write)(const char *text);
    int (*read)(Debugger *dbg, char *line, size_t size);    /* 0: no more */
    void (*resumed)(void);
} Frontend;

void ui_use(const Frontend *frontend);
void say(const char *format, ...) __attribute__((format(__printf__, 1, 2)));
void say_error(const char *format, ...) __attribute__((format(__printf__, 1, 2)));
int ui_read_command(Debugger *dbg, char *line, size_t size);
unsigned ui_code_page(void);    /* the encoding of what is typed */
void ui_resumed(void);

/* debugger.c */
int debugger_run(const char *program, char *command_line, int stop_at_start);
int debugger_attach(DWORD process_id);

/* session.c: pausing, detaching, ending */
void pause_setup(void);
void pause_allow(HANDLE process);
int pause_was_requested(void);
int pause_key_pressed(void);
void pause_now(void);
int pause_is_breakin(DWORD64 thread_start);
void session_detach(Debugger *dbg, DEBUG_EVENT *event, DWORD status);
void session_kill(Debugger *dbg, DEBUG_EVENT *event);

/* target.c: threads, registers, memory, call stack */
Thread *find_thread(Debugger *dbg, DWORD id);
void add_thread(Debugger *dbg, DWORD id, HANDLE handle);
void remove_thread(Debugger *dbg, DWORD id);
void suspend_other_threads(Debugger *dbg, DWORD keep);
void resume_threads(Debugger *dbg);
int registers_read(Debugger *dbg, DWORD thread_id, Registers *registers);
int registers_write(Debugger *dbg, DWORD thread_id, const Registers *registers);
const char *register_name(int bits, int index);
DWORD64 *register_slot(Registers *registers, const char *name, int bits);
void set_instruction_pointer(Debugger *dbg, DWORD thread_id, DWORD64 address);
int stack_addresses(Debugger *dbg, DWORD thread_id, DWORD64 *addresses, int max);
int stack_frame(Debugger *dbg, DWORD thread_id, int level, Registers *registers);
int memory_write(Debugger *dbg, DWORD64 address, const unsigned char *bytes, size_t size);

/* step.c: running on from a stop */
void step_prepare(Debugger *dbg, DWORD thread_id, int report);
void step_end(Debugger *dbg);
int plan_start(Debugger *dbg, DWORD thread_id, Action action); /* 0: cannot */
int plan_is_back(Debugger *dbg, DWORD thread_id);
int plan_advance(Debugger *dbg, DWORD thread_id, DWORD64 address);
void plan_cancel(Debugger *dbg);

/* breakpoints.c */
int breakpoint_add(Debugger *dbg, DWORD64 address);     /* number, or -1 */
Breakpoint *breakpoint_slot(Debugger *dbg);             /* a free one, or NULL */
void breakpoint_add_entry(Debugger *dbg);               /* a stop of our own */
int breakpoint_plant_into(Debugger *dbg, Breakpoint *bp, DWORD64 address);
void breakpoint_restart(Debugger *dbg);     /* the program is gone: keep places */
void breakpoint_remove_entry(Debugger *dbg);
int breakpoint_add_temporary(Debugger *dbg, DWORD64 address);
void breakpoint_remove_temporary(Debugger *dbg);
int breakpoint_delete(Debugger *dbg, int number);
Breakpoint *breakpoint_at(Debugger *dbg, DWORD64 address);
int breakpoint_is_gone(Debugger *dbg, DWORD64 address);
void breakpoint_remove_all(Debugger *dbg);
void breakpoint_forget(Debugger *dbg, DWORD64 start, DWORD64 size);
void breakpoint_plant(Debugger *dbg, const Breakpoint *bp);
void breakpoint_lift(Debugger *dbg, const Breakpoint *bp);
void breakpoint_mask(const Debugger *dbg, DWORD64 address,
                     unsigned char *bytes, size_t size);
void breakpoint_rewrite(Debugger *dbg, DWORD64 address,
                        const unsigned char *bytes, size_t size);

/* disasm.c */
typedef struct {
    DWORD64 address;
    int length;                 /* in bytes */
    int is_call;
    int is_jump;                /* an unconditional jmp */
    int is_repeat;              /* has a "rep" prefix */
    char text[320];             /* "call 0x140001000  <square>" */
} Instruction;

int disasm_at(Debugger *dbg, DWORD64 address, Instruction *out);
void disasm_print(Debugger *dbg, DWORD64 address, int count);

/* pe.c: reading a program or DLL file */
typedef struct {
    const unsigned char *data;
    size_t size;
    DWORD64 image_base;         /* the address it was linked for */
    int bits;                   /* 32 or 64 */
    size_t sections;            /* where the section headers start */
    int section_count;
    size_t symbols;             /* gcc's symbol table; 0 if stripped */
    size_t symbol_count;
    const char *strings;        /* the long names */
    size_t strings_size;
} PeFile;

int pe_open(PeFile *pe, const unsigned char *data, size_t size);
int pe_section(const PeFile *pe, int index, IMAGE_SECTION_HEADER *section);
const unsigned char *pe_find_section(const PeFile *pe, const char *name, size_t *size,
                                     DWORD *rva);

/* lines.c: which source line an address belongs to */
typedef struct {
    const char *file;           /* full path, as the compiler saw it */
    int line;
    int is_start;               /* the address is where this line begins */
} SourceLine;

void lines_add(const PeFile *pe, DWORD64 base);
void lines_remove(DWORD64 base);
void lines_clear(void);
int lines_at(HANDLE process, DWORD64 address, SourceLine *out);
int lines_find(HANDLE process, const char *file, int line, DWORD64 *address,
               int *found_line);
DWORD64 lines_body(HANDLE process, DWORD64 start, DWORD64 limit);   /* 0: unknown */

/* source.c */
void source_set_program(const char *path);
const char *source_name(const char *path);
int source_resolve(const char *path, char *found, size_t size);
int source_exists(const char *path);
int source_read_line(const char *path, int number, char *text, size_t size);
int source_list(const char *path, int first, int last, int current);

/* symbols.c */
void symbols_init(HANDLE process, int bits);
void symbols_add_module(HANDLE process, HANDLE file, DWORD64 base, int is_program);
void symbols_remove_module(HANDLE process, DWORD64 base);
DWORD64 symbols_module_size(HANDLE process, DWORD64 base);
int symbols_find(HANDLE process, const char *name, DWORD64 *address);
int symbols_find_all(HANDLE process, const char *name, DWORD64 *addresses, int max);
const char *symbols_function_name(DWORD64 address);   /* NULL: unknown */
int symbols_name(HANDLE process, DWORD64 address, char *name, size_t size);
DWORD64 symbols_function_start(DWORD64 address);      /* 0: unknown */
DWORD64 symbols_function_end(DWORD64 address);        /* 0: unknown */
void symbols_describe(HANDLE process, DWORD64 address, char *text, size_t size);
DWORD64 symbols_module_base(HANDLE process, const char *name);      /* 0: not in */
int symbols_module_of(HANDLE process, DWORD64 address, char *name, size_t size,
                      DWORD64 *base);
void symbols_close(HANDLE process);

/* modules.c: the program and DLLs that are loaded */
void modules_add(const char *path, DWORD64 base, DWORD size);
void modules_remove(DWORD64 base);
void modules_clear(void);
void modules_list(const Debugger *dbg);
void modules_show(const Debugger *dbg, const char *wanted, const char *filter);
int modules_range(const char *wanted, DWORD64 *base, DWORD *size);    /* 0: none */

/* find.c: "text" or bytes, then perhaps "in <module>" */
void find_in_memory(Debugger *dbg, const char *text);

/* rules.c: breakpoints that stop only when something is true, or only print */
int rule_parse(const char *text, int is_log, HitRule **rule, char *error, size_t size);
void rule_free(HitRule *rule);
void rule_describe(const HitRule *rule, char *text, size_t size);
const char *rule_kind(const HitRule *rule);   /* "breakpoint", "log point", "trace" */
int rule_check(Debugger *dbg, DWORD thread_id, int number, const HitRule *rule);

/* trace.c: what "trace" prints for each call */
typedef struct {
    const char *name, *module, *arguments;
} TraceSignature;
const TraceSignature *trace_signature(const char *name);      /* NULL: not known */
void trace_print(Debugger *dbg, DWORD thread_id, int number, const char *name, int at_entry,
                 const TraceSignature *signature);
int rule_set_trace(HitRule **rule, const char *name, int at_entry,
                   const TraceSignature *signature);

/* watch.c: stop when the program changes a value */
void watch_new_thread(Debugger *dbg, DWORD thread_id);
void watch_reapply(Debugger *dbg);
int watch_fired(Debugger *dbg, DWORD thread_id);
void watch_describe(const Breakpoint *bp, char *text, size_t size);
void watch_columns(const Breakpoint *bp, char *what, size_t what_size,
                   char *value, size_t value_size);
void watch_remove(Debugger *dbg, Breakpoint *bp);
void watch_check_scopes(Debugger *dbg);
void watch_refresh(Debugger *dbg);
void watch_forget(Debugger *dbg, DWORD64 start, DWORD64 size);
void watch_suspend(Breakpoint *bp);         /* keep only how to set it again */

/* commands.c */
Action commands_prompt(Debugger *dbg);
char *place_to_remember(Debugger *dbg, const char *where, DWORD64 address);
void commands_resolve_pending(Debugger *dbg, DWORD thread_id, int report);
int parse_address(Debugger *dbg, const char *text, DWORD64 *address);
void print_hit(Debugger *dbg, DWORD thread_id, const Breakpoint *bp);
void print_location(Debugger *dbg, DWORD64 address);
void print_registers(Debugger *dbg);
void print_stack(Debugger *dbg);

#endif
