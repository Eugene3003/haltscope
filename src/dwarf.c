/*
 * The functions, variables and types in .debug_info. It is a tree of entries;
 * what fields an entry has is described apart, in .debug_abbrev. Everything is
 * read straight from our copy of the sections, and every offset is checked,
 * because a program may be damaged or made to attack its debugger.
 */
#include <stdlib.h>

#include "dwarf.h"

#define MAX_MODULES 1024
#define MAX_SECTIONS_SIZE (512u * 1024u * 1024u)
#define MAX_ABBREV_CODE 65536
#define NO_OFFSET UINT64_MAX

typedef struct {
    uint64_t attribute, form;
    int64_t implicit;
} AttributeSpec;

typedef struct {
    unsigned tag;               /* 0: there is no such code */
    int has_children;
    size_t first, count;        /* its fields, in specs[] */
} Abbrev;

/* How the entries of one unit are laid out. */
typedef struct {
    Abbrev *codes;
    size_t code_count;
    AttributeSpec *specs;
    size_t spec_count, spec_capacity;
} Abbrevs;

struct Unit {
    uint64_t offset, end, first;    /* in .debug_info; first is the root entry */
    int version, address_size, offset_size;
    uint64_t abbrev_offset;
    Abbrevs *abbrevs;
    uint64_t low_pc, str_offsets_base, addr_base, rnglists_base;
    int prepared;                   /* the root entry has been looked at */
};

/* A field's value, whichever way it was written. */
typedef struct {
    uint64_t form, number;          /* a reference is an offset in .debug_info */
    const unsigned char *block;
    size_t block_size;
    const char *text;
} Attribute;

static Module *modules[MAX_MODULES];
static size_t module_count;

/* ---- modules ----------------------------------------------------------- */

void debuginfo_add(const PeFile *pe, DWORD64 base, DWORD64 size)
{
    static const char *const names[] = {
        ".debug_info", ".debug_abbrev", ".debug_str", ".debug_line_str",
        ".debug_str_offsets", ".debug_addr", ".debug_ranges", ".debug_rnglists",
        ".debug_loc", ".debug_frame", ".eh_frame",
    };
    enum { COUNT = sizeof names / sizeof *names };
    const unsigned char *found[COUNT];
    size_t length[COUNT], total = 0;
    DWORD rva[COUNT] = {0};

    for (int i = 0; i < COUNT; i++) {
        length[i] = 0;
        found[i] = pe_find_section(pe, names[i], &length[i], &rva[i]);
        if (!found[i])
            length[i] = 0;
        total += length[i];
    }
    /* a module without debug information has nothing for us */
    if (module_count == MAX_MODULES || !length[0] || total > MAX_SECTIONS_SIZE)
        return;

    Module *module = calloc(1, sizeof *module);
    unsigned char *storage = module ? malloc(total) : NULL;
    if (!storage) {
        free(module);
        return;
    }
    Section *sections[COUNT] = {
        &module->info, &module->abbrev, &module->str, &module->line_str,
        &module->str_offsets, &module->addr, &module->ranges, &module->rnglists,
        &module->loc, &module->debug_frame, &module->eh_frame,
    };
    size_t used = 0;
    for (int i = 0; i < COUNT; i++) {
        if (length[i]) {
            memcpy(storage + used, found[i], length[i]);
            sections[i]->data = storage + used;
            sections[i]->size = length[i];
            used += length[i];
        }
    }
    module->storage = storage;
    module->base = base;
    module->size = size;
    module->image_base = pe->image_base;
    module->bits = pe->bits;
    module->eh_frame_address = pe->image_base + rva[COUNT - 1];
    modules[module_count++] = module;
}

static void module_free(Module *module)
{
    for (size_t i = 0; i < module->unit_count; i++) {
        Abbrevs *abbrevs = module->units[i].abbrevs;
        if (abbrevs) {
            free(abbrevs->codes);
            free(abbrevs->specs);
            free(abbrevs);
        }
    }
    free(module->units);
    free(module->storage);
    free(module);
}

