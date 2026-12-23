/*
 * Which source line an address belongs to, and the reverse.
 *
 * "gcc -g" stores this in the program as DWARF line programs, in the section
 * .debug_line: a tiny machine whose output is a table of (address, file, line).
 * Programs that have a PDB file instead are answered by DbgHelp.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "haltscope.h"
#include <dbghelp.h>        /* needs windows.h first, from haltscope.h */

typedef struct {
    DWORD64 address;
    DWORD64 module;         /* base of the program or DLL it came from */
    unsigned file;          /* index into files[] */
    int line;
    unsigned order;         /* keeps rows at one address as they were written */
    unsigned char is_stmt;  /* a good place to stop */
    unsigned char end;      /* first address after a run of code */
} Row;

typedef struct {
    const unsigned char *at, *end;
    int bad;                /* ran past the end: stop trusting this unit */
} Reader;

typedef struct {
    const unsigned char *data;
    size_t size;
} Section;

#define MAX_MODULES 1024

static Row *rows;
static size_t row_count, row_capacity;
static char **files;
static size_t file_count, file_capacity;
static DWORD64 modules[MAX_MODULES];    /* bases, to search their PDB files */
static size_t module_count;

/* ---- reading the encoding --------------------------------------------- */

static uint64_t read_bytes(Reader *r, uint64_t count)
{
    uint64_t value = 0;

    if (count > (uint64_t)(r->end - r->at)) {
        r->bad = 1;
        r->at = r->end;
        return 0;
    }
    for (uint64_t i = 0; i < count && i < 8; i++)
        value |= (uint64_t)r->at[i] << (8 * i);
    r->at += count;
    return value;
}

/* DWARF's variable length numbers: 7 bits per byte, top bit means "more" */
static uint64_t read_leb(Reader *r, int is_signed)
{
    uint64_t value = 0;
    int shift = 0;

    while (r->at < r->end) {
        unsigned char byte = *r->at++;
        if (shift < 64)
            value |= (uint64_t)(byte & 0x7F) << shift;
        shift += 7;
        if (!(byte & 0x80)) {
            if (is_signed && shift < 64 && (byte & 0x40))
                value |= ~(uint64_t)0 << shift;
            return value;
        }
    }
    r->bad = 1;
    return 0;
}

static const char *read_text(Reader *r)
{
    const unsigned char *start = r->at;
    const unsigned char *zero = memchr(start, 0, (size_t)(r->end - start));

    if (!zero) {
        r->bad = 1;
        r->at = r->end;
        return "";
    }
    r->at = zero + 1;
    return (const char *)start;
}

static const char *text_in(Section section, uint64_t offset)
{
    if (!section.data || offset >= section.size ||
        !memchr(section.data + offset, 0, section.size - offset))
        return "";
    return (const char *)section.data + offset;
}

/* ---- the table -------------------------------------------------------- */

/* Keeps one copy of each path and returns its index. */
static unsigned keep_file(const char *path)
{
    for (size_t i = 0; i < file_count; i++)
        if (strcmp(files[i], path) == 0)
            return (unsigned)i;

    if (file_count == file_capacity) {
        size_t capacity = file_capacity ? file_capacity * 2 : 64;
        char **grown = realloc(files, capacity * sizeof *files);
        if (!grown)
            return 0;
        files = grown;
        file_capacity = capacity;
    }
    files[file_count] = malloc(strlen(path) + 1);
    if (!files[file_count])
        return 0;
    strcpy(files[file_count], path);
    return (unsigned)file_count++;
}

static void add_row(Row row)
{
    if (row_count == row_capacity) {
        size_t capacity = row_capacity ? row_capacity * 2 : 1024;
        Row *grown = realloc(rows, capacity * sizeof *rows);
        if (!grown)
            return;
        rows = grown;
        row_capacity = capacity;
    }
    row.order = (unsigned)row_count;
    rows[row_count++] = row;
}

static int by_address(const void *a, const void *b)
{
    const Row *x = a, *y = b;
    if (x->address != y->address)
        return x->address < y->address ? -1 : 1;
    if (x->end != y->end)                   /* a run ends before the next starts */
        return x->end ? -1 : 1;
    return x->order < y->order ? -1 : x->order > y->order;
}

/* ---- one compilation unit ----------------------------------------------- */

