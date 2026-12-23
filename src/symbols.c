/*
 * Turning addresses into names and names into addresses.
 *
 * Windows' DbgHelp library knows DLL exports and Microsoft (PDB) symbols, but
 * not the symbol table that gcc leaves inside a program or DLL, so we read
 * that one ourselves.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dwarf.h"
#include <dbghelp.h>        /* needs windows.h first, from dwarf.h */

#define NAME_SIZE 4096           /* C++ templates make very long names */
#define LONG_NAME 100            /* shown shortened beyond this */
#define MAX_FILE_SIZE (512u * 1024u * 1024u)

typedef struct {
    DWORD64 start;
    DWORD64 end;            /* end of the section the function lives in */
    DWORD64 module;         /* base of the program or DLL */
    int is_program;         /* from the program itself, not from a DLL */
    char *name;
} Symbol;

static Symbol *symbols;     /* functions, sorted by address */
static size_t symbol_count, symbol_capacity;
static int program_bits;    /* 32 or 64 */

typedef union {
    SYMBOL_INFO info;
    char space[sizeof(SYMBOL_INFO) + 256];
} DbgHelpSymbol;

/* ---- gcc symbol table ------------------------------------------------- */

static int by_address(const void *a, const void *b)
{
    DWORD64 x = ((const Symbol *)a)->start;
    DWORD64 y = ((const Symbol *)b)->start;
    return x < y ? -1 : x > y;
}

static Symbol *new_symbol(void)
{
    if (symbol_count == symbol_capacity) {
        size_t capacity = symbol_capacity ? symbol_capacity * 2 : 1024;
        Symbol *grown = realloc(symbols, capacity * sizeof *symbols);
        if (!grown)
            return NULL;
        symbols = grown;
        symbol_capacity = capacity;
    }
    return &symbols[symbol_count];
}

/*
 * C++ names are stored coded, "_ZN3geo6Square4areaEv". The C++ library that we
 * link for the window can decode them.
 */
extern char *__cxa_demangle(const char *coded, char *buffer, size_t *length, int *status);

/* A copy of the name, decoded if it is a C++ one. The caller frees it. */
static char *readable_name(const char *coded)
{
    if (coded[0] == '_' && coded[1] == 'Z') {
        int status = -1;
        char *plain = __cxa_demangle(coded, NULL, NULL, &status);
        if (plain && !status)
            return plain;
        free(plain);
    }
    return strdup(coded);
}

/* 32-bit symbols: "_main", or "_Sleep@4" and "@fast@8" for other calls. */
static void undecorate(char *name)
{
    char *suffix = strrchr(name, '@');
    if (suffix && suffix != name && suffix[1] >= '0' && suffix[1] <= '9')
        *suffix = '\0';
    if (name[0] == '_' || name[0] == '@')
        memmove(name, name + 1, strlen(name));
}

static void add_symbol_table(const PeFile *pe, DWORD64 base, int is_program)
{
    for (size_t i = 0; i < pe->symbol_count; i++) {
        IMAGE_SYMBOL raw;
        IMAGE_SECTION_HEADER section;

        memcpy(&raw, pe->data + pe->symbols + i * IMAGE_SIZEOF_SYMBOL, IMAGE_SIZEOF_SYMBOL);
        i += raw.NumberOfAuxSymbols;            /* extra records of this symbol */

        if (!ISFCN(raw.Type) || raw.SectionNumber <= 0 ||
            !pe_section(pe, raw.SectionNumber - 1, &section) ||
            !(section.Characteristics & IMAGE_SCN_MEM_EXECUTE))
            continue;

        Symbol *symbol = new_symbol();
        if (!symbol)
            break;
        char coded[NAME_SIZE];
        if (raw.N.Name.Short) {
            memcpy(coded, raw.N.ShortName, 8);
            coded[8] = '\0';
        } else {
            size_t offset = raw.N.Name.Long;
            if (offset >= pe->strings_size)
                continue;
            size_t length = strnlen(pe->strings + offset, pe->strings_size - offset);
            if (length >= sizeof coded)
                length = sizeof coded - 1;
            memcpy(coded, pe->strings + offset, length);
            coded[length] = '\0';
        }
        if (pe->bits == 32)
            undecorate(coded);
        symbol->start = base + section.VirtualAddress + raw.Value;
        symbol->end = base + section.VirtualAddress + section.Misc.VirtualSize;
        symbol->module = base;
        symbol->is_program = is_program;
        symbol->name = readable_name(coded);
        if (symbol->name)
            symbol_count++;
    }
    if (symbol_count)
        qsort(symbols, symbol_count, sizeof *symbols, by_address);
}

