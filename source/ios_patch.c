// Puts ios/patch.c into IOSU through stock Mocha, so no modified 00_mocha.rpx is needed.
//
// Mocha replaces calls in MCP with calls to small jump stubs, which load the address of its own function from a word next
// to them. Changing that word redirects the hook with one write, and its old value is what the new code passes everything
// else on to. The fourth hook isn't one of Mocha's: that call gets a stub of the same kind.
// All of it is read and checked before anything is written. It's in memory only: a reboot, or an IOSU reload, undoes it.
#include "ios_patch.h"
#include "ios_patch_bin.h"
#include <coreinit/ios.h>
#include <mocha/mocha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <whb/log.h>
#include <zlib.h>

#define LOG(FMT, ...) WHBLogPrintf("[usbloadiine] IOSU patch: " FMT, ##__VA_ARGS__)

// The calls in MCP that Mocha has replaced (0x0501dd78 and another call use the same stub)
static const uint32_t gCall[IOSPATCH_HOOKS] = {
        [IOSPATCH_LOADFILE] = 0x050254D6,
        [IOSPATCH_IOCTL100] = 0x05025242,
        [IOSPATCH_READCOS]  = 0x0501dd78,
        [IOSPATCH_TAIL]     = 0x0501de6a, // not replaced by stock Mocha
};
#define TAIL_TARGET 0x05058ff8 // what that call normally calls
// Mocha's code area in MCP ends with the environment's path, 256 bytes. Our stub goes in the last 16, if the path is
// shorter, and our code in the unused part before the path. It can't go just anywhere: the console only runs code from
// memory that was set up for it, so jumping into heap memory freezes it.
#define CUSTOM_START 0x05116000
#define ENV_PATH     0x0511FF00
#define STUB         0x0511FFF0
#define CODE_SIZE    sizeof(ios_patch_bin)
#define CODE         ((uint32_t) (ENV_PATH - CODE_SIZE))
#define BOOT_MARK    0x050BFFFC // see ios/patch.c
#define MOCHA_0_2_5  0x114E0720 // checksum of the code of Mocha v0.2.5, which ends 0x7A44 bytes after CUSTOM_START
#define SVC_FLUSH    0x52

static int rd(uint32_t at, uint32_t *v) { return Mocha_IOSUKernelRead32(at, v) == MOCHA_RESULT_SUCCESS ? 0 : -1; }
static int wr(uint32_t at, uint32_t v) { return Mocha_IOSUKernelWrite32(at, v) == MOCHA_RESULT_SUCCESS ? 0 : -1; } // also clears the instruction cache
static int svc(uint32_t id, uint32_t a, uint32_t b, int32_t *res) {
    uint32_t args[2] = {a, b};
    *res             = 0;
    return Mocha_IOSUCallSVC(id, args, 2, res) == MOCHA_RESULT_SUCCESS ? 0 : -1;
}

// The address a Thumb BL calls, 0 if there's no BL. The instruction may cross a word boundary.
static uint32_t callTarget(uint32_t at) {
    uint32_t a, b, op;
    if (rd(at & ~3u, &a) || rd((at & ~3u) + 4, &b)) return 0;
    op = at & 2 ? a << 16 | b >> 16 : a;
    if ((op & 0xF800F800) != 0xF000F800) return 0;
    int32_t off = (int32_t) ((op >> 16 & 0x7FF) << 21) >> 9; // upper 11 bits, signed, << 12
    return at + 4 + off + ((op & 0x7FF) << 1);
}
static uint32_t callTo(uint32_t at, uint32_t target) {
    uint32_t off = target - at - 4;
    return 0xF000F800 | (off >> 12 & 0x7FF) << 16 | (off >> 1 & 0x7FF);
}

// Finds the word a stub jumps through: "ldr r12, [pc, #n]; bx r12", after a few instructions. 0 if it isn't a stub.
static uint32_t stubWord(uint32_t stub) {
    uint32_t v, next;
    if (stub < CUSTOM_START || stub >= STUB + 16) return 0;
    for (uint32_t at = stub & ~3u; at < (stub & ~3u) + 20; at += 4) {
        if (rd(at, &v) || rd(at + 4, &next)) return 0;
        if ((v & 0xFFFFF000) == 0xE59FC000 && next == 0xE12FFF1C) return at + 8 + (v & 0xFFF);
    }
    return 0;
}

