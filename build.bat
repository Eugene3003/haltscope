@echo off
rem Builds haltscope.exe with MSYS2 (UCRT64): gcc, g++, windres and Capstone.
rem Capstone is needed once:  pacman -S mingw-w64-ucrt-x86_64-capstone
cd /d "%~dp0"
g++ -std=c++17 -O2 -Wall -Wextra -c src\gui.cpp -o gui.o
if errorlevel 1 exit /b 1
windres -I src src\haltscope.rc -o resource.o
if errorlevel 1 exit /b 1
gcc -std=c11 -O2 -Wall -Wextra -static -o haltscope.exe src\*.c gui.o resource.o -lcapstone -ldbghelp -lcomctl32 -lcomdlg32 -lgdi32 -lstdc++
if errorlevel 1 exit /b 1
del gui.o resource.o
echo built haltscope.exe
