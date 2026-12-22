@echo off
rem Build the portable core as a DLL (for the Python test harness) into core\build\
setlocal
set VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat
call "%VCVARS%" x64 >nul 2>nul || exit /b 1
cd /d "%~dp0"
if not exist build mkdir build
cl /nologo /O2 /W3 /LD /Fobuild\ /Fe:build\u5core.dll u5cpu.c u5mach.c u5dev.c u5track.c u5folder.c || exit /b 1
echo build ok
