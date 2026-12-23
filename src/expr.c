/*
 * Expressions such as "p->next->value", "grid[1][2]" or "i % 10 == 0": reading
 * them, working them out in the debugged program, and showing the results.
 */
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vars.h"

#define MAX_NESTING 64          /* of an expression */
#define MAX_SHOWN_DEPTH 4       /* structs inside structs */
#define MAX_ELEMENTS 32         /* of an array */
#define TEXT_PREVIEW 64         /* characters of a string */
#define MAX_DIMENSIONS 8

/* ---- reading an expression ---------------------------------------------- */

enum {
    E_NUMBER, E_REAL, E_CHAR, E_TEXT, E_NAME, E_REGISTER, E_MEMBER, E_ARROW, E_INDEX,
    E_DEREF, E_ADDRESS, E_NEGATE, E_NOT, E_COMPLEMENT, E_BINARY
};

struct Expr {
    int kind;
    const char *op;             /* of E_BINARY */
    Expr *left, *right;
    char *name;                 /* a name, a member or a string */
    uint64_t number;
    int hex;                    /* written as 0x... or with a leading 0 */
    double real;
};

/* longer ones first, so that "<=" is not read as "<" and then "=" */
static const struct { const char *text; int level; } OPERATORS[] = {
    {"||", 1}, {"&&", 2}, {"==", 6}, {"!=", 6}, {"<=", 7}, {">=", 7},
    {"<<", 8}, {">>", 8}, {"|", 3}, {"^", 4}, {"&", 5}, {"<", 7}, {">", 7},
    {"+", 9}, {"-", 9}, {"*", 10}, {"/", 10}, {"%", 10},
};

typedef struct {
    const char *at;
    int depth;
    char *error;
    size_t size;
    int failed;
} Parser;

static Expr *parse_binary(Parser *p, int minimum);

void expr_free(Expr *expr)
{
    if (!expr)
        return;
    expr_free(expr->left);
    expr_free(expr->right);
    free(expr->name);
    free(expr);
}

static void parse_error(Parser *p, const char *message)
{
    if (!p->failed)
        snprintf(p->error, p->size, "%s%s%s", message, *p->at ? ": " : "", p->at);
    p->failed = 1;
}

static void skip_spaces(Parser *p)
{
    while (isspace((unsigned char)*p->at))
        p->at++;
}

static int take(Parser *p, const char *text)
{
    size_t length = strlen(text);

    skip_spaces(p);
    if (strncmp(p->at, text, length) != 0)
        return 0;
    p->at += length;
    return 1;
}

/* A new node. Takes over left and right, also when it fails. */
static Expr *new_node(Parser *p, int kind, Expr *left, Expr *right)
{
    Expr *expr = calloc(1, sizeof *expr);
    if (!expr) {
        expr_free(left);
        expr_free(right);
        parse_error(p, "out of memory");
        return NULL;
    }
    expr->kind = kind;
    expr->left = left;
    expr->right = right;
    return expr;
}

static int is_name_start(char c)
{
    return isalpha((unsigned char)c) || c == '_';
}

static char *copy_text(const char *text, size_t length);

/* A name, which may have "::" in it. NULL if there is none here. */
static char *take_name(Parser *p)
{
    skip_spaces(p);
    if (!is_name_start(*p->at))
        return NULL;
    const char *start = p->at;
    while (isalnum((unsigned char)*p->at) || *p->at == '_' ||
           (p->at[0] == ':' && p->at[1] == ':' && is_name_start(p->at[2])))
        p->at += *p->at == ':' ? 2 : 1;

    return copy_text(start, (size_t)(p->at - start));
}

/* One character of a string or character constant; -1 if it makes no sense. */
static int take_character(Parser *p)
{
    if (!*p->at)
        return -1;
    char c = *p->at++;
    if (c != '\\')
        return (unsigned char)c;
    switch (*p->at ? *p->at++ : '?') {
    case 'n': return '\n';
    case 't': return '\t';
    case 'r': return '\r';
    case '0': return 0;
    case '\\': return '\\';
    case '\'': return '\'';
    case '"': return '"';
    default: return -1;
    }
}

static Expr *parse_number(Parser *p)
{
    const char *at = p->at;
    char *end;
    int hex = at[0] == '0' && (at[1] == 'x' || at[1] == 'X');
    size_t digits = strspn(at, "0123456789");

    if (!hex && (at[digits] == '.' || at[digits] == 'e' || at[digits] == 'E')) {
        Expr *expr = new_node(p, E_REAL, NULL, NULL);
        if (expr) {
            expr->real = strtod(at, &end);
            p->at = end;
        }
        return expr;
    }
    Expr *expr = new_node(p, E_NUMBER, NULL, NULL);
    if (!expr)
        return NULL;
    expr->number = strtoull(at, &end, 0);
    expr->hex = at[0] == '0';
    while (*end && strchr("uUlL", *end))
        end++;
    p->at = end;
    if (isalnum((unsigned char)*end)) {
        parse_error(p, "a bad number");
        expr_free(expr);
        return NULL;
    }
    return expr;
}

static char *copy_text(const char *text, size_t length)
{
    char *copy = malloc(length + 1);
    if (copy) {
        memcpy(copy, text, length);
        copy[length] = '\0';
    }
    return copy;
}

static Expr *parse_text(Parser *p)
{
    char text[256];
    size_t length = 0;

    p->at++;                                    /* the opening quote */
    while (*p->at && *p->at != '"') {
        int c = take_character(p);
        if (c < 0 || length + 1 >= sizeof text) {
            parse_error(p, "a bad string");
            return NULL;
        }
        text[length++] = (char)c;
    }
    if (*p->at != '"') {
        parse_error(p, "the string has no end");
        return NULL;
    }
    p->at++;
    text[length] = '\0';

    Expr *expr = new_node(p, E_TEXT, NULL, NULL);
    if (expr && !(expr->name = copy_text(text, length))) {
        expr_free(expr);
        return NULL;
    }
    return expr;
}

static Expr *named_node(Parser *p, int kind, Expr *left, char *name)
{
    Expr *expr = new_node(p, kind, left, NULL);
    if (!expr) {
        free(name);
        return NULL;
    }
    expr->name = name;
    return expr;
}

static Expr *parse_primary(Parser *p)
{
    skip_spaces(p);
    if (isdigit((unsigned char)*p->at) ||
        (*p->at == '.' && isdigit((unsigned char)p->at[1])))
        return parse_number(p);
    if (*p->at == '"')
        return parse_text(p);
    if (*p->at == '\'') {
        p->at++;
        int c = *p->at == '\'' ? -1 : take_character(p);
        if (c < 0 || *p->at != '\'') {
            parse_error(p, "a bad character");
            return NULL;
        }
        p->at++;
        Expr *expr = new_node(p, E_CHAR, NULL, NULL);
        if (expr)
            expr->number = (uint64_t)c;
        return expr;
    }
    if (take(p, "$")) {
        char *name = take_name(p);
        if (!name) {
            parse_error(p, "which register?");
            return NULL;
        }
        return named_node(p, E_REGISTER, NULL, name);
    }
    if (take(p, "(")) {
        Expr *expr = parse_binary(p, 0);
        if (expr && !take(p, ")")) {
            parse_error(p, "a ) is missing");
            expr_free(expr);
            return NULL;
        }
        return expr;
    }
    char *name = take_name(p);
    if (name)
        return named_node(p, E_NAME, NULL, name);
    parse_error(p, *p->at ? "I do not understand this" : "something is missing");
    return NULL;
}