static int is_absolute(const char *path)
{
    return path[0] == '/' || path[0] == '\\' || (path[0] && path[1] == ':');
}

static unsigned keep_path(const char *base, const char *folder, const char *name)
{
    char path[1024];

    if (is_absolute(name) || !*folder)
        snprintf(path, sizeof path, "%s", name);
    else if (is_absolute(folder) || !*base || strcmp(base, folder) == 0)
        snprintf(path, sizeof path, "%s/%s", folder, name);
    else
        snprintf(path, sizeof path, "%s/%s/%s", base, folder, name);
    return keep_file(path);
}

/*
 * DWARF 5 first describes the layout of its folder and file entries, then
 * lists them. Returns the path of one entry.
 */
static const char *read_entry(Reader *r, const uint64_t *layout, int fields,
                              Section strings, Section line_strings,
                              int offset_size, uint64_t *folder)
{
    const char *path = "";

    for (int i = 0; i < fields; i++) {
        uint64_t what = layout[2 * i], form = layout[2 * i + 1];
        const char *text = NULL;
        uint64_t number = 0;

        switch (form) {
        case 0x08: text = read_text(r); break;                          /* string */
        case 0x0e: text = text_in(strings, read_bytes(r, offset_size)); break;
        case 0x1f: text = text_in(line_strings, read_bytes(r, offset_size)); break;
        case 0x0b: number = read_bytes(r, 1); break;                    /* data1 */
        case 0x05: number = read_bytes(r, 2); break;
        case 0x06: number = read_bytes(r, 4); break;
        case 0x07: number = read_bytes(r, 8); break;
        case 0x0f: number = read_leb(r, 0); break;                      /* udata */
        case 0x1e: read_bytes(r, 16); break;                            /* MD5 */
        case 0x09: read_bytes(r, read_leb(r, 0)); break;                /* block */
        default:   r->bad = 1; break;
        }
        if (what == 1 && text)          /* the path */
            path = text;
        if (what == 2)                  /* number of its folder */
            *folder = number;
    }
    return path;
}

#define MAX_FOLDERS 512
#define MAX_UNIT_FILES 2048

/*
 * Reads the folder and file tables. numbers[n] becomes our index for the file
 * that the line program calls n.
 */
static int read_tables(Reader *r, int version, int offset_size, Section strings,
                       Section line_strings, unsigned *numbers)
{
    const char *folders[MAX_FOLDERS];
    uint64_t folder_count = 0;
    int count = 0;

    if (version >= 5) {
        for (int table = 0; table < 2; table++) {       /* folders, then files */
            uint64_t layout[2 * 8];
            int fields = (int)read_bytes(r, 1);
            if (fields > 8)
                return 0;
            for (int i = 0; i < 2 * fields; i++)
                layout[i] = read_leb(r, 0);

            uint64_t entries = read_leb(r, 0);
            if (!fields && entries)         /* would read nothing, endlessly */
                return 0;
            for (uint64_t i = 0; i < entries && !r->bad; i++) {
                uint64_t folder = 0;
                const char *path = read_entry(r, layout, fields, strings,
                                              line_strings, offset_size, &folder);
                if (table == 0 && folder_count < MAX_FOLDERS)
                    folders[folder_count++] = path;
                else if (table == 1 && count < MAX_UNIT_FILES)
                    numbers[count++] = keep_path(folder_count ? folders[0] : "",
                                                 folder < folder_count ? folders[folder] : "",
                                                 path);
            }
        }
    } else {
        const char *name;
        folders[folder_count++] = "";           /* 0: where it was compiled */
        while (*(name = read_text(r)) && !r->bad)
            if (folder_count < MAX_FOLDERS)
                folders[folder_count++] = name;
        numbers[count++] = 0;                   /* files start at 1 */
        while (*(name = read_text(r)) && !r->bad) {
            uint64_t folder = read_leb(r, 0);
            read_leb(r, 0);                     /* time */
            read_leb(r, 0);                     /* size */
            if (count < MAX_UNIT_FILES)
                numbers[count++] = keep_path("", folder < folder_count ? folders[folder] : "",
                                             name);
        }
    }
    return count;
}

