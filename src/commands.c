/* The (hs) prompt: what you can do while the program is stopped. */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vars.h"

#define MAX_DUMP 4096
#define MAX_FRAMES 64
#define MAX_LISTING 500

#define MAX_SAME_NAME 8         /* functions one "b name" puts breakpoints on */

static const char HELP[] =
    "  b <where>      set a breakpoint: name, name+offset, file.c:line or 0x address\n"
    "                 \"b <where> if i > 3\" stops only when that is true\n"
    "  log <where> .. print values and run on, for example log square x\n"
    "  trace <func>   print each call and its arguments, for example trace CreateFileW\n"
    "  bl             list breakpoints\n"
    "  d <number>     delete a breakpoint or watchpoint\n"
    "  watch <what>   stop when a variable, or an address, gets another value\n"
    "  c              continue\n"
    "  s, n           step one source line: into calls (s) or over them (n)\n"
    "  si, ni         step one instruction: into calls (si) or over them (ni)\n"
    "  finish         run until this function returns\n"
    "  r              show registers\n"
    "  x <where> [n]  show n bytes of memory (64 if omitted), for example x $rsp\n"
    "  u [where] [n]  show n instructions of assembly, from here if omitted\n"
    "  l [where]      show source lines around here or <where>\n"
    "  bt             show the call stack\n"
    "  t [number]     list the threads, or look at another one\n"
    "  w <where> <b>  write hex bytes into memory\n"
    "  find <what>    search memory: find \"text\", or find 48 8b ?? 5d\n"
    "  p <expression> show a variable or an expression, for example p list->next\n"
    "  locals [frame] show the arguments and local variables\n"
    "  set <x> <v>    change a variable or a register, for example set count 10\n"
    "  restart        end the program and start it again, keeping breakpoints\n"
    "  lm [dll] [..]  list the loaded DLLs, or one's imports and exports\n"
    "  detach         let the program run on without haltscope\n"
    "  q              end the program and quit (an attached one is let go)\n"
    "  h              show this help\n"
    "While the program runs, Ctrl+C pauses it.\n";

/* ---- reading what the user typed -------------------------------------- */

static int parse_number(const char *text, DWORD64 *value)
{
    char *end;
    if (!isdigit((unsigned char)*text))
        return 0;
    *value = strtoull(text, &end, 0);
    return *end == '\0';
}

static int register_value(Debugger *dbg, const char *name, DWORD64 *value)
{
    Registers registers;
    if (!registers_read(dbg, dbg->current_thread, &registers))
        return 0;

    const DWORD64 *slot = register_slot(&registers, name, dbg->bits);
    if (slot)
        *value = *slot;
    return slot != NULL;
}

/* "file.c:12" */
static int parse_line_address(Debugger *dbg, const char *text, const char *colon,
                              DWORD64 *address)
{
    char file[512];
    DWORD64 line;
    int found_line;
    size_t length = (size_t)(colon - text);

    if (length == 0 || length >= sizeof file || !parse_number(colon + 1, &line) ||
        line > 0x7FFFFFFF)
        return 0;
    memcpy(file, text, length);
    file[length] = '\0';
    if (!lines_find(dbg->process, file, (int)line, address, &found_line))
        return 0;
    if (found_line != (int)line)
        say("no code on line %d, using line %d\n", (int)line, found_line);
    return 1;
}

/* "main", "main+0x10", "file.c:12", "0x7ff6a1b21000" or "$rsp+8" */
int parse_address(Debugger *dbg, const char *text, DWORD64 *address)
{
    char name[4096];            /* a C++ template name can be very long */
    DWORD64 offset = 0;
    const char *plus = strrchr(text, '+');
    if (plus && !isdigit((unsigned char)plus[1]))
        plus = NULL;                /* part of a name, as in operator+ */
    size_t length = plus ? (size_t)(plus - text) : strlen(text);
    int found;

    const char *colon = strrchr(text, ':');
    if (colon && isdigit((unsigned char)colon[1]))
        return parse_line_address(dbg, text, colon, address);

    if (length == 0 || length >= sizeof name)
        return 0;
    memcpy(name, text, length);
    name[length] = '\0';
    if (plus && !parse_number(plus + 1, &offset))
        return 0;

    if (name[0] == '$')
        found = register_value(dbg, name + 1, address);
    else if (isdigit((unsigned char)name[0]))
        found = parse_number(name, address);
    else
        found = symbols_find(dbg->process, name, address);

    if (found)
        *address += offset;
    return found;
}

/* ---- showing things ---------------------------------------------------- */

static void print_source_line(const SourceLine *source)
{
    char text[256];

    say("    %s:%d", source_name(source->file), source->line);
    if (source_read_line(source->file, source->line, text, sizeof text))
        say("    %s", text + strspn(text, " \t"));
    say("\n");
}

