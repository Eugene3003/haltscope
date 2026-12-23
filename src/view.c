/*
 * The debugger's side of the window. It runs on a thread of its own: at every
 * stop it gathers what the panels show, then waits for a command.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gui.h"
#include "vars.h"           /* includes haltscope.h */

#define CODE_BEFORE 12          /* instructions listed before the current one */
#define CODE_AFTER 40
#define MAX_FUNCTION 8192       /* how far back a listing may start, in bytes */
#define MAX_FRAMES 64
#define MEMORY_ROWS 32
#define MEMORY_WIDTH 8          /* bytes in a row: what fits the panel */

static char memory_where[256];  /* what the memory panel shows */
static Registers shown, resumed_with;   /* to mark what a run has changed */
static DWORD shown_thread, resumed_thread;

/* The variables shown, and those there were when the program last went on. */
typedef struct {
    char name[CELL_SIZE], value[CELL_SIZE];
} Seen;

static Seen seen[MAX_VARIABLES], before[MAX_VARIABLES];
static int seen_count, before_count;
static DWORD64 seen_function, before_function;
static int chosen_frame = -1;           /* whose variables; -1: the nearest there are */
static DWORD chosen_thread;

/* ---- tables ----------------------------------------------------------- */

static Row *add_row(Table *table)
{
    if (table->count == table->capacity) {
        int capacity = table->capacity ? table->capacity * 2 : 32;
        Row *rows = realloc(table->rows, (size_t)capacity * sizeof *rows);
        if (!rows)
            return NULL;
        table->rows = rows;
        table->capacity = capacity;
    }
    Row *row = &table->rows[table->count++];
    memset(row, 0, sizeof *row);
    return row;
}

static void set_cell(Row *row, int column, const char *format, ...)
    __attribute__((format(__printf__, 3, 4)));

static void set_cell(Row *row, int column, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(row->cells[column], CELL_SIZE, format, arguments);
    va_end(arguments);
}

/* "main+0x12" where possible, else the module and the offset in it. */
static void add_name(Debugger *dbg, Row *row, int column, DWORD64 address)
{
    char name[512];

    if (symbols_name(dbg->process, address, name, sizeof name)) {
        set_cell(row, column, "%s", name);
        return;
    }
    symbols_describe(dbg->process, address, name, sizeof name);
    const char *after_address = strchr(name, ' ');
    if (after_address)
        set_cell(row, column, "%s", after_address + 1);
}

/* "file.c:12", and where that file is, if the address has a source line. */
static void add_source(Debugger *dbg, Row *row, int column, DWORD64 address)
{
    SourceLine source;

    if (!lines_at(dbg->process, address, &source))
        return;
    set_cell(row, column, "%s:%d", source_name(source.file), source.line);
    if (source_resolve(source.file, row->path, sizeof row->path))
        row->line = source.line;
    else
        row->path[0] = '\0';
}

/* ---- the panels ------------------------------------------------------- */

/*
 * x86 cannot be read backwards, so a listing that shows what came before has
 * to start at the beginning of the function and count forwards.
 */
static DWORD64 listing_start(Debugger *dbg, DWORD64 ip)
{
    DWORD64 start = symbols_function_start(ip);
    DWORD64 behind[CODE_BEFORE];
    DWORD64 address = start;
    int count = 0;
    Instruction insn;

    if (!start || ip - start > MAX_FUNCTION)
        return ip;
    while (address < ip) {
        if (!disasm_at(dbg, address, &insn) || insn.length <= 0)
            return ip;
        behind[count++ % CODE_BEFORE] = address;
        address += (DWORD64)insn.length;
    }
    if (address != ip || !count)            /* out of step: do not guess */
        return ip;
    return count < CODE_BEFORE ? start : behind[count % CODE_BEFORE];
}

static void add_code(Debugger *dbg, View *view, DWORD64 ip)
{
    DWORD64 address = listing_start(dbg, ip);
    Instruction insn;

    for (int after = 0; after < CODE_AFTER && disasm_at(dbg, address, &insn);) {
        Row *row = add_row(&view->code);
        if (!row)
            return;
        row->address = address;
        row->flags = (address == ip ? ROW_CURRENT : 0) |
                     (breakpoint_at(dbg, address) ? ROW_BREAKPOINT : 0);
        set_cell(row, 0, "%0*llx", dbg->bits / 4, (unsigned long long)address);
        add_name(dbg, row, 1, address);
        set_cell(row, 2, "%.*s", CELL_SIZE - 1, insn.text);
        if (address >= ip)
            after++;
        address += (DWORD64)insn.length;
    }
}