static void parse_unit(Reader r, int offset_size, Section strings,
                       Section line_strings, const PeFile *pe, DWORD64 base)
{
    static unsigned numbers[MAX_UNIT_FILES];
    unsigned char operands[256] = {0};

    int version = (int)read_bytes(&r, 2);
    if (version < 2 || version > 5)
        return;
    if (version >= 5)
        read_bytes(&r, 2);                      /* address and segment size */
    uint64_t header_length = read_bytes(&r, offset_size);
    if (r.bad || header_length > (uint64_t)(r.end - r.at))
        return;
    const unsigned char *program = r.at + header_length;

    unsigned minimum_length = (unsigned)read_bytes(&r, 1);
    if (version >= 4)
        read_bytes(&r, 1);                      /* operations per instruction */
    int default_is_stmt = (int)read_bytes(&r, 1);
    int line_base = (signed char)read_bytes(&r, 1);
    unsigned line_range = (unsigned)read_bytes(&r, 1);
    unsigned opcode_base = (unsigned)read_bytes(&r, 1);
    if (!line_range || !opcode_base)
        return;
    for (unsigned i = 1; i < opcode_base; i++)
        operands[i] = (unsigned char)read_bytes(&r, 1);

    int count = read_tables(&r, version, offset_size, strings, line_strings, numbers);
    if (r.bad || !count)
        return;

    /* now run the line program */
    r.at = program;
    uint64_t address = 0, file = 1;
    int line = 1, is_stmt = default_is_stmt;
    size_t run_start = row_count;
    int dead_run = 0;

    while (r.at < r.end && !r.bad) {
        unsigned opcode = (unsigned)read_bytes(&r, 1);
        int emit = 0, end = 0;

        if (opcode >= opcode_base) {            /* advance both and emit */
            unsigned adjusted = opcode - opcode_base;
            address += (uint64_t)(adjusted / line_range) * minimum_length;
            line += line_base + (int)(adjusted % line_range);
            emit = 1;
        } else if (opcode == 0) {               /* extended */
            uint64_t length = read_leb(&r, 0);
            if (!length || length > (uint64_t)(r.end - r.at))
                break;
            const unsigned char *next = r.at + length;
            unsigned extended = (unsigned)read_bytes(&r, 1);
            if (extended == 1)
                emit = end = 1;
            else if (extended == 2)
                address = read_bytes(&r, length - 1);
            r.at = next;
        } else {
            switch (opcode) {
            case 1: emit = 1; break;                                /* copy */
            case 2: address += read_leb(&r, 0) * minimum_length; break;
            case 3: line += (int)(int64_t)read_leb(&r, 1); break;
            case 4: file = read_leb(&r, 0); break;
            case 6: is_stmt = !is_stmt; break;
            case 8: address += (uint64_t)((255 - opcode_base) / line_range) *
                               minimum_length; break;
            case 9: address += read_bytes(&r, 2); break;
            default:
                for (unsigned i = 0; i < operands[opcode]; i++)
                    read_leb(&r, 0);
                break;
            }
        }
        if (!emit)
            continue;

        /* code the linker threw away keeps addresses near zero: skip it */
        if (row_count == run_start && address < pe->image_base)
            dead_run = 1;
        if (!dead_run)
            add_row((Row){ .address = address - pe->image_base + base,
                           .module = base,
                           .file = file < (uint64_t)count ? numbers[file] : 0,
                           .line = line,
                           .is_stmt = (unsigned char)(is_stmt != 0),
                           .end = (unsigned char)end });
        if (end) {
            address = 0;
            file = 1;
            line = 1;
            is_stmt = default_is_stmt;
            run_start = row_count;
            dead_run = 0;
        }
    }
}

void lines_add(const PeFile *pe, DWORD64 base)
{
    Section line = {0}, strings = {0}, line_strings = {0};

    if (module_count < MAX_MODULES)
        modules[module_count++] = base;

    line.data = pe_find_section(pe, ".debug_line", &line.size);
    if (!line.data)
        return;
    strings.data = pe_find_section(pe, ".debug_str", &strings.size);
    line_strings.data = pe_find_section(pe, ".debug_line_str", &line_strings.size);
    if (!file_count)
        keep_file("?");                         /* index 0 */

    Reader all = { line.data, line.data + line.size, 0 };
    while (all.at < all.end) {
        int offset_size = 4;
        uint64_t length = read_bytes(&all, 4);
        if (length == 0xFFFFFFFFu) {            /* 64-bit DWARF */
            offset_size = 8;
            length = read_bytes(&all, 8);
        }
        if (all.bad || !length || length > (uint64_t)(all.end - all.at))
            break;
        Reader unit = { all.at, all.at + length, 0 };
        parse_unit(unit, offset_size, strings, line_strings, pe, base);
        all.at += length;
    }
    if (row_count)
        qsort(rows, row_count, sizeof *rows, by_address);
}

