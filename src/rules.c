/*
 * Breakpoints with a mind of their own: "b square if x == 3" stops only when
 * that is true, and "log square x" prints x and lets the program run on.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vars.h"

#define MAX_LOGGED 8            /* values one log point prints */

struct HitRule {
    int is_log;
    char *trace;                /* "trace": the function's name */
    int at_entry;               /* ...whose breakpoint is on its first instruction */
    const TraceSignature *signature;    /* ...and which Windows documents */
    char *condition_text;
    Expr *condition;            /* NULL: always */
    int count;
    char *names[MAX_LOGGED];    /* what was typed, to label the values */
    Expr *values[MAX_LOGGED];
};

/*
 * Walks the text, stepping over quotes and brackets, to the first place where
 * "found" says yes. NULL if there is none.
 */
static char *find_outside(char *text, int (*found)(const char *text, const char *at))
{
    char quote = 0;
    int depth = 0;

    for (char *at = text; *at; at++) {
        if (quote) {
            if (*at == '\\' && at[1])
                at++;
            else if (*at == quote)
                quote = 0;
        } else if (*at == '"' || *at == '\'') {
            quote = *at;
        } else if (*at == '(' || *at == '[') {
            depth++;
        } else if (*at == ')' || *at == ']') {
            depth--;
        } else if (!depth && found(text, at)) {
            return at;
        }
    }
    return NULL;
}

static int is_if(const char *text, const char *at)
{
    return at[0] == 'i' && at[1] == 'f' && (at == text || isspace((unsigned char)at[-1])) &&
           (!at[2] || isspace((unsigned char)at[2]) || at[2] == '(');
}

static int is_comma(const char *text, const char *at)
{
    (void)text;
    return *at == ',';
}

/* The text without the spaces around it. Changes what is given. */
static char *trimmed(char *text)
{
    while (isspace((unsigned char)*text))
        text++;
    for (size_t n = strlen(text); n && isspace((unsigned char)text[n - 1]); n--)
        text[n - 1] = '\0';
    return text;
}

void rule_free(HitRule *rule)
{
    if (!rule)
        return;
    for (int i = 0; i < rule->count; i++) {
        free(rule->names[i]);
        expr_free(rule->values[i]);
    }
    free(rule->trace);
    free(rule->condition_text);
    expr_free(rule->condition);
    free(rule);
}

/* One more thing to print. */
static int add_value(HitRule *rule, const char *text, char *error, size_t size)
{
    if (rule->count == MAX_LOGGED) {
        snprintf(error, size, "a log point prints %d values at most", MAX_LOGGED);
        return 0;
    }
    Expr *expr = expr_parse(text, error, size);
    if (!expr)
        return 0;
    rule->values[rule->count] = expr;
    rule->names[rule->count] = strdup(text);
    if (!rule->names[rule->count]) {
        expr_free(expr);
        snprintf(error, size, "out of memory");
        return 0;
    }
    rule->count++;
    return 1;
}

static int parse(HitRule *rule, char *text, char *error, size_t size)
{
    char *condition = find_outside(text, is_if);

    if (condition) {
        char *expression = trimmed(condition + 2);
        *condition = '\0';
        if (!*expression) {
            snprintf(error, size, "if what?");
            return 0;
        }
        rule->condition_text = strdup(expression);
        rule->condition = expr_parse(expression, error, size);
        if (!rule->condition || !rule->condition_text)
            return 0;
    }
    char *list = trimmed(text);
    if (*list && !rule->is_log) {
        snprintf(error, size, "after the place comes \"if\", not: %s", list);
        return 0;
    }
    while (*list) {
        char *comma = find_outside(list, is_comma);
        if (comma)
            *comma = '\0';
        if (!add_value(rule, trimmed(list), error, size))
            return 0;
        if (!comma)
            break;
        list = trimmed(comma + 1);
        if (!*list) {
            snprintf(error, size, "something is missing after the comma");
            return 0;
        }
    }
    return 1;
}

/*
 * What follows the place in "b <place> if <condition>" or in
 * "log <place> <values> if <condition>". A plain breakpoint has no rule.
 */