static Expr *parse_postfix(Parser *p)
{
    Expr *expr = parse_primary(p);

    while (expr) {
        int kind = take(p, "->") ? E_ARROW : take(p, ".") ? E_MEMBER : 0;
        if (kind) {
            char *name = take_name(p);
            if (!name) {
                parse_error(p, "which member?");
                expr_free(expr);
                return NULL;
            }
            expr = named_node(p, kind, expr, name);     /* frees expr if it fails */
        } else if (take(p, "[")) {
            Expr *index = parse_binary(p, 0);
            if (!index || !take(p, "]")) {
                parse_error(p, "a ] is missing");
                expr_free(expr);
                expr_free(index);
                return NULL;
            }
            expr = new_node(p, E_INDEX, expr, index);
        } else {
            break;
        }
    }
    return expr;
}

static Expr *parse_unary(Parser *p)
{
    Expr *result = NULL;
    int kind = -1;

    if (++p->depth > MAX_NESTING) {
        parse_error(p, "too deeply nested");
        return NULL;
    }
    skip_spaces(p);
    if (take(p, "*"))
        kind = E_DEREF;
    else if (p->at[0] == '&' && p->at[1] != '&' && take(p, "&"))
        kind = E_ADDRESS;
    else if (take(p, "-"))
        kind = E_NEGATE;
    else if (p->at[0] == '!' && p->at[1] != '=' && take(p, "!"))
        kind = E_NOT;
    else if (take(p, "~"))
        kind = E_COMPLEMENT;

    if (kind < 0) {
        result = parse_postfix(p);
    } else {
        Expr *operand = parse_unary(p);
        if (operand)
            result = new_node(p, kind, operand, NULL);
    }
    p->depth--;
    return result;
}

/* Operators of at least this level, by "precedence climbing". */
static Expr *parse_binary(Parser *p, int minimum)
{
    const size_t count = sizeof OPERATORS / sizeof *OPERATORS;
    Expr *left = parse_unary(p);

    while (left) {
        size_t i = 0;
        skip_spaces(p);
        while (i < count && strncmp(p->at, OPERATORS[i].text, strlen(OPERATORS[i].text)))
            i++;
        if (i == count || OPERATORS[i].level < minimum)
            break;
        p->at += strlen(OPERATORS[i].text);
        Expr *right = parse_binary(p, OPERATORS[i].level + 1);
        if (!right) {
            expr_free(left);
            return NULL;
        }
        left = new_node(p, E_BINARY, left, right);
        if (left)
            left->op = OPERATORS[i].text;
    }
    return left;
}

Expr *expr_parse(const char *text, char *error, size_t size)
{
    Parser p = { .at = text, .error = error, .size = size };
    Expr *expr = parse_binary(&p, 0);

    if (expr) {
        skip_spaces(&p);
        if (*p.at) {
            parse_error(&p, "I do not understand this");
            expr_free(expr);
            expr = NULL;
        }
    }
    return expr;
}

/* ---- types -------------------------------------------------------------- */

static int type_entry(const Type *type, Die *die)
{
    return !type->pointers && !type->made_up && type->die &&
           die_read(type->module, type->die, die) && die->tag;
}

static Type entry_type(Module *module, const Die *die)
{
    return (Type){ .module = module, .die = die->has & HAS_TYPE ? die->type : 0 };
}

/* Looks through typedef, const and volatile. */
static Type type_strip(Type type)
{
    Die die;

    for (int i = 0; i < 16 && type_entry(&type, &die) &&
                    (die.tag == TAG_typedef || die.tag == TAG_const_type ||
                     die.tag == TAG_volatile_type || die.tag == TAG_restrict_type ||
                     die.tag == TAG_atomic_type); i++)
        type = entry_type(type.module, &die);
    return type;
}

/* What kind of type it is: a TAG_..., or 0 for void and made up ones. */
static unsigned type_tag(Type type)
{
    Die die;

    if (type.pointers)
        return TAG_pointer_type;
    type = type_strip(type);
    return type_entry(&type, &die) ? die.tag : 0;
}

/* The number of elements in each dimension of an array; 0 where unknown. */
static int array_counts(Type type, uint64_t *counts)
{
    Die die, range;
    int n = 0;

    type = type_strip(type);
    if (!type_entry(&type, &die))
        return 0;
    for (int ok = die_child(type.module, &die, &range); ok && n < MAX_DIMENSIONS;
         ok = die_sibling(type.module, &range)) {
        if (range.tag != TAG_subrange_type)
            continue;
        counts[n] = 0;
        if (range.has & HAS_COUNT)
            counts[n] = range.count;
        else if (range.has & HAS_UPPER)
            counts[n] = range.upper_bound - (range.has & HAS_LOWER ? range.lower_bound : 0) + 1;
        n++;
    }
    return n;
}

/* The type a pointer points to, or of an array's elements. */
static Type type_target(Type type)
{
    Die die;

    if (type.pointers) {
        type.pointers--;
        return type;
    }
    if (type.made_up == MADE_TEXT)
        return (Type){ .made_up = MADE_CHAR };
    Type stripped = type_strip(type);
    if (!type_entry(&stripped, &die))
        return (Type){ .module = type.module };     /* void */
    if (die.tag == TAG_array_type) {
        uint64_t counts[MAX_DIMENSIONS];
        if (stripped.dimension + 1 < array_counts(stripped, counts)) {
            stripped.dimension++;
            return stripped;
        }
    }
    return entry_type(stripped.module, &die);
}

static uint64_t type_size(Type type, int bits, int depth)
{
    Die die;

    if (type.pointers)
        return (uint64_t)bits / 8;
    switch (type.made_up) {
    case MADE_INT: case MADE_UINT: case MADE_REAL: return 8;
    case MADE_INT32: case MADE_UINT32: return 4;
    case MADE_CHAR: case MADE_TEXT: return 1;
    case MADE_FUNCTION: case MADE_REGISTER: return (uint64_t)bits / 8;
    }
    type = type_strip(type);
    if (depth > 8 || !type_entry(&type, &die))
        return 0;
    if (die.tag == TAG_array_type) {
        uint64_t counts[MAX_DIMENSIONS];
        int n = array_counts(type, counts);
        uint64_t size = type_size(entry_type(type.module, &die), bits, depth + 1);
        for (int i = type.dimension; i < n; i++)
            size *= counts[i];
        return size;
    }
    if (die.has & HAS_BYTE_SIZE)
        return die.byte_size;
    if (die.tag == TAG_pointer_type || die.tag == TAG_reference_type ||
        die.tag == TAG_rvalue_reference_type)
        return (uint64_t)bits / 8;
    return 0;
}

