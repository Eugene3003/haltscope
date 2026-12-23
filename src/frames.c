/*
 * Where a function keeps its stack frame. A variable is stored a fixed distance
 * from the "canonical frame address" (CFA), the value the stack pointer had
 * just before the call. The tables in .debug_frame or .eh_frame say how to work
 * it out at every instruction: as a register plus a number.
 */
#include "dwarf.h"

#define MAX_REMEMBERED 16

/* The rule for the CFA at one place in the code. */
typedef struct {
    uint64_t reg;
    int64_t offset;
    int is_expression;          /* something cleverer: we do not follow it */
} Rule;

/* What a group of functions have in common (a "CIE"). */
typedef struct {
    uint64_t code_factor;
    int64_t data_factor;
    unsigned encoding;          /* how addresses are written in .eh_frame */
    int augmented;              /* each function has some extra data */
    uint64_t address_size;
    const unsigned char *start, *end;   /* instructions for all of them */
} Common;

typedef struct {
    Section section;
    uint64_t address;           /* of the section, for relative addresses */
    int is_eh;                  /* .eh_frame differs a little */
    uint64_t address_size;
} Table;

static uint64_t read_pointer(Reader *r, unsigned encoding, uint64_t size,
                             const Table *table)
{
    uint64_t here = table->address + (uint64_t)(r->at - table->section.data);
    uint64_t value;

    switch (encoding & 0x0F) {
    case 0x00: value = read_bytes(r, size); break;
    case 0x01: value = read_leb(r, 0); break;
    case 0x02: value = read_bytes(r, 2); break;
    case 0x03: value = read_bytes(r, 4); break;
    case 0x04: case 0x0C: value = read_bytes(r, 8); break;
    case 0x09: value = read_leb(r, 1); break;
    case 0x0A: value = (uint64_t)(int64_t)(int16_t)read_bytes(r, 2); break;
    case 0x0B: value = (uint64_t)(int64_t)(int32_t)read_bytes(r, 4); break;
    default:
        r->bad = 1;
        return 0;
    }
    if ((encoding & 0x70) == 0x10)          /* counted from where it is written */
        value += here;
    else if (encoding & 0x70)
        r->bad = 1;
    return size == 4 ? value & 0xFFFFFFFFu : value;
}

/* The next entry of the table: its contents, and where its id field is. */
static int next_entry(Reader *all, Reader *body, uint64_t *id, int *offset_size,
                      const Table *table, uint64_t *id_at)
{
    uint64_t length = read_bytes(all, 4);

    while (!all->bad && !length && all->at < all->end)
        length = read_bytes(all, 4);        /* padding between the parts */
    *offset_size = 4;
    if (length == 0xFFFFFFFFu) {
        *offset_size = 8;
        length = read_bytes(all, 8);
    }
    if (all->bad || !length || length > (uint64_t)(all->end - all->at))
        return 0;
    *body = (Reader){ all->at, all->at + length, 0 };
    *id_at = (uint64_t)(all->at - table->section.data);
    all->at += length;
    *id = read_bytes(body, (uint64_t)*offset_size);
    return !body->bad;
}

static int is_common(const Table *table, uint64_t id, int offset_size)
{
    if (table->is_eh)
        return id == 0;
    return id == (offset_size == 4 ? 0xFFFFFFFFu : UINT64_MAX);
}

static int read_common(const Table *table, uint64_t offset, Common *common)
{
    Reader all = reader_at(table->section, offset);
    Reader body;
    uint64_t id, id_at;
    int offset_size;

    if (all.bad || !next_entry(&all, &body, &id, &offset_size, table, &id_at) ||
        !is_common(table, id, offset_size))
        return 0;

    uint64_t version = read_bytes(&body, 1);
    const char *augmentation = read_text(&body);
    memset(common, 0, sizeof *common);
    common->address_size = table->address_size;
    if (version >= 4) {
        common->address_size = read_bytes(&body, 1);
        read_bytes(&body, 1);                       /* segment size */
    }
    common->code_factor = read_leb(&body, 0);
    common->data_factor = (int64_t)read_leb(&body, 1);
    if (version == 1)                               /* return address register */
        read_bytes(&body, 1);
    else
        read_leb(&body, 0);

    if (augmentation[0] == 'z') {
        uint64_t length = read_leb(&body, 0);
        const unsigned char *data = read_block(&body, length);
        if (!data)
            return 0;
        Reader extra = { data, data + length, 0 };
        common->augmented = 1;
        for (const char *p = augmentation + 1; *p && !extra.bad; p++) {
            if (*p == 'R') {
                common->encoding = (unsigned)read_bytes(&extra, 1);
            } else if (*p == 'P') {                 /* an exception handler */
                unsigned encoding = (unsigned)read_bytes(&extra, 1);
                read_pointer(&extra, encoding & 0x0F, common->address_size, table);
            } else if (*p == 'L') {
                read_bytes(&extra, 1);
            } else if (*p != 'S') {
                break;
            }
        }
    } else if (augmentation[0]) {
        return 0;
    }
    common->start = body.at;
    common->end = body.end;
    return !body.bad && common->address_size <= 8;
}