static unsigned char *read_whole_file(HANDLE file, size_t *size)
{
    LARGE_INTEGER length, start = {0};

    if (!file || !GetFileSizeEx(file, &length) ||
        length.QuadPart <= 0 || length.QuadPart > MAX_FILE_SIZE ||
        !SetFilePointerEx(file, start, NULL, FILE_BEGIN))
        return NULL;

    unsigned char *data = malloc((size_t)length.QuadPart);
    DWORD got = 0;
    if (data && (!ReadFile(file, data, (DWORD)length.QuadPart, &got, NULL) ||
                 got != (DWORD)length.QuadPart)) {
        free(data);
        return NULL;
    }
    *size = got;
    return data;
}

static const Symbol *symbol_containing(DWORD64 address)
{
    size_t low = 0, high = symbol_count;

    while (low < high) {                /* first symbol that starts after it */
        size_t middle = low + (high - low) / 2;
        if (symbols[middle].start <= address)
            low = middle + 1;
        else
            high = middle;
    }
    if (low == 0 || address >= symbols[low - 1].end)
        return NULL;
    return &symbols[low - 1];
}

/* ---- modules ---------------------------------------------------------- */

/* How many bytes the module takes in memory, from its own PE header. */
static DWORD module_size(HANDLE process, DWORD64 base)
{
    IMAGE_DOS_HEADER dos;
    IMAGE_NT_HEADERS64 nt;

    if (!ReadProcessMemory(process, (const void *)(uintptr_t)base, &dos, sizeof dos, NULL) ||
        !ReadProcessMemory(process, (const void *)(uintptr_t)(base + dos.e_lfanew),
                           &nt, sizeof nt, NULL))
        return 0;
    /* this field sits at the same place for 32 and 64 bit modules */
    return nt.OptionalHeader.SizeOfImage;
}

DWORD64 symbols_function_start(DWORD64 address)
{
    const Symbol *symbol = symbol_containing(address);
    return symbol ? symbol->start : 0;
}

/* Where the next function starts, or the section ends. 0: unknown. */
DWORD64 symbols_function_end(DWORD64 address)
{
    const Symbol *symbol = symbol_containing(address);
    if (!symbol)
        return 0;
    for (const Symbol *next = symbol + 1; next < symbols + symbol_count; next++)
        if (next->start > symbol->start)
            return next->start < symbol->end ? next->start : symbol->end;
    return symbol->end;
}

void symbols_init(HANDLE process, int bits)
{
    program_bits = bits;
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES);
    SymInitialize(process, NULL, FALSE);
}

/* A program or DLL appeared in the process. */
void symbols_add_module(HANDLE process, HANDLE file, DWORD64 base, int is_program)
{
    char path[1024];
    PeFile pe;
    size_t size;

    if (!file)
        return;
    DWORD length = GetFinalPathNameByHandleA(file, path, sizeof path, FILE_NAME_NORMALIZED);
    if (length == 0 || length >= sizeof path)
        return;
    const char *name = strncmp(path, "\\\\?\\", 4) == 0 ? path + 4 : path;
    unsigned char *data = read_whole_file(file, &size);
    int readable = data && pe_open(&pe, data, size);

    /* a 32-bit program also carries some 64-bit DLLs of Windows: not its code */
    if (!(readable && program_bits == 32 && pe.bits == 64)) {
        DWORD mapped = module_size(process, base);
        SymLoadModuleEx(process, file, name, NULL, base, mapped, NULL, 0);
        modules_add(name, base, mapped);
        if (is_program)
            source_set_program(name);
        if (readable) {
            add_symbol_table(&pe, base, is_program);
            lines_add(&pe, base);
            debuginfo_add(&pe, base, mapped);
        }
    }
    free(data);
}

/* How many bytes of the program a loaded module takes; 0 if unknown. */
DWORD64 symbols_module_size(HANDLE process, DWORD64 base)
{
    IMAGEHLP_MODULE64 module = { .SizeOfStruct = sizeof module };
    return SymGetModuleInfo64(process, base, &module) ? module.ImageSize : 0;
}

void symbols_remove_module(HANDLE process, DWORD64 base)
{
    size_t kept = 0;
    for (size_t i = 0; i < symbol_count; i++) {
        if (symbols[i].module != base)
            symbols[kept++] = symbols[i];
        else
            free(symbols[i].name);
    }
    symbol_count = kept;
    modules_remove(base);
    lines_remove(base);
    debuginfo_remove(base);
    SymUnloadModule64(process, base);
}

void symbols_close(HANDLE process)
{
    SymCleanup(process);
    for (size_t i = 0; i < symbol_count; i++)
        free(symbols[i].name);
    free(symbols);
    symbols = NULL;
    symbol_count = symbol_capacity = 0;
    modules_clear();
    lines_clear();
    debuginfo_clear();
}

/* ---- lookups ---------------------------------------------------------- */