void lines_remove(DWORD64 base)
{
    size_t kept = 0;
    for (size_t i = 0; i < row_count; i++)
        if (rows[i].module != base)
            rows[kept++] = rows[i];
    row_count = kept;

    for (size_t i = 0; i < module_count; i++)
        if (modules[i] == base)
            modules[i--] = modules[--module_count];
}

void lines_clear(void)
{
    for (size_t i = 0; i < file_count; i++)
        free(files[i]);
    free(files);
    free(rows);
    files = NULL;
    rows = NULL;
    file_count = file_capacity = row_count = row_capacity = module_count = 0;
}

/* ---- lookups ---------------------------------------------------------- */

int lines_at(HANDLE process, DWORD64 address, SourceLine *out)
{
    size_t low = 0, high = row_count;

    while (low < high) {                        /* first row after the address */
        size_t middle = low + (high - low) / 2;
        if (rows[middle].address <= address)
            low = middle + 1;
        else
            high = middle;
    }
    if (low && !rows[low - 1].end) {
        const Row *row = &rows[low - 1];
        out->file = files[row->file];
        out->line = row->line;
        out->is_start = row->address == address && row->is_stmt;
        return 1;
    }

    IMAGEHLP_LINE64 found = { .SizeOfStruct = sizeof found };
    DWORD offset = 0;
    if (!SymGetLineFromAddr64(process, address, &offset, &found))
        return 0;
    if (!file_count)
        keep_file("?");
    unsigned file = keep_file(found.FileName);
    out->file = files[file];
    out->line = (int)found.LineNumber;
    out->is_start = offset == 0;
    return 1;
}

/* Is "wanted" the end of "path"? Case and the kind of slash do not matter. */
static int same_file(const char *path, const char *wanted)
{
    size_t have = strlen(path), want = strlen(wanted);
    if (!want || want > have)
        return 0;
    const char *tail = path + have - want;
    for (size_t i = 0; i < want; i++) {
        char a = tail[i] == '\\' ? '/' : tail[i];
        char b = wanted[i] == '\\' ? '/' : wanted[i];
        if (a >= 'A' && a <= 'Z')
            a += 'a' - 'A';
        if (b >= 'A' && b <= 'Z')
            b += 'a' - 'A';
        if (a != b)
            return 0;
    }
    return tail == path || tail[-1] == '/' || tail[-1] == '\\';
}

/* The best match for "file:line" so far. */
typedef struct {
    const char *file;
    int line;
    int found_line;             /* 0: nothing yet */
    DWORD64 address;
} Search;

static void consider(Search *search, const char *file, int line, DWORD64 address)
{
    if (line < search->line || !same_file(file, search->file))
        return;
    if (!search->found_line || line < search->found_line ||
        (line == search->found_line && address < search->address)) {
        search->found_line = line;
        search->address = address;
    }
}

static BOOL CALLBACK consider_pdb_line(PSRCCODEINFO info, PVOID search)
{
    consider(search, info->FileName, (int)info->LineNumber, info->Address);
    return TRUE;
}

/*
 * The first address of "file:line". A line without code (a comment, a brace)
 * moves on to the next line that has some.
 */
int lines_find(HANDLE process, const char *file, int line, DWORD64 *address, int *found_line)
{
    Search search = { .file = file, .line = line };

    for (size_t i = 0; i < row_count; i++)
        if (!rows[i].end && rows[i].is_stmt)
            consider(&search, files[rows[i].file], rows[i].line, rows[i].address);

    /* nothing in DWARF: go through the line lists of the PDB files */
    for (size_t i = 0; !search.found_line && i < module_count; i++)
        SymEnumLines(process, modules[i], NULL, NULL, consider_pdb_line, &search);

    if (!search.found_line)
        return 0;
    *address = search.address;
    *found_line = search.found_line;
    return 1;
}
