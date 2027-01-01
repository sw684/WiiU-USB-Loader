#include "carousel.h"
#include "default_disc_png.h" // data/default_disc.png, built into the app
#include <SDL2/SDL_image.h>
#include <curl/curl.h>
#include <whb/log.h>
#include <coreinit/thread.h>
#include <dirent.h>
#include <fcntl.h>
#include <setjmp.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <jpeglib.h> // after stdio.h

// The art, as downloaded or added by hand: covers/AKBE01.jpg, discs/AKBE01.png. Nothing else is kept.
#define ART    "fs:/vol/external01/wiiu/usbloader/art"
#define COVERS ART "/covers"
#define DISCS  ART "/discs"
#define NEAR 4    // cases drawn either side of the selection
#define KEEP 8     // covers held in memory either side of the selection (about 17 in all)
// Where the cases are on screen: between the bar at the top (80) and the game's title (COVER_TITLE_Y), also while they sway
#define CENTER_Y 331
#define FOCAL    850.0f
#define SPREAD   (1000.0f / FOCAL) // keeps the cases as far apart as with a focal length of 1000
#define LOADERS 3   // threads that load art from the SD card, and never wait for the internet: one for each core
#define WORKERS 4   // downloads at once: GameTDB limits the speed of each, not of all together
#define WORKERS_ALL 6 // the same while downloading everything: nothing else is going on then
#define THREADS (LOADERS + WORKERS)
#define PREFETCH 75 // covers saved to the SD card ahead of time, so scrolling stays smooth; not held in memory

typedef struct {
    char id[8];
    SDL_Texture *icon, *cover;
    Uint32 coverAt;     // when the cover appeared on screen, for the fade-in (0: no fade)
    SDL_Surface *ready; // decoded by the download thread, waiting to become a texture
    int front;          // the art is the front cover only
    SDL_atomic_t state; // 0 waiting, 1 decoded, 2 no art, 3 loaded
    int errors;         // failed attempts, used by the download thread only
    SDL_Texture *disc;  // the disc art, kept only for games near the selection
    SDL_Surface *dready;
    SDL_atomic_t dstate; // 0 waiting, 1 decoded, 2 no art, 3 loaded
    int derrors;
    int claimed, dclaimed; // a download thread is working on the cover / the disc (under gLock)
    int card, dcard; // its cover / disc is on the SD card, or known not to exist: 0 not looked up yet, 1 yes, 2 no (under gLock)
    int prefetched; // its cover has been fetched ahead of time, to the SD card only
} Case;

static Case *gCase;
static int gCount;
static SDL_atomic_t gSel, gQuit, gMoving; // gMoving: covers are scrolling past
static SDL_atomic_t gDir, gStepMs, gLoadMs; // scrolling: which way (-1, 1), time per game; and how long a cover takes to load
static SDL_atomic_t gLoaded, gDropped, gReadMs, gReadKb, gDecodeMs; // for the log
static SDL_Thread *gThread[THREADS];
static SDL_mutex *gLock;   // which thread works on what
static SDL_mutex *gListLock; // the lists of files in covers/ and discs/
static SDL_mutex *gDecode; // one image at a time in SDL_image: it decodes at full size, which can take tens of MB

static void start(void);
void carouselInit(int count) {
    gCase  = calloc(count ? count : 1, sizeof(Case));
    gCount = gCase ? count : 0;
    if (gLock) return; // the rest once only
    curl_global_init(CURL_GLOBAL_DEFAULT);
    gLock   = SDL_CreateMutex();
    gDecode = SDL_CreateMutex();
    gListLock = SDL_CreateMutex();
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1"); // smooth scaling for textures made from now on
}

void carouselSetGame(int i, const char *id6, SDL_Texture *icon) {
    if (i >= gCount) return;
    snprintf(gCase[i].id, sizeof gCase[i].id, "%s", id6);
    gCase[i].icon = icon;
    if (icon) SDL_SetTextureBlendMode(icon, SDL_BLENDMODE_BLEND);
    if (i == gCount - 1) start();
}

static int quitting(void *p, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    return SDL_AtomicGet(&gQuit);
}

// ---- files and downloads are held whole in memory: many small reads or writes are very slow on the SD card

typedef struct { unsigned char *data; size_t size, cap; } Buf;

static size_t bufWrite(char *data, size_t size, size_t count, void *user) {
    Buf *b   = user;
    size_t n = size * count;
    if (b->size + n > b->cap) {
        size_t cap       = (b->size + n) * 2;
        unsigned char *d = realloc(b->data, cap);
        if (!d) return 0;
        b->data = d;
        b->cap  = cap;
    }
    memcpy(b->data + b->size, data, n);
    b->size += n;
    return n;
}

static int readAll(const char *path, Buf *b) {
    memset(b, 0, sizeof *b);
    int fd = open(path, O_RDONLY); // open/read, not fopen/fread, which would split it up
    if (fd < 0) return 0;
    struct stat st;
    if (!fstat(fd, &st) && st.st_size > 0) b->data = memalign(64, st.st_size);
    while (b->data && b->size < (size_t) st.st_size) {
        ssize_t n = read(fd, b->data + b->size, st.st_size - b->size);
        if (n <= 0) { free(b->data); b->data = NULL; }
        else b->size += n;
    }
    close(fd);
    return b->data != NULL;
}

// Writes under another name first, so a file cut short is never taken for a whole one
static int writeAll(const char *path, const void *data, size_t size) {
    char tmp[256];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return 0;
    size_t done = 0;
    for (ssize_t n; done < size && (n = write(fd, (const char *) data + done, size - done)) > 0;) done += n;
    int ok = !close(fd) && done == size;
    if (ok) remove(path);
    if (ok && !rename(tmp, path)) return 1;
    remove(tmp);
    return 0;
}

// The console's default receive window is small, which limits a connection to a distant server to about 40 KB/s
static int bigWindow(void *user, curl_socket_t fd, curlsocktype purpose) {
    int on = 1, size = 128 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_WINSCALE, &on, sizeof on);
    setsockopt(fd, SOL_SOCKET, SO_TCPSACK, &on, sizeof on);
    if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size)) WHBLogPrintf("[covers] couldn't enlarge the receive window");
    return CURL_SOCKOPT_OK; // only slower without it
}

// Each download thread keeps one connection open, which halves the time to find out that a file doesn't exist. So no
// CURLOPT_FAILONERROR: with that, curl closes the connection after every "not found".
static CURL *openConnection(void) {
    CURL *c = curl_easy_init();
    if (!c) return NULL;
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, bufWrite);
    curl_easy_setopt(c, CURLOPT_SOCKOPTFUNCTION, bigWindow);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "WiiU-USB-Loader");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 90L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, quitting);
    return c;
}

// Returns 0 on success (the caller frees b->data), 1 if the server has no such file, -1 on any other failure
static int fetch(CURL *c, const char *url, Buf *b) {
    memset(b, 0, sizeof *b);
    if (!c) return -1;
    curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, b);
    CURLcode res = curl_easy_perform(c);
    long code    = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    if (res == CURLE_OK && code == 200 && b->size) return 0;
    free(b->data);
    b->data = NULL;
    return res == CURLE_OK && code == 404 ? 1 : -1;
}

// The same answers as fetch, without the file itself
static int ask(CURL *c, const char *url) {
    Buf b = {0};
    if (!c) return -1;
    curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    CURLcode res = curl_easy_perform(c);
    long code    = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    free(b.data);
    return res != CURLE_OK ? -1 : code == 200 ? 0 : code == 404 ? 1 : -1;
}

static void ready(Case *g, SDL_Surface *img) {
    g->ready = img;
    g->front = img->w < img->h; // a full wrap is wider than it is tall
    SDL_AtomicSet(&g->state, 1);
}

typedef struct { struct jpeg_error_mgr mgr; jmp_buf jump; } JpegError;
static void jpegFail(j_common_ptr j) { longjmp(((JpegError *) j->err)->jump, 1); }
static void jpegQuiet(j_common_ptr j) { (void) j; }