/* Where the program is, the instruction there and the source line. */
void print_location(Debugger *dbg, DWORD64 address)
{
    char where[512];
    Instruction insn;
    SourceLine source;

    symbols_describe(dbg->process, address, where, sizeof where);
    if (disasm_at(dbg, address, &insn))
        say("%s:  %s\n", where, insn.text);
    else
        say("%s\n", where);
    if (lines_at(dbg->process, address, &source))
        print_source_line(&source);
}

/* "breakpoint 1 hit: ", naming the thread if it is not the first one. */
void print_hit(Debugger *dbg, DWORD thread_id, const Breakpoint *bp)
{
    const Thread *thread = find_thread(dbg, thread_id);

    say("breakpoint %d hit", (int)(bp - dbg->breakpoints) + 1);
    if (thread && thread->number != 1)
        say(" in thread %d", thread->number);
    say(": ");
}

void print_registers(Debugger *dbg)
{
    Registers registers;
    int digits = dbg->bits / 4;
    const char *name;

    if (!registers_read(dbg, dbg->current_thread, &registers)) {
        say("cannot read the registers\n");
        return;
    }
    for (int i = 0; (name = register_name(dbg->bits, i)) != NULL; i++)
        say("  %-3s %0*llx%s", name, digits,
            (unsigned long long)*register_slot(&registers, name, dbg->bits),
            i % 3 == 2 ? "\n" : "");
    say("  efl %0*llx\n", digits, (unsigned long long)registers.flags);
}

/* The chain of callers, newest first. */
void print_stack(Debugger *dbg)
{
    DWORD64 frames[MAX_FRAMES];
    int count = stack_addresses(dbg, dbg->current_thread, frames, MAX_FRAMES);

    for (int i = 0; i < count; i++) {
        char where[512];
        SourceLine source;

        symbols_describe(dbg->process, frames[i], where, sizeof where);
        say("  #%d %s", i, where);
        /* callers hold the return address: the line is that of the call before it */
        if (lines_at(dbg->process, frames[i] - (i > 0), &source))
            say(" at %s:%d", source_name(source.file), source.line);
        say("\n");
    }
}

static void print_memory(Debugger *dbg, DWORD64 address, size_t count)
{
    for (size_t done = 0; done < count; done += 16) {
        unsigned char bytes[16];
        size_t n = count - done < 16 ? count - done : 16;
        DWORD64 line = address + done;

        if (!ReadProcessMemory(dbg->process, (const void *)(uintptr_t)line, bytes, n, NULL)) {
            say("cannot read memory at 0x%llx\n", (unsigned long long)line);
            return;
        }
        breakpoint_mask(dbg, line, bytes, n);

        char text[128];
        int used = snprintf(text, sizeof text, "0x%0*llx ", dbg->bits / 4,
                            (unsigned long long)line);
        for (size_t i = 0; i < 16; i++) {
            const char *gap = i == 8 ? " " : "";
            if (i < n)
                used += snprintf(text + used, sizeof text - (size_t)used, "%s %02x", gap, bytes[i]);
            else
                used += snprintf(text + used, sizeof text - (size_t)used, "%s   ", gap);
        }
        used += snprintf(text + used, sizeof text - (size_t)used, "  |");
        for (size_t i = 0; i < n; i++)
            text[used++] = bytes[i] >= 32 && bytes[i] < 127 ? (char)bytes[i] : '.';
        text[used] = '\0';
        say("%s|\n", text);
    }
}

static void list_breakpoints(Debugger *dbg)
{
    int shown = 0;
    for (int i = 0; i < MAX_BREAKPOINTS; i++) {
        const Breakpoint *bp = &dbg->breakpoints[i];
        if (bp->state == BP_PENDING || bp->state == BP_PENDING_WATCH) {
            char rule[600];
            rule_describe(bp->rule, rule, sizeof rule);
            say("  %d  %s%s, waiting%s%s\n", i + 1,
                bp->state == BP_PENDING_WATCH ? "watch " : "", bp->where,
                *rule ? ", " : "", rule);
            shown++;
        }
        if (bp->state == BP_WATCH) {
            char what[600];
            watch_describe(bp, what, sizeof what);
            say("  %d  watch %s\n", i + 1, what);
            shown++;
        }
        if (bp->state != BP_SET)
            continue;
        char where[512], rule[600];
        symbols_describe(dbg->process, bp->address, where, sizeof where);
        rule_describe(bp->rule, rule, sizeof rule);
        say("  %d  %s%s%s\n", i + 1, where, *rule ? ", " : "", rule);
        shown++;
    }
    if (!shown)
        say("no breakpoints\n");
}

