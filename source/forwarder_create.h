// Writes a Wii U Menu forwarder (.wuhb) for one game. Adapted from Maelle (michyprima), GPLv3.
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
// Image paths may point to missing files. Returns 0 on success.
int forwarderCreate(const char *target, const char *folder, const char *name, const char *author,
                    const char *metaDir);
#ifdef __cplusplus
}
#endif
