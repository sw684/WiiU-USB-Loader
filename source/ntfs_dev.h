// A read-only NTFS partition as a newlib device ("usb:/..."), next to libfat's. Same file in the plugin and the launcher.
#pragma once
#include <fat.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/iosupport.h>
#ifdef __cplusplus
extern "C" {
#endif
// Reads through usb_disc.h: the drive must be open and its sector size set. Allocates, so main thread only.
bool ntfsMount(const char *name, uint32_t startSector, uint32_t sectorSize, uint32_t cachePages);
// Frees the mount and everything it had open, without using the drive. Returns false if name isn't an NTFS mount.
bool ntfsUnmount(const char *name);
bool ntfsIsDevice(const devoptab_t *dev);
// Like fatFileExtents, for a file opened on an NTFS mount. -1 also if parts of it aren't on the drive (holes).
// Finds free space for each of n pieces of data (each in one stretch, below sector 2^32) and gives their first sectors on
// the drive. Nothing marks it as used: see ntfsCheckFree. Returns 0 or a negative errno.
int ntfsFreeSpace(const char *name, const uint64_t *bytes, uint32_t *sector, int n);
int ntfsFileExtents(void *fileStruct, FAT_EXTENT *out, int maxExtents, uint32_t *bytesPerSector);
#ifdef __cplusplus
}
#endif
