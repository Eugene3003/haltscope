# haltscope

A small debugger for Windows programs, written in C, with an optional window written in C++. It runs on 64-bit Windows and debugs both 64-bit and 32-bit programs.

Run a program under haltscope to see why it crashed, or stop it at a function and look inside.

## What it does

- **Crash report:** what went wrong, where, the registers and the call stack
- **Breakpoints:** by function name, source line or address, with conditions, or ones that only print values and run on
- **Call tracing:** every call to a Windows function or one of your own, with its arguments
- **Watchpoints:** stop when a variable or a piece of memory gets another value
- **Stepping:** by source line or by instruction, into or over calls, and out of a function
- **Inspection:** registers, memory, call stack and threads whenever the program is stopped
- **Variables:** arguments and local variables by name, and expressions such as `list->next->value`, in programs built with `gcc -g -O0`
- **Searching:** for text or bytes anywhere in the program's memory
- **Changing things:** set variables and registers, or write into memory
- **DLLs:** what is loaded, and what each module imports and exports
- **Pause, attach, detach:** Ctrl+C pauses a running program; attach to one that is already running, or let one go
- **Disassembly:** the instruction at every stop, with function names and strings labelled
- **Source lines:** for programs built with `gcc -g` (or with a PDB file), stops show the file, line and code, and breakpoints can be set by line
- **A window, if you like:** source, assembly, registers, call stack, variables, threads, breakpoints and memory side by side
- Shows the program's `OutputDebugString` messages

## Build

