// Read-only NTFS: finds files and folders, reads them, lists folders. There is no code here that writes.
// Portable C (also built on the PC for tests). Not thread-safe: ntfs_dev.c locks. Functions return 0 or more on
// success and a negative errno on failure.
// Not supported: files compressed or encrypted by Windows, and links (-ENOTSUP when opened).
// Same file in the plugin and the launcher.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef bool (*NtfsReadFn)(uint64_t sector, uint32_t count, void *buf); // buf: 64-byte aligned
typedef struct NtfsVolume NtfsVolume;

typedef struct {
    uint64_t vcn, count; // clusters of the file
    int64_t lcn;         // where they are on the volume, -1: a hole (zeros)
} NtfsRun;

typedef struct {       // one attribute: a file's data, or a part of a folder's index
    uint8_t *resident; // the data itself if it's kept in the file's record, else NULL
    NtfsRun *runs;
    int runCount, runCap;
    uint64_t size, valid; // bytes; from valid on the content is zeros
    uint16_t flags;
} NtfsData;

typedef struct {
    uint64_t record;
    uint64_t size;
    bool isDir;
    uint64_t modified, changed; // as the folder has them, in 100 ns since 1601; changed: anything about the file, also a rename
} NtfsEntry;

typedef struct {
    NtfsData root, blocks, bitmap;
    uint8_t *buf;     // the index block being listed
    int64_t block;    // -1: the root
    uint32_t pos, end; // in buf or root
    bool done;
} NtfsDir;

// start: the volume's first sector. cachePages: pages of 32 KB. NULL if it isn't a usable NTFS volume.
NtfsVolume *ntfsOpenVolume(NtfsReadFn read, uint64_t start, uint32_t sectorSize, uint32_t cachePages);
void ntfsCloseVolume(NtfsVolume *v); // frees everything, open files and folders too
void ntfsLabel(NtfsVolume *v, char *out, int size); // UTF-8, or empty
uint32_t ntfsClusterSize(const NtfsVolume *v);
uint64_t ntfsClusters(const NtfsVolume *v);

int ntfsFind(NtfsVolume *v, const char *path, NtfsEntry *out); // UTF-8, '/' between names, upper/lower case ignored
int ntfsStat(NtfsVolume *v, const char *path, NtfsEntry *out); // like ntfsFind, with the size
int ntfsOpenFile(NtfsVolume *v, uint64_t record, NtfsData *f);
void ntfsCloseFile(NtfsVolume *v, NtfsData *f);
int64_t ntfsRead(NtfsVolume *v, const NtfsData *f, uint64_t offset, void *buf, uint32_t size); // bytes read, 0 at the end

// Free space, for data that only has to last until the next launch: it isn't marked as used, so Windows is free to use it
// again. ntfsCheckFree: 0 if the list of free clusters can be relied on, else -EBUSY (Windows didn't finish with the
// drive: not removed safely, or damaged) or another error. Call it first, once per mount.
int ntfsCheckFree(NtfsVolume *v);
// Finds count free clusters in a row at or after *cluster and before end. Sets *cluster. -ENOSPC if there are none.
int ntfsFindFree(NtfsVolume *v, uint64_t count, uint64_t end, uint64_t *cluster);

int ntfsOpenDir(NtfsVolume *v, uint64_t record, NtfsDir *d);
void ntfsRewindDir(NtfsDir *d);
int ntfsNextEntry(NtfsVolume *v, NtfsDir *d, char *name, int nameSize, NtfsEntry *out); // 1, or 0 at the end
void ntfsCloseDir(NtfsVolume *v, NtfsDir *d);

#ifdef __cplusplus
}
#endif
