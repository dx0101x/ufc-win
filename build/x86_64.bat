@echo off
rem Needs mingw-w64 gcc and windres (x86_64) in PATH. Run from this folder. Output: ..\bin\UFC-x86_64.exe
if not exist ..\bin mkdir ..\bin
windres ufc.rc -O coff -o ufc_res.o || goto :err
gcc -std=gnu99 -O2 -s -static -mwindows ttf.c ufc.c ufc_res.o -lcomctl32 -lcomdlg32 -lshell32 -ladvapi32 -lgdi32 -luser32 -o ..\bin\ufc-x86_64.exe || goto :err
del ufc_res.o
echo Built ..\bin\UFC-x86_64.exe
goto :eof
:err
echo Build failed.
exit /b 1