// Decodes a JPG straight to about the size wanted, which is much quicker than decoding it whole and shrinking it.
// NULL if it isn't a JPG, or one this can't read.
static SDL_Surface *decodeJpg(const Buf *b, int tallW, int wideW) {
    struct jpeg_decompress_struct j;
    JpegError err;
    SDL_Surface *volatile img = NULL;
    if (b->size < 4 || b->data[0] != 0xFF || b->data[1] != 0xD8) return NULL;
    j.err                  = jpeg_std_error(&err.mgr);
    err.mgr.error_exit     = jpegFail;
    err.mgr.output_message = jpegQuiet;
    jpeg_create_decompress(&j);
    if (setjmp(err.jump)) {
        jpeg_destroy_decompress(&j);
        SDL_FreeSurface(img);
        return NULL;
    }
    jpeg_mem_src(&j, b->data, b->size);
    jpeg_read_header(&j, TRUE);
    int want          = j.image_width < j.image_height ? tallW : wideW;
    j.out_color_space = JCS_EXT_RGBA; // what textures use, so the drawing thread needn't convert it
    j.scale_denom     = 8;
    j.scale_num       = (8 * want + (int) j.image_width * 9 / 10) / (int) j.image_width; // eighths, rounded up unless just over
    if (j.scale_num < 1) j.scale_num = 1;
    if (j.scale_num > 8) j.scale_num = 8;
    jpeg_start_decompress(&j);
    img = SDL_CreateRGBSurfaceWithFormat(0, j.output_width, j.output_height, 32, SDL_PIXELFORMAT_RGBA32);
    if (!img) longjmp(err.jump, 1);
    while (j.output_scanline < j.output_height) {
        JSAMPROW row = (JSAMPROW) img->pixels + j.output_scanline * img->pitch;
        jpeg_read_scanlines(&j, &row, 1);
    }
    jpeg_finish_decompress(&j);
    jpeg_destroy_decompress(&j);
    return img;
}

// IMG_LoadPNG_RW and not IMG_Load_RW, which would build SDL2_image's other formats into the app
static SDL_Surface *loadPng(const void *data, size_t size) {
    SDL_RWops *in = SDL_RWFromConstMem(data, (int) size);
    if (!in) return NULL;
    SDL_Surface *img = IMG_LoadPNG_RW(in);
    SDL_RWclose(in);
    return img;
}

static SDL_Surface *shrink(const Buf *b, int tallW, int wideW, Uint32 format) {
    SDL_LockMutex(gDecode);
    SDL_Surface *img = loadPng(b->data, b->size), *out = NULL;
    SDL_Surface *src = img ? SDL_ConvertSurfaceFormat(img, SDL_PIXELFORMAT_RGBA32, 0) : NULL;
    SDL_FreeSurface(img);
    int maxW = src && src->w < src->h ? tallW : wideW;
    if (src && src->w > maxW) {
        SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, maxW, src->h * maxW / src->w, 32, SDL_PIXELFORMAT_RGBA32);
        if (s && !SDL_SoftStretchLinear(src, NULL, s, NULL)) { SDL_FreeSurface(src); src = s; }
        else SDL_FreeSurface(s);
    }
    if (src) out = SDL_ConvertSurfaceFormat(src, format, 0);
    SDL_FreeSurface(src);
    SDL_UnlockMutex(gDecode);
    return out;
}

// Makes a cover ready to draw. Frees b->data.
static int decode(Case *g, Buf *b) {
    SDL_Surface *img = decodeJpg(b, 512, 1024);
    if (!img) img = shrink(b, 512, 1024, SDL_PIXELFORMAT_RGBA32);
    free(b->data);
    b->data = NULL;
    if (img) ready(g, img);
    return img != NULL;
}

typedef struct { char (*name)[24]; int count, room; } Names;

static int byName(const void *a, const void *b) { return strcasecmp(a, b); }

// The files in one of the art folders. Asking the SD card for each game's files one by one would take much longer.
static Names listFolder(const char *path) {
    Names l = {0};
    DIR *d  = opendir(path);
    if (!d) return l;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strlen(e->d_name) >= sizeof *l.name) continue; // not one of ours
        if (l.count == l.room) {
            void *more = realloc(l.name, (l.room + 512) * sizeof *l.name);
            if (!more) break;
            l.name = more;
            l.room += 512;
        }
        strcpy(l.name[l.count++], e->d_name);
    }
    closedir(d);
    if (l.count) qsort(l.name, l.count, sizeof *l.name, byName);
    return l;
}

static int listed(const Names *l, const char *id, const char *ending) {
    char key[24];
    snprintf(key, sizeof key, "%s.%s", id, ending);
    return l->count && bsearch(key, l->name, l->count, sizeof *l->name, byName) != NULL;
}

// What's in covers/ (0) and discs/ (1), read once each time the threads start. Every name the SD card is asked for costs a
// search through the whole folder, and a cover can have eight names: far too slow for scrolling through hundreds of games.
static Names gList[2];
static int gListRead[2];

static int onCard(int disc, const char *id, const char *ending) {
    SDL_LockMutex(gListLock);
    if (!gListRead[disc]) {
        const Uint32 t0 = SDL_GetTicks();
        gList[disc]     = listFolder(disc ? DISCS : COVERS);
        gListRead[disc] = 1;
        WHBLogPrintf("[covers] %s: %d files listed in %u ms", disc ? "discs" : "covers", gList[disc].count, (unsigned) (SDL_GetTicks() - t0));
    }
    const int found = listed(&gList[disc], id, ending);
    SDL_UnlockMutex(gListLock);
    return found;
}

static void nowOnCard(int disc, const char *id, const char *ending) {
    if (onCard(disc, id, ending)) return;
    SDL_LockMutex(gListLock);
    Names *l = &gList[disc];
    if (l->count == l->room) {
        void *more = realloc(l->name, (l->room + 512) * sizeof *l->name);
        if (more) { l->name = more; l->room += 512; }
    }
    if (l->count < l->room) {
        char key[24];
        snprintf(key, sizeof key, "%s.%s", id, ending);
        int i = l->count++;
        for (; i > 0 && strcasecmp(l->name[i - 1], key) > 0; i--) memcpy(l->name[i], l->name[i - 1], sizeof *l->name);
        strcpy(l->name[i], key);
    }
    SDL_UnlockMutex(gListLock);
}

static void forgetLists(void) { // only while no thread runs. Files added meanwhile, over FTP for example, are found next time
    for (int i = 0; i < 2; i++) {
        free(gList[i].name);
        memset(&gList[i], 0, sizeof gList[i]);
        gListRead[i] = 0;
    }
}

// Finds a game's art under any of its names: the path, or 0. sure: ask the SD card itself, for before something is downloaded
static int findArt(int disc, const char *const *ids, int count, char *out, size_t size, int sure) {
    struct stat st;
    for (int n = 0; n < count; n++)
        for (int png = 0; png < 2; png++) {
            snprintf(out, size, "%s/%s.%s", disc ? DISCS : COVERS, ids[n], png ? "png" : "jpg");
            if (sure ? !stat(out, &st) : onCard(disc, ids[n], png ? "png" : "jpg")) return 1;
        }
    return 0;
}

// Notes that GameTDB has no art for a game, so it isn't searched for again
static void markNone(const char *path, int disc, const char *id) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    close(fd);
    nowOnCard(disc, id, "none");
}

// Where GameTDB can have the art of this ID, most likely first; ends with NULL. American and Japanese games are only listed
// under their own region, European ones under the languages they came out in.
static const char *const *regions(const char *id) {
    static const char *const us[] = {"US", "EN", NULL}, *const ja[] = {"JA", "US", NULL};
    static const char *const de[] = {"DE", "EN", "FR", "ES", "IT", "AU", NULL}, *const fr[] = {"FR", "EN", "DE", "ES", "IT", "AU", NULL};
    static const char *const es[] = {"ES", "EN", "FR", "DE", "IT", "AU", NULL}, *const it[] = {"IT", "EN", "FR", "DE", "ES", "AU", NULL};
    static const char *const en[] = {"EN", "FR", "DE", "ES", "IT", "AU", "US", NULL};
    switch (strlen(id) > 3 ? id[3] : 0) {
        case 'E': return us;
        case 'J': return ja;
        case 'D': return de;
        case 'F': return fr;
        case 'S': return es;
        case 'I': return it;
    }
    return en;
}

// The covers have been scrolled past this game while its own was being loaded
static int passed(const Case *g) {
    const int off = (int) (g - gCase) - SDL_AtomicGet(&gSel);
    return abs(off) > KEEP || (SDL_AtomicGet(&gMoving) && off * SDL_AtomicGet(&gDir) < -NEAR);
}

// What became of a game's art. ART_NONE: GameTDB has none. ART_FAILED: it couldn't be fetched, read or saved
enum { ART_HAD, ART_NEW, ART_NONE, ART_FAILED };