int iosPatchOpen(void) {
    int fd = IOS_Open(USBLDR_WAFEL_DEVICE, (IOSOpenMode) 0);
    return fd >= 0 ? fd : IOS_Open("/dev/mcp", (IOSOpenMode) 0);
}

int iosPatchSetLaunch(const char *text) {
    static uint32_t io[(4 + USBLDR_LAUNCH_MAX + 63) / 64 * 16] __attribute__((aligned(0x40)));
    size_t n = text ? strlen(text) : 0;
    if (n > USBLDR_LAUNCH_MAX) return -1;
    int fd = IOS_Open(USBLDR_WAFEL_DEVICE, (IOSOpenMode) 0); // not Mocha's: it answers 0 to commands it doesn't know
    if (fd < 0) return fd;
    io[0] = IPC_USBLDR_SET_LAUNCH;
    if (n) memcpy(&io[1], text, n);
    int res = IOS_Ioctl(fd, 100, io, 4 + n, NULL, 0);
    IOS_Close(fd);
    return res;
}

// The version of the Stroopwafel plugin, 0 if it isn't there
static uint32_t wafelVersion(void) {
    static uint32_t in[16] __attribute__((aligned(0x40))), out[16] __attribute__((aligned(0x40)));
    int fd = IOS_Open(USBLDR_WAFEL_DEVICE, (IOSOpenMode) 0);
    if (fd < 0) return 0;
    in[0]  = IPC_USBLDR_PATCH_VERSION;
    out[0] = out[1] = 0;
    int res = IOS_Ioctl(fd, 100, in, 4, out, 8);
    IOS_Close(fd);
    return res == 0 && out[0] == USBLDR_WAFEL_MAGIC ? out[1] : 0xFFFFFFFF;
}

// The version of our code that answers, 0 if none does
static uint32_t runningVersion(void) {
    static uint32_t in[16] __attribute__((aligned(0x40))), out[16] __attribute__((aligned(0x40)));
    int fd = IOS_Open("/dev/mcp", (IOSOpenMode) 0);
    if (fd < 0) return 0;
    in[0]  = IPC_USBLDR_PATCH_VERSION;
    out[0] = out[1] = 0; // stock Mocha returns 0 for commands it doesn't know, without a reply
    int res = IOS_Ioctl(fd, 100, in, 4, out, 8);
    IOS_Close(fd);
    return res == 0 && out[0] == IOSPATCH_MAGIC ? out[1] : 0;
}

// Replaces the call at gCall[IOSPATCH_TAIL] with one to our stub. Its two halves are in different words.
static int hookTail(void) {
    uint32_t at = gCall[IOSPATCH_TAIL], op = callTo(at, STUB), a, b;
    if (rd(at & ~3u, &a) || rd((at & ~3u) + 4, &b)) return -1;
    if (wr(at & ~3u, (a & 0xFFFF0000) | op >> 16) || wr((at & ~3u) + 4, op << 16 | (b & 0xFFFF))) return -1;
    return callTarget(at) == STUB ? 0 : -1;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t) p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// Finds the MCP part of Mocha in its .rpx: a table there has its address in MCP, its place in the file and its size.
