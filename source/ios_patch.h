// The part of the loader that runs in IOSU: the protocol between the app and ios/patch.c, and its installer.
#pragma once
#include <stddef.h>
#include <stdint.h>

// Commands for /dev/mcp, ioctl 100 (Mocha's). The first two are the same as in our Mocha fork (up to v0.9.2).
#define IPC_CUSTOM_USBLDR_SET_CODE_DIR 0xE0
#define IPC_CUSTOM_USBLDR_SET_CODE_MAP 0xE1
#define IPC_USBLDR_PATCH_VERSION       0xE2 // reply: IOSPATCH_MAGIC, IOSPATCH_VERSION

typedef struct __attribute((packed)) {
    char codeDir[256]; // relative to the SD card's root, or USBLDR_MAP_CODEDIR
    char rpxName[64];  // e.g. "Kinopio.rpx"
} USBLDRCodeDirInfo;

// Sent after USBLDRCodeDirInfo: the game's cos.xml memory values, which the host gets instead of the homebrew boost
// (Donkey Kong and Mario Kart 8 ran out of memory with the boost).
#define USBLDR_COS_MAGIC 0x434F5331 // "COS1"
typedef struct __attribute((packed)) {
    uint32_t magic;
    uint32_t max_size, avail_size, codegen_size, codegen_core, max_codesize, overlay_arena;
    uint32_t num_workarea_heap_blocks, num_codearea_heap_blocks;
    uint32_t default_stack_size[3], default_redzone_size[3], exception_stack_size[3];
    uint32_t sdk_version; // app.xml <sdk_version> (decimal)
} USBLDRCosValues;
// Sent after USBLDRCosValues (which has no magic if there are none): the rest of cos.xml's argstr, after the .rpx, as text.
// Some games need it: Just Dance 4 only loads its game logic with "JD4.BF /cpp /binload/fe". An older plugin ignores it.
#define USBLDR_ARGS_MAX 1024

// Sent before USBLDRCodeDirInfo: where the code files lie on the USB drive, so they are read from there and nothing is
// copied to the SD card. Reply: USBLDR_MAP_MAGIC, then a checksum per file.
#define USBLDR_MAP_MAGIC   0x4D415031 // "MAP1"
#define USBLDR_MAP_CODEDIR "@usb"     // as codeDir: use the map instead of a folder on the SD card
typedef struct __attribute((packed)) {
    uint32_t magic, sectorSize, fileCount, extentCount;
    char device[16]; // "/dev/usb01"
} USBLDRMapHeader; // then fileCount USBLDRMapFile, then extentCount USBLDRMapExtent
typedef struct __attribute((packed)) {
    char name[64];
    uint32_t size, firstExtent, extentCount;
} USBLDRMapFile;
typedef struct __attribute((packed)) {
    uint32_t fileOffset, sector, sectors; // fileOffset in bytes, sector from the start of the drive
} USBLDRMapExtent;

#define IOSPATCH_STR2(x) #x
#define IOSPATCH_STR(x)  IOSPATCH_STR2(x)
#define IOSPATCH_MAGIC   0x55534C50 // "USLP"
#define IOSPATCH_VERSION 2          // raise it with every change to ios/patch.c
enum { IOSPATCH_LOADFILE, IOSPATCH_IOCTL100, IOSPATCH_READCOS, IOSPATCH_TAIL, IOSPATCH_HOOKS };
typedef struct {
    uint32_t magic, version;
    uint32_t entry[IOSPATCH_HOOKS]; // offsets in the image
    uint32_t orig[IOSPATCH_HOOKS];  // filled in by the installer: what each hook called before
} IosPatchHeader;

// The same code as a Stroopwafel plugin (5usbldr.ipx) has its own device, which takes the same commands
#define USBLDR_WAFEL_DEVICE  "/dev/usbldr"
#define USBLDR_WAFEL_MAGIC   0x55534C57 // "USLW"
#define USBLDR_WAFEL_VERSION 2
// Reply to IPC_USBLDR_PATCH_VERSION there: magic, version, size and checksum of the packed Aroma plugin
#define IPC_USBLDR_GET_AROMA_PLUGIN 0xE3 // then the offset; replies with that part and returns its length
// The app's note about the game it starts, for the Aroma plugin in the game's process: the text of pending.txt (launchGame).
// It's kept in memory until it's asked for, once.
#define IPC_USBLDR_SET_LAUNCH  0xE4 // then the text; without text there's no note anymore
#define IPC_USBLDR_TAKE_LAUNCH 0xE5 // replies with the text and returns its length, 0 if there's none
#define USBLDR_LAUNCH_MAX      1024

// Opens the device that takes the commands: the Stroopwafel plugin's if it's there, else Mocha's. < 0: error
int iosPatchOpen(void);

// Gives the Stroopwafel plugin the note for the Aroma plugin (NULL: takes it back). < 0: it isn't there or is too old
int iosPatchSetLaunch(const char *text);

// Puts the code into IOSU, unless it's there already. Needs Mocha_InitLibrary. Returns 0, or -1 and the reason in err.
int iosPatchInstall(char *err, size_t errSize);