/* Is it a type of 1-byte characters, or of Windows' 2-byte ones? */
static int character_size(Type type, int bits)
{
    Die die;

    if (type.made_up == MADE_CHAR)
        return 1;
    for (int i = 0; i < 16 && type_entry(&type, &die); i++) {
        if (die.tag == TAG_typedef && die.name &&
            (strcmp(die.name, "wchar_t") == 0 || strcmp(die.name, "WCHAR") == 0))
            return type_size(type, bits, 0) == 2 ? 2 : 0;
        if (die.tag == TAG_base_type)
            return die.byte_size == 1 && (die.encoding == 6 || die.encoding == 8) ? 1 : 0;
        if (die.tag != TAG_typedef && die.tag != TAG_const_type &&
            die.tag != TAG_volatile_type)
            break;
        type = entry_type(type.module, &die);
    }
    return 0;
}

/* The type written as C does: "const char *", "int (*)(int)" or "int [2][3]". */
static void declare(Type type, const char *inner, char *out, size_t size, int depth,
                    int *budget)
{
    static const char *const made[] = {         /* in the order of MADE_ */
        "void", "long long", "unsigned long long", "int", "double", "char", "char *",
        "function", "long long", "unsigned int",
    };
    char text[512];
    Die die;

    if (depth > 16 || --*budget < 0) {
        snprintf(out, size, "...");
        return;
    }
    if (type.pointers) {
        type.pointers--;
        snprintf(text, sizeof text, "*%s", inner);
        declare(type, text, out, size, depth + 1, budget);
        return;
    }
    if (!type_entry(&type, &die)) {
        const char *name = (size_t)type.made_up < sizeof made / sizeof *made
                               ? made[type.made_up] : "?";
        snprintf(out, size, "%s%s%s", name, *inner ? " " : "", inner);
        return;
    }
    Type target = entry_type(type.module, &die);
    switch (die.tag) {
    case TAG_pointer_type:
    case TAG_reference_type:
    case TAG_rvalue_reference_type: {
        const char *mark = die.tag == TAG_pointer_type ? "*"
                         : die.tag == TAG_reference_type ? "&" : "&&";
        unsigned to = type_tag(target);
        if (to == TAG_array_type || to == TAG_subroutine_type)
            snprintf(text, sizeof text, "(%s%s)", mark, inner);
        else
            snprintf(text, sizeof text, "%s%s", mark, inner);
        declare(target, text, out, size, depth + 1, budget);
        return;
    }
    case TAG_const_type:
    case TAG_volatile_type: {
        const char *word = die.tag == TAG_const_type ? "const" : "volatile";
        Die below;
        if (type_entry(&target, &below) && below.tag == TAG_pointer_type) {
            /* a constant pointer: the word goes after the star */
            snprintf(text, sizeof text, "%s%s%s", word, *inner ? " " : "", inner);
            declare(target, text, out, size, depth + 1, budget);
        } else {
            char rest[512];
            declare(target, inner, rest, sizeof rest, depth + 1, budget);
            snprintf(out, size, "%s %s", word, rest);
        }
        return;
    }
    case TAG_array_type: {
        uint64_t counts[MAX_DIMENSIONS];
        int n = array_counts(type, counts);
        size_t used = (size_t)snprintf(text, sizeof text, "%s", inner);
        for (int i = type.dimension; i < n && used < sizeof text; i++)
            used += (size_t)(counts[i]
                ? snprintf(text + used, sizeof text - used, "[%llu]",
                           (unsigned long long)counts[i])
                : snprintf(text + used, sizeof text - used, "[]"));
        declare(target, text, out, size, depth + 1, budget);
        return;
    }
    case TAG_subroutine_type: {
        size_t used = (size_t)snprintf(text, sizeof text, "%s(", inner);
        Die parameter;
        int count = 0;
        for (int ok = die_child(type.module, &die, &parameter); ok && used < sizeof text;
             ok = die_sibling(type.module, &parameter)) {
            char one[128] = "...";
            if (parameter.tag == TAG_formal_parameter)
                declare(entry_type(type.module, &parameter), "", one, sizeof one, depth + 1, budget);
            used += (size_t)snprintf(text + used, sizeof text - used, "%s%s",
                                     count++ ? ", " : "", one);
        }
        if (used < sizeof text)
            snprintf(text + used, sizeof text - used, ")");
        declare(target, text, out, size, depth + 1, budget);
        return;
    }
    default: {
        const char *kind = die.tag == TAG_structure_type ? "struct "
                         : die.tag == TAG_union_type ? "union "
                         : die.tag == TAG_enumeration_type ? "enum " : "";
        const char *name = die.name;
        if (!name)
            name = "{...}";
        snprintf(out, size, "%s%s%s%s", kind, name, *inner ? " " : "", inner);
    }
    }
}

void type_format(const Type *type, char *text, size_t size)
{
    int budget = 200;           /* damaged types could go round for ever */
    declare(*type, "", text, size, 0, &budget);
}

/* ---- working it out ------------------------------------------------------ */

typedef struct {
    Context *context;
    char *error;
    size_t size;
} Eval;

typedef enum { K_SIGNED, K_UNSIGNED, K_REAL, K_POINTER } Kind;

typedef struct {
    Kind kind;
    uint64_t u;                 /* a signed one in two's complement */
    uint64_t width;             /* in bits, of the type it came from */
    double f;
} Number;

static int fail(Eval *e, const char *format, ...)
    __attribute__((format(__printf__, 2, 3)));

static int fail(Eval *e, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(e->error, e->size, format, arguments);
    va_end(arguments);
    return 0;
}

static int bits_of(const Eval *e)
{
    return e->context->dbg->bits;
}

static uint64_t pointer_mask(const Eval *e)
{
    return bits_of(e) == 32 ? 0xFFFFFFFFu : UINT64_MAX;
}

static int read_memory(Eval *e, DWORD64 address, void *buffer, size_t size)
{
    if (!ReadProcessMemory(e->context->dbg->process, (const void *)(uintptr_t)address,
                           buffer, size, NULL))
        return fail(e, "cannot read memory at 0x%llx", (unsigned long long)address);
    breakpoint_mask(e->context->dbg, address, buffer, size);
    return 1;
}

static uint64_t sign_extend(uint64_t value, uint64_t bits)
{
    if (!bits || bits >= 64)
        return value;
    uint64_t sign = (uint64_t)1 << (bits - 1);
    value &= (sign << 1) - 1;
    return (value ^ sign) - sign;
}

/* The 80-bit floating point of the x87, which long double is. */
static double from_x87(const unsigned char *bytes)
{
    uint64_t mantissa;
    uint16_t top;

    memcpy(&mantissa, bytes, sizeof mantissa);
    memcpy(&top, bytes + 8, sizeof top);
    int exponent = top & 0x7FFF;
    double value = exponent == 0x7FFF
        ? (mantissa << 1 ? (double)NAN : (double)INFINITY)
        : ldexp((double)mantissa, exponent - 16383 - 63);
    return top & 0x8000 ? -value : value;
}

