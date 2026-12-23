/*
 * Turning addresses into names and names into addresses.
 *
 * Windows' DbgHelp library knows DLL exports and Microsoft (PDB) symbols, but
 * not the symbol table that gcc leaves inside a program, so we read that one
 * ourselves. It is part of the PE file format.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "haltscope.h"
#include <dbghelp.h>        /* needs windows.h first, from haltscope.h */

#define NAME_SIZE 128
#define MAX_FILE_SIZE (512u * 1024u * 1024u)

typedef struct {
    DWORD64 start;
    DWORD64 end;            /* end of the section the function lives in */
    char name[NAME_SIZE];
} Symbol;

static Symbol *symbols;     /* functions of the program, sorted by address */
static size_t symbol_count;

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

/*
 * Every offset and count below comes from the file, which may be broken or
 * hostile, so each one is checked against the file size before it is used.
 */
static void parse_symbol_table(const unsigned char *file, size_t size, DWORD64 base)
{
    IMAGE_DOS_HEADER dos;
    IMAGE_NT_HEADERS64 nt;

    if (size < sizeof dos)
        return;
    memcpy(&dos, file, sizeof dos);
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0)
        return;

    size_t nt_offset = (size_t)dos.e_lfanew;
    if (nt_offset > size || size - nt_offset < sizeof nt)
        return;
    memcpy(&nt, file + nt_offset, sizeof nt);
    if (nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64)
        return;

    size_t sections = nt_offset + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
                      nt.FileHeader.SizeOfOptionalHeader;
    size_t section_count = nt.FileHeader.NumberOfSections;
    if (sections > size || (size - sections) / sizeof(IMAGE_SECTION_HEADER) < section_count)
        return;

    size_t table = nt.FileHeader.PointerToSymbolTable;
    size_t count = nt.FileHeader.NumberOfSymbols;
    if (table == 0 || table > size || (size - table) / IMAGE_SIZEOF_SYMBOL < count)
        return;                                 /* stripped, or nonsense */

    /* names longer than 8 characters are in the string table after the symbols */
    const unsigned char *strings = file + table + count * IMAGE_SIZEOF_SYMBOL;
    size_t strings_size = size - table - count * IMAGE_SIZEOF_SYMBOL;

    symbols = malloc((count ? count : 1) * sizeof *symbols);
    if (!symbols)
        return;

    for (size_t i = 0; i < count; i++) {
        IMAGE_SYMBOL raw;
        IMAGE_SECTION_HEADER section;

        memcpy(&raw, file + table + i * IMAGE_SIZEOF_SYMBOL, IMAGE_SIZEOF_SYMBOL);
        i += raw.NumberOfAuxSymbols;            /* extra records of this symbol */

        if (!ISFCN(raw.Type) || raw.SectionNumber <= 0 ||
            (size_t)raw.SectionNumber > section_count)
            continue;
        memcpy(&section, file + sections + (size_t)(raw.SectionNumber - 1) * sizeof section,
               sizeof section);
        if (!(section.Characteristics & IMAGE_SCN_MEM_EXECUTE))
            continue;

        Symbol *symbol = &symbols[symbol_count];
        if (raw.N.Name.Short) {
            memcpy(symbol->name, raw.N.ShortName, 8);
            symbol->name[8] = '\0';
        } else {
            size_t offset = raw.N.Name.Long;
            if (offset >= strings_size)
                continue;
            size_t length = strnlen((const char *)strings + offset, strings_size - offset);
            if (length >= NAME_SIZE)
                length = NAME_SIZE - 1;
            memcpy(symbol->name, strings + offset, length);
            symbol->name[length] = '\0';
        }
        symbol->start = base + section.VirtualAddress + raw.Value;
        symbol->end = base + section.VirtualAddress + section.Misc.VirtualSize;
        symbol_count++;
    }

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
    return nt.OptionalHeader.SizeOfImage;
}

void symbols_add_module(HANDLE process, HANDLE file, DWORD64 base)
{
    char path[1024];

    if (!file)
        return;
    DWORD length = GetFinalPathNameByHandleA(file, path, sizeof path, FILE_NAME_NORMALIZED);
    if (length == 0 || length >= sizeof path)
        return;

    const char *name = strncmp(path, "\\\\?\\", 4) == 0 ? path + 4 : path;
    SymLoadModuleEx(process, file, name, NULL, base, module_size(process, base), NULL, 0);
}

void symbols_load_program(HANDLE process, HANDLE file, DWORD64 base)
{
    size_t size;

    SymSetOptions(SYMOPT_UNDNAME);
    SymInitialize(process, NULL, FALSE);
    symbols_add_module(process, file, base);

    unsigned char *data = read_whole_file(file, &size);
    if (data) {
        parse_symbol_table(data, size, base);
        free(data);
    }
}

void symbols_remove_module(HANDLE process, DWORD64 base)
{
    SymUnloadModule64(process, base);
}

void symbols_close(HANDLE process)
{
    SymCleanup(process);
    free(symbols);
    symbols = NULL;
    symbol_count = 0;
}

/* ---- lookups ---------------------------------------------------------- */

int symbols_find(HANDLE process, const char *name, DWORD64 *address)
{
    for (size_t i = 0; i < symbol_count; i++) {
        if (strcmp(symbols[i].name, name) == 0) {
            *address = symbols[i].start;
            return 1;
        }
    }

    DbgHelpSymbol found = {0};
    found.info.SizeOfStruct = sizeof found.info;
    found.info.MaxNameLen = 255;
    if (!SymFromName(process, name, &found.info))
        return 0;
    *address = found.info.Address;
    return 1;
}

/*
 * A short name for labels: "main", "main+0x12" or "kernel32!Sleep". Returns 0
 * if there is no trustworthy one.
 */
int symbols_name(HANDLE process, DWORD64 address, char *name, size_t size)
{
    const Symbol *own = symbol_containing(address);
    if (own) {
        if (address == own->start)
            snprintf(name, size, "%s", own->name);
        else
            snprintf(name, size, "%s+0x%llx", own->name,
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

/* For example "0x00007ff6a1b21463 main+0x12 [program]" */
void symbols_describe(HANDLE process, DWORD64 address, char *text, size_t size)
{
    IMAGEHLP_MODULE64 module = { .SizeOfStruct = sizeof module };
    int known_module = SymGetModuleInfo64(process, address, &module);
    const char *module_name = known_module ? module.ModuleName : "?";

    const Symbol *own = symbol_containing(address);
    if (own) {
        snprintf(text, size, "0x%016llx %s+0x%llx [%s]", (unsigned long long)address,
                 own->name, (unsigned long long)(address - own->start), module_name);
        return;
    }

    DbgHelpSymbol found = {0};
    DWORD64 offset = 0;
    found.info.SizeOfStruct = sizeof found.info;
    found.info.MaxNameLen = 255;
    /* with few symbols, DbgHelp may answer with one that starts after us */
    if (SymFromAddr(process, address, &offset, &found.info) &&
        found.info.Address <= address)
        snprintf(text, size, "0x%016llx %s+0x%llx [%s]", (unsigned long long)address,
                 found.info.Name, (unsigned long long)offset, module_name);
    else if (known_module)
        snprintf(text, size, "0x%016llx %s+0x%llx", (unsigned long long)address,
                 module_name, (unsigned long long)(address - module.BaseOfImage));
    else
        snprintf(text, size, "0x%016llx", (unsigned long long)address);
}
