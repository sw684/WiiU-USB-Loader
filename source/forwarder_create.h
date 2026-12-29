// Writes a Wii U Menu forwarder (.wuhb) for one game. Adapted from Maelle (michyprima), GPLv3.
#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
// Reads a file of the game's meta/ into malloc'ed memory, or returns NULL
typedef char *(*ForwarderReadFn)(const void *game, const char *name, size_t *size);
// Whether there's a loader that a forwarder can start: the title from 5usbldr.ipx, or the .wuhb on the SD card
int forwarderCanStart(void);
// folder: the game's folder or WUA name on the USB drive. Images may be missing. Returns 0 on success.
int forwarderCreate(const char *target, const char *folder, const char *name, const char *author,
                    ForwarderReadFn read, const void *game);
#ifdef __cplusplus
}
#endif
