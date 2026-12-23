/*
 * Variables of the debugged program: finding them (vars.c), and expressions
 * made of them, with their values printed or changed (expr.c).
 */
#ifndef HALTSCOPE_VARS_H
#define HALTSCOPE_VARS_H

#include "dwarf.h"

#define MAX_VARIABLES 256       /* in one function */

/* Where variables are looked for: a thread's function, or one of its callers. */
typedef struct {
    Debugger *dbg;
    DWORD thread;
    int level;                  /* 0: where the thread is */
    Registers registers;        /* as they were in that level */
    Module *module;             /* NULL: no debug information there */
    Die function;
    uint64_t pc;                /* link time address: chooses the inner blocks */
    DWORD64 address;            /* the same, as loaded */
} Context;

/* The level asked for, or with -1 the nearest one with debug information. */
int context_open(Debugger *dbg, DWORD thread, int level, Context *context);

/* Types that expressions make up, next to those of the debug information. */
enum {
    MADE_NONE, MADE_INT, MADE_UINT, MADE_INT32, MADE_REAL, MADE_CHAR, MADE_TEXT,
    MADE_FUNCTION, MADE_REGISTER, MADE_UINT32
};

typedef struct {
    Module *module;
    uint64_t die;               /* 0 and not made up: void */
    int made_up;                /* MADE_..., or 0 */
    int pointers;               /* how many "address of" are on top */
    int dimension;              /* how many indexes of an array are used up */
} Type;

typedef struct {
    Type type;
    int in_memory;              /* it lives at "address", else "bits" has it */
    DWORD64 address;
    DWORD64 bits;
    double real;                /* MADE_REAL */
    unsigned bit_offset, bit_size;      /* bit fields; bit_size 0: whole bytes */
    const char *text;           /* MADE_TEXT: a string in the expression */
} Value;

typedef struct {
    Die die;                    /* with name and type filled in */
    int is_argument;
    int depth;                  /* how deep in nested blocks */
} Variable;

/* The arguments and local variables visible in the context. */
int variables_list(Context *context, Variable *list, int max);

/* Where a variable's value is. 0: it cannot be told, and why says so. */
int variable_value(Context *context, Module *module, const Die *die, Value *value,
                   const char **why);

/* 1: found. 0: there is none. -1: there is one, but why says it cannot be had. */
int variable_find_local(Context *context, const char *name, Value *value,
                        const char **why);
int variable_find_global(Context *context, const char *name, Value *value,
                         const char **why);
int enumerator_find(Context *context, const char *name, Value *value);

/* expr.c */
typedef struct Expr Expr;

Expr *expr_parse(const char *text, char *error, size_t size);
void expr_free(Expr *expr);
int expr_evaluate(Context *context, const Expr *expr, Value *value,
                  char *error, size_t size);
int expr_true(Context *context, const Expr *expr, int *truth, char *error, size_t size);
int value_number(Context *context, const Value *value, uint64_t *number,
                 char *error, size_t size);
void value_format(Context *context, const Value *value, char *text, size_t size);
uint64_t value_size(Context *context, const Value *value);    /* in bytes */
void type_format(const Type *type, char *text, size_t size);
int value_write(Context *context, const Value *target, const Value *source,
                char *error, size_t size);

/* watch.c: "watch total" or "watch 0x1234 4". The new number, or -1. */
int watch_add(Context *context, const char *text, Breakpoint *slot);   /* NULL: any */

#endif