/* The bytes of a value, at most 16. */
static int load(Eval *e, const Value *value, uint64_t size, unsigned char bytes[16])
{
    memset(bytes, 0, 16);
    if (!value->in_memory) {
        memcpy(bytes, &value->bits, sizeof value->bits);
        return 1;
    }
    if (value->bit_size)
        size = ((uint64_t)value->bit_offset + value->bit_size + 7) / 8;
    if (!size || size > 16)
        return fail(e, "it has a size I cannot read");
    return read_memory(e, value->address, bytes, (size_t)size);
}

/* The value as one number. */
static int to_number(Eval *e, const Value *value, Number *n)
{
    unsigned char bytes[16];
    uint64_t raw, size, encoding = 0;
    int made = value->type.pointers ? 0 : value->type.made_up;
    Die die;

    *n = (Number){ .kind = K_SIGNED, .width = (uint64_t)bits_of(e) };
    if (value->type.pointers) {
        n->kind = K_POINTER;
        n->u = value->bits;
        return 1;
    }
    switch (made) {
    case MADE_REAL:
        n->kind = K_REAL;
        n->f = value->real;
        return 1;
    case MADE_FUNCTION:
        n->kind = K_POINTER;
        n->u = value->bits;
        return 1;
    case MADE_INT:              /* as in C, a small constant is an "int" */
    case MADE_UINT:
    case MADE_UINT32:
    case MADE_REGISTER:
    case MADE_INT32:
    case MADE_CHAR:
        size = type_size(value->type, bits_of(e), 0);
        if (made == MADE_REGISTER && !value->in_memory)
            size = 8;                           /* "bits" has it, sign and all */
        if (!load(e, value, size, bytes))       /* from memory, or what we have */
            return 0;
        memcpy(&raw, bytes, sizeof raw);
        if (made == MADE_UINT || made == MADE_UINT32) {
            n->kind = K_UNSIGNED;
            n->u = raw;
            n->width = size * 8;
        } else if (made == MADE_INT && !value->in_memory) {
            n->u = raw;
            n->width = (int64_t)raw >= INT32_MIN && (int64_t)raw <= INT32_MAX ? 32 : 64;
        } else {
            n->u = sign_extend(raw, size * 8);
            n->width = size * 8;
        }
        return 1;
    case MADE_TEXT:
        return fail(e, "a string can only be compared, with == or !=");
    }

    unsigned tag = type_tag(value->type);
    size = type_size(value->type, bits_of(e), 0);
    switch (tag) {
    case TAG_array_type:
    case TAG_subroutine_type:
        if (!value->in_memory)
            return fail(e, "it is not in memory");
        n->kind = K_POINTER;
        n->u = value->address;
        return 1;
    case TAG_structure_type: case TAG_class_type: case TAG_union_type:
        return fail(e, "a struct is not one number: name a member");
    case TAG_pointer_type: case TAG_reference_type: case TAG_rvalue_reference_type:
    case TAG_base_type: case TAG_enumeration_type:
        break;
    default:
        return fail(e, "it has no value (void)");
    }

    if (!size || size > 16)
        return fail(e, "it has a size I cannot read");
    if (!load(e, value, size, bytes))
        return 0;
    memcpy(&raw, bytes, sizeof raw);
    uint64_t width = size * 8 < 64 ? size * 8 : 64;
    if (value->bit_size) {
        if (value->bit_offset + value->bit_size > 64)
            return fail(e, "a bit field too wide to read");
        raw >>= value->bit_offset;
        width = value->bit_size;
    }
    if (width < 64)
        raw &= ((uint64_t)1 << width) - 1;
    n->width = width;

    Type stripped = type_strip(value->type);
    if (type_entry(&stripped, &die))
        encoding = die.encoding;
    if (tag == TAG_pointer_type || tag == TAG_reference_type ||
        tag == TAG_rvalue_reference_type) {
        n->kind = K_POINTER;
        n->u = raw;
    } else if (tag == TAG_base_type && encoding == 4) {         /* floating */
        n->kind = K_REAL;
        if (size == 4) {
            float single;
            memcpy(&single, bytes, sizeof single);
            n->f = single;
        } else if (size == 8) {
            memcpy(&n->f, bytes, sizeof n->f);
        } else {
            n->f = from_x87(bytes);
        }
    } else if (encoding == 5 || encoding == 6 ||                /* signed */
               (tag == TAG_enumeration_type && !encoding)) {
        n->u = sign_extend(raw, width);
    } else if (tag == TAG_base_type && encoding != 2 && encoding != 7 &&
               encoding != 8 && encoding != 0x10) {
        return fail(e, "a kind of number I do not know");
    } else {
        n->kind = K_UNSIGNED;
        n->u = raw;
    }
    return 1;
}

static int truth(Eval *e, const Value *value, int *result)
{
    Number n;
    if (!to_number(e, value, &n))
        return 0;
    *result = n.kind == K_REAL ? n.f != 0 : n.u != 0;
    return 1;
}

static void made(Value *value, int kind, uint64_t bits)
{
    *value = (Value){ .type = { .made_up = kind }, .bits = bits };
}

/* A value in memory of a given type. */
static void at_address(Value *value, Type type, DWORD64 address)
{
    *value = (Value){ .type = type, .in_memory = 1, .address = address };
}

/* A reference is used as what it refers to. */
static int follow_reference(Eval *e, Value *value)
{
    unsigned tag = type_tag(value->type);
    Number n;

    if (tag != TAG_reference_type && tag != TAG_rvalue_reference_type)
        return 1;
    if (!to_number(e, value, &n))
        return 0;
    Type target = type_target(type_strip(value->type));
    at_address(value, target, n.u);
    return 1;
}

/* The member of the struct at "base": its type, address and bits. */
static void place_member(Module *module, const Die *member, DWORD64 base, Value *out)
{
    at_address(out, entry_type(module, member), base + member->member_location);
    if (!(member->has & HAS_BIT_SIZE))
        return;
    uint64_t bit = member->data_bit_offset;
    if (!(member->has & HAS_DATA_BIT_OFFSET)) {             /* before DWARF 4 */
        uint64_t unit = member->has & HAS_BYTE_SIZE ? member->byte_size : 4;
        bit = member->member_location * 8 + unit * 8 - member->bit_offset -
              member->bit_size;
    }
    out->address = base + bit / 8;
    out->bit_offset = (unsigned)(bit % 8);
    out->bit_size = (unsigned)member->bit_size;
}

/* Looks for a member by name, also inside base classes and nameless members. */
#define MEMBER_BUDGET 10000

static int find_member(Module *module, uint64_t structure, const char *name,
                       uint64_t start, DWORD64 base, Value *out, int depth, int *budget)
{
    Die type, member;

    if (!die_read(module, structure, &type))
        return 0;
    for (int ok = die_child(module, &type, &member); ok && --*budget >= 0;
         ok = die_sibling(module, &member)) {
        if ((member.tag != TAG_member && member.tag != TAG_inheritance) ||
            (member.has & (IS_EXTERNAL | IS_DECLARATION)))
            continue;
        uint64_t offset = start + member.member_location;
        if (member.tag == TAG_member && member.name && strcmp(member.name, name) == 0) {
            place_member(module, &member, base + start, out);
            return 1;
        }
        if ((member.tag == TAG_inheritance || !member.name) && depth < 8) {
            Type inner = type_strip(entry_type(module, &member));
            if (find_member(module, inner.die, name, offset, base, out, depth + 1, budget))
                return 1;
        }
    }
    return 0;
}

