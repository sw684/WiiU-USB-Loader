#pragma once
#include <fat.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/iosupport.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { USB_FS_OTHER, USB_FS_FAT, USB_FS_EXFAT, USB_FS_NTFS };
#define USB_MAX_PARTITIONS 32
#define USB_PARTITION_TEXT 64

typedef struct {
    char device[16];     // "/dev/usb01"
    uint32_t sectorSize; // 512 or 4096
    uint32_t start;      // first sector
    uint64_t total;      // sectors, 0: unknown
    uint32_t serial;     // the file system's serial number (FAT and NTFS)
    int number;          // 1, 2, ... on its drive; 0: the whole drive is one file system
    int fs;              // USB_FS_...: see usbUsable
    int hasGames;        // it has a wiiu/games folder (FAT32 and NTFS)
    char label[12];      // volume label, or empty
} UsbPartition;

// Whether it can be mounted: FAT, or NTFS (read-only).
bool usbUsable(const UsbPartition *p);
// Lists the partitions of every connected USB drive. Only reads: nothing is mounted. A drive with nothing recognized on
// it gets one entry (USB_FS_OTHER). Closes the drive that's open, so unmount first.
int usbListPartitions(UsbPartition *out, int max);
// The partition automatic detection uses: the first usable one with a wiiu/games folder, or else the first usable one. -1: none.
int usbAutoPartition(const UsbPartition *list, int count);
// The entry that is the same partition as p, also when its drive is on another port now. -1: not connected.
int usbFindPartition(const UsbPartition *list, int count, const UsbPartition *p);
// A partition as text without spaces, for settings and pending.txt.
void usbPartitionToText(const UsbPartition *p, char *out, int size); // size: USB_PARTITION_TEXT
bool usbPartitionFromText(const char *text, UsbPartition *p);
// Mounts it with libfat or ntfs_dev.h. Cache: cachePages pages of 32 KB. Closes the drive again on failure.
bool usbMountPartition(const char *name, const UsbPartition *p, uint32_t cachePages);
// Mounts the partition given as text, or the automatic choice if text is empty. Fails if the given one isn't connected.
bool usbMountText(const char *name, const char *text, uint32_t cachePages);
void usbUnmount(const char *name); // writes what libfat still has to write; doesn't close the drive
void usbForget(const char *name);  // drops a mount left over from a process that has ended (fatForget)
// Where an open file's data is on the drive (fatFileExtents), for either file system. -1: can't be told.
int usbFileExtents(const devoptab_t *dev, void *fileStruct, FAT_EXTENT *out, int max, uint32_t *bytesPerSector);
#ifdef __cplusplus
}
#endif