void debuginfo_remove(DWORD64 base)
{
    size_t kept = 0;
    for (size_t i = 0; i < module_count; i++) {
        if (modules[i]->base == base)
            module_free(modules[i]);
        else
            modules[kept++] = modules[i];
    }
    module_count = kept;
}

void debuginfo_clear(void)
{
    for (size_t i = 0; i < module_count; i++)
        module_free(modules[i]);
    module_count = 0;
}

Module *debuginfo_at(DWORD64 address)
{
    for (size_t i = 0; i < module_count; i++)
        if (address - modules[i]->base < modules[i]->size)
            return modules[i];
    return NULL;
}

Module *debuginfo_module(size_t index)
{
    return index < module_count ? modules[index] : NULL;
}

/* ---- units ------------------------------------------------------------- */

/* .debug_info is one unit after another: note where each starts. */
static void index_units(Module *module)
{
    Reader all = reader_at(module->info, 0);
    size_t capacity = 0;

    if (module->indexed)
        return;
    module->indexed = 1;
    while (all.at < all.end) {
        Unit unit = { .offset = (uint64_t)(all.at - module->info.data), .offset_size = 4 };
        uint64_t length = read_bytes(&all, 4);
        if (length == 0xFFFFFFFFu) {                /* 64-bit DWARF */
            unit.offset_size = 8;
            length = read_bytes(&all, 8);
        }
        if (all.bad || !length || length > (uint64_t)(all.end - all.at))
            break;
        Reader header = { all.at, all.at + length, 0 };
        all.at += length;
        unit.end = (uint64_t)(all.at - module->info.data);

        unit.version = (int)read_bytes(&header, 2);
        if (unit.version < 2 || unit.version > 5)
            continue;
        if (unit.version >= 5) {
            uint64_t kind = read_bytes(&header, 1);
            unit.address_size = (int)read_bytes(&header, 1);
            unit.abbrev_offset = read_bytes(&header, (uint64_t)unit.offset_size);
            if (kind == 4 || kind == 5) {           /* split units */
                read_bytes(&header, 8);
            } else if (kind == 2 || kind == 6) {    /* type units */
                read_bytes(&header, 8);
                read_bytes(&header, (uint64_t)unit.offset_size);
            }
            /* where its tables start, if the root entry does not say */
            unit.str_offsets_base = unit.addr_base = unit.offset_size == 4 ? 8 : 16;
            unit.rnglists_base = unit.offset_size == 4 ? 12 : 20;
        } else {
            unit.abbrev_offset = read_bytes(&header, (uint64_t)unit.offset_size);
            unit.address_size = (int)read_bytes(&header, 1);
        }
        if (header.bad || (unit.address_size != 4 && unit.address_size != 8))
            continue;
        unit.first = (uint64_t)(header.at - module->info.data);

        if (module->unit_count == capacity) {
            capacity = capacity ? capacity * 2 : 16;
            Unit *grown = realloc(module->units, capacity * sizeof *grown);
            if (!grown)
                break;
            module->units = grown;
        }
        module->units[module->unit_count++] = unit;
    }
}

static Unit *unit_at(Module *module, uint64_t offset)
{
    size_t low = 0, high;

    index_units(module);
    high = module->unit_count;
    while (low < high) {                    /* first unit that starts after it */
        size_t middle = low + (high - low) / 2;
        if (module->units[middle].offset <= offset)
            low = middle + 1;
        else
            high = middle;
    }
    if (!low || offset >= module->units[low - 1].end)
        return NULL;
    return &module->units[low - 1];
}

