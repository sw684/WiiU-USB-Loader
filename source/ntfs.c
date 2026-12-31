// Read-only NTFS (see ntfs.h). Everything on the drive is treated as possibly damaged: every offset is checked.
//
// How NTFS works, as far as needed here: every file and folder has a record in the MFT, itself a file. A record holds
// attributes: a file's data ($DATA) either right there ("resident") or as runs of clusters. Attributes that don't fit
// go to more records, named in an $ATTRIBUTE_LIST. A folder is a B+ tree of names sorted without regard to case: its
// top in $INDEX_ROOT, the rest in blocks in $INDEX_ALLOCATION. Records and index blocks have the last two bytes of
// each 512 bytes replaced by a check value; the real bytes are in a small table (fixups).
#include "ntfs.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#ifdef __WIIU__
#include <malloc.h>
#endif

#define PAGE   32768u
#define BOUNCE (256u * 1024)
#define SPAN   (1024u * 1024) // largest single read
#define FOLDERS 24            // folder indexes kept in memory
#define MAX_RECORD 4096u
#define MAX_INDEX  65536u
#define MAX_RUNS   (1 << 20)

enum { AT_LIST = 0x20, AT_LABEL = 0x60, AT_INFO = 0x70, AT_DATA = 0x80, AT_ROOT = 0x90, AT_BLOCKS = 0xA0, AT_BITMAP = 0xB0, AT_REPARSE = 0xC0, AT_END = 0xFFFFFFFF };

static uint32_t r16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t r32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t) p[3] << 24; }
static uint64_t r64(const uint8_t *p) { return r32(p) | (uint64_t) r32(p + 4) << 32; }

typedef struct Block { struct Block *prev, *next; } Block; // in front of every allocation, 16 bytes

typedef struct { uint64_t page; uint32_t used, len; uint8_t *data; } Page; // len 0: empty
typedef struct { Page *p; int n; } Pool;

typedef struct { uint64_t record; uint32_t used; NtfsData root, blocks; } Folder; // used 0: empty

struct NtfsVolume {
    NtfsReadFn read;
    uint64_t start, bytes, clusters;
    uint32_t ss, cluster, recordSize, indexSize, tick;
    Block all; // list of allocations
    Pool meta, data;
    uint8_t *bounce;
    uint8_t *rec, *rec2, *index; // scratch: a record, another one, an index block
    uint16_t *upcase;            // 65536 entries
    NtfsData mft;
    NtfsData used; // $Bitmap: a bit per cluster, set if it's in use. Loaded by ntfsCheckFree
    Folder folder[FOLDERS];
};

// ---------------------------------------------------------------- memory, freed as a whole with the volume

static void *take(NtfsVolume *v, size_t size) {
    Block *b = malloc(16 + size);
    if (!b) return NULL;
    b->prev = &v->all;
    b->next = v->all.next;
    if (b->next) b->next->prev = b;
    v->all.next = b;
    return (uint8_t *) b + 16;
}

static void give(void *p) {
    if (!p) return;
    Block *b = (Block *) ((uint8_t *) p - 16);
    b->prev->next = b->next;
    if (b->next) b->next->prev = b->prev;
    free(b);
}

static void *grow(NtfsVolume *v, void *p, size_t old, size_t size) {
    void *n = take(v, size);
    if (n && p) memcpy(n, p, old);
    if (n) give(p);
    return n;
}

static void *aligned(size_t size) {
#ifdef __WIIU__
    return memalign(0x40, size);
#else
    return malloc(size);
#endif
}

// ---------------------------------------------------------------- reading the volume

static Page *getPage(NtfsVolume *v, Pool *pool, uint64_t n) {
    Page *old = &pool->p[0];
    for (int i = 0; i < pool->n; i++) {
        Page *p = &pool->p[i];
        if (p->len && p->page == n) { p->used = ++v->tick; return p; }
        if (!p->len) { if (old->len) old = p; }
        else if (old->len && p->used < old->used) old = p;
    }
    uint64_t left = v->bytes - n * PAGE;
    uint32_t len  = left < PAGE ? (uint32_t) left : PAGE;
    old->len      = 0;
    if (!v->read(v->start + n * (PAGE / v->ss), len / v->ss, old->data)) return NULL;
    old->page = n;
    old->len  = len;
    old->used = ++v->tick;
    return old;
}

