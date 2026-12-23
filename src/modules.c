/*
 * The program and DLLs that are loaded, and what each takes from others
 * (imports) and offers to them (exports), read from the program's memory.
 *
 * All of it is the program's own data, which may be broken or hostile: every
 * count is limited and every name is cleaned before it is shown.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "haltscope.h"

#define MAX_EXPORTS 65536
#define MAX_IMPORTED_DLLS 1024
#define MAX_IMPORTS 16384       /* from one DLL */
#define NAME_LENGTH 256
#define IMPORT_LINES 300        /* shown at most */
#define EXPORT_LINES 60         /* without a name to look for */

typedef struct {
    DWORD64 base;
    DWORD size;
    char *path;
} LoadedModule;

static LoadedModule *modules;   /* in the order they were loaded */
static size_t module_count, module_capacity;

void modules_add(const char *path, DWORD64 base, DWORD size)
{
    if (module_count == module_capacity) {
        size_t capacity = module_capacity ? module_capacity * 2 : 32;
        LoadedModule *grown = realloc(modules, capacity * sizeof *modules);
        if (!grown)
            return;
        modules = grown;
        module_capacity = capacity;
    }
    modules[module_count] = (LoadedModule){ base, size, strdup(path) };
    if (modules[module_count].path)
        module_count++;
}

void modules_remove(DWORD64 base)
{
    for (size_t i = 0; i < module_count; i++) {
        if (modules[i].base != base)
            continue;
        free(modules[i].path);
        memmove(&modules[i], &modules[i + 1], (--module_count - i) * sizeof *modules);
        return;
    }
}

void modules_clear(void)
{
    for (size_t i = 0; i < module_count; i++)
        free(modules[i].path);
    free(modules);
    modules = NULL;
    module_count = module_capacity = 0;
}

void modules_list(const Debugger *dbg)
{
    int digits = dbg->bits / 4;

    say("  %-*s  %8s  %s\n", digits + 2, "base", "size", "file");
    for (size_t i = 0; i < module_count; i++)
        say("  0x%0*llx  %8lx  %s\n", digits, (unsigned long long)modules[i].base,
            modules[i].size, modules[i].path);
}

/* ---- reading a module in memory ---------------------------------------- */

typedef struct {
    HANDLE process;
    DWORD64 base;
    unsigned pointer;           /* its size in bytes: 4 or 8 */
    DWORD entry;
    IMAGE_DATA_DIRECTORY exports, imports;
} Image;

/* rva: how far into the module. */
static int read_at(const Image *image, DWORD64 rva, void *buffer, size_t size)
{
    return ReadProcessMemory(image->process, (const void *)(uintptr_t)(image->base + rva),
                             buffer, size, NULL) != 0;
}

/* Control characters could play tricks with the terminal: they become "?". */
static void read_name(const Image *image, DWORD64 rva, char *name, size_t size)
{
    size_t length = 0;
    unsigned char c;

    while (length + 1 < size && read_at(image, rva + length, &c, 1) && c)
        name[length++] = c >= 32 && c < 127 ? (char)c : '?';
    name[length] = '\0';
}