// Loads a game's cover from the SD card, downloading it first if needed. keep 0: only make sure it's on the card.
// again: search for it even if it wasn't found before.
static int getCover(Case *g, CURL *c, int keep, int again) {
    char path[200], url[200], alt[8], four[8], alt4[8], none[200];
    if (!g->id[0]) { SDL_AtomicSet(&g->state, 2); return ART_NONE; }
    snprintf(four, sizeof four, "%.4s", g->id);
    // The same game's ID in the other main region, in case only that one has art
    snprintf(alt, sizeof alt, "%s", g->id);
    alt[3] = alt[3] == 'E' ? 'P' : 'E';
    snprintf(alt4, sizeof alt4, "%.4s", alt);
    // eShop games are listed under 4 characters
    const char *ids[] = {g->id, four, alt, alt4};
    snprintf(none, sizeof none, COVERS "/%s.none", g->id);
    const int had = findArt(0, ids, 4, path, sizeof path, 0);
    if (!had && !again && onCard(0, g->id, "none")) { SDL_AtomicSet(&g->state, 2); return ART_NONE; } // searched before, nothing there
    if (had || findArt(0, ids, 4, path, sizeof path, 1)) {
        Buf b;
        if (!keep) return ART_HAD;
        if (passed(g)) return ART_HAD;
        const Uint32 t0 = SDL_GetTicks();
        if (readAll(path, &b)) {
            const Uint32 t1 = SDL_GetTicks();
            SDL_AtomicAdd(&gReadMs, (int) (t1 - t0));
            SDL_AtomicAdd(&gReadKb, (int) (b.size / 1024));
            if (passed(g)) { free(b.data); SDL_AtomicAdd(&gDropped, 1); return ART_HAD; }
            if (decode(g, &b)) {
                const int ms = (int) (SDL_GetTicks() - t0);
                SDL_AtomicAdd(&gDecodeMs, (int) (SDL_GetTicks() - t1));
                SDL_AtomicAdd(&gLoaded, 1);
                SDL_AtomicSet(&gLoadMs, (SDL_AtomicGet(&gLoadMs) * 3 + ms) / 4);
                return ART_HAD;
            }
        }
        WHBLogPrintf("[covers] can't read %s", path); // left alone: it may be one the user added
        SDL_AtomicSet(&g->state, 2);
        return ART_FAILED;
    }
    snprintf(path, sizeof path, COVERS "/%s.jpg", g->id);
    Uint32 t0 = SDL_GetTicks();
    int tried = 0;
    const char *size[] = {"coverfullHQ", "coverfull", "coverHQ", "coverM", "cover"}; // full covers, then front covers
    // GameTDB has the smallest size of every cover it has, so asking for that one tells whether there's anything
    for (int n = 0; n < 4; n++)
        for (const char *const *region = regions(ids[n]); *region; region++) {
            int r = 0;
            for (int k = -1; k < 5 && r >= 0; k++) {
                if (SDL_AtomicGet(&gQuit)) return ART_FAILED;
                snprintf(url, sizeof url, "http://art.gametdb.com/wiiu/%s/%s/%s.jpg", size[k < 0 ? 4 : k], *region, ids[n]);
                Buf b;
                r = k < 0 ? ask(c, url) : fetch(c, url, &b);
                tried++;
                if (k < 0 && r > 0) break; // nothing here
                if (k < 0 || r > 0) continue;
                if (r < 0) break;
                Uint32 t1 = SDL_GetTicks();
                int jpg   = b.size > 2 && b.data[0] == 0xFF && b.data[1] == 0xD8;
                WHBLogPrintf("[covers] %s: %u KB, %d requests in %u ms", g->id, (unsigned) (b.size / 1024), tried, (unsigned) (t1 - t0));
                int saved = jpg && writeAll(path, b.data, b.size);
                if (saved) { remove(none); nowOnCard(0, g->id, "jpg"); } // none: of an earlier search
                if (jpg && !keep) { free(b.data); return saved ? ART_NEW : ART_FAILED; }
                if (decode(g, &b)) return ART_NEW;
                remove(path);
                WHBLogPrintf("[covers] couldn't decode %s", url);
            }
            if (r < 0) {
                if (SDL_AtomicGet(&gQuit)) return ART_FAILED; // stopped, not failed
                WHBLogPrintf("[covers] %s failed, attempt %d: %s", g->id, g->errors + 1, url);
                if (++g->errors >= 3) SDL_AtomicSet(&g->state, 2);
                SDL_Delay(500);
                return ART_FAILED;
            }
        }
    WHBLogPrintf("[covers] no art found for '%s'", g->id);
    markNone(none, 0, g->id);
    SDL_AtomicSet(&g->state, 2);
    return ART_NONE;
}

// ---- disc art: wiiu/disc/<region>/<ID>.png on GameTDB, kept as it is

static int decodeDisc(Case *g, Buf *b) { // frees b->data
    SDL_Surface *img = shrink(b, 400, 400, SDL_PIXELFORMAT_RGBA32);
    free(b->data);
    b->data = NULL;
    if (!img) return 0;
    g->dready = img;
    SDL_AtomicSet(&g->dstate, 1);
    return 1;
}

static int getDisc(Case *g, CURL *c, int keep, int again) {
    char path[200], none[200], url[200], alt[8];
    if (!g->id[0]) { SDL_AtomicSet(&g->dstate, 2); return ART_NONE; }
    snprintf(alt, sizeof alt, "%s", g->id);
    alt[3] = alt[3] == 'E' ? 'P' : 'E';
    const char *ids[] = {g->id, alt};
    snprintf(none, sizeof none, DISCS "/%s.none", g->id);
    const int had = findArt(1, ids, 2, path, sizeof path, 0);
    if (!had && !again && onCard(1, g->id, "none")) { SDL_AtomicSet(&g->dstate, 2); return ART_NONE; }
    if (had || findArt(1, ids, 2, path, sizeof path, 1)) {
        Buf b;
        if (!keep) return ART_HAD;
        if (readAll(path, &b) && decodeDisc(g, &b)) return ART_HAD;
        WHBLogPrintf("[covers] can't read %s", path);
        SDL_AtomicSet(&g->dstate, 2);
        return ART_FAILED;
    }
    snprintf(path, sizeof path, DISCS "/%s.png", g->id);
    for (int n = 0; n < 2; n++)
        for (const char *const *region = regions(ids[n]); *region; region++) {
            if (SDL_AtomicGet(&gQuit)) return ART_FAILED;
            snprintf(url, sizeof url, "http://art.gametdb.com/wiiu/disc/%s/%s.png", *region, ids[n]);
            Buf b;
            int r = fetch(c, url, &b);
            if (r == 0) {
                int saved = writeAll(path, b.data, b.size);
                if (decodeDisc(g, &b)) { // also with keep 0: shows that it's a real image
                    if (saved) { remove(none); nowOnCard(1, g->id, "png"); }
                    return saved || keep ? ART_NEW : ART_FAILED;
                }
                remove(path);
            } else if (r < 0) {
                if (SDL_AtomicGet(&gQuit)) return ART_FAILED; // stopped, not failed
                WHBLogPrintf("[covers] disc %s failed, attempt %d: %s", g->id, g->derrors + 1, url);
                if (++g->derrors >= 3) SDL_AtomicSet(&g->dstate, 2);
                SDL_Delay(500);
                return ART_FAILED;
            }
        }
    WHBLogPrintf("[covers] no disc art found for '%s'", g->id);
    markNone(none, 1, g->id);
    SDL_AtomicSet(&g->dstate, 2);
    return ART_NONE;
}
static int worker(void *unused);

static int downloader(void *unused);

static void startThreads(int (*work)(void *), int count) {
    if (gThread[0]) return;
    SDL_AtomicSet(&gQuit, 0);
    mkdir("fs:/vol/external01/wiiu/usbloader", 0777);
    mkdir(ART, 0777);
    mkdir(COVERS, 0777);
    mkdir(DISCS, 0777);
    for (int i = 0; i < gCount; i++) gCase[i].card = gCase[i].dcard = 0;
    for (int i = 0; i < count; i++) gThread[i] = SDL_CreateThread(work, "covers", (void *) (intptr_t) i);
}

static void start(void) { startThreads(worker, THREADS); }

// Another thread has this game's files in hand. By ID: a game's folder and WUA copies share them.
static int busy(const Case *g, int disc) {
    for (int i = 0; i < gCount; i++)
        if ((disc ? gCase[i].dclaimed : gCase[i].claimed) && !strcmp(gCase[i].id, g->id)) return 1;
    return 0;
}

enum { JOB_NONE, JOB_COVER, JOB_DISC, JOB_PREFETCH };

