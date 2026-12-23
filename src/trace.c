/*
 * "trace CreateFileW": each call printed with its arguments, without stopping.
 * Windows functions that are often of interest are described in a table; for
 * functions of the program the debug information names the arguments.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vars.h"

#define SHOWN_TEXT 96           /* characters of a string */
#define SHOWN_DATA 32           /* bytes of a buffer */
#define LINE_SIZE 2048

/*
 * Arguments as "name:kind", the kinds being: x a 32 bit number in hex, d in
 * decimal, z a size, p a pointer or handle, s text, w two-byte text, D data
 * whose length is the next argument, a a network address.
 */
static const TraceSignature SIGNATURES[] = {
    { "CreateFileA", "KernelBase",
      "name:s access:x share:x security:p disposition:d flags:x template:p" },
    { "CreateFileW", "KernelBase",
      "name:w access:x share:x security:p disposition:d flags:x template:p" },
    { "ReadFile", "KernelBase", "file:p buffer:p size:d read:p overlapped:p" },
    { "WriteFile", "KernelBase", "file:p data:D size:d written:p overlapped:p" },
    { "CloseHandle", "KernelBase", "handle:p" },
    { "DeleteFileA", "KernelBase", "name:s" },
    { "DeleteFileW", "KernelBase", "name:w" },
    { "CopyFileW", "KernelBase", "from:w to:w keep_existing:d" },
    { "MoveFileExW", "KernelBase", "from:w to:w flags:x" },
    { "LoadLibraryA", "KernelBase", "name:s" },
    { "LoadLibraryW", "KernelBase", "name:w" },
    { "LoadLibraryExA", "KernelBase", "name:s file:p flags:x" },
    { "LoadLibraryExW", "KernelBase", "name:w file:p flags:x" },
    { "GetModuleHandleA", "KernelBase", "name:s" },
    { "GetModuleHandleW", "KernelBase", "name:w" },
    { "GetProcAddress", "KernelBase", "module:p name:s" },
    { "VirtualAlloc", "KernelBase", "address:p size:z type:x protect:x" },
    { "VirtualAllocEx", "KernelBase", "process:p address:p size:z type:x protect:x" },
    { "VirtualProtect", "KernelBase", "address:p size:z protect:x old:p" },
    { "VirtualFree", "KernelBase", "address:p size:z type:x" },
    { "OpenProcess", "KernelBase", "access:x inherit:d id:d" },
    { "ReadProcessMemory", "KernelBase", "process:p address:p buffer:p size:z read:p" },
    { "WriteProcessMemory", "KernelBase", "process:p address:p data:D size:z written:p" },
    { "CreateProcessA", "KernelBase",
      "program:s command:s process_security:p thread_security:p inherit:d flags:x "
      "environment:p folder:s startup:p info:p" },
    { "CreateProcessW", "KernelBase",
      "program:w command:w process_security:p thread_security:p inherit:d flags:x "
      "environment:p folder:w startup:p info:p" },
    { "CreateThread", "KernelBase",
      "security:p stack:z start:p parameter:p flags:x id:p" },
    { "CreateRemoteThread", "KernelBase",
      "process:p security:p stack:z start:p parameter:p flags:x id:p" },
    { "TerminateProcess", "KernelBase", "process:p code:d" },
    { "ExitProcess", "kernel32", "code:d" },
    { "Sleep", "KernelBase", "milliseconds:d" },
    { "RegOpenKeyExA", "KernelBase", "key:p subkey:s options:x access:x result:p" },
    { "RegOpenKeyExW", "KernelBase", "key:p subkey:w options:x access:x result:p" },
    { "RegQueryValueExA", "KernelBase",
      "key:p value:s reserved:p type:p data:p size:p" },
    { "RegQueryValueExW", "KernelBase",
      "key:p value:w reserved:p type:p data:p size:p" },
    { "RegSetValueExA", "KernelBase", "key:p value:s reserved:x type:d data:D size:d" },
    { "RegSetValueExW", "KernelBase", "key:p value:w reserved:x type:d data:D size:d" },
    { "OutputDebugStringA", "KernelBase", "text:s" },
    { "OutputDebugStringW", "KernelBase", "text:w" },
    { "IsDebuggerPresent", "KernelBase", "" },
    { "CheckRemoteDebuggerPresent", "KernelBase", "process:p result:p" },
    { "WinExec", "kernel32", "command:s show:d" },
    { "ShellExecuteA", "shell32", "window:p operation:s file:s parameters:s folder:s show:d" },
    { "ShellExecuteW", "shell32", "window:p operation:w file:w parameters:w folder:w show:d" },
    { "MessageBoxA", "user32", "window:p text:s title:s type:x" },
    { "MessageBoxW", "user32", "window:p text:w title:w type:x" },
    { "connect", "ws2_32", "socket:p address:a length:d" },
    { "send", "ws2_32", "socket:p data:D size:d flags:x" },
    { "recv", "ws2_32", "socket:p buffer:p size:d flags:x" },
};