/* The table that says which fields each kind of entry has. */
static Abbrevs *load_abbrevs(Section section, uint64_t offset)
{
    Abbrevs *abbrevs = calloc(1, sizeof *abbrevs);
    Reader r = reader_at(section, offset);
    size_t code_capacity = 0;

    while (abbrevs && !r.bad) {
        uint64_t code = read_leb(&r, 0);
        if (!code || code >= MAX_ABBREV_CODE)
            break;
        if (code >= code_capacity) {
            size_t capacity = code_capacity ? code_capacity : 64;
            while (capacity <= code)
                capacity *= 2;
            Abbrev *grown = realloc(abbrevs->codes, capacity * sizeof *grown);
            if (!grown)
                break;
            memset(grown + code_capacity, 0, (capacity - code_capacity) * sizeof *grown);
            abbrevs->codes = grown;
            code_capacity = capacity;
        }
        if (code >= abbrevs->code_count)
            abbrevs->code_count = (size_t)code + 1;

        Abbrev *abbrev = &abbrevs->codes[code];
        abbrev->tag = (unsigned)read_leb(&r, 0);
        abbrev->has_children = read_bytes(&r, 1) != 0;
        abbrev->first = abbrevs->spec_count;
        abbrev->count = 0;
        for (;;) {
            AttributeSpec spec = {0};
            spec.attribute = read_leb(&r, 0);
            spec.form = read_leb(&r, 0);
            if (spec.form == 0x21)                  /* the value is here */
                spec.implicit = (int64_t)read_leb(&r, 1);
            if (r.bad || (!spec.attribute && !spec.form))
                break;
            if (abbrevs->spec_count == abbrevs->spec_capacity) {
                size_t capacity = abbrevs->spec_capacity ? abbrevs->spec_capacity * 2 : 256;
                AttributeSpec *grown = realloc(abbrevs->specs, capacity * sizeof *grown);
                if (!grown)
                    return abbrevs;                 /* what we have so far */
                abbrevs->specs = grown;
                abbrevs->spec_capacity = capacity;
            }
            abbrevs->specs[abbrevs->spec_count++] = spec;
            abbrev->count++;
        }
    }
    return abbrevs;
}

/* ---- fields ------------------------------------------------------------- */

static int read_form(const Module *module, const Unit *unit, Reader *r, uint64_t form,
                     int64_t implicit, Attribute *a)
{
    uint64_t offset_size = (uint64_t)unit->offset_size;
    uint64_t index = 0;

    memset(a, 0, sizeof *a);
    if (form == 0x16) {                             /* indirect: it comes first */
        form = read_leb(r, 0);
        if (form == 0x16 || form == 0x21)
            return 0;
    }
    a->form = form;

    switch (form) {
    case 0x01: a->number = read_bytes(r, (uint64_t)unit->address_size); break;
    case 0x0a: a->block_size = (size_t)read_bytes(r, 1); break;         /* block1 */
    case 0x03: a->block_size = (size_t)read_bytes(r, 2); break;
    case 0x04: a->block_size = (size_t)read_bytes(r, 4); break;
    case 0x09: case 0x18: a->block_size = (size_t)read_leb(r, 0); break; /* exprloc */
    case 0x1e: a->block_size = 16; break;                               /* data16 */
    case 0x0b: case 0x0c: a->number = read_bytes(r, 1); break;
    case 0x05: a->number = read_bytes(r, 2); break;
    case 0x06: case 0x1c: a->number = read_bytes(r, 4); break;
    case 0x07: case 0x14: case 0x20: case 0x24: a->number = read_bytes(r, 8); break;
    case 0x0d: a->number = read_leb(r, 1); break;
    case 0x0f: case 0x15: case 0x22: case 0x23: a->number = read_leb(r, 0); break;
    case 0x08: a->text = read_text(r); break;
    case 0x0e: a->text = text_in(module->str, read_bytes(r, offset_size)); break;
    case 0x1f: a->text = text_in(module->line_str, read_bytes(r, offset_size)); break;
    case 0x10:                                                          /* ref_addr */
        a->number = read_bytes(r, unit->version == 2 ? (uint64_t)unit->address_size
                                                     : offset_size);
        break;
    case 0x11: a->number = read_bytes(r, 1); break;
    case 0x12: a->number = read_bytes(r, 2); break;
    case 0x13: a->number = read_bytes(r, 4); break;
    case 0x17: case 0x1d: case 0x1f20: case 0x1f21:
        a->number = read_bytes(r, offset_size);
        break;
    case 0x19: a->number = 1; break;                                    /* present */
    case 0x21: a->number = (uint64_t)implicit; break;
    case 0x1a: case 0x1f02: index = read_leb(r, 0); break;              /* strx */
    case 0x25: case 0x26: case 0x27: case 0x28: index = read_bytes(r, form - 0x24); break;
    case 0x1b: case 0x1f01: index = read_leb(r, 0); break;              /* addrx */
    case 0x29: case 0x2a: case 0x2b: case 0x2c: index = read_bytes(r, form - 0x28); break;
    default: return 0;
    }

    if ((form >= 0x11 && form <= 0x15))             /* counted from the unit */
        a->number += unit->offset;
    if (form == 0x1a || form == 0x1f02 || (form >= 0x25 && form <= 0x28)) {
        Reader table = reader_at(module->str_offsets,
                                 unit->str_offsets_base + index * offset_size);
        a->text = text_in(module->str, read_bytes(&table, offset_size));
    }
    if (form == 0x1b || form == 0x1f01 || (form >= 0x29 && form <= 0x2c)) {
        Reader table = reader_at(module->addr,
                                 unit->addr_base + index * (uint64_t)unit->address_size);
        a->number = read_bytes(&table, (uint64_t)unit->address_size);
    }
    if (form == 0x0a || form == 0x03 || form == 0x04 || form == 0x09 || form == 0x18 ||
        form == 0x1e)
        a->block = read_block(r, a->block_size);
    return !r->bad;
}

