# WiiU USB Loader

> [!WARNING]
> **Proof of concept: use at your own risk.** Provided as-is, without warranty of any kind (see [LICENSE](LICENSE)),
> and **no support is provided**. It patches the console's system software while it runs, so it can crash games or
> the console, or cause data loss. Make backups.
>
> **AI disclosure:** the code was written by an AI (Anthropic's Claude). `libfat/` is an existing library with
> AI-written patches ([libfat/README.md](libfat/README.md)).

> [!NOTE]
> This is the `stroopwafel` branch: the app that's inside the [one-file version for Stroopwafel](https://github.com/sw684/WiiU-USB-Loader-Stroopwafel). The version for
> Aroma only is on the [`main` branch](https://github.com/sw684/WiiU-USB-Loader/tree/main).

Run Wii U games, with their updates and DLC, from a **FAT32 or NTFS USB drive** on [Aroma](https://aroma.foryour.cafe/).
Games are plain folders on the drive (Loadiine style) or `.wua` files (Cemu's compressed archive format), which are
read directly without unpacking them. Saves go to the SD card.

There are two ways to install it. Both need Aroma:

| | With Stroopwafel | With Aroma only |
|---|---|---|
| Needs | ISFShax and [Stroopwafel](https://github.com/StroopwafelCFW/stroopwafel) | nothing else |
| Files | one: [`5usbldr.ipx`](https://github.com/sw684/WiiU-USB-Loader-Stroopwafel/releases) | two: the app and the [plugin](https://github.com/sw684/WiiU-USB-Loader-Plugin) |
| Where the app runs from | the console's memory, written there at every start | the SD card |

## Requirements

- A Wii U on an up-to-date **Aroma** (firmware 5.5.x, Mocha v0.2.5 or later) with an SD card.
- For the one-file version: **ISFShax** and **Stroopwafel**, already installed and working. Installing ISFShax changes the
  console's system storage: follow its own guide. The loader doesn't install or change either of them.
- A USB drive formatted **FAT32** or **NTFS** (not exFAT) with an **MBR** partition table. For FAT32, drives over 32 GB
  need a tool such as *guiformat*. Up to 2 TB with 512-byte sectors, 16 TB with 4K sectors (detected automatically).
  See [FAT32 or NTFS](#fat32-or-ntfs).
- **Daily Log** (a built-in system app): games run in its place, so don't delete it.
- Your own game dumps (`code` / `content` / `meta`), and optionally their update and DLC, or your own `.wua` files.

## Installation

### With Stroopwafel: one file

1. Copy `5usbldr.ipx` from the [release](https://github.com/sw684/WiiU-USB-Loader-Stroopwafel/releases) to `sd:/wiiu/ios_plugins/`, next to your
   other Stroopwafel plugins.
2. If you used the other version before, delete `sd:/wiiu/environments/aroma/plugins/WiiUUSBLoader.wps`. Also delete
   `sd:/wiiu/apps/WiiUUSBLoader.wuhb`, or you'll see two icons.
3. Power the console fully off and on. *WiiU USB Loader* is on the Wii U Menu.

The app and the Aroma plugin are inside that file. When the console starts, the app is written to a drive the system keeps in
memory, which makes the start about a second longer. It's gone when the console is turned off. Don't move or delete it in the
console's Data Management.

To update, replace the file. To remove the loader, delete it. Power the console fully off and on after either.

### With Aroma only: app and plugin

1. Download the latest release zip of the [app](https://github.com/sw684/WiiU-USB-Loader/releases) and the
   [plugin](https://github.com/sw684/WiiU-USB-Loader-Plugin/releases).
2. Unzip both to the root of the SD card, merging into `wiiu/`.
3. Power the console fully off and on.

When updating, update the app and the plugin together.

Up to v0.9.2 the loader also needed a modified Mocha (`00_mocha.rpx`). It doesn't any more: run the Aroma Updater to get
the normal one back. The app still works if you leave the modified one in place.

Installed this way, the app adds the code it needs to the console's memory when you start a game. Nothing is installed for that, and it's
gone when the console is turned off. If it doesn't recognize your version of Mocha, it says so and changes nothing.

## FAT32 or NTFS

The loader doesn't create or change any files on an NTFS drive. Compared with FAT32:

- `.wua` files of 4 GiB and more work as they are, without splitting them.
- A `.wua` game's code is unpacked to free space on the drive, without making a file of it. That space stays free for
  Windows, but deleted files can't be recovered from it anymore. If the drive wasn't removed safely from Windows, needs a
  check, or is too full, the SD card is used instead.
- Turn off Windows' *Compress this drive* and *Encrypt contents* for the games: such files can't be read, and the app
  greys out a game when it notices.
- Use *Safely Remove* in Windows before you unplug the drive, or recent changes may be missing on the console.

## Games on the USB drive

```
usb:/wiiu/games/
    Mario Kart 8 [AMKE01]/   any name, up to 254 characters
        code/  content/  meta/
        update/              optional (title id 0005000E...)
            code/  content/  meta/
        dlc/                 optional (title id 0005000C...)
            code/  content/  meta/
    Captain Toad.wua         a .wua file under 4 GiB: as it is
    Breath of the Wild.wua/  a bigger one: a folder named like the file, holding chunks
        00  01  02  03
```

Folders and `.wua` files go in the same place. A folder's update and DLC must belong to the same game (same last 8 digits
of the title id), or the game is greyed out with the reason.

### .wua files

A WUA holds the base game and, if you added them in Cemu, its update and DLC; all are used automatically. FAT32 can't
hold files of 4 GiB or more, so for a FAT32 drive bigger ones are split into chunks. [`tools/split-wua.py`](tools/split-wua.py) (Python 3.6+) copies and splits
them for you: `python split-wua.py "Breath of the Wild.wua" E:\`

On Windows you can also drop `.wua` files on [`tools/split-wua-drop.bat`](tools/split-wua-drop.bat), which needs
nothing installed. The result goes to `split_wua` next to it; copy what's in there to `wiiu/games/` on the USB drive.

Up to v0.9.1 these went in `usb:/wiiu/wua/`. That folder is still read, but you can move everything in it to
`wiiu/games/`. Don't end a normal game folder's name in `.wua`: the app would take it for a split one.

## Usage

Open *WiiU USB Loader*, pick a game, press **A**. The game's code is read straight from the USB drive.

A `.wua` game's code is unpacked to the USB drive on every launch, which can take a few seconds on a slow stick. Don't
unplug the drive meanwhile. On FAT32 it goes to a temporary folder, `usb:/wiiu/usbloader/cache/`, which is emptied on the
next launch; on NTFS it goes to [free space](#fat32-or-ntfs). If the code can't be read from the drive (no free space, for
example), it's copied to the SD card instead.

Saves go to `sd:/wiiu/usbloader/saves/<title id>/`, kept apart from installed copies of the same game.
A game's folder and `.wua` copies share one save.

Up to v0.12.0 a folder with a different ID in its name, like `Game [ARKE01]`, had its own save in `saves/ARKE01/`. To go on
with it, rename that folder to the game's title ID (`title_id` in its `meta/meta.xml`). If there's a folder with that name
already, from the `.wua` copy, move it away first.

### Files on the SD card

Everything the loader makes is in `sd:/wiiu/usbloader/`, except shortcuts:

| | |
|---|---|
| `saves/` | your saves: **back these up** |
| `art/` | [cover art](#cover-art), downloaded again if you delete it |
| `settings.txt` | list or cover view, and the chosen USB drive; made when you change one of them |
| `games-<number>.bin` | the saved games list, one per USB drive; made again if you delete it |
| `cache/` | a game's code, only if it can't be read from the USB drive; emptied on the next launch |
| `pending.txt` | the game to start; not used with Stroopwafel, and deleted when the game starts |

### Choosing the USB drive

With several USB drives or partitions, press **+** and choose *USB drive* to see them all and pick the one to read games from. The choice is
remembered, also if you move the drive to another USB port. If that drive isn't connected, the app says so instead of
using another one.

**Automatic** (the default) uses the first FAT32 or NTFS partition that has a `wiiu/games` folder. Partitions in other formats
are listed but can't be used. The settings (**+**) also have *Search for USB drives*, for after connecting one, and *Read all games again*, which doesn't use the saved list.

The Wii U Menu doesn't like two USB drives being connected at once. Either connect the second one while the app is open
and unplug it before you go back to the menu, or swap drives and leave the setting on **Automatic**. Never unplug a drive
while a game is running from it.

### Wii U Menu shortcuts

Press **Y** on a game to put it on the Wii U Menu, and **Y** again to remove it. Shortcuts are files in
`sd:/wiiu/apps/WiiUUSBLoader/`: if the game is no longer on the drive, delete its file there.
A shortcut looks for its game on the drive chosen in the app.

Shortcuts work with both ways to install. Ones made before v0.12.0 need the `.wuhb` file in `sd:/wiiu/apps/`: remove and add
them again to use them with only the one-file version.

### Searching

Press **X** and type part of a game's name, with the buttons or the touch screen. Choose a result to go to that game.

### Cover art

Press **-** to switch between the list and the cover view. *Download cover art* in the settings (**+**) gets the art of all games at once. Hold left or right to scroll through the covers quickly. Box and disc art is downloaded once from
[GameTDB](https://www.gametdb.com/) and kept on the SD card, so it also works offline afterwards. You can add your own in
the same two folders:

```
sd:/wiiu/usbloader/art/
    covers/AKBE01.jpg    the full wrap (back, spine and front in one wide image) or only the front
    discs/AKBE01.png     the disc
```

- Name each image with the game's ID, which is shown under the game in the cover view. `.jpg` and `.png` both work.
- To replace an image, delete the old one and add yours. The app never overwrites or deletes art that's there, including
  art of games you remove.
- `.none` files mark art that GameTDB doesn't have. Your own image is used anyway; delete the file to search again, or press **X** on the download screen to search again for all of them.
- A game's folder and `.wua` copies share the same art.

**Without internet on the console:** download the *Covers* (`coverM`) and *Original Discs* (`discM`) zips for your region
from [GameTDB's Wii U downloads](https://www.gametdb.com/WiiU/Downloads). Open them and copy the images themselves, not
their folders, into `covers/` and `discs/`; there's nothing to rename. The zips only have front covers.

If you used v0.9.0, you can delete its old `sd:/wiiu/usbloader/covers/` folder.

## Building

You need [devkitPro](https://devkitpro.org/wiki/Getting_Started) and two libraries built from source.

1. **Install devkitPro.**
   - Windows: run the [devkitPro installer](https://github.com/devkitPro/installer/releases) and select Wii U
     development. Run the commands below in the **devkitPro MSYS2** shell it installs.
   - Linux / macOS: install [devkitPro pacman](https://devkitpro.org/wiki/devkitPro_pacman), use `sudo dkp-pacman`
     where it says `pacman` below, then open a new shell.
2. **Install the packages:**
   ```
   pacman -S --needed git wiiu-dev wiiu-sdl2 wiiu-sdl2_ttf wiiu-sdl2_image wiiu-curl
   ```
3. **Build and install libmocha** (not in pacman):
   ```
   git clone --depth 1 https://github.com/wiiu-env/libmocha.git
   cd libmocha && make && make install && cd ..
   ```
   On Linux / macOS, use `sudo -E make install` if `/opt/devkitpro` isn't writable.
4. **Build the app:**
   ```
   git clone -b stroopwafel https://github.com/sw684/WiiU-USB-Loader.git
   cd WiiU-USB-Loader && make
   ```
   This produces `WiiUUSBLoader.wuhb`, and the `.rpx` for [`5usbldr.ipx`](https://github.com/sw684/WiiU-USB-Loader-Stroopwafel#build). `libfat/` is built by the Makefile.

With Docker instead: `docker build . -t wiiuusbloader-builder`, then
`docker run --rm -v ${PWD}:/project wiiuusbloader-builder make`.

## Credits

- [Aroma](https://github.com/wiiu-env) (MochaPayload, ContentRedirectionModule, libmocha): Maschell and contributors
- Loadiine: dimok and contributors
- [Stroopwafel](https://github.com/StroopwafelCFW/stroopwafel): shinyquagsire23, jan-hofmeier and contributors. It loads the
  one-file version and provides the hooks it's built on
- `tools/bootLogoTex.tga` and `tools/bootMovie.h264`: Aroma's
  [homebrew_on_menu_plugin](https://github.com/wiiu-env/homebrew_on_menu_plugin) (GPL-3.0)
- libfat: Michael "Chishm" Chisholm and contributors
- Cover view and Wii U Menu shortcuts: [Ploggy](https://github.com/Ploggy). The shortcut code is adapted from
  [Maelle](https://github.com/michyprima/Maelle) by michyprima (GPLv3)
- Box and disc art: [GameTDB](https://www.gametdb.com/)

## License

GPL-3.0, see [LICENSE](LICENSE). `libfat/` keeps its own BSD-style license; the zstd decoder in `wua/` is under
[zstd's BSD license](wua/zstd-LICENSE).