// Whether this art can be had without the internet: it's on the SD card, or known not to exist
static int local(Case *g, int disc) {
    int *known = disc ? &g->dcard : &g->card;
    if (!*known) {
        char path[200], four[8], alt[8], alt4[8];
        snprintf(four, sizeof four, "%.4s", g->id);
        snprintf(alt, sizeof alt, "%s", g->id);
        if (strlen(alt) > 3) alt[3] = alt[3] == 'E' ? 'P' : 'E';
        snprintf(alt4, sizeof alt4, "%.4s", alt);
        const char *ids[] = {g->id, alt, four, alt4};
        *known = !g->id[0] || findArt(disc, ids, disc ? 2 : 4, path, sizeof path, 0) || onCard(disc, g->id, "none") ? 1 : 2;
    }
    return *known == 1;
}

// Picks the most urgent job no other thread has, and claims it. loader: this thread only takes art that's on the SD card,
// the others only what has to be downloaded.
static int claim(Case **out, int loader) {
    // covers near the selection, then discs for it and its neighbours, then covers a little further out
    static const struct { int job, from, to; } order[] = {{JOB_COVER, 0, KEEP}, {JOB_DISC, 0, 2}, {JOB_PREFETCH, KEEP + 1, PREFETCH}};
    const int sel = SDL_AtomicGet(&gSel), moving = SDL_AtomicGet(&gMoving);
    for (int k = 0; k < 3; k++) {
        const int job = order[k].job;
        if (job == JOB_DISC && moving) continue; // only for games stopped at
        if (job == JOB_PREFETCH && (loader || moving)) continue;
        // Scrolling: first the covers that come up by the time they're loaded, then those before them, then the ones behind
        int dir = -1, lead = 0;
        if (job == JOB_COVER && moving) {
            const int step = SDL_AtomicGet(&gStepMs);
            dir  = SDL_AtomicGet(&gDir) < 0 ? -1 : 1;
            lead = step > 0 ? (SDL_AtomicGet(&gLoadMs) + step - 1) / step : 0;
            if (lead > KEEP - 2) lead = KEEP - 2;
        }
        const int count = job == JOB_COVER && moving ? KEEP + 1 + NEAR : 2 * (order[k].to - order[k].from + 1);
        for (int n = 0; n < count; n++) {
            int off;
            if (job == JOB_COVER && moving) off = dir * (n <= KEEP - lead ? lead + n : n <= KEEP ? KEEP - n : KEEP - n);
            else off = (n & 1 ? 1 : -1) * (order[k].from + n / 2);
            const int i = sel + off;
            if (i < 0 || i >= gCount) continue;
            Case *g = &gCase[i];
            if (SDL_AtomicGet(job == JOB_DISC ? &g->dstate : &g->state)) continue;
            if ((job == JOB_PREFETCH && g->prefetched) || busy(g, job == JOB_DISC)) continue;
            if (local(g, job == JOB_DISC) != loader) continue;
            if (job == JOB_DISC) g->dclaimed = 1;
            else g->claimed = 1;
            if (job == JOB_PREFETCH) g->prefetched = 1;
            *out = g;
            return job;
        }
    }
    return JOB_NONE;
}

static int worker(void *number) {
    const int loader = (intptr_t) number < LOADERS;
    OSSetThreadPriority(OSGetCurrentThread(), 20); // below the main thread (16): decoding mustn't make scrolling stutter
    CURL *c = loader ? NULL : openConnection();
    while (!SDL_AtomicGet(&gQuit)) {
        Case *g = NULL;
        SDL_LockMutex(gLock);
        int job = claim(&g, loader);
        SDL_UnlockMutex(gLock);
        if (job == JOB_COVER) getCover(g, c, 1, 0);
        else if (job == JOB_DISC) getDisc(g, c, 1, 0);
        else if (job == JOB_PREFETCH) getCover(g, c, 0, 0);
        else { SDL_Delay(loader ? 10 : 50); continue; }
        SDL_LockMutex(gLock);
        if (job == JOB_DISC) g->dclaimed = g->dcard = 0;
        else g->claimed = g->card = 0;
        SDL_UnlockMutex(gLock);
    }
    if (c) curl_easy_cleanup(c);
    return 0;
}

void carouselStop(void) {
    SDL_AtomicSet(&gQuit, 1);
    for (int i = 0; i < THREADS; i++) {
        if (gThread[i]) SDL_WaitThread(gThread[i], NULL);
        gThread[i] = NULL;
    }
    forgetLists();
}

void carouselClear(void) {
    carouselStop();
    carouselReset();
    for (int i = 0; i < gCount; i++) {
        if (gCase[i].cover) SDL_DestroyTexture(gCase[i].cover);
        if (gCase[i].disc) SDL_DestroyTexture(gCase[i].disc);
        SDL_FreeSurface(gCase[i].ready); // NULL is fine
        SDL_FreeSurface(gCase[i].dready);
    }
    free(gCase);
    gCase  = NULL;
    gCount = 0;
}

// ---- downloading the art of all games, on request

typedef struct { char id[8]; int disc; } Job;
static Job *gJob; // covers first: they matter most if it's stopped halfway
static int gJobs, gAgain;
static Uint32 gJobsStart;
static SDL_atomic_t gNext, gJobsDone, gGot[4], gInARow; // gGot: by ART_*. gInARow: failures without anything else in between
#define GIVE_UP 8 // that many in a row: no internet, or a full SD card

static int byId(const void *a, const void *b) { return strcmp(((const Job *) a)->id, ((const Job *) b)->id); }

// Counts the art on the SD card. With job, also fills in what to download, and returns how many that are.
static int survey(ArtCount *n, Job *job, int again) {
    int jobs = 0;
    memset(n, 0, sizeof *n);
    Job *id = malloc((gCount ? gCount : 1) * sizeof *id); // each ID once: a game's folder and WUA copies share the art
    if (!id) return 0;
    for (int i = 0; i < gCount; i++) if (gCase[i].id[0]) strcpy(id[n->games++].id, gCase[i].id);
    qsort(id, n->games, sizeof *id, byId);
    int unique = 0;
    for (int i = 0; i < n->games; i++) if (!i || strcmp(id[i].id, id[unique - 1].id)) id[unique++] = id[i];
    n->games = unique;
    for (int disc = 0; disc < 2; disc++) {
        Names l = listFolder(disc ? DISCS : COVERS);
        for (int i = 0; i < unique; i++) {
            // The same names as getCover and getDisc look for
            char alt[8], four[8], alt4[8];
            strcpy(alt, id[i].id);
            if (strlen(alt) > 3) alt[3] = alt[3] == 'E' ? 'P' : 'E';
            snprintf(four, sizeof four, "%.4s", id[i].id);
            snprintf(alt4, sizeof alt4, "%.4s", alt);
            const char *names[] = {id[i].id, alt, four, alt4};
            int have = 0;
            for (int k = 0; k < (disc ? 2 : 4) && !have; k++) have = listed(&l, names[k], "jpg") || listed(&l, names[k], "png");
            const int none = !have && listed(&l, id[i].id, "none");
            if (have) n->have[disc]++;
            else if (none) n->none[disc]++;
            if (job && !have && (!none || again)) {
                job[jobs]        = id[i];
                job[jobs++].disc = disc;
            }
        }
        free(l.name);
    }
    free(id);
    return jobs;
}

void carouselCountArt(ArtCount *n) { survey(n, NULL, 0); }

static int downloader(void *unused) {
    (void) unused;
    OSSetThreadPriority(OSGetCurrentThread(), 20);
    CURL *c = openConnection();
    while (!SDL_AtomicGet(&gQuit) && SDL_AtomicGet(&gInARow) < GIVE_UP) {
        const int i = SDL_AtomicAdd(&gNext, 1);
        if (i >= gJobs) break;
        Case g  = {0}; // not the one on screen: nothing is kept in memory
        int got = ART_FAILED;
        strcpy(g.id, gJob[i].id);
        for (int n = 0; n < 2 && got == ART_FAILED && !SDL_AtomicGet(&gQuit); n++) got = gJob[i].disc ? getDisc(&g, c, 0, gAgain) : getCover(&g, c, 0, gAgain);
        SDL_FreeSurface(g.ready);
        SDL_FreeSurface(g.dready);
        if (SDL_AtomicGet(&gQuit) && got == ART_FAILED) break; // stopped, not failed
        SDL_AtomicAdd(&gGot[got], 1);
        if (got == ART_FAILED) SDL_AtomicAdd(&gInARow, 1);
        else SDL_AtomicSet(&gInARow, 0);
        SDL_AtomicAdd(&gJobsDone, 1);
    }
    if (c) curl_easy_cleanup(c);
    return 0;
}

