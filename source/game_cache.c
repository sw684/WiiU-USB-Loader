#include "game_cache.h"
#include "../wua/wua.h" // wuaCrc32
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAGIC    0x55474C31 // "UGL1"
#define MAX_SIZE (64u * 1024 * 1024)

typedef struct {
    uint32_t magic, count, size, crc; // of what follows
    char tag[48];
} Header;

typedef struct {
    uint64_t stamp;
    uint32_t keySize, infoSize, iconSize, next; // key with its 0; next: this record's size. Each part starts at a multiple of 8
} Record;

struct GameCache {
    char path[256], tag[48];
    uint8_t *old, *data; // the records read, and those for the next file
    uint32_t oldSize, oldCount, size, room, count;
    int failed;
};

static uint32_t up(uint32_t n) { return (n + 7) & ~7u; }

uint64_t gameStamp(uint64_t h, const void *data, size_t size) {
    const uint8_t *p = data;
    while (size--) h = (h ^ *p++) * 0x100000001B3ull;
    return h;
}

// Checks one record; NULL if it doesn't fit in what's left
static const Record *recordAt(const GameCache *c, uint32_t pos) {
    if (c->oldSize - pos < sizeof(Record)) return NULL;
    const Record *r     = (const Record *) (c->old + pos);
    const uint32_t left = c->oldSize - pos - sizeof(Record);
    if (!r->keySize || r->keySize > left || r->infoSize > left || r->iconSize > left) return NULL;
    const uint64_t need = sizeof(Record) + (uint64_t) up(r->keySize) + up(r->infoSize) + up(r->iconSize);
    if (need != r->next || need > c->oldSize - pos || ((const char *) (r + 1))[r->keySize - 1]) return NULL;
    return r;
}

static void load(GameCache *c) {
    FILE *f = fopen(c->path, "rb");
    if (!f) return;
    Header h;
    if (fread(&h, 1, sizeof h, f) == sizeof h && h.magic == MAGIC && !memcmp(h.tag, c->tag, sizeof h.tag) && h.size && h.size <= MAX_SIZE &&
        (c->old = malloc(h.size)) != NULL && fread(c->old, 1, h.size, f) == h.size && wuaCrc32(0, c->old, h.size) == h.crc) {
        c->oldSize   = h.size;
        uint32_t pos = 0, n = 0;
        for (const Record *r; pos < h.size && (r = recordAt(c, pos)); n++) pos += r->next;
        if (pos == h.size && n == h.count) c->oldCount = n;
        else c->oldSize = 0;
    }
    fclose(f);
}

GameCache *gameCacheOpen(const char *path, const char *tag) {
    GameCache *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    snprintf(c->path, sizeof c->path, "%s", path);
    snprintf(c->tag, sizeof c->tag, "%s", tag);
    load(c);
    return c;
}

void gameCacheSetTag(GameCache *c, const char *tag) {
    if (!c) return;
    memset(c->tag, 0, sizeof c->tag);
    snprintf(c->tag, sizeof c->tag, "%s", tag);
}

const void *gameCacheFind(const GameCache *c, const char *key, uint64_t stamp, uint32_t infoSize, const void **icon, uint32_t *iconSize) {
    if (!c) return NULL;
    const uint32_t keySize = (uint32_t) strlen(key) + 1;
    for (uint32_t pos = 0; pos < c->oldSize;) {
        const Record *r = (const Record *) (c->old + pos);
        if (r->stamp == stamp && r->keySize == keySize && r->infoSize == infoSize && !memcmp(r + 1, key, keySize)) {
            const uint8_t *info = (const uint8_t *) (r + 1) + up(keySize);
            *icon     = info + up(infoSize);
            *iconSize = r->iconSize;
            return info;
        }
        pos += r->next;
    }
    return NULL;
}

void gameCacheKeep(GameCache *c, const char *key, uint64_t stamp, const void *info, uint32_t infoSize, const void *icon, uint32_t iconSize) {
    if (!c || c->failed) return;
    Record r = {stamp, (uint32_t) strlen(key) + 1, infoSize, iconSize, 0};
    r.next   = sizeof r + up(r.keySize) + up(infoSize) + up(iconSize);
    if (r.next > c->room - c->size) {
        const uint32_t room = c->room * 2 + r.next + 256 * 1024;
        uint8_t *p          = room > MAX_SIZE ? NULL : realloc(c->data, room);
        if (!p) { c->failed = 1; return; }
        c->data = p;
        c->room = room;
    }
    uint8_t *p = c->data + c->size;
    memset(p, 0, r.next);
    memcpy(p, &r, sizeof r);
    p += sizeof r;
    memcpy(p, key, r.keySize);
    p += up(r.keySize);
    memcpy(p, info, infoSize);
    if (iconSize) memcpy(p + up(infoSize), icon, iconSize);
    c->size += r.next;
    c->count++;
}

int gameCacheSave(GameCache *c) {
    if (!c || c->failed) return -1;
    if (c->count == c->oldCount && c->size == c->oldSize && (!c->size || !memcmp(c->old, c->data, c->size))) return 0;
    if (!c->count) return 0; // no games: maybe the wrong drive. What's there does no harm
    Header h = {MAGIC, c->count, c->size, wuaCrc32(0, c->data, c->size), {0}};
    memcpy(h.tag, c->tag, sizeof h.tag);
    FILE *f = fopen(c->path, "wb"); // not finished: the checksum tells
    if (!f) return -1;
    int ok = fwrite(&h, 1, sizeof h, f) == sizeof h && fwrite(c->data, 1, c->size, f) == c->size;
    ok     = fclose(f) == 0 && ok;
    if (!ok) remove(c->path);
    return ok ? 1 : -1;
}

void gameCacheClose(GameCache *c) {
    if (!c) return;
    free(c->old);
    free(c->data);
    free(c);
}