static int readVolume(NtfsVolume *v, Pool *pool, uint64_t pos, uint8_t *out, uint64_t size) {
    if (pos > v->bytes || size > v->bytes - pos) return -EIO;
    while (size) {
        uint32_t n;
        if (size >= PAGE && pos % v->ss == 0) { // whole sectors: straight to the caller, or by way of an aligned buffer
            const bool direct = ((uintptr_t) out & 0x3F) == 0;
            const uint32_t max = direct ? SPAN : BOUNCE;
            n = size < max ? (uint32_t) size / v->ss * v->ss : max;
            if (!v->read(v->start + pos / v->ss, n / v->ss, direct ? out : v->bounce)) return -EIO;
            if (!direct) memcpy(out, v->bounce, n);
        } else {
            Page *p = getPage(v, pool, pos / PAGE);
            if (!p) return -EIO;
            const uint32_t in = (uint32_t) (pos % PAGE);
            if (in >= p->len) return -EIO;
            n = p->len - in;
            // the rest after this page may be a big read: end at a sector anyway, which a page always does
            if (n > size) n = (uint32_t) size;
            memcpy(out, p->data + in, n);
        }
        out += n;
        pos += n;
        size -= n;
    }
    return 0;
}

static int findRun(const NtfsData *d, uint64_t vcn) {
    int lo = 0, hi = d->runCount - 1;
    while (lo <= hi) {
        const int mid    = (lo + hi) / 2;
        const NtfsRun *r = &d->runs[mid];
        if (vcn < r->vcn) hi = mid - 1;
        else if (vcn - r->vcn >= r->count) lo = mid + 1;
        else return mid;
    }
    return -1;
}

static int readData(NtfsVolume *v, Pool *pool, const NtfsData *d, uint64_t offset, uint8_t *out, uint64_t size) {
    if (offset > d->size || size > d->size - offset) return -EIO;
    if (d->resident) {
        memcpy(out, d->resident + offset, size);
        return 0;
    }
    while (size) {
        uint64_t n;
        if (offset >= d->valid) {
            memset(out, 0, size);
            return 0;
        }
        const int i = findRun(d, offset / v->cluster);
        if (i < 0) return -EIO;
        const NtfsRun *r  = &d->runs[i];
        const uint64_t in = offset - r->vcn * v->cluster;
        n                 = r->count * v->cluster - in;
        if (n > size) n = size;
        if (n > d->valid - offset) n = d->valid - offset;
        if (r->lcn < 0) memset(out, 0, n);
        else {
            const int e = readVolume(v, pool, (uint64_t) r->lcn * v->cluster + in, out, n);
            if (e) return e;
        }
        out += n;
        offset += n;
        size -= n;
    }
    return 0;
}

// ---------------------------------------------------------------- records and attributes

static bool fixUp(uint8_t *b, uint32_t size, const char *magic) {
    if (memcmp(b, magic, 4)) return false;
    const uint32_t at = r16(b + 4), n = r16(b + 6);
    if (at & 1 || n != size / 512 + 1 || at + n * 2 > 510) return false;
    for (uint32_t i = 1; i < n; i++) {
        uint8_t *end = b + i * 512 - 2;
        if (end[0] != b[at] || end[1] != b[at + 1]) return false; // a write that didn't complete, or not a record
        end[0] = b[at + i * 2];
        end[1] = b[at + i * 2 + 1];
    }
    return true;
}

static int readRecord(NtfsVolume *v, uint64_t record, uint8_t *buf) {
    if (record > 0xFFFFFFFFu) return -EIO;
    const int e = readData(v, &v->meta, &v->mft, record * v->recordSize, buf, v->recordSize);
    if (e) return e;
    if (!fixUp(buf, v->recordSize, "FILE") || !(r16(buf + 22) & 1) || r16(buf + 20) < 42) return -EIO; // bit 0: in use
    return 0;
}

// The next attribute after a (NULL: the first one). NULL at the end.
static const uint8_t *nextAttr(const NtfsVolume *v, const uint8_t *rec, const uint8_t *a) {
    uint32_t used = r32(rec + 24), pos = a ? (uint32_t) (a - rec) + r32(a + 4) : r16(rec + 20);
    if (used > v->recordSize) used = v->recordSize;
    if (pos & 7 || pos + 24 > used) return NULL;
    a                  = rec + pos;
    const uint32_t len = r32(a + 4);
    if (r32(a) == AT_END || len < 24 || len & 7 || len > used - pos) return NULL;
    if (a[8] && len < 64) return NULL;
    if (r16(a + 10) + a[9] * 2u > len) return NULL;
    if (!a[8] && (uint64_t) r16(a + 20) + r32(a + 16) > len) return NULL;
    return a;
}

static bool nameIs(const uint8_t *name, uint32_t len, const char *want) { // names in the file system are ASCII: "$I30"
    if (len != strlen(want)) return false;
    for (uint32_t i = 0; i < len; i++)
        if (r16(name + i * 2) != (uint8_t) want[i]) return false;
    return true;
}