int carouselDownload(int again) {
    carouselStop();
    free(gJob);
    gJob  = malloc((gCount ? gCount : 1) * 2 * sizeof *gJob);
    gJobs = 0;
    ArtCount n;
    if (gJob) gJobs = survey(&n, gJob, again);
    gAgain = again;
    gJobsStart = SDL_GetTicks();
    SDL_AtomicSet(&gNext, 0);
    SDL_AtomicSet(&gJobsDone, 0);
    SDL_AtomicSet(&gInARow, 0);
    for (int i = 0; i < 4; i++) SDL_AtomicSet(&gGot[i], 0);
    WHBLogPrintf("[covers] download all: %d to get%s", gJobs, again ? ", also those not found before" : "");
    if (gJobs) startThreads(downloader, WORKERS_ALL);
    return gJobs;
}

void carouselDownloadState(ArtProgress *p) {
    p->total   = gJobs;
    p->done    = SDL_AtomicGet(&gJobsDone);
    p->added   = SDL_AtomicGet(&gGot[ART_NEW]);
    p->none    = SDL_AtomicGet(&gGot[ART_NONE]);
    p->failed  = SDL_AtomicGet(&gGot[ART_FAILED]);
    p->gaveUp  = SDL_AtomicGet(&gInARow) >= GIVE_UP;
    p->ended   = p->done >= p->total || p->gaveUp;
    p->id[0]   = 0;
    const int i = SDL_AtomicGet(&gNext) - 1;
    p->disc     = 0;
    if (i >= 0 && gJobs) {
        const Job *j = &gJob[i < gJobs ? i : gJobs - 1];
        strcpy(p->id, j->id);
        p->disc = j->disc;
    }
}

// Ends the download, finished or not, and lets the cover view look at the SD card again
void carouselDownloadEnd(void) {
    carouselStop();
    WHBLogPrintf("[covers] download all: %d of %d done, %d new, %d not found, %d failed, in %u s", SDL_AtomicGet(&gJobsDone), gJobs,
                 SDL_AtomicGet(&gGot[ART_NEW]), SDL_AtomicGet(&gGot[ART_NONE]), SDL_AtomicGet(&gGot[ART_FAILED]), (unsigned) ((SDL_GetTicks() - gJobsStart) / 1000));
    free(gJob);
    gJob  = NULL;
    gJobs = 0;
    for (int i = 0; i < gCount; i++) {
        Case *g = &gCase[i];
        if (SDL_AtomicGet(&g->state) == 2) SDL_AtomicSet(&g->state, 0);
        if (SDL_AtomicGet(&g->dstate) == 2) SDL_AtomicSet(&g->dstate, 0);
        g->errors = g->derrors = g->claimed = g->dclaimed = g->prefetched = 0;
    }
}

// Animation state: gPlaying is the opening sequence, a* describe the case being drawn right now
static float gUvRot, gAlphaMul = 1;
static float aOpen, aLift, aSpin, aAlpha = 1, aDiscAlpha = 1;
static int gPlaying, gDone;
static Uint32 gT0;
static float gSpinAngle;
static int gShown; // the carousel has been drawn at least once
static TTF_Font *gFont;
static SDL_Texture *gStand;
void carouselSetFont(TTF_Font *f) { gFont = f; }
static float ease01(float x) { return x <= 0 ? 0 : x >= 1 ? 1 : x * x * (3 - 2 * x); }

// One face from its top-left corner, r across and h down. round0/round1 round the left/right corners.
static void face(SDL_Renderer *ren, SDL_Texture *tex, float u0, float u1, const float o[3], const float r[3],
                 float h, float yaw, float cx, float cz, SDL_Color col, float round0, float round1) {
    enum { N = 8, M = 13 };
    static const float row[M + 1] = {0, .004f, .012f, .025f, .045f, .2f, .4f, .6f, .8f, .955f, .975f, .988f, .996f, 1};
    SDL_Vertex v[(N + 1) * (M + 1)];
    int idx[N * M * 6], n = 0;
    float c = cosf(yaw), s = sinf(yaw), w = hypotf(r[0], r[2]);
    col.a = (Uint8) (col.a * gAlphaMul);
    for (int j = 0; j <= M; j++) {
        float b = row[j], dist = (b < 0.5f ? b : 1 - b) * h;
        float in0 = dist < round0 ? round0 - sqrtf(dist * (2 * round0 - dist)) : 0;
        float in1 = dist < round1 ? round1 - sqrtf(dist * (2 * round1 - dist)) : 0;
        for (int i = 0; i <= N; i++) {
            float a = (in0 + (w - in0 - in1) * i / N) / w;
            float x = o[0] + r[0] * a, y = o[1] - h * b, z = o[2] + r[2] * a;
            float X = x * c + z * s + cx, Z = -x * s + z * c + cz;
            SDL_Vertex *p  = &v[j * (N + 1) + i];
            p->position.x  = 2 * (640 + FOCAL * X / Z); // drawn at twice the size, then shrunk
            p->position.y  = 2 * (CENTER_Y - FOCAL * y / Z);
            p->color       = col;
            p->tex_coord.x = u0 + (u1 - u0) * a;
            p->tex_coord.y = b;
            if (gUvRot != 0) { // spin the picture on its face
                float du = p->tex_coord.x - 0.5f, dv = p->tex_coord.y - 0.5f;
                p->tex_coord.x = 0.5f + du * cosf(gUvRot) - dv * sinf(gUvRot);
                p->tex_coord.y = 0.5f + du * sinf(gUvRot) + dv * cosf(gUvRot);
            }
        }
    }
    SDL_FPoint tl = v[0].position, tr = v[N].position, bl = v[M * (N + 1)].position;
    SDL_FPoint br = v[(M + 1) * (N + 1) - 1].position;
    if ((br.x - tl.x) * (bl.y - tr.y) - (br.y - tl.y) * (bl.x - tr.x) <= 0) return; // facing away
    for (int j = 0; j < M; j++)
        for (int i = 0; i < N; i++) {
            int a = j * (N + 1) + i, q[] = {a, a + 1, a + N + 1, a + 1, a + N + 2, a + N + 1};
            for (int k = 0; k < 6; k++) idx[n++] = q[k];
        }
    SDL_RenderGeometry(ren, tex, v, (N + 1) * (M + 1), idx, n);
}

// A band round the opening side, following the rounded corners of the front and back
static void rimBand(SDL_Renderer *ren, float W, float H, float R, float z0, float z1,
                    float yaw, float cx, float cz, SDL_Color col) {
    enum { K = 12, ROWS = 2 * K + 2 };
    SDL_Vertex v[ROWS * 2];
    int idx[(ROWS - 1) * 6], n = 0;
    float c = cosf(yaw), s = sinf(yaw);
    if (c * (W * c + cx) - s * (-W * s + cz) >= 0) return; // facing away
    for (int j = 0; j < ROWS; j++) {
        // evenly spaced angles round each corner, so the curve stays smooth
        int top     = j <= K;
        float a     = 1.5707963f * (top ? j : ROWS - 1 - j) / K;
        float x     = W - R + R * sinf(a);
        float y     = (top ? 1 : -1) * (H / 2 - R + R * cosf(a));
        for (int i = 0; i < 2; i++) {
            float z = i ? z1 : z0;
            float X = x * c + z * s + cx, Z = -x * s + z * c + cz;
            SDL_Vertex *p = &v[j * 2 + i];
            p->position.x = 2 * (640 + FOCAL * X / Z);
            p->position.y = 2 * (CENTER_Y - FOCAL * y / Z);
            p->color      = col;
            p->tex_coord.x = p->tex_coord.y = 0;
        }
    }
    for (int j = 0; j < ROWS - 1; j++) {
        int a = j * 2, q[] = {a, a + 1, a + 2, a + 1, a + 3, a + 2};
        for (int k = 0; k < 6; k++) idx[n++] = q[k];
    }
    SDL_RenderGeometry(ren, NULL, v, ROWS * 2, idx, n);
}

static int toScreen(float lx, float ly, float lz, float yaw, float cx, float cz, SDL_FPoint *out) {
    float c = cosf(yaw), sn = sinf(yaw), X = lx * c + lz * sn + cx, Z = -lx * sn + lz * c + cz;
    out->x = 2 * (640 + FOCAL * X / Z);
    out->y = 2 * (CENTER_Y - FOCAL * ly / Z);
    return Z > 0.2f;
}