static void keep(Die *die, uint64_t attribute, const Attribute *a)
{
    int is_address = a->form == 0x01 || a->form == 0x1b || a->form == 0x1f01 ||
                     (a->form >= 0x29 && a->form <= 0x2c);
    int is_number = !a->block && !a->text && !(a->form >= 0x10 && a->form <= 0x15);

    switch (attribute) {
    case 0x01: die->sibling = a->number; die->has |= HAS_SIBLING; break;
    case 0x02:
        if (a->block) {
            die->location = a->block;
            die->location_size = a->block_size;
        } else {
            die->has |= HAS_LOCLIST;        /* it moves about as the code runs */
        }
        break;
    case 0x03: die->name = a->text; break;
    case 0x0b:
        if (is_number) { die->byte_size = a->number; die->has |= HAS_BYTE_SIZE; }
        break;
    case 0x0c: die->bit_offset = a->number; die->has |= HAS_BIT_OFFSET; break;
    case 0x0d: die->bit_size = a->number; die->has |= HAS_BIT_SIZE; break;
    case 0x11: die->low_pc = a->number; die->has |= HAS_LOW; break;
    case 0x12:
        die->high_pc = a->number;
        die->has |= is_address ? HAS_HIGH : HAS_HIGH | HIGH_IS_SIZE;
        break;
    case 0x1c:
        if (is_number) { die->const_value = a->number; die->has |= HAS_CONST; }
        break;
    case 0x22:
        if (is_number) { die->lower_bound = a->number; die->has |= HAS_LOWER; }
        break;
    case 0x2f:                              /* not a number for variable arrays */
        if (is_number) { die->upper_bound = a->number; die->has |= HAS_UPPER; }
        break;
    case 0x31: die->origin = a->number; die->has |= HAS_ORIGIN; break;
    case 0x34: die->has |= a->number ? IS_ARTIFICIAL : 0; break;
    case 0x37:
        if (is_number) { die->count = a->number; die->has |= HAS_COUNT; }
        break;
    case 0x38:
        if (a->block) {                     /* old style: "plus this much" */
            Reader r = { a->block, a->block + a->block_size, 0 };
            if (read_bytes(&r, 1) == 0x23) {
                die->member_location = read_leb(&r, 0);
                die->has |= HAS_MEMBER_LOCATION;
            }
        } else {
            die->member_location = a->number;
            die->has |= HAS_MEMBER_LOCATION;
        }
        break;
    case 0x3c: die->has |= a->number ? IS_DECLARATION : 0; break;
    case 0x3e: die->encoding = a->number; break;
    case 0x3f: die->has |= a->number ? IS_EXTERNAL : 0; break;
    case 0x40:
        if (a->block) {
            die->frame_base = a->block;
            die->frame_base_size = a->block_size;
        } else {
            die->frame_list = a->number;
            die->has |= HAS_FRAME_LIST;
        }
        break;
    case 0x47: die->specification = a->number; die->has |= HAS_SPECIFICATION; break;
    case 0x49: die->type = a->number; die->has |= HAS_TYPE; break;
    case 0x55:
        die->ranges = a->number;
        die->has |= a->form == 0x23 ? HAS_RANGES | RANGES_IS_INDEX : HAS_RANGES;
        break;
    case 0x6b: die->data_bit_offset = a->number; die->has |= HAS_DATA_BIT_OFFSET; break;
    case 0x6e: case 0x2007: die->linkage_name = a->text; break;
    }
}

