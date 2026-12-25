# MonopolyTycoon-Refresh

> **Unofficial fan project.** Refresh is not affiliated with, endorsed by, or sponsored by Hasbro or the original game's developers or publishers. Monopoly Tycoon, its trademarks and its game content belong to their respective owners. No retail game files are included. You need your own copy of **Monopoly Tycoon v1.4 (build 543)**.

Play **Monopoly Tycoon (2001)** on Linux without Wine. Refresh adds widescreen support up to 1080p, a native launcher, and fixes for auctions and tutorials.

**Open beta · v0.1.0-beta.3** is not a stable release. Testing is limited, multiplayer is unavailable and bugs are expected. Back up your saves before playing. Check [GitHub Releases](https://github.com/BlueZero/MonopolyTycoon-Refresh/releases) for the latest published version.

Beta.3 targets 64-bit Linux with glibc 2.35 or later. It embeds the music and movie decoders, removes the direct OpenSSL dependency and uses stable Zig for source builds. Windows support is experimental and source-only.

## Downloads

Choose the player ZIP for your platform. You do **not** need the developer `-relink.zip` or GitHub’s automatic **Source code** archives to play.

| Platform | Package |
| --- | --- |
| Linux x86-64 (recommended) | **[Download beta.3 player ZIP](https://github.com/BlueZero/MonopolyTycoon-Refresh/releases/download/v0.1.0-beta.3/MonopolyTycoon-Refresh-linux-x86_64.zip)** |
| Linux i386 (legacy) | [Download 32-bit ZIP](https://github.com/BlueZero/MonopolyTycoon-Refresh/releases/download/v0.1.0-beta.2/MonopolyTycoon-Refresh-linux-i386.zip) |
| Windows x64 | [Experimental source build](#windows-development-build) — no published ZIP yet |

Refresh leaves the original files intact and stores new saves and settings separately.

## How it works

Refresh is a hybrid port, not a full recompilation. It runs most of the original x86 engine directly from your `mc.exe`, recompiles selected menu handlers, and supplies graphics, sound, input, and file access through the host operating system.

## Play on Linux

1. Copy **one** Linux ZIP into the folder containing `mc.exe`. Both ZIPs use the same filenames. No compilation required.
2. Choose **Extract Here**. Both executables should sit beside `mc.exe`, not in a subfolder.
3. Run `monopoly-tycoon-launcher` and select **Play**, or run `monopoly-tycoon-linux` directly.

If your file manager drops executable permissions, run `chmod +x monopoly-tycoon-launcher monopoly-tycoon-linux` in the game folder.

- **x86-64:** Uses native 64-bit libraries and graphics drivers. The CPU and Linux kernel must support x86 compatibility mode and user-mode FSGSBASE. No 32-bit libraries required.
- **i386:** Requires 32-bit execution support, libraries and graphics drivers.

The player needs SDL2 and OpenGL. The launcher also needs GTK 3. Install `xdg-open` (xdg-utils) to open the crash report folder. Beta.3 includes [FFmpeg](#media-and-redistribution) under LGPL v2.1 or later. Older beta.2 downloads still need OpenSSL, a separate FFmpeg installation for music and movies, and may require a newer glibc.

**Advanced Options → Clean Play** fixes the auction reload exploit. It’s off by default to preserve classic behavior.

## Bug reports

[Bug reports are welcome](https://github.com/BlueZero/MonopolyTycoon-Refresh/issues) for official releases and the documented stable Zig builds below. Reasonable variations, such as a different install folder or distribution package layout, are fine. Please mention them.

**Support scope:** We can’t troubleshoot custom DLLs, modified game files, third-party patches or alternative toolchains. If you use any of these, please reproduce the issue with an unmodified game and an official package or documented build. If it still happens, report it with these details:

- Release tag, or source commit, `zig version` and the exact build command.
- What you were doing, what you expected, and what happened instead.
- Steps to reproduce it, how often it happens, and the scenario or tutorial involved.
- Operating system and version, GPU and driver, game resolution, and any relevant settings.
- Screenshots or a short recording showing the problem, if possible.

Choose **Generate Diagnostic Report** in the launcher. Review the preview, then use **Copy Report** or **Open Report Folder** to share `diagnostics.txt`. It includes build IDs, the retail version check, Linux and library versions, default graphics driver, and game settings. It doesn't include a memory dump, saves, player names or installation paths. Nothing is uploaded. Each successful report replaces the previous `diagnostics.txt`, not the crash report.

If the game crashes, choose **Open Report Folder** in the crash dialog and attach `last-crash.txt` to your issue. If the report couldn't be saved, take a screenshot of the dialog instead. **Last Item Selected** and the click coordinates help narrow down what happened, but don't necessarily identify the cause. Please describe what you clicked, especially if the target was unidentified. Nothing is uploaded automatically.

If no dialog appears, check `~/.local/share/monopoly-tycoon/retail/last-crash.txt` (or `$XDG_DATA_HOME/monopoly-tycoon/retail/last-crash.txt` if set). Only the latest report is kept. Check the date and review it for personal information before sharing.

## Build from source on Linux

Both platforms require the **[latest stable Zig release](https://ziglang.org/download/)** for source builds, not `master`, nightly builds or release candidates. The minimum is in [build.zig.zon](build.zig.zon). Extract Zig and put its directory on `PATH`. Run `zig version` to check. Players using a release ZIP do not need Zig.

Current Linux builds target **x86-64 with glibc 2.35 or later** (Ubuntu 22.04 LTS baseline). They still use your system’s SDL2, OpenGL driver and GTK 3. This doesn't change the requirements of older downloads. Check your installed version with `getconf GNU_LIBC_VERSION`.

To build, install GNU binutils, Python 3 (standard library only), pkg-config, Wine SDK headers and native development files for glibc, SDL2, OpenGL and GTK 3. No 32-bit libraries or Wine runtime are needed to play. For a nonstandard Wine SDK location, pass `-Dwine-headers=` with the directory containing `windows.h`.

Run from the source root. If the source folder sits directly inside the installation, `zig build` is enough. Otherwise point it at the folder containing the original `mc.exe`:

```sh
zig build -Dgame-dir="/path/to/Monopoly Tycoon"
zig-out/Linux64/monopoly-tycoon-linux --game-dir "/path/to/Monopoly Tycoon" --check
```

Copy both executables from `zig-out/Linux64/` beside `mc.exe` to use the launcher. To play without installing, omit `--check` from the second command. The historical i386 release is not a current build target.

## Windows development build

**Experimental, not a Windows release.** Targets standard Windows 11 x64, with Windows 10 x64 as a secondary target. Requires WoW64 and an OpenGL driver. The launcher and player are 64-bit. Windows runs the original 32-bit engine in a separate companion process. This is not an all-64-bit engine.

Install [stable Zig](https://ziglang.org/download/) as above. In PowerShell, open the source folder and run `zig build` if the parent folder contains `mc.exe`. Otherwise specify the game directory:

```powershell
zig build -Dgame-dir="C:\Games\Monopoly Tycoon"
```

Zig fetches and verifies pinned [SDL2](https://github.com/libsdl-org/SDL/releases/tag/release-2.32.10) and [FFmpeg](https://ffmpeg.org/) on the first Windows build. No separate MinGW, Python, MSYS2 or SDL installation is required. To cross-compile from x86-64 Linux, use `zig build -Dtarget=x86_64-windows-gnu -Dgame-dir="/path/to/Monopoly Tycoon"`.

Copy **all three** `.exe` files from `zig-out/Windows64/` beside `mc.exe`. Run `MonopolyTycoon-Launcher.exe` for settings or `MonopolyTycoon-Refresh.exe` for direct play. Leave `MonopolyTycoon-Engine.exe` beside them. `MonopolyTycoon-Refresh.exe --check` verifies the installation and engine link without opening the game. User data goes under `%LOCALAPPDATA%\MonopolyTycoon-Refresh`.

## Media and redistribution

Current source builds use code from [FFmpeg 9.1](https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz) under the [LGPL v2.1 or later](https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html). Zig downloads and verifies the source, then statically links the decoders for the original intro and music. No FFmpeg executable, codec DLLs or Media Foundation required. For comparison, `-Dlibav=false` selects system FFmpeg on Linux or Media Foundation and PL_MPEG on Windows.

Keep `Refresh-Licenses.txt` with the executables. The [beta.3 Linux relink kit](https://github.com/BlueZero/MonopolyTycoon-Refresh/releases/download/v0.1.0-beta.3/MonopolyTycoon-Refresh-linux-x86_64-relink.zip) is for developers, not players. It contains the corresponding FFmpeg and Refresh sources, build configuration, adapter objects and `RELINK.txt`. Extract it separately, edit `ffmpeg/` and run `zig build -Drelink=true` for the kit's platform. Playing still requires the original game.

You may modify Refresh for your own use and reverse engineer it to debug those changes. If redistributing a static build, supply the notices, license and matching relink materials, not just the executables or a link to upstream. See [FFmpeg's licensing guidance](https://ffmpeg.org/legal.html).

## License

The original Refresh code is available under the [BSD Zero Clause License (0BSD)](LICENSE). You may use, modify and redistribute it, including commercially, without an attribution requirement. This license does not grant rights to the original game, its assets, trademarks or third-party software.