static void circle3D(SDL_Renderer *ren, float x0, float y0, float z0, float rad, SDL_Color col,
                     float yaw, float cx, float cz) {
    enum { N = 48 };
    SDL_Vertex v[N + 2];
    int idx[N * 3];
    SDL_FPoint p;
    col.a = (Uint8) (col.a * gAlphaMul);
    toScreen(x0, y0, z0, yaw, cx, cz, &p);
    v[0] = (SDL_Vertex){p, col, {0, 0}};
    for (int i = 0; i <= N; i++) {
        float a = 6.2831853f * i / N;
        toScreen(x0 + rad * cosf(a), y0 + rad * sinf(a), z0, yaw, cx, cz, &p);
        v[i + 1] = (SDL_Vertex){p, col, {0, 0}};
    }
    if ((v[1].position.x - v[0].position.x) * (v[1 + N / 4].position.y - v[0].position.y) -
            (v[1].position.y - v[0].position.y) * (v[1 + N / 4].position.x - v[0].position.x) >= 0)
        return; // facing away
    for (int i = 0; i < N; i++) { idx[i * 3] = 0; idx[i * 3 + 1] = i + 1; idx[i * 3 + 2] = i + 2; }
    SDL_RenderGeometry(ren, NULL, v, N + 2, idx, N * 3);
}

// The disc art on a round mesh. The picture turns inside it, so coordinates never leave the image.
static void discMesh(SDL_Renderer *ren, SDL_Texture *tex, float x0, float y0, float z0, float rad, float spin,
                     float yaw, float cx, float cz) {
    enum { RINGS = 6, SEGS = 48, NV = 1 + RINGS * SEGS };
    SDL_Vertex v[NV];
    int idx[(SEGS * 3) + (RINGS - 1) * SEGS * 6], n = 0;
    SDL_Color col = {255, 255, 255, (Uint8) (255 * gAlphaMul)};
    SDL_FPoint p;
    toScreen(x0, y0, z0, yaw, cx, cz, &p);
    v[0] = (SDL_Vertex){p, col, {0.5f, 0.5f}};
    for (int r = 1; r <= RINGS; r++)
        for (int k = 0; k < SEGS; k++) {
            float rho = (float) r / RINGS, a = 6.2831853f * k / SEGS;
            toScreen(x0 + rad * rho * cosf(a), y0 + rad * rho * sinf(a), z0, yaw, cx, cz, &p);
            float ta = a - spin; // sample the picture from the turned direction
            v[1 + (r - 1) * SEGS + k] = (SDL_Vertex){p, col, {0.5f + 0.5f * rho * cosf(ta), 0.5f - 0.5f * rho * sinf(ta)}};
        }
    SDL_FPoint c = v[0].position, e0 = v[1].position, e1 = v[1 + SEGS / 4].position;
    if ((e0.x - c.x) * (e1.y - c.y) - (e0.y - c.y) * (e1.x - c.x) >= 0) return; // facing away
    for (int k = 0; k < SEGS; k++) { idx[n++] = 0; idx[n++] = 1 + k; idx[n++] = 1 + (k + 1) % SEGS; }
    for (int r = 1; r < RINGS; r++)
        for (int k = 0; k < SEGS; k++) {
            int a = 1 + (r - 1) * SEGS + k, b = 1 + (r - 1) * SEGS + (k + 1) % SEGS, c2 = a + SEGS, d = b + SEGS;
            int q[] = {a, c2, b, b, c2, d};
            for (int j = 0; j < 6; j++) idx[n++] = q[j];
        }
    SDL_RenderGeometry(ren, tex, v, NV, idx, n);
}

static SDL_Texture *standIn(SDL_Renderer *ren);

// The disc: on its tray, or lifted out towards the viewer
static void drawDisc(SDL_Renderer *ren, const Case *g, float yaw, float x, float z) {
    const float W = 0.36f, D = 0.038f;
    float rd = 0.32f, dx = -W * aLift, dy = -0.015f * aLift, dz = D - 0.009f - 0.5f * aLift;
    gAlphaMul = aDiscAlpha;
    if (g->disc) {
        discMesh(ren, g->disc, dx, dy, dz, rd, aSpin, yaw, x, z);
    } else {
        SDL_Texture *stand = standIn(ren);
        if (stand) discMesh(ren, stand, dx, dy, dz, rd, aSpin, yaw, x, z);
    }
    gAlphaMul = aAlpha;
}

// The default disc, for games with no disc art: the built-in "Wii U DISC" picture
static SDL_Texture *standIn(SDL_Renderer *ren) {
    if (gStand) return gStand;
    SDL_Surface *pic = loadPng(default_disc_png, default_disc_png_size);
    if (pic) {
        gStand = SDL_CreateTextureFromSurface(ren, pic);
        SDL_FreeSurface(pic);
        if (gStand) {
            SDL_SetTextureBlendMode(gStand, SDL_BLENDMODE_BLEND);
            return gStand;
        }
    }
    // (if the picture can't be read, the plain disc below is drawn instead)
    enum { N = 400 };
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, N, N, 32, SDL_PIXELFORMAT_RGBA32);
    if (!s) return NULL;
    Uint32 *px = s->pixels;
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            float dx = x - N / 2 + 0.5f, dy = y - N / 2 + 0.5f, r = hypotf(dx, dy) / (N / 2);
            Uint8 R = 240, G = 245, B = 250, A = 255;
            if (r > 0.965f) { R = 196; G = 203; B = 212; }
            else if (dy < 0 && r > 0.55f) { R = 60; G = 168; B = 228; }               // a blue sweep, so the turning shows
            else if (r < 0.27f) { R = 224; G = 236; B = 246; A = 150; }               // the clear ring round the hub
            else if (r < 0.285f) { R = 150; G = 162; B = 178; }
            float edge = (1 - r) * (N / 2), hub = (r - 0.075f) * (N / 2);
            float k = (edge < 0 ? 0 : edge > 1 ? 1 : edge) * (hub < 0 ? 0 : hub > 1 ? 1 : hub);
            px[y * N + x] = SDL_MapRGBA(s->format, R, G, B, (Uint8) (A * k));
        }
    if (gFont) {
        const char *lines[] = {"Wii U", "DISC"};
        int ys[] = {292, 344};
        for (int i = 0; i < 2; i++) {
            SDL_Surface *t = TTF_RenderUTF8_Blended(gFont, lines[i], (SDL_Color){34, 96, 150, 255});
            SDL_Surface *t32 = t ? SDL_ConvertSurfaceFormat(t, SDL_PIXELFORMAT_RGBA32, 0) : NULL;
            if (t) SDL_FreeSurface(t);
            if (!t32) continue;
            SDL_Surface *big = SDL_CreateRGBSurfaceWithFormat(0, t32->w * 2, t32->h * 2, 32, SDL_PIXELFORMAT_RGBA32);
            if (big && !SDL_SoftStretchLinear(t32, NULL, big, NULL)) {
                SDL_Rect d = {N / 2 - big->w / 2, ys[i] - big->h / 2, big->w, big->h};
                SDL_BlitSurface(big, NULL, s, &d);
            }
            SDL_FreeSurface(big);
            SDL_FreeSurface(t32);
        }
    }
    gStand = SDL_CreateTextureFromSurface(ren, s);
    SDL_FreeSurface(s);
    if (gStand) SDL_SetTextureBlendMode(gStand, SDL_BLENDMODE_BLEND);
    return gStand;
}

