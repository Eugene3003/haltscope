/* Command line handling. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gui.h"
#include "haltscope.h"

/* Quote one argument the way Windows programs expect to read it back. */
static void append_argument(char *line, size_t *length, const char *argument)
{
    int quote = *argument == '\0' || strpbrk(argument, " \t\"") != NULL;
    size_t backslashes = 0;

    if (quote)
        line[(*length)++] = '"';

    for (const char *p = argument; *p; p++) {
        if (*p == '"') {
            /* backslashes before a quote are doubled, then the quote escaped */
            for (size_t i = 0; i < backslashes + 1; i++)
                line[(*length)++] = '\\';
        }
        backslashes = *p == '\\' ? backslashes + 1 : 0;
        line[(*length)++] = *p;
    }

    if (quote) {
        /* so that trailing backslashes do not escape the closing quote */
        for (size_t i = 0; i < backslashes; i++)
            line[(*length)++] = '\\';
        line[(*length)++] = '"';
    }
}

static char *build_command_line(int count, char **arguments)
{
    size_t size = 1;
    for (int i = 0; i < count; i++)
        size += 2 * strlen(arguments[i]) + 3;

    char *line = malloc(size);
    if (!line)
        return NULL;

    size_t length = 0;
    for (int i = 0; i < count; i++) {
        if (i > 0)
            line[length++] = ' ';
        append_argument(line, &length, arguments[i]);
    }
    line[length] = '\0';
    return line;
}

/*
 * A program in the current folder comes first. Windows can be set not to look
 * there on its own. NULL means: let Windows search the PATH.
 */
static const char *local_program(const char *name, char *full, DWORD size)
{
    char candidate[MAX_PATH];

    for (int i = 0; i < 2; i++) {
        snprintf(candidate, sizeof candidate, "%s%s", name, i ? ".exe" : "");
        DWORD attributes = GetFileAttributesA(candidate);
        if (attributes != INVALID_FILE_ATTRIBUTES &&
            !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            DWORD length = GetFullPathNameA(candidate, size, full, NULL);
            return length && length < size ? full : NULL;
        }
    }
    return NULL;
}

static int usage(void)
{
    fprintf(stderr,
            "usage: haltscope [-g] [-r] program.exe [arguments...]\n"
            "       haltscope [-g] -p <process id>\n"
            "  -g   show a window instead of the (hs) prompt\n"
            "  -r   run straight away and stop only on a crash\n"
            "  -p   attach to a program that is already running\n"
            "\"haltscope -g\" on its own asks which program to debug.\n");
    return 1;
}

int main(int argc, char **argv)
{
    Request request = { .stop_at_start = 1 };
    int window = 0, first = 1;

    /* keep our lines in order with the lines the debugged program prints */
    setvbuf(stdout, NULL, _IONBF, 0);

    for (; first < argc && argv[first][0] == '-'; first++) {
        if (strcmp(argv[first], "-g") == 0) {
            window = 1;
        } else if (strcmp(argv[first], "-r") == 0) {
            request.stop_at_start = 0;
        } else if (strcmp(argv[first], "-p") == 0 && first + 1 < argc) {
            const char *text = argv[++first];
            char *end;
            request.process_id = strtoul(text, &end, 10);
            if (end == text || *end || !request.process_id)
                return usage();
        } else {
            return usage();
        }
    }
    /* a program or a process; only the window can ask for one later */
    if (request.process_id ? first < argc : first >= argc && !window)
        return usage();

    char full_path[MAX_PATH];
    if (first < argc) {
        request.command_line = build_command_line(argc - first, argv + first);
        if (!request.command_line)
            return 1;
        request.program = local_program(argv[first], full_path, sizeof full_path);
    }

    int result;
    if (window)
        result = window_main(&request);
    else if (request.process_id)
        result = debugger_attach(request.process_id);
    else
        result = debugger_run(request.program, request.command_line, request.stop_at_start);
    free(request.command_line);
    return result;
}
