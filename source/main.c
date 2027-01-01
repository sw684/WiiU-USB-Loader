// WiiU USB Loader launcher (phase 5).
// Lists the games on a FAT32 USB drive (read with libfat over Mocha's raw USB access): folders and .wua
// archives in usb:/wiiu/games (an archive is one file, or a folder Game.wua/ of chunks 00, 01, ... when bigger than FAT32
// allows). Shows their name and icon from meta/, and launches the chosen one:
//   1. empty sd:/wiiu/usbloader/cache, then copy its code/ folder to cache/<ID>/code; with an update/ folder,
//      update/code is merged over it into cache/<ID>/code-v<update version> (from a WUA: the same, extracted)
//   2. put ios/patch.c into IOSU and tell it (IPC 0xE0) to serve that code dir to the next host launch
//   3. leave a note in the Stroopwafel plugin (without it: sd:/wiiu/usbloader/pending.txt) for the WiiU USB Loader plugin (content + save redirection)
//   4. launch Daily Log as the host
// Needs: Aroma's own Mocha, and WiiUUSBLoader.wps loaded.
#include "archive_tail.h"
#include "forwarder_create.h"
#include "game_cache.h"
#include "carousel.h"
#include "search.h"
#include "aroma_plugin.h"
#include "ios_patch.h"
#include "ntfs_dev.h"
#include "usb_disc.h"
#include "usb_partition.h"
#include "wua.h"
#include "wua_source.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <coreinit/ios.h>
#include <coreinit/memory.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <fat.h>
#include <mocha/mocha.h>
#include <padscore/kpad.h>
#include <png.h>
#include <sndcore2/core.h>
#include <sysapp/args.h>
#include <sysapp/launch.h>
#include <sysapp/title.h>
#include <vpad/input.h>
#include <whb/log.h>
#include <whb/log_udp.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define APP_VERSION "v0.12.3" // keep in step with both plugins and the release tag
#define USB_GAMES "usb:/wiiu/games"
#define USB_WUA   "usb:/wiiu/wua" // where archives went up to v0.9.1: still read
#define SD_ROOT   "fs:/vol/external01/"
#define CACHE_DIR "wiiu/usbloader/cache" // relative to SD root (Mocha takes SD-relative paths)
#define USB_CACHE "usb:/" CACHE_DIR       // a WUA's unpacked code, read by ios/patch.c through a map (sendCodeMap)
#define PENDING   SD_ROOT "wiiu/usbloader/pending.txt"

#define SCREEN_W 1280
#define SCREEN_H 720

#define LOG(FMT, ...) WHBLogPrintf("[usbloadiine] " FMT, ##__VA_ARGS__)

// ---------------------------------------------------------------- rendering

static SDL_Renderer *gRen;
static TTF_Font *gFontBig, *gFont, *gFontSmall;

static const SDL_Color WHITE = {255, 255, 255, 255};
static const SDL_Color GREY  = {150, 160, 175, 255};
static const SDL_Color DIM   = {95, 100, 110, 255};
static const SDL_Color RED   = {255, 110, 110, 255};
static const SDL_Color GREEN = {120, 220, 140, 255};

// Text textures are cached by (font, colour, string) so each frame doesn't re-render them.
typedef struct {
    TTF_Font *font;
    SDL_Color color;
    char text[256];
    SDL_Texture *tex;
    int w, h;
} TextCache;
static TextCache gCache[96];
static int gCacheCount;

static void clearTextCache(void) {
    for (int i = 0; i < gCacheCount; i++) SDL_DestroyTexture(gCache[i].tex);
    gCacheCount = 0;
}

static TextCache *textTex(TTF_Font *font, SDL_Color c, const char *text) {
    for (int i = 0; i < gCacheCount; i++) {
        TextCache *t = &gCache[i];
        if (t->font == font && t->color.r == c.r && t->color.g == c.g && t->color.b == c.b && strcmp(t->text, text) == 0)
            return t;
    }
    if (gCacheCount == (int) (sizeof gCache / sizeof gCache[0])) clearTextCache();
    SDL_Surface *s = TTF_RenderUTF8_Blended(font, text[0] ? text : " ", c);
    if (!s) return NULL;
    TextCache *t = &gCache[gCacheCount];
    t->tex       = SDL_CreateTextureFromSurface(gRen, s);
    t->w         = s->w;
    t->h         = s->h;
    SDL_FreeSurface(s);
    if (!t->tex) return NULL;
    t->font  = font;
    t->color = c;
    snprintf(t->text, sizeof t->text, "%s", text);
    gCacheCount++;
    return t;
}

// align: 0 left, 1 centre, 2 right. Text wider than maxW (if > 0) is clipped.
static void drawText(TTF_Font *font, SDL_Color c, int x, int y, int align, int maxW, const char *fmt, ...) {
    char buf[256];
    va_list va;
    va_start(va, fmt);
    vsnprintf(buf, sizeof buf, fmt, va);
    va_end(va);
    TextCache *t = textTex(font, c, buf);
    if (!t) return;
    int w = (maxW > 0 && t->w > maxW) ? maxW : t->w;
    if (align == 1) x -= w / 2;
    if (align == 2) x -= w;
    SDL_Rect src = {0, 0, w, t->h}, dst = {x, y, w, t->h};
    SDL_RenderCopy(gRen, t->tex, &src, &dst);
}

static void fillRect(int x, int y, int w, int h, Uint8 r, Uint8 g, Uint8 b) {
    SDL_SetRenderDrawColor(gRen, r, g, b, 255);
    SDL_Rect rc = {x, y, w, h};
    SDL_RenderFillRect(gRen, &rc);
}

// ---- button icons for the hint bar, drawn from shapes

// A circle, or a pill when cx0 and cx1 differ, with a soft one-pixel edge so it doesn't look jagged
static void fillStadium(float cx0, float cx1, float cy, float r, SDL_Color c) {
    enum { N = 24, P = 2 * (N + 1) };
    SDL_Vertex v[1 + 2 * P];
    int idx[P * 9];
    int n = 0;
    SDL_Color clear = c;
    clear.a = 0;
    v[0] = (SDL_Vertex){{(cx0 + cx1) / 2, cy}, c, {0, 0}};
    for (int i = 0; i < P; i++) {
        int k    = i % (N + 1);
        float a  = (i <= N ? -1.5707963f : 1.5707963f) + 3.1415927f * k / N;
        float cx = i <= N ? cx1 : cx0, co = cosf(a), si = sinf(a);
        v[1 + i]     = (SDL_Vertex){{cx + (r - 0.7f) * co, cy + (r - 0.7f) * si}, c, {0, 0}};
        v[1 + P + i] = (SDL_Vertex){{cx + (r + 0.7f) * co, cy + (r + 0.7f) * si}, clear, {0, 0}};
    }
    for (int i = 0; i < P; i++) {
        int j = (i + 1) % P, in0 = 1 + i, in1 = 1 + j, out0 = 1 + P + i, out1 = 1 + P + j;
        int q[] = {0, in0, in1, in0, out0, in1, in1, out0, out1};
        for (int k = 0; k < 9; k++) idx[n++] = q[k];
    }
    SDL_BlendMode old;
    SDL_GetRenderDrawBlendMode(gRen, &old);
    SDL_SetRenderDrawBlendMode(gRen, SDL_BLENDMODE_BLEND);
    SDL_RenderGeometry(gRen, NULL, v, 1 + 2 * P, idx, n);
    SDL_SetRenderDrawBlendMode(gRen, old);
}

static void fillCircle(float cx, float cy, float r, SDL_Color c) { fillStadium(cx, cx, cy, r, c); }

static void fillTriangle(SDL_FPoint a, SDL_FPoint b, SDL_FPoint c, SDL_Color col) {
    SDL_Vertex v[3] = {{a, col, {0, 0}}, {b, col, {0, 0}}, {c, col, {0, 0}}};
    SDL_RenderGeometry(gRen, NULL, v, 3, NULL, 0);
}

static void rect(int x, int y, int w, int h, SDL_Color c) { fillRect(x, y, w, h, c.r, c.g, c.b); }

// Draws the icon named between { } at x, centred on cy. Returns its width.
static int drawIcon(const char *name, int x, int cy) {
    const SDL_Color face = {222, 228, 238, 255}, ink = {30, 38, 52, 255};
    if (!strcmp(name, "-") || !strcmp(name, "+")) {
        fillStadium(x + 11, x + 29, cy, 11, face);
        rect(x + 13, cy - 2, 14, 4, ink);
        if (name[0] == '+') rect(x + 18, cy - 7, 4, 14, ink);
        return 40;
    }
    if (!strcmp(name, "HOME")) {
        fillCircle(x + 15, cy, 15, face);
        fillTriangle((SDL_FPoint){x + 15, cy - 10}, (SDL_FPoint){x + 5, cy}, (SDL_FPoint){x + 25, cy}, ink);
        rect(x + 9, cy, 12, 9, ink);
        rect(x + 13, cy + 3, 4, 6, face);
        return 30;
    }
    if (!strcmp(name, "DPAD") || !strcmp(name, "LR")) {
        SDL_Color on = face, off = {95, 100, 110, 255};
        rect(x + 10, cy - 15, 10, 30, name[0] == 'D' ? on : off);
        rect(x, cy - 5, 30, 10, on);
        return 30;
    }
    char letter[2] = {name[0], 0}; // A, B, X or Y
    fillCircle(x + 15, cy, 15, face);
    drawText(gFontSmall, ink, x + 15, cy - TTF_FontHeight(gFontSmall) / 2, 1, 0, "%s", letter);
    return 30;
}

// Hint text with icons: "{A} Start    {-} Change view". Names: A B X Y + - HOME DPAD LR
static void drawHint(const char *hint) {
    int x = 40, cy = SCREEN_H - 28;
    while (*hint) {
        if (*hint == '{') {
            char name[8] = {0};
            const char *end = strchr(hint, '}');
            if (end && end - hint - 1 < (int) sizeof name) {
                memcpy(name, hint + 1, end - hint - 1);
                x += drawIcon(name, x, cy) + 10;
                hint = end + 1;
                continue;
            }
        }
        char part[128];
        size_t n = strcspn(hint + 1, "{") + 1;
        if (n >= sizeof part) n = sizeof part - 1;
        memcpy(part, hint, n);
        part[n] = 0;
        drawText(gFontSmall, GREY, x, SCREEN_H - 44, 0, 0, "%s", part);
        int w = 0;
        TTF_SizeUTF8(gFontSmall, part, &w, NULL);
        x += w;
        hint += n;
    }
}

static int gPluginLoaded = -1;  // -1: not checked yet
static char gDriveName[40];     // the drive in use, for the header

static void drawFrame(const char *hint) {
    fillRect(0, 0, SCREEN_W, SCREEN_H, 18, 22, 30);
    fillRect(0, 0, SCREEN_W, 80, 30, 38, 52);
    drawText(gFontBig, WHITE, 40, 16, 0, 0, "WiiU USB Loader");
    drawText(gFontSmall, GREY, SCREEN_W - 40, gPluginLoaded < 0 ? 26 : 8, 2, 0, "%s%s" APP_VERSION, gDriveName, gDriveName[0] ? "  -  " : "");
    if (gPluginLoaded == 0) drawText(gFontSmall, RED, SCREEN_W - 40, 42, 2, 0, "WiiU USB Loader plugin not installed");
    else if (gPluginLoaded == 1) drawText(gFontSmall, GREEN, SCREEN_W - 40, 42, 2, 0, "Plugin installed");
    fillRect(0, SCREEN_H - 56, SCREEN_W, 56, 30, 38, 52);
    if (hint) drawHint(hint);
}

// ---------------------------------------------------------------- input (VPAD + Wii Remote/Pro/Classic via KPAD)

enum { BTN_UP = 1, BTN_DOWN = 2, BTN_LEFT = 4, BTN_RIGHT = 8, BTN_A = 16, BTN_B = 32, BTN_PLUS = 64, BTN_MINUS = 1 << 13, BTN_Y = 1 << 12, BTN_X = 1 << 14 };

static uint32_t gHeld, gPressed;
static int gTouching, gTouchX, gTouchY; // GamePad touchscreen, in 1280x720
static int gRepeatTimer;

static void pollInput(void) {
    static uint32_t vpadHeld;
    uint32_t held = 0;
    VPADStatus v;
    VPADReadError verr;
    if (VPADRead(VPAD_CHAN_0, &v, 1, &verr) > 0 && verr == VPAD_READ_SUCCESS) {
        vpadHeld = 0;
        if (v.hold & VPAD_BUTTON_UP) vpadHeld |= BTN_UP;
        if (v.hold & VPAD_BUTTON_DOWN) vpadHeld |= BTN_DOWN;
        if (v.hold & VPAD_BUTTON_LEFT) vpadHeld |= BTN_LEFT;
        if (v.hold & VPAD_BUTTON_RIGHT) vpadHeld |= BTN_RIGHT;
        if (v.hold & VPAD_BUTTON_A) vpadHeld |= BTN_A;
        VPADTouchData tp;
        VPADGetTPCalibratedPointEx(VPAD_CHAN_0, VPAD_TP_1280X720, &tp, &v.tpNormal);
        static int away; // one missed reading isn't a lifted finger
        if (!tp.touched) { if (++away > 1) gTouching = 0; }
        else if (tp.validity == VPAD_VALID) { away = 0; gTouching = 1; gTouchX = tp.x; gTouchY = tp.y; }
        if (v.hold & VPAD_BUTTON_B) vpadHeld |= BTN_B;
        if (v.hold & VPAD_BUTTON_PLUS) vpadHeld |= BTN_PLUS;
        if (v.hold & VPAD_BUTTON_Y) vpadHeld |= BTN_Y;
        if (v.hold & VPAD_BUTTON_X) vpadHeld |= BTN_X;
            if (v.hold & VPAD_BUTTON_MINUS) vpadHeld |= BTN_MINUS;
        if (v.leftStick.x < -0.6f) vpadHeld |= BTN_LEFT;
        if (v.leftStick.x > 0.6f) vpadHeld |= BTN_RIGHT;
        if (v.leftStick.y > 0.6f) vpadHeld |= BTN_UP;
        if (v.leftStick.y < -0.6f) vpadHeld |= BTN_DOWN;
    } else if (verr == VPAD_READ_INVALID_CONTROLLER) {
        vpadHeld = 0;
    }
    held |= vpadHeld;

    for (int ch = 0; ch < 4; ch++) {
        KPADStatus k;
        KPADError kerr;
        memset(&k, 0, sizeof k);
        if (KPADReadEx((KPADChan) ch, &k, 1, &kerr) <= 0 || kerr != KPAD_ERROR_OK) continue;
        if (k.extensionType == WPAD_EXT_PRO_CONTROLLER) {
            uint32_t h = k.pro.hold;
            if (h & WPAD_PRO_BUTTON_UP) held |= BTN_UP;
            if (h & WPAD_PRO_BUTTON_DOWN) held |= BTN_DOWN;
            if (h & WPAD_PRO_BUTTON_LEFT) held |= BTN_LEFT;
            if (h & WPAD_PRO_STICK_L_EMULATION_LEFT) held |= BTN_LEFT;
            if (h & WPAD_PRO_BUTTON_RIGHT) held |= BTN_RIGHT;
            if (h & WPAD_PRO_STICK_L_EMULATION_RIGHT) held |= BTN_RIGHT;
            if (h & WPAD_PRO_BUTTON_A) held |= BTN_A;
            if (h & WPAD_PRO_BUTTON_B) held |= BTN_B;
            if (h & WPAD_PRO_BUTTON_PLUS) held |= BTN_PLUS;
            if (h & WPAD_PRO_BUTTON_Y) held |= BTN_Y;
            if (h & WPAD_PRO_BUTTON_X) held |= BTN_X;
            if (h & WPAD_PRO_BUTTON_MINUS) held |= BTN_MINUS;
        } else {
            uint32_t h = k.hold;
            if (h & WPAD_BUTTON_UP) held |= BTN_UP;
            if (h & WPAD_BUTTON_DOWN) held |= BTN_DOWN;
            if (h & WPAD_BUTTON_LEFT) held |= BTN_LEFT;
            if (h & WPAD_BUTTON_RIGHT) held |= BTN_RIGHT;
            if (h & WPAD_BUTTON_A) held |= BTN_A;
            if (h & WPAD_BUTTON_B) held |= BTN_B;
            if (h & WPAD_BUTTON_PLUS) held |= BTN_PLUS;
            if (h & WPAD_BUTTON_1) held |= BTN_Y;
            if (h & WPAD_BUTTON_2) held |= BTN_X;
            if (h & WPAD_BUTTON_MINUS) held |= BTN_MINUS;
            if (k.extensionType == WPAD_EXT_CLASSIC || k.extensionType == WPAD_EXT_MPLUS_CLASSIC) {
                uint32_t c = k.classic.hold;
                if (c & WPAD_CLASSIC_BUTTON_UP) held |= BTN_UP;
                if (c & (WPAD_CLASSIC_BUTTON_LEFT | WPAD_CLASSIC_STICK_L_EMULATION_LEFT)) held |= BTN_LEFT;
                if (c & (WPAD_CLASSIC_BUTTON_RIGHT | WPAD_CLASSIC_STICK_L_EMULATION_RIGHT)) held |= BTN_RIGHT;
                if (c & WPAD_CLASSIC_BUTTON_DOWN) held |= BTN_DOWN;
                if (c & WPAD_CLASSIC_BUTTON_A) held |= BTN_A;
                if (c & WPAD_CLASSIC_BUTTON_B) held |= BTN_B;
                if (c & WPAD_CLASSIC_BUTTON_PLUS) held |= BTN_PLUS;
                if (c & WPAD_CLASSIC_BUTTON_Y) held |= BTN_Y;
                if (c & WPAD_CLASSIC_BUTTON_X) held |= BTN_X;
            if (c & WPAD_CLASSIC_BUTTON_MINUS) held |= BTN_MINUS;
            }
        }
    }

    gPressed = held & ~gHeld;
    // Held up/down repeats after 0.4 s, every 0.1 s (at 60 fps).
    if (held & (BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT)) {
        if (gPressed & (BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT)) gRepeatTimer = 24;
        else if (--gRepeatTimer <= 0) { gPressed |= held & (BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT); gRepeatTimer = 6; }
    }
    gHeld = held;
}

