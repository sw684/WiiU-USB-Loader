// WUA (ZArchive, as made by Cemu) reader for the WiiU USB Loader app, plugin and PC tools.
//
// Format (Exzap/ZArchive, all numbers big-endian):
//   [compressed data] 64 KiB blocks, each zstd-compressed (or stored as-is when its compressed size is 64 KiB)
//   [offset records]  per 16 blocks: u64 base offset + 16 x u16 (compressed size - 1)
//   [name table]      per name: 1-byte length (< 0x80) or 2 bytes ((b0 & 0x7F) | b1 << 7), then the bytes
//   [file tree]       16-byte entries; entry 0 is the root directory. A directory's children are contiguous and
//                     sorted by name (ASCII case-insensitive)
//   [footer]          144 bytes at the very end: section offsets/sizes, hash, total size, version, magic
// A Wii U WUA's root holds one folder per title: "<title id>_v<version>" with code/, content/ and meta/ in each.
//
// The archive can be one file or split into chunks: the caller supplies a read function over the whole (joined)
// archive; wua_source.c has one for stdio that understands "Game.wua" files and "Game.wua/00, 01, ..." folders.
//
// Not thread-safe: callers that read from several threads must lock around wuaRead.
// After wuaOpen nothing here allocates memory (the zstd context is static), so wuaRead is safe on game threads.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WUA_BLOCK_SIZE (64 * 1024)
// rawBufSize for wuaOpen: 1 MiB = 16 incompressible (stored) blocks, so a 1 MiB read of such data is one batch.
#define WUA_RAW_BATCH (1024 * 1024)

// Reads size bytes at offset of the whole archive into buf. Returns 0 on success.
typedef int (*WuaReadFn)(void *user, uint64_t offset, void *buf, uint32_t size);

typedef struct Wua Wua;

// cacheBlocks: decompressed 64 KiB blocks kept for small and partial reads (at least 2).
// rawBufSize: largest single read of compressed data (several blocks in one read for big file reads; >= 64 KiB).
// On failure returns NULL and writes the reason to err.
Wua *wuaOpen(WuaReadFn read, void *user, uint64_t totalSize, int cacheBlocks, uint32_t rawBufSize, char *err, size_t errSize);
void wuaClose(Wua *w);

#define WUA_ROOT 0
// Node index for a path relative to the archive root ("" or "/" is the root), or -1. Case-insensitive.
int32_t wuaLookup(const Wua *w, const char *path);
int wuaIsDir(const Wua *w, int32_t node);
uint64_t wuaFileSize(const Wua *w, int32_t node);
uint32_t wuaDirCount(const Wua *w, int32_t dir);
// The entry called name in a directory (case-insensitive), or -1.
int32_t wuaFindChild(const Wua *w, int32_t dir, const char *name);
int32_t wuaDirChild(const Wua *w, int32_t dir, uint32_t index); // -1 if out of range
// Copies the node's name (NUL-terminated, truncated to size). Returns its full length.
size_t wuaName(const Wua *w, int32_t node, char *out, size_t size);
uint32_t wuaNodeCount(const Wua *w);

// Reads up to len bytes of a file from offset. Returns the bytes read (0 at or past the end), or -1 on error.
int64_t wuaRead(Wua *w, int32_t node, uint64_t offset, void *buf, uint64_t len);

// Reads a whole small file into a malloc'd NUL-terminated buffer (NULL if missing, too big or unreadable).
char *wuaReadAll(Wua *w, const char *path, size_t maxSize, size_t *outSize);

// Statistics: blocks decompressed, raw reads issued, compressed bytes read.
void wuaStats(const Wua *w, uint64_t *blocks, uint64_t *reads, uint64_t *rawBytes);
// Optional: called (with the read function's user) right before each read of file data, with the archive offset where
// that file's data ends. Lets read-ahead stop at the end of the file (wua_readahead.h).
typedef void (*WuaLimitFn)(void *user, uint64_t fileEnd);
void wuaSetLimitFn(Wua *w, WuaLimitFn fn);

// Optional: big reads can have their blocks decompressed elsewhere, e.g. by several threads (see the plugin's
// decode_workers.cpp). The function decodes all count jobs, in any order, and returns 0, or -1 if one failed. It is
// called from wuaRead with at least WUA_MIN_JOBS and at most WUA_MAX_JOBS whole blocks; src and dst stay valid until it returns.
#define WUA_MIN_JOBS 3
#define WUA_MAX_JOBS 64
typedef struct {
    const uint8_t *src;
    uint8_t *dst; // WUA_BLOCK_SIZE
    uint32_t srcSize;
} WuaJob;
typedef int (*WuaDecodeFn)(void *user, const WuaJob *jobs, int count);
// written (may be NULL) is called for everything wuaRead itself puts in the caller's buffer, but not for those jobs.
typedef void (*WuaWrittenFn)(void *p, uint32_t size);
void wuaSetDecodeFn(Wua *w, WuaDecodeFn fn, void *user, WuaWrittenFn written);
// A decoder of one's own per thread, in memory of wuaDecoderSize() bytes. NULL if that failed.
size_t wuaDecoderSize(void);
void *wuaDecoderInit(void *mem);
int wuaDecode(void *decoder, const WuaJob *job); // 0, or -1

// Where a file's compressed data lies in the whole archive: [*first, *end) (for tests: which chunk holds it).
// Returns 0, or -1 for a directory, an empty file or a bad node.
int wuaFileArchiveRange(const Wua *w, int32_t node, uint64_t *first, uint64_t *end);

// CRC-32 (zlib/PNG polynomial); pass 0 to start, the previous result to continue.
uint32_t wuaCrc32(uint32_t crc, const void *data, size_t len);

#ifdef __cplusplus
}
#endif