/* ---- entries ------------------------------------------------------------ */

static int read_entry(Module *module, Unit *unit, uint64_t offset, Die *die)
{
    memset(die, 0, sizeof *die);
    die->offset = offset;
    if (offset < unit->first || offset >= unit->end)
        return 0;

    Reader r = { module->info.data + offset, module->info.data + unit->end, 0 };
    uint64_t code = read_leb(&r, 0);
    if (r.bad)
        return 0;
    if (!code) {                                    /* the end of a list */
        die->next = (uint64_t)(r.at - module->info.data);
        return 1;
    }
    const Abbrevs *abbrevs = unit->abbrevs;
    if (code >= abbrevs->code_count || !abbrevs->codes[code].tag)
        return 0;
    const Abbrev *abbrev = &abbrevs->codes[code];
    die->tag = abbrev->tag;
    die->has_children = abbrev->has_children;

    for (size_t i = 0; i < abbrev->count; i++) {
        const AttributeSpec *spec = &abbrevs->specs[abbrev->first + i];
        Attribute a;

        if (!read_form(module, unit, &r, spec->form, spec->implicit, &a))
            return 0;
        if (offset == unit->first) {                /* the root: note the tables */
            if (spec->attribute == 0x72)
                unit->str_offsets_base = a.number;
            else if (spec->attribute == 0x73)
                unit->addr_base = a.number;
            else if (spec->attribute == 0x74)
                unit->rnglists_base = a.number;
        }
        keep(die, spec->attribute, &a);
    }
    die->next = (uint64_t)(r.at - module->info.data);
    return 1;
}

/* Loads what is needed to read the entries of a unit. */
static int prepare(Module *module, Unit *unit)
{
    Die root;

    if (!unit->prepared) {
        unit->prepared = 1;
        unit->abbrevs = load_abbrevs(module->abbrev, unit->abbrev_offset);
        /* twice: the first reading learns where the unit's tables are */
        if (unit->abbrevs && read_entry(module, unit, unit->first, &root) &&
            read_entry(module, unit, unit->first, &root) && (root.has & HAS_LOW))
            unit->low_pc = root.low_pc;
    }
    return unit->abbrevs != NULL;
}

int die_read(Module *module, uint64_t offset, Die *die)
{
    Unit *unit = unit_at(module, offset);
    return unit && prepare(module, unit) && read_entry(module, unit, offset, die);
}

static int skips_to_sibling(const Die *die)
{
    return (die->has & HAS_SIBLING) && die->sibling >= die->next;
}