/*
 * Run the instructions up to the address wanted, keeping the CFA rule. location
 * is the address the next instructions are about.
 */
static int run(Reader r, const Common *common, const Table *table, uint64_t location,
               uint64_t wanted, Rule *rule)
{
    Rule remembered[MAX_REMEMBERED];
    int depth = 0;

    while (r.at < r.end && !r.bad) {
        unsigned operation = (unsigned)read_bytes(&r, 1);
        uint64_t advance = 0;

        switch (operation >> 6) {
        case 1: advance = operation & 0x3F; break;
        case 2: read_leb(&r, 0); break;             /* where a register is saved */
        case 3: break;
        default:
            switch (operation) {
            case 0x00: break;                                       /* nop */
            case 0x01: {
                uint64_t to = read_pointer(&r, common->encoding, common->address_size,
                                           table);
                if (to > wanted)
                    return 1;
                location = to;
                break;
            }
            case 0x02: advance = read_bytes(&r, 1); break;
            case 0x03: advance = read_bytes(&r, 2); break;
            case 0x04: advance = read_bytes(&r, 4); break;
            case 0x05: case 0x09: case 0x14:
                read_leb(&r, 0);
                read_leb(&r, 0);
                break;
            case 0x06: case 0x07: case 0x08: case 0x2e: read_leb(&r, 0); break;
            case 0x0a:
                if (depth < MAX_REMEMBERED)
                    remembered[depth++] = *rule;
                break;
            case 0x0b:
                if (depth)
                    *rule = remembered[--depth];
                break;
            case 0x0c:                                              /* def_cfa */
                rule->reg = read_leb(&r, 0);
                rule->offset = (int64_t)read_leb(&r, 0);
                rule->is_expression = 0;
                break;
            case 0x0d: rule->reg = read_leb(&r, 0); rule->is_expression = 0; break;
            case 0x0e: rule->offset = (int64_t)read_leb(&r, 0); break;
            case 0x0f:
                read_block(&r, read_leb(&r, 0));
                rule->is_expression = 1;
                break;
            case 0x10: case 0x16:
                read_leb(&r, 0);
                read_block(&r, read_leb(&r, 0));
                break;
            case 0x11: case 0x15: case 0x2f:
                read_leb(&r, 0);
                read_leb(&r, 1);
                break;
            case 0x12:
                rule->reg = read_leb(&r, 0);
                rule->offset = (int64_t)read_leb(&r, 1) * common->data_factor;
                rule->is_expression = 0;
                break;
            case 0x13:
                rule->offset = (int64_t)read_leb(&r, 1) * common->data_factor;
                break;
            case 0x2d: break;
            default: return 0;
            }
        }
        if (advance) {
            advance *= common->code_factor;
            if (advance > wanted - location)
                return 1;                   /* the rest is about later code */
            location += advance;
        }
    }
    return !r.bad;
}

static int find_rule(const Table *table, uint64_t wanted, Rule *rule)
{
    Reader all = reader_at(table->section, 0);
    Reader body;
    uint64_t id, id_at;
    int offset_size;

    while (!all.bad && all.at < all.end &&
           next_entry(&all, &body, &id, &offset_size, table, &id_at)) {
        if (is_common(table, id, offset_size))
            continue;
        /* one function: where its common part is, then which code it covers */
        Common common;
        if (!read_common(table, table->is_eh ? id_at - id : id, &common))
            continue;
        uint64_t start = read_pointer(&body, common.encoding, common.address_size, table);
        uint64_t length = read_pointer(&body, common.encoding & 0x0F, common.address_size,
                                       table);
        if (body.bad || wanted < start || wanted - start >= length)
            continue;
        if (common.augmented)
            read_block(&body, read_leb(&body, 0));

        Reader shared = { common.start, common.end, 0 };
        memset(rule, 0, sizeof *rule);
        return run(shared, &common, table, start, UINT64_MAX, rule) &&
               run(body, &common, table, start, wanted, rule);
    }
    return 0;
}

int frames_cfa(const Module *module, uint64_t address, const Registers *registers,
               DWORD64 *cfa)
{
    uint64_t size = (uint64_t)module->bits / 8;
    Table tables[2] = {
        { module->debug_frame, 0, 0, size },
        { module->eh_frame, module->eh_frame_address, 1, size },
    };
    Rule rule;
    DWORD64 value;

    for (int i = 0; i < 2; i++) {
        if (!tables[i].section.size || !find_rule(&tables[i], address, &rule))
            continue;
        if (rule.is_expression ||
            !dwarf_register(registers, module->bits, rule.reg, &value))
            return 0;
        *cfa = value + (DWORD64)rule.offset;
        if (module->bits == 32)
            *cfa &= 0xFFFFFFFFu;
        return 1;
    }
    return 0;
}