static const uint8_t *findAttr(const NtfsVolume *v, const uint8_t *rec, uint32_t type, const char *name, int id) { // id -1: any
    const uint8_t *a = NULL;
    while ((a = nextAttr(v, rec, a)))
        if (r32(a) == type && nameIs(a + r16(a + 10), a[9], name) && (id < 0 || (int) r16(a + 14) == id)) return a;
    return NULL;
}

static void dropData(NtfsData *d) {
    give(d->resident);
    give(d->runs);
    memset(d, 0, sizeof *d);
}

static int addRun(NtfsVolume *v, NtfsData *d, uint64_t vcn, uint64_t count, int64_t lcn) {
    NtfsRun *last = d->runCount ? &d->runs[d->runCount - 1] : NULL;
    if (last && ((lcn < 0 && last->lcn < 0) || (lcn >= 0 && last->lcn >= 0 && last->lcn + (int64_t) last->count == lcn))) {
        last->count += count;
        return 0;
    }
    if (d->runCount == d->runCap) {
        if (d->runCap >= MAX_RUNS) return -EFBIG;
        const int cap = d->runCap ? d->runCap * 2 : 4;
        NtfsRun *n    = grow(v, d->runs, d->runCount * sizeof *n, cap * sizeof *n);
        if (!n) return -ENOMEM;
        d->runs   = n;
        d->runCap = cap;
    }
    d->runs[d->runCount++] = (NtfsRun){vcn, count, lcn};
    return 0;
}

// Adds what attribute a says to d: everything if it's resident, or its part of the runs.
static int addAttr(NtfsVolume *v, NtfsData *d, const uint8_t *a, bool first) {
    if (first) {
        d->flags = r16(a + 12);
        if (!a[8]) {
            d->size = d->valid = r32(a + 16);
            d->resident        = take(v, d->size + 1);
            if (!d->resident) return -ENOMEM;
            memcpy(d->resident, a + r16(a + 20), d->size);
            return 0;
        }
        d->size  = r64(a + 48);
        d->valid = r64(a + 56);
        if (d->size >> 62) return -EIO;
        if (d->valid > d->size) d->valid = d->size;
    }
    if (!a[8] || d->resident) return -EIO;
    uint64_t vcn        = r64(a + 16);
    const NtfsRun *last = d->runCount ? &d->runs[d->runCount - 1] : NULL;
    if (vcn != (last ? last->vcn + last->count : 0)) return -EIO; // a part is missing
    const uint8_t *p = a + r16(a + 32), *end = a + r32(a + 4);
    int64_t lcn = 0;
    if (r16(a + 32) < 64) return -EIO;
    while (p < end && *p) {
        const int nc = *p & 15, no = *p >> 4;
        p++;
        if (nc < 1 || nc > 8 || no > 8 || p + nc + no > end) return -EIO;
        uint64_t count = 0, off = 0;
        for (int i = 0; i < nc; i++) count |= (uint64_t) p[i] << (8 * i);
        p += nc;
        for (int i = 0; i < no; i++) off |= (uint64_t) p[i] << (8 * i);
        if (no && no < 8 && p[no - 1] & 0x80) off |= ~(uint64_t) 0 << (8 * no); // signed
        p += no;
        if (!count || count >> 48) return -EIO;
        if (no) {
            lcn = (int64_t) ((uint64_t) lcn + off);
            if (lcn < 0 || (uint64_t) lcn > v->clusters || count > v->clusters - (uint64_t) lcn) return -EIO;
        }
        const int e = addRun(v, d, vcn, count, no ? lcn : -1);
        if (e) return e;
        vcn += count;
        if (vcn >> 52) return -EIO;
    }
    return 0;
}

// Loads an attribute of a file, from all its records. rec: the file's record, already read.
static int loadAttr(NtfsVolume *v, uint64_t record, const uint8_t *rec, uint32_t type, const char *name, NtfsData *out) {
    memset(out, 0, sizeof *out);
    int e                = 0;
    const uint8_t *listA = findAttr(v, rec, AT_LIST, "", -1);
    if (!listA) {
        const uint8_t *a = findAttr(v, rec, type, name, -1);
        if (!a) return -ENOENT;
        e = addAttr(v, out, a, true);
        if (e) dropData(out);
        return e;
    }
    NtfsData list = {0};
    e             = addAttr(v, &list, listA, true);
    if (!e && list.size > 4 * 1024 * 1024) e = -EIO;
    uint8_t *l = e ? NULL : take(v, list.size + 1);
    if (!e && !l) e = -ENOMEM;
    if (!e) e = readData(v, &v->meta, &list, 0, l, list.size);
    bool found = false;
    for (uint64_t p = 0; !e && p + 26 <= list.size;) {
        const uint8_t *x   = l + p;
        const uint32_t len = r16(x + 4);
        if (len < 26 || p + len > list.size || x[7] + x[6] * 2u > len) break;
        p += len;
        if (r32(x) != type || !nameIs(x + x[7], x[6], name)) continue;
        const uint64_t ref     = r64(x + 16) & 0xFFFFFFFFFFFF;
        const uint8_t *from = rec;
        if (ref != record) {
            e = readRecord(v, ref, v->rec2);
            if (e) break;
            from = v->rec2;
        }
        const uint8_t *a = findAttr(v, from, type, name, (int) r16(x + 24));
        e                = a ? addAttr(v, out, a, !found) : -EIO;
        found            = true;
    }
    give(l);
    dropData(&list);
    if (!e && !found) e = -ENOENT;
    if (e) dropData(out);
    return e;
}

