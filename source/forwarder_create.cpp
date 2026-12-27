// Adapted from ConsoleUI::createForwarder in Maelle, Copyright 2026 michyprima, GPLv3.
#include "forwarder_create.h"
#include "wuhb.h"
#include "forwarder_rpx.h"
#include <coreinit/dynload.h>
#include <cstdio>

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

static void addFile(std::vector<Wuhb::File> &files, const std::string &dir, const char *name) {
    FILE *f = fopen((dir + "/" + name).c_str(), "rb");
    if (!f) return;
    std::vector<uint8_t> data;
    uint8_t buf[4096];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) data.insert(data.end(), buf, buf + n);
    bool ok = !ferror(f);
    fclose(f);
    if (ok) files.push_back({ name, data });
}

int forwarderCreate(const char *target, const char *folder, const char *name, const char *author,
                    const char *metaDir) {
    std::vector<Wuhb::File> meta = { { "meta.ini", Wuhb::metaIni(name, author) } };
    for (const char *image : { "iconTex.tga", "bootTvTex.tga", "bootDrcTex.tga" })
        addFile(meta, metaDir, image);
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