static void list_threads(Debugger *dbg)
{
    for (size_t i = 0; i < dbg->thread_count; i++) {
        const Thread *thread = &dbg->threads[i];
        Registers registers;
        SourceLine source;
        char where[512] = "?";
        int known = registers_read(dbg, thread->id, &registers);

        if (known)
            symbols_describe(dbg->process, registers.ip, where, sizeof where);
        say("%c %2d  id %-6lu %s",
               thread->id == dbg->current_thread ? '*' : ' ',
               thread->number, thread->id, where);
        if (known && lines_at(dbg->process, registers.ip, &source))
            say(" at %s:%d", source_name(source.file), source.line);
        say("\n");
    }
}

/* "t" lists the threads; "t 2" looks at another one. */
static void show_threads(Debugger *dbg, const char *wanted)
{
    DWORD64 number;
    Registers registers;

    if (!wanted) {
        list_threads(dbg);
        return;
    }
    if (parse_number(wanted, &number)) {
        for (size_t i = 0; i < dbg->thread_count; i++) {
            if ((DWORD64)dbg->threads[i].number != number)
                continue;
            dbg->current_thread = dbg->threads[i].id;
            if (registers_read(dbg, dbg->current_thread, &registers)) {
                say("thread %d: ", dbg->threads[i].number);
                print_location(dbg, registers.ip);
            }
            return;
        }
    }
    say("there is no thread %s (t lists them)\n", wanted);
}

/* A number, a negative number, or anything parse_address understands. */
static int parse_value(Debugger *dbg, const char *text, DWORD64 *value)
{
    if (text[0] == '-' && parse_number(text + 1, value)) {
        *value = 0 - *value;
        return 1;
    }
    return parse_address(dbg, text, value);
}

/* ---- variables --------------------------------------------------------- */

/* Where variables are looked for: says so when that is not where we are. */
static int open_context(Debugger *dbg, int level, Context *context)
{
    if (!context_open(dbg, dbg->current_thread, level, context))
        return 0;
    if (level < 0 && context->level > 0) {
        Die function = context->function;
        die_complete(context->module, &function);
        say("(in %s, frame #%d)\n", function.name ? function.name : "a caller",
            context->level);
    }
    return 1;
}

static void show_expression(Debugger *dbg, const char *text)
{
    char error[512], shown[2048];
    Context context;
    Value value;

    if (!*text) {
        say("usage: p <expression>, for example p list->value\n");
        return;
    }
    Expr *expr = expr_parse(text, error, sizeof error);
    if (!expr) {
        say("%s\n", error);
        return;
    }
    if (!open_context(dbg, -1, &context)) {
        say("cannot read the registers\n");
    } else if (!expr_evaluate(&context, expr, &value, error, sizeof error)) {
        say("%s\n", error);
    } else {
        value_format(&context, &value, shown, sizeof shown);
        say("%s = %s\n", text, shown);
    }
    expr_free(expr);
}

static void show_variable(Context *context, const Variable *variable, int hidden)
{
    char shown[2048];
    const char *why = "";
    Value value;

    if (variable_value(context, context->module, &variable->die, &value, &why)) {
        value_format(context, &value, shown, sizeof shown);
        say("  %s = %s%s\n", variable->die.name, shown,
            hidden ? "   (hidden by an inner one)" : "");
    } else {
        say("  %s: %s\n", variable->die.name, why);
    }
}

/* "locals", or "locals 2" for those of a caller. */
static void show_locals(Debugger *dbg, const char *which)
{
    static Variable list[MAX_VARIABLES];
    DWORD64 wanted = 0;
    Context context;

    if (which && (!parse_number(which, &wanted) || wanted >= MAX_STACK)) {
        say("usage: locals [number of a frame, as bt shows it]\n");
        return;
    }
    if (!open_context(dbg, which ? (int)wanted : -1, &context)) {
        say("there is no frame %s (bt lists them)\n", which ? which : "0");
        return;
    }
    if (!context.module) {
        say("nothing is known about variables there (build with gcc -g -O0)\n");
        return;
    }
    int count = variables_list(&context, list, MAX_VARIABLES);
    if (!count)
        say("no arguments or local variables\n");
    for (int arguments = 1; arguments >= 0; arguments--) {
        int shown = 0;
        for (int i = 0; i < count; i++) {
            if (list[i].is_argument != arguments)
                continue;
            if (!shown++)
                say("%s:\n", arguments ? "arguments" : "locals");
            int hidden = 0;
            for (int j = 0; j < count && !hidden; j++)
                hidden = list[j].depth > list[i].depth &&
                         strcmp(list[j].die.name, list[i].die.name) == 0;
            show_variable(&context, &list[i], hidden);
        }
    }
}

/* The "=" of an assignment, not one of ==, != and the like. NULL if none. */
static char *assignment_sign(char *text)
{
    char quote = 0;

    for (char *at = text; *at; at++) {
        if (quote) {
            if (*at == '\\' && at[1])
                at++;
            else if (*at == quote)
                quote = 0;
        } else if (*at == '\'' || *at == '"') {
            quote = *at;
        } else if (*at == '=') {
            if (at[1] == '=')
                at++;
            else if (at == text || !strchr("!<>", at[-1]))
                return at;
        }
    }
    return NULL;
}