static int member_of(Eval *e, const Value *value, const char *name, Value *out)
{
    unsigned tag = type_tag(value->type);
    Type type = type_strip(value->type);

    if (tag != TAG_structure_type && tag != TAG_class_type && tag != TAG_union_type)
        return fail(e, "only a struct, class or union has members");
    if (!value->in_memory)
        return fail(e, "it is not in memory");
    int budget = MEMBER_BUDGET;
    if (!find_member(type.module, type.die, name, 0, value->address, out, 0, &budget))
        return fail(e, "there is no member called %s", name);
    return follow_reference(e, out);
}

/* The thing a pointer points to, or element "index" of an array. */
static int element(Eval *e, const Value *value, int64_t index, Value *out)
{
    unsigned tag = type_tag(value->type);
    Type target;
    DWORD64 start;

    if (tag == TAG_array_type) {
        if (!value->in_memory)
            return fail(e, "the array is not in memory");
        start = value->address;
        target = type_target(type_strip(value->type));
    } else if (tag == TAG_pointer_type) {
        Number n;
        if (!to_number(e, value, &n))
            return 0;
        start = n.u;
        target = type_target(value->type.pointers ? value->type : type_strip(value->type));
    } else if (value->type.made_up == MADE_INT || value->type.made_up == MADE_UINT ||
               value->type.made_up == MADE_UINT32 || value->type.made_up == MADE_REGISTER) {
        /* a number as an address: an int there; through a register, a word */
        Number n;
        if (!to_number(e, value, &n))
            return 0;
        start = n.u;
        target = (Type){ .made_up = value->type.made_up == MADE_REGISTER ? MADE_REGISTER
                                                                         : MADE_INT32 };
    } else {
        return fail(e, "only pointers and arrays can be followed");
    }

    uint64_t size = type_size(target, bits_of(e), 0);
    if (!size && type_tag(target) != TAG_subroutine_type)
        return fail(e, "it points to something of unknown size");
    at_address(out, target, (start + (DWORD64)(index * (int64_t)size)) & pointer_mask(e));
    return follow_reference(e, out);
}

static int evaluate(Eval *e, const Expr *expr, Value *out);

/* Was any part of the program built with debug information? */
static int any_debug_information(void)
{
    const Module *module;
    for (size_t i = 0; (module = debuginfo_module(i)) != NULL; i++)
        if (module->info.size)
            return 1;
    return 0;
}

/* A name: of a variable, an enum value or a function. */
static int lookup(Eval *e, const char *name, Value *out)
{
    Context *context = e->context;
    const char *why = "";
    Value self;
    int found = variable_find_local(context, name, out, &why);

    if (!found && variable_find_local(context, "this", &self, &why) == 1) {
        Value object;                           /* a member, as C++ allows */
        Number n;
        if (to_number(e, &self, &n) && n.u &&
            type_tag(self.type) == TAG_pointer_type) {
            at_address(&object, type_target(type_strip(self.type)), n.u);
            Type type = type_strip(object.type);
            int budget = MEMBER_BUDGET;
            if (find_member(type.module, type.die, name, 0, n.u, out, 0, &budget))
                found = 1;
        }
    }
    if (!found)
        found = variable_find_global(context, name, out, &why);
    if (found < 0)
        return fail(e, "cannot show %s: %s", name, why);
    if (found)
        return follow_reference(e, out);
    if (enumerator_find(context, name, out))
        return 1;

    DWORD64 address;
    if (symbols_find(context->dbg->process, name, &address)) {
        made(out, MADE_FUNCTION, address);
        return 1;
    }
    return fail(e, "there is no variable called %s here%s", name,
                context->module || any_debug_information() ? ""
                    : " (there is no debug information: build with gcc -g -O0)");
}

static int register_value(Eval *e, const char *name, Value *out)
{
    Registers registers = e->context->registers;
    const DWORD64 *slot = register_slot(&registers, name, bits_of(e));

    if (!slot)
        return fail(e, "there is no register %s", name);
    made(out, MADE_REGISTER, sign_extend(*slot, (uint64_t)bits_of(e)));
    return 1;
}

static int compare_text(Eval *e, const Value *a, const Value *b, int *equal)
{
    const Value *text = a->type.made_up == MADE_TEXT ? a : b;
    const Value *other = text == a ? b : a;

    if (other->type.made_up == MADE_TEXT) {
        *equal = strcmp(text->text, other->text) == 0;
        return 1;
    }
    unsigned tag = type_tag(other->type);
    Type target = type_target(other->type.pointers ? other->type : type_strip(other->type));
    DWORD64 address;
    if (tag == TAG_array_type && other->in_memory) {
        address = other->address;
    } else if (tag == TAG_pointer_type) {
        Number n;
        if (!to_number(e, other, &n))
            return 0;
        address = n.u;
    } else {
        return fail(e, "only a string can be compared with a string");
    }
    if (character_size(target, bits_of(e)) != 1)
        return fail(e, "it is not a string of chars");

    size_t length = strlen(text->text) + 1;     /* with its end */
    *equal = 1;
    for (size_t i = 0; i < length && *equal && address; i++) {
        char c;
        if (!read_memory(e, address + i, &c, 1))
            return 0;
        *equal = c == text->text[i];
    }
    if (!address)
        *equal = 0;
    return 1;
}

/* As in C: an unsigned type narrower than int is used as an int. */
static int counts_as_unsigned(const Number *n)
{
    return n->kind == K_UNSIGNED && n->width >= 32;
}

