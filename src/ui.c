/*
 * Where messages go and where commands come from: the console, unless the
 * window has put itself in its place.
 */
#include <io.h>
#include <stdarg.h>
#include <stdio.h>

#include "haltscope.h"

static const Frontend *frontend;

void ui_use(const Frontend *other)
{
    frontend = other;
}

static void deliver(FILE *stream, const char *format, va_list arguments)
{
    if (frontend) {
        char text[4096];
        vsnprintf(text, sizeof text, format, arguments);
        frontend->write(text);
    } else {
        vfprintf(stream, format, arguments);
    }
}

void say(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    deliver(stdout, format, arguments);
    va_end(arguments);
}

void say_error(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    deliver(stderr, format, arguments);
    va_end(arguments);
}

/* The encoding of what is typed. */
unsigned ui_code_page(void)
{
    DWORD mode;

    if (frontend)
        return CP_ACP;                      /* the window's text boxes */
    if (GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode))
        return GetConsoleCP();
    return CP_UTF8;                         /* piped in */
}

/* The next command, or 0 if there will be none. */
int ui_read_command(Debugger *dbg, char *line, size_t size)
{
    if (frontend)
        return frontend->read(dbg, line, size);

    for (;;) {
        printf("(hs) ");
        if (fgets(line, (int)size, stdin)) {
            if (!_isatty(_fileno(stdin)))
                printf("%s", line);         /* so that piped sessions read well */
            return 1;
        }
        /* Ctrl+C interrupts the reading; its handler needs a moment */
        Sleep(50);
        printf("\n");
        if (!pause_key_pressed())
            return 0;                       /* the input has ended */
        clearerr(stdin);
    }
}

/* The program is about to run again. */
void ui_resumed(void)
{
    if (frontend)
        frontend->resumed();
}