// ---------------------------------------------------------------- small helpers

static int mkdirs(const char *path) { // mkdir -p, for paths under SD_ROOT or usb:/
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + (strncmp(tmp, "usb:/", 5) == 0 ? 5 : strlen(SD_ROOT)); *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    }
    return (mkdir(tmp, 0777) == 0 || errno == EEXIST) ? 0 : -1;
}

// rm -rf, for our own folders on the SD card and the USB drive. Returns the number of files removed.
static int rmTree(const char *path) {
    int n  = 0;
    DIR *d = opendir(path);
    if (!d) return 0;
    struct dirent *e;
    char sub[768];
    while ((e = readdir(d))) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        snprintf(sub, sizeof sub, "%s/%s", path, e->d_name);
        if (e->d_type == DT_DIR) {
            n += rmTree(sub);
            rmdir(sub);
        } else if (remove(sub) == 0) {
            n++;
        }
    }
    closedir(d);
    return n;
}

static int isDir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

// Reads a whole (small) file into a NUL-terminated heap buffer.
static char *readFile(const char *path, size_t maxSize, size_t *outSize) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || (size_t) size > maxSize) { fclose(f); return NULL; }
    char *buf = malloc(size + 1);
    if (buf && fread(buf, 1, size, f) != (size_t) size) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) buf[size] = 0;
    if (buf && outSize) *outSize = size;
    return buf;
}

// Text of the first <tag ...>text</tag> in an XML buffer, with whitespace runs collapsed and basic entities decoded.
static int xmlValue(const char *xml, const char *tag, char *out, size_t outSize) {
    char open[64], close[64];
    snprintf(open, sizeof open, "<%s", tag);
    snprintf(close, sizeof close, "</%s>", tag);
    const char *a = xml;
    while ((a = strstr(a, open)) && a[strlen(open)] != '>' && a[strlen(open)] != ' ') a++;
    if (!a) return 0;
    a = strchr(a, '>');
    const char *b = a ? strstr(a, close) : NULL;
    if (!b) return 0;
    a++;
    size_t n = 0;
    int space = 0;
    while (a < b && n + 1 < outSize) {
        char ch = *a;
        if (ch == '&') {
            const char *ents[][2] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}};
            int hit = 0;
            for (unsigned i = 0; i < 5; i++) {
                size_t l = strlen(ents[i][0]);
                if ((size_t) (b - a) >= l && strncmp(a, ents[i][0], l) == 0) { ch = ents[i][1][0]; a += l - 1; hit = 1; break; }
            }
            (void) hit;
        }
        a++;
        if (isspace((unsigned char) ch)) { space = n > 0; continue; }
        if (space) { out[n++] = ' '; space = 0; if (n + 1 >= outSize) break; }
        out[n++] = ch;
    }
    out[n] = 0;
    return n > 0;
}

// ---------------------------------------------------------------- TGA icons (meta/iconTex.tga: 128x128, 24/32 bpp)

static SDL_Surface *loadTga(unsigned char *d, size_t size) { // takes ownership of d
    if (!d || size < 18) { free(d); return NULL; }
    int idLen = d[0], type = d[2], w = d[12] | d[13] << 8, h = d[14] | d[15] << 8, bpp = d[16], desc = d[17];
    if ((type != 2 && type != 10) || (bpp != 24 && bpp != 32) || w <= 0 || h <= 0 || w > 512 || h > 512) { free(d); return NULL; }
    int px         = bpp / 8;
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_RGBA32);
    if (!s) { free(d); return NULL; }
    const unsigned char *p = d + 18 + idLen, *end = d + size;
    int topDown            = (desc & 0x20) != 0;
    int i = 0, total = w * h;
    while (i < total && p < end) {
        int count = 1, raw = 1;
        if (type == 10) {
            count = (*p & 0x7F) + 1;
            raw   = !(*p & 0x80);
            p++;
        }
        for (int k = 0; k < count && i < total; k++, i++) {
            if (p + px > end) break;
            int y         = topDown ? i / w : h - 1 - i / w;
            Uint8 *dst    = (Uint8 *) s->pixels + y * s->pitch + (i % w) * 4;
            dst[0]        = p[2];
            dst[1]        = p[1];
            dst[2]        = p[0];
            dst[3]        = px == 4 ? p[3] : 255;
            if (raw || k == count - 1) p += px; // RLE packets reuse one pixel
        }
    }
    free(d);
    return s;
}

static SDL_Texture *toTexture(SDL_Surface *s) { // takes ownership of s
    SDL_Texture *t = s ? SDL_CreateTextureFromSurface(gRen, s) : NULL;
    SDL_FreeSurface(s);
    return t;
}

// ---- icons in the saved games list: PNG, as some have transparent parts

typedef struct { uint8_t *data; size_t size, room; } PngOut;

static void pngWrite(png_structp png, png_bytep data, png_size_t n) {
    PngOut *o = png_get_io_ptr(png);
    if (n > o->room - o->size) png_error(png, "full");
    memcpy(o->data + o->size, data, n);
    o->size += n;
}

static void pngFlush(png_structp png) { (void) png; }

// Not libpng's simple function: that one tries every way to pack each line, 20 ms per icon for 6% less
static void *packIcon(const SDL_Surface *s, size_t *size) { // malloc'd, or NULL
    PngOut o = {.room = (size_t) s->w * s->h * 5 + 4096};
    o.data   = malloc(o.room);
    if (!o.data) return NULL;
    png_infop info  = NULL;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (png) info = png_create_info_struct(png);
    if (!info || setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, NULL); // info goes with it
        free(o.data);
        return NULL;
    }
    png_set_write_fn(png, &o, pngWrite, pngFlush);
    png_set_filter(png, 0, PNG_FILTER_PAETH);
    png_set_compression_level(png, 2);
    png_set_IHDR(png, info, s->w, s->h, 8, PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    for (int y = 0; y < s->h; y++) png_write_row(png, (png_const_bytep) s->pixels + y * s->pitch);
    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    *size = o.size;
    return o.data;
}

static SDL_Surface *unpackIcon(const void *data, size_t size) {
    png_image img = {.version = PNG_IMAGE_VERSION};
    if (!png_image_begin_read_from_memory(&img, data, size)) return NULL;
    img.format     = PNG_FORMAT_RGBA;
    SDL_Surface *s = img.width <= 512 && img.height <= 512 ? SDL_CreateRGBSurfaceWithFormat(0, (int) img.width, (int) img.height, 32, SDL_PIXELFORMAT_RGBA32) : NULL;
    if (s && png_image_finish_read(&img, NULL, s->pixels, s->pitch, NULL)) return s;
    png_image_free(&img);
    SDL_FreeSurface(s);
    return NULL;
}

// ---------------------------------------------------------------- game list

typedef struct {
    int isWua;        // 0: folder of files, 1: .wua archive
    char folder[256]; // name in usb:/wiiu/games: the game's folder, or the archive (file or chunk folder)
    char id[32];      // "[AKBE01]" in the folder name, or the title id
    char saveId[32];  // folder in saves/: the title id, so all copies of a game share it
    char id6[8];      // GameTDB ID, from meta.xml
    char name[256];   // meta.xml longname_en, or the folder name
    char problem[128];// why it can't be launched (empty if fine)
    int hasUpdate;    // update/ (0005000E title) present and matching: its code and content are used
    char updVer[16];  // update title_version, decimal (update/code/app.xml, else update/meta/meta.xml)
    int hasDlc;       // dlc/ (0005000C title) present and matching: the plugin serves it to the game's DLC calls
    char dlcTid[20], dlcVer[16], dlcGroup[12];
    char wuaBase[64], wuaUpd[64], wuaDlc[64]; // WUA: title folders in the archive ("00050000101c9400_v0"), or empty
    SDL_Texture *icon;
} Game;

static Game *gGames;
static int gGameCount;

static UsbPartition gDrives[USB_MAX_PARTITIONS];
static int gDriveCount, gDrive = -1; // gDrive: the one in use

static void gameIdFromFolder(const char *folder, char *out, size_t outSize) {
    const char *a = strrchr(folder, '['), *b = a ? strchr(a, ']') : NULL;
    if (a && b && b - a - 1 > 0 && (size_t) (b - a - 1) < outSize) {
        memcpy(out, a + 1, b - a - 1);
        out[b - a - 1] = 0;
    } else {
        out[0] = 0;
    }
}

// update/ and dlc/ must be this game's update (0005000E) and DLC (0005000C) titles: a wrong one would mix
// mismatched code and content. Title id and version come from code/app.xml first: it comes with that title's own
// files, while a dump's meta/ can be a copy of the base game's (MK8's update/meta was).
// Returns 1 if usable; *tidOut / *verOut (decimal) / *groupOut (8 hex digits) are filled in.
static int checkAddon(Game *g, const char *baseTid, const char *sub, const char *needDir, const char *prefix, const char *kind,
                      char *tidOut, size_t tidSize, char *verOut, size_t verSize, char *groupOut, size_t groupSize) {
    char path[512], v[64];
    snprintf(path, sizeof path, USB_GAMES "/%s/%s/%s", g->folder, sub, needDir);
    if (!isDir(path)) { snprintf(g->problem, sizeof g->problem, "%s/ has no %s/ folder", sub, needDir); return 0; }
    snprintf(path, sizeof path, USB_GAMES "/%s/%s/code/app.xml", g->folder, sub);
    char *xml = readFile(path, 64 * 1024, NULL);
    if (!xml) {
        snprintf(path, sizeof path, USB_GAMES "/%s/%s/meta/meta.xml", g->folder, sub);
        xml = readFile(path, 256 * 1024, NULL);
    }
    if (!xml) { snprintf(g->problem, sizeof g->problem, "%s/ has no code/app.xml or meta/meta.xml", sub); return 0; }
    int ok = xmlValue(xml, "title_id", v, sizeof v), usable = 0;
    if (!ok || strlen(v) != 16 || strncasecmp(v, prefix, 8) != 0) {
        snprintf(g->problem, sizeof g->problem, "%s/ isn't %s (title id %s)", sub, kind, ok ? v : "missing");
    } else if (strlen(baseTid) == 16 && strcasecmp(v + 8, baseTid + 8) != 0) {
        snprintf(g->problem, sizeof g->problem, "%s/ is for another game (%s)", sub, v);
    } else {
        usable = 1;
        snprintf(tidOut, tidSize, "%s", v);
        // app.xml has title_version as hexBinary ("00000040"), meta.xml as a decimal number ("64").
        int fromApp = strstr(path, "/code/app.xml") != NULL;
        if (xmlValue(xml, "title_version", v, sizeof v)) snprintf(verOut, verSize, "%lu", strtoul(v, NULL, fromApp ? 16 : 10));
        else snprintf(verOut, verSize, "0");
        if (groupOut) {
            if (xmlValue(xml, "group_id", v, sizeof v)) snprintf(groupOut, groupSize, "%08lX", strtoul(v, NULL, 16));
            else snprintf(groupOut, groupSize, "%08lX", strtoul(tidOut + 8, NULL, 16) >> 8 & 0xFFFF);
        }
    }
    free(xml);
    return usable;
}

static void checkUpdate(Game *g, const char *baseTid) {
    char tid[32];
    g->hasUpdate = checkAddon(g, baseTid, "update", "code", "0005000E", "an update", tid, sizeof tid, g->updVer, sizeof g->updVer, NULL, 0);
}

static void checkDlc(Game *g, const char *baseTid) {
    g->hasDlc = checkAddon(g, baseTid, "dlc", "content", "0005000C", "DLC", g->dlcTid, sizeof g->dlcTid, g->dlcVer, sizeof g->dlcVer,
                           g->dlcGroup, sizeof g->dlcGroup);
}

// ---- the saved games list

// Opening every archive takes 0.16 s per game, so what was found is kept on the SD card, one file per drive. The folder
// itself is always read: an archive is only taken from the list if its size, dates and place on the drive are the same.
// Folder games are read every time (an added update/ doesn't show in the game folder's date on FAT32), but not their icon.
#define CACHE_TAG "games " APP_VERSION // another version of the app starts afresh
static GameCache *gSaved;
static int gFromCache;                               // games taken from the list in this scan
static OSTime gOpenTime, gInfoTime, gIconTime, gKeepTime; // where the scan's time goes

// ---- progress on the screen while the games are read

static int endsWithWua(const char *n) {
    size_t l = strlen(n);
    return l > 4 && strcasecmp(n + l - 4, ".wua") == 0;
}

static int gToRead, gRead;
static OSTime gReadStart, gReadShown;

static int isGameEntry(const char *name, int isFolder) { return name[0] != '.' && (isFolder || endsWithWua(name)); }

static int countGames(const char *dir, int foldersToo) {
    int n  = 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) n += isGameEntry(e->d_name, foldersToo && e->d_type == DT_DIR);
    closedir(d);
    return n;
}

static void startProgress(void) {
    gRead      = 0;
    gToRead    = countGames(USB_GAMES, 1) + countGames(USB_WUA, 0);
    gReadStart = gReadShown = OSGetTime();
}

// Called before each game. Not for a list that's there at once, and at most 10 times a second: a picture takes a while.
static void showProgress(void) {
    const OSTime now = OSGetTime();
    const int done   = gRead++;
    if (!gToRead || now - gReadStart < OSMillisecondsToTicks(300) || now - gReadShown < OSMillisecondsToTicks(100)) return;
    gReadShown = now;
    const int w = 640, h = 18, x = (SCREEN_W - w) / 2, y = SCREEN_H / 2 + 36;
    const int full = done < gToRead ? w * done / gToRead : w;
    drawFrame(NULL);
    drawText(gFont, GREY, SCREEN_W / 2, SCREEN_H / 2 - 20, 1, 0, "Reading the games...");
    fillRect(x, y, w, h, 45, 50, 60);
    if (full) fillRect(x, y, full, h, 90, 150, 230);
    drawText(gFontSmall, GREY, SCREEN_W / 2, y + h + 14, 1, 0, "%d / %d", done < gToRead ? done : gToRead, gToRead);
    SDL_RenderPresent(gRen);
}

static void addStat(uint64_t *stamp, const char *name, const struct stat *st) {
    const uint64_t v[6] = {(uint64_t) st->st_size, (uint64_t) st->st_ino, (uint64_t) st->st_mtim.tv_sec, (uint64_t) st->st_mtim.tv_nsec,
                           (uint64_t) st->st_ctim.tv_sec, (uint64_t) st->st_ctim.tv_nsec};
    *stamp = gameStamp(*stamp, name, strlen(name) + 1);
    *stamp = gameStamp(*stamp, v, sizeof v);
}

// readdir, with what the listing says about the file: no other reads
static int nextEntry(DIR *d, char *name, size_t size, struct stat *st) {
    struct _reent r = {0};
    char n[1024];
    memset(st, 0, sizeof *st);
    if (devoptab_list[d->dirData->device]->dirnext_r(&r, d->dirData, n, st) != 0) return 0;
    snprintf(name, size, "%s", n);
    return 1;
}

// The stamp of an archive: of the file, or of all files in its folder of chunks. 0: none
static uint64_t archiveStamp(const char *dir, const char *name, const struct stat *st) {
    uint64_t stamp = gameStamp(GAME_STAMP_START, dir, strlen(dir));
    addStat(&stamp, name, st);
    if (!S_ISDIR(st->st_mode)) return stamp;
    char path[512], n[256];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    DIR *d = opendir(path);
    if (!d) return 0;
    struct stat s;
    while (nextEntry(d, n, sizeof n, &s)) if (n[0] != '.') addStat(&stamp, n, &s);
    closedir(d);
    return stamp;
}

static void keepGame(const Game *g, const char *key, uint64_t stamp, const void *icon, uint32_t iconSize) {
    Game info = *g;
    info.icon = NULL;
    gameCacheKeep(gSaved, key, stamp, &info, sizeof info, icon, iconSize);
}

// Shows a newly read icon, and saves the game with it. One without an icon is read again next time.
static void setIcon(Game *g, SDL_Surface *s, const char *key, uint64_t stamp) {
    const OSTime t0    = OSGetTime();
    size_t size        = 0;
    void *packed = s && key && stamp && gSaved ? packIcon(s, &size) : NULL;
    if (packed) keepGame(g, key, stamp, packed, (uint32_t) size);
    else LOG("not saved in the games list: %s (icon %s, %s)", g->folder, !s ? "missing" : "read", g->problem[0] ? g->problem : key ? "fine" : "no meta.xml");
    free(packed);
    gKeepTime += OSGetTime() - t0;
    g->icon = toTexture(s);
}

// ---- games in .wua archives

// An open archive (one at a time).
static WuaSource gSrc;
static Wua *gWua;
static uint8_t *gTailBuf; // only while the games are read
static ArchiveTail gTail;
static OSTime gFindTime; // finding and opening the archive files
static uint32_t gFindReads;

static void closeArchive(void) {
    if (gWua) { wuaClose(gWua); gWua = NULL; }
    if (gSrc.count) wuaSourceClose(&gSrc);
}

// Where an archive is: usb:/wiiu/games, or else the folder used before. The plugin looks in the same order.
static void archivePath(const char *archive, char *out, size_t size) {
    struct stat st;
    snprintf(out, size, USB_GAMES "/%s", archive);
    if (stat(out, &st) != 0) snprintf(out, size, USB_WUA "/%s", archive);
}