// Returns the size if the code running now is the same, else 0. mocha: the memory from CUSTOM_START to CODE.
static uint32_t mochaSize(const uint8_t *file, size_t n, const uint8_t *mocha, uint32_t max) {
    if (n < 0x34 || memcmp(file, "\x7f" "ELF", 4) != 0) return 0;
    uint32_t shoff = be32(file + 0x20), count = file[0x30] << 8 | file[0x31], size = 0;
    if ((file[0x2E] << 8 | file[0x2F]) != 40 || shoff > n || count > (n - shoff) / 40) return 0;
    for (uint32_t s = 0; s < count && !size; s++) {
        const uint8_t *h = file + shoff + s * 40;
        uint32_t flags = be32(h + 8), addr = be32(h + 12), off = be32(h + 16), len = be32(h + 20);
        if (be32(h + 4) != 1 || off > n || len > n - off || len < 4) continue; // program data only
        const uint8_t *d = file + off;
        uint8_t *mem     = NULL;
        if (flags & 0x08000000) { // compressed: the size, then zlib
            uLongf out = be32(d);
            if (out < 12 || out > 0x400000 || !(mem = malloc(out))) continue;
            if (uncompress(mem, &out, d + 4, len - 4) != Z_OK) out = 0;
            d   = mem;
            len = (uint32_t) out;
        }
        for (uint32_t i = 0; i + 12 <= len; i += 4) {
            uint32_t at = be32(d + i + 4) - addr, sz = be32(d + i + 8);
            if (be32(d + i) != CUSTOM_START || at >= len || sz < 0x100 || sz > max || sz > len - at) continue;
            if (memcmp(d + at, mocha, sz) != 0) continue;
            size = sz;
            break;
        }
        free(mem);
    }
    return size;
}

// Is the memory from CODE to the environment path unused? It often has leftovers in it, so if it isn't empty, the size
// of Mocha's code decides: known for v0.2.5, else read from its file on the SD card.
static int areaIsFree(void) {
    static uint8_t mocha[0x0511FF00 - CUSTOM_START] __attribute__((aligned(0x40)));
    uint32_t max = CODE - CUSTOM_START, sum = 0x811C9DC5, size = 0, used = 0;
    if (Mocha_IOSUMemoryRead(CUSTOM_START, mocha, sizeof mocha) != MOCHA_RESULT_SUCCESS) return 0;
    for (uint32_t i = max; i < sizeof mocha; i++) used += mocha[i] != 0;
    if (!used) return 1;
    for (uint32_t i = 0; i < 0x7A44; i++) sum = (sum ^ mocha[i]) * 0x01000193;
    if (sum == MOCHA_0_2_5) return 1;

    static char env[0x100] __attribute__((aligned(0x40)));
    char path[0x140];
    if (Mocha_GetEnvironmentPath(env, sizeof env) != MOCHA_RESULT_SUCCESS) return 0;
    snprintf(path, sizeof path, "%s%s/modules/setup/00_mocha.rpx", env[0] == '/' ? "fs:" : "", env);
    FILE *f = fopen(path, "rb");
    if (!f) {
        LOG("can't open %s", path);
        return 0;
    }
    size_t n = 0, room = 0x100000; // the file has about 70 KB
    uint8_t *file = malloc(room);
    if (file) n = fread(file, 1, room, f);
    fclose(f);
    if (n && n < room) size = mochaSize(file, n, mocha, max);
    free(file);
    LOG("Mocha %08lX: %lu bytes of code, room up to %lu", (unsigned long) sum, (unsigned long) size, (unsigned long) max);
    return size != 0;
}

