# CLAUDE.md: WiiU USB Loader (app)

Notes for Claude Code (and humans) working on this repo. The README covers users and building; this file covers how the project works and what has already been learned the hard way.

## The project is three repos

| Part | Repo | Output | Installed at |
|---|---|---|---|
| App (this repo) | sw684/WiiU-USB-Loader | `WiiUUSBLoader.wuhb` | `sd:/wiiu/apps/` |
| Plugin | sw684/WiiU-USB-Loader-Plugin | `WiiUUSBLoader.wps` | `sd:/wiiu/environments/aroma/plugins/` |
| Stroopwafel plugin | sw684/WiiU-USB-Loader-Stroopwafel | `5usbldr.ipx`, with the other two inside | `sd:/wiiu/ios_plugins/` |

`main` of the app and the Aroma plugin is the version for Aroma only (v0.11.0) and stays as it is. The one-file version is on their `stroopwafel` branches. To release it: tag both `stroopwafel-v1.2.3` (a `v*` tag would publish a release there), then tag the Stroopwafel repo `v1.2.3`, whose workflow builds all three and publishes `5usbldr.ipx`.

Users install either `5usbldr.ipx` (needs Stroopwafel) or the first two. A change often spans several. Keep the version the same in all: `APP_VERSION` in `source/main.c`, `WUPS_PLUGIN_VERSION` in the plugin's `src/main.cpp`, `USBLDR_RELEASE` in the Stroopwafel plugin's `source/protocol.h`, and the release tags. The commands for `/dev/usbldr` are in that `protocol.h` and in `source/ios_patch.h`: change both.

With `5usbldr.ipx` there, the app uses it for everything under "Code in IOSU" below (`iosPatchInstall` finds `/dev/usbldr` and adds nothing to Mocha), and hands the packed Aroma plugin to Aroma at launch (`source/aroma_plugin.c`).

Up to v0.9.2 there was a third part, a fork of Mocha (sw684/MochaPayload). The app now adds that code to stock Mocha at run
time (see "Code in IOSU"). It still works with the fork installed: then it uses the fork's code and adds nothing.

## How a launch works

1. The app lists games in `usb:/wiiu/games/<folder>/` (each has `code/ content/ meta/`, optionally `update/` and `dlc/` with the same layout).
   It also lists `.wua` archives (Cemu's ZArchive) in the same folder: a file, or a folder `Game.wua/` of chunks
   `00`, `01`, ... (`archivePath`; `usb:/wiiu/wua/`, used up to v0.9.1, is still read by the app and the plugin). The archive's root has one folder per title, `<title id>_v<version>` (base, update, DLC).
2. On launch it empties `wiiu/usbloader/cache/` on the SD card and the USB drive, then lists `code/` with `update/code/` merged over it (same file name: the update wins). Where the code is read from:
   - Folder game: straight from its files on the USB drive. `sendCodeMap` sends the IOSU part (`ios/patch.c`) the sectors of every `.rpx` and `.rpl` (IPC command `0xE1`). It reads parts of each file through that map and returns checksums, which must match what libfat reads.
   - WUA: `unpackToUsb` unpacks the `.rpx` and `.rpl` files to `usb:/wiiu/usbloader/cache/`, then does the same with those (FAT32). On NTFS, where no files can be made, `unpackToFree` writes them to clusters marked as free and leaves them marked so; only the map knows about them.
   - Fallback for both (no free space, any error): copied to `sd:/wiiu/usbloader/cache/`.

   The files must stay while the game runs: games load some `.rpl` files after the start.
3. It reads the game's `cos.xml` memory values and sends them, with the cache path on the SD card (or `@usb`: use the map) and `.rpx` name, to the IOSU part (put there first by `iosPatchInstall`; IPC command `0xE0`, payload starts with magic `COS1`).
4. It leaves a note in the Stroopwafel plugin's memory (`iosPatchSetLaunch`), or without that plugin in `sd:/wiiu/usbloader/pending.txt` (line 1: game folder or archive name, line 2: title id, line 3: options;
   see `launchGame`: `wua=<base title folder>` marks a WUA, `drive=<partition>` is the USB partition in use) and launches Daily Log.
5. The IOSU part serves the game's `.rpx` and `.rpl` files from there instead of Daily Log's code, and gives the process the game's memory layout and SDK version.
6. The plugin takes the note at app start (it works for one launch), mounts the USB drive and redirects `/vol/content` (update on top), DLC and `/vol/save` (to `sd:/wiiu/usbloader/saves/<id>`) through Aroma's ContentRedirectionModule.

## Code in IOSU

`ios/patch.c` runs inside IOSU's MCP process. `source/ios_patch.c` puts it there on the first launch after a power-on.

- Mocha's hooks jump through a word in memory. The app points three of them (LoadFile, ioctl 100, ReadCOSXml) at our code,
  which passes on what isn't for us. The fourth hook (the end of PrepareTitle, for the SDK version) is a call that stock
  Mocha doesn't patch; it goes through a stub in the last 16 bytes of Mocha's area.
- **Code only runs from memory mapped for it.** The console has no-execute protection outside the ARM's MMU, so code in heap
  memory (0xCAFF) freezes it. Ours goes in the unused end of Mocha's area, just below the environment path (0x0511FF00).
  That limits it to about 7.6 KB with Mocha v0.2.5; a static assert checks it.
- That memory usually holds leftovers, so its content doesn't show whether it's free. `areaIsFree` uses the size of Mocha's
  code: known for v0.2.5, else read from `00_mocha.rpx` and compared with memory.
- An IOSU reload keeps Mocha's area (with our code) but loses the heap, .bss and the fourth hook: see `BOOT_MARK`.
- Everything is checked before the first write. The log shows each step, so a freeze can be placed.
- After changing `ios/patch.c`: raise `IOSPATCH_VERSION`, run `make -C ios` (devkitARM), and turn the console off and on.