// Reads the tables of the archive whose files are open in gSrc
static int openTables(char *err, size_t errSize) {
    if (gTailBuf) archiveTailInit(&gTail, wuaSourceRead, &gSrc, gSrc.total, gTailBuf);
    // The app reads meta files and copies code/: a small block cache is enough; 1 MiB reads for the copy.
    gWua = wuaOpen(gTailBuf ? archiveTailRead : wuaSourceRead, gTailBuf ? (void *) &gTail : &gSrc, gSrc.total, 4, WUA_RAW_BATCH, err, errSize);
    if (!gWua) { wuaSourceClose(&gSrc); return -1; }
    return 0;
}

static int openArchive(const char *archive, char *err, size_t errSize) {
    char path[512];
    closeArchive();
    archivePath(archive, path, sizeof path);
    return wuaSourceOpen(&gSrc, path, err, errSize) == 0 ? openTables(err, errSize) : -1;
}

// "<16 hex digits>_v<version>": a title folder in the archive's root.
static int parseTitleFolder(const char *n, char *tid, unsigned long *ver) {
    if (strlen(n) < 19 || n[16] != '_' || (n[17] != 'v' && n[17] != 'V')) return 0;
    for (int i = 0; i < 16; i++)
        if (!isxdigit((unsigned char) n[i])) return 0;
    for (int i = 0; i < 16; i++) tid[i] = (char) tolower((unsigned char) n[i]);
    tid[16] = 0;
    *ver    = strtoul(n + 18, NULL, 10);
    return 1;
}

// Finds the titles in the open archive: a base game (00050000, or 00050002 for demos), its update (0005000E) and DLC
// (0005000C) with the same title id low half. With several updates or DLC versions the newest is used.
static void findTitles(Game *g) {
    char baseTid[17] = "", updTid[17] = "", dlcTid[17] = "";
    unsigned long updVer = 0, dlcVer = 0;
    for (uint32_t i = 0; i < wuaDirCount(gWua, WUA_ROOT); i++) {
        int32_t c = wuaDirChild(gWua, WUA_ROOT, i);
        char n[256], tid[17];
        unsigned long ver;
        wuaName(gWua, c, n, sizeof n);
        if (!wuaIsDir(gWua, c) || !parseTitleFolder(n, tid, &ver)) continue;
        if (!baseTid[0] && (strncmp(tid, "00050000", 8) == 0 || strncmp(tid, "00050002", 8) == 0)) {
            snprintf(baseTid, sizeof baseTid, "%s", tid);
            snprintf(g->wuaBase, sizeof g->wuaBase, "%s", n);
        }
    }
    if (!baseTid[0]) { snprintf(g->problem, sizeof g->problem, "no base game in the archive (only an update or DLC?)"); return; }
    snprintf(g->id, sizeof g->id, "%s", baseTid);
    snprintf(g->saveId, sizeof g->saveId, "%s", baseTid);
    for (uint32_t i = 0; i < wuaDirCount(gWua, WUA_ROOT); i++) {
        int32_t c = wuaDirChild(gWua, WUA_ROOT, i);
        char n[256], tid[17];
        unsigned long ver;
        wuaName(gWua, c, n, sizeof n);
        if (!wuaIsDir(gWua, c) || !parseTitleFolder(n, tid, &ver) || strcmp(tid + 8, baseTid + 8) != 0) continue;
        if (strncmp(tid, "0005000e", 8) == 0 && (!updTid[0] || ver > updVer)) {
            snprintf(updTid, sizeof updTid, "%s", tid);
            updVer = ver;
            snprintf(g->wuaUpd, sizeof g->wuaUpd, "%s", n);
        } else if (strncmp(tid, "0005000c", 8) == 0 && (!dlcTid[0] || ver > dlcVer)) {
            snprintf(dlcTid, sizeof dlcTid, "%s", tid);
            dlcVer = ver;
            snprintf(g->wuaDlc, sizeof g->wuaDlc, "%s", n);
        }
    }
    char path[320];
    snprintf(path, sizeof path, "%s/code", g->wuaBase);
    int32_t n = wuaLookup(gWua, path);
    if (n < 0 || !wuaIsDir(gWua, n)) { snprintf(g->problem, sizeof g->problem, "%s has no code/ folder", g->wuaBase); return; }
    snprintf(path, sizeof path, "%s/content", g->wuaBase);
    n = wuaLookup(gWua, path);
    if (n < 0 || !wuaIsDir(gWua, n)) { snprintf(g->problem, sizeof g->problem, "%s has no content/ folder", g->wuaBase); return; }
    if (g->wuaUpd[0]) {
        snprintf(path, sizeof path, "%s/code", g->wuaUpd);
        n = wuaLookup(gWua, path);
        if (n < 0 || !wuaIsDir(gWua, n)) { g->wuaUpd[0] = 0; LOG("%s: update has no code/, ignored", g->folder); }
        else {
            g->hasUpdate = 1;
            snprintf(g->updVer, sizeof g->updVer, "%lu", updVer);
        }
    }
    if (g->wuaDlc[0]) {
        snprintf(path, sizeof path, "%s/content", g->wuaDlc);
        n = wuaLookup(gWua, path);
        if (n < 0 || !wuaIsDir(gWua, n)) { g->wuaDlc[0] = 0; LOG("%s: DLC has no content/, ignored", g->folder); }
    }
    if (g->wuaDlc[0]) {
        g->hasDlc = 1;
        snprintf(g->dlcTid, sizeof g->dlcTid, "%s", dlcTid);
        snprintf(g->dlcVer, sizeof g->dlcVer, "%lu", dlcVer);
        // group id from the DLC's code/app.xml, else the usual derivation from its title id
        snprintf(path, sizeof path, "%s/code/app.xml", g->wuaDlc);
        char *xml = wuaReadAll(gWua, path, 64 * 1024, NULL);
        char v[32];
        if (xml && xmlValue(xml, "group_id", v, sizeof v)) snprintf(g->dlcGroup, sizeof g->dlcGroup, "%08lX", strtoul(v, NULL, 16));
        else snprintf(g->dlcGroup, sizeof g->dlcGroup, "%08lX", strtoul(dlcTid + 8, NULL, 16) >> 8 & 0xFFFF);
        free(xml);
    }
}

static Game *newGame(void) { // a zeroed entry at the end of the list, or NULL when out of memory
    static int cap;
    if (gGameCount == cap) {
        int c   = cap ? cap * 2 : 16;
        Game *g = realloc(gGames, c * sizeof(Game));
        if (!g) return NULL;
        gGames = g;
        cap    = c;
    }
    Game *g = &gGames[gGameCount++];
    memset(g, 0, sizeof *g);
    return g;
}

// The ID GameTDB lists the game under: the end of its product code, then of its company code
static void readId6(Game *g, const char *xml) {
    char code[32], company[16];
    if (xmlValue(xml, "product_code", code, sizeof code) && xmlValue(xml, "company_code", company, sizeof company) &&
        strlen(code) >= 4 && strlen(company) >= 2)
        snprintf(g->id6, sizeof g->id6, "%.4s%.2s", code + strlen(code) - 4, company + strlen(company) - 2);
}

// Reads an archive that isn't in the saved list. src: its open files, or count 0 and why not in err
static void readArchive(Game *g, WuaSource *src, uint64_t stamp, char *err, size_t errSize) {
    OSTime t0 = OSGetTime();
    closeArchive();
    gSrc          = *src;
    src->count    = 0; // gSrc closes them
    // Not opened with the others (too many files open at once?): once more, alone
    const int bad = (gSrc.count ? openTables(err, errSize) : openArchive(g->folder, err, errSize)) != 0;
    gOpenTime += OSGetTime() - t0;
    if (bad) {
        snprintf(g->problem, sizeof g->problem, "can't read: %.100s", err);
        return;
    }
    t0 = OSGetTime();
    findTitles(g);
    if (g->wuaBase[0]) {
        char path[320], v[256];
        snprintf(path, sizeof path, "%s/meta/iconTex.tga", g->wuaBase); // before meta.xml, as in the archive
        size_t size        = 0;
        unsigned char *tga = (unsigned char *) wuaReadAll(gWua, path, 512 * 1024, &size);
        gIconTime += OSGetTime() - t0;
        t0 = OSGetTime();
        snprintf(path, sizeof path, "%s/meta/meta.xml", g->wuaBase);
        char *xml      = wuaReadAll(gWua, path, 256 * 1024, NULL);
        const int read = xml != NULL;
        if (xml && xmlValue(xml, "longname_en", v, sizeof v)) snprintf(g->name, sizeof g->name, "%s", v);
        if (xml) readId6(g, xml);
        free(xml);
        gInfoTime += OSGetTime() - t0;
        setIcon(g, loadTga(tga, size), read && !g->problem[0] ? g->folder : NULL, stamp); // only what was read completely is saved
    }
    closeArchive();
}

// Where a file is on the drive is kept in one place for all files, far from their data. So a hard disk needn't go back
// there for every game, this many archives are looked up at a time, and then read.
#define SCAN_BATCH 32
typedef struct { int game; uint64_t stamp; } ToRead;
typedef struct { WuaSource src; char err[128]; } Opened;

static void scanWuas(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    ToRead *list = NULL;
    int n = 0, room = 0;
    char file[256];
    struct stat st;
    while (nextEntry(d, file, sizeof file, &st)) {
        if (!isGameEntry(file, 0)) continue;
        int listed = 0; // the same archive in both folders: only the first is used
        for (int i = 0; i < gGameCount && !listed; i++) listed = gGames[i].isWua && !strcasecmp(gGames[i].folder, file);
        if (listed) continue;
        if (n == room) {
            ToRead *more = realloc(list, (room + 64) * sizeof *list);
            if (!more) break;
            list = more;
            room += 64;
        }
        Game *g = newGame();
        if (!g) break;
        const uint64_t stamp = archiveStamp(dir, file, &st);
        const void *icon;
        uint32_t iconSize;
        const Game *saved = stamp ? gameCacheFind(gSaved, file, stamp, sizeof(Game), &icon, &iconSize) : NULL;
        SDL_Surface *s    = saved ? unpackIcon(icon, iconSize) : NULL;
        if (s) {
            showProgress();
            *g = *saved;
            keepGame(g, file, stamp, icon, iconSize);
            g->icon = toTexture(s);
            gFromCache++;
            continue;
        }
        g->isWua = 1;
        snprintf(g->folder, sizeof g->folder, "%s", file);
        snprintf(g->name, sizeof g->name, "%.*s", (int) strlen(file) - 4, file);
        snprintf(g->id, sizeof g->id, "?");
        list[n++] = (ToRead){gGameCount - 1, stamp};
    }
    closedir(d);

    Opened *open = n ? calloc(SCAN_BATCH, sizeof *open) : NULL;
    if (n && !open) for (int i = 0; i < n; i++) snprintf(gGames[list[i].game].problem, sizeof gGames->problem, "can't read: out of memory");
    gWuaDirectReads = 0; // the scan reads only a few small files: no need to map the chunks' sectors
    for (int first = 0; open && first < n; first += SCAN_BATCH) {
        const int count      = n - first < SCAN_BATCH ? n - first : SCAN_BATCH;
        const OSTime t0      = OSGetTime();
        const uint32_t reads = gUsbDiscReads;
        for (int i = 0; i < count; i++) {
            char path[512];
            snprintf(path, sizeof path, "%s/%s", dir, gGames[list[first + i].game].folder);
            wuaSourceOpen(&open[i].src, path, open[i].err, sizeof open[i].err); // on failure count is 0
        }
        gFindTime += OSGetTime() - t0;
        gFindReads += gUsbDiscReads - reads;
        for (int i = 0; i < count; i++) {
            showProgress();
            readArchive(&gGames[list[first + i].game], &open[i].src, list[first + i].stamp, open[i].err, sizeof open[i].err);
        }
    }
    gWuaDirectReads = 1;
    free(open);
    free(list);
}

// ---- games in folders

static int cmpGames(const void *a, const void *b) { return strcasecmp(((const Game *) a)->name, ((const Game *) b)->name); }

static void scanFolders(void) {
    DIR *d = opendir(USB_GAMES);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || e->d_type != DT_DIR || endsWithWua(e->d_name)) continue; // Game.wua/ holds chunks
        showProgress();
        Game *g = newGame();
        if (!g) break;
        snprintf(g->folder, sizeof g->folder, "%s", e->d_name);
        snprintf(g->name, sizeof g->name, "%s", e->d_name);
        gameIdFromFolder(g->folder, g->id, sizeof g->id);

        char path[512], tid[32] = "";
        snprintf(path, sizeof path, USB_GAMES "/%s/meta/meta.xml", g->folder);
        errno     = 0;
        char *xml = readFile(path, 256 * 1024, NULL);
        if (!xml && errno == ENOTSUP) snprintf(g->problem, sizeof g->problem, "compressed or encrypted by Windows: turn that off");
        if (xml) {
            char v[256];
            if (xmlValue(xml, "longname_en", v, sizeof v)) snprintf(g->name, sizeof g->name, "%s", v);
            if (xmlValue(xml, "title_id", v, sizeof v)) {
                snprintf(tid, sizeof tid, "%s", v);
                if (!g->id[0]) snprintf(g->id, sizeof g->id, "%s", v);
            }
            readId6(g, xml);
            free(xml);
        }
        if (!g->id[0]) snprintf(g->id, sizeof g->id, "game%d", gGameCount);
        snprintf(g->saveId, sizeof g->saveId, "%s", strlen(tid) == 16 && strspn(tid, "0123456789abcdefABCDEF") == 16 ? tid : g->id);
        if (g->saveId[0] == '0') for (char *c = g->saveId; *c; c++) *c = (char) tolower((unsigned char) *c); // like a WUA's

        snprintf(path, sizeof path, USB_GAMES "/%s/code", g->folder);
        if (!g->problem[0] && !isDir(path)) snprintf(g->problem, sizeof g->problem, "no code/ folder");
        snprintf(path, sizeof path, USB_GAMES "/%s/content", g->folder);
        if (!g->problem[0] && !isDir(path)) snprintf(g->problem, sizeof g->problem, "no content/ folder");
        snprintf(path, sizeof path, USB_GAMES "/%s/update", g->folder);
        if (!g->problem[0] && isDir(path)) checkUpdate(g, tid);
        snprintf(path, sizeof path, USB_GAMES "/%s/dlc", g->folder);
        if (!g->problem[0] && isDir(path)) checkDlc(g, tid);

        snprintf(path, sizeof path, USB_GAMES "/%s/meta/iconTex.tga", g->folder);
        struct stat st;
        uint64_t stamp = 0;
        if (gSaved && stat(path, &st) == 0) {
            stamp = GAME_STAMP_START;
            addStat(&stamp, "", &st);
        }
        const void *icon;
        uint32_t iconSize;
        char key[260];
        snprintf(key, sizeof key, "%s/", g->folder); // not to be mistaken for an archive
        SDL_Surface *s = stamp && gameCacheFind(gSaved, key, stamp, sizeof(Game), &icon, &iconSize) ? unpackIcon(icon, iconSize) : NULL;
        if (s) {
            keepGame(g, key, stamp, icon, iconSize); // what was read just now, with the saved icon
            g->icon = toTexture(s);
            gFromCache++;
            continue;
        }
        size_t tgaSize = 0;
        unsigned char *tga = (unsigned char *) readFile(path, 512 * 1024, &tgaSize);
        setIcon(g, loadTga(tga, tgaSize), key, stamp);
    }
    closedir(d);
}

static unsigned long msOf(OSTime t) { return (unsigned long) OSTicksToMilliseconds(t); }

static void scanGames(const UsbPartition *p, int fresh) { // fresh: don't use the saved list
    char path[96];
    snprintf(path, sizeof path, SD_ROOT "wiiu/usbloader/games-%08lX.bin", (unsigned long) p->serial);
    gFromCache = 0;
    gFindReads = 0;
    const uint32_t reads = gUsbDiscReads;
    gOpenTime = gFindTime = gInfoTime = gIconTime = gKeepTime = 0;
    OSTime t0 = OSGetTime();
    gSaved    = gameCacheOpen(path, fresh ? "" : CACHE_TAG);
    if (fresh) gameCacheSetTag(gSaved, CACHE_TAG);
    startProgress();
    const OSTime t1 = OSGetTime();
    scanFolders();
    const OSTime t2 = OSGetTime();
    gTailBuf = memalign(0x40, TAIL_MAX);
    scanWuas(USB_GAMES);
    scanWuas(USB_WUA);
    free(gTailBuf);
    gTailBuf = NULL;
    const OSTime t3 = OSGetTime();
    const int saved = gameCacheSave(gSaved);
    LOG("scan: %d of %d games from the saved list (%s); list %lu ms, folders %lu ms, archives %lu ms (find %lu with %lu reads, tables %lu, info %lu, icon %lu, pack %lu), save %lu ms (%d), %lu drive reads",
        gFromCache, gGameCount, fresh ? "not used" : "checked", msOf(t1 - t0), msOf(t2 - t1), msOf(t3 - t2), msOf(gFindTime), (unsigned long) gFindReads, msOf(gOpenTime), msOf(gInfoTime),
        msOf(gIconTime), msOf(gKeepTime), msOf(OSGetTime() - t3), saved, (unsigned long) (gUsbDiscReads - reads));
    gameCacheClose(gSaved);
    gSaved = NULL;
    if (gGameCount > 1) qsort(gGames, gGameCount, sizeof(Game), cmpGames);
    // Different games with the same text in brackets ("[USA]") have had one save folder together. That one can't be
    // given to either of them, so they go on using it
    for (int i = 0; i < gGameCount; i++)
        for (int j = i + 1; j < gGameCount; j++) {
            Game *a = &gGames[i], *b = &gGames[j];
            if (a->isWua || b->isWua || strcasecmp(a->id, b->id) || !strcasecmp(a->saveId, b->saveId)) continue;
            snprintf(a->saveId, sizeof a->saveId, "%s", a->id);
            snprintf(b->saveId, sizeof b->saveId, "%s", b->id);
        }
}

