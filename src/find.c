/*
 * Searching the program's memory: find "text", or find 48 8b ?? 5d.
 * Text is looked for both as UTF-8 and as the two-byte characters that Windows
 * uses.
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "haltscope.h"

#define MAX_PATTERN 256         /* bytes */
#define MAX_MATCHES 64          /* shown */
#define CHUNK (1u << 20)        /* read from the program at a time */
#define PAGE 4096

typedef struct {
    unsigned char bytes[MAX_PATTERN];
    unsigned char fixed[MAX_PATTERN];       /* 0: any byte will do */
    size_t length;                          /* 0: not looked for */
} Pattern;

typedef struct {
    DWORD64 address;
    int wide;                               /* matched as two-byte characters */
} Match;

typedef struct {
    Pattern plain, wide;
    int is_text;
    Match matches[MAX_MATCHES + 1];         /* one more says there are more */
    int count;
    unsigned char *buffer;                  /* the end of the last read, and a new one */
    size_t kept;                            /* bytes of that end */
    DWORD64 next;                           /* the address they continue at */
} Search;

/* ---- what to look for --------------------------------------------------- */

static int hex_digit(char c)
{
    return isdigit((unsigned char)c) ? c - '0' : tolower((unsigned char)c) - 'a' + 10;
}

/* "48", "8b", "??" or several of them run together. */
static int add_bytes(Pattern *pattern, const char *word, size_t length)
{
    if (length > 1 && length % 2)
        return 0;
    for (size_t i = 0; i < length; i += 2) {
        size_t n = length - i < 2 ? 1 : 2;
        int any = strncmp(word + i, "??", n) == 0;

        if (pattern->length == MAX_PATTERN ||
            (!any && (!isxdigit((unsigned char)word[i]) ||
                      (n == 2 && !isxdigit((unsigned char)word[i + 1])))))
            return 0;
        pattern->fixed[pattern->length] = !any;
        pattern->bytes[pattern->length++] =
            any ? 0 : (unsigned char)(n == 2 ? hex_digit(word[i]) * 16 + hex_digit(word[i + 1])
                                             : hex_digit(word[i]));
    }
    return 1;
}

static void set_pattern(Pattern *pattern, const void *bytes, size_t length)
{
    memcpy(pattern->bytes, bytes, length);
    memset(pattern->fixed, 1, length);
    pattern->length = length;
}

/*
 * A quoted text, turned into the bytes a program would keep it as. Returns what
 * follows it, or NULL if it does not end or is too long.
 */
static const char *read_text(Search *search, const char *at)
{
    char typed[MAX_PATTERN], narrow[MAX_PATTERN];
    WCHAR wide[MAX_PATTERN / 2];
    int length = 0;

    for (at++; *at && *at != '"'; at++) {
        char c = *at;

        if (c == '\\' && at[1]) {
            c = *++at;
            c = c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == '0' ? '\0' : c;
        }
        if (length == sizeof typed)
            return NULL;
        typed[length++] = c;
    }
    if (*at != '"' || !length)
        return NULL;

    int characters = MultiByteToWideChar(ui_code_page(), 0, typed, length, wide,
                                         MAX_PATTERN / 2);
    int bytes = characters ? WideCharToMultiByte(CP_UTF8, 0, wide, characters, narrow,
                                                 sizeof narrow, NULL, NULL)
                           : 0;
    if (!bytes)
        return NULL;
    set_pattern(&search->plain, narrow, (size_t)bytes);
    set_pattern(&search->wide, wide, (size_t)characters * 2);
    return at + 1;
}

/* "..." or bytes, then perhaps "in <module>". 0: not understood. */
static int read_request(Search *search, const char *text, char *module, size_t size)
{
    const char *at = text;
    int fixed = 0;

    if (*at == '"') {
        search->is_text = 1;
        at = read_text(search, at);
        if (!at)
            return 0;
    }
    for (;;) {
        at += strspn(at, " \t");
        size_t length = strcspn(at, " \t");
        if (!length)
            break;
        if (length == 2 && strncmp(at, "in", 2) == 0) {
            at += length;
            at += strspn(at, " \t");
            length = strcspn(at, " \t");
            if (!length || length >= size || at[length + strspn(at + length, " \t")])
                return 0;
            memcpy(module, at, length);
            module[length] = '\0';
            break;
        }
        if (search->is_text || !add_bytes(&search->plain, at, length))
            return 0;
        at += length;
    }
    for (size_t i = 0; i < search->plain.length; i++)
        fixed |= search->plain.fixed[i];
    return fixed;
}

