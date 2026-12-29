// WUA (ZArchive) reader. See wua.h for the format.
#include "wua.h"

#define ZSTD_STATIC_LINKING_ONLY
#include "zstd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ENTRIES_PER_RECORD 16
#define RECORD_SIZE        40 // u64 + 16 x u16
#define FOOTER_SIZE        144
#define ZA_MAGIC           0x169f52d6u
#define ZA_VERSION1        0x61bf3a01u
#define NO_NAME            0x7FFFFFFFu

typedef struct {
    uint32_t nameAndType; // MSB set: file. Low 31 bits: name table offset
    uint32_t a;           // file: offset low  / dir: first child index
    uint32_t b;           // file: size low    / dir: child count
    uint32_t c;           // file: size high (upper 16 bits) | offset high (lower 16 bits)
} Entry;

typedef struct {
    uint64_t block; // UINT64_MAX: empty
    uint32_t age;
    uint8_t *data;
} CacheSlot;

struct Wua {
    WuaReadFn read;
    void *user;
    uint64_t dataOffset, dataSize;
    uint8_t *records; // raw big-endian offset records
    uint32_t recordCount;
    uint64_t blockCount;
    uint8_t *names;
    uint32_t namesSize;
    Entry *tree;
    uint32_t treeCount;
    ZSTD_DCtx *dctx;
    void *dctxMem;
    CacheSlot *cache;
    int cacheCount;
    uint8_t *cacheMem;
    uint32_t tick;
    uint8_t *raw, *rawMem;
    uint32_t rawSize;
    uint64_t statBlocks, statReads, statRaw;
    WuaDecodeFn decodeMany; // big reads: whole blocks go here (NULL: decoded one by one)
    void *decodeUser;
    WuaWrittenFn written;
    WuaJob jobs[WUA_MAX_JOBS];
    WuaLimitFn limit; // told where the file being read ends in the archive, before each read (read-ahead)
};

static uint16_t be16(const uint8_t *p) { return (uint16_t) (p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t *p) { return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t) be32(p) << 32 | be32(p + 4); }

static int isFile(const Entry *e) { return (e->nameAndType & 0x80000000u) != 0; }
static uint64_t fileOffset(const Entry *e) { return e->a | (uint64_t) (e->c & 0xFFFF) << 32; }
static uint64_t fileSize(const Entry *e) { return e->b | (uint64_t) (e->c & 0xFFFF0000u) << 16; }

// Name of a node as pointer + length (length 0 for the root or a bad offset).
static const char *nameOf(const Wua *w, const Entry *e, uint32_t *len) {
    uint32_t off = e->nameAndType & 0x7FFFFFFFu;
    *len         = 0;
    if (off == NO_NAME || off >= w->namesSize) return "";
    uint32_t l = w->names[off] & 0x7F;
    if (w->names[off] & 0x80) {
        if (off + 1 >= w->namesSize) return "";
        l |= (uint32_t) w->names[off + 1] << 7;
        off += 2;
    } else {
        off += 1;
    }
    if ((uint64_t) off + l > w->namesSize) return "";
    *len = l;
    return (const char *) w->names + off;
}

static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

// Same order as ZArchive's writer: bytes compared case-insensitively, a prefix sorts first.
static int cmpName(const char *a, uint32_t al, const char *b, uint32_t bl) {
    uint32_t n = al < bl ? al : bl;
    for (uint32_t i = 0; i < n; i++) {
        int ca = lower((unsigned char) a[i]), cb = lower((unsigned char) b[i]);
        if (ca != cb) return ca - cb;
    }
    return al < bl ? -1 : al > bl ? 1 : 0;
}

static void fail(char *err, size_t errSize, const char *msg) {
    if (err && errSize) snprintf(err, errSize, "%s", msg);
}

static void *readSection(Wua *w, uint64_t off, uint64_t size, uint64_t total) {
    if (off + size > total || size > 0x7FFFFFFF) return NULL;
    uint8_t *p = malloc(size ? size : 1);
    if (!p) return NULL;
    // Big sections are read in pieces: some read functions (and FAT drivers) prefer bounded reads.
    for (uint64_t done = 0; done < size;) {
        uint32_t n = (uint32_t) ((size - done) > (1u << 20) ? (1u << 20) : (size - done));
        if (w->read(w->user, off + done, p + done, n) != 0) { free(p); return NULL; }
        done += n;
    }
    return p;
}