/* A register takes a number, an expression or anything "b" understands. */
static void set_register(Context *context, const char *name, const char *text)
{
    Debugger *dbg = context->dbg;
    Registers registers;
    char error[256] = "";
    uint64_t number = 0;
    DWORD64 value = 0;
    Value result;

    Expr *expr = expr_parse(text, error, sizeof error);
    int ok = expr && expr_evaluate(context, expr, &result, error, sizeof error) &&
             value_number(context, &result, &number, error, sizeof error);
    expr_free(expr);
    if (ok) {
        value = number;
    } else if (!parse_value(dbg, text, &value)) {
        say("unknown value: %s\n", text);
        return;
    }
    if (!registers_read(dbg, dbg->current_thread, &registers))
        return;
    DWORD64 *slot = register_slot(&registers, name, dbg->bits);
    if (dbg->bits == 32)
        value &= 0xFFFFFFFFu;
    *slot = value;
    if (registers_write(dbg, dbg->current_thread, &registers))
        say("%s = 0x%llx\n", name, (unsigned long long)value);
    else
        say("cannot set %s\n", name);
}

static void set_variable(Context *context, const char *target, const char *text)
{
    char error[512] = "", shown[2048];
    Value to, from;
    Expr *left = expr_parse(target, error, sizeof error);
    Expr *right = left ? expr_parse(text, error, sizeof error) : NULL;

    if (left && right &&
        expr_evaluate(context, left, &to, error, sizeof error) &&
        expr_evaluate(context, right, &from, error, sizeof error) &&
        value_write(context, &to, &from, error, sizeof error) &&
        expr_evaluate(context, left, &to, error, sizeof error)) {
        value_format(context, &to, shown, sizeof shown);
        say("%s = %s\n", target, shown);
    } else {
        say("%s\n", error);
    }
    expr_free(left);
    expr_free(right);
}

/* "set rax 5", "set count 10", "set p->x = y + 1". Changes the text given. */
static void set_value(Debugger *dbg, char *rest)
{
    char *value = assignment_sign(rest);
    Context context;
    Registers registers;
    const char *why;
    Value found;

    if (!value)
        value = rest + strcspn(rest, " \t");
    if (*value)
        *value++ = '\0';
    value += strspn(value, " \t");
    for (size_t n = strlen(rest); n && (rest[n - 1] == ' ' || rest[n - 1] == '\t'); n--)
        rest[n - 1] = '\0';
    if (!*rest || !*value) {
        say("usage: set <variable or register> <value>\n");
        return;
    }
    if (!open_context(dbg, -1, &context) ||
        !registers_read(dbg, dbg->current_thread, &registers)) {
        say("cannot read the registers\n");
        return;
    }
    /* "$rax" is the register; so is "rax", unless a variable has that name */
    const char *name = rest + (*rest == '$');
    if (register_slot(&registers, name, dbg->bits) &&
        (*rest == '$' || (!variable_find_local(&context, name, &found, &why) &&
                           !variable_find_global(&context, name, &found, &why))))
        set_register(&context, name, value);
    else
        set_variable(&context, rest, value);
    watch_refresh(dbg);
}

static void set_watchpoint(Debugger *dbg, const char *what)
{
    Context context;
    char text[600];

    if (!*what) {
        say("usage: watch <variable>, or watch <address> [1, 2, 4 or 8 bytes]\n");
    } else if (!open_context(dbg, -1, &context)) {
        say("cannot read the registers\n");
    } else {
        int number = watch_add(&context, what, NULL);
        if (number > 0) {
            watch_describe(&dbg->breakpoints[number - 1], text, sizeof text);
            say("watchpoint %d: %s\n", number, text);
        }
    }
}

/* "w <where> 90 90": byte is the first of them, strtok has the rest. */
static void write_memory(Debugger *dbg, const char *where, const char *byte)
{
    unsigned char bytes[64];
    size_t count = 0;
    DWORD64 address;

    if (!where || !byte) {
        say("usage: w <address> <hex bytes>, for example w $rsp 41 42\n");
        return;
    }
    if (!parse_address(dbg, where, &address)) {
        say("unknown name or address: %s\n", where);
        return;
    }
    for (; byte; byte = strtok(NULL, " \t\r\n")) {
        size_t length = strlen(byte);
        if (count == sizeof bytes || length > 2 ||
            strspn(byte, "0123456789abcdefABCDEF") != length) {
            say("bytes are one or two hex digits each, %d at most\n",
                   (int)sizeof bytes);
            return;
        }
        bytes[count++] = (unsigned char)strtoul(byte, NULL, 16);
    }
    if (memory_write(dbg, address, bytes, count)) {
        watch_refresh(dbg);
        print_memory(dbg, address, count);
    }
    else
        say("cannot write memory at 0x%llx\n", (unsigned long long)address);
}