static bool hasAttr(NtfsVolume *v, uint64_t record, const uint8_t *rec, uint32_t type) {
    if (findAttr(v, rec, type, "", -1)) return true;
    if (!findAttr(v, rec, AT_LIST, "", -1)) return false;
    NtfsData d;
    const int e = loadAttr(v, record, rec, type, "", &d);
    if (!e) dropData(&d);
    return e != -ENOENT;
}

// ---------------------------------------------------------------- names

static int toUtf16(const char *s, size_t n, uint16_t *out) { // out: 256. Returns the length, or -1
    int o            = 0;
    const uint8_t *p = (const uint8_t *) s, *end = p + n;
    while (p < end) {
        uint32_t c      = *p++;
        const int more = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
        if (more < 0 || end - p < more) return -1;
        if (more) c &= 0x3F >> more;
        for (int i = 0; i < more; i++, p++) {
            if ((*p & 0xC0) != 0x80) return -1;
            c = c << 6 | (*p & 0x3F);
        }
        if (o + (c > 0xFFFF ? 2 : 1) > 255 || c > 0x10FFFF) return -1;
        if (c > 0xFFFF) {
            out[o++] = (uint16_t) (0xD800 + ((c - 0x10000) >> 10));
            c        = 0xDC00 + ((c - 0x10000) & 0x3FF);
        }
        out[o++] = (uint16_t) c;
    }
    return o;
}

static bool toUtf8(const uint8_t *name, uint32_t len, char *out, int size) { // false: doesn't fit
    int o = 0;
    for (uint32_t i = 0; i < len; i++) {
        uint32_t c = r16(name + i * 2);
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < len) {
            const uint32_t d = r16(name + i * 2 + 2);
            if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i++; }
        }
        const int n = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (o + n >= size) return false;
        if (n == 1) out[o] = (char) c;
        else {
            for (int k = n - 1; k > 0; k--, c >>= 6) out[o + k] = (char) (0x80 | (c & 0x3F));
            out[o] = (char) ((0xF00 >> n & 0xFF) | c);
        }
        o += n;
    }
    out[o] = 0;
    return true;
}

static int compare(const NtfsVolume *v, const uint16_t *a, int an, const uint8_t *b, int bn) { // the order names are sorted in
    for (int i = 0; i < an && i < bn; i++) {
        const int x = v->upcase[a[i]], y = v->upcase[r16(b + i * 2)];
        if (x != y) return x - y;
    }
    return an - bn;
}

// ---------------------------------------------------------------- folders

enum { ENTRY_DOWN = 1, ENTRY_LAST = 2 };

// The index entry at *pos, checked. NULL at the end of the node, or if it's damaged.
static const uint8_t *entryAt(const uint8_t *node, uint32_t pos, uint32_t end) {
    if (pos + 16 > end) return NULL;
    const uint8_t *e    = node + pos;
    const uint32_t len = r16(e + 8), key = r16(e + 10), flags = r16(e + 12);
    if (len < 16 || len & 7 || len > end - pos || ((flags & ENTRY_DOWN) && len < 24)) return NULL;
    if (!(flags & ENTRY_LAST) && (key < 68 || 16 + key > len || 66 + e[16 + 64] * 2u > key)) return NULL;
    return e;
}

// Where the entries of a node are. header: offset of its index header in node.
static bool nodeSpan(const uint8_t *node, uint32_t header, uint64_t size, uint32_t *pos, uint32_t *end) {
    if (size < header + 16) return false;
    const uint32_t first = r32(node + header), used = r32(node + header + 4);
    if (first < 16 || first & 7 || used > size - header || first > used) return false;
    *pos = header + first;
    *end = header + used;
    return true;
}

