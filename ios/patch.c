// Code that runs inside IOSU's MCP process (ARM, big endian). The app copies it there while the console is running and
// points stock Mocha's hooks at it (source/ios_patch.c), so no modified 00_mocha.rpx is needed. It serves a game's .rpx
// and .rpl files to the app that hosts it, and gives that app the game's memory layout. Everything else is passed on to
// Mocha. It lives in memory only and is gone after a reboot.
//
// It must work at any address: everything is static, and system functions are called through constant addresses. The
// addresses are those of the last system version's MCP (OSv10 1.1.10 / firmware 5.5.x), the same that Mocha uses.
// Build: make -C ios (needs devkitARM), which writes source/ios_patch_bin.h.
#include "../source/ios_patch.h"
#include <stdbool.h>

typedef struct __attribute__((packed)) {
    uint32_t command, result, fd, flags, client_cpu, client_pid;
    uint64_t client_gid;
    uint32_t server_handle;
    uint32_t ioctl;
    uint32_t *in;
    uint32_t in_len;
    uint32_t *io;
    uint32_t io_len;
} Msg;

typedef struct {
    uint8_t unk[0x10];
    uint32_t pos, type, cafe_pid;
    uint8_t unk2[0xC];
    char name[0x40];
} LoadRequest;
enum { LOAD_FILE_PROCESS_CODE = 0 };

typedef struct __attribute__((packed)) {
    uint8_t unk[0x0C];
    uint64_t titleId;
    uint8_t unk2[0x111C - 0x14];
    uint32_t max_size, avail_size, codegen_size, codegen_core, max_codesize, overlay_arena, workarea_blocks, codearea_blocks;
    struct __attribute__((packed)) { uint32_t group; uint64_t mask; } permissions[19];
    uint32_t stack[3], redzone[3], exception_stack[3];
    uint32_t sdkVersion;
} TitleInfo;
_Static_assert(__builtin_offsetof(LoadRequest, name) == 0x28, "LoadRequest");
_Static_assert(__builtin_offsetof(TitleInfo, max_size) == 0x111C && __builtin_offsetof(TitleInfo, permissions) == 0x113C &&
               __builtin_offsetof(TitleInfo, stack) == 0x1220 && __builtin_offsetof(TitleInfo, sdkVersion) == 0x1244, "TitleInfo");

typedef struct { void *ptr; uint32_t len, paddr; } Vec;

// ---- entry points and state

__attribute__((used)) static int loadFile(Msg *msg);
__attribute__((used)) static int ioctl100(Msg *msg);
__attribute__((used)) static int readCos(uint32_t a, uint32_t b, TitleInfo *info);
__attribute__((used)) static int prepareTail(uint32_t a, uint32_t b, uint32_t c, uint32_t d);

// First in the image. The app fills in orig: where each hook went before.
extern IosPatchHeader gHead __attribute__((visibility("hidden")));
__asm__(".section .head,\"aw\"\n.global gHead\n.hidden gHead\ngHead:\n"
        ".word " IOSPATCH_STR(IOSPATCH_MAGIC) ", " IOSPATCH_STR(IOSPATCH_VERSION) "\n"
        ".word loadFile - gHead, ioctl100 - gHead, readCos - gHead, prepareTail - gHead\n"
        ".word 0, 0, 0, 0\n.text\n");

// IOSU can reload while the console runs. Mocha carries its own code area over, and this code with it, but memory from the
// heap is gone. The last word of Mocha's .bss area, which it doesn't use, is cleared then: that's how to tell.
#define BOOT_MARK (*(volatile uint32_t *) 0x050BFFFC)

static struct {
    bool armed, started, served; // set for a game; an app has started since; that app's main file came from here
    bool cosValid;
    USBLDRCodeDirInfo dir;
    USBLDRCosValues cos;
    USBLDRMapHeader *map;
} S;

// ---- system calls and functions

#define SVC(name, word, ret, ...) __attribute__((naked, noinline)) static ret name(__VA_ARGS__) { __asm__(".word " #word "\nbx lr"); }
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wreturn-type"
SVC(svcAlloc, 0xE7F027F0, void *, uint32_t heap, uint32_t size)
SVC(svcAllocAlign, 0xE7F028F0, void *, uint32_t heap, uint32_t size, uint32_t align)
SVC(svcFree, 0xE7F029F0, void, uint32_t heap, void *p)
SVC(svcOpen, 0xE7F033F0, int, const char *name, int mode)
SVC(svcClose, 0xE7F034F0, int, int fd)
SVC(svcIoctl, 0xE7F038F0, int, int fd, uint32_t req, void *in, uint32_t inLen, void *out, uint32_t outLen)
SVC(svcIoctlv, 0xE7F039F0, int, int fd, uint32_t req, uint32_t nIn, uint32_t nOut, Vec *v)
#define HEAP 0xCAFF

