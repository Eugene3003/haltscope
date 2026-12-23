/* The (hs) prompt: what you can do while the program is stopped. */
#include <ctype.h>
#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "haltscope.h"
#include <dbghelp.h>        /* needs windows.h first, from haltscope.h */

#define MAX_DUMP 4096
#define MAX_FRAMES 64
#define MAX_LISTING 500

static const char HELP[] =
    "  b <where>      set a breakpoint: name, name+offset, file.c:line or 0x address\n"
    "  bl             list breakpoints\n"
    "  d <number>     delete a breakpoint\n"
    "  c              continue\n"
    "  s              step one instruction\n"
    "  r              show registers\n"
    "  x <where> [n]  show n bytes of memory (64 if omitted); <where> may be $rsp\n"
    "  u [where] [n]  show n instructions of assembly, from here if omitted\n"
    "  l [where]      show source lines around here or <where>\n"
    "  bt             show the call stack\n"
    "  q              end the program and quit\n"
    "  h              show this help\n";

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
    CONTEXT c = {0};
    if (!read_context(dbg, dbg->current_thread, &c))
        return 0;

    const struct { const char *name; DWORD64 value; } registers[] = {
        {"rax", c.Rax}, {"rbx", c.Rbx}, {"rcx", c.Rcx}, {"rdx", c.Rdx},
        {"rsi", c.Rsi}, {"rdi", c.Rdi}, {"rbp", c.Rbp}, {"rsp", c.Rsp},
        {"r8",  c.R8},  {"r9",  c.R9},  {"r10", c.R10}, {"r11", c.R11},
        {"r12", c.R12}, {"r13", c.R13}, {"r14", c.R14}, {"r15", c.R15},
        {"rip", c.Rip},
    };
    for (size_t i = 0; i < sizeof registers / sizeof *registers; i++) {
        if (strcmp(name, registers[i].name) == 0) {
            *value = registers[i].value;
            return 1;
        }
    }
    return 0;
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

void print_registers(Debugger *dbg)
{
    CONTEXT c = {0};
    if (!read_context(dbg, dbg->current_thread, &c)) {
        printf("cannot read the registers\n");
        return;
    }

    const struct { const char *name; DWORD64 value; } registers[] = {
        {"rax", c.Rax}, {"rbx", c.Rbx}, {"rcx", c.Rcx},
        {"rdx", c.Rdx}, {"rsi", c.Rsi}, {"rdi", c.Rdi},
        {"rip", c.Rip}, {"rsp", c.Rsp}, {"rbp", c.Rbp},
        {"r8 ", c.R8},  {"r9 ", c.R9},  {"r10", c.R10},
        {"r11", c.R11}, {"r12", c.R12}, {"r13", c.R13},
        {"r14", c.R14}, {"r15", c.R15}, {"efl", c.EFlags},
    };
    for (size_t i = 0; i < sizeof registers / sizeof *registers; i++)
        printf("  %s %016llx%s", registers[i].name,
               (unsigned long long)registers[i].value, i % 3 == 2 ? "\n" : "");
}

/* Walk the chain of callers, newest first. */
void print_stack(Debugger *dbg)
{
    CONTEXT context = {0};
    Thread *thread = find_thread(dbg, dbg->current_thread);
    if (!thread || !read_context(dbg, dbg->current_thread, &context))
        return;

    STACKFRAME64 frame = {0};
    frame.AddrPC.Offset = context.Rip;
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrFrame.Offset = context.Rbp;
    frame.AddrFrame.Mode = AddrModeFlat;
    frame.AddrStack.Offset = context.Rsp;
    frame.AddrStack.Mode = AddrModeFlat;

    for (int i = 0; i < MAX_FRAMES; i++) {
        char where[512];
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, dbg->process, thread->handle,
                         &frame, &context, NULL, SymFunctionTableAccess64,
                         SymGetModuleBase64, NULL) ||
            frame.AddrPC.Offset == 0)
            break;
        symbols_describe(dbg->process, frame.AddrPC.Offset, where, sizeof where);
        printf("  #%d %s", i, where);

        /* callers hold the return address: the line is that of the call before it */
        SourceLine source;
        if (lines_at(dbg->process, frame.AddrPC.Offset - (i > 0), &source))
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

        printf("0x%016llx ", (unsigned long long)line);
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

/* ---- the prompt ------------------------------------------------------- */

static int is(const char *command, const char *shorter, const char *longer)
{
    return strcmp(command, shorter) == 0 || strcmp(command, longer) == 0;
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
    if (!parse_address(dbg, where ? where : "$rip", &address)) {
        printf("unknown name or address: %s\n", where ? where : "$rip");
    } else if (length && (!parse_number(length, &count) || count == 0 || count > MAX_LISTING)) {
        printf("the count must be 1 to %d\n", MAX_LISTING);
    } else {
        disasm_print(dbg, address, (int)count);
    }
}

static void show_source(Debugger *dbg, const char *where)
{
    DWORD64 address;
    SourceLine source;

    if (!parse_address(dbg, where ? where : "$rip", &address)) {
        printf("unknown name or address: %s\n", where ? where : "$rip");
        return;
    }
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
            /* end of input: let a crashed program finish, otherwise quit */
            printf("\n");
            return dbg->crashed ? ACTION_CONTINUE : ACTION_QUIT;
        }
        if (!_isatty(_fileno(stdin)))
            printf("%s", line);         /* so that piped sessions read well */

        const char *command = strtok(line, " \t\r\n");
        const char *first = strtok(NULL, " \t\r\n");
        const char *second = strtok(NULL, " \t\r\n");
        if (!command)
            continue;

        if (is(command, "c", "continue") || is(command, "s", "step")) {
            if (dbg->crashed) {
                printf("the program crashed and cannot go on; it will exit now\n");
                return ACTION_CONTINUE;
            }
            return command[0] == 's' ? ACTION_STEP : ACTION_CONTINUE;
        } else if (is(command, "q", "quit")) {
            return ACTION_QUIT;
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
        } else if (is(command, "h", "help")) {
            printf("%s", HELP);
        } else {
            printf("unknown command: %s (h for help)\n", command);
        }
    }
}