// ---------------------------------------------------------------- environment checks

static int gMochaOk, gUsbMounted;

// The plugin comes with the Stroopwafel plugin, and gets loaded when a game is launched. Without that one, it loads at boot
// from Aroma's plugins folder.
static void checkPlugin(void) {
    struct stat st;
    gPluginLoaded = aromaPluginSize() != 0 || stat(SD_ROOT "wiiu/environments/aroma/plugins/WiiUUSBLoader.wps", &st) == 0;
}

static void unmountUsb(void) {
    if (!gUsbMounted) return;
    usbUnmount("usb");
    UsbLdr_usb_disc_interface.shutdown(); // unmounting doesn't release the USB handles
    gUsbMounted = 0;
}

// ---------------------------------------------------------------- launching

#define COS_UNSET 0xFFFFFFFFu // field not in the game's cos.xml: the host keeps its own value
static USBLDRCosValues gCos;
static char gArgs[USBLDR_ARGS_MAX]; // what the game is started with, after its .rpx (cos.xml argstr), or empty

static uint32_t cosHex(const char *xml, const char *tag) {
    char v[32];
    if (!xmlValue(xml, tag, v, sizeof v)) return COS_UNSET;
    return (uint32_t) strtoul(v, NULL, 16);
}

static void parseCos(const char *xml) {
    gCos.magic                    = USBLDR_COS_MAGIC;
    gCos.max_size                 = cosHex(xml, "max_size");
    gCos.avail_size               = cosHex(xml, "avail_size");
    gCos.codegen_size             = cosHex(xml, "codegen_size");
    gCos.codegen_core             = cosHex(xml, "codegen_core");
    gCos.max_codesize             = cosHex(xml, "max_codesize");
    gCos.overlay_arena            = cosHex(xml, "overlay_arena");
    gCos.num_workarea_heap_blocks = cosHex(xml, "num_workarea_heap_blocks");
    gCos.num_codearea_heap_blocks = cosHex(xml, "num_codearea_heap_blocks");
    static const char *stack[3] = {"default_stack0_size", "default_stack1_size", "default_stack2_size"};
    static const char *red[3]   = {"default_redzone0_size", "default_redzone1_size", "default_redzone2_size"};
    static const char *exc[3]   = {"exception_stack0_size", "exception_stack1_size", "exception_stack2_size"};
    for (int i = 0; i < 3; i++) {
        gCos.default_stack_size[i]   = cosHex(xml, stack[i]);
        gCos.default_redzone_size[i] = cosHex(xml, red[i]);
        gCos.exception_stack_size[i] = cosHex(xml, exc[i]);
    }
    gCos.sdk_version = COS_UNSET; // set from app.xml by prepareCode
    LOG("cos: max_size %08lX codesize %08lX codegen %08lX/%08lX overlay %08lX", (unsigned long) gCos.max_size,
        (unsigned long) gCos.max_codesize, (unsigned long) gCos.codegen_size, (unsigned long) gCos.codegen_core,
        (unsigned long) gCos.overlay_arena);
}

static int sendCodeDir(const char *codeDir, const char *rpxName) {
    int fd = iosPatchOpen();
    if (fd < 0) return fd;
    static uint32_t io[(sizeof(USBLDRCodeDirInfo) + sizeof(USBLDRCosValues) + USBLDR_ARGS_MAX + 4 + 63) / 4] __attribute__((aligned(0x40))); // IOS: 64-byte aligned
    memset(io, 0, sizeof io);
    io[0]                   = IPC_CUSTOM_USBLDR_SET_CODE_DIR;
    USBLDRCodeDirInfo *info = (USBLDRCodeDirInfo *) &io[1];
    strncpy(info->codeDir, codeDir, sizeof info->codeDir - 1);
    strncpy(info->rpxName, rpxName, sizeof info->rpxName - 1);
    size_t len = sizeof(USBLDRCodeDirInfo) + 4;
    if (gCos.magic == USBLDR_COS_MAGIC && gCos.max_size != COS_UNSET) {
        memcpy((uint8_t *) info + sizeof(USBLDRCodeDirInfo), &gCos, sizeof gCos);
        len += sizeof gCos;
    }
    if (gArgs[0]) { // always after the place of the cos.xml values
        memcpy((uint8_t *) info + sizeof(USBLDRCodeDirInfo) + sizeof gCos, gArgs, strlen(gArgs) + 1);
        len = 4 + sizeof(USBLDRCodeDirInfo) + sizeof gCos + strlen(gArgs) + 1;
    }
    int res = IOS_Ioctl(fd, 100, io, len, io, 4);
    IOS_Close(fd);
    return res;
}

static char gError[2][256];
static int gNotice; // the message screen is reporting success

static int fail(const char *line1, const char *fmt, ...) {
    gNotice = 0;
    snprintf(gError[0], sizeof gError[0], "%s", line1);
    va_list va;
    va_start(va, fmt);
    vsnprintf(gError[1], sizeof gError[1], fmt, va);
    va_end(va);
    LOG("error: %s / %s", gError[0], gError[1]);
    return -1;
}

// A small file of the game's code/: the update's if it has one with that name, else the base game's.
static char *readCodeFile(const Game *g, const char *name, size_t maxSize) {
    char path[768];
    for (int pass = g->hasUpdate ? 1 : 0; pass >= 0; pass--) {
        char *data;
        if (g->isWua) {
            snprintf(path, sizeof path, "%s/code/%s", pass ? g->wuaUpd : g->wuaBase, name);
            data = wuaReadAll(gWua, path, maxSize, NULL);
        } else {
            snprintf(path, sizeof path, USB_GAMES "/%s/%scode/%s", g->folder, pass ? "update/" : "", name);
            data = readFile(path, maxSize, NULL);
        }
        if (data) return data;
    }
    return NULL;
}

typedef struct {
    char name[256];
    uint64_t size;
    const char *dir; // folder games: where the file is
    int32_t node;    // WUA: its node in the archive
    uint32_t sector; // unpacked to free space on an NTFS drive: where, else 0
} CodeEntry;
typedef struct { CodeEntry *e; int n, cap, fromUpdate; uint64_t total; } CodeList;

// Adds a file, replacing an earlier one of the same name (base first, then update: the update's wins).
static int addCode(CodeList *l, const char *name, uint64_t size, const char *dir, int32_t node, int fromUpdate) {
    int i = 0;
    while (i < l->n && strcasecmp(l->e[i].name, name) != 0) i++;
    if (i == l->n) {
        if (l->n == l->cap) {
            int cap       = l->cap ? l->cap * 2 : 32;
            CodeEntry *ne = realloc(l->e, cap * sizeof(CodeEntry));
            if (!ne) return -1;
            l->e   = ne;
            l->cap = cap;
        }
        l->n++;
    } else {
        l->total -= l->e[i].size;
    }
    snprintf(l->e[i].name, sizeof l->e[i].name, "%s", name);
    l->e[i].size = size;
    l->e[i].dir  = dir;
    l->e[i].node = node;
    l->e[i].sector = 0;
    l->total += size;
    l->fromUpdate += fromUpdate;
    return 0;
}

static void drawProgress(const Game *g, const char *what, uint64_t done, uint64_t total) {
    drawFrame(NULL);
    if (g->icon) {
        SDL_Rect r = {SCREEN_W / 2 - 96, 150, 192, 192};
        SDL_RenderCopy(gRen, g->icon, NULL, &r);
    }
    drawText(gFont, WHITE, SCREEN_W / 2, 370, 1, 1100, "%s", g->name);
    drawText(gFontSmall, GREY, SCREEN_W / 2, 430, 1, 1100, "%s", what);
    int bw = 800, bx = (SCREEN_W - bw) / 2, by = 480;
    fillRect(bx, by, bw, 24, 45, 55, 72);
    if (total) fillRect(bx, by, (int) (bw * (double) done / (double) total), 24, 90, 170, 255);
    SDL_RenderPresent(gRen);
}

static uint32_t fnv(uint32_t h, const uint8_t *p, size_t n) {
    while (n--) h = (h ^ *p++) * 0x01000193;
    return h;
}

// Sends the IOSU part (ios/patch.c) the place of every .rpx and .rpl on the USB drive (USBLDRMapHeader). It reads parts of each file
// through that map while the drive is mounted here, like it will while the plugin has it mounted, and its checksums
// must match what libfat reads. Returns 0 if the code can be read from the drive; otherwise it has to be copied.
#define MAP_MAX_FILES   128 // Mario Party 10 has 94. With all extents the map must stay under the 16 KiB mapSet takes
#define MAP_MAX_EXTENTS 512
static int sendCodeMap(const CodeList *l) {
    static struct {
        uint32_t command;
        USBLDRMapHeader h;
        uint8_t rest[MAP_MAX_FILES * sizeof(USBLDRMapFile) + MAP_MAX_EXTENTS * sizeof(USBLDRMapExtent)];
    } __attribute__((packed, aligned(0x40))) in;
    static uint32_t out[(4 + 4 * MAP_MAX_FILES + 63) / 64 * 16] __attribute__((aligned(0x40)));
    static uint32_t sums[MAP_MAX_FILES];
    static FAT_EXTENT ext[MAP_MAX_EXTENTS];
    static USBLDRMapExtent mapExt[MAP_MAX_EXTENTS];
    static uint8_t sector[4096] __attribute__((aligned(0x40)));
    OSTime t0 = OSGetTime();
    memset(&in, 0, sizeof in);
    memset(out, 0, sizeof out);
    in.command       = IPC_CUSTOM_USBLDR_SET_CODE_MAP;
    in.h.magic       = USBLDR_MAP_MAGIC;
    in.h.sectorSize  = usbDiscSectorSize();
    snprintf(in.h.device, sizeof in.h.device, "%s", usbDiscDevicePath());
    USBLDRMapFile *files = (USBLDRMapFile *) in.rest;
    uint32_t ss = in.h.sectorSize, nf = 0, ne = 0;

    for (int i = 0; i < l->n; i++) {
        const CodeEntry *c = &l->e[i];
        size_t len         = strlen(c->name);
        if (len < 5 || (strcasecmp(c->name + len - 4, ".rpx") != 0 && strcasecmp(c->name + len - 4, ".rpl") != 0)) continue;
        if (len >= sizeof files->name || nf == MAP_MAX_FILES || c->size == 0 || c->size > 0x40000000) {
            LOG("code map: %s doesn't fit, copying instead", c->name);
            return -1;
        }
        char path[768];
        FILE *f = NULL;
        if (!c->sector) {
            snprintf(path, sizeof path, "%s/%s", c->dir, c->name);
            f = fopen(path, "rb");
            if (!f) return -1;
        }
        __handle *h   = f ? __get_handle(fileno(f)) : NULL;
        uint32_t bps  = ss;
        int n         = !f && ne < MAP_MAX_EXTENTS ? 1 : h ? usbFileExtents(devoptab_list[h->device], h->fileStruct, ext, MAP_MAX_EXTENTS - ne, &bps) : -1;
        uint32_t sum  = 0x811C9DC5;
        int ok        = n > 0 && bps == ss;
        if (!f) ext[0] = (FAT_EXTENT){0, c->sector, (c->size + ss - 1) / ss};
        for (int k = 0; ok && k < n; k++) ok = ext[k].sector + ext[k].sectors <= 0xFFFFFFFFu; // the map has 32-bit sectors
        for (int k = 0; ok && k <= n; k++) {
            uint32_t pos = k < n ? (uint32_t) ext[k].fileOffset : (uint32_t) (c->size - 1) / ss * ss;
            size_t want  = c->size - pos < ss ? (size_t) (c->size - pos) : ss;
            ok           = f ? fseek(f, (long) pos, SEEK_SET) == 0 && fread(sector, 1, want, f) == want
                             : usbDiscRead(c->sector + pos / ss, 1, sector);
            if (ok) sum = fnv(sum, sector, want);
        }
        if (f) fclose(f);
        if (!ok) {
            LOG("code map: can't map %s (%d extents, %lu-byte sectors), copying instead", c->name, n, (unsigned long) bps);
            return -1;
        }
        snprintf(files[nf].name, sizeof files[nf].name, "%s", c->name);
        files[nf].size        = (uint32_t) c->size;
        files[nf].firstExtent = ne;
        files[nf].extentCount = (uint32_t) n;
        for (int k = 0; k < n; k++, ne++)
            mapExt[ne] = (USBLDRMapExtent){(uint32_t) ext[k].fileOffset, (uint32_t) ext[k].sector, (uint32_t) ext[k].sectors};
        sums[nf++] = sum;
    }
    if (nf == 0) return -1;
    in.h.fileCount   = nf;
    in.h.extentCount = ne;
    memcpy(in.rest + nf * sizeof(USBLDRMapFile), mapExt, ne * sizeof(USBLDRMapExtent));

    int fd = iosPatchOpen();
    if (fd < 0) return -1;
    uint32_t size = 4 + sizeof in.h + nf * sizeof(USBLDRMapFile) + ne * sizeof(USBLDRMapExtent);
    int res       = IOS_Ioctl(fd, 100, &in, size, out, 4 + 4 * nf);
    IOS_Close(fd);
    int ok = res == 0 && out[0] == USBLDR_MAP_MAGIC;
    for (uint32_t i = 0; ok && i < nf; i++) {
        if (out[1 + i] == sums[i]) continue;
        LOG("code map: checksum of %s differs", files[i].name);
        ok = 0;
    }
    LOG("code map: %lu files, %lu extents, %s, %llu ms: %s (%d)", (unsigned long) nf, (unsigned long) ne, in.h.device,
        (unsigned long long) OSTicksToMilliseconds(OSGetTime() - t0), ok ? "ok" : "not usable, copying instead", res);
    return ok ? 0 : -1;
}

static int isCode(const char *name) { // .rpx or .rpl
    size_t len = strlen(name);
    return len >= 5 && (strcasecmp(name + len - 4, ".rpx") == 0 || strcasecmp(name + len - 4, ".rpl") == 0);
}

// The same for an NTFS drive, where no files can be made: the code goes to free space, which stays marked as free. The
// game reads it by sector (sendCodeMap) and nothing else writes to the drive meanwhile, so it needs no more than that.
// Only if the drive was left in order (ntfsCheckFree); otherwise what looks free may not be.
static int unpackToFree(const Game *g, CodeList *l, void *buf, size_t bufSize) {
    static uint64_t bytes[MAP_MAX_FILES];
    static uint32_t at[MAP_MAX_FILES];
    const uint32_t ss = usbDiscSectorSize();
    OSTime t0 = OSGetTime();
    int n = 0, ok = 1;
    for (int i = 0; i < l->n; i++) {
        if (!isCode(l->e[i].name)) continue;
        if (n == MAP_MAX_FILES || !l->e[i].size || l->e[i].size > 0x40000000) return -1;
        bytes[n++] = l->e[i].size;
    }
    drawProgress(g, "Unpacking game code to the USB drive...", 0, l->total);
    int e = n ? ntfsFreeSpace("usb", bytes, at, n) : -ENOENT;
    if (e) {
        LOG("USB free space: can't be used, %s (%d)", e == -EBUSY ? "the drive wasn't removed safely from Windows, or needs a check" :
            e == -ENOSPC ? "not enough of it" : "error", e);
        return -1;
    }
    OSTime t1     = OSGetTime();
    uint64_t done = 0;
    for (int i = 0, k = 0; i < l->n && ok; i++) {
        CodeEntry *c = &l->e[i];
        if (!isCode(c->name)) continue;
        for (uint64_t o = 0; ok && o < c->size;) {
            // Whole blocks, so every write starts at a sector. wuaRead can return less than asked for.
            size_t want = c->size - o < bufSize ? (size_t) (c->size - o) : bufSize, have = 0;
            while (have < want) {
                int64_t r = wuaRead(gWua, c->node, o + have, (uint8_t *) buf + have, want - have);
                if (r <= 0) break;
                have += (size_t) r;
            }
            uint32_t count = (uint32_t) ((want + ss - 1) / ss);
            ok = have == want;
            if (ok) memset((uint8_t *) buf + want, 0, count * ss - want);
            ok = ok && UsbLdr_usb_disc_interface.writeSectors(at[k] + (uint32_t) (o / ss), count, buf);
            o += want;
            done += want;
            drawProgress(g, "Unpacking game code to the USB drive...", done, l->total);
        }
        if (!ok) LOG("USB free space: writing %s failed", c->name);
        c->sector = at[k++];
    }
    LOG("USB free space: found in %llu ms at sector %lu, %llu bytes in %llu ms", (unsigned long long) OSTicksToMilliseconds(t1 - t0),
        (unsigned long) at[0], (unsigned long long) done, (unsigned long long) OSTicksToMilliseconds(OSGetTime() - t1));
    if (ok && sendCodeMap(l) == 0) return 0;
    for (int i = 0; i < l->n; i++) l->e[i].sector = 0;
    return -1;
}