static int arithmetic(Eval *e, const Expr *expr, const Value *a, const Value *b, Value *out)
{
    const char *op = expr->op;
    int equality = !strcmp(op, "==") || !strcmp(op, "!=");
    int order = !strcmp(op, "<") || !strcmp(op, ">") || !strcmp(op, "<=") || !strcmp(op, ">=");
    Number x, y;

    if (equality && (a->type.made_up == MADE_TEXT || b->type.made_up == MADE_TEXT)) {
        int equal;
        if (!compare_text(e, a, b, &equal))
            return 0;
        made(out, MADE_INT, (uint64_t)(equal == (op[0] == '=')));
        return 1;
    }
    if (!to_number(e, a, &x) || !to_number(e, b, &y))
        return 0;

    if (x.kind == K_REAL || y.kind == K_REAL) {
        double left = x.kind == K_REAL ? x.f : x.kind == K_SIGNED ? (double)(int64_t)x.u
                                                                  : (double)x.u;
        double right = y.kind == K_REAL ? y.f : y.kind == K_SIGNED ? (double)(int64_t)y.u
                                                                   : (double)y.u;
        if (equality || order) {
            int result = !strcmp(op, "==") ? left == right
                       : !strcmp(op, "!=") ? left != right
                       : !strcmp(op, "<") ? left < right
                       : !strcmp(op, ">") ? left > right
                       : !strcmp(op, "<=") ? left <= right : left >= right;
            made(out, MADE_INT, (uint64_t)result);
            return 1;
        }
        if (!strchr("+-*/", op[0]) || op[1])
            return fail(e, "%s does not work on fractions", op);
        made(out, MADE_REAL, 0);
        out->real = op[0] == '+' ? left + right : op[0] == '-' ? left - right
                  : op[0] == '*' ? left * right : left / right;
        return 1;
    }

    if (equality || order) {
        /* C's rule: with an unsigned side, both are compared as that type */
        uint64_t width = 0;
        if (x.kind == K_POINTER || y.kind == K_POINTER)
            width = (uint64_t)bits_of(e);
        else if (counts_as_unsigned(&x) || counts_as_unsigned(&y))
            width = x.width > y.width ? x.width : y.width;
        if (width && x.kind != K_POINTER && y.kind != K_POINTER &&
            ((x.kind == K_SIGNED && x.width > y.width) ||
             (y.kind == K_SIGNED && y.width > x.width)))
            width = 0;                          /* the signed type holds both */

        uint64_t mask = width && width < 64 ? ((uint64_t)1 << width) - 1 : UINT64_MAX;
        int equal = (x.u & mask) == (y.u & mask);
        int less = width ? (x.u & mask) < (y.u & mask) : (int64_t)x.u < (int64_t)y.u;
        int result = !strcmp(op, "==") ? equal : !strcmp(op, "!=") ? !equal
                   : !strcmp(op, "<") ? less : !strcmp(op, ">") ? !less && !equal
                   : !strcmp(op, "<=") ? less || equal : !less;
        made(out, MADE_INT, (uint64_t)result);
        return 1;
    }

    /* a pointer moves in steps of what it points to */
    const Value *pointer = x.kind == K_POINTER ? a : y.kind == K_POINTER ? b : NULL;
    if (pointer && (op[0] == '+' || op[0] == '-')) {
        unsigned tag = type_tag(pointer->type);
        Type target = type_target(pointer->type.pointers ? pointer->type
                                                         : type_strip(pointer->type));
        uint64_t size = tag == 0 ? 1 : type_size(target, bits_of(e), 0);
        if (!size)
            size = 1;
        if (x.kind == K_POINTER && y.kind == K_POINTER) {
            if (op[0] == '+')
                return fail(e, "two pointers cannot be added");
            made(out, MADE_INT, (uint64_t)((int64_t)(x.u - y.u) / (int64_t)size));
            return 1;
        }
        if (op[0] == '-' && y.kind == K_POINTER)
            return fail(e, "a pointer cannot be taken from a number");
        uint64_t number = x.kind == K_POINTER ? y.u : x.u;
        uint64_t address = x.kind == K_POINTER ? x.u : y.u;
        address = op[0] == '-' ? address - number * size : address + number * size;
        *out = (Value){ .type = target, .bits = address & pointer_mask(e) };
        out->type.pointers++;
        return 1;
    }

    int unsigned_result = counts_as_unsigned(&x) || counts_as_unsigned(&y) ||
                          x.kind == K_POINTER || y.kind == K_POINTER;
    int from_register = a->type.made_up == MADE_REGISTER || b->type.made_up == MADE_REGISTER;
    uint64_t result;
    if ((op[0] == '/' || op[0] == '%') && !y.u)
        return fail(e, "division by zero");
    if (!strcmp(op, "+"))
        result = x.u + y.u;
    else if (!strcmp(op, "-"))
        result = x.u - y.u;
    else if (!strcmp(op, "*"))
        result = x.u * y.u;
    else if (!strcmp(op, "/") || !strcmp(op, "%")) {
        if (unsigned_result)
            result = op[0] == '/' ? x.u / y.u : x.u % y.u;
        else if ((int64_t)y.u == -1)            /* the one case that overflows */
            result = op[0] == '/' ? 0 - x.u : 0;
        else
            result = (uint64_t)(op[0] == '/' ? (int64_t)x.u / (int64_t)y.u
                                             : (int64_t)x.u % (int64_t)y.u);
    } else if (!strcmp(op, "&"))
        result = x.u & y.u;
    else if (!strcmp(op, "|"))
        result = x.u | y.u;
    else if (!strcmp(op, "^"))
        result = x.u ^ y.u;
    else if (!strcmp(op, "<<"))
        result = y.u < 64 ? x.u << y.u : 0;
    else if (!strcmp(op, ">>"))
        result = y.u >= 64 ? 0
               : x.kind == K_SIGNED ? (uint64_t)((int64_t)x.u >> y.u) : x.u >> y.u;
    else
        return fail(e, "I cannot work out %s", op);
    made(out, from_register ? MADE_REGISTER : unsigned_result ? MADE_UINT : MADE_INT, result);
    return 1;
}

static int binary(Eval *e, const Expr *expr, Value *out)
{
    Value a, b;

    if (!strcmp(expr->op, "&&") || !strcmp(expr->op, "||")) {
        int left, right = 0, is_and = expr->op[0] == '&';
        if (!evaluate(e, expr->left, &a) || !truth(e, &a, &left))
            return 0;
        /* as in C: the right side is not looked at if the left one settles it */
        if (left == is_and &&
            (!evaluate(e, expr->right, &b) || !truth(e, &b, &right)))
            return 0;
        made(out, MADE_INT, (uint64_t)(left == is_and ? right : left));
        return 1;
    }
    return evaluate(e, expr->left, &a) && evaluate(e, expr->right, &b) &&
           arithmetic(e, expr, &a, &b, out);
}

static int evaluate(Eval *e, const Expr *expr, Value *out)
{
    Value value, index;
    Number n;
    int true_or_false;

    switch (expr->kind) {
    case E_NUMBER:
        /* as in C: 0xFFFFFFFF is an unsigned int, not a long */
        made(out, expr->number > INT64_MAX ? MADE_UINT
                  : expr->hex && expr->number > INT32_MAX && expr->number <= UINT32_MAX
                      ? MADE_UINT32 : MADE_INT, expr->number);
        return 1;
    case E_REAL:
        made(out, MADE_REAL, 0);
        out->real = expr->real;
        return 1;
    case E_CHAR:
        made(out, MADE_CHAR, expr->number);
        return 1;
    case E_TEXT:
        made(out, MADE_TEXT, 0);
        out->text = expr->name;
        return 1;
    case E_NAME:
        return lookup(e, expr->name, out);
    case E_REGISTER:
        return register_value(e, expr->name, out);
    case E_MEMBER:
        return evaluate(e, expr->left, &value) && member_of(e, &value, expr->name, out);
    case E_ARROW:
        return evaluate(e, expr->left, &value) && element(e, &value, 0, &value) &&
               member_of(e, &value, expr->name, out);
    case E_DEREF:
        return evaluate(e, expr->left, &value) && element(e, &value, 0, out);
    case E_INDEX:
        if (!evaluate(e, expr->left, &value) || !evaluate(e, expr->right, &index) ||
            !to_number(e, &index, &n))
            return 0;
        if (n.kind == K_REAL || n.kind == K_POINTER)
            return fail(e, "an index must be a whole number");
        return element(e, &value, (int64_t)n.u, out);
    case E_ADDRESS:
        if (!evaluate(e, expr->left, &value))
            return 0;
        if (!value.in_memory || value.bit_size)
            return fail(e, "it has no address");
        *out = (Value){ .type = value.type, .bits = value.address };
        out->type.pointers++;
        return 1;
    case E_NEGATE:
        if (!evaluate(e, expr->left, &value) || !to_number(e, &value, &n))
            return 0;
        if (n.kind == K_REAL) {
            made(out, MADE_REAL, 0);
            out->real = -n.f;
        } else {
            made(out, MADE_INT, 0 - n.u);
        }
        return 1;
    case E_NOT:
        if (!evaluate(e, expr->left, &value) || !truth(e, &value, &true_or_false))
            return 0;
        made(out, MADE_INT, (uint64_t)!true_or_false);
        return 1;
    case E_COMPLEMENT:
        if (!evaluate(e, expr->left, &value) || !to_number(e, &value, &n))
            return 0;
        if (n.kind == K_REAL)
            return fail(e, "~ does not work on fractions");
        made(out, n.kind == K_SIGNED ? MADE_INT : MADE_UINT, ~n.u);
        return 1;
    case E_BINARY:
        return binary(e, expr, out);
    }
    return fail(e, "I cannot work that out");
}