static int readIndexBlock(NtfsVolume *v, const NtfsData *blocks, uint64_t offset, uint8_t *buf, uint32_t *pos, uint32_t *end) {
    const int e = readData(v, &v->meta, blocks, offset, buf, v->indexSize);
    if (e) return e;
    return fixUp(buf, v->indexSize, "INDX") && nodeSpan(buf, 24, v->indexSize, pos, end) ? 0 : -EIO;
}

static int loadFolder(NtfsVolume *v, uint64_t record, NtfsData *root, NtfsData *blocks) {
    int e = readRecord(v, record, v->rec);
    if (e) return e;
    if (!(r16(v->rec + 22) & 2)) return -ENOTDIR;
    e = loadAttr(v, record, v->rec, AT_ROOT, "$I30", root);
    if (e) return e == -ENOENT ? -EIO : e;
    if (!root->resident) { dropData(root); return -EIO; }
    e = loadAttr(v, record, v->rec, AT_BLOCKS, "$I30", blocks);
    if (e == -ENOENT) return 0; // a small folder
    if (e) dropData(root);
    return e;
}

static int getFolder(NtfsVolume *v, uint64_t record, Folder **out) {
    Folder *f = &v->folder[0];
    for (int i = 0; i < FOLDERS; i++) {
        if (v->folder[i].used && v->folder[i].record == record) {
            v->folder[i].used = ++v->tick;
            *out              = &v->folder[i];
            return 0;
        }
        if (v->folder[i].used < f->used) f = &v->folder[i];
    }
    NtfsData root = {0}, blocks = {0};
    const int e = loadFolder(v, record, &root, &blocks);
    if (e) return e;
    dropData(&f->root);
    dropData(&f->blocks);
    f->root   = root;
    f->blocks = blocks;
    f->record = record;
    f->used   = ++v->tick;
    *out      = f;
    return 0;
}

static void fromKey(const uint8_t *e, NtfsEntry *out) {
    out->record = r64(e) & 0xFFFFFFFFFFFF;
    out->isDir  = (r32(e + 16 + 56) & 0x10000000) != 0;
    out->size   = out->isDir ? 0 : r64(e + 16 + 48);
    out->modified = r64(e + 16 + 16);
    out->changed  = r64(e + 16 + 24);
}

static int findIn(NtfsVolume *v, uint64_t record, const uint16_t *name, int len, NtfsEntry *out) {
    Folder *f;
    int e = getFolder(v, record, &f);
    if (e) return e;
    const uint8_t *node = f->root.resident;
    uint32_t pos, end;
    if (!nodeSpan(node, 16, f->root.size, &pos, &end)) return -EIO;
    for (int depth = 0; depth < 16; depth++) {
        const uint8_t *x;
        while ((x = entryAt(node, pos, end))) {
            if (r16(x + 12) & ENTRY_LAST) break;
            const int c = compare(v, name, len, x + 16 + 66, x[16 + 64]);
            if (c == 0) { fromKey(x, out); return 0; }
            if (c < 0) break;
            pos += r16(x + 8);
        }
        if (!x) return -EIO;
        if (!(r16(x + 12) & ENTRY_DOWN)) return -ENOENT;
        const uint64_t vcn = r64(x + r16(x + 8) - 8), unit = v->indexSize < v->cluster ? 512 : v->cluster;
        if (vcn > f->blocks.size / unit) return -EIO;
        e = readIndexBlock(v, &f->blocks, vcn * unit, v->index, &pos, &end);
        if (e) return e;
        node = v->index;
    }
    return -EIO;
}

int ntfsFind(NtfsVolume *v, const char *path, NtfsEntry *out) {
    *out = (NtfsEntry){5, 0, true, 0, 0}; // record 5: the root
    while (*path) {
        const size_t n = strcspn(path, "/");
        if (n && !(n == 1 && path[0] == '.')) {
            uint16_t name[256];
            if (!out->isDir) return -ENOTDIR;
            const int len = toUtf16(path, n, name);
            if (len < 0) return -ENOENT;
            const int e = findIn(v, out->record, name, len, out);
            if (e) return e;
        }
        path += n;
        while (*path == '/') path++;
    }
    return 0;
}

int ntfsOpenDir(NtfsVolume *v, uint64_t record, NtfsDir *d) {
    memset(d, 0, sizeof *d);
    int e = loadFolder(v, record, &d->root, &d->blocks);
    if (e) return e;
    if (d->blocks.size) {
        e = loadAttr(v, record, v->rec, AT_BITMAP, "$I30", &d->bitmap); // which blocks are in use
        if (e == -ENOENT) e = -EIO;
        if (!e && !(d->buf = take(v, v->indexSize))) e = -ENOMEM;
    }
    if (e) ntfsCloseDir(v, d);
    else ntfsRewindDir(d);
    return e;
}