// A translucent blue Wii U case, whose front cover can swing open to show the disc on its tray
static void drawCase(SDL_Renderer *ren, const Case *g, float yaw, float x, float z) {
    const float W = 0.36f, H = 1.02f, D = 0.038f, S = 0.025f, R = 0.035f, M = 0.012f;
    float phi = aOpen * 2.96f, cp = cosf(phi), sp = sinf(phi);
    float hz = -D + (2 * D - 0.003f) * ease01(aOpen); // the cover ends up in the same plane as the tray
    const float spine[] = {-W, H / 2, D}, sr[] = {0, 0, -2 * D};
    const float back[] = {W, H / 2, D}, br[] = {-2 * W, 0, 0};
    const float ba[] = {W - M, H / 2 - M, D}, bar[] = {-2 * W + M * 1.5f, 0, 0};
    const float sa[] = {-W, H / 2 - M, D};
    // the front cover, hinged along the spine: its far edge swings out towards the viewer
    float aw = 2 * W - M * 1.5f;
    const float hinge[] = {-W, H / 2, hz}, fr[] = {2 * W * cp, 0, -2 * W * sp};
    const float fa[] = {-W + M / 2 * cp, H / 2 - M, hz - M / 2 * sp}, ar[] = {aw * cp, 0, -aw * sp};
    const float fin[] = {hinge[0] + fr[0], H / 2, hinge[2] + fr[2]}, frin[] = {-fr[0], 0, -fr[2]};
    const float fin2[] = {fin[0] + frin[0] * (M * 1.4f / (2 * W)), H / 2 - M, fin[2] + frin[2] * (M * 1.4f / (2 * W))};
    const float frin2[] = {frin[0] * (1 - 2.8f * M / (2 * W)), 0, frin[2] * (1 - 2.8f * M / (2 * W))};
    SDL_Texture *full = g->cover && !g->front ? g->cover : NULL;
    float fc = 1; // how far the artwork has faded in
    if (g->cover && g->coverAt) { fc = (SDL_GetTicks() - g->coverAt) / 260.0f; if (fc > 1) fc = 1; }
    SDL_Color lit = {255, 255, 255, 255}, side = {200, 200, 200, 255};
    SDL_Color shell = {70, 180, 232, 255}, rim = {45, 140, 200, 255}, seam = {20, 80, 130, 255};
    SDL_Color tray = {78, 186, 238, 255}, trayDark = {46, 140, 198, 255}, inner = {62, 160, 214, 255};

    gAlphaMul = aAlpha;
    face(ren, NULL, 0, 1, spine, sr, H, yaw, x, z, rim, 0, 0);
    if (aOpen > 0.001f) { // the spine's inner wall, joining cover and tray, seen from either side
        SDL_Color wall = {52, 152, 208, 255};
        const float w0[] = {-W, H / 2, hz}, w1[] = {0, 0, D - 0.003f - hz};
        const float v0[] = {-W, H / 2, D - 0.003f}, v1[] = {0, 0, hz - (D - 0.003f)};
        face(ren, NULL, 0, 1, w0, w1, H, yaw, x, z, wall, 0, 0);
        face(ren, NULL, 0, 1, v0, v1, H, yaw, x, z, wall, 0, 0);
    }
    face(ren, NULL, 0, 1, back, br, H, yaw, x, z, shell, R, 0);
    rimBand(ren, W, H, R, -D, D, yaw, x, z, rim);
    rimBand(ren, W, H, R, -0.004f, 0.004f, yaw, x, z, seam); // where the case opens

    // The recess in the middle of that side: shadowed walls, a floor, and a lit lower lip
    SDL_Color shadow = {18, 72, 122, 255}, hollow = {32, 108, 168, 255}, lip = {140, 216, 250, 255};
    const float top = H * 0.32f, len = H * 0.64f, half = D * 0.62f;
    const float o0[] = {W, top, -half}, r0[] = {0, 0, 2 * half};
    const float o1[] = {W, top - 0.014f, -half + 0.004f}, r1[] = {0, 0, 2 * half - 0.008f};
    const float o2[] = {W, top - len, -half}, o3[] = {W, top, -0.003f}, r3[] = {0, 0, 0.006f};
    face(ren, NULL, 0, 1, o0, r0, len, yaw, x, z, shadow, 0.012f, 0.012f);
    face(ren, NULL, 0, 1, o1, r1, len - 0.018f, yaw, x, z, hollow, 0.008f, 0.008f);
    face(ren, NULL, 0, 1, o2, r0, 0.006f, yaw, x, z, lip, 0, 0);
    face(ren, NULL, 0, 1, o3, r3, len, yaw, x, z, seam, 0, 0);

    gAlphaMul = aAlpha * fc;
    if (full) { // the spine and back of the wrap
        face(ren, full, 0.5f - S, 0.5f + S, sa, sr, H - 2 * M, yaw, x, z, side, 0, 0);
        face(ren, full, 0, 0.5f - S, ba, bar, H - 2 * M, yaw, x, z, lit, R / 2, 0);
    }

    gAlphaMul = aAlpha;
    if (aOpen > 0.001f) { // the tray, with the disc on it
        const float t0[] = {-W, H / 2, D - 0.003f}, tr[] = {2 * W, 0, 0};
        const float t1[] = {-W + M * 1.4f, H / 2 - M * 1.4f, D - 0.0045f}, t1r[] = {2 * W - M * 2.8f, 0, 0};
        face(ren, NULL, 0, 1, t0, tr, H, yaw, x, z, shell, 0, R);
        face(ren, NULL, 0, 1, t1, t1r, H - M * 2.8f, yaw, x, z, tray, 0, R * .6f);
        // the disc well: a shadowed wall, then a floor shifted a little so the upper left edge stays dark
        circle3D(ren, 0, 0, D - 0.0035f, 0.352f, (SDL_Color){28, 112, 172, 255}, yaw, x, z);
        circle3D(ren, 0.005f, -0.005f, D - 0.0040f, 0.344f, (SDL_Color){72, 180, 234, 255}, yaw, x, z);
        circle3D(ren, 0, 0, D - 0.0050f, 0.150f, (SDL_Color){66, 170, 226, 255}, yaw, x, z);
        circle3D(ren, 0, 0, D - 0.0060f, 0.098f, trayDark, yaw, x, z);               // the hub
        circle3D(ren, 0, 0, D - 0.0075f, 0.080f, inner, yaw, x, z);
        for (int k = 0; k < 6; k++) {                                                // its six teeth
            float a = k * 1.0471976f + 0.5235988f;
            circle3D(ren, 0.063f * cosf(a), 0.063f * sinf(a), D - 0.0090f, 0.0155f, (SDL_Color){132, 210, 246, 255}, yaw, x, z);
        }
        circle3D(ren, 0, 0, D - 0.0100f, 0.040f, (SDL_Color){52, 146, 204, 255}, yaw, x, z);

        if (aLift <= 0.02f) drawDisc(ren, g, yaw, x, z); // still lying on the tray, so the cover can hide it
        gAlphaMul = aAlpha;
    }

    // the front cover: plastic shell, then the sleeve set into it
    face(ren, NULL, 0, 1, hinge, fr, H, yaw, x, z, shell, 0, R);
    if (g->icon && (!g->cover || fc < 1)) { // the game's icon, until its artwork has arrived
        const float oi[] = {-W + (0.11f + M) * cp, 0.25f, hz - (0.11f + M) * sp}, ri[] = {0.5f * cp, 0, -0.5f * sp};
        face(ren, g->icon, 0, 1, oi, ri, 0.5f, yaw, x, z, lit, 0, 0);
    }
    gAlphaMul = aAlpha * fc;
    if (full) face(ren, full, 0.5f + S, 1, fa, ar, H - 2 * M, yaw, x, z, lit, 0, R / 2);
    else if (g->cover) face(ren, g->cover, 0, 1, fa, ar, H - 2 * M, yaw, x, z, lit, 0, R / 2);
    gAlphaMul = aAlpha;
    if (aOpen < 0.01f) { // gloss: a soft band of light that slides as the case turns
        float at = -0.15f + yaw * 0.5f;
        SDL_Color glint = {255, 255, 255, 30};
        const float g1[] = {at, H / 2, -D}, g2[] = {at + 0.05f, H / 2, -D}, gr[] = {0.14f, 0, 0}, gr2[] = {0.04f, 0, 0};
        if (fabsf(at) < W - 0.14f) {
            face(ren, NULL, 0, 1, g1, gr, H, yaw, x, z, glint, 0, 0);
            face(ren, NULL, 0, 1, g2, gr2, H, yaw, x, z, glint, 0, 0);
        }
    }
    // the inside of the cover, once it has swung past upright
    face(ren, NULL, 0, 1, fin, frin, H, yaw, x, z, shell, R, 0);
    face(ren, NULL, 0, 1, fin2, frin2, H - 2 * M, yaw, x, z, inner, R * .6f, R * .3f);
    if (aOpen > 0.5f) { // two clips on the cover's inside (position along it: 0 is its outer edge, 1 the spine)
        float h2 = H - 2 * M, nx = sinf(phi), nz = cosf(phi);
        struct { float a0, a1, b0, b1, rnd; SDL_Color c; int layer; } p[] = {
            {0.03f, 0.150f, 0.185f, 0.305f, 0.008f, {44, 140, 198, 255}, 1},   // upper clip
            {0.03f, 0.150f, 0.185f, 0.205f, 0.004f, {128, 208, 246, 255}, 2},
            {0.03f, 0.150f, 0.695f, 0.815f, 0.008f, {44, 140, 198, 255}, 1},   // lower clip
            {0.03f, 0.150f, 0.695f, 0.715f, 0.004f, {128, 208, 246, 255}, 2},
        };
        gAlphaMul = aAlpha * ease01((aOpen - 0.5f) / 0.5f);
        for (unsigned i = 0; i < sizeof p / sizeof *p; i++) {
            float e = 0.0012f * p[i].layer;
            const float o[] = {fin2[0] + frin2[0] * p[i].a0 + nx * e, fin2[1] - h2 * p[i].b0, fin2[2] + frin2[2] * p[i].a0 + nz * e};
            const float r[] = {frin2[0] * (p[i].a1 - p[i].a0), 0, frin2[2] * (p[i].a1 - p[i].a0)};
            face(ren, NULL, 0, 1, o, r, h2 * (p[i].b1 - p[i].b0), yaw, x, z, p[i].c, p[i].rnd, p[i].rnd);
        }
        gAlphaMul = aAlpha;
    }
    if (aOpen > 0.001f && aLift > 0.02f) drawDisc(ren, g, yaw, x, z); // lifted out: in front of everything
    gAlphaMul = 1;
}

