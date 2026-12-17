# MonopolyTycoon-Refresh

> **Unofficial fan project.** Refresh is not affiliated with, endorsed by, or sponsored by Hasbro or the original game's developers or publishers. Monopoly Tycoon, its trademarks and its game content belong to their respective owners. No retail game files are included. You need your own copy of **Monopoly Tycoon v1.4 (build 543)**.

Play **Monopoly Tycoon (2001)** on Linux without Wine. Refresh adds widescreen support up to 1080p, a native launcher, and fixes for auctions and tutorials.

**[Open beta · v0.1.0-beta.2](https://github.com/BlueZero/MonopolyTycoon-Refresh/releases/tag/v0.1.0-beta.2)** is beta software, not a stable release. Testing has been limited to Linux single-player. Multiplayer is unavailable. Back up your saves before playing.

## Downloads

Get the ready-to-play ZIP from **[GitHub Releases](https://github.com/BlueZero/MonopolyTycoon-Refresh/releases)**. Choose the asset named for your platform, not GitHub’s automatic **Source code** archives.

| Platform | Package |
| --- | --- |
| Linux x86-64 (recommended) | **[Download 64-bit ZIP](https://github.com/BlueZero/MonopolyTycoon-Refresh/releases/download/v0.1.0-beta.2/MonopolyTycoon-Refresh-linux-x86_64.zip)** |
| Linux i386 (legacy) | [Download 32-bit ZIP](https://github.com/BlueZero/MonopolyTycoon-Refresh/releases/download/v0.1.0-beta.2/MonopolyTycoon-Refresh-linux-i386.zip) |
| Windows (x86) | Planned — no Windows build or download yet |

**Windows users:** GitHub’s source archive currently builds only the Linux player and launcher. Neither the Linux ZIP nor a build under WSL produces a native Windows `.exe`.

Refresh leaves the original files intact and stores new saves and settings separately.

## How it works

Refresh is a hybrid port, not a full recompilation. It runs most of the original x86 engine directly from your `mc.exe`, recompiles selected menu handlers, and uses Linux libraries for graphics, sound, input, and file access.

## Play on Linux

1. Copy **one** Linux ZIP into the folder containing `mc.exe`. Both ZIPs use the same filenames. No compilation required.
2. Choose **Extract Here**. Both executables should sit beside `mc.exe`, not in a subfolder.
3. Run `monopoly-tycoon-launcher` and select **Play**, or run `monopoly-tycoon-linux` directly.

If your file manager drops executable permissions, run `chmod +x monopoly-tycoon-launcher monopoly-tycoon-linux` in the game folder.

- **x86-64:** Uses native 64-bit libraries and graphics drivers. The CPU and Linux kernel must support x86 compatibility mode and user-mode FSGSBASE. No 32-bit libraries required.
- **i386:** Requires 32-bit execution support, libraries and graphics drivers.

Both builds use glibc, SDL2, OpenGL and OpenSSL, plus GTK 3 for the launcher. If your distribution has incompatible library versions, [build from source](#build-from-source-on-linux). Install FFmpeg for music and the intro movie, and `xdg-open` (xdg-utils) to open the crash report folder.

**Advanced Options → Clean Play** fixes the auction reload exploit. It’s off by default to preserve classic behavior.

## Bug reports

[Bug reports are welcome](https://github.com/BlueZero/MonopolyTycoon-Refresh/issues). Please share as much detail as you can:

- What you were doing, what you expected, and what happened instead.
- Steps to reproduce it, how often it happens, and the scenario or tutorial involved.
- Your Linux distribution, GPU and driver, game resolution, and any relevant settings.
- Screenshots or a short recording showing the problem, if possible.

Choose **Generate Diagnostic Report** in the launcher. Review the preview, then use **Copy Report** or **Open Report Folder** to share `diagnostics.txt`. It includes build IDs, the retail version check, Linux and library versions, default graphics driver, and game settings. It doesn't include a memory dump, saves, player names or installation paths. Nothing is uploaded. Each successful report replaces the previous `diagnostics.txt`, not the crash report.

If the game crashes, choose **Open Report Folder** in the crash dialog and attach `last-crash.txt` to your issue. If the report couldn't be saved, take a screenshot of the dialog instead. **Last Item Selected** and the click coordinates help narrow down what happened, but don't necessarily identify the cause. Please describe what you clicked, especially if the target was unidentified. Nothing is uploaded automatically.

If no dialog appears, check `~/.local/share/monopoly-tycoon/retail/last-crash.txt` (or `$XDG_DATA_HOME/monopoly-tycoon/retail/last-crash.txt` if set). Only the latest report is kept. Check the date and review it for personal information before sharing.

## Build from source on Linux

On **x86-64 Linux**, the default build uses native 64-bit libraries. The CPU still executes the original 32-bit game code in compatibility mode. This is not an ARM port.

Install GNU Make 4.3+, GCC, GNU binutils, pkg-config, Python 3 with Capstone and pefile, Wine Windows headers, and **native** development files for glibc, SDL2, OpenGL, OpenSSL and GTK 3. GCC must be able to emit `-m32` instructions, but the adapter is freestanding: no 32-bit startup files, libraries or dynamic loader are linked. Wine supplies declarations only. If necessary, set `WINE_HEADERS` to the directory containing `windows.h`.

```sh
make -j4 GAME_DIR="/path/to/Monopoly Tycoon"
build/Linux64/monopoly-tycoon-linux --game-dir "/path/to/Monopoly Tycoon" --check
```

To play without installing, omit `--check`. To use the launcher, copy both executables from `build/Linux64/` beside `mc.exe`, or run `make install64 GAME_DIR="/path/to/Monopoly Tycoon"`. **This replaces any existing Refresh executables there.** Saves and settings use the same private directory as the beta.

For the original i386 build, use `make linux GAME_DIR="/path/to/Monopoly Tycoon"` and `make port-drop-in GAME_DIR="/path/to/Monopoly Tycoon"` with the 32-bit development libraries installed. Its output stays in `build/Linux/`.

## License

The original Refresh code is available under the [BSD Zero Clause License (0BSD)](LICENSE). You may use, modify and redistribute it, including commercially, without an attribution requirement. This license does not grant rights to the original game, its assets, trademarks or third-party software.