void ntfsRewindDir(NtfsDir *d) {
    d->block = -1;
    d->done  = false;
    if (!nodeSpan(d->root.resident, 16, d->root.size, &d->pos, &d->end)) d->pos = d->end = 0;
}

int ntfsNextEntry(NtfsVolume *v, NtfsDir *d, char *name, int nameSize, NtfsEntry *out) {
    while (!d->done) {
        const uint8_t *node = d->block < 0 ? d->root.resident : d->buf, *x;
        while ((x = entryAt(node, d->pos, d->end)) && !(r16(x + 12) & ENTRY_LAST)) {
            d->pos += r16(x + 8);
            const uint8_t *key = x + 16;
            if (key[65] == 2) continue; // the short name of a file that's also listed with its long one
            fromKey(x, out);
            if (out->record < 24) continue; // the file system's own files
            if (toUtf8(key + 66, key[64], name, nameSize)) return 1;
        }
        if (!x) return -EIO;
        // the next index block in use
        for (d->block++;; d->block++) {
            const uint64_t at = (uint64_t) d->block * v->indexSize;
            if (at + v->indexSize > d->blocks.size) { d->done = true; return 0; }
            uint8_t bits;
            if ((uint64_t) d->block / 8 >= d->bitmap.size) return -EIO;
            const int e = readData(v, &v->meta, &d->bitmap, (uint64_t) d->block / 8, &bits, 1);
            if (e) return e;
            if (!(bits >> (d->block % 8) & 1)) continue;
            const int e2 = readIndexBlock(v, &d->blocks, at, d->buf, &d->pos, &d->end);
            if (e2) return e2;
            break;
        }
    }
    return 0;
}

void ntfsCloseDir(NtfsVolume *v, NtfsDir *d) {
    (void) v;
    dropData(&d->root);
    dropData(&d->blocks);
    dropData(&d->bitmap);
    give(d->buf);
    d->buf = NULL;
}

// ---------------------------------------------------------------- files

int ntfsOpenFile(NtfsVolume *v, uint64_t record, NtfsData *f) {
    memset(f, 0, sizeof *f);
    int e = readRecord(v, record, v->rec);
    if (e) return e;
    if (r16(v->rec + 22) & 2) return -EISDIR;
    if (hasAttr(v, record, v->rec, AT_REPARSE)) return -ENOTSUP; // a link, or stored compressed in another way
    e = loadAttr(v, record, v->rec, AT_DATA, "", f);
    if (e) return e == -ENOENT ? -EIO : e;
    if ((f->flags & 0x4000) || ((f->flags & 0xFF) && !f->resident)) { // encrypted, compressed
        dropData(f);
        return -ENOTSUP;
    }
    return 0;
}

void ntfsCloseFile(NtfsVolume *v, NtfsData *f) { (void) v; dropData(f); }

int64_t ntfsRead(NtfsVolume *v, const NtfsData *f, uint64_t offset, void *buf, uint32_t size) {
    if (offset >= f->size) return 0;
    if (size > f->size - offset) size = (uint32_t) (f->size - offset);
    const int e = readData(v, &v->data, f, offset, buf, size);
    return e ? e : (int64_t) size;
}

int ntfsStat(NtfsVolume *v, const char *path, NtfsEntry *out) {
    int e = ntfsFind(v, path, out);
    if (e || out->isDir) return e;
    // The size in the folder can be out of date (hard links): the file's own record has the right one.
    e = readRecord(v, out->record, v->rec);
    if (e) return e;
    const uint8_t *a = findAttr(v, v->rec, AT_DATA, "", -1);
    if (a && (!a[8] || r64(a + 16) == 0)) {
        out->size = a[8] ? r64(a + 48) : r32(a + 16);
        return 0;
    }
    NtfsData d;
    e = loadAttr(v, out->record, v->rec, AT_DATA, "", &d);
    if (e) return e == -ENOENT ? -EIO : e;
    out->size = d.size;
    dropData(&d);
    return 0;
}

// ---------------------------------------------------------------- free space