static int read_image(HANDLE process, DWORD64 base, Image *image)
{
    IMAGE_DOS_HEADER dos;
    IMAGE_NT_HEADERS64 nt;
    IMAGE_NT_HEADERS32 nt32;
    const IMAGE_DATA_DIRECTORY *directories;
    DWORD count;

    *image = (Image){ .process = process, .base = base };
    if (!read_at(image, 0, &dos, sizeof dos) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
        !read_at(image, (DWORD)dos.e_lfanew, &nt, sizeof nt) ||
        nt.Signature != IMAGE_NT_SIGNATURE)
        return 0;

    /* the two layouts start alike, and the 32 bit one is the shorter */
    memcpy(&nt32, &nt, sizeof nt32);
    if (nt.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        image->pointer = 8;
        image->entry = nt.OptionalHeader.AddressOfEntryPoint;
        count = nt.OptionalHeader.NumberOfRvaAndSizes;
        directories = nt.OptionalHeader.DataDirectory;
    } else if (nt.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        image->pointer = 4;
        image->entry = nt32.OptionalHeader.AddressOfEntryPoint;
        count = nt32.OptionalHeader.NumberOfRvaAndSizes;
        directories = nt32.OptionalHeader.DataDirectory;
    } else {
        return 0;
    }
    if (count > IMAGE_DIRECTORY_ENTRY_EXPORT)
        image->exports = directories[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (count > IMAGE_DIRECTORY_ENTRY_IMPORT)
        image->imports = directories[IMAGE_DIRECTORY_ENTRY_IMPORT];
    return 1;
}

/* Is "part" somewhere in the text, in any mix of capitals? NULL: anything is. */
static int matches(const char *text, const char *part)
{
    if (!part)
        return 1;
    size_t length = strlen(part);
    for (; *text; text++)
        if (_strnicmp(text, part, length) == 0)
            return 1;
    return 0;
}

/* ---- imports ------------------------------------------------------------ */

static void show_imports(const Debugger *dbg, const Image *image, const char *filter)
{
    int digits = dbg->bits / 4, found = 0;

    say("imports:\n");
    for (int d = 0; image->imports.VirtualAddress && d < MAX_IMPORTED_DLLS; d++) {
        IMAGE_IMPORT_DESCRIPTOR from;
        char dll[NAME_LENGTH];
        int headed = 0;

        if (!read_at(image, image->imports.VirtualAddress + (DWORD64)d * sizeof from,
                     &from, sizeof from) || !from.Name || !from.FirstThunk)
            break;
        read_name(image, from.Name, dll, sizeof dll);

        /* one list says what is wanted, another has where it was found */
        DWORD wanted = from.OriginalFirstThunk;         /* 0: not kept */
        for (int i = 0; i < MAX_IMPORTS; i++) {
            DWORD64 at = (DWORD64)i * image->pointer;
            ULONGLONG thunk = 0, target = 0;
            char name[NAME_LENGTH] = "?";

            if (!read_at(image, from.FirstThunk + at, &target, image->pointer) ||
                (wanted && !read_at(image, wanted + at, &thunk, image->pointer)) ||
                !(wanted ? thunk : target))
                break;
            if (wanted && thunk >> (image->pointer * 8 - 1))
                snprintf(name, sizeof name, "number %llu", thunk & 0xFFFF);
            else if (wanted)
                read_name(image, (DWORD)thunk + 2, name, sizeof name);
            if (!matches(name, filter) && !matches(dll, filter))
                continue;
            if (found++ >= IMPORT_LINES)
                continue;

            char symbol[512] = "";
            if (!headed++)
                say("  %s\n", dll);
            if (!symbols_name(dbg->process, target, symbol, sizeof symbol))
                symbol[0] = '\0';
            say("    %-32s 0x%0*llx  %s\n", name, digits, target, symbol);
        }
    }
    if (!found)
        say("  none%s\n", filter ? " with that in its name" : "");
    else if (found > IMPORT_LINES)
        say("  ... and %d more: add part of a name to narrow it down\n",
            found - IMPORT_LINES);
}

/* ---- exports ------------------------------------------------------------ */

static void show_export(const Image *image, const char *name, DWORD number, DWORD rva,
                        int digits)
{
    /* inside the export table itself: not code, but the name of another DLL's */
    if (rva >= image->exports.VirtualAddress &&
        rva - image->exports.VirtualAddress < image->exports.Size) {
        char other[NAME_LENGTH];
        read_name(image, rva, other, sizeof other);
        say("  %5lu  %-*s  %s -> %s\n", number, digits + 2, "forwarded", name, other);
    } else {
        say("  %5lu  0x%0*llx  %s\n", number, digits,
            (unsigned long long)(image->base + rva), name);
    }
}

static void show_exports(const Image *image, const char *filter, int digits)
{
    IMAGE_EXPORT_DIRECTORY table;

    if (!image->exports.VirtualAddress || !image->exports.Size) {
        say("exports: none\n");
        return;
    }
    if (!read_at(image, image->exports.VirtualAddress, &table, sizeof table)) {
        say("exports: cannot be read\n");
        return;
    }
    DWORD functions = table.NumberOfFunctions < MAX_EXPORTS ? table.NumberOfFunctions
                                                            : MAX_EXPORTS;
    DWORD names = table.NumberOfNames < MAX_EXPORTS ? table.NumberOfNames : MAX_EXPORTS;
    DWORD *code = calloc(functions + 1, sizeof *code);
    DWORD *name_at = calloc(names + 1, sizeof *name_at);
    WORD *function_of = calloc(names + 1, sizeof *function_of);
    char *named = calloc(functions + 1, 1);

    if (!code || !name_at || !function_of || !named ||
        !read_at(image, table.AddressOfFunctions, code, functions * sizeof *code) ||
        !read_at(image, table.AddressOfNames, name_at, names * sizeof *name_at) ||
        !read_at(image, table.AddressOfNameOrdinals, function_of,
                 names * sizeof *function_of)) {
        say("exports: cannot be read\n");
    } else {
        int limit = filter ? IMPORT_LINES : EXPORT_LINES, found = 0;

        say("exports:\n");
        for (DWORD i = 0; i < names; i++) {
            DWORD n = function_of[i];
            char name[NAME_LENGTH];

            if (n >= functions || !code[n])
                continue;
            named[n] = 1;
            read_name(image, name_at[i], name, sizeof name);
            if (matches(name, filter) && found++ < limit)
                show_export(image, name, table.Base + n, code[n], digits);
        }
        for (DWORD n = 0; !filter && n < functions; n++)
            if (code[n] && !named[n] && found++ < limit)
                show_export(image, "(by number only)", table.Base + n, code[n], digits);
        if (!found)
            say("  none%s\n", filter ? " with that in its name" : "");
        else if (found > limit)
            say("  ... and %d more: add part of a name to narrow it down\n", found - limit);
    }
    free(code);
    free(name_at);
    free(function_of);
    free(named);
}

/* ---- one module --------------------------------------------------------- */

/* "kernel32" or "KERNEL32.dll": the file's name, with or without its ending. */
static const LoadedModule *find_module(const char *typed)
{
    size_t length = strlen(typed);

    for (size_t i = 0; i < module_count; i++) {
        const char *name = source_name(modules[i].path);
        const char *dot = strrchr(name, '.');

        if (_stricmp(name, typed) == 0 ||
            (dot && (size_t)(dot - name) == length && _strnicmp(name, typed, length) == 0))
            return &modules[i];
    }
    return NULL;
}

int modules_range(const char *wanted, DWORD64 *base, DWORD *size)
{
    const LoadedModule *module = find_module(wanted);

    if (!module)
        return 0;
    *base = module->base;
    *size = module->size;
    return 1;
}

void modules_show(const Debugger *dbg, const char *wanted, const char *filter)
{
    const LoadedModule *module = find_module(wanted);
    int digits = dbg->bits / 4;
    Image image;

    if (!module) {
        say("nothing called %s is loaded (lm lists what is)\n", wanted);
        return;
    }
    if (!read_image(dbg->process, module->base, &image)) {
        say("cannot read the headers of %s\n", source_name(module->path));
        return;
    }
    say("%s at 0x%0*llx", source_name(module->path), digits,
        (unsigned long long)module->base);
    if (image.entry)
        say(", entry point 0x%0*llx", digits, (unsigned long long)(module->base + image.entry));
    say("\n");
    show_imports(dbg, &image, filter);
    show_exports(&image, filter, digits);
}
