// The Aroma plugin that comes inside the Stroopwafel plugin (5usbldr.ipx)
#pragma once
#include <stddef.h>

// The size of the packed plugin, 0 if there's none (no Stroopwafel plugin)
unsigned aromaPluginSize(void);

// Hands the packed plugin to Aroma, which loads it when the next app starts and keeps it until the console is turned off.
// Does nothing if there's none, or if the same one is loaded already. Returns 0, or -1 and the reason in err.
int aromaPluginLoad(char *err, size_t errSize);
