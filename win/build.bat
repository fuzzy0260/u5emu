@echo off
rem Build win\u5emu\u5emu.exe. Needs Visual Studio (C++) and Python with Pillow. Set PYTHON to use another python.exe.
setlocal
if "%PYTHON%"=="" set PYTHON=python
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul || exit /b 1
cd /d "%~dp0"
"%PYTHON%" gen.py || exit /b 1
if not exist u5emu mkdir u5emu
rc /nologo /fo build\app.res build\app.rc || exit /b 1
cd build
set C=..\..\core
cl /nologo /c /MP4 /O2 /W3 /MT %C%\u5cpu.c %C%\u5mach.c %C%\u5dev.c %C%\u5track.c %C%\u5folder.c %C%\u5plat.c %C%\u5session.c || exit /b 1
cl /nologo /c /O2 /W3 /MT /EHsc /std:c++17 /utf-8 /D_CRT_SECURE_NO_WARNINGS /DUNICODE /I. /I.. /I%C% ..\main.cpp ..\player.cpp || exit /b 1
link /nologo /subsystem:windows /manifest:no /implib:u5.lib /out:u5emu.exe *.obj app.res user32.lib gdi32.lib gdiplus.lib winmm.lib ole32.lib shell32.lib shlwapi.lib || exit /b 1
cd ..
copy /y build\u5emu.exe u5emu\u5emu.exe >nul || echo win\u5emu\u5emu.exe is running and was not replaced; the new one is win\build\u5emu.exe
if exist u5emu\firmware\sec2_play.bin goto done
if not exist ..\data\u5firmware.zip goto done
if not exist u5emu\firmware mkdir u5emu\firmware
"%SystemRoot%\System32\tar.exe" -xf ..\data\u5firmware.zip -C u5emu\firmware || exit /b 1
:done
echo build ok
