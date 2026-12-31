// USB disk access for libfat in the drive's own sector size (512 or 4096 bytes).
// libmocha's Mocha_usb_disc_interface always reads in 512-byte blocks, so a drive with 4K logical sectors (large
// external drives often present those, which lets MBR and FAT32 go past 2 TB) would be read at the wrong offsets.
// This is the same open/read code with a settable block size. usbListPartitions() picks the size that makes the
// partition's boot sector line up (usb_partition.c); usbDiscQuerySectorSize() asks IOSU first as a hint.
// Same file in the plugin and the launcher.
#include "usb_disc.h"
#include <coreinit/filesystem_fsa.h>
#include <coreinit/ios.h>
#include <malloc.h>
#include <mocha/fsa.h>
#include <mocha/mocha.h>
#include <stdio.h>
#include <string.h>

// coreinit's internal FSA request sender (same address libmocha uses)
#define __FSAShimSend ((FSError(*)(FSAShimBuffer *, uint32_t))(0x101C400 + 0x042d90))

static int sFsa = -1, sDev = -1;
static uint32_t sSectorSize = 512;
static char sDevPath[16]; // the open drive
static char sWanted[16];  // the drive to open, empty: the first one there is

uint32_t usbDiscSectorSize(void) { return sSectorSize; }

void usbDiscSetSectorSize(uint32_t size) {
    if (size >= 512 && size <= 4096 && (size & (size - 1)) == 0) sSectorSize = size;
}

const char *usbDiscDevicePath(void) { return sDevPath; }

static bool usb_shutdown(void);

void usbDiscSelect(const char *device) {
    usb_shutdown();
    snprintf(sWanted, sizeof sWanted, "%s", device ? device : "");
}

static bool usb_startup(void) {
    if (sDev >= 0) return true;
    if (sFsa < 0) {
        sFsa = IOS_Open("/dev/fsa", IOS_OPEN_READWRITE);
        if (sFsa < 0) return false;
        if (Mocha_UnlockFSClientEx(sFsa) != MOCHA_RESULT_SUCCESS) {
            IOS_Close(sFsa);
            sFsa = -1;
            return false;
        }
    }
    for (int i = 1; i <= USB_DISC_MAX && sDev < 0; i++) {
        char dev[16];
        int32_t h = -1;
        snprintf(dev, sizeof dev, "/dev/usb%02d", i);
        if (sWanted[0] && strcmp(sWanted, dev) != 0) continue;
        if (FSAEx_RawOpenEx(sFsa, dev, &h) >= 0) {
            sDev = h;
            strcpy(sDevPath, dev);
        }
    }
    if (sDev < 0) {
        IOS_Close(sFsa);
        sFsa = -1;
    }
    return sDev >= 0;
}

static bool usb_isInserted(void) { return sFsa >= 0 && sDev >= 0; }

static bool usb_clearStatus(void) { return true; }

static bool usb_shutdown(void) {
    if (!usb_isInserted()) return false;
    FSAEx_RawCloseEx(sFsa, sDev);
    IOS_Close(sFsa);
    sDev = sFsa = -1;
    return true;
}

uint32_t gUsbDiscReads;

static bool usb_readSectors(uint32_t sector, uint32_t numSectors, void *buffer) {
    gUsbDiscReads++;
    return usb_isInserted() && FSAEx_RawReadEx(sFsa, buffer, sSectorSize, numSectors, sector, sDev) >= 0;
}

bool usbDiscRead(uint64_t sector, uint32_t count, void *buf) {
    gUsbDiscReads++;
    return usb_isInserted() && FSAEx_RawReadEx(sFsa, buf, sSectorSize, count, sector, sDev) >= 0;
}

static bool usb_writeSectors(uint32_t sector, uint32_t numSectors, const void *buffer) {
    return usb_isInserted() && FSAEx_RawWriteEx(sFsa, buffer, sSectorSize, numSectors, sector, sDev) >= 0;
}

// Asks IOSU for the drive's sector size (FSA device info). Returns 0 if it can't tell; the caller still checks the
// answer against the partition's boot sector.
uint32_t usbDiscQuerySectorSize(void) {
    if (!usb_startup()) return 0;
    FSAShimBuffer *shim = (FSAShimBuffer *) memalign(0x40, sizeof(FSAShimBuffer));
    if (!shim) return 0;
    memset(shim, 0, sizeof *shim);
    shim->clientHandle   = sFsa;
    shim->command        = FSA_COMMAND_GET_INFO_BY_QUERY;
    shim->ipcReqType     = FSA_IPC_REQUEST_IOCTL;
    shim->response.word0 = 0xFFFFFFFF;
    strncpy(shim->request.getInfoByQuery.path, sDevPath, sizeof shim->request.getInfoByQuery.path - 1);
    shim->request.getInfoByQuery.type = FSA_QUERY_INFO_DEVICE_INFO;
    uint32_t size = 0;
    if (__FSAShimSend(shim, 0) >= 0) size = shim->response.getInfoByQuery.deviceInfo.deviceSectorSize;
    free(shim);
    return size;
}

const DISC_INTERFACE UsbLdr_usb_disc_interface = {
        DEVICE_TYPE_WII_U_USB,
        FEATURE_MEDIUM_CANREAD | FEATURE_MEDIUM_CANWRITE | FEATURE_WII_U_USB,
        usb_startup,
        usb_isInserted,
        usb_readSectors,
        usb_writeSectors,
        usb_clearStatus,
        usb_shutdown};