/* The offset after an entry and all its children. */
static uint64_t die_end(Module *module, const Die *die)
{
    if (!die->has_children)
        return die->next;
    if (skips_to_sibling(die))
        return die->sibling;

    uint64_t at = die->next;
    for (int depth = 1; depth > 0;) {           /* "at" only ever grows */
        Die inner;
        if (!die_read(module, at, &inner))
            return NO_OFFSET;
        at = inner.next;
        if (!inner.tag)
            depth--;
        else if (inner.has_children && skips_to_sibling(&inner))
            at = inner.sibling;
        else if (inner.has_children)
            depth++;
    }
    return at;
}

int die_child(Module *module, const Die *parent, Die *child)
{
    return parent->has_children && die_read(module, parent->next, child) && child->tag;
}

int die_sibling(Module *module, Die *die)
{
    uint64_t end = die_end(module, die);
    Die next;

    if (end == NO_OFFSET || !die_read(module, end, &next) || !next.tag)
        return 0;
    *die = next;
    return 1;
}

/* ---- which code an entry covers ------------------------------------------ */

static uint64_t indexed_address(const Module *module, const Unit *unit, uint64_t index)
{
    Reader r = reader_at(module->addr,
                         unit->addr_base + index * (uint64_t)unit->address_size);
    return read_bytes(&r, (uint64_t)unit->address_size);
}

/* A list of address ranges: .debug_ranges, or since DWARF 5 .debug_rnglists. */
static int ranges_contain(const Module *module, const Unit *unit, const Die *die,
                          uint64_t address)
{
    uint64_t size = (uint64_t)unit->address_size;
    uint64_t offset_size = (uint64_t)unit->offset_size;
    uint64_t base = unit->low_pc;

    if (unit->version < 5) {
        Reader r = reader_at(module->ranges, die->ranges);
        uint64_t top = size == 8 ? UINT64_MAX : 0xFFFFFFFFu;
        while (!r.bad) {
            uint64_t start = read_bytes(&r, size);
            uint64_t end = read_bytes(&r, size);
            if (r.bad || (!start && !end))
                break;
            if (start == top)
                base = end;
            else if (address >= base + start && address < base + end)
                return 1;
        }
        return 0;
    }

    uint64_t offset = die->ranges;
    if (die->has & RANGES_IS_INDEX) {
        Reader table = reader_at(module->rnglists,
                                 unit->rnglists_base + offset * offset_size);
        offset = unit->rnglists_base + read_bytes(&table, offset_size);
        if (table.bad)
            return 0;
    }
    Reader r = reader_at(module->rnglists, offset);
    while (!r.bad) {
        uint64_t start = 0, end = 0;
        switch (read_bytes(&r, 1)) {
        case 1:
            base = indexed_address(module, unit, read_leb(&r, 0));
            continue;
        case 2:
            start = indexed_address(module, unit, read_leb(&r, 0));
            end = indexed_address(module, unit, read_leb(&r, 0));
            break;
        case 3:
            start = indexed_address(module, unit, read_leb(&r, 0));
            end = start + read_leb(&r, 0);
            break;
        case 4:
            start = base + read_leb(&r, 0);
            end = base + read_leb(&r, 0);
            break;
        case 5:
            base = read_bytes(&r, size);
            continue;
        case 6:
            start = read_bytes(&r, size);
            end = read_bytes(&r, size);
            break;
        case 7:
            start = read_bytes(&r, size);
            end = start + read_leb(&r, 0);
            break;
        default:
            return 0;                   /* the end of the list, or unknown */
        }
        if (!r.bad && address >= start && address < end)
            return 1;
    }
    return 0;
}

int die_contains(Module *module, const Die *die, uint64_t address)
{
    if ((die->has & HAS_LOW) && (die->has & HAS_HIGH)) {
        uint64_t high = die->has & HIGH_IS_SIZE ? die->low_pc + die->high_pc : die->high_pc;
        return address >= die->low_pc && address < high;
    }
    const Unit *unit = (die->has & HAS_RANGES) ? unit_at(module, die->offset) : NULL;
    return unit && ranges_contain(module, unit, die, address);
}