#define LOG(fmt, ...) ((int (*)(const char *, ...)) 0x0503dcc0)("[usbloadiine] " fmt "\n", ##__VA_ARGS__)
#define doLoadFile ((int (*)(const char *, const char *, void *, uint32_t, uint32_t, int *, uint32_t)) (0x05017248 + 1))

// The compiler may call these two by itself
void *memcpy(void *d, const void *s, size_t n) {
    uint8_t *a = d;
    const uint8_t *b = s;
    while (n--) *a++ = *b++;
    return d;
}
void *memset(void *d, int v, size_t n) {
    uint8_t *a = d;
    while (n--) *a++ = (uint8_t) v;
    return d;
}
static uint32_t length(const char *s) {
    uint32_t n = 0;
    while (s[n]) n++;
    return n;
}
static bool startsWith(const char *s, const char *with) {
    while (*with) if (*s++ != *with++) return false;
    return true;
}
static bool endsWith(const char *s, const char *with) {
    uint32_t a = length(s), b = length(with);
    return a >= b && startsWith(s + a - b, with);
}
static uint32_t append(char *out, uint32_t at, uint32_t size, const char *s) {
    while (*s && at + 1 < size) out[at++] = *s++;
    out[at] = 0;
    return at;
}

// ---- /dev/fsa

typedef union {
    uint8_t b[0x828];
    uint32_t w[0x828 / 4];
} Fsa;
#define OUT(f) (&(f)->w[0x520 / 4])

static Fsa *fsaBuf(void) {
    Fsa *f = svcAlloc(HEAP, sizeof(Fsa));
    if (f) memset(f, 0, sizeof *f);
    return f;
}
static int fsaVec(int fd, Fsa *f, uint32_t req, uint32_t nIn, uint32_t nOut, void *data, uint32_t len) {
    Vec *v = (Vec *) &f->b[0x7C0];
    v[0]   = (Vec){f, 0x520, 0};
    v[1]   = (Vec){data, len, 0};
    v[2]   = (Vec){OUT(f), 0x293, 0};
    return svcIoctlv(fd, req, nIn, nOut, v);
}
static void sdMount(const char *at, bool mount) {
    int fd = svcOpen("/dev/fsa", 0);
    if (fd < 0) return;
    Fsa *f = fsaBuf();
    if (f && mount) {
        append((char *) &f->b[4], 0, 0x27F, "/dev/sdcard01");
        append((char *) &f->b[0x284], 0, 0x27F, at);
        f->w[0x504 / 4] = 2;
        fsaVec(fd, f, 0x01, 2, 1, NULL, 0);
    } else if (f) {
        append((char *) &f->b[4], 0, 0x27F, at);
        f->w[0x284 / 4] = 0x80000002;
        svcIoctl(fd, 0x02, f, 0x520, OUT(f), 0x293);
    }
    if (f) svcFree(HEAP, f);
    svcClose(fd);
}
static int rawOpen(int fd, const char *device, int *handle) {
    Fsa *f = fsaBuf();
    if (!f) return -1;
    append((char *) &f->b[4], 0, 0x27F, device);
    int res = svcIoctl(fd, 0x6A, f, 0x520, OUT(f), 0x293);
    *handle = (int) OUT(f)[1];
    svcFree(HEAP, f);
    return res;
}
static void rawClose(int fd, int handle) {
    Fsa *f = fsaBuf();
    if (!f) return;
    f->w[1] = (uint32_t) handle;
    svcIoctl(fd, 0x6D, f, 0x520, OUT(f), 0x293);
    svcFree(HEAP, f);
}
static int rawRead(int fd, void *data, uint32_t size, uint32_t count, uint32_t sector, int handle) {
    Fsa *f = fsaBuf();
    if (!f) return -1;
    f->w[0x0C / 4] = sector;
    f->w[0x10 / 4] = count;
    f->w[0x14 / 4] = size;
    f->w[0x18 / 4] = (uint32_t) handle;
    int res        = fsaVec(fd, f, 0x6B, 1, 2, data, size * count);
    svcFree(HEAP, f);
    return res;
}

// ---- the code map: files read straight from the sectors of the USB drive (FAT32, which IOSU can't mount there)

