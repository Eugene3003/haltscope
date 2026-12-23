/*
 * Finding variables. The debug information says where each one is with a tiny
 * program for a stack machine, usually just "so many bytes from the frame".
 */
#include <stdint.h>

#include "vars.h"

#define MAX_NESTING 32
#define STACK_SIZE 64

/* What the stack machine works out. */
typedef struct {
    int is_register;            /* the value is in a register, or is computed */
    DWORD64 value;              /* else the address it lives at */
} Place;

int context_open(Debugger *dbg, DWORD thread, int level, Context *context)
{
    for (int i = level < 0 ? 0 : level; i < MAX_STACK; i++) {
        Context c = { .dbg = dbg, .thread = thread, .level = i };

        if (!stack_frame(dbg, thread, i, &c.registers))
            break;
        /* callers hold the return address: look at the call before it */
        c.address = c.registers.ip - (i > 0);
        Module *module = debuginfo_at(c.address);
        if (module && debuginfo_function(module, c.address - module->base +
                                         module->image_base, &c.function)) {
            c.module = module;
            c.pc = c.address - module->base + module->image_base;
        }
        if (c.module || level >= 0) {
            *context = c;
            return 1;
        }
    }
    if (level >= 0)
        return 0;
    /* nothing has debug information, but globals can still be looked for */
    *context = (Context){ .dbg = dbg, .thread = thread };
    return stack_frame(dbg, thread, 0, &context->registers);
}

/* ---- the stack machine ------------------------------------------------- */

static int frame_base(Context *context, DWORD64 *value);

static int evaluate(Context *context, const Module *module, const unsigned char *code,
                    size_t size, int is_frame_base, Place *place)
{
    Reader r = { code, code + size, 0 };
    DWORD64 stack[STACK_SIZE];
    uint64_t address_size = (uint64_t)module->bits / 8;
    int bits = module->bits, depth = 0;

    place->is_register = 0;
    while (r.at < r.end && !r.bad) {
        unsigned operation = (unsigned)read_bytes(&r, 1);
        DWORD64 value = 0;

        if (operation >= 0x30 && operation <= 0x4F) {           /* a small number */
            value = operation - 0x30;
        } else if (operation >= 0x50 && operation <= 0x6F) {    /* in a register */
            if (!dwarf_register(&context->registers, bits, operation - 0x50, &value))
                return 0;
            place->is_register = 1;
        } else if (operation >= 0x70 && operation <= 0x8F) {    /* register plus */
            if (!dwarf_register(&context->registers, bits, operation - 0x70, &value))
                return 0;
            value += read_leb(&r, 1);
        } else {
            switch (operation) {
            case 0x03:                                  /* a fixed address */
                value = read_bytes(&r, address_size) - module->image_base + module->base;
                break;
            case 0x06:                                  /* follow a pointer */
                if (!depth ||
                    !ReadProcessMemory(context->dbg->process,
                                       (const void *)(uintptr_t)stack[depth - 1],
                                       &value, (SIZE_T)address_size, NULL))
                    return 0;
                depth--;
                break;
            case 0x08: value = read_bytes(&r, 1); break;
            case 0x09: value = (DWORD64)(int64_t)(int8_t)read_bytes(&r, 1); break;
            case 0x0A: value = read_bytes(&r, 2); break;
            case 0x0B: value = (DWORD64)(int64_t)(int16_t)read_bytes(&r, 2); break;
            case 0x0C: value = read_bytes(&r, 4); break;
            case 0x0D: value = (DWORD64)(int64_t)(int32_t)read_bytes(&r, 4); break;
            case 0x0E: case 0x0F: value = read_bytes(&r, 8); break;
            case 0x10: value = read_leb(&r, 0); break;
            case 0x11: value = read_leb(&r, 1); break;
            case 0x12:                                  /* dup */
                if (!depth)
                    return 0;
                value = stack[depth - 1];
                break;
            case 0x1C: case 0x1E: case 0x22:            /* minus, times, plus */
                if (depth < 2)
                    return 0;
                value = operation == 0x1C ? stack[depth - 2] - stack[depth - 1]
                      : operation == 0x1E ? stack[depth - 2] * stack[depth - 1]
                                          : stack[depth - 2] + stack[depth - 1];
                depth -= 2;
                break;
            case 0x23:                                  /* plus a number */
                if (!depth)
                    return 0;
                value = stack[--depth] + read_leb(&r, 0);
                break;
            case 0x90:                                  /* a numbered register */
                if (!dwarf_register(&context->registers, bits, read_leb(&r, 0), &value))
                    return 0;
                place->is_register = 1;
                break;
            case 0x91:                                  /* from the frame */
                if (is_frame_base || module != context->module ||
                    !frame_base(context, &value))
                    return 0;
                value += read_leb(&r, 1);
                break;
            case 0x92: {                                /* register plus */
                uint64_t number = read_leb(&r, 0);
                if (!dwarf_register(&context->registers, bits, number, &value))
                    return 0;
                value += read_leb(&r, 1);
                break;
            }
            case 0x9C:                                  /* the frame address */
                if (module != context->module ||
                    !frames_cfa(module, context->pc, &context->registers, &value))
                    return 0;
                break;
            case 0x9F:                                  /* this is the value */
                place->is_register = 1;
                continue;
            default:
                return 0;
            }
        }
        if (depth == STACK_SIZE)
            return 0;
        stack[depth++] = value;
    }
    if (r.bad || !depth)
        return 0;
    place->value = stack[depth - 1];
    if (bits == 32)
        place->value &= 0xFFFFFFFFu;
    return 1;
}