/* The address given, or where the current thread is if none was. */
static int address_or_here(Debugger *dbg, const char *where, DWORD64 *address)
{
    Registers registers;

    if (where) {
        if (parse_address(dbg, where, address))
            return 1;
        say("unknown name or address: %s\n", where);
        return 0;
    }
    if (!registers_read(dbg, dbg->current_thread, &registers))
        return 0;
    *address = registers.ip;
    return 1;
}

/* ---- the prompt ------------------------------------------------------- */

static int is(const char *command, const char *shorter, const char *longer)
{
    return strcmp(command, shorter) == 0 || strcmp(command, longer) == 0;
}

/* Is this a command that lets the program run again? */
static int is_move(const char *command, Action *action)
{
    static const struct { const char *shorter, *longer; Action action; } moves[] = {
        {"c",   "continue", ACTION_CONTINUE},
        {"s",   "step",     ACTION_STEP},
        {"n",   "next",     ACTION_NEXT},
        {"si",  "stepi",    ACTION_STEP_INSTRUCTION},
        {"ni",  "nexti",    ACTION_NEXT_INSTRUCTION},
        {"fin", "finish",   ACTION_FINISH},
    };

    for (size_t i = 0; i < sizeof moves / sizeof *moves; i++) {
        if (is(command, moves[i].shorter, moves[i].longer)) {
            *action = moves[i].action;
            return 1;
        }
    }
    return 0;
}

/*
 * "b square" means: stop when square has set itself up, so that its arguments
 * can be seen. "b square+0" is the very first instruction.
 */
static DWORD64 skip_prologue(Debugger *dbg, const char *where, DWORD64 address)
{
    const char *colon = strrchr(where, ':');
    const char *plus = strrchr(where, '+');
    if (*where == '$' || *where == '@' || isdigit((unsigned char)*where) ||
        (plus && isdigit((unsigned char)plus[1])) ||
        (colon && isdigit((unsigned char)colon[1])) ||
        symbols_function_start(address) != address)
        return address;

    DWORD64 body = lines_body(dbg->process, address, symbols_function_end(address));
    if (!body)
        return address;

    /* MinGW's main first calls a set-up function: that is not your code yet */
    Instruction insn;
    if (disasm_at(dbg, body, &insn) && insn.is_call && strstr(insn.text, "<__main>"))
        body += (DWORD64)insn.length;
    return body;
}

/*
 * What to look up to find a place again in another run of the program, where it
 * may be loaded somewhere else. A bare address is kept as "@module+offset";
 * NULL if it is in no module, and so cannot be found again.
 */
char *place_to_remember(Debugger *dbg, const char *where, DWORD64 address)
{
    const char *colon = strrchr(where, ':');
    if ((colon && isdigit((unsigned char)colon[1])) ||
        (*where != '$' && !isdigit((unsigned char)*where)))
        return strdup(where);       /* a name or a source line: it stays true */

    char module[128], text[160];
    DWORD64 base;
    if (!symbols_module_of(dbg->process, address, module, sizeof module, &base))
        return NULL;
    snprintf(text, sizeof text, "@%s+0x%llx", module, (unsigned long long)(address - base));
    return strdup(text);
}

/* "breakpoint 1 at ...", once it is in. */
static void say_breakpoint(Debugger *dbg, int number)
{
    const Breakpoint *bp = &dbg->breakpoints[number - 1];
    char text[600];
    SourceLine source;

    symbols_describe(dbg->process, bp->address, text, sizeof text);
    say("%s %d at %s", rule_kind(bp->rule), number, text);
    if (lines_at(dbg->process, bp->address, &source))
        say(" at %s:%d", source_name(source.file), source.line);
    rule_describe(bp->rule, text, sizeof text);
    say("%s%s\n", *text ? ", " : "", text);
}

/* Where a remembered place is in this run. 0: not there, or not yet. */
static int find_place(Debugger *dbg, const char *where, DWORD64 *address)
{
    if (*where != '@') {
        if (!parse_address(dbg, where, address))
            return 0;
        *address = skip_prologue(dbg, where, *address);
        return 1;
    }
    char module[128];
    DWORD64 offset;
    const char *plus = strrchr(where, '+');
    if (!plus || (size_t)(plus - where) > sizeof module || !parse_number(plus + 1, &offset))
        return 0;
    snprintf(module, sizeof module, "%.*s", (int)(plus - where - 1), where + 1);
    DWORD64 base = symbols_module_base(dbg->process, module);
    *address = base + offset;
    return base != 0;
}