static void mapFree(void) {
    if (S.map) svcFree(HEAP, S.map);
    S.map = NULL;
}
static char lower(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

// FAT32 names don't distinguish upper and lower case
static const USBLDRMapFile *mapFind(const char *name) {
    const USBLDRMapFile *f = (const USBLDRMapFile *) (S.map + 1);
    for (uint32_t i = 0; i < S.map->fileCount; i++) {
        uint32_t k = 0;
        while (k < sizeof f[i].name && f[i].name[k] && lower(f[i].name[k]) == lower(name[k])) k++;
        if (k < sizeof f[i].name && !f[i].name[k] && !name[k]) return &f[i];
    }
    return NULL;
}

// Reads up to len bytes at pos (both multiples of the sector size) with the drive already open. Whole sectors are read, so
// bytes after the end of the file may be written to out, never past len. Returns the bytes of the file read.
static int mapRead(int fsa, int dev, const USBLDRMapFile *f, uint32_t pos, uint8_t *out, uint32_t len) {
    const USBLDRMapExtent *e = (const USBLDRMapExtent *) ((const USBLDRMapFile *) (S.map + 1) + S.map->fileCount) + f->firstExtent;
    uint32_t shift = 9;
    while ((1u << shift) < S.map->sectorSize) shift++;
    if (pos >= f->size) return 0;
    if ((pos | len) & ((1u << shift) - 1)) return -1;
    uint32_t want = f->size - pos < len ? f->size - pos : len, i = 0;
    for (uint32_t done = 0; done < want;) {
        uint32_t sector = (pos + done) >> shift;
        while (i < f->extentCount && sector >= (e[i].fileOffset >> shift) + e[i].sectors) i++;
        if (i == f->extentCount || sector < e[i].fileOffset >> shift) return -1;
        uint32_t skip  = sector - (e[i].fileOffset >> shift);
        uint32_t count = (want - done + (1u << shift) - 1) >> shift;
        if (count > e[i].sectors - skip) count = e[i].sectors - skip;
        if (count > 0x100000u >> shift) count = 0x100000u >> shift; // 1 MiB per USB request, like the app and plugin
        int res = rawRead(fsa, out + done, 1u << shift, count, e[i].sector + skip, dev);
        if (res < 0) return res;
        done += count << shift;
    }
    return (int) want;
}
static int mapOpen(int *fsa) {
    int dev = -1;
    *fsa    = svcOpen("/dev/fsa", 0);
    if (*fsa < 0) return -1;
    if (rawOpen(*fsa, S.map->device, &dev) < 0 || dev < 0) {
        svcClose(*fsa);
        return -1;
    }
    return dev;
}
static void mapClose(int fsa, int dev) {
    rawClose(fsa, dev);
    svcClose(fsa);
}

// Takes over the map in the request, checks it, and replies with a checksum per file of the first sector of each of its
// extents and its last sector. The app compares them with its own reads before it relies on the map.
static int mapSet(Msg *msg) {
    mapFree();
    uint32_t len = msg->in_len - 4;
    if (msg->in_len < 4 + sizeof(USBLDRMapHeader) || len > 0x4000) return 29;
    USBLDRMapHeader *h = svcAllocAlign(HEAP, len, 0x40);
    if (!h) return 22;
    memcpy(h, &msg->in[1], len);
    S.map = h;
    // Counts are checked one by one first, so the size sum can't overflow
    if (h->magic != USBLDR_MAP_MAGIC || (h->sectorSize != 512 && h->sectorSize != 1024 && h->sectorSize != 2048 && h->sectorSize != 4096) ||
        h->fileCount == 0 || h->fileCount > 0x100 || h->extentCount > 0x1000 ||
        sizeof *h + h->fileCount * sizeof(USBLDRMapFile) + h->extentCount * sizeof(USBLDRMapExtent) > len ||
        !msg->io || msg->io_len < 4 + 4 * h->fileCount) {
        mapFree();
        return 29;
    }
    h->device[sizeof h->device - 1] = 0;
    const USBLDRMapFile *f   = (const USBLDRMapFile *) (h + 1);
    const USBLDRMapExtent *e = (const USBLDRMapExtent *) (f + h->fileCount);
    int fsa = -1, dev = -1, res = 22;
    uint8_t *buf = svcAllocAlign(HEAP, 0x1000, 0x40);
    if (!buf || (dev = mapOpen(&fsa)) < 0) goto out;
    for (uint32_t i = 0; i < h->fileCount; i++) {
        if (f[i].size == 0 || f[i].extentCount > h->extentCount || f[i].firstExtent > h->extentCount - f[i].extentCount) goto out;
        uint32_t sum = 0x811C9DC5;
        for (uint32_t k = 0; k <= f[i].extentCount; k++) {
            uint32_t pos = k < f[i].extentCount ? e[f[i].firstExtent + k].fileOffset : (f[i].size - 1) & ~(h->sectorSize - 1);
            int n        = mapRead(fsa, dev, &f[i], pos, buf, h->sectorSize);
            if (n <= 0) goto out;
            for (int b = 0; b < n; b++) sum = (sum ^ buf[b]) * 0x01000193;
        }
        msg->io[1 + i] = sum;
    }
    msg->io[0] = USBLDR_MAP_MAGIC;
    res        = 0;
out:
    if (dev >= 0) mapClose(fsa, dev);
    if (buf) svcFree(HEAP, buf);
    LOG("code map: %d files, %s, result %d", h->fileCount, h->device, res);
    if (res) mapFree();
    return res;
}

// ---- hooks

static bool isHostRpx(const char *name) { return startsWith(name, "safe.rpx") || startsWith(name, "ply.rpx"); }
static bool isHostTitle(uint64_t id) { // Daily Log
    return id == 0x000500101004C000ull || id == 0x000500101004C100ull || id == 0x000500101004C200ull;
}

// One piece of a file (the loader asks for up to 4 MiB at a time). < 0: not there, or an error
static int serve(Msg *msg, const char *name, uint32_t pos) {
    int res = -1;
    if (startsWith(S.dir.codeDir, USBLDR_MAP_CODEDIR)) {
        const USBLDRMapFile *f = S.map ? mapFind(name) : NULL;
        if (!f) return -1;
        if (pos == 0) LOG("%s from the USB drive, %d bytes", name, f->size);
        int fsa, dev = mapOpen(&fsa);
        if (dev >= 0) {
            res = mapRead(fsa, dev, f, pos, (uint8_t *) msg->io, msg->io_len & ~(S.map->sectorSize - 1));
            mapClose(fsa, dev);
        }
    } else { // copied to the SD card
        const char *mount = "/vol/storage_iosu_homebrew";
        char path[384];
        uint32_t n = append(path, 0, sizeof path, mount);
        n          = append(path, n, sizeof path, "/");
        n          = append(path, n, sizeof path, S.dir.codeDir);
        n          = append(path, n, sizeof path, "/");
        append(path, n, sizeof path, name);
        if (pos == 0) LOG("%s", path);
        int got = 0;
        sdMount(mount, true);
        res = doLoadFile(path, NULL, msg->io, msg->io_len, pos, &got, 0);
        if (res >= 0) res = got > 0 ? got : 0;
        if (res < 0x400000) sdMount(mount, false); // the whole file has been read, or it failed
    }
    if (res < 0) LOG("reading %s at %d failed: %d", name, pos, res);
    return res;
}

static void checkReload(void) {
    if (BOOT_MARK == IOSPATCH_MAGIC) return;
    memset(&S, 0, sizeof S);
    BOOT_MARK = IOSPATCH_MAGIC;
}

static int loadFile(Msg *msg) {
    checkReload();
    LoadRequest *r = (LoadRequest *) msg->in;
    if (r->cafe_pid == 7 && S.armed) { // the app in the foreground
        bool rpx = endsWith(r->name, ".rpx");
        if (rpx && r->pos == 0) { // another app starts
            S.served = false;
            if (S.started) { // the one after the game
                S.armed = false;
                mapFree();
            }
            S.started = true;
        }
        // The host's own .rpx becomes the game's. Libraries: only once the loader falls back to the app's own code folder
        // (coreinit.rpl and the like are found earlier, as system files, and don't get here).
        bool host = isHostRpx(r->name);
        if (S.armed && (host || (S.served && r->type == LOAD_FILE_PROCESS_CODE && endsWith(r->name, ".rpl")))) {
            int res = serve(msg, host ? S.dir.rpxName : r->name, r->pos);
            if (res >= 0) {
                if (host) S.served = true;
                return res;
            }
        }
    }
    return ((int (*)(Msg *)) gHead.orig[IOSPATCH_LOADFILE])(msg);
}

static int readCos(uint32_t a, uint32_t b, TitleInfo *info) {
    checkReload();
    int res = ((int (*)(uint32_t, uint32_t, TitleInfo *)) gHead.orig[IOSPATCH_READCOS])(a, b, info);
    if (!S.armed || !isHostTitle(info->titleId)) return res;
    // The same as Mocha gives homebrew: all permissions and more memory ...
    bool dlp = false;
    for (int i = 0; i < 19; i++) {
        if (!dlp && info->permissions[i].group == 0) {
            info->permissions[i].group = 25;
            dlp                        = true;
        }
        info->permissions[i].mask = 0xFFFFFFFFFFFFFFFFull;
    }
    info->codegen_size  = 0x02000000;
    info->codegen_core  = 0x80000001;
    info->max_size      = 0x40000000;
    info->max_codesize  = 0x04000000;
    info->avail_size    = 0;
    info->overlay_arena = 0;
    for (int i = 0; i < 3; i++) {
        info->stack[i] = info->redzone[i] = 0;
        info->exception_stack[i]          = 0x1000;
    }
    if (!S.cosValid) return res;
    // ... then the game's own values, where its cos.xml has them (0xFFFFFFFF: it doesn't)
#define SET(field, value) if ((value) != 0xFFFFFFFF) info->field = (value)
    SET(max_size, S.cos.max_size);
    SET(avail_size, S.cos.avail_size);
    SET(codegen_size, S.cos.codegen_size);
    SET(codegen_core, S.cos.codegen_core);
    SET(max_codesize, S.cos.max_codesize);
    SET(overlay_arena, S.cos.overlay_arena);
    SET(workarea_blocks, S.cos.num_workarea_heap_blocks);
    SET(codearea_blocks, S.cos.num_codearea_heap_blocks);
    for (int i = 0; i < 3; i++) {
        SET(stack[i], S.cos.default_stack_size[i]);
        SET(redzone[i], S.cos.default_redzone_size[i]);
        SET(exception_stack[i], S.cos.exception_stack_size[i]);
    }
    SET(sdkVersion, S.cos.sdk_version);
    LOG("game cos: max_size %08X codesize %08X codegen %08X/%08X", info->max_size, info->max_codesize, info->codegen_size, info->codegen_core);
    return res;
}

// MCP sets sdkVersion from the host's app.xml after readCos. This wraps the last call of that routine, a copy into
// info + 0x124C that runs on every path, and sets the game's version afterwards.
static int prepareTail(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    int res         = ((int (*)(uint32_t, uint32_t, uint32_t, uint32_t)) gHead.orig[IOSPATCH_TAIL])(a, b, c, d);
    TitleInfo *info = (TitleInfo *) (a - 0x124C);
    if (S.armed && S.cosValid && S.cos.sdk_version != 0 && S.cos.sdk_version != 0xFFFFFFFF && isHostTitle(info->titleId)) {
        LOG("sdkVersion %d -> %d", info->sdkVersion, S.cos.sdk_version);
        info->sdkVersion = S.cos.sdk_version;
    }
    return res;
}

static int ioctl100(Msg *msg) {
    checkReload();
    uint32_t command = msg->in && msg->in_len >= 4 ? msg->in[0] : 0;
    if (command == IPC_USBLDR_PATCH_VERSION) {
        if (!msg->io || msg->io_len < 8) return 29;
        msg->io[0] = gHead.magic;
        msg->io[1] = gHead.version;
        return 0;
    }
    if (command == IPC_CUSTOM_USBLDR_SET_CODE_MAP) return mapSet(msg);
    if (command == IPC_CUSTOM_USBLDR_SET_CODE_DIR) {
        if (msg->in_len < 4 + sizeof(USBLDRCodeDirInfo)) return 29;
        S.armed = false;
        memcpy(&S.dir, &msg->in[1], sizeof S.dir);
        S.dir.codeDir[sizeof S.dir.codeDir - 1] = S.dir.rpxName[sizeof S.dir.rpxName - 1] = 0;
        if (!startsWith(S.dir.codeDir, USBLDR_MAP_CODEDIR)) mapFree(); // this game's code is on the SD card
        S.cosValid = false;
        if (msg->in_len >= 4 + sizeof S.dir + sizeof S.cos) {
            memcpy(&S.cos, (uint8_t *) &msg->in[1] + sizeof S.dir, sizeof S.cos);
            S.cosValid = S.cos.magic == USBLDR_COS_MAGIC && S.cos.max_size != 0 && S.cos.max_size != 0xFFFFFFFF;
        }
        S.started = S.served = false;
        S.armed   = true;
        LOG("next Daily Log start runs %s from %s", S.dir.rpxName, S.dir.codeDir);
        return 0;
    }
    return ((int (*)(Msg *)) gHead.orig[IOSPATCH_IOCTL100])(msg);
}