/* ---- searching ---------------------------------------------------------- */

/* Notes where the pattern is in the buffer. Its first "old" bytes were seen. */
static void match_pattern(Search *search, const Pattern *pattern, int wide, size_t size,
                          size_t old, DWORD64 address)
{
    const unsigned char *data = search->buffer;
    size_t first = 0;

    if (!pattern->length || size < pattern->length)
        return;
    while (!pattern->fixed[first])
        first++;

    for (size_t at = 0; at + pattern->length <= size && search->count <= MAX_MATCHES; at++) {
        const unsigned char *found = memchr(data + at + first, pattern->bytes[first],
                                            size - pattern->length + 1 - at);
        if (!found)
            return;
        at = (size_t)(found - data) - first;

        size_t i = 0;
        while (i < pattern->length && (!pattern->fixed[i] || data[at + i] == pattern->bytes[i]))
            i++;
        if (i == pattern->length && at + pattern->length > old)
            search->matches[search->count++] = (Match){ address + at, wide };
    }
}

/* One stretch of readable memory, following the one before or not. */
static void search_part(Debugger *dbg, Search *search, DWORD64 from, size_t size)
{
    size_t longest = search->wide.length > search->plain.length ? search->wide.length
                                                                : search->plain.length;
    if (from != search->next)
        search->kept = 0;
    if (!ReadProcessMemory(dbg->process, (const void *)(uintptr_t)from,
                           search->buffer + search->kept, size, NULL)) {
        search->kept = 0;
        return;
    }
    /* the program's own bytes, not the int3 of a breakpoint */
    breakpoint_mask(dbg, from, search->buffer + search->kept, size);

    size_t total = search->kept + size;
    DWORD64 start = from - search->kept;
    match_pattern(search, &search->plain, 0, total, search->kept, start);
    match_pattern(search, &search->wide, 1, total, search->kept, start);

    /* keep the end: a match may go on into what comes next */
    size_t keep = total < longest - 1 ? total : longest - 1;
    memmove(search->buffer, search->buffer + total - keep, keep);
    search->kept = keep;
    search->next = from + size;
}

static void search_memory(Debugger *dbg, Search *search, DWORD64 from, DWORD64 to)
{
    MEMORY_BASIC_INFORMATION region;

    while (from < to && search->count <= MAX_MATCHES &&
           VirtualQueryEx(dbg->process, (const void *)(uintptr_t)from, &region,
                          sizeof region)) {
        DWORD64 end = (DWORD64)(uintptr_t)region.BaseAddress + region.RegionSize;
        if (end <= from)
            break;
        if (end > to)
            end = to;
        if (region.State == MEM_COMMIT && !(region.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            while (from < end && search->count <= MAX_MATCHES) {
                size_t size = end - from < CHUNK ? (size_t)(end - from) : CHUNK;
                SIZE_T got;
                unsigned char probe;
                /* a page may still refuse: then take them one at a time */
                if (size > PAGE &&
                    !ReadProcessMemory(dbg->process,
                                       (const void *)(uintptr_t)(from + size - 1), &probe, 1,
                                       &got))
                    size = PAGE;
                search_part(dbg, search, from, size);
                from += size;
            }
        }
        from = end;
    }
}

/* ---- showing what was found --------------------------------------------- */

/* "stack of thread 2", "private memory", or the module and how far into it. */
static void describe_place(Debugger *dbg, DWORD64 address, char *text, size_t size)
{
    MEMORY_BASIC_INFORMATION region, stack;
    int digits = dbg->bits / 4;

    if (!VirtualQueryEx(dbg->process, (const void *)(uintptr_t)address, &region,
                        sizeof region)) {
        snprintf(text, size, "0x%0*llx", digits, (unsigned long long)address);
        return;
    }
    if (region.Type == MEM_IMAGE) {
        char module[128];
        DWORD64 base;
        if (region.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                              PAGE_EXECUTE_WRITECOPY)) {
            symbols_describe(dbg->process, address, text, size);    /* code */
            return;
        }
        if (symbols_module_of(dbg->process, address, module, sizeof module, &base)) {
            snprintf(text, size, "0x%0*llx %s+0x%llx", digits, (unsigned long long)address,
                     module, (unsigned long long)(address - base));
            return;
        }
    }
    for (size_t i = 0; i < dbg->thread_count; i++) {
        Registers registers;
        if (registers_read(dbg, dbg->threads[i].id, &registers) &&
            VirtualQueryEx(dbg->process,
                           (const void *)(uintptr_t)registers.general[REG_SP], &stack,
                           sizeof stack) &&
            stack.AllocationBase == region.AllocationBase) {
            snprintf(text, size, "0x%0*llx stack of thread %d", digits,
                     (unsigned long long)address, dbg->threads[i].number);
            return;
        }
    }
    snprintf(text, size, "0x%0*llx %s memory", digits, (unsigned long long)address,
             region.Type == MEM_PRIVATE ? "private" : "mapped");
}