/* Where "operator" stands in a name, or NULL. */
static char *find_operator(char *name)
{
    for (char *at = name; (at = strstr(at, "operator")) != NULL; at += 8)
        if (at == name || at[-1] == ':' || at[-1] == ' ')
            return at;
    return NULL;
}

/* "int geo::larger<int>(int, int) const" becomes "geo::larger<int>". */
static void strip_signature(char *name)
{
    size_t length = strlen(name);
    static const char *const after[] = { " const", " volatile", " &&", " &" };

    for (size_t i = 0; i < sizeof after / sizeof *after;) {
        size_t n = strlen(after[i]);
        if (length >= n && strcmp(name + length - n, after[i]) == 0) {
            length -= n;
            name[length] = '\0';
            i = 0;
        } else {
            i++;
        }
    }
    if (length && name[length - 1] == ')') {              /* the parameters */
        int depth = 0;
        for (size_t i = length; i-- > 0;) {
            if (name[i] == ')') {
                depth++;
            } else if (name[i] == '(' && --depth == 0) {
                name[i] = '\0';
                break;
            }
        }
    }

    /* a return type, as template functions have: up to the last space */
    const char *op = find_operator(name);
    size_t end = op ? (size_t)(op - name) : strlen(name), from = 0;
    int depth = 0;
    for (size_t i = 0; i < end; i++) {
        if (strchr("<([{", name[i]))
            depth++;
        else if (strchr(">)]}", name[i]))
            depth--;
        else if (name[i] == ' ' && !depth)
            from = i + 1;
    }
    memmove(name, name + from, strlen(name + from) + 1);
}

/* "geo::Box<int>::get" becomes "geo::Box::get". */
static void strip_templates(char *name)
{
    char *out = name;
    int depth = 0;

    for (const char *in = name; *in;) {
        if (!depth && strncmp(in, "operator", 8) == 0) {   /* < is part of it */
            size_t n = 8 + strspn(in + 8, "<>=-+*/%^&|!~,");
            memmove(out, in, n);
            out += n;
            in += n;
            continue;
        }
        if (*in == '<')
            depth++;
        else if (*in == '>' && depth)
            depth--;
        else if (!depth)
            *out++ = *in;
        in++;
    }
    while (out > name && out[-1] == ' ')
        out--;
    *out = '\0';
}

/* Is "typed" the last part of the name, after some "::"? */
static int ends_in_scope(const char *name, const char *typed)
{
    size_t length = strlen(name), n = strlen(typed);
    return length > n + 2 && strcmp(name + length - n, typed) == 0 &&
           strncmp(name + length - n - 2, "::", 2) == 0;
}

/* How well a function's name answers to what was typed. 0: not at all. */
static int name_rank(const char *name, const char *typed)
{
    if (strcmp(name, typed) == 0)
        return 5;
    if (!strpbrk(name, "(<:") || strstr(name, " [clone "))
        return 0;                       /* a C name must be typed as it is */

    char plain[NAME_SIZE];
    snprintf(plain, sizeof plain, "%s", name);
    strip_signature(plain);
    if (strcmp(plain, typed) == 0)
        return 4;
    if (ends_in_scope(plain, typed))
        return 3;
    strip_templates(plain);
    if (strcmp(plain, typed) == 0)
        return 2;
    return ends_in_scope(plain, typed);
}

/*
 * The functions a name stands for: in C++ there may be several. Only the best
 * matches count, and the program's own win over those of DLLs. Returns how many
 * there are, which may be more than were stored.
 */
int symbols_find_all(HANDLE process, const char *name, DWORD64 *addresses, int max)
{
    char *typed = readable_name(name);  /* a coded name may be typed too */

    for (int want_program = 1; typed && want_program >= 0; want_program--) {
        int best = 0, count = 0;
        DWORD64 last = 0;
        for (size_t i = 0; i < symbol_count; i++) {     /* in address order */
            if (symbols[i].is_program != want_program)
                continue;
            int rank = name_rank(symbols[i].name, typed);
            if (!rank || rank < best)
                continue;
            if (rank > best) {
                best = rank;
                count = 0;
            } else if (symbols[i].start == last) {
                continue;               /* two names for one function */
            }
            last = symbols[i].start;
            if (count < max)
                addresses[count] = last;
            count++;
        }
        if (count) {
            free(typed);
            return count;
        }
    }
    free(typed);

    /* DbgHelp takes these for wildcards, and a row of them hangs it */
    if (strpbrk(name, "*#"))
        return 0;

    DbgHelpSymbol found = {0};
    found.info.SizeOfStruct = sizeof found.info;
    found.info.MaxNameLen = 255;
    if (!SymFromName(process, name, &found.info))
        return 0;
    addresses[0] = found.info.Address;
    return 1;
}

int symbols_find(HANDLE process, const char *name, DWORD64 *address)
{
    return symbols_find_all(process, name, address, 1) > 0;
}

