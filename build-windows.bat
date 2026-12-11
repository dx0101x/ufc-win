@echo off
rem Builds with the bundled toolchain, fully offline. Requires Python 3.8+ (python.org). Usage: build-windows.bat [x86_64|aarch64|all]
setlocal
cd /d "%~dp0"
python -m pip install --no-index --find-links ..\toolchain ziglang || goto :err
if not exist ..\bin mkdir ..\bin
set T=%1
if "%T%"=="" set T=all
if /i "%T%"=="all" ( call :b x86_64 && call :b aarch64 ) else call :b %T%
goto :eof
:b
python -m ziglang cc -target %1-windows-gnu -std=c99 -O2 -s -Wl,--subsystem,windows ttf.c fontwizard.c fontwizard.rc -lcomctl32 -lcomdlg32 -lshell32 -ladvapi32 -lgdi32 -luser32 -o ..\bin\UniversalFontChanger-%1.exe
if errorlevel 1 goto :err
echo built bin\UniversalFontChanger-%1.exe
exit /b 0
:err
echo Build failed.
exit /b 1
