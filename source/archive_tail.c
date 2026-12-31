#include "archive_tail.h"
#include <string.h>

void archiveTailInit(ArchiveTail *t, WuaReadFn read, void *user, uint64_t total, uint8_t *buf) {
    *t = (ArchiveTail){read, user, total, buf, total};
}

int archiveTailRead(void *tail, uint64_t offset, void *buf, uint32_t size) {
    ArchiveTail *t = tail;
    if (offset > t->total || size > t->total - offset) return -1;
    if (t->start == t->total && t->total - offset <= 4096) { // the footer: the tables will be next
        // About what they take: 40 bytes per MB of game data, and the file names. If it's too little, the rest is read normally
        uint64_t want = t->total / 12000 + 64 * 1024;
        if (want > TAIL_MAX - 4096) want = TAIL_MAX - 4096;
        const uint64_t start = t->total > want ? (t->total - want) & ~4095ull : 0; // whole sectors
        if (t->read(t->user, start, t->buf, (uint32_t) (t->total - start)) != 0) return -1;
        t->start = start;
    }
    uint32_t before = 0; // what comes before buf
    if (offset < t->start) {
        before = t->start - offset < size ? (uint32_t) (t->start - offset) : size;
        if (t->read(t->user, offset, buf, before) != 0) return -1;
    }
    if (size > before) memcpy((uint8_t *) buf + before, t->buf + (offset + before - t->start), size - before);
    return 0;
}
