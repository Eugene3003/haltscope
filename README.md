# haltscope

A small debugger for 64-bit Windows programs, written in C.

Run a program under haltscope to see why it crashed, or stop it at a function and look inside.

## What it does

- **Crash report:** what went wrong, where, the registers and the call stack
- **Breakpoints:** by function name or address
- **Stepping:** by source line or by instruction, into or over calls, and out of a function
- **Inspection:** registers, memory, call stack and threads whenever the program is stopped
- **Changing things:** write into memory and set registers
- **Disassembly:** the instruction at every stop, with function names and strings labelled
- **Source lines:** for programs built with `gcc -g` (or with a PDB file), stops show the file, line and code, and breakpoints can be set by line
- Shows the program's `OutputDebugString` messages

## Build

You need gcc and Capstone from [MSYS2](https://www.msys2.org/) (UCRT64), with `C:\msys64\ucrt64\bin` on your `PATH`:

    pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-capstone

Then run `build.bat`. The result is a single `haltscope.exe`.

## Use

    haltscope program.exe [arguments]       pause before the program starts
    haltscope -r program.exe [arguments]    run at once, stop only if it crashes

Commands at the `(hs)` prompt:

| Command | What it does |
|---|---|
| `b <where>` | set a breakpoint |
| `bl` | list breakpoints |
| `d <number>` | delete a breakpoint |
| `c` | continue |
| `s`, `n` | step one source line, into calls (`s`) or over them (`n`) |
| `si`, `ni` | step one instruction, into or over calls |
| `finish` | run until the current function returns |
| `r` | show registers |
| `x <where> [bytes]` | show memory, for example `x $rsp 32` |
| `u [where] [count]` | disassemble, from the current instruction if omitted |
| `l [where]` | list source lines around here or around `<where>` |
| `bt` | show the call stack |
| `t [number]` | list the threads, or look at another one |
| `w <where> <bytes>` | write hex bytes into memory, for example `w $rsp 41 42` |
| `set <register> <value>` | change a register, for example `set rcx 10` |
| `q` | end the program and quit |
| `h` | show help |

`<where>` can be a function name (`main`, `kernel32!Sleep`), a name with an offset (`main+0x10`), a source line (`main.c:12`), a `0x` address or a register (`$rsp`).

Where there is no line information, `s` and `n` step one instruction.

## Example

A program that writes through a NULL pointer:

    > haltscope -r crash.exe
    ...
    *** crash: access violation (0xC0000005), writing address 0x0
        at 0x00007ff7c77314dc crash_here+0xc [crash]

    (registers)

    call stack:
      #0 0x00007ff7c77314dc crash_here+0xc [crash]
      #1 0x00007ff7c7731521 main+0x3c [crash]
      ...

## Limits

- 64-bit programs only
- Function names need gcc's symbol table (not removed with `-s`), a PDB file or DLL exports
- C++ names from g++ are shown mangled
- Cannot attach to a running program, follow child processes or pause a running program (Ctrl+C ends both haltscope and the program)

## License

[MIT](LICENSE)
