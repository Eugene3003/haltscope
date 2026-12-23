/* Command line handling. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

int main(int argc, char **argv)
{
    int stop_at_start = 1;
    int first = 1;

    /* keep our lines in order with the lines the debugged program prints */
    setvbuf(stdout, NULL, _IONBF, 0);

    if (argc == 3 && strcmp(argv[1], "-p") == 0) {
        char *end;
        unsigned long process_id = strtoul(argv[2], &end, 10);
        if (end != argv[2] && !*end && process_id)
            return debugger_attach(process_id);
    }
    if (first < argc && strcmp(argv[first], "-r") == 0) {
        stop_at_start = 0;
        first++;
    }
    if (first >= argc || argv[first][0] == '-') {
        fprintf(stderr,
                "usage: haltscope [-r] program.exe [arguments...]\n"
                "       haltscope -p <process id>\n"
                "  -r   run straight away and stop only on a crash\n"
                "  -p   attach to a program that is already running\n");
        return 1;
    }

    char *command_line = build_command_line(argc - first, argv + first);
    if (!command_line)
        return 1;

    char full_path[MAX_PATH];
    const char *program = local_program(argv[first], full_path, sizeof full_path);

    int result = debugger_run(program, command_line, stop_at_start);
    free(command_line);
    return result;
}
