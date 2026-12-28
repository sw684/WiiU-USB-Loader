# CLAUDE.md: WiiU USB Loader (app)

Notes for Claude Code (and humans) working on this repo. The README covers users and building; this file covers how the project works and what has already been learned the hard way.

## The project is three repos

| Part | Repo | Output | Installed at |
|---|---|---|---|
| App (this repo) | sw684/WiiU-USB-Loader | `WiiUUSBLoader.wuhb` | `sd:/wiiu/apps/` |
| Plugin | sw684/WiiU-USB-Loader-Plugin | `WiiUUSBLoader.wps` | `sd:/wiiu/environments/aroma/plugins/` |
| Mocha fork | sw684/MochaPayload | `00_mocha.rpx` | `sd:/wiiu/environments/aroma/modules/setup/` |

All three are needed, and a change often spans more than one. Keep the version the same in all three: `APP_VERSION` in `source/main.c`, `WUPS_PLUGIN_VERSION` in the plugin's `src/main.cpp`, and the release tags.

## How a launch works

1. The app lists games in `usb:/wiiu/games/<folder>/` (each has `code/ content/ meta/`, optionally `update/` and `dlc/` with the same layout).
   It also lists `.wua` archives (Cemu's ZArchive) in the same folder: a file, or a folder `Game.wua/` of chunks
   `00`, `01`, ... (`archivePath`; `usb:/wiiu/wua/`, used up to v0.9.1, is still read by the app and the plugin). The archive's root has one folder per title, `<title id>_v<version>` (base, update, DLC).
2. On launch it empties `wiiu/usbloader/cache/` on the SD card and the USB drive, then lists `code/` with `update/code/` merged over it (same file name: the update wins). Where the code is read from:
   - Folder game: straight from its files on the USB drive. `sendCodeMap` sends the Mocha fork the sectors of every `.rpx` and `.rpl` (IPC command `0xE1`). The fork reads parts of each file through that map and returns checksums, which must match what libfat reads.
   - WUA: `unpackToUsb` unpacks the `.rpx` and `.rpl` files to `usb:/wiiu/usbloader/cache/`, then does the same with those.
   - Fallback for both (older fork, no free space, any error): copied to `sd:/wiiu/usbloader/cache/`.

   The files must stay while the game runs: games load some `.rpl` files after the start.
3. It reads the game's `cos.xml` memory values and sends them, with the cache path on the SD card (or `@usb`: use the map) and `.rpx` name, to the Mocha fork (IPC command `0xE0`, payload starts with magic `COS1`).
4. It writes `sd:/wiiu/usbloader/pending.txt` (line 1: game folder or archive name, line 2: title id, line 3: options;
   see `launchGame`: `wua=<base title folder>` marks a WUA) and launches Daily Log.
5. The Mocha fork serves the game's `.rpx` and `.rpl` files from there instead of Daily Log's code, and gives the process the game's memory layout and SDK version.
6. The plugin sees `pending.txt` at app start, deletes it, mounts the USB drive and redirects `/vol/content` (update on top), DLC and `/vol/save` (to `sd:/wiiu/usbloader/saves/<id>`) through Aroma's ContentRedirectionModule.

## Code layout

- `source/main.c`: UI (SDL2), game scan, code map and cache, cos.xml parsing, Mocha IPC, launch.
- `source/carousel.*`: the cover view. Four threads fetch GameTDB art (it limits the speed of each connection, not the
  total) into `sd:/wiiu/usbloader/art/covers/` and `discs/`. JPGs are kept as they are and decoded at reduced size by
  libjpeg each time (`decodeJpg`). `main.c` has the touch code.
- `source/forwarder_create.*`, `source/wuhb.*`, `forwarder/`: Wii U Menu shortcuts, small `.wuhb` files that start the app
  with `usbgame:<folder or WUA name>`.
- `source/usb_disc.*`, `usb_partition.*`: libfat disc interface over libmocha's raw USB access, and MBR partition lookup. The plugin has identical copies: change both.
- `wua/`: the WUA reader. `wua.c` (format, zstd, block cache; no allocation after open), `wua_source.c` (chunks as one
  file), `fat_direct.c` (jumps read straight from the sectors: libfat's seek walks the cluster chain, ~40 ms each),
  `wua_readahead.c` (background reads, plugin only). The plugin has an identical copy: change both.
- `tools/split-wua.py` copies/splits WUAs to a drive; `tools/wuatool.c` checks a WUA on the PC with the same reader.
- `libfat/`: a patched copy of libfat (512-byte and 4K sectors, cache changes; see `libfat/README.md`). The plugin has an identical copy: change both.

## Build

```
make            # devkitPro with wiiu-dev, wiiu-sdl2, wiiu-sdl2_ttf, wiiu-sdl2_image, wiiu-curl and libmocha installed
```
On Windows run it from devkitPro's MSYS2 shell. `make` also builds `libfat/`. Docker: see README.
libmocha is built from source: github.com/wiiu-env/libmocha (`make && make install`).

## PC tools

- **devkitPro** (`wiiu-dev` group): the compiler, and `wiiload` (`$DEVKITPRO/tools/bin/wiiload`) to send builds to the console.
- **Python 3** (standard library only) for the two log listeners in `tools/`:
  - `python tools/udplog.py [--log FILE]`: app and plugin logs (WHBLogUdp, UDP 4405).
  - `python tools/tcplog.py [--log FILE]`: the whole console's OSReport log (Aroma, modules, plugins, crash reports). The script broadcasts a beacon on UDP 4445 and the console connects back on TCP 7965. Turn it on first: Aroma menu (L + D-Pad Down + Minus) > Aroma Base Plugin > Debug > "Enables logging and shell access via TCP". If the console never connects, allow Python through the PC's firewall, or pass `--broadcast` with the subnet's broadcast address.
  - Run each in its own terminal and keep them running; the TCP one reconnects after every reboot. Use `--log` so earlier output can be searched.
- **An FTP client** for ftpiiu (Aroma's FTP plugin) on the console.

## Testing on a console

There is no emulator path; test on real hardware running Aroma.

- **Run the app:** the Wiiload plugin (Aroma) receives it on TCP 4299, with the console on the Wii U Menu:
  `WIILOAD=tcp:<console-ip> wiiload WiiUUSBLoader.wuhb`
- **Copy files:** ftpiiu on port 21, SD card at `/fs/vol/external01/`. It is busy or times out while a game or app is running: copy from the Wii U Menu.
- **Logs:** start both listeners (see PC tools) before testing. App lines start with `[usbloadiine]`, plugin lines with `[usbloadiine plugin]`; the plugin's lines go to both logs.
- **Plugin or Mocha changes** need a full power off and on; the app can just be re-sent.
- **Aroma Updater** restores stock Mocha: copy the fork's `00_mocha.rpx` back afterwards.
- Ask the person testing before replacing `00_mocha.rpx` on their SD card, and have them keep a copy of the stock one.

## Things already learned

- A black screen without sound: first check which screen the game was told to play on (TV with no HDMI connected).
- Games with an update could crash on some launches because a folder was listed twice: see the plugin's CLAUDE.md.
- USB drives must be FAT32 with an MBR partition table. 4K-sector drives work (the disc interface reads in the drive's own sector size).
- Big games (BotW: Actor/Pack, Model, Terrain/A/MainField have thousands of files each) were slow because FAT has no
  directory index: libfat now keeps a name index per directory (`libfat/README.md`). The plugin mounts with a 1 MB
  cache (`usbMountFat(..., 32)`), the app with 256 KB.
- Folder names up to 254 characters work (libfat's limit). Name buffers are 256 and path buffers 512.
- The app writes to the USB drive only in `usb:/wiiu/usbloader/cache/` (and libfat updates FSInfo when it unmounts).
  Finding the first free cluster took 30 seconds on a 4 TB drive whose FSInfo hint was no good; see `libfat/README.md`.
- Read and write whole files on the SD card with one `open`/`read`/`write`; many small calls (`SDL_SaveBMP`, row by row) are
  very slow. Don't touch the SD card in frames that animate.
- MK8 logs `Could not load acquired RPL "mvplayer-gui"` on every start. The game doesn't have that file; it's harmless.
- Saves go to the SD card, not the USB drive, so they stay separate from installed copies of the same game.
- Games need their own cos.xml memory values; with the homebrew defaults DK Tropical Freeze and MK8 ran out of memory.
- A scan of 56 games takes about 2.7 seconds; that was judged acceptable (similar to USB Loader GX).

## Rules

- Warning text: proof of concept, no warranty, no support, can crash games or the console or cause data loss. Keep it in the README; release notes don't repeat it.
- No ROMs, title keys or links to them, in code, docs or issues.