static void add_register(Debugger *dbg, View *view, const char *name,
                         Registers *now, int compare)
{
    Row *row = add_row(&view->registers);
    DWORD64 value = *register_slot(now, name, dbg->bits);

    if (!row)
        return;
    set_cell(row, 0, "%s", name);
    set_cell(row, 1, "%0*llx", dbg->bits / 4, (unsigned long long)value);
    if (compare && value != *register_slot(&resumed_with, name, dbg->bits))
        row->flags = ROW_CHANGED;
}

static void add_registers(Debugger *dbg, View *view, Registers *now)
{
    int compare = resumed_thread == dbg->current_thread;
    const char *name;

    for (int i = 0; (name = register_name(dbg->bits, i)) != NULL; i++)
        add_register(dbg, view, name, now, compare);
    add_register(dbg, view, "efl", now, compare);
    shown = *now;
    shown_thread = dbg->current_thread;
}

static void add_stack(Debugger *dbg, View *view)
{
    DWORD64 frames[MAX_FRAMES];
    int count = stack_addresses(dbg, dbg->current_thread, frames, MAX_FRAMES);

    for (int i = 0; i < count; i++) {
        Row *row = add_row(&view->stack);
        if (!row)
            return;
        row->address = frames[i];
        set_cell(row, 0, "#%d", i);
        add_name(dbg, row, 1, frames[i]);
        /* callers hold the return address: the line is that of the call */
        add_source(dbg, row, 2, frames[i] - (i > 0));
        set_cell(row, 3, "%0*llx", dbg->bits / 4, (unsigned long long)frames[i]);
    }
}

static void add_threads(Debugger *dbg, View *view)
{
    for (size_t i = 0; i < dbg->thread_count; i++) {
        const Thread *thread = &dbg->threads[i];
        Registers registers;
        Row *row = add_row(&view->threads);

        if (!row)
            return;
        row->number = thread->number;
        row->flags = thread->id == dbg->current_thread ? ROW_CURRENT : 0;
        set_cell(row, 0, "%d", thread->number);
        set_cell(row, 1, "%lu", thread->id);
        if (registers_read(dbg, thread->id, &registers)) {
            add_name(dbg, row, 2, registers.ip);
            add_source(dbg, row, 3, registers.ip);
        }
    }
}

static void add_breakpoints(Debugger *dbg, View *view)
{
    for (int i = 0; i < MAX_BREAKPOINTS; i++) {
        const Breakpoint *bp = &dbg->breakpoints[i];
        int waiting = bp->state == BP_PENDING || bp->state == BP_PENDING_WATCH;
        char rule[CELL_SIZE];

        if (bp->state != BP_SET && bp->state != BP_WATCH && !waiting)
            continue;
        Row *row = add_row(&view->breakpoints);
        if (!row)
            return;
        row->number = i + 1;
        set_cell(row, 0, "%d", i + 1);
        rule_describe(bp->rule, rule, sizeof rule);
        if (waiting) {
            set_cell(row, 1, "%s%.150s", bp->state == BP_PENDING_WATCH ? "watch " : "",
                     bp->where);
            set_cell(row, 2, "waiting%s%.140s", *rule ? ", " : "", rule);
            continue;
        }
        if (bp->state == BP_WATCH) {
            watch_columns(bp, row->cells[1], CELL_SIZE, row->cells[2], CELL_SIZE);
        } else {
            /* F9 and a double click find a breakpoint by this: code only */
            row->address = bp->address;
            add_name(dbg, row, 1, bp->address);
            set_cell(row, 2, "%s", rule);
            add_source(dbg, row, 3, bp->address);
        }
        set_cell(row, 4, "%0*llx", dbg->bits / 4, (unsigned long long)bp->address);
    }
}

static void add_note(View *view, const char *first, const char *second)
{
    Row *row = add_row(&view->variables);
    if (row) {
        set_cell(row, 0, "%s", first);
        set_cell(row, 1, "%.150s", second);
    }
}