Wua *wuaOpen(WuaReadFn read, void *user, uint64_t totalSize, int cacheBlocks, uint32_t rawBufSize, char *err, size_t errSize) {
    if (totalSize <= FOOTER_SIZE) { fail(err, errSize, "file too small for a WUA"); return NULL; }
    Wua *w = calloc(1, sizeof *w);
    if (!w) { fail(err, errSize, "out of memory"); return NULL; }
    w->read = read;
    w->user = user;

    uint8_t f[FOOTER_SIZE];
    if (read(user, totalSize - FOOTER_SIZE, f, FOOTER_SIZE) != 0) { fail(err, errSize, "can't read the footer"); goto bad; }
    // Footer: 6 x (u64 offset, u64 size), 32-byte hash, u64 total size, u32 version, u32 magic.
    if (be32(f + 140) != ZA_MAGIC) { fail(err, errSize, "not a WUA/ZArchive file (bad magic)"); goto bad; }
    if (be32(f + 136) != ZA_VERSION1) { fail(err, errSize, "unsupported ZArchive version"); goto bad; }
    if (be64(f + 128) != totalSize) { fail(err, errSize, "size doesn't match the footer (incomplete copy or missing chunk?)"); goto bad; }
    uint64_t sec[6][2];
    for (int i = 0; i < 6; i++) {
        sec[i][0] = be64(f + i * 16);
        sec[i][1] = be64(f + i * 16 + 8);
        if (sec[i][0] + sec[i][1] > totalSize) { fail(err, errSize, "bad section in the footer"); goto bad; }
    }
    w->dataOffset = sec[0][0];
    w->dataSize   = sec[0][1];
    if (sec[1][1] % RECORD_SIZE || sec[1][1] == 0 || sec[3][1] % 16 || sec[3][1] == 0) { fail(err, errSize, "bad table sizes"); goto bad; }

    w->recordCount = (uint32_t) (sec[1][1] / RECORD_SIZE);
    w->blockCount  = (uint64_t) w->recordCount * ENTRIES_PER_RECORD;
    w->records     = readSection(w, sec[1][0], sec[1][1], totalSize);
    w->names       = readSection(w, sec[2][0], sec[2][1], totalSize);
    w->namesSize   = (uint32_t) sec[2][1];
    w->treeCount   = (uint32_t) (sec[3][1] / 16);
    w->tree        = readSection(w, sec[3][0], sec[3][1], totalSize);
    if (!w->records || !w->names || !w->tree) { fail(err, errSize, "can't read the archive's tables"); goto bad; }
    for (uint32_t i = 0; i < w->treeCount; i++) { // to native byte order
        uint8_t *p     = (uint8_t *) &w->tree[i];
        Entry e        = {be32(p), be32(p + 4), be32(p + 8), be32(p + 12)};
        w->tree[i]     = e;
    }
    if (isFile(&w->tree[0])) { fail(err, errSize, "bad root entry"); goto bad; }
    for (uint32_t i = 0; i < w->treeCount; i++) {
        const Entry *e = &w->tree[i];
        if (!isFile(e) && ((uint64_t) e->a + e->b > w->treeCount || (e->b && e->a == 0))) { fail(err, errSize, "bad directory entry"); goto bad; }
    }

    size_t dsize = ZSTD_estimateDCtxSize();
    w->dctxMem   = malloc(dsize + 64);
    if (!w->dctxMem) { fail(err, errSize, "out of memory (zstd)"); goto bad; }
    w->dctx = ZSTD_initStaticDCtx((void *) (((uintptr_t) w->dctxMem + 63) & ~(uintptr_t) 63), dsize);
    if (!w->dctx) { fail(err, errSize, "zstd init failed"); goto bad; }

    if (cacheBlocks < 2) cacheBlocks = 2;
    if (rawBufSize < WUA_BLOCK_SIZE) rawBufSize = WUA_BLOCK_SIZE;
    w->cacheCount = cacheBlocks;
    w->cache      = calloc(cacheBlocks, sizeof(CacheSlot));
    w->cacheMem   = malloc((size_t) cacheBlocks * WUA_BLOCK_SIZE + 64);
    w->rawSize    = rawBufSize;
    w->rawMem     = malloc(rawBufSize + 64);
    w->raw        = w->rawMem ? (uint8_t *) (((uintptr_t) w->rawMem + 63) & ~(uintptr_t) 63) : NULL; // aligned: USB reads go straight in
    if (!w->cache || !w->cacheMem || !w->raw) { fail(err, errSize, "out of memory (cache)"); goto bad; }
    uint8_t *cm = (uint8_t *) (((uintptr_t) w->cacheMem + 63) & ~(uintptr_t) 63);
    for (int i = 0; i < cacheBlocks; i++) {
        w->cache[i].block = UINT64_MAX;
        w->cache[i].data  = cm + (size_t) i * WUA_BLOCK_SIZE;
    }
    return w;
bad:
    wuaClose(w);
    return NULL;
}