const TraceSignature *trace_signature(const char *name)
{
    for (size_t i = 0; i < sizeof SIGNATURES / sizeof *SIGNATURES; i++)
        if (strcmp(SIGNATURES[i].name, name) == 0)
            return &SIGNATURES[i];
    return NULL;
}

/* ---- writing one line --------------------------------------------------- */

typedef struct {
    char text[LINE_SIZE];
    size_t used;
} Line;

static void put(Line *line, const char *format, ...)
    __attribute__((format(__printf__, 2, 3)));

static void put(Line *line, const char *format, ...)
{
    va_list arguments;

    if (line->used + 1 >= sizeof line->text)
        return;
    va_start(arguments, format);
    int n = vsnprintf(line->text + line->used, sizeof line->text - line->used, format,
                      arguments);
    va_end(arguments);
    if (n > 0)
        line->used += (size_t)n < sizeof line->text - line->used
                          ? (size_t)n
                          : sizeof line->text - line->used - 1;
}

/* One character inside quotes; what cannot be printed as its number. */
static void put_character(Line *line, unsigned c, int wide)
{
    if (c == '\n')
        put(line, "\\n");
    else if (c == '\r')
        put(line, "\\r");
    else if (c == '\t')
        put(line, "\\t");
    else if (c == '"')
        put(line, "\\\"");
    else if (c >= 32 && c < 127)
        put(line, "%c", (int)c);
    else
        put(line, wide ? "\\u%04x" : "\\x%02x", c);
}

static int read_at(Debugger *dbg, DWORD64 address, void *buffer, size_t size)
{
    return ReadProcessMemory(dbg->process, (const void *)(uintptr_t)address, buffer, size,
                             NULL) != 0;
}

/* A string ends at its zero; "D" data has the length given. */
static void put_text(Debugger *dbg, Line *line, DWORD64 address, int wide, DWORD64 length)
{
    int is_data = length != (DWORD64)-1;
    DWORD64 most = is_data ? SHOWN_DATA : SHOWN_TEXT;
    DWORD64 i = 0;
    Line part = { .used = 0 };

    if (!address) {
        put(line, "NULL");
        return;
    }
    for (; i < most && (!is_data || i < length); i++) {
        uint16_t c = 0;
        if (!read_at(dbg, address + i * (wide ? 2 : 1), &c, wide ? 2 : 1)) {
            if (!i) {
                put(line, "0x%llx", (unsigned long long)address);
                return;
            }
            break;
        }
        if (!c && !is_data)
            break;
        put_character(&part, c, wide);
    }
    put(line, "%s\"%s\"", wide ? "L" : "", part.used ? part.text : "");
    if (i == most) {                /* is there more than was shown? */
        uint16_t next = 0;
        if (is_data ? length > most
                    : read_at(dbg, address + i * (wide ? 2 : 1), &next, wide ? 2 : 1) && next)
            put(line, "...");
    }
}

/* An IPv4 address and port, as connect takes them. */
static void put_network_address(Debugger *dbg, Line *line, DWORD64 address)
{
    unsigned char a[8];

    if (read_at(dbg, address, a, sizeof a) && a[0] == 2 && a[1] == 0)    /* AF_INET */
        put(line, "%u.%u.%u.%u:%u", a[4], a[5], a[6], a[7], a[2] * 256u + a[3]);
    else
        put(line, "0x%llx", (unsigned long long)address);
}

/* ---- arguments ---------------------------------------------------------- */

/* The arguments of a function at its first instruction, numbered from 0. */
static int argument(Debugger *dbg, const Registers *registers, int number, DWORD64 *value)
{
    DWORD64 stack = registers->general[REG_SP];

    *value = 0;
    if (dbg->bits == 32)            /* all on the stack, after the return address */
        return read_at(dbg, stack + 4 + 4u * (unsigned)number, value, 4);
    if (number < 4) {               /* rcx, rdx, r8, r9 */
        static const int in[4] = { REG_CX, REG_DX, 8, 9 };
        *value = registers->general[in[number]];
        return 1;
    }
    /* above the return address and the room kept for those four */
    return read_at(dbg, stack + 8u * (unsigned)number + 8, value, 8);
}