static void add_variable(Context *context, View *view, const Variable *variable,
                         int hidden, int compare, int settable)
{
    Row *row = add_row(&view->variables);
    const char *why = "";
    Value value;

    if (!row)
        return;
    row->number = settable && !hidden;
    set_cell(row, 0, "%s%s", variable->die.name, hidden ? " (hidden)" : "");
    if (variable_value(context, context->module, &variable->die, &value, &why)) {
        value_format(context, &value, row->cells[1], CELL_SIZE);
        type_format(&value.type, row->cells[2], CELL_SIZE);
    } else {
        set_cell(row, 1, "%s", why);
    }
    for (int i = 0; compare && i < before_count; i++)
        if (strcmp(before[i].name, row->cells[0]) == 0) {
            if (strcmp(before[i].value, row->cells[1]) != 0)
                row->flags = ROW_CHANGED;
            break;
        }
    if (seen_count < MAX_VARIABLES) {
        memcpy(seen[seen_count].name, row->cells[0], CELL_SIZE);
        memcpy(seen[seen_count++].value, row->cells[1], CELL_SIZE);
    }
}

/* The arguments and locals of one call: what "locals" prints. */
static void add_variables(Debugger *dbg, View *view)
{
    static Variable list[MAX_VARIABLES];
    Context context, nearest;

    if (chosen_thread != dbg->current_thread) {
        chosen_thread = dbg->current_thread;
        chosen_frame = -1;
    }
    seen_count = 0;
    seen_function = 0;
    if (!context_open(dbg, dbg->current_thread, chosen_frame, &context))
        return;
    if (!context.module) {
        add_note(view, "", "nothing is known about variables there (build with gcc -g -O0)");
        return;
    }
    if (context.level > 0) {
        Die function = context.function;
        char frame[32], name[CELL_SIZE];
        die_complete(context.module, &function);
        snprintf(frame, sizeof frame, "(frame #%d)", context.level);
        snprintf(name, sizeof name, "in %.150s", function.name ? function.name : "a caller");
        add_note(view, frame, name);
    }

    /* "set" looks in the nearest call: do not offer it for another one */
    int settable = context_open(dbg, dbg->current_thread, -1, &nearest) &&
                   nearest.level == context.level;
    seen_function = symbols_function_start(context.address);
    int compare = resumed_thread == dbg->current_thread && seen_function == before_function;
    int count = variables_list(&context, list, MAX_VARIABLES);
    if (!count)
        add_note(view, "", "no arguments or local variables");

    for (int arguments = 1; arguments >= 0; arguments--) {
        for (int i = 0; i < count; i++) {
            if (list[i].is_argument != arguments)
                continue;
            int hidden = 0;
            for (int j = 0; j < count && !hidden; j++)
                hidden = list[j].depth > list[i].depth &&
                         strcmp(list[j].die.name, list[i].die.name) == 0;
            add_variable(&context, view, &list[i], hidden, compare, settable);
        }
    }
}

static void add_memory(Debugger *dbg, View *view)
{
    DWORD64 address;

    if (!*memory_where)
        snprintf(memory_where, sizeof memory_where, "%s", dbg->bits == 64 ? "$rsp" : "$esp");
    if (!parse_address(dbg, memory_where, &address)) {
        Row *row = add_row(&view->memory);
        if (row)
            set_cell(row, 1, "unknown name or address: %.100s", memory_where);
        return;
    }
    for (int i = 0; i < MEMORY_ROWS; i++, address += MEMORY_WIDTH) {
        unsigned char bytes[MEMORY_WIDTH];
        char hex[3 * MEMORY_WIDTH + 1], text[MEMORY_WIDTH + 1];
        int used = 0;
        Row *row = add_row(&view->memory);

        if (!row)
            return;
        row->address = address;
        set_cell(row, 0, "%0*llx", dbg->bits / 4, (unsigned long long)address);
        if (!ReadProcessMemory(dbg->process, (const void *)(uintptr_t)address,
                               bytes, sizeof bytes, NULL)) {
            set_cell(row, 1, "(cannot be read)");
            return;
        }
        breakpoint_mask(dbg, address, bytes, sizeof bytes);
        for (int j = 0; j < MEMORY_WIDTH; j++) {
            used += snprintf(hex + used, sizeof hex - (size_t)used, "%s%02x",
                             j ? " " : "", bytes[j]);
            text[j] = bytes[j] >= 32 && bytes[j] < 127 ? (char)bytes[j] : '.';
        }
        text[MEMORY_WIDTH] = '\0';
        set_cell(row, 1, "%s", hex);
        set_cell(row, 2, "%s", text);
    }
}