You need gcc and Capstone from [MSYS2](https://www.msys2.org/) (UCRT64), with `C:\msys64\ucrt64\bin` on your `PATH`:

    pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-capstone

Then run `build.bat`. The result is a single `haltscope.exe`.

## Use

    haltscope program.exe [arguments]       pause before the program starts
    haltscope -r program.exe [arguments]    run at once, stop only if it crashes
    haltscope -p <process id>               attach to a program that is already running
    haltscope -g program.exe [arguments]    the same, in a window
    haltscope -g                            a window that asks which program

`-g` goes together with `-r` and `-p` too.

Commands at the `(hs)` prompt:

| Command | What it does |
|---|---|
| `b <where>` | set a breakpoint |
| `b <where> if <condition>` | stop only when the condition is true |
| `log <where> [values] [if <condition>]` | print the values and run on, without stopping |
| `trace <function> [if <condition>]` | print each call and its arguments, without stopping |
| `p <expression>` | show a variable or an expression |
| `locals [frame]` | show the arguments and local variables, here or in a caller |
| `bl` | list breakpoints |
| `watch <what>` | stop when a variable, or an address, gets another value |
| `d <number>` | delete a breakpoint or a watchpoint |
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
| `lm [dll] [name]` | list the loaded DLLs, or show the imports and exports of one |
| `w <where> <bytes>` | write hex bytes into memory, for example `w $rsp 41 42` |
| `find <text or bytes> [in <dll>]` | search the program's memory |
| `set <name> <value>` | change a variable or a register, for example `set count 10` |
| `restart` | start the program again, keeping breakpoints |
| `detach` | let the program run on without haltscope |
| `q` | end the program and quit (an attached one is let go instead) |
| `h` | show help |

`<where>` can be a function name (`main`, `kernel32!Sleep`), a name with an offset (`main+0x10`), a source line (`main.c:12`), a `0x` address or a register (`$rsp`, or `$esp` in a 32-bit program).

`b main` stops after the function's first few instructions, which set up its stack frame, so that its arguments can be read. `b main+0` stops at the very first one.

Where there is no line information, `s` and `n` step one instruction.

## Variables

`p` takes C expressions: names, numbers, `.` `->` `[ ]`, `*` `&`, arithmetic, comparisons, `&&` `||`, strings and `$` registers.

    (hs) p list->next->value
    list->next->value = 2
    (hs) p grid
    grid = {{1, 2, 3}, {4, 5, 6}}
    (hs) p name == "haltscope"
    name == "haltscope" = 1
    (hs) set p.x = 100
    p.x = 100

It looks in the current function first, then at globals. `set` changes a variable, a member or one element of an array; `$rax` always means the register.

## Conditions and log points

    (hs) b parse if count > 100
    (hs) log add_all i, sum if i > 2
    (hs) c
    log 2: i = 3, sum = 12
    log 2: i = 4, sum = 20

A condition is any expression `p` takes. A log point prints its values each time the program passes, and lets it run on; text in quotes is printed as it is, and without values it says where it is.

## Tracing calls

    (hs) trace CreateFileW
    trace 1 at 0x00007ffd9745fbd0 CreateFileW+0x0 [KernelBase], trace
    (hs) c
    trace 1: CreateFileW(name = L"data.txt", access = 0x80000000, share = 0x1, security = 0x0, disposition = 3, flags = 0x80, template = 0x0)  from main+0x4a [program]

About fifty Windows functions are known by their arguments: files, memory, processes, threads, DLL loading, the registry and sockets among them, such as `ReadFile`, `VirtualProtect`, `CreateProcessW`, `GetProcAddress` and `connect`. A function of your own built with `gcc -g` shows its arguments by name; for any other, the first four places arguments are passed in are shown. A trace for a DLL that is not loaded yet waits for it, and `bl` and `d` treat traces like breakpoints. It shows each call as it is made, not what it returns, and cuts long strings and buffers short (marked `...`).

## C++ names

Functions are shown as they are written in the source, `geo::Square::area() const`, and can be typed in full or in part: `b area` puts a breakpoint on every function called `area`, `b Square::area` only on that one. Very long template names are shortened to `std::vector<...>::size`.

## Starting again

`restart` ends the program and starts it once more with the same arguments. Breakpoints, log points and watches on globals are set again, with names and source lines looked up anew; a watch on a local variable is dropped. A breakpoint in a DLL waits until that DLL is loaded, both after a restart and when the program unloads it. It works while the program is still there, at a breakpoint or a crash for example; once the program has exited, the session is over.

## Watchpoints

    (hs) watch total
    watchpoint 1: total (4 bytes at 0x7ff7297f7020) = 0
    (hs) c
    watchpoint 1: total changed from 0 to 5

`watch` takes a variable (`total`, `p->next`, `grid[1][2]`), or an address and a size (`watch 0x7ff7297f7020 8`). The CPU does the watching, so the program keeps its speed, and there are limits: four at a time, each 1, 2, 4 or 8 bytes (not 8 in a 32-bit program). A watchpoint on a local variable ends when its function returns. Changes that Windows makes for the program, such as `ReadFile` filling a buffer, are not noticed.

## DLLs

    (hs) lm
    (hs) lm program
    (hs) lm kernel32 sleep

`lm` lists the program and its DLLs with where they are loaded. With a name, it shows that module's imports (each function, the address the loader put there and what is at it) and exports (with their numbers, and where forwarded ones lead). A second word shows only names that contain it. All of it is read from the program's memory, so it shows what the program really has at that moment.

## Searching memory

    (hs) find "password"
    (hs) find 55 48 89 e5 in program
    (hs) find 4d 5a ?? 00

Text is looked for both as UTF-8 and as the two-byte characters Windows uses (shown with an `L`), with capitals as typed. Bytes are pairs of hex digits, and `??` stands for any byte. Each match says where it is: a module and how far into it, a thread's stack, or other memory. The first 64 are shown; `in <dll>` searches one module only.

## The window

| Key | What it does |
|---|---|
| F5 | continue |
| F6 | pause |
| F10, F11 | step over, step into |
| Shift+F11 | run until the current function returns |
| F8, F7 | step one instruction, over or into calls |
| F9 | set or remove a breakpoint on the selected line or instruction |
| Shift+F5 | stop (an attached program is let go instead) |
| Ctrl+Shift+F5 | start the program again, keeping breakpoints |

Double-click a source line or an instruction to set or remove a breakpoint, a register or a variable to change it, a thread to look at it, a breakpoint to see its source, and a stack frame to see its source and variables. Variables that changed since the program last ran are shown in red, and the Breakpoints tab lists watchpoints, log points and traces too. The box at the bottom takes every command of the `(hs)` prompt, and what the program prints goes to the console haltscope was started from.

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

- Function names need gcc's symbol table (not removed with `-s`), a PDB file or DLL exports
- Variables need gcc's debug information (`-g`); in optimized code many cannot be read, and PDB files are not used for them
- Does not follow child processes
- The window debugs one program each time it is opened

## License

[MIT](LICENSE)