int expr_evaluate(Context *context, const Expr *expr, Value *value, char *error, size_t size)
{
    Eval e = { context, error, size };
    return evaluate(&e, expr, value);
}

int expr_true(Context *context, const Expr *expr, int *result, char *error, size_t size)
{
    Eval e = { context, error, size };
    Value value;
    return evaluate(&e, expr, &value) && truth(&e, &value, result);
}

/* ---- showing a value ----------------------------------------------------- */

typedef struct {
    char *text;
    size_t size, used;
} Buffer;

static void put(Buffer *b, const char *format, ...)
    __attribute__((format(__printf__, 2, 3)));

static void put(Buffer *b, const char *format, ...)
{
    va_list arguments;

    if (b->used + 1 >= b->size)
        return;
    va_start(arguments, format);
    int n = vsnprintf(b->text + b->used, b->size - b->used, format, arguments);
    va_end(arguments);
    if (n > 0)
        b->used += (size_t)n < b->size - b->used ? (size_t)n : b->size - b->used - 1;
}

static int full(const Buffer *b)
{
    return b->used + 16 >= b->size;
}

/* One character, as it would be written inside quotes. */
static void put_character(Buffer *b, unsigned c)
{
    if (c == '\n')
        put(b, "\\n");
    else if (c == '\t')
        put(b, "\\t");
    else if (c == '\r')
        put(b, "\\r");
    else if (c == '\0')
        put(b, "\\0");
    else if (c == '\\' || c == '"' || c == '\'')
        put(b, "\\%c", c);
    else if (c >= 32 && c < 127)
        put(b, "%c", c);
    else if (c < 256)
        put(b, "\\x%02x", c);
    else
        put(b, "\\u%04x", c);
}

/* The string at an address, of 1 or 2 byte characters, up to its end. */
static void put_string(Eval *e, Buffer *b, DWORD64 address, int width, uint64_t limit)
{
    uint64_t count = limit && limit < TEXT_PREVIEW ? limit : TEXT_PREVIEW;
    uint64_t i = 0;

    put(b, width == 2 ? "L\"" : "\"");
    for (; i < count; i++) {
        uint16_t c = 0;
        if (!ReadProcessMemory(e->context->dbg->process,
                               (const void *)(uintptr_t)(address + i * (uint64_t)width),
                               &c, (SIZE_T)width, NULL)) {
            put(b, "\" (cannot be read further)");
            return;
        }
        if (!c)
            break;
        put_character(b, c);
    }
    put(b, i == TEXT_PREVIEW ? "\"..." : "\"");
}

static void format_value(Eval *e, Buffer *b, const Value *value, int depth);

static void format_struct(Eval *e, Buffer *b, const Value *value, int depth)
{
    Type type = type_strip(value->type);
    Die die, member;
    int shown = 0;

    if (depth >= MAX_SHOWN_DEPTH || !value->in_memory || !type_entry(&type, &die)) {
        put(b, "{...}");
        return;
    }
    put(b, "{");
    for (int ok = die_child(type.module, &die, &member); ok && !full(b);
         ok = die_sibling(type.module, &member)) {
        if ((member.tag != TAG_member && member.tag != TAG_inheritance) ||
            (member.has & (IS_EXTERNAL | IS_DECLARATION | IS_ARTIFICIAL)))
            continue;
        Value inner;
        if (member.tag == TAG_member && member.name) {
            place_member(type.module, &member, value->address, &inner);
            put(b, "%s%s = ", shown++ ? ", " : "", member.name);
        } else {                        /* a base class, or a nameless member */
            at_address(&inner, entry_type(type.module, &member),
                       value->address + member.member_location);
            put(b, "%s", shown++ ? ", " : "");
            if (member.tag == TAG_inheritance) {
                char name[128];
                type_format(&inner.type, name, sizeof name);
                put(b, "<%s> = ", name);
            }
        }
        format_value(e, b, &inner, depth + 1);
    }
    put(b, "}");
}

static void format_array(Eval *e, Buffer *b, const Value *value, int depth)
{
    uint64_t counts[MAX_DIMENSIONS] = {0};
    int dimensions = array_counts(value->type, counts);
    Type type = type_strip(value->type);
    int at = type.dimension;
    uint64_t count = at < dimensions ? counts[at] : 0;
    Type target = type_target(type);

    if (!value->in_memory || !count) {
        put(b, "{...}");
        return;
    }
    int width = at + 1 == dimensions ? character_size(target, bits_of(e)) : 0;
    if (width) {
        put_string(e, b, value->address, width, count);
        return;
    }
    uint64_t size = type_size(target, bits_of(e), 0);
    if (depth >= MAX_SHOWN_DEPTH || !size) {
        put(b, "{...}");
        return;
    }
    put(b, "{");
    for (uint64_t i = 0; i < count && !full(b); i++) {
        if (i == MAX_ELEMENTS) {
            put(b, ", ...");
            break;
        }
        Value inner;
        at_address(&inner, target, value->address + i * size);
        put(b, "%s", i ? ", " : "");
        format_value(e, b, &inner, depth + 1);
    }
    put(b, "}");
}

static void format_function(Eval *e, Buffer *b, DWORD64 address)
{
    char name[256];

    put(b, "0x%llx", (unsigned long long)address);
    if (address && symbols_name(e->context->dbg->process, address, name, sizeof name))
        put(b, " <%s>", name);
}

