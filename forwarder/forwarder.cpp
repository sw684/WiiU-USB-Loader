/*
    Copyright 2026 michyprima

    This file is part of Maelle.

    Maelle is free software: you can redistribute it and/or modify it
    under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    Maelle is distributed in the hope that it will be useful, but
    WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
    General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Maelle. If not, see <https://www.gnu.org/licenses/>.
*/

// Adapted from Maelle for WiiU USB Loader: starts the loader with a game
// content/forwarder.txt has the loader's path from the SD card root, then the game's folder name on the USB drive

#include <algorithm>
#include <coreinit/debug.h>
#include <coreinit/dynload.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <cstdio>
#include <string>
#include <sysapp/args.h>
#include <sysapp/launch.h>
#include <sysapp/title.h>
#include <whb/log.h>
#include <whb/log_console.h>
#include <whb/proc.h>
#include "../source/title_id.h"

static std::string start() {
    // Read the paths
    std::string paths[2];
    FILE *file = fopen("fs:/vol/content/forwarder.txt", "rb");
    if (!file) return "This forwarder's files can't be read.";
    for (int c, i = 0; i < 2 && (c = fgetc(file)) != EOF;) {
        if (c == '\n') i++;
        else paths[i] += char(c);
    }
    fclose(file);

    // The app's path, a zero and the game's folder: the app reads it the same way however it was started
    std::string text = "fs:/vol/external01/" + paths[0] + std::string(1, '\0') + "usbgame:" + paths[1] + std::string(1, '\0');
    SYSStandardArgsIn args = { text.c_str(), (uint32_t)text.size() };

    // The loader that 5usbldr.ipx puts on the Wii U Menu, if it's there. Otherwise the .wuhb on the SD card
    if (SYSCheckTitleExists(USBLDR_TITLE_ID)) {
        OSReport("[usbldr shortcut] starting the title for %s\n", paths[1].c_str());
        _SYSLaunchTitleWithStdArgsInNoSplash(USBLDR_TITLE_ID, &args);
        return "";
    }
    OSReport("[usbldr shortcut] no title: starting sd:/%s for %s\n", paths[0].c_str(), paths[1].c_str());

    // Have Aroma load Maelle the next time its wrapper app starts, as librpxloader does
    OSDynLoad_Module module;
    int (*prepare)(const char*) = nullptr;
    if (OSDynLoad_Acquire("homebrew_rpx_loader", &module) != OS_DYNLOAD_OK || OSDynLoad_FindExport(module,
            OS_DYNLOAD_EXPORT_FUNC, "RL_PrepareLaunchFromSD", (void**)&prepare) != OS_DYNLOAD_OK)
        return "Aroma's RPXLoadingModule wasn't found.";
    if (prepare(paths[0].c_str()) != 0)
        return "WiiU USB Loader isn't at sd:/" + paths[0] + "\n\nPut it there, or install 5usbldr.ipx.";

    // Start the wrapper app, as libmocha does
    uint64_t title = _SYSGetSystemApplicationTitleId(SYSTEM_APP_ID_HEALTH_AND_SAFETY);
    if (!SYSCheckTitleExists(title)) title = _SYSGetSystemApplicationTitleId(SYSTEM_APP_ID_DAILY_LOG);
    _SYSLaunchTitleWithStdArgsInNoSplash(title, &args);
    return "";
}

int main() {
    WHBProcInit();

    // Show what went wrong if the loader can't be started, until the app is closed from the HOME menu
    std::string error = start();
    if (!error.empty()) {
        WHBLogConsoleInit();
        for (size_t i = 0, end; i <= error.size(); i = end + 1) {
            end = std::min(error.find('\n', i), error.size());
            WHBLogPrint(error.substr(i, end - i).c_str());
        }
        WHBLogPrint("");
        WHBLogPrint("Press HOME to close this.");
    }

    while (WHBProcIsRunning()) {
        if (!error.empty()) WHBLogConsoleDraw();
        OSSleepTicks(OSMillisecondsToTicks(16));
    }
    if (!error.empty()) WHBLogConsoleFree();
    WHBProcShutdown();
    return 0;
}