// Turns at most one decoded cover into a texture per frame, nearest first
static void upload(SDL_Renderer *ren, int sel, int budgetMs) {
    Uint64 t0 = SDL_GetPerformanceCounter();
    for (int i = 0; i < gCount; i++) {
        Case *g = &gCase[i];
        int ds  = SDL_AtomicGet(&g->dstate);
        if (abs(i - sel) > 2 && (ds == 3 || ds == 1)) {
            if (g->disc) SDL_DestroyTexture(g->disc);
            if (ds == 1) SDL_FreeSurface(g->dready);
            g->disc   = NULL;
            g->dready = NULL;
            SDL_AtomicSet(&g->dstate, 0);
        } else if (ds == 1 && !SDL_AtomicGet(&gMoving)) {
            g->disc = SDL_CreateTextureFromSurface(ren, g->dready);
            SDL_FreeSurface(g->dready);
            g->dready = NULL;
            if (g->disc) SDL_SetTextureBlendMode(g->disc, SDL_BLENDMODE_BLEND);
            SDL_AtomicSet(&g->dstate, g->disc ? 3 : 2);
        }
    }
    for (int i = 0; i < gCount; i++) {
        Case *g = &gCase[i];
        int st = SDL_AtomicGet(&g->state);
        if (abs(i - sel) > KEEP && st == 3) {
            SDL_DestroyTexture(g->cover);
            g->cover = NULL;
            SDL_AtomicSet(&g->state, 0);
        } else if (abs(i - sel) > KEEP && st == 1) { // decoded but not yet used, and now out of range
            SDL_FreeSurface(g->ready);
            g->ready = NULL;
            SDL_AtomicSet(&g->state, 0);
        }
    }
    for (int d = 0; d <= KEEP; d++)
        for (int s = -1; s <= 1; s += 2) {
            int i = sel + s * d;
            if (i < 0 || i >= gCount || SDL_AtomicGet(&gCase[i].state) != 1) continue;
            Case *g  = &gCase[i];
            g->cover = SDL_CreateTextureFromSurface(ren, g->ready);
            SDL_FreeSurface(g->ready);
            g->ready = NULL;
            if (g->cover) SDL_SetTextureBlendMode(g->cover, SDL_BLENDMODE_BLEND);
            g->coverAt = gShown ? SDL_GetTicks() : 0; // covers ready before the first frame need no fade
            SDL_AtomicSet(&g->state, g->cover ? 3 : 2);
            if ((SDL_GetPerformanceCounter() - t0) * 1000 / SDL_GetPerformanceFrequency() >= (Uint64) budgetMs) return;
        }
}

void carouselDraw(SDL_Renderer *ren, int sel, float pos) {
    static SDL_Texture *big;
    if (!gCount) return;
    // How smoothly the covers scroll past, for the log
    static float lastPos = -1, calm = 1; // calm: how much the middle case sways, none while moving
    static Uint32 lastDraw, frames, slow, worst, worstUp, total, bare;
    Uint32 now = SDL_GetTicks(), took = now - lastDraw;
    int moving = lastPos >= 0 && fabsf(pos - lastPos) > 0.03f;
    if (moving && took < 1000) {
        frames++;
        total += took;
        if (took > 20) slow++;
        if (took > worst) worst = took;
    } else if (frames) {
        if (frames >= 30)
            WHBLogPrintf("[covers] scrolled %u frames, %u ms each on average, %u over 20 ms, slowest %u ms, slowest texture %u ms",
                         (unsigned) frames, (unsigned) (total / frames), (unsigned) slow, (unsigned) worst, (unsigned) worstUp);
        const int n = SDL_AtomicSet(&gLoaded, 0), rd = SDL_AtomicSet(&gReadMs, 0), kb = SDL_AtomicSet(&gReadKb, 0);
        const int dec = SDL_AtomicSet(&gDecodeMs, 0), drop = SDL_AtomicSet(&gDropped, 0);
        if (frames >= 30 && n + drop)
            WHBLogPrintf("[covers] %d ms per game; %d covers loaded, each %d KB, read in %d ms, decoded in %d ms; %d dropped; %u frames without the middle cover",
                         SDL_AtomicGet(&gStepMs), n, kb / (n + drop), rd / (n + drop), n ? dec / n : 0, drop, (unsigned) bare);
        frames = slow = worst = worstUp = total = bare = 0;
    }
    lastPos  = pos;
    lastDraw = now;
    calm += ((moving ? 0 : 1) - calm) * (moving ? 0.3f : 0.05f);
    static int lastSel = -1;
    static Uint32 selAt;
    if (sel != lastSel) {
        const int games = abs(sel - lastSel), step = (int) (now - selAt) / (games ? games : 1);
        SDL_AtomicSet(&gDir, sel > lastSel ? 1 : -1);
        SDL_AtomicSet(&gStepMs, step < 1 ? 1 : step > 1000 ? 1000 : step);
        lastSel = sel;
        selAt   = now;
    }
    const int st = SDL_AtomicGet(&gCase[sel].state);
    if (moving && (st == 0 || st == 1)) bare++; // the middle case has no cover yet
    SDL_AtomicSet(&gMoving, moving);
    SDL_AtomicSet(&gSel, sel);
    start();
    upload(ren, sel, 6);
    if (SDL_GetTicks() - now > worstUp) worstUp = SDL_GetTicks() - now;
    if (!big) big = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, 2560, 1440);
    if (!big) return;
    SDL_SetTextureBlendMode(big, SDL_BLENDMODE_BLEND);
    SDL_Texture *screen = SDL_GetRenderTarget(ren);
    SDL_SetRenderTarget(ren, big);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 0);
    SDL_RenderClear(ren);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    float t = 0;
    if (gPlaying) {
        static Uint32 last;
        Uint32 now = SDL_GetTicks();
        t = (now - gT0) / 1000.0f;
        float dt = last && now > last ? (now - last) / 1000.0f : 0;
        last = now;
        gSpinAngle += 24 * ease01((t - 0.6f) / 0.8f) * dt;
        if (t > 2.35f) gDone = 1;
    }
    for (int d = NEAR; d >= 0; d--)
        for (int s = -1; s <= 1; s += 2) {
            int i = sel + s * d;
            if ((!d && s > 0) || i < 0 || i >= gCount) continue;
            if (fabsf(i - pos) > 3.4f) continue; // off the screen
            float off = i - pos, k = off < -1 ? -1 : off > 1 ? 1 : off;
            float sway = 0.5f * sinf(SDL_GetTicks() / 1100.0f) * (1 - fabsf(k)) * calm;
            float yaw = sway - 0.7f * k, cx = (off * 0.55f + k * 0.3f) * SPREAD;
            aOpen = aLift = aSpin = 0; aAlpha = aDiscAlpha = 1;
            if (gPlaying && i == sel) {
                aOpen = ease01(t / 0.9f); aLift = ease01((t - 0.75f) / 0.7f); aSpin = gSpinAngle;
                aAlpha = 1 - ease01((t - 1.55f) / 0.5f); aDiscAlpha = 1 - ease01((t - 2.0f) / 0.3f);
                yaw *= 1 - aOpen; cx += 0.36f * aOpen;
            } else if (gPlaying) aAlpha = 1 - 0.85f * ease01(t / 0.6f);
            drawCase(ren, &gCase[i], yaw, cx, 2.0f + fabsf(k) * 0.8f);
        }
    aOpen = aLift = aSpin = 0; aAlpha = aDiscAlpha = 1;
    gShown = 1;
    SDL_SetRenderTarget(ren, screen);
    SDL_RenderCopy(ren, big, NULL, NULL);
}

void carouselPlay(int sel) { gPlaying = 1; gDone = 0; gSpinAngle = 0; gT0 = SDL_GetTicks(); }
int carouselPlaying(void) { return gPlaying; }
int carouselDone(void) { return gDone; }
void carouselSkip(void) { if (gPlaying) gDone = 1; }
void carouselReset(void) { gPlaying = gDone = 0; }

void carouselPrepare(SDL_Renderer *ren, int sel) { upload(ren, sel, 25); }

// 1 once the cases around the selection each have their cover (or are known to have none)
int carouselReadyAround(int sel, int radius) {
    for (int i = sel - radius; i <= sel + radius; i++) {
        if (i < 0 || i >= gCount) continue;
        int st = SDL_AtomicGet(&gCase[i].state);
        if (st == 0 || st == 1) return 0;
    }
    return 1;
}
