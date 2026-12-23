/* Showing lines of the source files the program was built from. */
#include <stdio.h>
#include <string.h>

#include "haltscope.h"

const char *source_name(const char *path)
{
    const char *name = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\')
            name = p + 1;
    return name;
}

static char program_folder[1024];

void source_set_program(const char *path)
{
    size_t length = (size_t)(source_name(path) - path);
    if (length > 0 && length < sizeof program_folder) {
        memcpy(program_folder, path, length - 1);   /* without the last slash */
        program_folder[length - 1] = '\0';
    }
}

/*
 * Where the debug info says; failing that, near the program. Older debug info
 * gives relative paths, and a project may have been moved since it was built.
 */
static FILE *open_source(const char *path)
{
    FILE *file = fopen(path, "r");
    char folder[1024], candidate[2048];

    snprintf(folder, sizeof folder, "%s", program_folder);
    for (int level = 0; !file && *folder && level < 3; level++) {
        snprintf(candidate, sizeof candidate, "%s/%s", folder, path);
        file = fopen(candidate, "r");
        if (!file) {
            snprintf(candidate, sizeof candidate, "%s/%s", folder, source_name(path));
            file = fopen(candidate, "r");
        }
        char *slash = folder + (source_name(folder) - folder);
        if (slash == folder)
            break;
        slash[-1] = '\0';                           /* up one folder */
    }
    return file;
}

/* The next line of a file without its end; the rest of a huge line is dropped. */
static int next_line(FILE *file, char *text, size_t size)
{
    if (!fgets(text, (int)size, file))
        return 0;
    size_t length = strcspn(text, "\r\n");
    if (!text[length]) {
        int c;
        while ((c = fgetc(file)) != EOF && c != '\n')
            ;
    }
    text[length] = '\0';
    return 1;
}

/* Asked for every stepped instruction, so the last answer is remembered. */
int source_exists(const char *path)
{
    static const char *last_path;
    static int last_answer;

    if (path != last_path) {
        FILE *file = open_source(path);
        last_answer = file != NULL;
        if (file)
            fclose(file);
        last_path = path;
    }
    return last_answer;
}

int source_read_line(const char *path, int number, char *text, size_t size)
{
    FILE *file = open_source(path);
    int found = 0;

    if (!file)
        return 0;
    for (int i = 1; next_line(file, text, size); i++) {
        if (i == number) {
            found = 1;
            break;
        }
    }
    fclose(file);
    return found;
}

/* Lines first to last, with "->" at the current one. */
int source_list(const char *path, int first, int last, int current)
{
    char text[512];
    FILE *file = open_source(path);

    if (!file)
        return 0;
    if (first < 1)
        first = 1;
    for (int i = 1; i <= last && next_line(file, text, sizeof text); i++)
        if (i >= first)
            printf("%s %4d  %s\n", i == current ? "->" : "  ", i, text);
    fclose(file);
    return 1;
}
