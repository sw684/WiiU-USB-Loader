// See ntfs_dev.h. In the plugin these functions run on game threads: no logging and no stdio here.
#include "ntfs_dev.h"
#include "ntfs.h"
#include "usb_disc.h"
#include <coreinit/cache.h>
#include <coreinit/mutex.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

typedef struct {
    devoptab_t dev; // first: AddDevice keeps a pointer to it
    char name[10];
    NtfsVolume *v;
    uint32_t sectorSize, start;
    OSMutex lock;
} Mount;

typedef struct { Mount *m; NtfsData data; uint64_t record, pos; } File;
typedef struct { Mount *m; NtfsDir dir; } Dir;

static Mount *mountOf(const char *path) {
    const devoptab_t *d = GetDeviceOpTab(path);
    return ntfsIsDevice(d) ? (Mount *) d->deviceData : NULL;
}

static const char *inside(const char *path) {
    const char *c = strchr(path, ':');
    return c ? c + 1 : path;
}

static struct timespec toTime(uint64_t t) { // from 100 ns since 1601
    const uint64_t epoch = 116444736000000000ull;
    t = t > epoch ? t - epoch : 0;
    return (struct timespec){(time_t) (t / 10000000), (long) (t % 10000000 * 100)};
}

static void fillStat(const Mount *m, const NtfsEntry *e, struct stat *st) {
    memset(st, 0, sizeof *st);
    st->st_ino     = (ino_t) e->record;
    st->st_nlink   = 1;
    st->st_mode    = e->isDir ? S_IFDIR | 0555 : S_IFREG | 0444;
    st->st_size    = (off_t) e->size;
    st->st_blksize = ntfsClusterSize(m->v);
    st->st_blocks  = (e->size + 511) / 512;
    st->st_mtim    = toTime(e->modified);
    st->st_ctim    = toTime(e->changed);
}

static int bad(struct _reent *r, int e) { r->_errno = e; return -1; }

static int devOpen(struct _reent *r, void *fileStruct, const char *path, int flags, int mode) {
    (void) mode;
    Mount *m = mountOf(path);
    if (!m) return bad(r, ENODEV);
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC))) return bad(r, EROFS);
    File *f = fileStruct;
    memset(f, 0, sizeof *f);
    f->m = m;
    NtfsEntry e;
    OSLockMutex(&m->lock);
    int res = ntfsFind(m->v, inside(path), &e);
    if (!res) res = e.isDir ? -EISDIR : ntfsOpenFile(m->v, e.record, &f->data);
    OSUnlockMutex(&m->lock);
    f->record = e.record;
    return res ? bad(r, -res) : 0;
}

static int devClose(struct _reent *r, void *fd) {
    (void) r;
    File *f = fd;
    OSLockMutex(&f->m->lock);
    ntfsCloseFile(f->m->v, &f->data);
    OSUnlockMutex(&f->m->lock);
    return 0;
}

static ssize_t devRead(struct _reent *r, void *fd, char *ptr, size_t len) {
    File *f = fd;
    if (len > 0x7FFFFFFF) len = 0x7FFFFFFF;
    OSLockMutex(&f->m->lock);
    const int64_t got = ntfsRead(f->m->v, &f->data, f->pos, ptr, len);
    if (got > 0) f->pos += (uint64_t) got;
    OSUnlockMutex(&f->m->lock);
    if (got < 0) return bad(r, (int) -got);
    // Parts may have been copied by the CPU and still be only in its cache; games let the GPU or DSP read the buffer.
    if (got > 0) DCFlushRange(ptr, (uint32_t) got);
    return (ssize_t) got;
}

static off_t devSeek(struct _reent *r, void *fd, off_t pos, int dir) {
    File *f            = fd;
    const int64_t base = dir == SEEK_SET ? 0 : dir == SEEK_CUR ? (int64_t) f->pos : dir == SEEK_END ? (int64_t) f->data.size : -1;
    if (base < 0 || base + pos < 0) return bad(r, EINVAL);
    f->pos = (uint64_t) (base + pos);
    return (off_t) f->pos;
}