// Unpacks a WUA's .rpx and .rpl files to the temporary folder on the USB drive and sends their map to the IOSU part.
// Returns 0 if the code can be read from there. Otherwise the folder is removed again and the code goes to the SD card.
static int unpackToUsb(const Game *g, CodeList *l, void *buf, size_t bufSize) {
    if (gDrives[gDrive].fs == USB_FS_NTFS) return unpackToFree(g, l, buf, bufSize);
    struct statvfs vfs;
    if (statvfs("usb:/", &vfs) != 0 || (uint64_t) vfs.f_bfree * vfs.f_frsize < l->total + 64 * 1024 * 1024) {
        LOG("USB temp folder: not enough free space on the drive");
        return -1;
    }
    OSTime t0 = OSGetTime();
    drawProgress(g, "Unpacking game code to the USB drive...", 0, l->total);
    if (mkdirs(USB_CACHE) != 0) {
        LOG("USB temp folder: can't create it (errno %d)", errno);
        return -1;
    }
    OSTime t1     = OSGetTime(); // creating the folder includes the search for free space on the drive
    uint64_t done = 0;
    int ok        = 1;
    for (int i = 0; i < l->n && ok; i++) {
        CodeEntry *e = &l->e[i];
        size_t len   = strlen(e->name);
        if (len < 5 || (strcasecmp(e->name + len - 4, ".rpx") != 0 && strcasecmp(e->name + len - 4, ".rpl") != 0)) continue;
        char path[768];
        snprintf(path, sizeof path, USB_CACHE "/%s", e->name);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666); // not stdio: whole 1 MiB blocks go to the drive in one request
        ok     = fd >= 0;
        for (uint64_t o = 0; ok && o < e->size;) {
            int64_t r = wuaRead(gWua, e->node, o, buf, bufSize);
            ok        = r > 0 && write(fd, buf, (size_t) r) == (ssize_t) r;
            if (!ok) break;
            o += (uint64_t) r;
            done += (uint64_t) r;
            drawProgress(g, "Unpacking game code to the USB drive...", done, l->total);
        }
        if (fd >= 0 && close(fd) != 0) ok = 0; // closing writes the driver's cache to the drive
        e->dir = USB_CACHE;
        if (!ok) LOG("USB temp folder: writing %s failed (errno %d)", e->name, errno);
    }
    LOG("USB temp folder: created in %llu ms, %llu bytes in %llu ms", (unsigned long long) OSTicksToMilliseconds(t1 - t0),
        (unsigned long long) done, (unsigned long long) OSTicksToMilliseconds(OSGetTime() - t1));
    if (ok && sendCodeMap(l) == 0) return 0;
    rmTree(USB_CACHE);
    return -1;
}

// Copies code/ to the SD card (unless it can be read from the USB drive, sendCodeMap) and reads cos.xml's argstr for
// the .rpx. The cache folder is emptied first on every
// launch, so only the game being started has code on the SD card (the files must stay while it runs: games load
// some .rpl files later, e.g. MK8's mvplayer-gui). With an update, update/code/ is merged over code/ (same file name:
// the update's wins).
static int prepareCode(const Game *g, char *rpx, size_t rpxSize, char *cacheRel, size_t cacheRelSize) {
    char srcBase[512], srcUpd[512], cacheAbs[512];
    snprintf(srcBase, sizeof srcBase, USB_GAMES "/%s/code", g->folder);
    snprintf(srcUpd, sizeof srcUpd, USB_GAMES "/%s/update/code", g->folder);
    // A WUA is already open here (launchGame).
    if (g->hasUpdate) snprintf(cacheRel, cacheRelSize, CACHE_DIR "/%s/code-v%s", g->id, g->updVer);
    else snprintf(cacheRel, cacheRelSize, CACHE_DIR "/%s/code", g->id);
    snprintf(cacheAbs, sizeof cacheAbs, SD_ROOT "%s", cacheRel);
    int removed = rmTree(SD_ROOT CACHE_DIR);
    int removedUsb = rmTree(USB_CACHE);
    LOG("cache: removed %d old files from the SD card, %d from the USB drive", removed, removedUsb);

    // cos.xml <argstr> names the main .rpx, and may have arguments after it; fall back to the only/first .rpx in code/.
    // Its memory values go to the IOSU part with the code dir.
    rpx[0] = 0;
    memset(&gCos, 0, sizeof gCos);
    gArgs[0] = 0;
    char *cos = readCodeFile(g, "cos.xml", 256 * 1024);
    if (cos) {
        parseCos(cos);
        static char arg[4096];
        if (xmlValue(cos, "argstr", arg, sizeof arg)) {
            char *sp = strchr(arg, ' ');
            if (sp) *sp++ = 0;
            if (sp && strlen(sp) < sizeof gArgs) strcpy(gArgs, sp);
            if (sp) LOG("cos.xml arguments: %.200s%s", sp, gArgs[0] ? "" : " (too long, left out)");
            snprintf(rpx, rpxSize, "%s", arg);
        }
        free(cos);
    }
    // app.xml <sdk_version> (decimal): the host should report the game's SDK, not Daily Log's 20910. coreinit picks
    // per-SDK behaviour from it, e.g. whether other threads are stopped when the game exits (Minecraft, SDK 21213,
    // crashed in its server thread on every exit).
    char *app = gCos.magic == USBLDR_COS_MAGIC ? readCodeFile(g, "app.xml", 64 * 1024) : NULL;
    if (app) {
        char v[32];
        if (gCos.magic == USBLDR_COS_MAGIC && xmlValue(app, "sdk_version", v, sizeof v)) {
            gCos.sdk_version = (uint32_t) strtoul(v, NULL, 10);
            LOG("app.xml sdk_version %lu", (unsigned long) gCos.sdk_version);
        }
        free(app);
    }

    // Collect the file list and total size first, for the progress bar.
    // Base code/ first, then update/code/: an update file replaces the base file of the same name.
    CodeList l = {0};
    const char *dirs[2] = {srcBase, srcUpd};
    for (int pass = 0; pass < (g->hasUpdate ? 2 : 1); pass++) {
        char name[256], path[768];
        int bad = 0;
        if (g->isWua) {
            snprintf(path, sizeof path, "%s/code", pass ? g->wuaUpd : g->wuaBase);
            int32_t d = wuaLookup(gWua, path);
            if (d < 0 || !wuaIsDir(gWua, d)) { free(l.e); return fail("The game's code/ folder is missing", "%s", path); }
            for (uint32_t k = 0; k < wuaDirCount(gWua, d) && !bad; k++) {
                int32_t c = wuaDirChild(gWua, d, k);
                if (wuaIsDir(gWua, c)) continue;
                wuaName(gWua, c, name, sizeof name);
                bad = addCode(&l, name, wuaFileSize(gWua, c), NULL, c, pass);
            }
        } else {
            DIR *d = opendir(dirs[pass]);
            if (!d) { free(l.e); return fail("Can't open the game's code/ folder", "%s (errno %d)", dirs[pass], errno); }
            struct dirent *e;
            while (!bad && (e = readdir(d))) {
                if (e->d_name[0] == '.' || e->d_type == DT_DIR) continue;
                snprintf(path, sizeof path, "%s/%s", dirs[pass], e->d_name);
                struct stat st;
                if (stat(path, &st) != 0) { closedir(d); free(l.e); return fail("Can't read the game's code/ folder", "%s (errno %d)", path, errno); }
                bad = addCode(&l, e->d_name, (uint64_t) st.st_size, dirs[pass], -1, pass);
            }
            closedir(d);
        }
        if (bad) { free(l.e); return fail("Out of memory", "code file list"); }
    }

    // No argstr: the first .rpx.
    int found = 0;
    for (int i = 0; i < l.n; i++) {
        size_t len = strlen(l.e[i].name);
        if (!rpx[0] && len > 4 && strcasecmp(l.e[i].name + len - 4, ".rpx") == 0) snprintf(rpx, rpxSize, "%s", l.e[i].name);
        found |= rpx[0] && strcasecmp(l.e[i].name, rpx) == 0;
    }
    if (!found) { free(l.e); return fail("No main .rpx in the game's code/ folder", "cos.xml names \"%s\"", rpx); }

    // A folder game's code can be read from the USB drive as it is; a WUA's is compressed and is unpacked to a temporary
    // folder there. The SD card is the fallback for both.
    if (!g->isWua && sendCodeMap(&l) == 0) {
        LOG("code/: %d files (%d from update v%s), read from the USB drive, rpx %s", l.n, l.fromUpdate, g->hasUpdate ? g->updVer : "-", rpx);
        snprintf(cacheRel, cacheRelSize, "%s", USBLDR_MAP_CODEDIR);
        free(l.e);
        return 0;
    }
    size_t bufSize = 1024 * 1024;
    void *buf      = memalign(0x40, bufSize);
    if (!buf) { free(l.e); return fail("Out of memory", "copy buffer"); }
    if (g->isWua && unpackToUsb(g, &l, buf, bufSize) == 0) {
        LOG("code/: %d files (%d from update v%s), unpacked to the USB drive, rpx %s", l.n, l.fromUpdate, g->hasUpdate ? g->updVer : "-", rpx);
        snprintf(cacheRel, cacheRelSize, "%s", USBLDR_MAP_CODEDIR);
        free(buf);
        free(l.e);
        return 0;
    }
    if (mkdirs(cacheAbs) != 0) {
        free(buf);
        free(l.e);
        return fail("Can't create the code cache on the SD card", "%s (errno %d)", cacheAbs, errno);
    }

    uint64_t done = 0;
    int ret       = 0;
    OSTime t0     = OSGetTime();
    for (int i = 0; i < l.n && ret == 0; i++) {
        const CodeEntry *e = &l.e[i];
        char src[768], dst[768];
        snprintf(dst, sizeof dst, "%s/%s", cacheAbs, e->name);
        FILE *in = NULL;
        if (!g->isWua) {
            snprintf(src, sizeof src, "%s/%s", e->dir, e->name);
            in = fopen(src, "rb");
            if (!in) { ret = fail("Can't read the game's code from the USB drive", "%s (errno %d)", e->name, errno); break; }
        }
        FILE *out = fopen(dst, "wb");
        if (!out) {
            ret = fail("Can't write the game's code to the SD card", "%s (errno %d)", e->name, errno);
            if (in) fclose(in);
            break;
        }
        for (uint64_t o = 0; o < e->size;) {
            int64_t r = in ? (int64_t) fread(buf, 1, bufSize, in) : wuaRead(gWua, e->node, o, buf, bufSize);
            if (r <= 0) { ret = fail("Reading from the USB drive failed", "%s at offset %llu", e->name, (unsigned long long) o); break; }
            if (fwrite(buf, 1, (size_t) r, out) != (size_t) r) { ret = fail("Writing to the SD card failed", "%s (errno %d) - is it full?", e->name, errno); break; }
            o += (uint64_t) r;
            done += (uint64_t) r;
            drawProgress(g, g->isWua ? "Extracting game code to the SD card..." : "Copying game code to the SD card...", done, l.total);
        }
        if (in) fclose(in);
        if (fclose(out) != 0 && ret == 0) ret = fail("Writing to the SD card failed", "%s (errno %d)", e->name, errno);
        if (ret != 0) remove(dst);
    }
    free(buf);
    free(l.e);
    LOG("code/: %d files (%d from update v%s), %llu bytes, %llu ms, rpx %s", l.n, l.fromUpdate, g->hasUpdate ? g->updVer : "-",
        (unsigned long long) l.total, (unsigned long long) OSTicksToMilliseconds(OSGetTime() - t0), rpx);
    return ret;
}

static int launchGame(const Game *g) {
    if (g->problem[0]) return fail(g->isWua ? "This WUA can't be started" : "This game folder is incomplete", "%s", g->problem);
    if (!gMochaOk) return fail("Mocha isn't running", "WiiU USB Loader needs Aroma.");
    if (gPluginLoaded == 0)
        return fail("The WiiU USB Loader plugin isn't installed", "Put WiiUUSBLoader.wps in sd:/wiiu/environments/aroma/plugins and restart the console.");
    uint64_t host = _SYSGetSystemApplicationTitleId(SYSTEM_APP_ID_DAILY_LOG);
    if (!SYSCheckTitleExists(host)) return fail("Daily Log isn't installed", "It's used as the host app for USB games.");

    char rpx[64], cacheRel[256];
    drawProgress(g, "Checking cached game code...", 0, 0);
    char err[128];
    if (iosPatchInstall(err, sizeof err) != 0) return fail("This version of Mocha isn't supported", "%s", err);
    if (g->isWua && openArchive(g->folder, err, sizeof err) != 0) return fail("Can't read the WUA", "%s: %s", g->folder, err);
    int prepared = prepareCode(g, rpx, sizeof rpx, cacheRel, sizeof cacheRel);
    closeArchive();
    if (prepared != 0) return -1;
    drawProgress(g, "Starting...", 1, 1);
    if (aromaPluginLoad(err, sizeof err) != 0) return fail("The Aroma plugin can't be loaded", "%s", err);

    // Line 1: folder or archive name, line 2: id (save folder), line 3: space-separated options for the plugin:
    //   folder: "update" (merge update/content), "dlc=<title id>,<version>,<group id>"
    //   WUA:    "wua=<base title folder>", "update=<title folder>", the same dlc=, and "dlcdir=<title folder>"
    //   both:   "drive=<partition>": the one this app uses (usbPartitionToText)
    char drive[USB_PARTITION_TEXT], wua[80] = "", update[80] = "", dlc[96] = "", dlcDir[80] = "", note[USBLDR_LAUNCH_MAX + 1];
    usbPartitionToText(&gDrives[gDrive], drive, sizeof drive);
    if (g->isWua) snprintf(wua, sizeof wua, "wua=%s ", g->wuaBase);
    if (g->hasUpdate) snprintf(update, sizeof update, g->isWua ? "update=%s " : "update ", g->wuaUpd);
    if (g->hasDlc) snprintf(dlc, sizeof dlc, "dlc=%s,%s,%s ", g->dlcTid, g->dlcVer, g->dlcGroup);
    if (g->hasDlc && g->isWua) snprintf(dlcDir, sizeof dlcDir, "dlcdir=%s ", g->wuaDlc);
    int length = snprintf(note, sizeof note, "%s\n%s\ndrive=%s %s%s%s%s\n", g->folder, g->saveId, drive, wua, update, dlc, dlcDir);
    if (length < 0 || length >= (int) sizeof note) return fail("Can't start this game", "Its launch note is too long");
    if (g->hasDlc) LOG("DLC %s v%s group %s", g->dlcTid, g->dlcVer, g->dlcGroup);

    // The Stroopwafel plugin keeps it in memory. Without that plugin, or with an older one, it goes through a file
    int nres = iosPatchSetLaunch(note);
    remove(PENDING); // one of an older version, or of a launch that didn't happen
    if (nres != 0) {
        mkdirs(SD_ROOT "wiiu/usbloader");
        FILE *pf = fopen(PENDING, "w");
        if (!pf) return fail("Can't write to the SD card", "pending.txt (errno %d)", errno);
        int bad = fputs(note, pf) < 0;
        if (fclose(pf) != 0 || bad) {
            remove(PENDING);
            return fail("Can't write to the SD card", "pending.txt (errno %d) - is it full?", errno);
        }
    }
    LOG("launch note: %d bytes, %s", length, nres == 0 ? "in memory" : "in pending.txt");

    int ires = sendCodeDir(cacheRel, rpx);
    if (ires != 0) {
        iosPatchSetLaunch(NULL);
        remove(PENDING);
        return fail("Can't prepare the console for the game", "IOS_Ioctl %d", ires);
    }
    LOG("launching %s (%s), rpx %s from sd:/%s, host %016llX", g->name, g->id, rpx, cacheRel, (unsigned long long) host);
    unmountUsb(); // the plugin mounts the drive again in the game's process
    _SYSLaunchTitleWithStdArgsInNoSplash(host, NULL);
    return 0;
}

// ---------------------------------------------------------------- touch and settings

enum { LIST_Y = 100, ROW_H = 112, ROWS = 5 }; // the list view's layout

// The list scrolls by pixels. With the buttons it glides to keep the selection on the screen. A finger drags it freely
// and it coasts to a stop; the selection stays on its game, even off the screen, so the highlight doesn't move about.
static float gScroll, gScrollSpeed; // pixels, pixels per frame
static int gScrollFree;             // last moved by touch: don't follow the selection

static int rowAt(int y) { return (int) floorf((y - LIST_Y + gScroll) / ROW_H); }

// Swipe to scroll, tap a game to select it, tap the selected game to start it
static void listTouch(int *sel) {
    static int was, startX, startY, dragged, caught;
    static float from;
    float last = gGameCount > ROWS ? (gGameCount - ROWS) * ROW_H : 0;
    if (gTouching) {
        if (!was) {
            startX  = gTouchX;
            startY  = gTouchY;
            dragged = 0;
            caught  = fabsf(gScrollSpeed) > 2; // this touch stops a moving list: not a tap
            gScrollSpeed = 0;
        }
        if (!dragged && (abs(gTouchX - startX) > 20 || abs(gTouchY - startY) > 14)) {
            dragged     = 1;
            gScrollFree = 1;
            from        = gScroll + gTouchY; // from here on, so the list doesn't jump
        }
        if (dragged) {
            float want = from - gTouchY, before = gScroll;
            if (want < 0) { want = 0; from = gTouchY; } // at an end: turning back moves it at once
            if (want > last) { want = last; from = last + gTouchY; }
            gScroll += (want - gScroll) * 0.6f; // evens out the touchscreen's jitter
            gScrollSpeed = gScrollSpeed * 0.6f + (gScroll - before) * 0.4f;
        }
    } else {
        if (was && !dragged && !caught && startY >= LIST_Y && startY < LIST_Y + ROWS * ROW_H) {
            int i = rowAt(startY);
            if (i == *sel) gPressed |= BTN_A;
            else if (i >= 0 && i < gGameCount) *sel = i;
            gScrollFree = 0; // brings a half-hidden row fully into view
        }
        if (gScrollFree) {
            gScroll += gScrollSpeed;
            gScrollSpeed *= 0.95f;
            if (fabsf(gScrollSpeed) < 0.3f) gScrollSpeed = 0;
            if (gScroll < 0) gScroll = gScrollSpeed = 0;
            if (gScroll > last) { gScroll = last; gScrollSpeed = 0; }
        }
    }
    was = gTouching;
}

