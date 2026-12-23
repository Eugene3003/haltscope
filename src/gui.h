/*
 * Between the debugger (C) and its window (C++). The debugger runs on a thread
 * of its own; the window shows what it is sent and sends commands back.
 */
#ifndef HALTSCOPE_GUI_H
#define HALTSCOPE_GUI_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What to debug: a program to start, or the id of one that runs already. */
typedef struct {
    const char *program;        /* NULL: let Windows search for it */
    char *command_line;         /* NULL: the window asks for a program */
    unsigned long process_id;   /* not 0: attach to it instead */
    int stop_at_start;
} Request;

/* ---- what the window shows while the program is stopped ---------------- */

#define ROW_CELLS 5
#define CELL_SIZE 160
#define PATH_SIZE 520

enum { ROW_CURRENT = 1, ROW_BREAKPOINT = 2, ROW_CHANGED = 4 };

typedef struct {
    char cells[ROW_CELLS][CELL_SIZE];
    char path[PATH_SIZE];       /* the source file of this row, or empty */
    int line;                   /* and the line in it */
    unsigned long long address;
    int number;                 /* of a thread or breakpoint; 1: a variable "set" can change */
    int flags;
} Row;

typedef struct {
    Row *rows;
    int count, capacity;
} Table;

typedef struct {
    Table code;                 /* address, function, instruction */
    Table registers;            /* name, value */
    Table stack;                /* #, function, source, address */
    Table threads;              /* number, id, function, source */
    Table breakpoints;          /* number, where, condition, source, address */
    Table variables;            /* name, value, type */
    Table memory;               /* address, bytes, text */
    char source_path[PATH_SIZE];/* the file to show; empty if none is known */
    int source_line;            /* where the program is in it; 0: not in it */
    int source_focus;           /* the line to scroll to */
    char status[PATH_SIZE];     /* one line about where the program is */
} View;

/* view.c: the debugger's side, on its thread */
int gui_session(const Request *request);    /* runs one session to its end */
void view_free(View *view);
void gui_pause(void);                       /* safe from the window's thread */

/* gui.cpp: the window's side */
int window_main(const Request *request);    /* returns when it is closed */
void window_show(View *view);               /* stopped; takes over the view */
int window_next_command(char *line, size_t size);    /* 0: no more */
void window_output(const char *text);
void window_running(void);

#ifdef __cplusplus
}
#endif
#endif