/* What "so many bytes from the frame" counts from, in the current function. */
static int frame_base(Context *context, DWORD64 *value)
{
    const unsigned char *code = context->function.frame_base;
    size_t size = context->function.frame_base_size;
    Place place;

    if (context->function.has & HAS_FRAME_LIST)
        debuginfo_list_entry(context->module, context->function.offset,
                             context->function.frame_list, context->pc, &code, &size);
    if (!code || !evaluate(context, context->module, code, size, 1, &place))
        return 0;
    *value = place.value;           /* an address, or what a register holds */
    return 1;
}

int variable_value(Context *context, Module *module, const Die *die, Value *value,
                   const char **why)
{
    Place place;

    *value = (Value){ .type = { .module = module,
                                .die = die->has & HAS_TYPE ? die->type : 0 } };
    if (die->has & HAS_CONST) {
        value->bits = die->const_value;
        return 1;
    }
    if (die->has & HAS_LOCLIST) {
        *why = "it moves about in optimized code (build with -O0)";
        return 0;
    }
    if (!die->location) {
        *why = "the compiler removed it (build with -O0)";
        return 0;
    }
    if (!evaluate(context, module, die->location, die->location_size, 0, &place)) {
        *why = "where it is cannot be worked out";
        return 0;
    }
    if (place.is_register) {
        value->bits = place.value;
    } else {
        value->in_memory = 1;
        value->address = place.value;
    }
    return 1;
}

/* ---- arguments and local variables -------------------------------------- */

static int collect(Context *context, const Die *scope, int depth, Variable *list,
                   int max, int count)
{
    Module *module = context->module;
    Die child;

    for (int ok = die_child(module, scope, &child); ok && count < max;
         ok = die_sibling(module, &child)) {
        if (child.tag == TAG_formal_parameter || child.tag == TAG_variable) {
            Variable *variable = &list[count];
            variable->die = child;
            die_complete(module, &variable->die);
            variable->is_argument = child.tag == TAG_formal_parameter;
            variable->depth = depth;
            if (variable->die.name && !(variable->die.has & IS_DECLARATION))
                count++;
        } else if ((child.tag == TAG_lexical_block ||
                    child.tag == TAG_inlined_subroutine) && depth < MAX_NESTING &&
                   (!(child.has & (HAS_LOW | HAS_RANGES)) ||
                    die_contains(module, &child, context->pc))) {
            count = collect(context, &child, depth + 1, list, max, count);
        }
    }
    return count;
}

int variables_list(Context *context, Variable *list, int max)
{
    if (!context->module)
        return 0;
    return collect(context, &context->function, 0, list, max, 0);
}

int variable_find_local(Context *context, const char *name, Value *value,
                        const char **why)
{
    static Variable list[MAX_VARIABLES];
    const Variable *found = NULL;
    int count = variables_list(context, list, MAX_VARIABLES);

    for (int i = 0; i < count; i++)     /* the innermost block wins */
        if (strcmp(list[i].die.name, name) == 0 &&
            (!found || list[i].depth >= found->depth))
            found = &list[i];
    if (!found)
        return 0;
    return variable_value(context, context->module, &found->die, value, why) ? 1 : -1;
}

/* ---- globals and the names of enum values ------------------------------- */