void wuaClose(Wua *w) {
    if (!w) return;
    free(w->records);
    free(w->names);
    free(w->tree);
    free(w->dctxMem);
    free(w->cache);
    free(w->cacheMem);
    free(w->rawMem);
    free(w);
}

uint32_t wuaNodeCount(const Wua *w) { return w->treeCount; }

static const Entry *node(const Wua *w, int32_t n) { return (n >= 0 && (uint32_t) n < w->treeCount) ? &w->tree[n] : NULL; }

int wuaIsDir(const Wua *w, int32_t n) {
    const Entry *e = node(w, n);
    return e && !isFile(e);
}

uint64_t wuaFileSize(const Wua *w, int32_t n) {
    const Entry *e = node(w, n);
    return (e && isFile(e)) ? fileSize(e) : 0;
}

uint32_t wuaDirCount(const Wua *w, int32_t dir) {
    const Entry *e = node(w, dir);
    return (e && !isFile(e)) ? e->b : 0;
}

int32_t wuaDirChild(const Wua *w, int32_t dir, uint32_t index) {
    const Entry *e = node(w, dir);
    if (!e || isFile(e) || index >= e->b) return -1;
    return (int32_t) (e->a + index);
}

size_t wuaName(const Wua *w, int32_t n, char *out, size_t size) {
    const Entry *e = node(w, n);
    uint32_t len   = 0;
    const char *s  = e ? nameOf(w, e, &len) : "";
    if (size) {
        size_t c = len < size - 1 ? len : size - 1;
        memcpy(out, s, c);
        out[c] = 0;
    }
    return len;
}

static int32_t findChild(const Wua *w, const Entry *dir, const char *name, uint32_t len) {
    // Binary search (children are sorted), then a linear pass in case another writer didn't sort the same way.
    uint32_t lo = 0, hi = dir->b;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2, l;
        const char *s = nameOf(w, &w->tree[dir->a + mid], &l);
        int c         = cmpName(name, len, s, l);
        if (c == 0) return (int32_t) (dir->a + mid);
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    for (uint32_t i = 0; i < dir->b; i++) {
        uint32_t l;
        const char *s = nameOf(w, &w->tree[dir->a + i], &l);
        if (cmpName(name, len, s, l) == 0) return (int32_t) (dir->a + i);
    }
    return -1;
}

int32_t wuaFindChild(const Wua *w, int32_t dir, const char *name) {
    const Entry *d = node(w, dir);
    return !d || isFile(d) ? -1 : findChild(w, d, name, (uint32_t) strlen(name));
}

int32_t wuaLookup(const Wua *w, const char *path) {
    int32_t cur = WUA_ROOT;
    const char *p = path;
    while (1) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) return cur;
        const char *e = p;
        while (*e && *e != '/' && *e != '\\') e++;
        const Entry *d = &w->tree[cur];
        if (isFile(d)) return -1;
        if (!(e - p == 1 && p[0] == '.')) {
            cur = findChild(w, d, p, (uint32_t) (e - p));
            if (cur < 0) return -1;
        }
        p = e;
    }
}

// Where block b's compressed data is (relative to the data section) and how big it is.
static int blockLocation(const Wua *w, uint64_t b, uint64_t *off, uint32_t *size) {
    if (b >= w->blockCount) return -1;
    const uint8_t *r = w->records + (b / ENTRIES_PER_RECORD) * RECORD_SIZE;
    uint32_t sub     = (uint32_t) (b % ENTRIES_PER_RECORD);
    uint64_t o       = be64(r);
    for (uint32_t i = 0; i < sub; i++) o += (uint64_t) be16(r + 8 + i * 2) + 1;
    uint32_t s = (uint32_t) be16(r + 8 + sub * 2) + 1;
    if (o + s > w->dataSize) return -1;
    *off  = o;
    *size = s;
    return 0;
}

