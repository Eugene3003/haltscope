/* The (hs) prompt: what you can do while the program is stopped. */
#include <ctype.h>
#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "haltscope.h"

#define MAX_DUMP 4096
#define MAX_FRAMES 64
#define MAX_LISTING 500

static const char HELP[] =
    "  b <where>      set a breakpoint: name, name+offset, file.c:line or 0x address\n"
    "  bl             list breakpoints\n"
    "  d <number>     delete a breakpoint\n"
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
    "  set <reg> <v>  change a register\n"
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

/* The register called name, inside a set read from a thread. */
static DWORD64 *register_slot(Registers *registers, const char *name, int bits)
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
        printf("no code on line %d, using line %d\n", (int)line, found_line);
    return 1;
}

/* "main", "main+0x10", "file.c:12", "0x7ff6a1b21000" or "$rsp+8" */
static int parse_address(Debugger *dbg, const char *text, DWORD64 *address)
{
    char name[256];
    DWORD64 offset = 0;
    const char *plus = strchr(text, '+');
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

    printf("    %s:%d", source_name(source->file), source->line);
    if (source_read_line(source->file, source->line, text, sizeof text))
        printf("    %s", text + strspn(text, " \t"));
    printf("\n");
}

/* Where the program is, the instruction there and the source line. */
void print_location(Debugger *dbg, DWORD64 address)
{
    char where[512];
    Instruction insn;
    SourceLine source;

    symbols_describe(dbg->process, address, where, sizeof where);
    if (disasm_at(dbg, address, &insn))
        printf("%s:  %s\n", where, insn.text);
    else
        printf("%s\n", where);
    if (lines_at(dbg->process, address, &source))
        print_source_line(&source);
}

/* "breakpoint 1 hit: ", naming the thread if it is not the first one. */
void print_hit(Debugger *dbg, DWORD thread_id, const Breakpoint *bp)
{
    const Thread *thread = find_thread(dbg, thread_id);

    printf("breakpoint %d hit", (int)(bp - dbg->breakpoints) + 1);
    if (thread && thread->number != 1)
        printf(" in thread %d", thread->number);
    printf(": ");
}

void print_registers(Debugger *dbg)
{
    static const char *const wide[] = {
        "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rip", "rsp", "rbp",
        "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15",
    };
    static const char *const narrow[] = {
        "eax", "ebx", "ecx", "edx", "esi", "edi", "eip", "esp", "ebp",
    };
    const char *const *order = dbg->bits == 64 ? wide : narrow;
    size_t count = dbg->bits == 64 ? sizeof wide / sizeof *wide : sizeof narrow / sizeof *narrow;
    int digits = dbg->bits / 4;
    Registers registers;

    if (!registers_read(dbg, dbg->current_thread, &registers)) {
        printf("cannot read the registers\n");
        return;
    }
    for (size_t i = 0; i < count; i++)
        printf("  %-3s %0*llx%s", order[i], digits,
               (unsigned long long)*register_slot(&registers, order[i], dbg->bits),
               i % 3 == 2 ? "\n" : "");
    printf("  efl %0*llx\n", digits, (unsigned long long)registers.flags);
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
        printf("  #%d %s", i, where);
        /* callers hold the return address: the line is that of the call before it */
        if (lines_at(dbg->process, frames[i] - (i > 0), &source))
            printf(" at %s:%d", source_name(source.file), source.line);
        printf("\n");
    }
}

static void print_memory(Debugger *dbg, DWORD64 address, size_t count)
{
    for (size_t done = 0; done < count; done += 16) {
        unsigned char bytes[16];
        size_t n = count - done < 16 ? count - done : 16;
        DWORD64 line = address + done;

        if (!ReadProcessMemory(dbg->process, (const void *)(uintptr_t)line, bytes, n, NULL)) {
            printf("cannot read memory at 0x%llx\n", (unsigned long long)line);
            return;
        }
        breakpoint_mask(dbg, line, bytes, n);

        printf("0x%0*llx ", dbg->bits / 4, (unsigned long long)line);
        for (size_t i = 0; i < 16; i++) {
            if (i < n)
                printf("%s %02x", i == 8 ? " " : "", bytes[i]);
            else
                printf("%s   ", i == 8 ? " " : "");
        }
        printf("  |");
        for (size_t i = 0; i < n; i++)
            putchar(bytes[i] >= 32 && bytes[i] < 127 ? bytes[i] : '.');
        printf("|\n");
    }
}

static void list_breakpoints(Debugger *dbg)
{
    int shown = 0;
    for (int i = 0; i < MAX_BREAKPOINTS; i++) {
        const Breakpoint *bp = &dbg->breakpoints[i];
        if (bp->state != BP_SET)
            continue;
        char where[512];
        symbols_describe(dbg->process, bp->address, where, sizeof where);
        printf("  %d  %s\n", i + 1, where);
        shown++;
    }
    if (!shown)
        printf("no breakpoints\n");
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
        printf("%c %2d  id %-6lu %s",
               thread->id == dbg->current_thread ? '*' : ' ',
               thread->number, thread->id, where);
        if (known && lines_at(dbg->process, registers.ip, &source))
            printf(" at %s:%d", source_name(source.file), source.line);
        printf("\n");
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
                printf("thread %d: ", dbg->threads[i].number);
                print_location(dbg, registers.ip);
            }
            return;
        }
    }
    printf("there is no thread %s (t lists them)\n", wanted);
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