/* A watchpoint waiting: set it if what it names can be had now. */
static void resolve_watch(Debugger *dbg, DWORD thread_id, int number, int report)
{
    Breakpoint *bp = &dbg->breakpoints[number - 1];
    char text[700], error[512] = "its module is not loaded", described[600];
    Context context = { .dbg = dbg, .thread = thread_id };
    DWORD64 address;
    int ready = 0;

    if (*bp->where == '@') {
        ready = find_place(dbg, bp->where, &address);
        snprintf(text, sizeof text, "0x%llx %d", (unsigned long long)address,
                 bp->watch_size);
    } else {
        Value value;
        if (bp->watch_size)
            snprintf(text, sizeof text, "%s %d", bp->where, bp->watch_size);
        else
            snprintf(text, sizeof text, "%s", bp->where);
        /* try it quietly first: a variable in a DLL may not be there yet */
        Expr *expr = expr_parse(bp->where, error, sizeof error);
        ready = expr && registers_read(dbg, thread_id, &context.registers) &&
                expr_evaluate(&context, expr, &value, error, sizeof error);
        expr_free(expr);
    }
    if (!ready) {
        if (report)
            say("watchpoint %d waits: %s\n", number, error);
        return;
    }
    if (watch_add(&context, text, bp) < 0) {
        say("watchpoint %d cannot be set again\n", number);
        free(bp->where);
        bp->where = NULL;
        bp->state = BP_DELETED;
        return;
    }
    watch_describe(bp, described, sizeof described);
    say("watchpoint %d: %s\n", number, described);
}

/*
 * Sets the breakpoints and watchpoints that are waiting for their place: at the
 * start of a restarted program, and when a DLL arrives. With report, says why
 * one must go on waiting.
 */
void commands_resolve_pending(Debugger *dbg, DWORD thread_id, int report)
{
    for (int i = 0; i < MAX_BREAKPOINTS; i++) {
        Breakpoint *bp = &dbg->breakpoints[i];
        DWORD64 address;

        if (bp->state == BP_PENDING_WATCH) {
            resolve_watch(dbg, thread_id, i + 1, report);
        } else if (bp->state != BP_PENDING) {
            continue;
        } else if (!find_place(dbg, bp->where, &address)) {
            if (report)
                say("%s %d waits: there is no %s yet\n", rule_kind(bp->rule), i + 1, bp->where);
        } else if (breakpoint_plant_into(dbg, bp, address)) {
            say_breakpoint(dbg, i + 1);
        }
    }
}

/* One breakpoint, to be found again by "where". Takes over the rule. */
static void plant(Debugger *dbg, const char *where, DWORD64 address, HitRule *rule)
{
    int number = breakpoint_add(dbg, address);
    if (number < 0) {
        rule_free(rule);
        return;
    }
    Breakpoint *bp = &dbg->breakpoints[number - 1];
    bp->rule = rule;
    free(bp->where);
    bp->where = place_to_remember(dbg, where, address);
    say_breakpoint(dbg, number);
}

/* The same, past the prologue; "rest" is the condition and what a log prints. */
static void add_breakpoint(Debugger *dbg, const char *where, DWORD64 address,
                           const char *rest, int is_log)
{
    char error[512];
    HitRule *rule;

    if (!rule_parse(rest, is_log, &rule, error, sizeof error)) {
        say("%s\n", error);
        return;
    }
    plant(dbg, where, skip_prologue(dbg, where, address), rule);
}

/*
 * Where the place ends in "b <place> if ...": at the first space, but not at one
 * inside the <> or () of a C++ name, or in "operator new".
 */
static char *end_of_place(char *text)
{
    int depth = 0;
    char *at = text;

    while (*at && (depth > 0 || !isspace((unsigned char)*at))) {
        if ((at == text || at[-1] == ':') && strncmp(at, "operator", 8) == 0 &&
            !isalnum((unsigned char)at[8]) && at[8] != '_') {
            at += 8;
            size_t signs = strspn(at, "<>=-+*/%^&|!~,");
            at += signs;                            /* operator<< and friends */
            if (strncmp(at, "()", 2) == 0) {
                at += 2;
            } else if (!signs) {        /* "operator new", "operator bool" */
                char *word = at + strspn(at, " ");
                if (word != at && *word && strncmp(word, "if ", 3) != 0)
                    at = word;
            }
            continue;
        }
        if (*at == '<' || *at == '(')
            depth++;
        else if ((*at == '>' || *at == ')') && depth > 0)
            depth--;
        at++;
    }
    return at;
}

/*
 * "b <where> [if <condition>]" and "log <where> [values] [if <condition>]".
 * Changes the text given. A C++ name may stand for several functions: each gets
 * its own breakpoint.
 */
