# MonopolyTycoon-Refresh

> **Unofficial fan project.** Refresh is not affiliated with, endorsed by, or sponsored by Hasbro or the original game's developers or publishers. Monopoly Tycoon, its trademarks and its game content belong to their respective owners. No retail game files are included. You need your own copy of **Monopoly Tycoon v1.4 (build 543)**.

Play **Monopoly Tycoon (2001)** on Linux without Wine. Refresh adds widescreen support up to 1080p, a native launcher, and fixes for auctions and tutorials.

**[Open beta · v0.1.0-beta.1](https://github.com/BlueZero/MonopolyTycoon-Refresh/releases/tag/v0.1.0-beta.1)** focuses on Linux single-player. Testing has been limited, and multiplayer is unavailable. Please back up your saves before playing.

## Downloads

| Platform | Package |
| --- | --- |
| Linux (32-bit x86) | **[Download Linux ZIP](https://github.com/BlueZero/MonopolyTycoon-Refresh/releases/download/v0.1.0-beta.1/MonopolyTycoon-Refresh-linux-i386.zip)** |
| Windows (x86) | Planned — no Windows build or download yet |

**Windows users:** GitHub’s source archive currently builds only the Linux player and launcher. Neither the Linux ZIP nor a build under WSL produces a native Windows `.exe`.

Refresh leaves the original files intact and stores new saves and settings separately.

## How it works

Refresh is a hybrid port, not a full recompilation. It runs most of the original x86 engine directly from your `mc.exe`, recompiles selected menu handlers, and uses Linux libraries for graphics, sound, input, and file access.

## Play on Linux

1. Copy the Linux ZIP into the folder containing `mc.exe`. No compilation required.
2. Choose **Extract Here**. Both executables should sit beside `mc.exe`, not in a subfolder.
3. Run `monopoly-tycoon-launcher` and select **Play**, or run `monopoly-tycoon-linux` directly.

If your file manager drops executable permissions, run `chmod +x monopoly-tycoon-launcher monopoly-tycoon-linux` in the game folder.

You’ll need x86 Linux with 32-bit support, 32-bit SDL2, OpenGL drivers, and OpenSSL. The launcher also needs 32-bit GTK 3. Install FFmpeg for music and the intro movie. Opening the crash report folder from the dialog uses `xdg-open` (xdg-utils).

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

Install GNU Make, GCC with `-m32` support, the corresponding 32-bit development libraries, Wine SDK headers, pkg-config, and Python 3 with Capstone and pefile. From the repository root, build the `Hosts/Linux` sources without installing:

```sh
make linux GAME_DIR="/path/to/Monopoly Tycoon"
```

The player and launcher are in `build/Linux/`. To build and install both beside `mc.exe` in one step, run:

```sh
make port-drop-in GAME_DIR="/path/to/Monopoly Tycoon"
```

## License

The original Refresh code is available under the [BSD Zero Clause License (0BSD)](LICENSE). You may use, modify and redistribute it, including commercially, without an attribution requirement. This license does not grant rights to the original game, its assets, trademarks or third-party software.