/* The line the program is at; inside a DLL, that of its caller; else main. */
static void choose_source(Debugger *dbg, View *view)
{
    DWORD64 main_address;
    SourceLine source;

    for (int i = 0; i < view->stack.count; i++) {
        const Row *row = &view->stack.rows[i];
        if (row->path[0]) {
            snprintf(view->source_path, sizeof view->source_path, "%s", row->path);
            view->source_line = view->source_focus = row->line;
            return;
        }
    }
    if (symbols_find(dbg->process, "main", &main_address) &&
        lines_at(dbg->process, main_address, &source) &&
        source_resolve(source.file, view->source_path, sizeof view->source_path))
        view->source_focus = source.line;
    else
        view->source_path[0] = '\0';
}

static View *take_view(Debugger *dbg)
{
    View *view = calloc(1, sizeof *view);
    const Thread *thread = find_thread(dbg, dbg->current_thread);
    Registers registers;
    char where[512] = "?";

    if (!view)
        return NULL;
    if (registers_read(dbg, dbg->current_thread, &registers)) {
        symbols_describe(dbg->process, registers.ip, where, sizeof where);
        add_code(dbg, view, registers.ip);
        add_registers(dbg, view, &registers);
    }
    add_stack(dbg, view);
    add_threads(dbg, view);
    add_breakpoints(dbg, view);
    add_variables(dbg, view);
    add_memory(dbg, view);
    choose_source(dbg, view);
    snprintf(view->status, sizeof view->status, "%s in thread %d at %.400s",
             dbg->crashed ? "Crashed" : "Stopped", thread ? thread->number : 0, where);
    return view;
}

void view_free(View *view)
{
    if (!view)
        return;
    free(view->code.rows);
    free(view->registers.rows);
    free(view->stack.rows);
    free(view->threads.rows);
    free(view->breakpoints.rows);
    free(view->variables.rows);
    free(view->memory.rows);
    free(view);
}

/* ---- commands ---------------------------------------------------------- */

/* "12 D:\...\main.c", a click on a source line: the command that sets it. */
static int line_breakpoint(Debugger *dbg, const char *text, char *command, size_t size)
{
    char path[PATH_SIZE];
    int wanted, found, start = 0;
    DWORD64 address;

    if (sscanf(text, "%d %n", &wanted, &start) != 1 || !start)
        return 0;
    snprintf(path, sizeof path, "%s", text + start);
    if (!lines_find(dbg->process, path, wanted, &address, &found) &&
        !lines_find(dbg->process, source_name(path), wanted, &address, &found)) {
        say("there is no code at or after line %d of %s\n", wanted, source_name(path));
        return 0;
    }
    if (found != wanted)
        say("no code on line %d, using line %d\n", wanted, found);
    say("(hs) b %s:%d\n", source_name(path), found);
    snprintf(command, size, "b 0x%llx", (unsigned long long)address);
    return 1;
}

/*
 * What the prompt reads from. Lines starting with \1 are the window's own:
 * "m <where>" moves the memory panel, "f <n>" shows the variables of another
 * call, "l <line> <file>" sets a breakpoint.
 */
static int window_read(Debugger *dbg, char *line, size_t size)
{
    for (;;) {
        View *view = take_view(dbg);
        if (view)
            window_show(view);
        if (!window_next_command(line, size))
            return 0;
        if (line[0] != '\1') {
            say("(hs) %s\n", line);
            return 1;
        }
        if (line[1] == 'm')
            snprintf(memory_where, sizeof memory_where, "%s", line + 3);
        else if (line[1] == 'f')
            chosen_frame = atoi(line + 3);
        else if (line[1] == 'l' && line_breakpoint(dbg, line + 3, line, size))
            return 1;
    }
}

static void window_resumed(void)
{
    resumed_with = shown;
    resumed_thread = shown_thread;
    memcpy(before, seen, (size_t)seen_count * sizeof *seen);
    before_count = seen_count;
    before_function = seen_function;
    chosen_frame = -1;
    window_running();
}

int gui_session(const Request *request)
{
    static const Frontend frontend = { window_output, window_read, window_resumed };

    ui_use(&frontend);
    if (request->process_id)
        return debugger_attach(request->process_id);
    return debugger_run(request->program, request->command_line, request->stop_at_start);
}

void gui_pause(void)
{
    pause_now();
}