// Did Windows write everything it had to? Its journal ($LogFile, record 2) begins with two copies of a page that tells.
static int checkJournal(NtfsVolume *v) {
    int e = readRecord(v, 2, v->rec);
    if (e) return e;
    NtfsData log;
    e = loadAttr(v, 2, v->rec, AT_DATA, "", &log);
    if (e) return e;
    uint8_t *b = take(v, 4096);
    uint64_t newest = 0;
    int found = 0, clean = 0;
    if (!b) e = -ENOMEM;
    for (int i = 0; !e && i < 2; i++) {
        e = readData(v, &v->meta, &log, i * 4096, b, 4096);
        if (e || !fixUp(b, 4096, "RSTR")) continue;
        const uint32_t area = r16(b + 24);
        if (r32(b + 16) != 4096 || area < 30 || area & 7 || area + 48 > 4096) continue;
        const uint8_t *a = b + area;
        const uint64_t lsn = r64(a);
        if (found && lsn < newest) continue;
        newest = lsn;
        found  = 1;
        // Version 2 of the journal means Windows still has changes of its own to write; it goes back to 1 when it's done.
        clean = r16(b + 28) == 1 && (r16(a + 12) == 0xFFFF || (r16(a + 14) & 2)); // no user of the journal left, or marked clean
    }
    give(b);
    dropData(&log);
    return e ? e : found && clean ? 0 : -EBUSY;
}

static int allUsed(NtfsVolume *v, uint64_t cluster, uint64_t count) { // 1, 0 or an error
    uint8_t b;
    for (; count; cluster++, count--) {
        if (cluster / 8 >= v->used.size) return -EIO;
        const int e = readData(v, &v->meta, &v->used, cluster / 8, &b, 1);
        if (e) return e;
        if (!(b >> (cluster % 8) & 1)) return 0;
    }
    return 1;
}

int ntfsCheckFree(NtfsVolume *v) {
    dropData(&v->used);
    int e = readRecord(v, 3, v->rec); // $Volume
    if (e) return e;
    const uint8_t *a = findAttr(v, v->rec, AT_INFO, "", -1);
    if (!a || a[8] || r32(a + 16) < 12) return -EIO;
    if (r16(a + r16(a + 20) + 10) & 0xC037) return -EBUSY; // needs a check, or something unfinished
    e = checkJournal(v);
    if (e) return e;
    e = readRecord(v, 6, v->rec);
    if (e) return e;
    e = loadAttr(v, 6, v->rec, AT_DATA, "", &v->used);
    if (e) return e;
    // It must cover the volume, and agree about clusters that are certainly in use: the boot sector, the MFT and itself.
    e = v->used.resident || v->used.valid < (v->clusters + 7) / 8 ? 0 : allUsed(v, 0, 1);
    for (int k = 0; k < 2; k++) {
        const NtfsData *d = k ? &v->used : &v->mft;
        for (int i = 0; e == 1 && i < d->runCount; i++) {
            const NtfsRun *r = &d->runs[i];
            if (r->lcn < 0) { e = 0; break; }
            const uint64_t n = r->count < 64 ? r->count : 64;
            e = allUsed(v, (uint64_t) r->lcn, n);
            if (e == 1) e = allUsed(v, (uint64_t) r->lcn + r->count - n, n);
        }
    }
    if (e == 1) return 0;
    dropData(&v->used);
    return e ? e : -EIO;
}

int ntfsFindFree(NtfsVolume *v, uint64_t count, uint64_t end, uint64_t *cluster) {
    if (!v->used.runCount || !count) return -EINVAL;
    if (end > v->clusters) end = v->clusters;
    const uint32_t size = 65536;
    uint8_t *b   = take(v, size);
    uint64_t run = 0;
    int e        = b ? -ENOSPC : -ENOMEM;
    for (uint64_t at = *cluster; e == -ENOSPC && at < end;) {
        const uint64_t byte = at / 8 / size * size, left = (end + 7) / 8 - byte;
        const uint32_t n    = left < size ? (uint32_t) left : size;
        const int r         = readData(v, &v->meta, &v->used, byte, b, n);
        if (r) { e = r; break; }
        for (; at < end && at / 8 < byte + n; at++) {
            const uint8_t bits = b[at / 8 - byte];
            if (bits == 0xFF && at % 8 == 0) { run = 0; at += 7; continue; } // often: skip the whole byte
            run = bits >> (at % 8) & 1 ? 0 : run + 1;
            if (run == count) {
                *cluster = at + 1 - count;
                e        = 0;
                break;
            }
        }
    }
    give(b);
    return e;
}

// ---------------------------------------------------------------- the volume

static bool makePool(NtfsVolume *v, Pool *pool, int n) {
    pool->p = take(v, n * sizeof(Page));
    if (!pool->p) return false;
    memset(pool->p, 0, n * sizeof(Page));
    pool->n = n;
    for (int i = 0; i < n; i++)
        if (!(pool->p[i].data = aligned(PAGE))) return false;
    return true;
}

static uint32_t sizeCode(uint8_t c, uint32_t cluster) { // clusters, or minus the power of two in bytes
    if (c < 0x80) return c && c <= 128 && cluster <= MAX_INDEX ? c * cluster : 0;
    return 256 - c < 20 ? 1u << (256 - c) : 0;
}

