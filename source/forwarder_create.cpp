// Adapted from ConsoleUI::createForwarder in Maelle, Copyright 2026 michyprima, GPLv3.
#include "forwarder_create.h"
#include "wuhb.h"
#include "forwarder_rpx.h"
#include <coreinit/dynload.h>
#include <cstdio>
#include <cstdlib>
#include <sys/stat.h>
#include <sysapp/title.h>
#include "title_id.h"

// The loader's own path from the SD card root
static std::string appPath() {
    OSDynLoad_Module module;
    int (*getPath)(char *, uint32_t) = nullptr;
    char path[0x280] = {};
    std::string result;
    if (OSDynLoad_Acquire("homebrew_rpx_loader", &module) == OS_DYNLOAD_OK) {
        if (OSDynLoad_FindExport(module, OS_DYNLOAD_EXPORT_FUNC, "RL_GetPathOfRunningExecutable", (void **) &getPath) == OS_DYNLOAD_OK &&
            getPath(path, sizeof(path) - 1) == 0)
            result = path;
        OSDynLoad_Release(module);
    }
    std::string name = result.substr(result.rfind('/') + 1);
    // wiiload runs a temporary file, which a forwarder can't rely on
    return (name.empty() || name.rfind("temp", 0) == 0) ? "wiiu/apps/WiiUUSBLoader.wuhb" : result;
}

int forwarderCanStart(void) {
    if (SYSCheckTitleExists(USBLDR_TITLE_ID)) return 1;
    struct stat st;
    return stat(("fs:/vol/external01/" + appPath()).c_str(), &st) == 0;
}

int forwarderCreate(const char *target, const char *folder, const char *name, const char *author,
                    ForwarderReadFn read, const void *game) {
    std::vector<Wuhb::File> meta = { { "meta.ini", Wuhb::metaIni(name, author) } };
    for (const char *image : { "iconTex.tga", "bootTvTex.tga", "bootDrcTex.tga" }) {
        size_t size = 0;
        char *data  = read(game, image, &size);
        if (data) meta.push_back({ image, std::vector<uint8_t>(data, data + size) });
        free(data);
    }
    std::string paths = appPath() + "\n" + folder + "\n";
    std::vector<uint8_t> bundle = Wuhb::build({
        { "code", { { "root.rpx", std::vector<uint8_t>(forwarder_rpx, forwarder_rpx_end) } } },
        { "meta", meta },
        { "content", { { "forwarder.txt", std::vector<uint8_t>(paths.begin(), paths.end()) } } }
    });

    // Write elsewhere first, so an existing forwarder survives a failed write
    std::string temp = std::string(target) + ".tmp";
    FILE *out = fopen(temp.c_str(), "wb");
    if (!out) return -1;
    bool ok = fwrite(bundle.data(), 1, bundle.size(), out) == bundle.size();
    ok = !fclose(out) && ok;
    if (ok) remove(target);
    ok = ok && !rename(temp.c_str(), target);
    if (!ok) remove(temp.c_str());
    return ok ? 0 : -1;
}
