#include <stdio.h>

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: haltscope <program.exe>\n");
        return 1;
    }

    printf("haltscope: debugging %s is not implemented yet\n", argv[1]);
    return 0;
}
