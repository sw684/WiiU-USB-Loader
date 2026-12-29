// Fetches the Aroma plugin from the Stroopwafel plugin and loads it, the way Aroma's own wiiload plugin does.
//
// Aroma's functions are looked up here, not linked: with an Aroma that doesn't have them, a linked app wouldn't even open
// (error 160-2203).
#include "aroma_plugin.h"
#include "ios_patch.h"
#include <coreinit/dynload.h>
#include <coreinit/ios.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <whb/log.h>

// From libwupsbackend (wups_backend/import_defines.h), so that building the app doesn't need that library
#define INFO_VERSION 2
typedef struct {
    uint32_t infoVersion;
    char name[256], author[256], buildTimestamp[256], description[256], license[256], version[256], storageId[256];
    size_t size;
} PluginInfo;

#define LOG(FMT, ...) WHBLogPrintf("[usbloadiine] Aroma plugin: " FMT, ##__VA_ARGS__)

typedef uint32_t Handle;
typedef int32_t Result; // 0: ok
static struct {
    Result (*version)(uint32_t *out);
    Result (*loaded)(Handle *containers, uint32_t max, uint32_t *count, uint32_t *infoVersion);
    Result (*info)(const Handle *containers, PluginInfo *out, uint32_t count);
    Result (*dataOf)(const Handle *containers, Handle *data, uint32_t count);
    Result (*infoOfFile)(PluginInfo *out, char *file, size_t size);
    Result (*add)(Handle *data, char *file, size_t size);
    Result (*loadOnNextStart)(const Handle *data, uint32_t count);
} W;

static int findFunctions(void) {
    static const struct { const char *name; void *to; } fn[] = {
            {"WUPSGetAPIVersion", &W.version},
            {"WUPSGetLoadedPlugins", &W.loaded},
            {"WUPSGetMetaInformation", &W.info},
            {"WUPSGetPluginDataForContainerHandles", &W.dataOf},
            {"WUPSGetPluginMetaInformationByBuffer", &W.infoOfFile},
            {"WUPSLoadPluginAsDataByBuffer", &W.add},
            {"WUPSLoadAndLinkByDataHandle", &W.loadOnNextStart},
    };
    OSDynLoad_Module module;
    if (OSDynLoad_Acquire("homebrew_wupsbackend", &module) != OS_DYNLOAD_OK) return -1;
    for (size_t i = 0; i < sizeof fn / sizeof *fn; i++)
        if (OSDynLoad_FindExport(module, OS_DYNLOAD_EXPORT_FUNC, fn[i].name, (void **) fn[i].to) != OS_DYNLOAD_OK) {
            LOG("this Aroma has no %s", fn[i].name);
            return -1;
        }
    uint32_t v = 0;
    return W.version(&v) == 0 && v >= 2 ? 0 : -1;
}

// Size and checksum of the packed plugin
static uint32_t packed(uint32_t *sum) {
    static uint32_t in[16] __attribute__((aligned(0x40))), out[16] __attribute__((aligned(0x40)));
    int fd = IOS_Open(USBLDR_WAFEL_DEVICE, (IOSOpenMode) 0);
    if (fd < 0) return 0;
    memset(out, 0, sizeof out);
    in[0]   = IPC_USBLDR_PATCH_VERSION;
    int res = IOS_Ioctl(fd, 100, in, 4, out, 16);
    IOS_Close(fd);
    if (res != 0 || out[0] != USBLDR_WAFEL_MAGIC || out[1] != USBLDR_WAFEL_VERSION) return 0;
    if (sum) *sum = out[3];
    return out[2];
}
unsigned aromaPluginSize(void) { return packed(NULL); }

static char *fetch(uint32_t size, uint32_t sum) {
    enum { PART = 0x10000 };
    static uint32_t in[16] __attribute__((aligned(0x40)));
    char *file = memalign(0x40, (size + PART) & ~0x3Fu);
    int fd     = file ? IOS_Open(USBLDR_WAFEL_DEVICE, (IOSOpenMode) 0) : -1;
    uint32_t at = 0;
    while (fd >= 0 && at < size) {
        in[0]    = IPC_USBLDR_GET_AROMA_PLUGIN;
        in[1]    = at;
        uint32_t want = size - at < PART ? size - at : PART;
        if (IOS_Ioctl(fd, 100, in, 8, file + at, want) != (int) want) break;
        at += want;
    }
    if (fd >= 0) IOS_Close(fd);
    uint32_t s = 0x811C9DC5;
    for (uint32_t i = 0; i < at; i++) s = (s ^ (uint8_t) file[i]) * 0x01000193;
    if (file && at == size && s == sum) return file;
    LOG("fetching it failed: %lu of %lu bytes, checksum %08lX, not %08lX", (unsigned long) at, (unsigned long) size, (unsigned long) s, (unsigned long) sum);
    free(file);
    return NULL;
}

int aromaPluginLoad(char *err, size_t errSize) {
    enum { MAX = 128 };
    static Handle containers[MAX], data[MAX + 1];
    static PluginInfo mine, other;
    uint32_t sum = 0, size = packed(&sum), count = 0, infoVersion = 0, n = 0;
    if (!size) return 0;
    if (findFunctions() != 0) {
        snprintf(err, errSize, "This Aroma can't load the packed plugin. Update Aroma.");
        return -1;
    }
    char *file = fetch(size, sum);
    if (!file) {
        snprintf(err, errSize, "The packed plugin can't be read.");
        return -1;
    }
    int ret = -1;
    memset(&mine, 0, sizeof mine);
    snprintf(err, errSize, "Aroma doesn't accept the packed plugin. Update Aroma.");
    if (W.infoOfFile(&mine, file, size) != 0) goto out;
    if (W.loaded(containers, MAX, &count, &infoVersion) != 0 || infoVersion != INFO_VERSION) goto out;
    if (count >= MAX) goto out; // the list may not be complete, and what isn't in it would be unloaded

    // Aroma loads exactly the plugins in the list, so all the others have to be in it too
    for (uint32_t i = 0; i < count; i++) {
        memset(&other, 0, sizeof other);
        if (W.info(&containers[i], &other, 1) != 0 || !other.name[0]) goto out;
        if (strcmp(other.name, mine.name) == 0 && strcmp(other.author, mine.author) == 0) {
            if (strcmp(other.version, mine.version) == 0 && strcmp(other.buildTimestamp, mine.buildTimestamp) == 0) {
                LOG("%s (%s) is loaded already", mine.version, mine.buildTimestamp);
                ret = 0;
                goto out;
            }
            LOG("replacing %s (%s)", other.version, other.buildTimestamp);
            continue;
        }
        if (W.dataOf(&containers[i], &data[n], 1) != 0) goto out;
        n++;
    }
    if (W.add(&data[n], file, size) != 0) goto out;
    if (W.loadOnNextStart(data, n + 1) != 0) goto out;
    LOG("%s (%s), %lu bytes, loads with the game, next to %lu others", mine.version, mine.buildTimestamp, (unsigned long) size, (unsigned long) n);
    ret = 0;
out:
    free(file);
    return ret;
}