static int devFstat(struct _reent *r, void *fd, struct stat *st) {
    (void) r;
    const File *f = fd;
    fillStat(f->m, &(NtfsEntry){f->record, f->data.size, false, 0, 0}, st);
    return 0;
}

static int devStat(struct _reent *r, const char *path, struct stat *st) {
    Mount *m = mountOf(path);
    if (!m) return bad(r, ENODEV);
    NtfsEntry e;
    OSLockMutex(&m->lock);
    const int res = ntfsStat(m->v, inside(path), &e);
    OSUnlockMutex(&m->lock);
    if (res) return bad(r, -res);
    fillStat(m, &e, st);
    return 0;
}

static DIR_ITER *devDirOpen(struct _reent *r, DIR_ITER *state, const char *path) {
    Mount *m = mountOf(path);
    if (!m) { r->_errno = ENODEV; return NULL; }
    Dir *d = state->dirStruct;
    d->m   = m;
    NtfsEntry e;
    OSLockMutex(&m->lock);
    int res = ntfsFind(m->v, inside(path), &e);
    if (!res) res = e.isDir ? ntfsOpenDir(m->v, e.record, &d->dir) : -ENOTDIR;
    OSUnlockMutex(&m->lock);
    if (res) { r->_errno = -res; return NULL; }
    return state;
}

static int devDirReset(struct _reent *r, DIR_ITER *state) {
    (void) r;
    ntfsRewindDir(&((Dir *) state->dirStruct)->dir);
    return 0;
}

static int devDirNext(struct _reent *r, DIR_ITER *state, char *filename, struct stat *st) {
    Dir *d = state->dirStruct;
    NtfsEntry e;
    OSLockMutex(&d->m->lock);
    const int res = ntfsNextEntry(d->m->v, &d->dir, filename, NAME_MAX + 1, &e);
    OSUnlockMutex(&d->m->lock);
    if (res <= 0) return bad(r, res ? -res : ENOENT); // the end is ENOENT: ContentRedirection turns errno 0 into EIO
    if (st) fillStat(d->m, &e, st);
    return 0;
}

static int devDirClose(struct _reent *r, DIR_ITER *state) {
    (void) r;
    Dir *d = state->dirStruct;
    OSLockMutex(&d->m->lock);
    ntfsCloseDir(d->m->v, &d->dir);
    OSUnlockMutex(&d->m->lock);
    return 0;
}

static int devStatvfs(struct _reent *r, const char *path, struct statvfs *buf) {
    Mount *m = mountOf(path);
    if (!m) return bad(r, ENODEV);
    memset(buf, 0, sizeof *buf); // no free space: it can't be written to
    buf->f_bsize = buf->f_frsize = ntfsClusterSize(m->v);
    buf->f_blocks                = (fsblkcnt_t) ntfsClusters(m->v);
    buf->f_flag                  = ST_RDONLY;
    buf->f_namemax               = NAME_MAX;
    return 0;
}

static ssize_t devWrite(struct _reent *r, void *fd, const char *ptr, size_t len) { (void) fd; (void) ptr; (void) len; return bad(r, EROFS); }
static int devRo1(struct _reent *r, const char *a) { (void) a; return bad(r, EROFS); }
static int devRo2(struct _reent *r, const char *a, const char *b) { (void) a; (void) b; return bad(r, EROFS); }
static int devMkdir(struct _reent *r, const char *a, int mode) { (void) a; (void) mode; return bad(r, EROFS); }
static int devChdir(struct _reent *r, const char *a) { (void) a; return bad(r, ENOSYS); }
static int devFtruncate(struct _reent *r, void *fd, off_t len) { (void) fd; (void) len; return bad(r, EROFS); }
static int devFsync(struct _reent *r, void *fd) { (void) r; (void) fd; return 0; }

bool ntfsIsDevice(const devoptab_t *dev) { return dev && dev->open_r == devOpen; }

static bool withColon(const char *name, char *out) { // FindDevice needs it: without, it gives the default device
    const size_t n = strcspn(name, ":");
    if (!n || n > 8) return false;
    memcpy(out, name, n);
    strcpy(out + n, ":");
    return true;
}