int rule_parse(const char *text, int is_log, HitRule **out, char *error, size_t size)
{
    char copy[512];

    *out = NULL;
    snprintf(copy, sizeof copy, "%s", text);
    if (!is_log && !*trimmed(copy))
        return 1;

    HitRule *rule = calloc(1, sizeof *rule);
    if (!rule) {
        snprintf(error, size, "out of memory");
        return 0;
    }
    rule->is_log = is_log;
    if (!parse(rule, copy, error, size)) {
        rule_free(rule);
        return 0;
    }
    *out = rule;
    return 1;
}

/* Turns a rule, or none, into that of a trace. 0: out of memory, and it is freed. */
int rule_set_trace(HitRule **rule, const char *name, int at_entry,
                   const TraceSignature *signature)
{
    if (!*rule)
        *rule = calloc(1, sizeof **rule);
    if (*rule)
        (*rule)->trace = strdup(name);
    if (!*rule || !(*rule)->trace) {
        rule_free(*rule);
        *rule = NULL;
        return 0;
    }
    (*rule)->at_entry = at_entry;
    (*rule)->signature = signature;
    return 1;
}

const char *rule_kind(const HitRule *rule)
{
    if (rule && rule->trace)
        return "trace";
    return rule && rule->is_log ? "log point" : "breakpoint";
}

/* For the list of breakpoints: "log x, y if x > 1". */
void rule_describe(const HitRule *rule, char *text, size_t size)
{
    size_t used = 0;

    text[0] = '\0';
    if (!rule)
        return;
    if (rule->is_log || rule->trace)
        used += (size_t)snprintf(text, size, rule->trace ? "trace" : "log");
    for (int i = 0; i < rule->count && used < size; i++)
        used += (size_t)snprintf(text + used, size - used, "%s %s", i ? "," : "",
                                 rule->names[i]);
    if (rule->condition && used < size)
        snprintf(text + used, size - used, "%sif %s", used ? " " : "", rule->condition_text);
}

/* The line a log point prints. */
static void print_log(Context *context, int number, const HitRule *rule)
{
    const Thread *thread = find_thread(context->dbg, context->thread);
    char line[2048];
    size_t used = 0;

    used += (size_t)snprintf(line, sizeof line, "log %d", number);
    if (thread && thread->number != 1)
        used += (size_t)snprintf(line + used, sizeof line - used, " in thread %d",
                                 thread->number);
    used += (size_t)snprintf(line + used, sizeof line - used, ":");

    for (int i = 0; i < rule->count && used < sizeof line; i++) {
        char shown[1024], error[256];
        Value value;
        const char *separator = i ? "," : "";

        if (!expr_evaluate(context, rule->values[i], &value, error, sizeof error))
            used += (size_t)snprintf(line + used, sizeof line - used, "%s %s: %s",
                                     separator, rule->names[i], error);
        else if (value.type.made_up == MADE_TEXT)       /* a message of your own */
            used += (size_t)snprintf(line + used, sizeof line - used, "%s %s", separator,
                                     value.text);
        else {
            value_format(context, &value, shown, sizeof shown);
            used += (size_t)snprintf(line + used, sizeof line - used, "%s %s = %s",
                                     separator, rule->names[i], shown);
        }
    }
    if (!rule->count && used < sizeof line) {       /* just say where */
        char where[512];
        SourceLine source;
        DWORD64 address = context->registers.ip;

        symbols_describe(context->dbg->process, address, where, sizeof where);
        used += (size_t)snprintf(line + used, sizeof line - used, " %s", where);
        if (lines_at(context->dbg->process, address, &source) && used < sizeof line)
            snprintf(line + used, sizeof line - used, " at %s:%d", source_name(source.file),
                     source.line);
    }
    say("%s\n", line);
}

/*
 * A thread reached a breakpoint that has a rule. 1: stop there. 0: go on, after
 * printing what a log point prints.
 */
int rule_check(Debugger *dbg, DWORD thread_id, int number, const HitRule *rule)
{
    Context context;
    char error[256];
    int truth = 1;

    if (!context_open(dbg, thread_id, 0, &context))
        return 1;
    if (rule->condition &&
        !expr_true(&context, rule->condition, &truth, error, sizeof error)) {
        say("%s %d: cannot test \"%s\": %s\n", rule_kind(rule), number,
            rule->condition_text, error);
        return 1;
    }
    if (!truth)
        return 0;
    if (rule->trace) {
        trace_print(dbg, thread_id, number, rule->trace, rule->at_entry, rule->signature);
        return 0;
    }
    if (!rule->is_log)
        return 1;
    print_log(&context, number, rule);
    return 0;
}
