/*
 * Reading a program or DLL file (the "PE" format). The file may be damaged or
 * made to attack a debugger, so every offset and count is checked before use.
 */
#include <stdlib.h>
#include <string.h>

#include "haltscope.h"

int pe_open(PeFile *pe, const unsigned char *data, size_t size)
{
    IMAGE_DOS_HEADER dos;
    IMAGE_NT_HEADERS32 nt32;
    IMAGE_NT_HEADERS64 nt64;

    memset(pe, 0, sizeof *pe);
    pe->data = data;
    pe->size = size;

    if (size < sizeof dos)
        return 0;
    memcpy(&dos, data, sizeof dos);
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0)
        return 0;

    size_t nt = (size_t)dos.e_lfanew;
    if (nt > size || size - nt < sizeof nt64)
        return 0;
    memcpy(&nt32, data + nt, sizeof nt32);
    memcpy(&nt64, data + nt, sizeof nt64);
    if (nt32.Signature != IMAGE_NT_SIGNATURE)
        return 0;

    /* the file header is the same for both sizes, what follows is not */
    if (nt32.FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64) {
        pe->bits = 64;
        pe->image_base = nt64.OptionalHeader.ImageBase;
    } else if (nt32.FileHeader.Machine == IMAGE_FILE_MACHINE_I386) {
        pe->bits = 32;
        pe->image_base = nt32.OptionalHeader.ImageBase;
    } else {
        return 0;
    }

    pe->sections = nt + offsetof(IMAGE_NT_HEADERS32, OptionalHeader) +
                   nt32.FileHeader.SizeOfOptionalHeader;
    pe->section_count = nt32.FileHeader.NumberOfSections;
    if (pe->sections > size ||
        (size - pe->sections) / sizeof(IMAGE_SECTION_HEADER) < (size_t)pe->section_count)
        return 0;

    size_t symbols = nt32.FileHeader.PointerToSymbolTable;
    size_t count = nt32.FileHeader.NumberOfSymbols;
    if (symbols && symbols <= size && (size - symbols) / IMAGE_SIZEOF_SYMBOL >= count) {
        pe->symbols = symbols;
        pe->symbol_count = count;
        /* names longer than 8 characters are in the string table that follows */
        pe->strings = (const char *)data + symbols + count * IMAGE_SIZEOF_SYMBOL;
        pe->strings_size = size - symbols - count * IMAGE_SIZEOF_SYMBOL;
    }
    return 1;
}

int pe_section(const PeFile *pe, int index, IMAGE_SECTION_HEADER *section)
{
    if (index < 0 || index >= pe->section_count)
        return 0;
    memcpy(section, pe->data + pe->sections + (size_t)index * sizeof *section,
           sizeof *section);
    return 1;
}

/*
 * The bytes of a section, such as ".debug_line", and where it is put in memory
 * relative to the start of the module. NULL if there is none.
 */
const unsigned char *pe_find_section(const PeFile *pe, const char *name, size_t *size,
                                     DWORD *rva)
{
    IMAGE_SECTION_HEADER section;

    for (int i = 0; pe_section(pe, i, &section); i++) {
        char own[IMAGE_SIZEOF_SHORT_NAME + 1] = {0};
        const char *found = own;
        memcpy(own, section.Name, IMAGE_SIZEOF_SHORT_NAME);

        if (own[0] == '/') {        /* "/123": the name is in the string table */
            size_t offset = strtoul(own + 1, NULL, 10);
            if (offset >= pe->strings_size ||
                !memchr(pe->strings + offset, 0, pe->strings_size - offset))
                continue;
            found = pe->strings + offset;
        }
        if (strcmp(found, name) != 0)
            continue;

        size_t start = section.PointerToRawData;
        size_t length = section.SizeOfRawData;
        if (section.Misc.VirtualSize && section.Misc.VirtualSize < length)
            length = section.Misc.VirtualSize;      /* without the padding */
        if (start > pe->size || length > pe->size - start)
            return NULL;
        *size = length;
        if (rva)
            *rva = section.VirtualAddress;
        return pe->data + start;
    }
    return NULL;
}