bool ntfsMount(const char *name, uint32_t start, uint32_t sectorSize, uint32_t cachePages) {
    char dev[10];
    if (!withColon(name, dev) || FindDevice(dev) >= 0) return false;
    Mount *m = memalign(0x40, sizeof *m);
    if (!m) return false;
    memset(m, 0, sizeof *m);
    m->v = ntfsOpenVolume(usbDiscRead, start, sectorSize, cachePages);
    if (!m->v) { free(m); return false; }
    OSInitMutex(&m->lock);
    m->start      = start;
    m->sectorSize = sectorSize;
    memcpy(m->name, dev, strlen(dev) - 1);
    m->dev = (devoptab_t){
            .name = m->name, .structSize = sizeof(File), .open_r = devOpen, .close_r = devClose, .write_r = devWrite, .read_r = devRead,
            .seek_r = devSeek, .fstat_r = devFstat, .stat_r = devStat, .link_r = devRo2, .unlink_r = devRo1, .chdir_r = devChdir,
            .rename_r = devRo2, .mkdir_r = devMkdir, .dirStateSize = sizeof(Dir), .diropen_r = devDirOpen, .dirreset_r = devDirReset,
            .dirnext_r = devDirNext, .dirclose_r = devDirClose, .statvfs_r = devStatvfs, .ftruncate_r = devFtruncate,
            .fsync_r = devFsync, .deviceData = m, .rmdir_r = devRo1, .lstat_r = devStat};
    if (AddDevice(&m->dev) < 0) { ntfsCloseVolume(m->v); free(m); return false; }
    return true;
}

bool ntfsUnmount(const char *name) {
    char dev[10];
    if (!withColon(name, dev) || FindDevice(dev) < 0) return false;
    Mount *m = mountOf(dev);
    if (!m) return false;
    RemoveDevice(dev);
    ntfsCloseVolume(m->v);
    free(m);
    return true;
}

int ntfsFreeSpace(const char *name, const uint64_t *bytes, uint32_t *sector, int n) {
    char dev[10];
    if (!withColon(name, dev) || FindDevice(dev) < 0) return -ENODEV;
    Mount *m = mountOf(dev);
    if (!m) return -ENODEV;
    const uint32_t cluster = ntfsClusterSize(m->v), spc = cluster / m->sectorSize;
    uint64_t end = (0xFFFFFFFFu - (uint64_t) m->start) / spc; // the code map has 32-bit sectors
    if (end > ntfsClusters(m->v)) end = ntfsClusters(m->v);
    OSLockMutex(&m->lock);
    int e = ntfsCheckFree(m->v);
    // Near the end first: usually empty, so found quickly, and away from where Windows puts new files
    for (int pass = 0; pass < 2; pass++) {
        uint64_t at = pass ? 0 : end / 8 * 7;
        if (pass && e != -ENOSPC) break;
        if (pass) e = 0;
        for (int i = 0; !e && i < n; i++) {
            const uint64_t count = (bytes[i] + cluster - 1) / cluster;
            e = ntfsFindFree(m->v, count, end, &at);
            if (e) break;
            sector[i] = m->start + (uint32_t) (at * spc);
            at += count;
        }
    }
    OSUnlockMutex(&m->lock);
    return e;
}

int ntfsFileExtents(void *fileStruct, FAT_EXTENT *out, int maxExtents, uint32_t *bytesPerSector) {
    const File *f = fileStruct;
    const uint32_t ss = f->m->sectorSize, spc = ntfsClusterSize(f->m->v) / ss;
    const uint64_t need = (f->data.size + ss - 1) / ss; // sectors
    uint64_t done = 0;
    int n         = 0;
    if (f->data.resident || f->data.valid < f->data.size) return -1;
    for (int i = 0; i < f->data.runCount && done < need; i++) {
        const NtfsRun *r = &f->data.runs[i];
        uint64_t count   = r->count * spc;
        if (r->lcn < 0 || n == maxExtents) return -1;
        if (count > need - done) count = need - done;
        out[n].fileOffset = done * ss;
        out[n].sector     = f->m->start + (uint64_t) r->lcn * spc;
        out[n++].sectors  = count;
        done += count;
    }
    if (bytesPerSector) *bytesPerSector = ss;
    return done == need ? n : -1;
}