/* In "geo::made", what follows "geo::". NULL if the name is not inside scope. */
static const char *within(const char *name, const char *scope)
{
    size_t length = scope ? strlen(scope) : 0;

    if (!length || strncmp(name, scope, length) != 0 || strncmp(name + length, "::", 2) != 0)
        return NULL;
    return name + length + 2;
}

static int has_value(const Die *die)
{
    return die->location || (die->has & (HAS_CONST | HAS_LOCLIST));
}

/* C++ declares inside a namespace or class, and defines the variable apart. */
static int definition_of(Module *module, const Die *parent, uint64_t declaration,
                         Die *found, int depth)
{
    Die child;

    for (int ok = die_child(module, parent, &child); ok; ok = die_sibling(module, &child)) {
        if (child.tag == TAG_variable && (child.has & HAS_SPECIFICATION) &&
            child.specification == declaration && has_value(&child)) {
            *found = child;
            die_complete(module, found);
            return 1;
        }
        if (child.tag == TAG_namespace && depth < MAX_NESTING &&
            definition_of(module, &child, declaration, found, depth + 1))
            return 1;
    }
    return 0;
}

/* A variable called name in one source file's tree; "a::b" names are followed. */
static int global_in(Module *module, const Die *root, const Die *parent,
                     const char *name, int qualified, Die *found, int depth)
{
    Die child;

    for (int ok = die_child(module, parent, &child); ok; ok = die_sibling(module, &child)) {
        if (child.tag == TAG_variable || (qualified && child.tag == TAG_member)) {
            Die variable = child;
            die_complete(module, &variable);
            if (!variable.name || strcmp(variable.name, name) != 0)
                continue;
            if (!(variable.has & IS_DECLARATION) ? has_value(&variable)
                                                 : (variable.has & HAS_CONST) != 0) {
                *found = variable;
                return 1;
            }
            if (qualified && definition_of(module, root, child.offset, found, 0))
                return 1;
        } else if ((child.tag == TAG_namespace || child.tag == TAG_class_type ||
                    child.tag == TAG_structure_type) && depth < MAX_NESTING) {
            const char *rest = within(name, child.name);
            /* a plain name is looked for in every namespace */
            if (rest ? global_in(module, root, &child, rest, 1, found, depth + 1)
                     : child.tag == TAG_namespace && !strstr(name, "::") &&
                       global_in(module, root, &child, name, qualified, found, depth + 1))
                return 1;
        }
    }
    return 0;
}

int variable_find_global(Context *context, const char *name, Value *value,
                         const char **why)
{
    Die root, found;
    Module *module = context->module;

    /* the source file we are in first: it may have a static one of that name */
    if (module && debuginfo_unit_of(module, context->function.offset, &root) &&
        global_in(module, &root, &root, name, 0, &found, 0))
        return variable_value(context, module, &found, value, why) ? 1 : -1;
    for (size_t m = 0; (module = debuginfo_module(m)) != NULL; m++)
        for (size_t unit = 0; debuginfo_unit(module, unit, &root); unit++)
            if (global_in(module, &root, &root, name, 0, &found, 0))
                return variable_value(context, module, &found, value, why) ? 1 : -1;
    return 0;
}

/* An enum value by its name, in the given entry and the blocks around it. */
static int enumerator_in(Module *module, const Die *parent, const char *name,
                         Value *value, int depth)
{
    Die child;

    for (int ok = die_child(module, parent, &child); ok; ok = die_sibling(module, &child)) {
        if (child.tag == TAG_enumeration_type) {
            Die one;
            for (int more = die_child(module, &child, &one); more;
                 more = die_sibling(module, &one)) {
                if (one.tag == TAG_enumerator && one.name && strcmp(one.name, name) == 0) {
                    *value = (Value){ .type = { .module = module, .die = child.offset },
                                      .bits = one.const_value };
                    return 1;
                }
            }
        } else if ((child.tag == TAG_namespace || child.tag == TAG_lexical_block) &&
                   depth < MAX_NESTING &&
                   enumerator_in(module, &child, name, value, depth + 1)) {
            return 1;
        }
    }
    return 0;
}

int enumerator_find(Context *context, const char *name, Value *value)
{
    Module *module = context->module;
    Die root;

    if (!module)
        return 0;
    if (enumerator_in(module, &context->function, name, value, 0))
        return 1;
    return debuginfo_unit_of(module, context->function.offset, &root) &&
           enumerator_in(module, &root, name, value, 0);
}