static void set_breakpoint(Debugger *dbg, char *where, int is_log)
{
    DWORD64 address, found[MAX_SAME_NAME];
    int count = 0;

    char *rest = end_of_place(where);
    if (*rest)
        *rest++ = '\0';
    if (!*where) {
        say(is_log ? "usage: log <where> [value, ...] [if <condition>]\n"
                   : "usage: b <name or address> [if <condition>]\n");
        return;
    }
    const char *colon = strrchr(where, ':'), *plus = strrchr(where, '+');
    if (*where != '$' && !isdigit((unsigned char)*where) &&
        !(colon && isdigit((unsigned char)colon[1])) &&
        !(plus && isdigit((unsigned char)plus[1])))
        count = symbols_find_all(dbg->process, where, found, MAX_SAME_NAME);

    if (count > 1) {
        for (int i = 0; i < count && i < MAX_SAME_NAME; i++) {
            const char *whole = symbols_function_name(found[i]);
            add_breakpoint(dbg, whole ? whole : where, found[i], rest, is_log);
        }
        if (count > MAX_SAME_NAME)
            say("%d functions answer to %s; only the first %d got a breakpoint\n", count,
                where, MAX_SAME_NAME);
    } else if (!parse_address(dbg, where, &address)) {
        say("unknown name or address: %s\n", where);
    } else {
        add_breakpoint(dbg, where, address, rest, is_log);
    }
}

/* A trace at "address", for the function called "name". */
static void add_trace(Debugger *dbg, const char *where, DWORD64 address, const char *condition,
                      const char *name, int at_entry, const TraceSignature *signature)
{
    char error[512];
    HitRule *rule;

    if (!rule_parse(condition, 0, &rule, error, sizeof error))
        say("%s\n", error);
    else if (!rule_set_trace(&rule, name, at_entry, signature))
        say("out of memory\n");
    else
        plant(dbg, where, address, rule);
}

/* A trace for a function whose DLL the program has not loaded yet. */
static void add_waiting_trace(Debugger *dbg, const char *where, const char *condition,
                              const TraceSignature *signature)
{
    char error[512];
    HitRule *rule;
    Breakpoint *bp = breakpoint_slot(dbg);

    if (!bp) {
        say("too many breakpoints (%d at most)\n", MAX_BREAKPOINTS);
    } else if (!rule_parse(condition, 0, &rule, error, sizeof error)) {
        say("%s\n", error);
    } else if (!rule_set_trace(&rule, signature->name, 1, signature)) {
        say("out of memory\n");
    } else {
        *bp = (Breakpoint){ .state = BP_PENDING, .rule = rule, .where = strdup(where) };
        say("trace %d waits for %s to be loaded\n", (int)(bp - dbg->breakpoints) + 1,
            signature->module);
    }
}

/*
 * "trace <function> [if <condition>]". A function of the program's own is
 * followed by its arguments' names, a Windows one by what the table says.
 * Changes the text given.
 */
static void set_trace(Debugger *dbg, char *what)
{
    DWORD64 address, found[MAX_SAME_NAME];

    char *rest = end_of_place(what);
    if (*rest)
        *rest++ = '\0';
    if (!*what) {
        say("usage: trace <function> [if <condition>], for example trace CreateFileW\n");
        return;
    }
    const char *mark = strchr(what, '!');
    const TraceSignature *signature = trace_signature(mark ? mark + 1 : what);
    int count = symbols_find_all(dbg->process, what, found, MAX_SAME_NAME);

    if (count && symbols_function_start(found[0]) == found[0]) {    /* its own */
        for (int i = 0; i < count && i < MAX_SAME_NAME; i++) {
            const char *name = count > 1 ? symbols_function_name(found[i]) : what;
            DWORD64 body = skip_prologue(dbg, name, found[i]);
            add_trace(dbg, name, body, rest, name, body == found[i], NULL);
        }
    } else if (signature) {
        /* where the work is done: calls through other DLLs arrive there too */
        char where[256];
        if (mark)
            snprintf(where, sizeof where, "%s", what);
        else
            snprintf(where, sizeof where, "%s!%s", signature->module, signature->name);
        if (symbols_find(dbg->process, where, &address))
            add_trace(dbg, where, address, rest, signature->name, 1, signature);
        else if (!symbols_module_base(dbg->process, signature->module))
            add_waiting_trace(dbg, where, rest, signature);
        else if (parse_address(dbg, what, &address))
            add_trace(dbg, what, address, rest, signature->name, 1, signature);
        else
            say("unknown name: %s\n", what);
    } else if (parse_address(dbg, what, &address)) {
        add_trace(dbg, what, address, rest, what, symbols_function_start(address) == address,
                  NULL);
    } else {
        say("unknown name: %s\n", what);
    }
}

static void show_memory(Debugger *dbg, const char *where, const char *length)
{
    DWORD64 address, count = 64;
    if (!where) {
        say("usage: x <address> [bytes]\n");
    } else if (!parse_address(dbg, where, &address)) {
        say("unknown name or address: %s\n", where);
    } else if (length && (!parse_number(length, &count) || count == 0 || count > MAX_DUMP)) {
        say("the length must be 1 to %d\n", MAX_DUMP);
    } else {
        print_memory(dbg, address, (size_t)count);
    }
}

