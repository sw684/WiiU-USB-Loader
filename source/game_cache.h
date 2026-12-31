// What the games list knows about each game, kept in a file between starts. Plain C, also built on the PC for tests.
// Nothing in it is trusted without its stamp: a number made from the game's file (size, dates, place on the drive), which
// the app takes from the drive on every start.
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct GameCache GameCache;

// Reads the file. tag: the app's version and data layout; a file with another tag, or a damaged one, is ignored.
// Never fails, except for lack of memory (NULL, which all functions here accept).
GameCache *gameCacheOpen(const char *path, const char *tag);
void gameCacheSetTag(GameCache *c, const char *tag); // for the next file
// The info and icon stored for a key, if its stamp is still the same. The pointers are good until gameCacheClose.
const void *gameCacheFind(const GameCache *c, const char *key, uint64_t stamp, uint32_t infoSize, const void **icon, uint32_t *iconSize);
// Every game that belongs in the next file, also those just found
void gameCacheKeep(GameCache *c, const char *key, uint64_t stamp, const void *info, uint32_t infoSize, const void *icon, uint32_t iconSize);
// Writes the file if anything is different. 1: written, 0: no need, -1: failed
int gameCacheSave(GameCache *c);
void gameCacheClose(GameCache *c);

#define GAME_STAMP_START 0xCBF29CE484222325ull
uint64_t gameStamp(uint64_t stamp, const void *data, size_t size); // FNV-1a

#ifdef __cplusplus
}
#endif