static void show_match(Debugger *dbg, const Search *search, const Match *match)
{
    unsigned char bytes[96] = {0};
    char where[600], shown[64];
    size_t got = sizeof bytes;

    while (got && !ReadProcessMemory(dbg->process, (const void *)(uintptr_t)match->address,
                                     bytes, got, NULL))
        got /= 2;
    breakpoint_mask(dbg, match->address, bytes, got);
    describe_place(dbg, match->address, where, sizeof where);

    size_t used = 0;
    if (search->is_text) {
        size_t step = match->wide ? 2 : 1;
        shown[used++] = match->wide ? 'L' : ' ';
        shown[used++] = '"';
        for (size_t i = 0; i < got && used < 42; i += step) {
            unsigned c = bytes[i] | (match->wide && i + 1 < got ? bytes[i + 1] << 8 : 0);
            if (!c)
                break;
            shown[used++] = c >= 32 && c < 127 ? (char)c : '.';
        }
        shown[used++] = '"';
        shown[used] = '\0';
    } else {
        for (size_t i = 0; i < got && i < 12; i++)
            used += (size_t)snprintf(shown + used, sizeof shown - used, "%02x ", bytes[i]);
        shown[used ? used - 1 : 0] = '\0';
    }
    say("  %s:  %s\n", where, shown);
}

static int by_address(const void *a, const void *b)
{
    DWORD64 x = ((const Match *)a)->address, y = ((const Match *)b)->address;
    return x < y ? -1 : x > y;
}

void find_in_memory(Debugger *dbg, const char *text)
{
    static Search search;
    char module[128] = "";
    DWORD64 from = 0;
    DWORD64 to = dbg->bits == 32 ? 0x100000000ull : UINT64_MAX;

    memset(&search, 0, sizeof search);
    if (!read_request(&search, text, module, sizeof module)) {
        say("usage: find \"text\", or find 48 8b ?? 5d, then perhaps: in <module>\n");
        return;
    }
    if (*module) {
        DWORD size;
        if (!modules_range(module, &from, &size)) {
            say("nothing called %s is loaded (lm lists what is)\n", module);
            return;
        }
        to = from + size;
    }
    search.buffer = malloc(MAX_PATTERN + CHUNK);
    if (!search.buffer) {
        say("not enough memory to search\n");
        return;
    }
    search_memory(dbg, &search, from, to);
    free(search.buffer);

    qsort(search.matches, (size_t)search.count, sizeof *search.matches, by_address);
    for (int i = 0; i < search.count && i < MAX_MATCHES; i++)
        show_match(dbg, &search, &search.matches[i]);
    if (!search.count)
        say("not found\n");
    else if (search.count > MAX_MATCHES)
        say("there are more: only the first %d are shown (\"in <module>\" narrows it)\n",
            MAX_MATCHES);
}