int iosPatchInstall(char *err, size_t errSize) {
    static uint8_t image[CODE_SIZE] __attribute__((aligned(0x40)));
    static uint8_t check[CODE_SIZE] __attribute__((aligned(0x40)));
    _Static_assert(CODE % 0x40 == 0 && CODE >= CUSTOM_START + 0x8080, "ios/patch.c has grown into Mocha's code");
    uint32_t word[IOSPATCH_HOOKS], version = runningVersion(), tail = callTarget(gCall[IOSPATCH_TAIL]), v;
    int32_t res;

    uint32_t wafel = wafelVersion();
    if (wafel == USBLDR_WAFEL_VERSION) {
        LOG("using the Stroopwafel plugin, version %lu", (unsigned long) wafel);
        return 0;
    }
    if (wafel) {
        snprintf(err, errSize, "5usbldr.ipx and this app don't match. Update both.");
        return -1;
    }
    if (version && version != IOSPATCH_VERSION) {
        snprintf(err, errSize, "Another version of this app was used. Turn the console off and on.");
        return -1;
    }
    if (version && tail == STUB) return 0;
    if (version && tail == TAIL_TARGET) { // an IOSU reload brings back MCP's code, but keeps Mocha's area with ours in it
        LOG("restoring hook %d after a reload", IOSPATCH_TAIL);
        if (hookTail() == 0) return 0;
        snprintf(err, errSize, "Hook %d can't be set. Turn the console off and on.", IOSPATCH_TAIL);
        return -1;
    }
    if (tail != TAIL_TARGET && tail != STUB && stubWord(tail)) {
        LOG("the Mocha build of WiiU USB Loader is installed, using that");
        return 0;
    }

    // Look first
    memcpy(image, ios_patch_bin, sizeof image);
    IosPatchHeader *h      = (IosPatchHeader *) image;
    h->orig[IOSPATCH_TAIL] = TAIL_TARGET + 1; // Thumb
    word[IOSPATCH_TAIL]    = STUB + 12;
    if (tail != TAIL_TARGET) {
        snprintf(err, errSize, "Hook %d isn't as expected (%08lX)", IOSPATCH_TAIL, (unsigned long) tail);
        return -1;
    }
    for (int i = 0; i < IOSPATCH_TAIL; i++) {
        uint32_t target = callTarget(gCall[i]);
        word[i]         = target ? stubWord(target) : 0;
        if (!word[i] || rd(word[i], &h->orig[i]) || h->orig[i] < CUSTOM_START || h->orig[i] >= CODE) {
            snprintf(err, errSize, "Hook %d isn't as expected (call to %08lX, word at %08lX)", i, (unsigned long) target, (unsigned long) word[i]);
            return -1;
        }
        LOG("hook %d: stub %08lX, word %08lX -> %08lX", i, (unsigned long) target, (unsigned long) word[i], (unsigned long) h->orig[i]);
    }
    int ends = 0;
    for (uint32_t at = ENV_PATH; at < STUB && !ends; at += 4) {
        if (rd(at, &v)) break;
        ends = !(v & 0xFF) || !(v & 0xFF00) || !(v & 0xFF0000) || !(v & 0xFF000000);
    }
    if (!ends || rd(BOOT_MARK, &v) || v != 0 || !areaIsFree()) {
        snprintf(err, errSize, "No free memory next to Mocha. Update Aroma and try again.");
        return -1;
    }

    // Then the code, which nothing jumps to yet
    LOG("writing %u bytes to %08lX", (unsigned) sizeof image, (unsigned long) CODE);
    if (Mocha_IOSUMemoryWrite(CODE, image, sizeof image) != MOCHA_RESULT_SUCCESS || svc(SVC_FLUSH, CODE, sizeof image, &res) ||
        Mocha_IOSUMemoryRead(CODE, check, sizeof check) != MOCHA_RESULT_SUCCESS || memcmp(image, check, sizeof image) != 0 ||
        wr(STUB, 0x477846C0) ||     // bx pc; nop
        wr(STUB + 4, 0xE59FC000) || // ldr r12, [pc]
        wr(STUB + 8, 0xE12FFF1C)) { // bx r12
        snprintf(err, errSize, "Couldn't write the code");
        return -1;
    }

    // Then the hooks: first the one that can answer. The log shows how far it got if the console freezes.
    static const int order[] = {IOSPATCH_IOCTL100, IOSPATCH_LOADFILE, IOSPATCH_READCOS, IOSPATCH_TAIL};
    for (int k = 0; k < IOSPATCH_HOOKS; k++) {
        int i = order[k];
        LOG("setting hook %d", i);
        int bad = wr(word[i], CODE + h->entry[i]) || (i == IOSPATCH_TAIL && hookTail() != 0);
        if (k == 0 && !bad) {
            LOG("calling the code");
            bad = runningVersion() != IOSPATCH_VERSION;
        }
        if (bad) {
            for (int j = 0; j <= k; j++)
                if (order[j] != IOSPATCH_TAIL) wr(word[order[j]], h->orig[order[j]]);
            snprintf(err, errSize, "Hook %d doesn't work. Turn the console off and on.", i);
            return -1;
        }
    }
    LOG("version %d is running", IOSPATCH_VERSION);
    return 0;
}