/* ---- finding things ------------------------------------------------------ */

void die_complete(Module *module, Die *die)
{
    Die other = *die;

    for (int i = 0; i < 8 && (!die->name || !(die->has & HAS_TYPE)); i++) {
        uint64_t next;
        if (other.has & HAS_ORIGIN)
            next = other.origin;
        else if (other.has & HAS_SPECIFICATION)
            next = other.specification;
        else
            break;
        if (!die_read(module, next, &other))
            break;
        if (!die->name)
            die->name = other.name;
        if (!die->linkage_name)
            die->linkage_name = other.linkage_name;
        if (!(die->has & HAS_TYPE) && (other.has & HAS_TYPE)) {
            die->type = other.type;
            die->has |= HAS_TYPE;
        }
    }
}

int debuginfo_unit(Module *module, size_t index, Die *root)
{
    index_units(module);
    if (index >= module->unit_count)
        return 0;
    if (!prepare(module, &module->units[index]) ||
        !read_entry(module, &module->units[index], module->units[index].first, root))
        memset(root, 0, sizeof *root);              /* an unreadable one is empty */
    return 1;
}

int debuginfo_unit_of(Module *module, uint64_t offset, Die *root)
{
    Unit *unit = unit_at(module, offset);
    return unit && prepare(module, unit) && read_entry(module, unit, unit->first, root);
}

int debuginfo_address_size(Module *module, uint64_t offset)
{
    const Unit *unit = unit_at(module, offset);
    return unit ? unit->address_size : module->bits / 8;
}

/* .debug_loc, as written before DWARF 5: gcc -gdwarf-2 needs it. */
int debuginfo_list_entry(Module *module, uint64_t die_offset, uint64_t list,
                         uint64_t address, const unsigned char **code, size_t *size)
{
    const Unit *unit = unit_at(module, die_offset);
    if (!unit || unit->version >= 5)
        return 0;

    uint64_t width = (uint64_t)unit->address_size;
    uint64_t top = width == 8 ? UINT64_MAX : 0xFFFFFFFFu;
    uint64_t base = unit->low_pc;
    Reader r = reader_at(module->loc, list);

    while (!r.bad) {
        uint64_t start = read_bytes(&r, width);
        uint64_t end = read_bytes(&r, width);
        if (r.bad || (!start && !end))
            break;
        if (start == top) {                     /* count from here instead */
            base = end;
            continue;
        }
        size_t length = (size_t)read_bytes(&r, 2);
        const unsigned char *block = read_block(&r, length);
        if (block && address >= base + start && address < base + end) {
            *code = block;
            *size = length;
            return 1;
        }
    }
    return 0;
}

/* Functions are at the top of a unit, or inside namespaces. */
static int function_in(Module *module, const Die *parent, uint64_t address, Die *found,
                       int depth)
{
    Die child;

    for (int ok = die_child(module, parent, &child); ok; ok = die_sibling(module, &child)) {
        if (child.tag == TAG_subprogram && die_contains(module, &child, address)) {
            *found = child;
            return 1;
        }
        if ((child.tag == TAG_namespace || child.tag == TAG_module) && depth < 32 &&
            function_in(module, &child, address, found, depth + 1))
            return 1;
    }
    return 0;
}

int debuginfo_function(Module *module, uint64_t address, Die *function)
{
    Die root;

    for (size_t i = 0; debuginfo_unit(module, i, &root); i++) {
        /* skip the units that say what they cover, and it is not this */
        if ((root.has & (HAS_HIGH | HAS_RANGES)) && !die_contains(module, &root, address))
            continue;
        if (function_in(module, &root, address, function, 0))
            return 1;
    }
    return 0;
}