## Code layout

- `source/main.c`: UI (SDL2), game scan, code map and cache, cos.xml parsing, Mocha IPC, launch.
- `source/search.*`: matches names with what was typed (no SDL, so it can be tested on a PC). The search screen itself is in `main.c`.
- `source/carousel.*`: the cover view. Three threads load art from the SD card, four others fetch GameTDB art (it limits the speed of each connection, not the
  total) into `sd:/wiiu/usbloader/art/covers/` and `discs/`. JPGs are kept as they are and decoded at reduced size by
  libjpeg each time (`decodeJpg`). `main.c` has the touch code.
  *Download cover art* in the settings gets everything missing (`carouselDownload`, six threads, its own job list). GameTDB has a small
  `cover/` image wherever it has any, so that one is asked for first (HEAD): one request per place instead of five. Don't use
  `CURLOPT_FAILONERROR`: it closes the connection on every 404.
  The names in both folders are read once (`onCard`), as looking up a file on the SD card searches the whole folder. While scrolling,
  `claim` starts with the covers that come up by the time they are loaded, and covers already passed are dropped.
- The chosen partition is in `sd:/wiiu/usbloader/settings.txt` (`drive=`, `auto`: automatic; `view=` is `covers` or `list`). It's recognized by serial number, start
  and size, not by port. A chosen drive that's missing is an error: never fall back to another one.
- `source/forwarder_create.*`, `source/wuhb.*`, `forwarder/`: Wii U Menu shortcuts, small `.wuhb` files that start the title from `5usbldr.ipx` if it exists, else the `.wuhb` on the SD card,
  with `usbgame:<folder or WUA name>`.
- `source/usb_disc.*`, `usb_partition.*`: libfat disc interface over libmocha's raw USB access, and the list of drives and partitions (MBR with logical ones,
  GPT, none). Listing only reads: libfat can write free space info when it mounts, so only the partition in use is mounted. The plugin has identical copies: change both.
- `source/ntfs.*`: a read-only NTFS reader of our own (portable C, no writing code at all; `ntfsCheckFree` refuses to look for
  free space on a drive with an open journal or the check flag set, keep that), `ntfs_dev.*` the newlib device
  on top, with a lock. `usb_partition.*` picks it or libfat (`usbMountPartition`, `usbFileExtents`). The plugin has
  identical copies: change both. `ntfs.c` never trusts an offset from the drive; test changes with Windows-made images.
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
- **Plugin or `ios/patch.c` changes** need a full power off and on; the app can just be re-sent.
- Test with stock Mocha: with the fork installed, `ios/patch.c` isn't used.
- Ask the person testing before replacing `00_mocha.rpx` on their SD card, and keep a copy of the old one.

## Things already learned

- A black screen without sound: first check which screen the game was told to play on (TV with no HDMI connected).
- Games with an update could crash on some launches because a folder was listed twice: see the plugin's CLAUDE.md.
- USB drives must be FAT32 or NTFS with an MBR partition table. 4K-sector drives work (the disc interface reads in the drive's own sector size).
- Big games (BotW: Actor/Pack, Model, Terrain/A/MainField have thousands of files each) were slow because FAT has no
  directory index: libfat now keeps a name index per directory (`libfat/README.md`). The plugin mounts with a 1 MB
  cache (`usbMountFat(..., 32)`), the app with 256 KB.
- Folder names up to 254 characters work (libfat's limit). Name buffers are 256 and path buffers 512.
- The app writes to the USB drive only in `usb:/wiiu/usbloader/cache/`, on NTFS only to free clusters (and libfat updates FSInfo when it unmounts).
  Finding the first free cluster took 30 seconds on a 4 TB drive whose FSInfo hint was no good; see `libfat/README.md`.
- Read and write whole files on the SD card with one `open`/`read`/`write`; many small calls (`SDL_SaveBMP`, row by row) are
  very slow. Don't touch the SD card in frames that animate.
- MK8 logs `Could not load acquired RPL "mvplayer-gui"` on every start. The game doesn't have that file; it's harmless.
- Saves go to the SD card, not the USB drive, so they stay separate from installed copies of the same game. `Game.saveId` (the title id) names the save folder, so folder and WUA copies share it; `Game.id` (the `[...]` in the folder name) is for the list, shortcuts and cache. The app doesn't move old saves.
- Games need their own cos.xml memory values; with the homebrew defaults DK Tropical Freeze and MK8 ran out of memory.
- Opening every game is slow (0.16 s per WUA), so what was found is kept in `sd:/wiiu/usbloader/games-<serial>.bin`
  (`game_cache.*`). The folder is always listed; an archive is taken from the file only if its size, dates and place on
  the drive are the same. Each app version starts a new list, because `Game` is stored as it is (`CACHE_TAG`).
- For the scan, `archive_tail.*` reads the end of an archive, where its tables are, in one go, and archives are looked up
  32 at a time (`SCAN_BATCH`), so a hard disk doesn't jump back and forth for every game.
- The code map takes 128 files and 512 extents (`MAP_MAX_FILES`, `MAP_MAX_EXTENTS`); Mario Party 10 has 94 files.
- cos.xml's `argstr` can have arguments after the program's name. They're sent along (`gArgs`): Just Dance 4 crashes without.
- A game that crashes: compare its files with a good copy, and try an installed copy from the Wii U Menu, before changing
  anything here. The loader doesn't work around broken or renamed game files.

## Rules

- Warning text: proof of concept, no warranty, no support, can crash games or the console or cause data loss. Keep it in the README; release notes don't repeat it.
- No ROMs, title keys or links to them, in code, docs or issues.