static void format_pointer(Eval *e, Buffer *b, const Value *value, DWORD64 address)
{
    char name[256];
    Type target = type_target(value->type.pointers ? value->type : type_strip(value->type));

    type_format(&value->type, name, sizeof name);
    put(b, "(%s) 0x%llx", name, (unsigned long long)address);
    if (!address)
        return;
    int width = character_size(target, bits_of(e));
    if (width) {
        put(b, " ");
        put_string(e, b, address, width, 0);
    } else if (type_tag(target) == TAG_subroutine_type &&
               symbols_name(e->context->dbg->process, address, name, sizeof name)) {
        put(b, " <%s>", name);
    }
}

static void format_enum(Buffer *b, Type type, const Number *n)
{
    Die die, one;
    uint64_t mask = UINT64_MAX;

    type = type_strip(type);
    if (type_entry(&type, &die)) {
        if ((die.has & HAS_BYTE_SIZE) && die.byte_size < 8)
            mask = ((uint64_t)1 << (die.byte_size * 8)) - 1;
        for (int ok = die_child(type.module, &die, &one); ok;
             ok = die_sibling(type.module, &one)) {
            if (one.tag == TAG_enumerator && one.name &&
                (one.const_value & mask) == (n->u & mask)) {
                put(b, "%s", one.name);
                return;
            }
        }
    }
    put(b, "%lld", (long long)n->u);
}

static void format_value(Eval *e, Buffer *b, const Value *value, int depth)
{
    Number n;
    Die die;
    int made_up = value->type.pointers ? 0 : value->type.made_up;

    switch (made_up) {
    case MADE_TEXT:
        put(b, "\"%s\"", value->text);
        return;
    case MADE_FUNCTION:
        format_function(e, b, value->bits);
        return;
    case MADE_REAL:
        put(b, "%.15g", value->real);
        return;
    case MADE_UINT: case MADE_UINT32: case MADE_INT: case MADE_REGISTER:
        if (!to_number(e, value, &n))
            put(b, "(%s)", e->error);
        else if (made_up == MADE_REGISTER)
            put(b, "0x%llx (%lld)", (unsigned long long)(n.u & pointer_mask(e)),
                (long long)n.u);
        else
            put(b, n.kind == K_SIGNED ? "%lld" : "%llu", (unsigned long long)n.u);
        return;
    }

    unsigned tag = made_up ? TAG_base_type : type_tag(value->type);
    if (tag == TAG_reference_type || tag == TAG_rvalue_reference_type) {
        Value target = *value;                  /* show what it refers to */
        if (depth >= MAX_SHOWN_DEPTH)
            put(b, "...");
        else if (follow_reference(e, &target))
            format_value(e, b, &target, depth + 1);
        else
            put(b, "(%s)", e->error);
        return;
    }
    switch (tag) {
    case TAG_structure_type: case TAG_class_type: case TAG_union_type:
        format_struct(e, b, value, depth);
        return;
    case TAG_array_type:
        format_array(e, b, value, depth);
        return;
    case TAG_subroutine_type:
        format_function(e, b, value->address);
        return;
    }
    if (!to_number(e, value, &n)) {
        put(b, "(%s)", e->error);
        return;
    }
    if (tag == TAG_pointer_type) {
        format_pointer(e, b, value, n.u);
        return;
    }
    if (tag == TAG_enumeration_type) {
        format_enum(b, value->type, &n);
        return;
    }
    Type stripped = type_strip(value->type);
    uint64_t encoding = 0, size = type_size(value->type, bits_of(e), 0);
    if (type_entry(&stripped, &die))
        encoding = die.encoding;
    if (n.kind == K_REAL) {
        put(b, size == 4 ? "%.9g" : "%.15g", n.f);
    } else if (encoding == 2) {
        put(b, "%s", n.u ? "true" : "false");
    } else {
        put(b, n.kind == K_SIGNED ? "%lld" : "%llu", (unsigned long long)n.u);
        if ((made_up == MADE_CHAR || encoding == 6 || encoding == 8) && size == 1) {
            put(b, " '");
            put_character(b, (unsigned)(n.u & 0xFF));
            put(b, "'");
        }
    }
}

uint64_t value_size(Context *context, const Value *value)
{
    return type_size(value->type, context->dbg->bits, 0);
}

void value_format(Context *context, const Value *value, char *text, size_t size)
{
    char error[256] = "";
    Eval e = { context, error, sizeof error };
    Buffer b = { text, size, 0 };

    if (size)
        text[0] = '\0';
    format_value(&e, &b, value, 0);
    if (full(&b) && size > 8)               /* it was cut off: say so */
        strcpy(text + (b.used < size - 5 ? b.used : size - 5), " ...");
}

/* ---- changing a value ---------------------------------------------------- */

/* A fraction as a whole number; 0 for one too big to be one. */
static uint64_t whole(double real)
{
    return real > -9.2e18 && real < 9.2e18 ? (uint64_t)(int64_t)real : 0;
}

int value_number(Context *context, const Value *value, uint64_t *number,
                 char *error, size_t size)
{
    Eval e = { context, error, size };
    Number n;

    if (!to_number(&e, value, &n))
        return 0;
    *number = n.kind == K_REAL ? whole(n.f) : n.u;
    return 1;
}

int value_write(Context *context, const Value *target, const Value *source,
                char *error, size_t size)
{
    Eval e = { context, error, size };
    Die die;
    Number n;
    unsigned char bytes[16] = {0};

    if (!target->in_memory)
        return fail(&e, "only variables in memory can be changed");
    unsigned tag = target->type.made_up ? TAG_base_type : type_tag(target->type);
    if (tag != TAG_base_type && tag != TAG_pointer_type && tag != TAG_enumeration_type)
        return fail(&e, "change one member or element at a time");
    if (!to_number(&e, source, &n))
        return 0;

    uint64_t length = type_size(target->type, bits_of(&e), 0);
    Type stripped = type_strip(target->type);
    int floating = type_entry(&stripped, &die) && die.tag == TAG_base_type &&
                   die.encoding == 4;
    if (floating) {
        double real = n.kind == K_REAL ? n.f : n.kind == K_SIGNED ? (double)(int64_t)n.u
                                                                  : (double)n.u;
        if (length == 4) {
            float single = (float)real;
            memcpy(bytes, &single, sizeof single);
        } else if (length == 8) {
            memcpy(bytes, &real, sizeof real);
        } else {
            return fail(&e, "a long double cannot be changed");
        }
    } else {
        uint64_t number = n.kind == K_REAL ? whole(n.f) : n.u;
        if (!length || length > 8)
            return fail(&e, "it has a size I cannot write");
        if (target->bit_size) {
            uint64_t old = 0, mask = target->bit_size >= 64 ? UINT64_MAX
                                     : ((uint64_t)1 << target->bit_size) - 1;
            length = ((uint64_t)target->bit_offset + target->bit_size + 7) / 8;
            if (length > 8 || !read_memory(&e, target->address, &old, (size_t)length))
                return length > 8 ? fail(&e, "a bit field too wide to write") : 0;
            number = (old & ~(mask << target->bit_offset)) |
                     ((number & mask) << target->bit_offset);
        }
        memcpy(bytes, &number, sizeof number);
    }
    if (!memory_write(context->dbg, target->address, bytes, (size_t)length))
        return fail(&e, "cannot write memory at 0x%llx",
                    (unsigned long long)target->address);
    return 1;
}