static int decode(Wua *w, const uint8_t *src, uint32_t srcSize, uint8_t *dst) {
    w->statBlocks++;
    if (srcSize == WUA_BLOCK_SIZE) { memcpy(dst, src, WUA_BLOCK_SIZE); return 0; }
    size_t r = ZSTD_decompressDCtx(w->dctx, dst, WUA_BLOCK_SIZE, src, srcSize);
    return (!ZSTD_isError(r) && r == WUA_BLOCK_SIZE) ? 0 : -1;
}

size_t wuaDecoderSize(void) { return ZSTD_estimateDCtxSize() + 64; }

void *wuaDecoderInit(void *mem) {
    return ZSTD_initStaticDCtx((void *) (((uintptr_t) mem + 63) & ~(uintptr_t) 63), ZSTD_estimateDCtxSize());
}

int wuaDecode(void *decoder, const WuaJob *j) {
    if (j->srcSize == WUA_BLOCK_SIZE) { memcpy(j->dst, j->src, WUA_BLOCK_SIZE); return 0; }
    size_t r = ZSTD_decompressDCtx(decoder, j->dst, WUA_BLOCK_SIZE, j->src, j->srcSize);
    return (!ZSTD_isError(r) && r == WUA_BLOCK_SIZE) ? 0 : -1;
}

void wuaSetDecodeFn(Wua *w, WuaDecodeFn fn, void *user, WuaWrittenFn written) {
    w->decodeMany = fn;
    w->decodeUser = user;
    w->written    = written;
}

static void written(const Wua *w, uint8_t *p, uint32_t size) {
    if (w->written) w->written(p, size);
}

// The whole blocks collected from one read
static int decodeJobs(Wua *w, int count) {
    if (w->decodeMany && count >= WUA_MIN_JOBS) {
        w->statBlocks += (uint64_t) count;
        return w->decodeMany(w->decodeUser, w->jobs, count);
    }
    for (int i = 0; i < count; i++) {
        if (decode(w, w->jobs[i].src, w->jobs[i].srcSize, w->jobs[i].dst) != 0) return -1;
        written(w, w->jobs[i].dst, WUA_BLOCK_SIZE);
    }
    return 0;
}

static CacheSlot *cacheFind(Wua *w, uint64_t b) {
    for (int i = 0; i < w->cacheCount; i++)
        if (w->cache[i].block == b) { w->cache[i].age = ++w->tick; return &w->cache[i]; }
    return NULL;
}

static CacheSlot *cacheVictim(Wua *w) {
    CacheSlot *v = &w->cache[0];
    for (int i = 1; i < w->cacheCount; i++)
        if (w->cache[i].block == UINT64_MAX || (v->block != UINT64_MAX && (int32_t) (w->cache[i].age - v->age) < 0)) v = &w->cache[i];
    return v;
}