// A button after scrolling by touch: if the selection is out of sight, take the nearest game on the screen instead of
// acting on one that can't be seen. Returns 1 if it did (the press is used up).
static int listCatchUp(int *sel) {
    if (!gScrollFree) return 0;
    gScrollFree  = 0;
    gScrollSpeed = 0;
    int first = (int) ceilf(gScroll / ROW_H - 0.5f), end = first + ROWS - 1; // rows at least half on the screen
    if (*sel >= first && *sel <= end) return 0;
    *sel = *sel < first ? first : end;
    if (*sel >= gGameCount) *sel = gGameCount - 1;
    return 1;
}

static void listFollow(int sel) {
    if (gScrollFree) return;
    float want = gScroll, y = sel * ROW_H;
    if (want > y) want = y;
    if (want < y - (ROWS - 1) * ROW_H) want = y - (ROWS - 1) * ROW_H;
    gScroll += (want - gScroll) * 0.3f;
    if (fabsf(want - gScroll) < 0.5f) gScroll = want;
}

// The covers move freely under a finger, then glide on and settle on a case. The selection is whichever is in the middle.
static float gCover;    // the game in the middle: 2.5 is halfway from game 2 to game 3
static int gCoverGlide; // moved by touch and not settled yet

// Glides to the selection, after a button or a tap
static void coverFollow(int sel) {
    gCoverGlide = 0;
    if (fabsf(sel - gCover) > 4) gCover = sel;
    gCover += (sel - gCover) * 0.18f;
    if (fabsf(sel - gCover) < 0.002f) gCover = sel;
}

// Left or right held down: the covers run past at a steady speed and settle when it's let go. Returns 1 while running.
static int coverRun(int *sel) {
    static int dir, frames, running;
    static float speed; // covers per second
    static Uint32 last;
    Uint32 now = SDL_GetTicks();
    float dt   = (now - last) / 1000.0f, end;
    int want   = gTouching ? 0 : !!(gHeld & BTN_RIGHT) - !!(gHeld & BTN_LEFT);
    last       = now;
    if (dt > 0.05f) dt = 0.05f;
    if (want != dir) {
        if (running) { // let go: on to the next case, never back
            *sel = (int) (dir > 0 ? ceilf(gCover - 0.2f) : floorf(gCover + 0.2f));
            if (want) *sel += want; // straight into the other direction
            if (*sel < 0) *sel = 0;
            if (*sel > gGameCount - 1) *sel = gGameCount - 1;
        }
        dir     = want;
        frames  = 0;
        running = 0;
        return 0;
    }
    end = dir > 0 ? gGameCount - 1 : 0;
    if (!dir || ++frames < 18 || gCover == end) { running = 0; return 0; }
    if (!running) speed = 5;
    running     = 1;
    gCoverGlide = 0;
    speed += (13 - speed) * 2 * dt;
    gCover += dir * speed * dt;
    if ((end - gCover) * dir <= 0) gCover = end;
    *sel = (int) lroundf(gCover);
    return 1;
}

// Swipe to scroll, tap a side case to move to it, tap the middle case to start it
static void carouselTouch(int *sel) {
    enum { CASE_W = 240 }; // finger movement for one case
    const float slow = 0.07f; // share of the remaining way covered in each frame of the glide
    static int was, startX, startY, dragged, caught, mine;
    static float from, speed, target;
    if (gCoverGlide && *sel != mine) gCoverGlide = 0; // a button chose another game
    if (gTouching) {
        if (!was) {
            startX  = gTouchX;
            startY  = gTouchY;
            dragged = 0;
            caught  = gCoverGlide && fabsf(target - gCover) > 0.1f; // this touch stops moving covers: not a tap
            speed   = 0;
        }
        if (!dragged && (abs(gTouchX - startX) > 14 || abs(gTouchY - startY) > 20)) {
            dragged = 1;
            from    = gCover * CASE_W + gTouchX; // from here on, so the covers don't jump
        }
        if (dragged) {
            float last = (gGameCount - 1) * CASE_W, want = from - gTouchX, before = gCover;
            if (want < 0) { want = 0; from = gTouchX; } // at an end: turning back moves them at once
            if (want > last) { want = last; from = last + gTouchX; }
            gCover += (want / CASE_W - gCover) * 0.6f; // evens out the touchscreen's jitter
            speed = speed * 0.6f + (gCover - before) * 0.4f;
        }
        if (dragged || caught) {
            gCoverGlide = 1;
            target      = gCover;
            *sel = mine = (int) lroundf(gCover);
        } else coverFollow(*sel);
    } else {
        if (was && (dragged || caught)) { // let go: glide as far as the speed carries, to the nearest case
            target = roundf(gCover + speed / slow);
            if (target < 0) target = 0;
            if (target > gGameCount - 1) target = gGameCount - 1;
        } else if (was && startY > 90 && startY < COVER_TITLE_Y) {
            if (startX < 470) { if (*sel > 0) (*sel)--; }
            else if (startX > 810) { if (*sel < gGameCount - 1) (*sel)++; }
            else gPressed |= BTN_A;
        }
        if (gCoverGlide) {
            gCover += (target - gCover) * slow;
            if (fabsf(target - gCover) < 0.004f) { gCover = target; gCoverGlide = 0; }
            *sel = mine = (int) lroundf(gCover);
        } else coverFollow(*sel);
    }
    was = gTouching;
}

// ---------------------------------------------------------------- settings.txt

// Lines of name=value: view=covers or list, drive=auto or the chosen partition (usbPartitionToText)
#define SETTINGS  SD_ROOT "wiiu/usbloader/settings.txt"
#define OLD_VIEW  SD_ROOT "wiiu/usbloader/view.txt"  // up to v0.11.0: "1" for the cover view
#define OLD_DRIVE SD_ROOT "wiiu/usbloader/drive.txt" // up to v0.11.0: the partition

static int gCoverView;
static char gDriveChoice[USB_PARTITION_TEXT]; // empty: automatic

static int saveSettings(void) {
    mkdirs(SD_ROOT "wiiu/usbloader");
    FILE *f = fopen(SETTINGS, "wb");
    int ok  = f && fprintf(f, "view=%s\ndrive=%s\n", gCoverView ? "covers" : "list", gDriveChoice[0] ? gDriveChoice : "auto") > 0;
    if (f && fclose(f) != 0) ok = 0;
    if (!ok) LOG("can't write settings.txt (errno %d)", errno);
    return ok;
}

static void setDriveChoice(const char *text) {
    UsbPartition p;
    snprintf(gDriveChoice, sizeof gDriveChoice, "%s", text);
    if (!usbPartitionFromText(gDriveChoice, &p)) gDriveChoice[0] = 0; // "auto" too
}

static void loadSettings(void) {
    char line[128];
    FILE *f = fopen(SETTINGS, "rb");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            if (strncmp(line, "view=", 5) == 0) gCoverView = strcmp(line + 5, "covers") == 0;
            if (strncmp(line, "drive=", 6) == 0) setDriveChoice(line + 6);
        }
        fclose(f);
        return;
    }
    // The two files used before
    int old = 0;
    if ((f = fopen(OLD_VIEW, "rb"))) {
        gCoverView = fgetc(f) == '1';
        fclose(f);
        old = 1;
    }
    if ((f = fopen(OLD_DRIVE, "rb"))) {
        if (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            setDriveChoice(line);
        }
        fclose(f);
        old = 1;
    }
    if (old && saveSettings()) {
        remove(OLD_VIEW);
        remove(OLD_DRIVE);
        LOG("view.txt and drive.txt are now settings.txt: %s, drive %s", gCoverView ? "covers" : "list", gDriveChoice[0] ? gDriveChoice : "auto");
    }
}

static void saveView(int carousel) {
    gCoverView = carousel;
    saveSettings();
}

// ---------------------------------------------------------------- choosing the drive

static void saveDriveChoice(const UsbPartition *p) { // NULL: automatic
    gDriveChoice[0] = 0;
    if (p) usbPartitionToText(p, gDriveChoice, sizeof gDriveChoice);
    saveSettings();
}

// "Drive 1, partition 2", or only "Drive 1" if it isn't partitioned
static void driveNumber(const UsbPartition *p, char *out, size_t size) {
    int n = 0;
    for (const UsbPartition *q = gDrives; q <= p; q++) n += q == gDrives || strcmp(q->device, q[-1].device) != 0;
    if (p->number) snprintf(out, size, "Drive %d, partition %d", n, p->number);
    else snprintf(out, size, "Drive %d", n);
}

static void clearGames(void) {
    carouselClear();
    for (int i = 0; i < gGameCount; i++)
        if (gGames[i].icon) SDL_DestroyTexture(gGames[i].icon);
    gGameCount = 0;
}

// Mounts the chosen (or detected) partition and lists its games. search: look for connected drives first. fresh: read every
// game again instead of using the saved list.
static int openDrive(int search, int fresh) {
    OSTime t0 = OSGetTime();
    clearGames();
    unmountUsb();
    gDrive        = -1;
    gDriveName[0] = 0;
    if (search) {
        gDriveCount = usbListPartitions(gDrives, USB_MAX_PARTITIONS);
        LOG("%d partitions found in %lu ms", gDriveCount, (unsigned long) OSTicksToMilliseconds(OSGetTime() - t0));
    }
    if (!gDriveCount) return fail("No USB drive found", "Connect a FAT32 or NTFS USB drive with games in /wiiu/games, then search again.");
    int i;
    if (gDriveChoice[0]) {
        UsbPartition want;
        i = usbPartitionFromText(gDriveChoice, &want) ? usbFindPartition(gDrives, gDriveCount, &want) : -1;
        if (i < 0) return fail("The USB drive you chose isn't connected", "Connect it and search again, or choose another one.");
    } else {
        i = usbAutoPartition(gDrives, gDriveCount);
        if (i < 0) return fail("Can't read the USB drive", "It must be formatted FAT32 or NTFS, with an MBR partition table.");
    }
    if (!usbMountPartition("usb", &gDrives[i], 64)) // 2 MB cache: room for the lists of where files are
        return fail("Can't read the USB drive", "It must be formatted FAT32 or NTFS, with an MBR partition table.");
    gUsbMounted = 1;
    gDrive      = i;
    if (gDrives[i].label[0]) snprintf(gDriveName, sizeof gDriveName, "%s", gDrives[i].label);
    else driveNumber(&gDrives[i], gDriveName, sizeof gDriveName);
    t0 = OSGetTime();
    scanGames(&gDrives[i], fresh);
    LOG("%d games found in %lu ms on %s partition %d (%s, %lu-byte sectors), plugin loaded: %d", gGameCount,
        (unsigned long) OSTicksToMilliseconds(OSGetTime() - t0), gDrives[i].device, gDrives[i].number,
        gDriveChoice[0] ? "chosen" : "automatic", (unsigned long) gDrives[i].sectorSize, gPluginLoaded);
    if (!isDir(USB_GAMES) && !isDir(USB_WUA)) return fail("No games folder on the USB drive", "Put game folders and .wua files in usb:/wiiu/games/.");
    return 0;
}

static void setUpCovers(void) {
    carouselInit(gGameCount);
    for (int i = 0; i < gGameCount; i++) carouselSetGame(i, gGames[i].id6, gGames[i].icon);
}

enum { DRIVE_Y = 104, DRIVE_H = 92, DRIVE_ROWS = 6 }; // the drive screen's layout

static void drawDrives(int row, int top) { // row 0 is automatic, then the partitions
    drawFrame("{DPAD} Choose    {A} Use    {Y} Search again    {B} Back    {HOME} Exit");
    drawText(gFont, WHITE, SCREEN_W / 2, 22, 1, 0, "USB drives");
    for (int i = top; i <= gDriveCount && i < top + DRIVE_ROWS; i++) {
        const int y     = DRIVE_Y + (i - top) * DRIVE_H;
        const int inUse = i ? gDriveChoice[0] && gDrive == i - 1 : !gDriveChoice[0];
        if (i == row) fillRect(30, y, SCREEN_W - 60, DRIVE_H - 8, 45, 70, 115);
        if (inUse) fillRect(30, y, 8, DRIVE_H - 8, 120, 220, 140);
        if (!i) {
            const int a = usbAutoPartition(gDrives, gDriveCount);
            char now[40] = "no usable drive found";
            if (a >= 0) driveNumber(&gDrives[a], now, sizeof now);
            drawText(gFont, WHITE, 60, y + 6, 0, 0, "Automatic");
            drawText(gFontSmall, GREY, 60, y + 48, 0, 0, "The first partition with a wiiu/games folder  -  now: %s", now);
            continue;
        }
        const UsbPartition *p = &gDrives[i - 1];
        static const char *const fs[] = {"unknown format", "FAT32", "exFAT", "NTFS"};
        char number[40], size[24] = "";
        driveNumber(p, number, sizeof number);
        const uint64_t tenths = p->total * p->sectorSize / 100000000; // of a GB, counted like on the box
        if (tenths >= 100) snprintf(size, sizeof size, "%llu GB  -  ", (unsigned long long) (tenths / 10));
        else if (tenths) snprintf(size, sizeof size, "%llu.%llu GB  -  ", (unsigned long long) (tenths / 10), (unsigned long long) (tenths % 10));
        const int usable = usbUsable(p);
        drawText(gFont, usable ? WHITE : DIM, 60, y + 6, 0, 0, "%s%s%s", p->label, p->label[0] ? "  -  " : "", number);
        drawText(gFontSmall, usable ? GREY : DIM, 60, y + 48, 0, 0, "%s%s%s", size, fs[p->fs],
                 !usable ? "  -  can't be used, it must be FAT32 or NTFS" : p->hasGames ? "  -  has a wiiu/games folder" : "");
    }
    if (gDriveCount + 1 > DRIVE_ROWS) drawText(gFontSmall, GREY, SCREEN_W - 50, DRIVE_Y + 6, 2, 0, "%d / %d", row + 1, gDriveCount + 1);
}

// ---------------------------------------------------------------- settings

enum { MENU_DRIVE, MENU_SEARCH, MENU_REREAD, MENU_ART, MENU_ROWS }; // laid out like the drive screen

static void drawMenu(int row) {
    static const char *const title[MENU_ROWS] = {"USB drive", "Search for USB drives", "Read all games again", "Download cover art"};
    drawFrame("{DPAD} Choose    {A} Select    {B} Back    {HOME} Exit");
    drawText(gFont, WHITE, SCREEN_W / 2, 22, 1, 0, "Settings");
    for (int i = 0; i < MENU_ROWS; i++) {
        const int y = DRIVE_Y + i * DRIVE_H;
        if (i == row) fillRect(30, y, SCREEN_W - 60, DRIVE_H - 8, 45, 70, 115);
        drawText(gFont, i == MENU_ART && !gGameCount ? DIM : WHITE, 60, y + 6, 0, 0, "%s", title[i]);
        if (i == MENU_DRIVE)
            drawText(gFontSmall, GREY, 60, y + 48, 0, 1160, "%s  -  now: %s", gDriveChoice[0] ? "Chosen by you" : "Automatic", gDrive >= 0 ? gDriveName : "none");
        else if (i == MENU_SEARCH)
            drawText(gFontSmall, GREY, 60, y + 48, 0, 1160, "After connecting or swapping a drive  -  %d partition%s found, %d games", gDriveCount, gDriveCount == 1 ? "" : "s", gGameCount);
        else
            drawText(gFontSmall, GREY, 60, y + 48, 0, 1160, "%s", i == MENU_REREAD ? "Doesn't use the saved games list. Takes longer." : "Box and disc art for all games, saved on the SD card");
    }
}

// ---------------------------------------------------------------- searching for a game

enum { FIND_Y = 92, FOUND_Y = 150, FOUND_H = 46, FOUND_ROWS = 5, KEYS_X = 60, KEYS_Y = 388, KEY_W = 116, KEY_H = 68 };
static const char *const gKeys[] = {"1234567890", "QWERTYUIOP", "ASDFGHJKL<", "ZXCVBNM___"}; // <: delete, _: space

static char gTyped[32];
static int *gFound, gFoundCount;
static int gFoundRow;                // the selected result (-1: on the keyboard)
static float gFoundScroll, gFoundSpeed; // pixels, pixels per frame
static int gFoundFree;               // last moved by touch: don't follow the selection
static int gFoundTap = -1;           // the result under the finger
static int gKeyRow = 1, gKeyCol = 0; // on the keyboard

static void findGames(void) {
    gFoundCount  = gFoundFree = 0;
    gFoundRow    = gFoundTap = -1;
    gFoundScroll = gFoundSpeed = 0;
    if (!gFound) gFound = malloc(sizeof *gFound * (gGameCount + 1));
    char *rank = malloc(gGameCount + 1);
    if (!gFound || !rank) { free(rank); return; }
    char typed[sizeof gTyped], name[256];
    searchPlain(gTyped, typed, sizeof typed);
    for (int i = 0; i < gGameCount; i++) {
        searchPlain(gGames[i].name, name, sizeof name);
        rank[i] = searchRank(name, typed);
    }
    for (int k = 0; k <= 2; k++) // the best matches first, each kind in the order of the list
        for (int i = 0; i < gGameCount; i++)
            if (rank[i] == k) gFound[gFoundCount++] = i;
    free(rank);
}

static void searchOpen(void) {
    free(gFound); // the list of games may be another one now
    gFound    = NULL;
    gTyped[0] = 0;
    gKeyRow   = 1;
    gKeyCol   = 0;
    findGames();
}

static void typeKey(char key) {
    size_t n = strlen(gTyped);
    if (key == '<') {
        if (!n) return;
        gTyped[n - 1] = 0;
    } else {
        if (key == '_') key = ' ';
        if (n + 1 >= sizeof gTyped || (key == ' ' && (!n || gTyped[n - 1] == ' '))) return;
        gTyped[n]     = key;
        gTyped[n + 1] = 0;
    }
    findGames();
}

