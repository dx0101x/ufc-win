<div align="center">

# UFC — Universal Font Changer

Change the system-wide Windows font in a few clicks. One tiny portable `.exe`, no installer, no dependencies.

![Platform](https://img.shields.io/badge/Windows-10%20%7C%2011-0078D4?logo=windows&logoColor=white)
![Arch](https://img.shields.io/badge/arch-x64%20%7C%20ARM64-555)
![Language](https://img.shields.io/badge/C99-~150%20KB-00599C?logo=c&logoColor=white)
![License](https://img.shields.io/badge/license-MIT-blue)

<img src="images/02-main-window.png" alt="UFC main window" width="720">

</div>

## What it does

UFC swaps the fonts Windows uses for its own UI (Segoe UI, Segoe UI Variable, Tahoma, Microsoft Sans Serif,
and optionally Consolas / Lucida Console / Cascadia) for a TrueType font of your choice. It replaces the real
system font files, so the change shows up in Win32, UWP/WinUI, Explorer, Settings, the Start menu and most apps.

- Portable: run from any folder, everything lives in `UFC_data` next to the exe
- Auto-matches Bold / Italic / Light / etc. from the same font folder
- Verified backups and one-click **Restore original**
- Silent command line for scripting

<p align="center">
  <img src="images/04-settings-start-menu.png" alt="Settings and Start menu in a custom font" width="720">
</p>

## Usage

1. Run `bin/UFC-x86_64.exe` (or `UFC-aarch64.exe` on ARM) as Administrator.
   Create a System Restore point first.
2. **Browse…** and pick the *Regular* `.ttf`. Other styles in that folder are detected automatically.
3. *(Optional)* pick a monospace `.ttf` to replace Consolas, Lucida Console and Cascadia.
4. **Apply font**, then **Restart** Windows (not *Shut down*, Fast Startup skips the swap).
5. To undo: **Restore original**, restart.

```bat
UFC-x86_64.exe /apply "C:\fonts\MyFont-Regular.ttf" [/mono "C:\fonts\MyMono.ttf"]
UFC-x86_64.exe /restore
```

Silent mode logs to `UFC_data\log.txt` and returns exit code `0` on success.

<p align="center"><img src="images/01-portable-layout.png" alt="Portable layout" width="380"></p>

## How it works

Your font's glyphs are kept and relabelled with the identity of the system font they replace
(name table, OS/2 and style flags, scaled metrics). UFC backs up the verified originals, stages the rebuilt
fonts, and registers a replace-at-reboot so Windows swaps them in during startup. Nothing is scheduled unless
every core font was built and verified.

## Requirements

Windows 10 (10240+) or 11 · x64 or ARM64 · Administrator · static `.ttf` fonts
(no `.otf`, `.ttc` or variable fonts)

## Recovery

Keep `UFC_data\backup`, it is what *Restore original* uses. If it is lost, run `sfc /scannow`.
If something is rejected, `UFC_data\log.txt` says why.

## Build

With mingw-w64 `gcc` and `windres` in `PATH`:

```bat
cd src
windres ufc.rc -O coff -o ufc_res.o
gcc -std=gnu99 -O2 -s -static -mwindows ttf.c ufc.c ufc_res.o -lcomctl32 -lcomdlg32 -lshell32 -ladvapi32 -lgdi32 -luser32 -o ..\bin\UFC-x86_64.exe
```

Or run `src\build-mingw.bat`. For ARM64 run `src\build-arm64.bat` (llvm-mingw or zig).
Use `-std=gnu99`; the `windres` step embeds the admin and DPI manifest.

## Notes

Tested on Windows 10 22H2 (x64). The ARM64 build compiles but has not been run on ARM hardware.
UFC modifies system files and is provided as-is, so keep a restore point.

## License

[MIT](LICENSE)
