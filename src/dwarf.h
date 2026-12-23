/*
 * DWARF is the debug information "gcc -g" puts into a program. lines.c reads
 * the line numbers, dwarf.c the functions, variables and types, frames.c where
 * each function keeps its stack frame.
 */
#ifndef HALTSCOPE_DWARF_H
#define HALTSCOPE_DWARF_H

#include <stdint.h>
#include <string.h>

#include "haltscope.h"

/* ---- reading the encoding --------------------------------------------- */

typedef struct {
    const unsigned char *at, *end;
    int bad;                /* ran past the end: stop trusting this */
} Reader;

typedef struct {
    const unsigned char *data;
    size_t size;
} Section;

/* A reader from an offset into a section to its end. */
static inline Reader reader_at(Section section, uint64_t offset)
{
    Reader r = { section.data, section.data, offset >= section.size };
    if (!r.bad) {
        r.at += offset;
        r.end += section.size;
    }
    return r;
}

static inline uint64_t read_bytes(Reader *r, uint64_t count)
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
static inline uint64_t read_leb(Reader *r, int is_signed)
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

/* A block of so many bytes, skipped over. NULL if it does not fit. */
static inline const unsigned char *read_block(Reader *r, uint64_t count)
{
    const unsigned char *start = r->at;

    if (count > (uint64_t)(r->end - r->at)) {
        r->bad = 1;
        r->at = r->end;
        return NULL;
    }
    r->at += count;
    return start;
}

static inline const char *read_text(Reader *r)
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

static inline const char *text_in(Section section, uint64_t offset)
{
    if (!section.data || offset >= section.size ||
        !memchr(section.data + offset, 0, section.size - offset))
        return "";
    return (const char *)section.data + offset;
}

/* A register by the number DWARF gives it, which is not the CPU's own. */
static inline int dwarf_register(const Registers *registers, int bits, uint64_t number,
                                 DWORD64 *value)
{
    static const int wide[17] = {
        REG_AX, REG_DX, REG_CX, REG_BX, REG_SI, REG_DI, REG_BP, REG_SP,
        8, 9, 10, 11, 12, 13, 14, 15, -1 /* rip */
    };

    if (number == (bits == 64 ? 16u : 8u))
        *value = registers->ip;
    else if (bits == 64 && number < 16)
        *value = registers->general[wide[number]];
    else if (bits == 32 && number < 8)
        *value = registers->general[number];    /* here the order is the CPU's */
    else
        return 0;
    return 1;
}

/* ---- the debug information of the loaded modules ------------------------ */

typedef struct Unit Unit;

typedef struct {
    DWORD64 base, size;         /* where the program or DLL is loaded */
    DWORD64 image_base;         /* where it was linked to be */
    int bits;                   /* 32 or 64 */
    Section info, abbrev, str, line_str, str_offsets, addr, ranges, rnglists, loc;
    Section debug_frame, eh_frame;
    uint64_t eh_frame_address;  /* link time */
    unsigned char *storage;     /* our copy of those sections */
    Unit *units;                /* one per source file, found on demand */
    size_t unit_count;
    int indexed;
} Module;

void debuginfo_add(const PeFile *pe, DWORD64 base, DWORD64 size);
void debuginfo_remove(DWORD64 base);
void debuginfo_clear(void);
Module *debuginfo_at(DWORD64 address);          /* NULL: no debug information */
Module *debuginfo_module(size_t index);         /* NULL after the last */

/* ---- one entry of the debug information (a "DIE") ----------------------- */

enum {
    TAG_array_type = 0x01, TAG_class_type = 0x02, TAG_enumeration_type = 0x04,
    TAG_formal_parameter = 0x05, TAG_lexical_block = 0x0b, TAG_member = 0x0d,
    TAG_pointer_type = 0x0f, TAG_reference_type = 0x10, TAG_compile_unit = 0x11,
    TAG_structure_type = 0x13, TAG_subroutine_type = 0x15, TAG_typedef = 0x16,
    TAG_union_type = 0x17, TAG_inheritance = 0x1c, TAG_inlined_subroutine = 0x1d,
    TAG_module = 0x1e, TAG_subrange_type = 0x21, TAG_base_type = 0x24,
    TAG_const_type = 0x26, TAG_enumerator = 0x28, TAG_subprogram = 0x2e,
    TAG_variable = 0x34, TAG_volatile_type = 0x35, TAG_restrict_type = 0x37,
    TAG_namespace = 0x39, TAG_rvalue_reference_type = 0x42, TAG_atomic_type = 0x47
};

/* which fields of a Die are set */
enum {
    HAS_LOW = 1 << 0, HAS_HIGH = 1 << 1, HIGH_IS_SIZE = 1 << 2, HAS_RANGES = 1 << 3,
    RANGES_IS_INDEX = 1 << 4, HAS_LOCLIST = 1 << 5, HAS_TYPE = 1 << 6,
    HAS_SIBLING = 1 << 7, HAS_SPECIFICATION = 1 << 8, HAS_ORIGIN = 1 << 9,
    HAS_BYTE_SIZE = 1 << 10, HAS_MEMBER_LOCATION = 1 << 11, HAS_BIT_SIZE = 1 << 12,
    HAS_BIT_OFFSET = 1 << 13, HAS_DATA_BIT_OFFSET = 1 << 14, HAS_UPPER = 1 << 15,
    HAS_LOWER = 1 << 16, HAS_COUNT = 1 << 17, HAS_CONST = 1 << 18,
    IS_DECLARATION = 1 << 19, IS_ARTIFICIAL = 1 << 20, IS_EXTERNAL = 1 << 21,
    HAS_FRAME_LIST = 1 << 22
};

typedef struct {
    uint64_t offset, next;      /* of the entry, and of what follows it */
    unsigned tag;               /* 0: the end of a list of children */
    int has_children;
    unsigned has;
    const char *name, *linkage_name;
    uint64_t low_pc, high_pc, ranges;
    const unsigned char *location, *frame_base;
    size_t location_size, frame_base_size;
    uint64_t frame_list;        /* a frame base that moves: see below */
    uint64_t type, sibling, specification, origin;
    uint64_t byte_size, encoding, member_location;
    uint64_t bit_size, bit_offset, data_bit_offset;
    uint64_t upper_bound, lower_bound, count;
    uint64_t const_value;
} Die;

int die_read(Module *module, uint64_t offset, Die *die);
int die_child(Module *module, const Die *parent, Die *child);
int die_sibling(Module *module, Die *die);
int die_contains(Module *module, const Die *die, uint64_t address);
/* Fills in the name and type that another entry holds for this one. */
void die_complete(Module *module, Die *die);
/* The root entry of source file number index; 0 after the last. */
int debuginfo_unit(Module *module, size_t index, Die *root);
/* The function at a link time address. */
int debuginfo_function(Module *module, uint64_t address, Die *function);
/* The root entry of the source file an entry is in. */
int debuginfo_unit_of(Module *module, uint64_t offset, Die *root);
/* How many bytes an address takes where this entry is. */
int debuginfo_address_size(Module *module, uint64_t offset);
/* In a list of "from here to there, look here", the part for an address. */
int debuginfo_list_entry(Module *module, uint64_t die_offset, uint64_t list,
                         uint64_t address, const unsigned char **code, size_t *size);

/* frames.c: the address a function's variables are counted from */
int frames_cfa(const Module *module, uint64_t address, const Registers *registers,
               DWORD64 *cfa);

#endif