// Typing by touch, and the results: tap one to choose it, swipe to scroll. Returns the number of the chosen game, or -1.
static int searchTouch(void) {
    static int was, startY, dragged, mine; // mine: the finger came down on the results
    static float from;
    const float last = gFoundCount > FOUND_ROWS ? (gFoundCount - FOUND_ROWS) * FOUND_H : 0;
    int chosen = -1;
    if (gTouching && !was) {
        mine    = gTouchY >= FOUND_Y && gTouchY < FOUND_Y + FOUND_ROWS * FOUND_H;
        dragged = 0;
        startY  = gTouchY;
        if (mine) {
            const int i = (int) ((gTouchY - FOUND_Y + gFoundScroll) / FOUND_H);
            gFoundTap   = i < gFoundCount && fabsf(gFoundSpeed) < 2 ? i : -1; // while it glides, a touch only stops it
            gFoundSpeed = 0;
        } else if (gTouchY >= KEYS_Y && gTouchY < KEYS_Y + 4 * KEY_H && gTouchX >= KEYS_X && gTouchX < KEYS_X + 10 * KEY_W) {
            gKeyRow   = (gTouchY - KEYS_Y) / KEY_H;
            gKeyCol   = (gTouchX - KEYS_X) / KEY_W;
            gFoundRow = -1;
            typeKey(gKeys[gKeyRow][gKeyCol]);
        }
    } else if (gTouching && mine) {
        if (!dragged && abs(gTouchY - startY) > 12) {
            dragged    = 1;
            gFoundFree = 1;
            gFoundTap  = -1;
            from       = gFoundScroll + gTouchY; // from here on, so the list doesn't jump
        }
        if (dragged) {
            float want = from - gTouchY, before = gFoundScroll;
            if (want < 0) { want = 0; from = gTouchY; } // at an end: turning back moves it at once
            if (want > last) { want = last; from = last + gTouchY; }
            gFoundScroll += (want - gFoundScroll) * 0.6f;
            gFoundSpeed = gFoundSpeed * 0.6f + (gFoundScroll - before) * 0.4f;
        }
    } else if (!gTouching) {
        // a tap counts once the finger is off, or the list of games would take it for a tap too
        if (was && gFoundTap >= 0) chosen = gFound[gFoundTap];
        gFoundTap = -1;
        if (gFoundFree) {
            gFoundScroll += gFoundSpeed;
            gFoundSpeed *= 0.95f;
            if (fabsf(gFoundSpeed) < 0.3f) gFoundSpeed = 0;
            if (gFoundScroll < 0) gFoundScroll = gFoundSpeed = 0;
            if (gFoundScroll > last) { gFoundScroll = last; gFoundSpeed = 0; }
        }
    }
    was = gTouching;
    return chosen;
}

// Returns the number of the chosen game, -1 for none yet, -2 to go back.
static int searchInput(void) {
    const int chosen = searchTouch();
    if (chosen >= 0) return chosen;
    if (gTouching) return -1; // no buttons meanwhile

    if (gPressed & BTN_B) return -2;
    if ((gPressed & BTN_X) && gFoundCount && gFoundRow < 0) return gFound[0];
    if (gPressed & BTN_Y) { typeKey('<'); return -1; }
    if (gFoundFree && gFoundRow >= 0 && (gPressed & (BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT | BTN_A))) {
        // after scrolling by touch: if the selection is out of sight, take the nearest one on the screen first
        const int first = (int) ceilf(gFoundScroll / FOUND_H - 0.5f), end = first + FOUND_ROWS - 1;
        const int out   = gFoundRow < first || gFoundRow > end;
        gFoundFree      = 0;
        if (out) { gFoundRow = gFoundRow < first ? first : end; return -1; }
    }
    if (gFoundRow >= 0) {
        if (gPressed & BTN_A) return gFound[gFoundRow];
        if (gPressed & BTN_UP) gFoundRow--; // from the first one to the keyboard's last row
        if (gFoundRow < 0) gKeyRow = 3;
        else if ((gPressed & BTN_DOWN) && ++gFoundRow >= gFoundCount) { gFoundRow = -1; gKeyRow = 0; }
        if (gPressed & BTN_LEFT) gFoundRow = gFoundRow > FOUND_ROWS ? gFoundRow - FOUND_ROWS : 0;
        if (gPressed & BTN_RIGHT) gFoundRow = gFoundRow + FOUND_ROWS < gFoundCount ? gFoundRow + FOUND_ROWS : gFoundCount - 1;
        if (gFoundRow >= 0 && !gFoundFree) { // glide to it
            float want = gFoundScroll, y = gFoundRow * FOUND_H;
            if (want > y) want = y;
            if (want < y - (FOUND_ROWS - 1) * FOUND_H) want = y - (FOUND_ROWS - 1) * FOUND_H;
            gFoundScroll += (want - gFoundScroll) * 0.3f;
            if (fabsf(want - gFoundScroll) < 0.5f) gFoundScroll = want;
        }
        return -1;
    }
    if (gPressed & BTN_A) { typeKey(gKeys[gKeyRow][gKeyCol]); return -1; }
    const int space = gKeyRow == 3 && gKeyCol >= 7; // one wide key
    if (gPressed & BTN_LEFT) gKeyCol = space ? 6 : (gKeyCol + 9) % 10;
    if (gPressed & BTN_RIGHT) gKeyCol = space ? 0 : (gKeyCol + 1) % 10;
    if (gPressed & (BTN_UP | BTN_DOWN)) {
        gKeyRow += gPressed & BTN_UP ? -1 : 1;
        if (gKeyRow < 0 || gKeyRow > 3) { // off the keyboard: to the best match
            if (gFoundCount) gFoundRow = gFoundFree = 0;
            gKeyRow = (gKeyRow + 4) % 4;
        }
    }
    return -1;
}

static void drawSearch(void) {
    drawFrame(gFoundRow >= 0 ? "{DPAD} Choose    {A} Go to game    {Y} Delete    {B} Back    {HOME} Exit"
              : gFoundCount  ? "{DPAD} Choose    {A} Type    {Y} Delete    {X} Go to first result    {B} Back    {HOME} Exit"
                             : "{DPAD} Choose    {A} Type    {Y} Delete    {B} Back    {HOME} Exit");
    fillRect(KEYS_X, FIND_Y, 10 * KEY_W - 8, 48, 30, 38, 52);
    if (gTyped[0]) drawText(gFont, WHITE, KEYS_X + 16, FIND_Y + 5, 0, 800, "%s_", gTyped);
    else drawText(gFont, DIM, KEYS_X + 16, FIND_Y + 5, 0, 0, "Search for a game");
    if (gFoundCount) drawText(gFontSmall, GREY, KEYS_X + 10 * KEY_W - 24, FIND_Y + 10, 2, 0, "%d found", gFoundCount);
    else if (gTyped[0]) drawText(gFont, GREY, SCREEN_W / 2, FOUND_Y + 80, 1, 0, "No games found");
    SDL_Rect area = {0, FOUND_Y, SCREEN_W, FOUND_ROWS * FOUND_H};
    SDL_RenderSetClipRect(gRen, &area);
    for (int i = (int) (gFoundScroll / FOUND_H); i < gFoundCount && i * FOUND_H < gFoundScroll + FOUND_ROWS * FOUND_H; i++) {
        const Game *g = &gGames[gFound[i]];
        const int y   = FOUND_Y + i * FOUND_H - (int) lroundf(gFoundScroll);
        if (i == (gFoundTap >= 0 ? gFoundTap : gFoundRow)) fillRect(KEYS_X, y, 10 * KEY_W - 8, FOUND_H - 4, 45, 70, 115);
        if (g->icon) {
            SDL_Rect d = {KEYS_X + 6, y + 3, 36, 36};
            SDL_RenderCopy(gRen, g->icon, NULL, &d);
        }
        drawText(gFontSmall, g->problem[0] ? DIM : WHITE, KEYS_X + 58, y + 6, 0, 940, "%s", g->name);
        drawText(gFontSmall, DIM, KEYS_X + 10 * KEY_W - 24, y + 6, 2, 0, "%s", g->isWua ? "WUA" : "Folder");
    }
    SDL_RenderSetClipRect(gRen, NULL);
    if (gFoundCount > FOUND_ROWS) { // where in the results this is
        const int track = FOUND_ROWS * FOUND_H - 4;
        int bar = track * FOUND_ROWS / gFoundCount;
        if (bar < 24) bar = 24;
        fillRect(SCREEN_W - 40, FOUND_Y, 6, track, 30, 38, 52);
        fillRect(SCREEN_W - 40, FOUND_Y + (int) ((track - bar) * gFoundScroll / ((gFoundCount - FOUND_ROWS) * FOUND_H)), 6, bar, 95, 110, 135);
    }
    for (int row = 0; row < 4; row++)
        for (int col = 0; col < 10; col++) {
            const char key = gKeys[row][col];
            const int wide = key == '_', on = gFoundRow < 0 && row == gKeyRow && (col == gKeyCol || (wide && gKeyCol >= 7));
            const int x = KEYS_X + col * KEY_W, y = KEYS_Y + row * KEY_H, w = (wide ? 3 : 1) * KEY_W - 8;
            if (on) fillRect(x, y, w, KEY_H - 8, 60, 105, 180);
            else fillRect(x, y, w, KEY_H - 8, 38, 47, 64);
            if (wide || key == '<') drawText(gFontSmall, WHITE, x + w / 2, y + 15, 1, 0, "%s", wide ? "Space" : "Delete");
            else drawText(gFont, WHITE, x + w / 2, y + 10, 1, 0, "%c", key);
            if (wide) break;
        }
}

// ---------------------------------------------------------------- downloading all cover art

static ArtCount gArt;
static int gArtBusy, gArtEnded; // downloading; shows the result
static ArtProgress gArtNow;

static void drawArt(void) {
    const int mid = SCREEN_W / 2, w = 800, x = (SCREEN_W - w) / 2;
    if (!gArtBusy && !gArtEnded) {
        const int covers = gArt.games - gArt.have[0] - gArt.none[0], discs = gArt.games - gArt.have[1] - gArt.none[1];
        drawFrame(covers + discs ? "{A} Download    {X} Also search again for art not found before    {B} Back    {HOME} Exit"
                                 : "{X} Search again for art not found before    {B} Back    {HOME} Exit");
        drawText(gFont, WHITE, mid, 130, 1, 0, "Download cover art");
        drawText(gFontSmall, GREY, mid, 180, 1, 0, "From GameTDB to the SD card, for all games on this drive");
        for (int i = 0; i < 2; i++) {
            const int y = 270 + i * 110;
            drawText(gFont, WHITE, x, y, 0, 0, i ? "Discs" : "Covers");
            drawText(gFont, WHITE, x + w, y, 2, 0, "%d of %d", gArt.have[i], gArt.games);
            fillRect(x, y + 46, w, 10, 45, 55, 72);
            if (gArt.games) fillRect(x, y + 46, w * gArt.have[i] / gArt.games, 10, 90, 170, 255);
            drawText(gFontSmall, GREY, x, y + 62, 0, 0, "%d to download, %d not on GameTDB", i ? discs : covers, gArt.none[i]);
        }
        drawText(gFontSmall, GREY, mid, 540, 1, 1180, covers + discs ? "This can take a while with many games. You can stop it, and go on another time."
                                                                     : "Nothing left to download.");
        return;
    }
    const ArtProgress *p = &gArtNow;
    drawFrame(gArtBusy ? "{B} Stop    {HOME} Exit" : "{B} Back    {HOME} Exit");
    if (gArtBusy) drawText(gFont, WHITE, mid, 190, 1, 0, "Downloading cover art...");
    else if (p->gaveUp) drawText(gFont, RED, mid, 190, 1, 1180, "The download stopped");
    else if (p->done < p->total) drawText(gFont, WHITE, mid, 190, 1, 0, "Stopped");
    else drawText(gFont, GREEN, mid, 190, 1, 0, p->total ? "Done" : "Nothing to download");
    if (gArtBusy) drawText(gFontSmall, GREY, mid, 245, 1, 0, "%s  -  %s", p->disc ? "Discs" : "Covers", p->id);
    else if (p->gaveUp) drawText(gFontSmall, WHITE, mid, 245, 1, 1180, "Check the internet connection, and that the SD card isn't full or locked.");
    fillRect(x, 310, w, 24, 45, 55, 72);
    if (p->total) fillRect(x, 310, (int) ((int64_t) w * p->done / p->total), 24, 90, 170, 255);
    drawText(gFont, WHITE, mid, 352, 1, 0, "%d / %d", p->done, p->total);
    drawText(gFontSmall, GREY, mid, 420, 1, 0, "%d downloaded, %d not on GameTDB", p->added, p->none);
    if (p->failed) drawText(gFontSmall, RED, mid, 456, 1, 0, "%d failed", p->failed);
}

// ---------------------------------------------------------------- forwarders

// A file from the base game's meta/ (a WUA must be open). The caller frees it. NULL if it isn't there.
static char *readMetaFile(const void *game, const char *name, size_t *size) {
    const Game *g = game;
    char path[768];
    if (g->isWua) {
        snprintf(path, sizeof path, "%s/meta/%s", g->wuaBase, name);
        return wuaReadAll(gWua, path, 4 * 1024 * 1024, size);
    }
    snprintf(path, sizeof path, USB_GAMES "/%s/meta/%s", g->folder, name);
    return readFile(path, 4 * 1024 * 1024, size);
}

// Where a game's forwarder goes, and where earlier versions put it
static void forwarderPaths(const Game *g, char *target, char *old, size_t size) {
    char name[101];
    size_t n = 0;
    const char *s = g->name;
    while (*s == '.' || *s == '_' || *s == ' ') s++; // the menu ignores such files
    for (; *s && n + 1 < sizeof name; s++) {
        unsigned char c = *s;
        name[n++] = (c < 0x20 || strchr("\\/:*?\"<>|", c)) ? '-' : c;
    }
    // Don't cut a UTF-8 character in half
    if (*s) while (n > 0 && ((unsigned char) *s & 0xC0) == 0x80) { n--; s--; }
    name[n] = 0;
    // Marked for WUAs, so one doesn't replace the forwarder of the same game's folder copy
    snprintf(target, size, SD_ROOT "wiiu/apps/WiiUUSBLoader/%s - %s%s.wuhb", name, g->id, g->isWua ? " (WUA)" : "");
    snprintf(old, size, SD_ROOT "wiiu/apps/%s - %s.wuhb", name, g->id);
}

static int hasForwarder(const Game *g) {
    char target[512], old[512];
    struct stat st;
    forwarderPaths(g, target, old, sizeof target);
    return !stat(target, &st) || (!g->isWua && !stat(old, &st));
}

static int removeForwarder(const Game *g) {
    char target[512], old[512];
    forwarderPaths(g, target, old, sizeof target);
    remove(target);
    if (!g->isWua) remove(old);
    if (hasForwarder(g)) return fail("Couldn't remove the shortcut", "Check the SD card isn't locked.");
    fail("Removed from the Wii U Menu", "%s itself and its saves were left alone.", g->name);
    gNotice = 1;
    return 0;
}

static int makeForwarder(const Game *g) {
    if (g->problem[0]) return fail(g->isWua ? "This WUA can't be started" : "This game folder is incomplete", "%s", g->problem);
    if (!forwarderCanStart())
        return fail("A shortcut couldn't start the loader", "Put WiiUUSBLoader.wuhb in sd:/wiiu/apps, or install 5usbldr.ipx.");

    char target[512], old[512], err[128], author[128] = "WiiU USB Loader";
    forwarderPaths(g, target, old, sizeof target);
    if (g->isWua) {
        gWuaDirectReads = 0; // only a few small files, as in the scan
        int opened      = openArchive(g->folder, err, sizeof err);
        gWuaDirectReads = 1;
        if (opened != 0) return fail("Can't read the WUA", "%s: %s", g->folder, err);
    }
    char *xml = readMetaFile(g, "meta.xml", NULL);
    if (xml) {
        char v[128];
        if (xmlValue(xml, "publisher_en", v, sizeof v)) snprintf(author, sizeof author, "%s", v);
        free(xml);
    }
    mkdirs(SD_ROOT "wiiu/apps/WiiUUSBLoader");
    int made = forwarderCreate(target, g->folder, g->name, author, readMetaFile, g);
    closeArchive();
    if (made != 0)
        return fail("Couldn't write the forwarder", "Check the SD card isn't full or locked.");
    if (!g->isWua) remove(old);
    fail("Added to the Wii U Menu", "Close the loader to see %s.", g->name);
    gNotice = 1;
    return 0;
}

// The game folder or WUA name a forwarder asked for, or empty
static char gWanted[256];

static void readLaunchArg(SYSDeserializeArg *arg, void *args) {
    if (!_SYSDeserializeStandardArg(arg, (SYSStandardArgs *) args) && !strcmp(arg->argName, "sys:pack"))
        SYSDeserializeSysArgsFromBlock(arg->data, arg->size, readLaunchArg, args);
}

// The argument is the app's path, a zero, then "usbgame:<folder>"
static void readWantedGame(void) {
    SYSStandardArgs args;
    memset(&args, 0, sizeof args);
    SYSDeserializeSysArgs(readLaunchArg, &args);
    const char *data = (const char *) args.anchorData;
    size_t size      = args.anchorSize;
    if (!data || size > 0x1000) return;
    size_t start = strnlen(data, size) + 1;
    if (start + 8 >= size || strncmp(data + start, "usbgame:", 8)) return;
    start += 8;
    snprintf(gWanted, sizeof gWanted, "%.*s", (int) (size - start), data + start);
}

// ---------------------------------------------------------------- main

