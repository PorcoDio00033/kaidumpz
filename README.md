# KaiDump (Switch 2 Edition Fork)

**[Download KaiDump.nro (Latest Release)](https://gitlab.com/rushinz/kaidumpz/-/releases/permalink/latest/downloads/KaiDump.nro)** | **[All Releases](https://gitlab.com/rushinz/kaidumpz/-/releases)** | **[Changelog](S2E_CHANGES.md)**

KaiDump is a read-only title backup tool for Nintendo Switch 2 consoles running
kaiHEN. It provides a simple graphical interface for selecting legally owned
titles installed on your console or inserted game cards and exporting them to an
SD card or computer.

This fork builds on [BlafKing/KaiDump](https://github.com/BlafKing/KaiDump) with
full Nintendo Switch 2 Edition support, Switch 2 firmware 23.0.1 metadata fixes,
injected `subsdk` cleanup, and LayeredFS contamination guards. KaiDump only
reads game content and never writes to game data or NAND.

## Features

- Grid and list views with plain-ASCII export paths and localized game icons
- Base game, update, Switch 2 Edition Upgrade Pack, and DLC selection
- Extracted files, TAR archives, and NUP packages (with automatic FAT32
  multi-part `.nup.00`/`.nup.01` splitting for > 4 GiB SD card dumps)
- Switch 2 Edition `Program` selector: defaults to `Program 1 (Switch 2)` with
  automatic shared Switch 1 (`program0`) RomFS merging for self-contained NUPs,
  plus `All programs (2 NUPs)` for SD card export
- `Game icons` toggle for including or omitting extra localized icons
- Automatic stripping of kaiHEN injected `subsdk` plugins and duplicate slots
- Pre-dump check for active `/kaihen/contents/<id>/` LayeredFS overlays and
  ExeFS `main.npdm` program ID verification
- Export to SD card, read-only FTP, or USB MTP

TAR is the quickest single-file format. NUP takes longer to prepare because it
hashes every file first. See [`S2E_CHANGES.md`](S2E_CHANGES.md) for the full
changelog.

## Requirements

- kaiHEN 20261117b or newer (kaiHEN 20261201 or newer for launching via 64-bit
  Switch 1 titles)
- Enough free SD card space when exporting locally (note: on FAT32 cards, NUP
  archives over 4 GiB are automatically split into `0xFFFF0000`-byte `.nup.00`,
  `.nup.01`, ... parts; exFAT cards keep a single `.nup` file, while TAR and
  individual Extracted files over 4 GiB require exFAT, USB, or FTP)
- A LAN connection for FTP, or a USB data cable for USB transfers

## Installation

1. Download [`KaiDump.nro`](https://gitlab.com/rushinz/kaidumpz/-/releases/permalink/latest/downloads/KaiDump.nro) from the [latest release](https://gitlab.com/rushinz/kaidumpz/-/releases).
2. Copy it to `sdmc:/switch/KaiDump/KaiDump.nro`.
3. Start kaiHEN, open hbmenu, and launch KaiDump.

## Usage

1. Select a game from the title browser.
2. Choose the game content and DLC you want to export (required Switch 2
   Edition Upgrade Packs are preselected automatically).
3. Select Extracted, TAR, or NUP, along with destination, `Game icons`, and
   (for multi-program NUPs) `Program`.
4. Review the confirmation screen and start the export.

If a title or update fails to read, start kaiHEN by holding **R** on that
title, then open KaiDump from the same hbmenu session and retry.

SD card exports are saved under:

```text
sdmc:/switch/KaiDump/dumps/Game title [Title ID]/
```

Extracted and TAR dumps put the game in `game/` (`exefs/`, `romfs/`,
`control.nacp`, and optional `icon_<Language>.dat` files) and DLC in `dlc/`.
Nintendo Switch 2 Editions contain two programs, exported into `game_switch1/`
and `game_switch2/` for Extracted/TAR. For NUP exports, KaiDump defaults to the
native Switch 2 program (`Program 1`) and automatically merges shared Switch 1
RomFS assets so the resulting `.nup` is self-contained; choose `All programs`
on SD to write separate `[Switch1].nup` and `[Switch2].nup` files.

FTP shows the address to connect to once the server starts. FTP access is
read-only, so files cannot be uploaded or deleted. Set your FTP client to
binary transfers (in FileZilla: Transfer > Transfer type > Binary). In ASCII
or "Auto" mode, clients rewrite line endings and corrupt binary files, so
KaiDump refuses downloads in ASCII mode.

For USB, connect the console after the USB screen appears and open the
`KaiDump` device on your computer. Windows supports MTP directly. Linux can use
libmtp, GVfs, or KIO, while macOS needs an MTP application such as OpenMTP.

Press **B** to cancel an export or stop a transfer server. Existing destination
files with the same name are replaced.

## Known limitations

- **Updates of titles not hosting hbmenu**: The console only merges an update
  into a title while that title is running. Start kaiHEN by holding **R** on
  the target title (Switch 2 titles and supported 64-bit Switch 1 titles) and
  open KaiDump from that hbmenu session to dump patched data; otherwise KaiDump
  falls back to the base version. 32-bit Switch 1 titles cannot host hbmenu and
  are dumped as base only.
- **Games that keep their data in the update** cannot be dumped when the update
  cannot be read, because the installed base version is incomplete on its own.
- **Some digital titles only load their license while running** and require
  launching KaiDump through that title.
- **DLC updates**: The console only merges DLC updates while the owning game
  is running. Start kaiHEN by holding **R** on the target game and open KaiDump
  from that hbmenu session to include DLC updates; otherwise the base DLC is
  dumped instead.
- **Active LayeredFS overlays**: If a matching title ID has an active overlay
  under `sdmc:/kaihen/contents/<id>/`, KaiDump refuses the dump to avoid
  exporting modified files. Disable or remove the overlay and retry.

KaiDump checks the installed update when you open a game. If it cannot be read,
the Game row and the confirmation screen report this before you start the dump.

## Logs

KaiDump creates a new log each time it starts:

```text
sdmc:/switch/KaiDump/KaiDump.log
```

Please include this file when reporting a missing title, failed dump, or
transfer problem. It does not contain console keys or account information.

## Building

Start by installing
[devkitPro pacman](https://devkitpro.org/wiki/devkitPro_pacman). KaiDump needs
the following devkitPro packages:

- [`switch-dev`](https://devkitpro.org/wiki/Getting_Started) — the compiler,
  Switch tools, and standard libraries
- [`switch-sdl2`](https://github.com/devkitPro/pacman-packages/tree/master/switch/SDL2)
- [`switch-sdl2_ttf`](https://github.com/devkitPro/pacman-packages/tree/master/switch/SDL2_ttf)
- [`switch-libjpeg-turbo`](https://github.com/devkitPro/pacman-packages/tree/master/switch/libjpeg-turbo)
  — decodes the game icons

They can be installed with:

```sh
sudo dkp-pacman -S switch-dev switch-sdl2 switch-sdl2_ttf switch-libjpeg-turbo
```

On systems where devkitPro uses the system `pacman`, use `pacman` in place of
`dkp-pacman`.

Next, install
[ounce-devkit](https://github.com/ouncebrew/ounce-devkit#install). Its installer
adds libounce, libkaihen, and the Switch 2 build files to the devkitPro setup.
Once everything is installed, build KaiDump with:

```sh
export DEVKITPRO=/opt/devkitpro
make
```

The resulting application is written to `KaiDump.nro`.

An overview of the source tree is available in
[`docs/architecture.md`](docs/architecture.md).

## Credits

- Upstream [KaiDump](https://github.com/BlafKing/KaiDump) by BlafKing / TomDom
- USB MTP support uses parts of
  [OunceMTP](https://github.com/venustrikes/ouncemtp), covered by the ISC
  license in [`licenses/OunceMTP-ISC.txt`](licenses/OunceMTP-ISC.txt)
- Thanks to the kaiHEN, libounce, hbloader, and homebrew communities
