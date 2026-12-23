# haltscope

A small, readable debugger for Windows, written in C.

**Status:** just started. It does not debug anything yet.

## Roadmap

1. Start a program and print its debug events
2. Report crashes with the address and registers
3. Breakpoints (`int3`)
4. Single-stepping
5. Read and display memory
6. Disassembly
7. Symbol names
8. Graphical interface (C++)

## Build

Needs gcc (MSYS2) on Windows.

    gcc -Wall -Wextra -o haltscope.exe src/main.c
    ./haltscope.exe program.exe