static void set_register(Debugger *dbg, const char *name, const char *text)
{
    Registers registers;
    DWORD64 value, *slot;

    if (!name || !text) {
        printf("usage: set <register> <value>\n");
        return;
    }
    if (!registers_read(dbg, dbg->current_thread, &registers))
        return;
    slot = register_slot(&registers, name + (*name == '$'), dbg->bits);
    if (!slot) {
        printf("unknown register: %s\n", name);
    } else if (!parse_value(dbg, text, &value)) {
        printf("unknown value: %s\n", text);
    } else {
        *slot = value;
        if (registers_write(dbg, dbg->current_thread, &registers))
            printf("%s = 0x%llx\n", name + (*name == '$'), (unsigned long long)value);
        else
            printf("cannot set %s\n", name);
    }
}

/* "w <where> 90 90": byte is the first of them, strtok has the rest. */
static void write_memory(Debugger *dbg, const char *where, const char *byte)
{
    unsigned char bytes[64];
    size_t count = 0;
    DWORD64 address;

    if (!where || !byte) {
        printf("usage: w <address> <hex bytes>, for example w $rsp 41 42\n");
        return;
    }
    if (!parse_address(dbg, where, &address)) {
        printf("unknown name or address: %s\n", where);
        return;
    }
    for (; byte; byte = strtok(NULL, " \t\r\n")) {
        size_t length = strlen(byte);
        if (count == sizeof bytes || length > 2 ||
            strspn(byte, "0123456789abcdefABCDEF") != length) {
            printf("bytes are one or two hex digits each, %d at most\n",
                   (int)sizeof bytes);
            return;
        }
        bytes[count++] = (unsigned char)strtoul(byte, NULL, 16);
    }
    if (memory_write(dbg, address, bytes, count))
        print_memory(dbg, address, count);
    else
        printf("cannot write memory at 0x%llx\n", (unsigned long long)address);
}

/* The address given, or where the current thread is if none was. */
static int address_or_here(Debugger *dbg, const char *where, DWORD64 *address)
{
    Registers registers;

    if (where) {
        if (parse_address(dbg, where, address))
            return 1;
        printf("unknown name or address: %s\n", where);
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

static void set_breakpoint(Debugger *dbg, const char *where)
{
    DWORD64 address;
    if (!where) {
        printf("usage: b <name or address>\n");
    } else if (!parse_address(dbg, where, &address)) {
        printf("unknown name or address: %s\n", where);
    } else {
        int number = breakpoint_add(dbg, address);
        if (number > 0) {
            char text[512];
            SourceLine source;
            symbols_describe(dbg->process, address, text, sizeof text);
            printf("breakpoint %d at %s", number, text);
            if (lines_at(dbg->process, address, &source))
                printf(" at %s:%d", source_name(source.file), source.line);
            printf("\n");
        }
    }
}

static void show_memory(Debugger *dbg, const char *where, const char *length)
{
    DWORD64 address, count = 64;
    if (!where) {
        printf("usage: x <address> [bytes]\n");
    } else if (!parse_address(dbg, where, &address)) {
        printf("unknown name or address: %s\n", where);
    } else if (length && (!parse_number(length, &count) || count == 0 || count > MAX_DUMP)) {
        printf("the length must be 1 to %d\n", MAX_DUMP);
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
        printf("the count must be 1 to %d\n", MAX_LISTING);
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
        printf("no source line information there (build with gcc -g)\n");
    else if (!source_list(source.file, source.line - 5, source.line + 5, source.line))
        printf("cannot open %s\n", source.file);
}

Action commands_prompt(Debugger *dbg)
{
    char line[512];

    for (;;) {
        printf("(hs) ");
        if (!fgets(line, sizeof line, stdin)) {
            /* Ctrl+C interrupts the reading; its handler needs a moment */
            Sleep(50);
            printf("\n");
            if (pause_key_pressed()) {
                clearerr(stdin);
                continue;
            }
            /* end of input: let a crashed program finish, otherwise quit */
            return dbg->crashed ? ACTION_CONTINUE : ACTION_QUIT;
        }
        if (!_isatty(_fileno(stdin)))
            printf("%s", line);         /* so that piped sessions read well */

        const char *command = strtok(line, " \t\r\n");
        const char *first = strtok(NULL, " \t\r\n");
        const char *second = strtok(NULL, " \t\r\n");
        if (!command)
            continue;

        Action action;
        if (is_move(command, &action)) {
            if (dbg->crashed) {
                printf("the program crashed and cannot go on; it will exit now\n");
                return ACTION_CONTINUE;
            }
            return action;
        } else if (is(command, "q", "quit")) {
            return ACTION_QUIT;
        } else if (strcmp(command, "detach") == 0) {
            return ACTION_DETACH;
        } else if (is(command, "b", "break")) {
            set_breakpoint(dbg, first);
        } else if (is(command, "bl", "breakpoints")) {
            list_breakpoints(dbg);
        } else if (is(command, "d", "delete")) {
            DWORD64 number;
            if (!first || !parse_number(first, &number))
                printf("usage: d <number from bl>\n");
            else if (number <= MAX_BREAKPOINTS && breakpoint_delete(dbg, (int)number))
                printf("deleted breakpoint %d\n", (int)number);
            else
                printf("there is no breakpoint %s\n", first);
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
        } else if (strcmp(command, "set") == 0) {
            set_register(dbg, first, second);
        } else if (is(command, "h", "help")) {
            printf("%s", HELP);
        } else {
            printf("unknown command: %s (h for help)\n", command);
        }
    }
}
