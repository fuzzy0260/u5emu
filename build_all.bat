@echo off
rem Build the Windows program and the Android app with the version in the file VERSION. Results: dist\
setlocal
cd /d "%~dp0"
set /p V=<VERSION
if "%JAVA_HOME%"=="" set JAVA_HOME=E:\Android\jdk-21.0.13.1+2
if "%ANDROID_HOME%"=="" set ANDROID_HOME=E:\Android\Sdk
if not exist dist mkdir dist
call win\build.bat || goto bad
copy /y win\u5emu\u5emu.exe dist\u5emu-%V%.exe >nul || goto bad
pushd android
call E:\Android\gradle-8.9\bin\gradle.bat --console=plain -q assembleDebug || (popd & goto bad)
popd
copy /y android\app\build\outputs\apk\debug\app-debug.apk dist\u5emu-%V%.apk >nul || goto bad
echo.
echo done: dist\u5emu-%V%.exe and dist\u5emu-%V%.apk
exit /b 0
:bad
echo BUILD FAILED
exit /b 1