NtfsVolume *ntfsOpenVolume(NtfsReadFn read, uint64_t start, uint32_t ss, uint32_t cachePages) {
    if (ss < 512 || ss > 4096 || (ss & (ss - 1))) return NULL;
    NtfsVolume *v = calloc(1, sizeof *v);
    uint8_t *b    = aligned(4096);
    if (!v || !b || !read(start, 1, b)) goto fail;
    if (memcmp(b + 3, "NTFS    ", 8) || r16(b + 11) != ss) goto fail;
    const uint32_t spc = b[13] <= 0x80 ? b[13] : 256 - b[13] < 13 ? 1u << (256 - b[13]) : 0;
    const uint64_t sectors = r64(b + 40), mftAt = r64(b + 48);
    if (!spc || (spc & (spc - 1)) || spc * (uint64_t) ss > 2u * 1024 * 1024 || !sectors || sectors >> 48) goto fail;
    v->read       = read;
    v->start      = start;
    v->ss         = ss;
    v->cluster    = spc * ss;
    v->clusters   = sectors / spc;
    v->bytes      = v->clusters * v->cluster;
    v->recordSize = sizeCode(b[64], v->cluster);
    v->indexSize  = sizeCode(b[68], v->cluster);
    if (v->recordSize < 512 || v->recordSize > MAX_RECORD || (v->recordSize & (v->recordSize - 1))) goto fail;
    if (v->indexSize < 512 || v->indexSize > MAX_INDEX || (v->indexSize & (v->indexSize - 1))) goto fail;
    if (mftAt >= v->clusters) goto fail;

    const int dataPages = cachePages >= 16 ? (int) cachePages / 4 : 3, metaPages = cachePages >= 16 ? (int) cachePages - dataPages : 5;
    if (!makePool(v, &v->meta, metaPages) || !makePool(v, &v->data, dataPages)) goto fail;
    v->bounce = aligned(BOUNCE);
    v->rec    = take(v, v->recordSize);
    v->rec2   = take(v, v->recordSize);
    v->index  = take(v, v->indexSize);
    v->upcase = take(v, 65536 * 2);
    if (!v->bounce || !v->rec || !v->rec2 || !v->index || !v->upcase) goto fail;

    // The MFT's own record first says where its beginning is; that's enough to read the rest of its description.
    if (readVolume(v, &v->meta, mftAt * v->cluster, v->rec, v->recordSize) || !fixUp(v->rec, v->recordSize, "FILE")) goto fail;
    const uint8_t *a = findAttr(v, v->rec, AT_DATA, "", -1);
    if (!a || !a[8] || addAttr(v, &v->mft, a, true)) goto fail;
    if (findAttr(v, v->rec, AT_LIST, "", -1)) {
        NtfsData whole;
        if (loadAttr(v, 0, v->rec, AT_DATA, "", &whole)) goto fail;
        dropData(&v->mft);
        v->mft = whole;
    }
    // How this volume sorts names ($UpCase, record 10)
    NtfsData up;
    if (readRecord(v, 10, v->rec) || loadAttr(v, 10, v->rec, AT_DATA, "", &up)) goto fail;
    const bool ok = up.size == 65536 * 2 && !readData(v, &v->meta, &up, 0, (uint8_t *) v->upcase, 65536 * 2);
    dropData(&up);
    if (!ok) goto fail;
    for (int i = 0; i < 65536; i++) v->upcase[i] = (uint16_t) r16((uint8_t *) &v->upcase[i]);
    Folder *f;
    if (getFolder(v, 5, &f)) goto fail;
    free(b);
    return v;
fail:
    free(b);
    ntfsCloseVolume(v);
    return NULL;
}

void ntfsCloseVolume(NtfsVolume *v) {
    if (!v) return;
    for (int k = 0; k < 2; k++) {
        const Pool *pool = k ? &v->data : &v->meta;
        for (int i = 0; i < pool->n; i++) free(pool->p[i].data);
    }
    free(v->bounce);
    for (Block *b = v->all.next, *n; b; b = n) {
        n = b->next;
        free(b);
    }
    free(v);
}

void ntfsLabel(NtfsVolume *v, char *out, int size) {
    out[0] = 0;
    if (readRecord(v, 3, v->rec)) return; // $Volume
    const uint8_t *a = findAttr(v, v->rec, AT_LABEL, "", -1);
    if (a && !a[8] && !toUtf8(a + r16(a + 20), r32(a + 16) / 2, out, size)) out[0] = 0;
}

uint32_t ntfsClusterSize(const NtfsVolume *v) { return v->cluster; }
uint64_t ntfsClusters(const NtfsVolume *v) { return v->clusters; }