enum { SCREEN_LIST, SCREEN_ERROR, SCREEN_LAUNCHING, SCREEN_MENU, SCREEN_DRIVES, SCREEN_ART, SCREEN_SEARCH };

int main(int argc, char **argv) {
    (void) argc;
    (void) argv;
    WHBLogUdpInit();
    SDL_Init(SDL_INIT_VIDEO);
    SDL_Window *win = SDL_CreateWindow("WiiU USB Loader", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, SCREEN_W, SCREEN_H, 0);
    gRen            = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    SDL_SetRenderDrawBlendMode(gRen, SDL_BLENDMODE_BLEND);
    TTF_Init();
    void *fontData   = NULL;
    uint32_t fontSize = 0;
    OSGetSharedData(OS_SHAREDDATATYPE_FONT_STANDARD, 0, &fontData, &fontSize);
    gFontBig   = TTF_OpenFontRW(SDL_RWFromConstMem(fontData, fontSize), 1, 44);
    gFont      = TTF_OpenFontRW(SDL_RWFromConstMem(fontData, fontSize), 1, 32);
    gFontSmall = TTF_OpenFontRW(SDL_RWFromConstMem(fontData, fontSize), 1, 24);
    VPADInit();
    KPADInit();
    WPADEnableURCC(1);

    // Startup: plugin check, Mocha, USB mount, game scan. Show something while the drive is read.
    drawFrame(NULL);
    drawText(gFont, GREY, SCREEN_W / 2, SCREEN_H / 2 - 20, 1, 0, "Reading the USB drive...");
    SDL_RenderPresent(gRen);
    AXInit(); // nothing is played: the system's loading music goes on until the app takes over the sound

    int screen = SCREEN_LIST;
    checkPlugin();
    MochaUtilsStatus mres = Mocha_InitLibrary();
    gMochaOk              = mres == MOCHA_RESULT_SUCCESS;
    loadSettings();
    int noDrive = 0; // the drive can't be used: only the drive screen helps
    if (!gMochaOk) {
        fail("Mocha isn't running", "WiiU USB Loader needs Aroma (%s).", Mocha_GetStatusStr(mres));
        screen = SCREEN_ERROR;
    } else if (openDrive(1, 0) != 0) {
        noDrive = 1;
        screen  = SCREEN_ERROR;
    }
    int sel = 0;
    const int rowH = ROW_H, listY = LIST_Y, rows = ROWS;
    int carousel = gCoverView;
    setUpCovers();
    Uint32 loadStart = SDL_GetTicks();
    int coversReady = 0;
    int shortcut = 0, shortcutSel = -1; // whether game number shortcutSel is on the Wii U Menu
    carouselSetFont(gFontBig);
    int menuRow = 0, driveRow = 0, driveTop = 0;
    // Started from a forwarder: go straight to its game
    readWantedGame();
    if (screen == SCREEN_LIST && gWanted[0]) {
        int i = 0;
        while (i < gGameCount && strcmp(gGames[i].folder, gWanted)) i++;
        if (i < gGameCount) {
            sel    = i;
            carouselStop();
            screen = launchGame(&gGames[i]) == 0 ? SCREEN_LAUNCHING : SCREEN_ERROR;
        } else {
            fail("Game not found", "%s isn't on this USB drive. Press + to choose another drive.", gWanted);
            screen = SCREEN_ERROR;
        }
    }

    int running = 1;
    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) running = 0;
        }
        if (!running) break;
        pollInput();

        if (screen == SCREEN_LIST && carouselPlaying()) { // the case is opening: no other input until it's done
            if (gPressed & BTN_B) carouselSkip();
            drawFrame(NULL);
            coverFollow(sel);
            carouselDraw(gRen, sel, gCover);
            SDL_RenderPresent(gRen);
            if (carouselDone()) {
                carouselReset();
                carouselStop();
                screen = launchGame(&gGames[sel]) == 0 ? SCREEN_LAUNCHING : SCREEN_ERROR;
            }
            continue;
        }
        if ((screen == SCREEN_LIST || screen == SCREEN_ERROR) && (gPressed & BTN_PLUS) && gMochaOk) {
            carouselStop();
            menuRow = 0;
            screen  = SCREEN_MENU;
            continue;
        }
        if (screen == SCREEN_LIST && (gPressed & BTN_X) && gGameCount && !gTouching) {
            searchOpen();
            screen = SCREEN_SEARCH;
        } else if (screen == SCREEN_SEARCH) {
            const int chosen = searchInput();
            if (chosen != -1) screen = SCREEN_LIST;
            if (chosen >= 0) { // go there at once, in either view
                sel         = chosen;
                gCover      = chosen;
                gCoverGlide = 0;
                gScroll     = (chosen - ROWS / 2) * ROW_H;
                const float last = gGameCount > ROWS ? (gGameCount - ROWS) * ROW_H : 0;
                if (gScroll > last) gScroll = last;
                if (gScroll < 0) gScroll = 0;
                gScrollSpeed = 0;
                gScrollFree  = 0;
                coversReady  = 0;
                loadStart    = SDL_GetTicks();
            }
            if (screen == SCREEN_LIST) continue;
        }
        if (screen == SCREEN_SEARCH) {
            drawSearch();
            SDL_RenderPresent(gRen);
            continue;
        }
        if (screen == SCREEN_ART) {
            if (gArtBusy) {
                carouselDownloadState(&gArtNow);
                if (gArtNow.ended || (gPressed & BTN_B)) {
                    if (!gArtNow.ended) { // the downloads under way are broken off, which can take a moment
                        drawFrame(NULL);
                        drawText(gFont, GREY, SCREEN_W / 2, SCREEN_H / 2 - 20, 1, 0, "Stopping...");
                        SDL_RenderPresent(gRen);
                    }
                    carouselDownloadEnd();
                    gArtBusy  = 0;
                    gArtEnded = 1;
                }
            } else if (gPressed & BTN_B) {
                screen      = SCREEN_MENU;
                coversReady = 0;
                continue;
            } else if (!gArtEnded && (gPressed & (BTN_A | BTN_X))) {
                gArtBusy = 1;
                carouselDownload((gPressed & BTN_X) != 0);
                carouselDownloadState(&gArtNow);
            }
            drawArt();
            SDL_RenderPresent(gRen);
            continue;
        }
        if (screen == SCREEN_MENU || screen == SCREEN_DRIVES) {
            const int menu = screen == SCREEN_MENU;
            const int n    = menu ? MENU_ROWS : gDriveCount + 1, first = menu ? 0 : driveTop;
            int *row       = menu ? &menuRow : &driveRow;
            static int wasTouching;
            if (gTouching && !wasTouching && gTouchY >= DRIVE_Y && gTouchY < DRIVE_Y + DRIVE_ROWS * DRIVE_H) { // tap: select, again: use
                int i = first + (gTouchY - DRIVE_Y) / DRIVE_H;
                if (i == *row) gPressed |= BTN_A;
                else if (i < n) *row = i;
            }
            wasTouching = gTouching;
            if (gPressed & BTN_UP) *row = (*row + n - 1) % n;
            if (gPressed & BTN_DOWN) *row = (*row + 1) % n;
            if (driveTop > driveRow) driveTop = driveRow;
            if (driveTop < driveRow - DRIVE_ROWS + 1) driveTop = driveRow - DRIVE_ROWS + 1;
            const int ok = (gPressed & BTN_A) != 0;
            if (menu && ok && menuRow == MENU_DRIVE) {
                driveRow = gDriveChoice[0] && gDrive >= 0 ? gDrive + 1 : 0;
                screen   = SCREEN_DRIVES;
                continue;
            }
            if (menu && ok && menuRow == MENU_ART && gGameCount) {
                carouselCountArt(&gArt);
                gArtBusy = gArtEnded = 0;
                screen   = SCREEN_ART;
                continue;
            }
            const int fresh  = menu && ok && menuRow == MENU_REREAD;
            const int search = fresh || (menu ? ok && menuRow == MENU_SEARCH : (gPressed & BTN_Y) != 0);
            const int use    = !menu && !search && ok && (!driveRow || usbUsable(&gDrives[driveRow - 1]));
            if (search || use) {
                drawFrame(NULL);
                drawText(gFont, GREY, SCREEN_W / 2, SCREEN_H / 2 - 20, 1, 0, fresh ? "Reading all games again..." : search ? "Searching for USB drives..." : "Reading the USB drive...");
                SDL_RenderPresent(gRen);
                if (use && gUsbMounted && gDrives[gDrive].fs == USB_FS_FAT) rmTree(USB_CACHE); // a WUA's unpacked code: the next launch only empties the new drive's
                if (use) saveDriveChoice(driveRow ? &gDrives[driveRow - 1] : NULL);
                noDrive = openDrive(search, fresh) != 0;
                setUpCovers();
                sel         = 0;
                gScroll     = gScrollSpeed = 0;
                gScrollFree = 0;
                gCover      = 0;
                gCoverGlide = 0;
                shortcutSel = -1;
                coversReady = 0;
                if (driveRow > gDriveCount) driveRow = 0;
                driveTop = 0;
                if (use || fresh) screen = noDrive ? SCREEN_ERROR : SCREEN_LIST; // after a search, stay: what was found is shown
                loadStart = SDL_GetTicks();
                continue;
            }
            if (gPressed & (menu ? BTN_B | BTN_PLUS : BTN_B)) {
                screen    = !menu ? SCREEN_MENU : noDrive ? SCREEN_ERROR : SCREEN_LIST;
                loadStart = SDL_GetTicks();
                continue;
            }
            if (menu) drawMenu(menuRow);
            else drawDrives(driveRow, driveTop);
            SDL_RenderPresent(gRen);
            continue;
        }
        if (screen == SCREEN_LIST && carousel && gGameCount && !coversReady) {
            // hold the first frame until the covers round the selection are ready, so they don't pop in
            carouselPrepare(gRen, sel);
            if (carouselReadyAround(sel, 3) || SDL_GetTicks() - loadStart > 3000) coversReady = 1;
            else {
                drawFrame(NULL);
                drawText(gFont, GREY, SCREEN_W / 2, SCREEN_H / 2 - 20, 1, 0, "Loading covers...");
                SDL_RenderPresent(gRen);
                continue;
            }
        }
        if (screen == SCREEN_LIST) {
            if (gGameCount) {
                const uint32_t uses = BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT | BTN_A | BTN_Y;
                if (!carousel && (gPressed & uses) && listCatchUp(&sel)) gPressed &= ~uses;
                if (!carousel && (gPressed & BTN_UP)) sel = (sel + gGameCount - 1) % gGameCount;
                if (!carousel && (gPressed & BTN_DOWN)) sel = (sel + 1) % gGameCount;
                int step = carousel ? 1 : rows;
                if (gPressed & BTN_LEFT) sel = sel - step < 0 ? 0 : sel - step;
                if (gPressed & BTN_RIGHT) sel = sel + step >= gGameCount ? gGameCount - 1 : sel + step;
            }

            if (gPressed & BTN_MINUS) {
                carousel = !carousel;
                saveView(carousel);
                gScrollFree = 0;
            }
            if (gGameCount) {
                if (carousel && !coverRun(&sel)) carouselTouch(&sel);
                if (!carousel) listTouch(&sel);
                listFollow(sel);
            }
            if ((gPressed & BTN_A) && gGameCount) {
                if (carousel && !gGames[sel].problem[0]) { carouselPlay(sel); continue; }
                carouselStop();
                if (launchGame(&gGames[sel]) == 0) screen = SCREEN_LAUNCHING;
                else screen = SCREEN_ERROR;
                continue;
            }

            // Y adds the selected game's shortcut, or removes the one it has. Looked up when the selection changes.
            // Not while covers are moving: it reads the SD card, which would make them stutter.
            if (gGameCount && shortcutSel != sel && (!carousel || fabsf(sel - gCover) < 0.01f || (gPressed & BTN_Y))) {
                shortcut    = hasForwarder(&gGames[sel]);
                shortcutSel = sel;
            }
            if ((gPressed & BTN_Y) && gGameCount) {
                if (shortcut) removeForwarder(&gGames[sel]);
                else makeForwarder(&gGames[sel]);
                shortcutSel = -1;
                screen = SCREEN_ERROR; // shows either the error or the success notice
                continue;
            }

            if (carousel && gGameCount) {
                drawFrame(shortcut ? "{LR} Choose    {A} Start    {Y} Remove shortcut    {-} List    {X} Search    {+} Settings    {HOME} Exit"
                                   : "{LR} Choose    {A} Start    {Y} Add to Wii U Menu    {-} List    {X} Search    {+} Settings    {HOME} Exit");
                carouselDraw(gRen, sel, gCover);
                const Game *g = &gGames[sel];
                drawText(gFont, g->problem[0] ? DIM : WHITE, SCREEN_W / 2, COVER_TITLE_Y, 1, 1180, "%s", g->name);
                if (!g->problem[0]) drawText(gFontSmall, DIM, SCREEN_W / 2, COVER_TITLE_Y + 40, 1, 1180, "%s  -  ID: %s", g->isWua ? "WUA" : "Folder", g->id6);
                if (g->problem[0]) drawText(gFontSmall, RED, SCREEN_W / 2, COVER_TITLE_Y + 40, 1, 1180, "%s", g->problem);
                SDL_RenderPresent(gRen);
                continue;
            }

            drawFrame(shortcut ? "{DPAD} Choose    {A} Start    {Y} Remove shortcut    {-} Covers    {X} Search    {+} Settings    {HOME} Exit"
                               : "{DPAD} Choose    {A} Start    {Y} Add to Wii U Menu    {-} Covers    {X} Search    {+} Settings    {HOME} Exit");
            if (!gGameCount) {
                drawText(gFont, WHITE, SCREEN_W / 2, 260, 1, 0, "No games found");
                drawText(gFontSmall, GREY, SCREEN_W / 2, 320, 1, 0, "Put each game in usb:/wiiu/games/<Name [ID]>/");
                drawText(gFontSmall, GREY, SCREEN_W / 2, 356, 1, 0, "(code, content and meta), or a .wua file in usb:/wiiu/games/.");
            }
            SDL_Rect area = {0, LIST_Y - 8, SCREEN_W, ROWS * ROW_H + 8}; // rows slide under the bars at the top and bottom
            SDL_RenderSetClipRect(gRen, &area);
            for (int i = (int) (gScroll / ROW_H); i < gGameCount && i * ROW_H < gScroll + ROWS * ROW_H; i++) {
                const Game *g = &gGames[i];
                int y         = listY + i * rowH - (int) lroundf(gScroll);
                if (i == sel) fillRect(30, y, SCREEN_W - 60, rowH - 8, 45, 70, 115);
                if (g->icon) {
                    SDL_Rect r = {44, y + 4, 96, 96};
                    SDL_RenderCopy(gRen, g->icon, NULL, &r);
                } else {
                    fillRect(44, y + 4, 96, 96, 55, 62, 78);
                }
                drawText(gFont, g->problem[0] ? DIM : WHITE, 164, y + 14, 0, SCREEN_W - 260, "%s", g->name);
                if (g->problem[0]) drawText(gFontSmall, RED, 164, y + 60, 0, 0, "%s  -  %s", g->id, g->problem);
                else drawText(gFontSmall, GREY, 164, y + 60, 0, 0, "%s%s%s%s%s", g->isWua ? "WUA  -  " : "", g->id, g->hasUpdate ? "  -  update v" : "",
                              g->hasUpdate ? g->updVer : "", g->hasDlc ? "  -  DLC" : "");
            }
            SDL_RenderSetClipRect(gRen, NULL);
            if (gGameCount > rows) {
                drawText(gFontSmall, GREY, SCREEN_W - 40, 100, 2, 0, "%d / %d", sel + 1, gGameCount);
                int track = ROWS * ROW_H - 8, bar = track * ROWS / gGameCount; // where in the list this is
                if (bar < 30) bar = 30;
                fillRect(SCREEN_W - 18, LIST_Y, 6, track, 30, 38, 52);
                fillRect(SCREEN_W - 18, LIST_Y + (int) ((track - bar) * gScroll / ((gGameCount - ROWS) * ROW_H)), 6, bar, 95, 110, 135);
            }
        } else if (screen == SCREEN_ERROR) {
            const int stay = noDrive || !gMochaOk; // nothing to go back to
            if (!stay && (gPressed & (BTN_B | BTN_A))) { screen = SCREEN_LIST; continue; }
            drawFrame(!gMochaOk ? "{HOME} Exit" : noDrive ? "{+} Settings    {HOME} Exit" : "{B} Back    {HOME} Exit");
            drawText(gFont, gNotice ? GREEN : RED, SCREEN_W / 2, 270, 1, 1180, "%s", gError[0]);
            drawText(gFontSmall, WHITE, SCREEN_W / 2, 340, 1, 1180, "%s", gError[1]);
        } else { // SCREEN_LAUNCHING: wait for the system to close this app
            drawFrame(NULL);
            drawText(gFont, WHITE, SCREEN_W / 2, SCREEN_H / 2 - 20, 1, 0, "Starting game...");
        }
        SDL_RenderPresent(gRen);
    }

    carouselStop();
    unmountUsb();
    AXQuit();
    if (gMochaOk) Mocha_DeInitLibrary();
    for (int i = 0; i < gGameCount; i++)
        if (gGames[i].icon) SDL_DestroyTexture(gGames[i].icon);
    free(gGames);
    free(gFound);
    clearTextCache();
    KPADShutdown();
    VPADShutdown();
    TTF_CloseFont(gFontSmall);
    TTF_CloseFont(gFont);
    TTF_CloseFont(gFontBig);
    TTF_Quit();
    SDL_DestroyRenderer(gRen);
    SDL_DestroyWindow(win);
    SDL_Quit();
    WHBLogUdpDeinit();
    return 0;
}