int64_t wuaRead(Wua *w, int32_t n, uint64_t offset, void *buf, uint64_t len) {
    const Entry *e = node(w, n);
    if (!e || !isFile(e)) return -1;
    uint64_t size = fileSize(e);
    if (offset >= size) return 0;
    if (len > size - offset) len = size - offset;
    uint64_t pos = fileOffset(e) + offset, end = pos + len;
    uint8_t *out = buf;
    uint64_t fileEnd = UINT64_MAX; // end of the file's last block in the archive
    if (w->limit) {
        uint64_t o;
        uint32_t s;
        if (blockLocation(w, (fileOffset(e) + size - 1) / WUA_BLOCK_SIZE, &o, &s) == 0) fileEnd = w->dataOffset + o + s;
    }
    while (pos < end) {
        uint64_t b  = pos / WUA_BLOCK_SIZE;
        uint32_t bo = (uint32_t) (pos % WUA_BLOCK_SIZE);
        uint32_t n1 = WUA_BLOCK_SIZE - bo;
        if (n1 > end - pos) n1 = (uint32_t) (end - pos);
        CacheSlot *s = cacheFind(w, b);
        if (s) {
            memcpy(out, s->data + bo, n1);
            written(w, out, n1);
            pos += n1;
            out += n1;
            continue;
        }
        // Not cached: read the compressed data of this block and of the following blocks this request needs, in
        // one read (they are stored one after another), up to the raw buffer's size.
        uint64_t last = (end - 1) / WUA_BLOCK_SIZE, first = b, rawOff;
        uint32_t sz, rawLen;
        if (blockLocation(w, b, &rawOff, &sz) != 0) return -1;
        rawLen = sz;
        while (b + 1 <= last) {
            uint64_t o2;
            uint32_t s2;
            if (blockLocation(w, b + 1, &o2, &s2) != 0) return -1;
            if (o2 != rawOff + rawLen || rawLen + s2 > w->rawSize || cacheFind(w, b + 1)) break;
            rawLen += s2;
            b++;
        }
        w->statReads++;
        w->statRaw += rawLen;
        if (w->limit) w->limit(w->user, fileEnd);
        if (w->read(w->user, w->dataOffset + rawOff, w->raw, rawLen) != 0) return -1;
        const uint8_t *src = w->raw;
        int jobs           = 0;
        for (uint64_t k = first; k <= b; k++) {
            uint64_t o;
            blockLocation(w, k, &o, &sz);
            uint64_t bStart = k * WUA_BLOCK_SIZE;
            uint32_t from   = (uint32_t) (pos - bStart);
            uint32_t cnt    = WUA_BLOCK_SIZE - from;
            if (cnt > end - pos) cnt = (uint32_t) (end - pos);
            if (from == 0 && cnt == WUA_BLOCK_SIZE) {
                // whole block wanted: straight into the caller's buffer
                w->jobs[jobs++] = (WuaJob) {src, out, sz};
                if (jobs == WUA_MAX_JOBS) {
                    if (decodeJobs(w, jobs) != 0) return -1;
                    jobs = 0;
                }
            } else {
                CacheSlot *v = cacheVictim(w);
                v->block     = UINT64_MAX;
                if (decode(w, src, sz, v->data) != 0) return -1;
                v->block = k;
                v->age   = ++w->tick;
                memcpy(out, v->data + from, cnt);
                written(w, out, cnt);
            }
            src += sz;
            pos += cnt;
            out += cnt;
        }
        if (decodeJobs(w, jobs) != 0) return -1;
    }
    return (int64_t) len;
}

char *wuaReadAll(Wua *w, const char *path, size_t maxSize, size_t *outSize) {
    int32_t n = wuaLookup(w, path);
    if (n < 0 || wuaIsDir(w, n)) return NULL;
    uint64_t size = wuaFileSize(w, n);
    if (size > maxSize) return NULL;
    char *buf = malloc((size_t) size + 1);
    if (!buf) return NULL;
    if (wuaRead(w, n, 0, buf, size) != (int64_t) size) { free(buf); return NULL; }
    buf[size] = 0;
    if (outSize) *outSize = (size_t) size;
    return buf;
}

void wuaSetLimitFn(Wua *w, WuaLimitFn fn) { w->limit = fn; }

void wuaStats(const Wua *w, uint64_t *blocks, uint64_t *reads, uint64_t *rawBytes) {
    if (blocks) *blocks = w->statBlocks;
    if (reads) *reads = w->statReads;
    if (rawBytes) *rawBytes = w->statRaw;
}

int wuaFileArchiveRange(const Wua *w, int32_t n, uint64_t *first, uint64_t *end) {
    const Entry *e = node(w, n);
    if (!e || !isFile(e) || fileSize(e) == 0) return -1;
    uint64_t b0 = fileOffset(e) / WUA_BLOCK_SIZE, b1 = (fileOffset(e) + fileSize(e) - 1) / WUA_BLOCK_SIZE, o0, o1;
    uint32_t s0, s1;
    if (blockLocation(w, b0, &o0, &s0) != 0 || blockLocation(w, b1, &o1, &s1) != 0) return -1;
    *first = w->dataOffset + o0;
    *end   = w->dataOffset + o1 + s1;
    return 0;
}

uint32_t wuaCrc32(uint32_t crc, const void *data, size_t len) {
    static uint32_t table[256];
    if (!table[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    }
    const uint8_t *p = data;
    crc = ~crc;
    while (len--) crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