static void put_known(Debugger *dbg, Line *line, const Registers *registers,
                      const TraceSignature *signature)
{
    const char *at = signature->arguments;

    for (int number = 0; *at; number++) {
        const char *colon = strchr(at, ':');
        char kind = colon[1];
        DWORD64 value, length;

        put(line, "%s%.*s = ", number ? ", " : "", (int)(colon - at), at);
        at = colon + 2 + strspn(colon + 2, " ");
        if (!argument(dbg, registers, number, &value)) {
            put(line, "?");
            continue;
        }
        if (kind == 'x')
            put(line, "0x%lx", (unsigned long)value);
        else if (kind == 'd')
            put(line, "%lu", (unsigned long)value);
        else if (kind == 'z')
            put(line, "0x%llx", (unsigned long long)value);
        else if ((kind == 's' || kind == 'w') && value && value < 0x10000)
            put(line, "#%llu", (unsigned long long)value);      /* by number */
        else if (kind == 's' || kind == 'w')
            put_text(dbg, line, value, kind == 'w', (DWORD64)-1);
        else if (kind == 'D' && argument(dbg, registers, number + 1, &length))
            put_text(dbg, line, value, 0, (uint32_t)length);
        else if (kind == 'a')
            put_network_address(dbg, line, value);
        else
            put(line, "0x%llx", (unsigned long long)value);
    }
}

/*
 * A C++ name carries its parameter types, and the values follow it anyway: how
 * much of it to show.
 */
static int name_length(const char *name)
{
    const char *end = strrchr(name, ')');
    int depth = 0;

    for (const char *at = end; at && at > name && !strstr(end, "::"); at--) {
        depth += (*at == ')') - (*at == '(');
        if (depth)
            continue;
        if (at - name >= 8 && memcmp(at - 8, "operator", 8) == 0)
            break;                  /* these brackets are part of the name */
        return (int)(at - name);
    }
    return (int)strlen(name);
}

/* A function of the program: its arguments by name, past the prologue. */
static int put_named(Debugger *dbg, Line *line, DWORD thread_id)
{
    static Variable list[MAX_VARIABLES];
    Context context;
    int shown = 0;

    if (!context_open(dbg, thread_id, 0, &context) || !context.module)
        return 0;
    int count = variables_list(&context, list, MAX_VARIABLES);
    for (int i = 0; i < count; i++) {
        char text[256];
        const char *why = "";
        Value value;

        if (!list[i].is_argument)
            continue;
        if (variable_value(&context, context.module, &list[i].die, &value, &why))
            value_format(&context, &value, text, sizeof text);
        else
            snprintf(text, sizeof text, "?");
        put(line, "%s%s = %s", shown++ ? ", " : "", list[i].die.name, text);
    }
    return 1;
}

void trace_print(Debugger *dbg, DWORD thread_id, int number, const char *name, int at_entry,
                 const TraceSignature *signature)
{
    const Thread *thread = find_thread(dbg, thread_id);
    Registers registers;
    Line line = { .used = 0 };
    DWORD64 caller = 0, frames[2];

    if (!registers_read(dbg, thread_id, &registers))
        return;
    put(&line, "trace %d", number);
    if (thread && thread->number != 1)
        put(&line, " in thread %d", thread->number);
    put(&line, ": %.*s(", name_length(name), name);

    if (signature) {
        put_known(dbg, &line, &registers, signature);
    } else if (at_entry || !put_named(dbg, &line, thread_id)) {
        /* nothing is known: the places the first four arguments are passed in */
        for (int i = 0; i < 4; i++) {
            DWORD64 value;
            if (argument(dbg, &registers, i, &value))
                put(&line, "%s0x%llx", i ? ", " : "", (unsigned long long)value);
        }
        put(&line, ", ...");
    }
    put(&line, ")");

    /* who called: at the first instruction the return address is on top */
    if (at_entry)
        read_at(dbg, registers.general[REG_SP], &caller, (size_t)dbg->bits / 8);
    else if (stack_addresses(dbg, thread_id, frames, 2) == 2)
        caller = frames[1];
    if (caller) {
        char where[512];
        symbols_describe(dbg->process, caller, where, sizeof where);
        const char *after_address = strchr(where, ' ');
        put(&line, "  from %s", after_address ? after_address + 1 : where);
    }
    say("%s\n", line.text);
}
