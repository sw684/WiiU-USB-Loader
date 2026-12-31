// For the games scan: the end of an archive, where its tables are, in one big read instead of a dozen small ones that
// begin with a jump backwards. Plain C, also built on the PC for tests.
#pragma once
#include "../wua/wua.h"

#define TAIL_MAX (1024 * 1024)

typedef struct {
    WuaReadFn read; // the archive
    void *user;
    uint64_t total;
    uint8_t *buf;   // TAIL_MAX bytes, 64-byte aligned: then the drive's data goes straight in
    uint64_t start; // buf holds the archive from here to its end; total: nothing yet
} ArchiveTail;

void archiveTailInit(ArchiveTail *t, WuaReadFn read, void *user, uint64_t total, uint8_t *buf);
int archiveTailRead(void *tail, uint64_t offset, void *buf, uint32_t size); // a WuaReadFn