/*
 * A long template name is shortened for reading, to "std::vector<...>::size".
 * The whole one stays for looking up.
 */
static void shorten(const char *name, char *out, size_t size)
{
    if (strlen(name) <= LONG_NAME) {
        snprintf(out, size, "%s", name);
        return;
    }
    size_t used = 0;
    int depth = 0;
    for (const char *in = name; *in && used + 32 < size;) {
        if (!depth && strncmp(in, "operator", 8) == 0) {   /* < is part of it */
            size_t n = 8 + strspn(in + 8, "<>=-+*/%^&|!~,");
            n = n < 24 ? n : 24;
            memcpy(out + used, in, n);
            used += n;
            in += n;
            continue;
        }
        if (*in == '<') {
            if (!depth++) {
                memcpy(out + used, "<...>", 5);
                used += 5;
            }
        } else if (*in == '>' && depth) {
            depth--;
        } else if (!depth) {
            out[used++] = *in;
        }
        in++;
    }
    out[used] = '\0';
}

/* The whole name of the function an address is in, or NULL. */
const char *symbols_function_name(DWORD64 address)
{
    const Symbol *symbol = symbol_containing(address);
    return symbol ? symbol->name : NULL;
}

/*
 * A short name for labels: "main", "main+0x12" or "kernel32!Sleep". Returns 0
 * if there is no trustworthy one.
 */
int symbols_name(HANDLE process, DWORD64 address, char *name, size_t size)
{
    const Symbol *own = symbol_containing(address);
    if (own) {
        shorten(own->name, name, size);
        size_t used = strlen(name);
        if (address != own->start && used < size)
            snprintf(name + used, size - used, "+0x%llx",
                     (unsigned long long)(address - own->start));
        return 1;
    }

    IMAGEHLP_MODULE64 module = { .SizeOfStruct = sizeof module };
    DbgHelpSymbol found = {0};
    DWORD64 offset = 0;
    found.info.SizeOfStruct = sizeof found.info;
    found.info.MaxNameLen = 255;
    /* DLL exports say little about code further on, so only exact hits */
    if (!SymFromAddr(process, address, &offset, &found.info) || offset != 0 ||
        found.info.Address != address ||
        !SymGetModuleInfo64(process, address, &module))
        return 0;
    snprintf(name, size, "%s!%s", module.ModuleName, found.info.Name);
    return 1;
}

typedef struct {
    const char *name;
    DWORD64 base;
} ModuleSearch;

static BOOL CALLBACK match_module(PCSTR name, DWORD64 base, PVOID context)
{
    ModuleSearch *search = context;
    if (_stricmp(name, search->name) != 0)
        return TRUE;                    /* go on looking */
    search->base = base;
    return FALSE;
}

DWORD64 symbols_module_base(HANDLE process, const char *name)
{
    ModuleSearch search = { name, 0 };
    SymEnumerateModules64(process, match_module, &search);
    return search.base;
}

int symbols_module_of(HANDLE process, DWORD64 address, char *name, size_t size,
                      DWORD64 *base)
{
    IMAGEHLP_MODULE64 module = { .SizeOfStruct = sizeof module };
    if (!SymGetModuleInfo64(process, address, &module))
        return 0;
    snprintf(name, size, "%s", module.ModuleName);
    *base = module.BaseOfImage;
    return 1;
}

/* For example "0x00007ff6a1b21463 main+0x12 [program]" */
void symbols_describe(HANDLE process, DWORD64 address, char *text, size_t size)
{
    IMAGEHLP_MODULE64 module = { .SizeOfStruct = sizeof module };
    int known_module = SymGetModuleInfo64(process, address, &module);
    const char *module_name = known_module ? module.ModuleName : "?";
    int digits = program_bits / 4;

    const Symbol *own = symbol_containing(address);
    if (own) {
        char name[512];
        shorten(own->name, name, sizeof name);
        snprintf(text, size, "0x%0*llx %s+0x%llx [%s]", digits, (unsigned long long)address,
                 name, (unsigned long long)(address - own->start), module_name);
        return;
    }

    DbgHelpSymbol found = {0};
    DWORD64 offset = 0;
    found.info.SizeOfStruct = sizeof found.info;
    found.info.MaxNameLen = 255;
    /* with few symbols, DbgHelp may answer with one that starts after us */
    if (SymFromAddr(process, address, &offset, &found.info) &&
        found.info.Address <= address)
        snprintf(text, size, "0x%0*llx %s+0x%llx [%s]", digits, (unsigned long long)address,
                 found.info.Name, (unsigned long long)offset, module_name);
    else if (known_module)
        snprintf(text, size, "0x%0*llx %s+0x%llx", digits, (unsigned long long)address,
                 module_name, (unsigned long long)(address - module.BaseOfImage));
    else
        snprintf(text, size, "0x%0*llx", digits, (unsigned long long)address);
}