static void show_assembly(Debugger *dbg, const char *where, const char *length)
{
    DWORD64 address, count = 8;
    if (!address_or_here(dbg, where, &address))
        return;
    if (length && (!parse_number(length, &count) || count == 0 || count > MAX_LISTING)) {
        say("the count must be 1 to %d\n", MAX_LISTING);
    } else {
        disasm_print(dbg, address, (int)count);
    }
}

static void show_source(Debugger *dbg, const char *where)
{
    DWORD64 address;
    SourceLine source;

    if (!address_or_here(dbg, where, &address))
        return;
    int found = lines_at(dbg->process, address, &source);
    /* stopped somewhere without source, such as a DLL: show main instead */
    if (!found && !where && symbols_find(dbg->process, "main", &address))
        found = lines_at(dbg->process, address, &source);

    if (!found)
        say("no source line information there (build with gcc -g)\n");
    else if (!source_list(source.file, source.line - 5, source.line + 5, source.line))
        say("cannot open %s\n", source.file);
}

Action commands_prompt(Debugger *dbg)
{
    char line[512];

    for (;;) {
        if (!ui_read_command(dbg, line, sizeof line))
            /* no more commands: let a crashed program finish, otherwise quit */
            return dbg->crashed ? ACTION_CONTINUE : ACTION_QUIT;

        /* the command, and the rest of the line: an expression may have spaces */
        char *command = line + strspn(line, " \t\r\n");
        char *rest = command + strcspn(command, " \t\r\n");
        if (*rest)
            *rest++ = '\0';
        rest += strspn(rest, " \t\r\n");
        for (size_t n = strlen(rest); n && isspace((unsigned char)rest[n - 1]); n--)
            rest[n - 1] = '\0';
        if (!*command)
            continue;

        char words[sizeof line];
        strcpy(words, rest);
        const char *first = strtok(words, " \t");
        const char *second = strtok(NULL, " \t");

        Action action;
        if (is_move(command, &action)) {
            ui_resumed();
            if (dbg->crashed) {
                say("the program crashed and cannot go on; it will exit now\n");
                return ACTION_CONTINUE;
            }
            return action;
        } else if (is(command, "q", "quit")) {
            return ACTION_QUIT;
        } else if (strcmp(command, "detach") == 0) {
            return ACTION_DETACH;
        } else if (strcmp(command, "restart") == 0) {
            if (!dbg->attached) {
                ui_resumed();
                return ACTION_RESTART;
            }
            say("haltscope did not start this program, so it cannot start it again\n");
        } else if (is(command, "b", "break")) {
            set_breakpoint(dbg, rest, 0);
        } else if (strcmp(command, "log") == 0) {
            set_breakpoint(dbg, rest, 1);
        } else if (strcmp(command, "trace") == 0) {
            set_trace(dbg, rest);
        } else if (strcmp(command, "watch") == 0) {
            set_watchpoint(dbg, rest);
        } else if (is(command, "bl", "breakpoints")) {
            list_breakpoints(dbg);
        } else if (is(command, "d", "delete")) {
            DWORD64 number;
            if (!first || !parse_number(first, &number))
                say("usage: d <number from bl>\n");
            else {
                int watched = number >= 1 && number <= MAX_BREAKPOINTS &&
                              (dbg->breakpoints[number - 1].state == BP_WATCH ||
                               dbg->breakpoints[number - 1].state == BP_PENDING_WATCH);
                if (number <= MAX_BREAKPOINTS && breakpoint_delete(dbg, (int)number))
                    say("deleted %s %d\n", watched ? "watchpoint" : "breakpoint",
                        (int)number);
                else
                    say("there is no breakpoint %s\n", first);
            }
        } else if (is(command, "r", "regs")) {
            print_registers(dbg);
        } else if (is(command, "bt", "stack")) {
            print_stack(dbg);
        } else if (is(command, "x", "mem")) {
            show_memory(dbg, first, second);
        } else if (is(command, "u", "dis")) {
            show_assembly(dbg, first, second);
        } else if (is(command, "l", "list")) {
            show_source(dbg, first);
        } else if (is(command, "t", "thread")) {
            show_threads(dbg, first);
        } else if (is(command, "w", "write")) {
            write_memory(dbg, first, second);
        } else if (is(command, "p", "print")) {
            show_expression(dbg, rest);
        } else if (strcmp(command, "locals") == 0) {
            show_locals(dbg, first);
        } else if (strcmp(command, "set") == 0) {
            set_value(dbg, rest);
        } else if (strcmp(command, "find") == 0) {
            find_in_memory(dbg, rest);
        } else if (strcmp(command, "lm") == 0) {
            if (first)
                modules_show(dbg, first, second);
            else
                modules_list(dbg);
        } else if (is(command, "h", "help")) {
            say("%s", HELP);
        } else {
            say("unknown command: %s (h for help)\n", command);
        }
    }
}
