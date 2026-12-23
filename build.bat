@echo off
rem Builds haltscope.exe with gcc from MSYS2 (UCRT64).
rem Capstone is needed once:  pacman -S mingw-w64-ucrt-x86_64-capstone
cd /d "%~dp0"
gcc -std=c11 -O2 -Wall -Wextra -static -o haltscope.exe src\*.c -lcapstone -ldbghelp
if errorlevel 1 exit /b 1
echo built haltscope.exe
