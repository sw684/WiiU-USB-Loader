#include "carousel.h"
#include "default_disc_png.h" // data/default_disc.png, built into the app
#include <SDL2/SDL_image.h>
#include <curl/curl.h>
#include <whb/log.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

#define COVERS "fs:/vol/external01/wiiu/usbloader/covers"
#define NEAR 4    // cases drawn either side of the selection
#define KEEP 8     // covers held in memory either side of the selection (about 17 in all)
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
    int prefetched, prefetching; // download thread only: art fetched ahead of time, kept on the SD card not in memory
} Case;

static Case *gCase;
static int gCount;
static SDL_atomic_t gSel, gQuit;
static SDL_Thread *gThread;

static void start(void);
void carouselInit(int count) {
    gCase  = calloc(count ? count : 1, sizeof(Case));
    gCount = gCase ? count : 0;
    curl_global_init(CURL_GLOBAL_DEFAULT);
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

// Returns 0 on success, 1 if the server has no such file, -1 on any other failure
static int fetch(const char *url, const char *path) {
    char tmp[256];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    CURL *c = f ? curl_easy_init() : NULL;
    if (!c) { if (f) fclose(f); return -1; }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "WiiU-USB-Loader");
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 90L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, quitting);
    CURLcode res = curl_easy_perform(c);
    long code    = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);
    int closed = fclose(f);
    if (res == CURLE_OK && !closed && !rename(tmp, path)) return 0;
    remove(tmp);
    return code == 404 ? 1 : -1;
}

static void ready(Case *g, SDL_Surface *img) {
    g->ready = img;
    g->front = img->w < img->h; // a full wrap is wider than it is tall
    SDL_AtomicSet(&g->state, 1);
}

// Decodes and shrinks an image once, and saves the result so later launches only have to read it
static int decode(Case *g, const char *path) {
    SDL_Surface *img = IMG_Load(path);
    if (!img) return 0;
    SDL_Surface *src = SDL_ConvertSurfaceFormat(img, SDL_PIXELFORMAT_RGBA32, 0);
    SDL_FreeSurface(img);
    if (!src) return 0;
    int maxW = src->w < src->h ? 512 : 1024;
    if (src->w > maxW) {
        SDL_Surface *out = SDL_CreateRGBSurfaceWithFormat(0, maxW, src->h * maxW / src->w, 32, SDL_PIXELFORMAT_RGBA32);
        if (out && !SDL_SoftStretchLinear(src, NULL, out, NULL)) { SDL_FreeSurface(src); src = out; }
        else SDL_FreeSurface(out);
    }
    SDL_Surface *small = SDL_ConvertSurfaceFormat(src, SDL_PIXELFORMAT_RGB24, 0);
    SDL_FreeSurface(src);
    if (!small) return 0;
    char bmp[200], tmp[210];
    snprintf(bmp, sizeof bmp, COVERS "/%s.bmp", g->id);
    snprintf(tmp, sizeof tmp, "%s.tmp", bmp);
    if (SDL_SaveBMP(small, tmp) || rename(tmp, bmp)) remove(tmp);
    if (g->prefetching) { // only wanted on the SD card for now
        SDL_FreeSurface(small);
        return 1;
    }
    ready(g, small);
    return 1;
}

// Reads the whole file with one big read (much faster from the SD card than row by row)
static SDL_Surface *loadBmp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    SDL_Surface *img = NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *buf = size > 0 ? malloc(size) : NULL;
    if (buf && fread(buf, 1, size, f) == (size_t) size) img = SDL_LoadBMP_RW(SDL_RWFromConstMem(buf, (int) size), 1);
    free(buf);
    fclose(f);
    return img;
}

static void getCover(Case *g);

// Saves a cover to the SD card without keeping it in memory
static void prefetchCover(Case *g) {
    char p[200];
    struct stat st;
    g->prefetched = 1;
    snprintf(p, sizeof p, COVERS "/%s.bmp", g->id);
    if (!g->id[0] || !stat(p, &st)) return; // nothing to fetch, or already saved
    g->prefetching = 1;
    getCover(g);
    g->prefetching = 0;
}

static void getCover(Case *g) {
    char path[200], front[200], url[200], alt[8], four[8], alt4[8], none[200];
    struct stat st;
    snprintf(path, sizeof path, COVERS "/%s.bmp", g->id);
    SDL_Surface *saved = loadBmp(path);
    if (saved) { ready(g, saved); return; }
    snprintf(four, sizeof four, "%.4s", g->id);
    // Art already on the card, including files added by hand under the 6 or 4 character ID
    const char *names[] = {g->id, four}, *ends[] = {"-hq", "-f2", ""};
    for (int n = 0; n < 2 && g->id[0]; n++)
        for (int e = 0; e < 3; e++) {
            snprintf(path, sizeof path, COVERS "/%s%s.jpg", names[n], ends[e]);
            if (!stat(path, &st) && decode(g, path)) return;
        }
    snprintf(none, sizeof none, COVERS "/%s.none", g->id);
    if (!stat(none, &st)) { SDL_AtomicSet(&g->state, 2); return; } // searched before, nothing there
    snprintf(path, sizeof path, COVERS "/%s-hq.jpg", g->id);
    snprintf(front, sizeof front, COVERS "/%s-f2.jpg", g->id);
    const char *region = "EN";
    switch (g->id[0] ? g->id[3] : 0) {
        case 'E': region = "US"; break;
        case 'J': region = "JA"; break;
        case 'D': region = "DE"; break;
        case 'F': region = "FR"; break;
        case 'S': region = "ES"; break;
        case 'I': region = "IT"; break;
    }
    // The same game's ID in the other main region, in case only that one has art
    snprintf(alt, sizeof alt, "%s", g->id);
    if (alt[0]) alt[3] = alt[3] == 'E' ? 'P' : 'E';
    snprintf(alt4, sizeof alt4, "%.4s", alt);
    // eShop games are listed under 4 characters
    const char *ids[] = {g->id, alt, four, alt4};
    const char *try[] = {region, "US", "EN", "JA", "FR", "DE", "ES", "IT", "AU"};
    const char *size[] = {"coverfullHQ", "coverfull", "coverHQ", "coverM", "cover"};
    for (int full = 1; full >= 0; full--)
        for (int n = 0; n < 4 && g->id[0]; n++)
            for (int i = 0; i < (n < 2 ? 9 : 3); i++)
                for (int k = full ? 0 : 2; k < (full ? 2 : 5); k++) {
                    if (SDL_AtomicGet(&gQuit)) return;
                    snprintf(url, sizeof url, "http://art.gametdb.com/wiiu/%s/%s/%s.jpg", size[k], try[i], ids[n]);
                    const char *file = full ? path : front;
                    int r = fetch(url, file);
                    if (r == 0) {
                        if (decode(g, file)) return;
                        WHBLogPrintf("[covers] couldn't decode %s", url);
                        remove(file);
                    } else if (r < 0) {
                        WHBLogPrintf("[covers] %s failed, attempt %d: %s", g->id, g->errors + 1, url);
                        if (++g->errors >= 3) SDL_AtomicSet(&g->state, 2);
                        SDL_Delay(500);
                        return;
                    }
                }
    WHBLogPrintf("[covers] no art found for '%s'", g->id);
    FILE *mark = g->id[0] ? fopen(none, "wb") : NULL;
    if (mark) fclose(mark);
    SDL_AtomicSet(&g->state, 2);
}

static int worker(void *unused);

// ---- disc art: wiiu/disc/<region>/<ID>.png on GameTDB, kept as the original PNG on the SD card

static int decodeDisc(Case *g, const char *path) {
    SDL_Surface *img = IMG_Load(path);
    if (!img) return 0;
    SDL_Surface *src = SDL_ConvertSurfaceFormat(img, SDL_PIXELFORMAT_RGBA32, 0);
    SDL_FreeSurface(img);
    if (!src) return 0;
    if (src->w > 400) {
        SDL_Surface *out = SDL_CreateRGBSurfaceWithFormat(0, 400, src->h * 400 / src->w, 32, SDL_PIXELFORMAT_RGBA32);
        if (out && !SDL_SoftStretchLinear(src, NULL, out, NULL)) { SDL_FreeSurface(src); src = out; }
        else SDL_FreeSurface(out);
    }
    g->dready = src;
    SDL_AtomicSet(&g->dstate, 1);
    return 1;
}

static void getDisc(Case *g) {
    char path[200], none[200], url[200], alt[8];
    struct stat st;
    if (!g->id[0]) { SDL_AtomicSet(&g->dstate, 2); return; }
    snprintf(path, sizeof path, COVERS "/%s-disc.png", g->id);
    snprintf(none, sizeof none, COVERS "/%s-disc.none", g->id);
    if (!stat(path, &st)) { if (decodeDisc(g, path)) return; remove(path); }
    if (!stat(none, &st)) { SDL_AtomicSet(&g->dstate, 2); return; }
    const char *region = "EN";
    switch (g->id[3]) {
        case 'E': region = "US"; break;
        case 'J': region = "JA"; break;
        case 'D': region = "DE"; break;
        case 'F': region = "FR"; break;
        case 'S': region = "ES"; break;
        case 'I': region = "IT"; break;
    }
    snprintf(alt, sizeof alt, "%s", g->id);
    alt[3] = alt[3] == 'E' ? 'P' : 'E';
    const char *ids[] = {g->id, alt}, *try[] = {region, "US", "EN", "JA", "FR", "DE", "ES", "IT", "AU"};
    for (int n = 0; n < 2; n++)
        for (int i = 0; i < 9; i++) {
            if (SDL_AtomicGet(&gQuit)) return;
            snprintf(url, sizeof url, "http://art.gametdb.com/wiiu/disc/%s/%s.png", try[i], ids[n]);
            int r = fetch(url, path);
            if (r == 0) {
                if (decodeDisc(g, path)) return;
                remove(path);
            } else if (r < 0) {
                WHBLogPrintf("[covers] disc %s failed, attempt %d: %s", g->id, g->derrors + 1, url);
                if (++g->derrors >= 3) SDL_AtomicSet(&g->dstate, 2);
                SDL_Delay(500);
                return;
            }
        }
    WHBLogPrintf("[covers] no disc art found for '%s'", g->id);
    FILE *mark = fopen(none, "wb");
    if (mark) fclose(mark);
    SDL_AtomicSet(&g->dstate, 2);
}
static void start(void) {
    if (gThread) return;
    SDL_AtomicSet(&gQuit, 0);
    gThread = SDL_CreateThread(worker, "covers", NULL);
}

static int worker(void *unused) {
    mkdir("fs:/vol/external01/wiiu/usbloader", 0777);
    mkdir(COVERS, 0777);
    while (!SDL_AtomicGet(&gQuit)) {
        Case *next = NULL;
        int sel    = SDL_AtomicGet(&gSel);
        for (int d = 0; d <= KEEP && !next; d++)
            for (int s = -1; s <= 1 && !next; s += 2) {
                int i = sel + s * d;
                if (i >= 0 && i < gCount && !SDL_AtomicGet(&gCase[i].state)) next = &gCase[i];
            }
        if (next) { getCover(next); continue; }
        // covers are done: fetch the disc art for the selection and its neighbours
        Case *disc = NULL;
        for (int d = 0; d <= 2 && !disc; d++)
            for (int s = -1; s <= 1 && !disc; s += 2) {
                int i = sel + s * d;
                if (i >= 0 && i < gCount && !SDL_AtomicGet(&gCase[i].dstate)) disc = &gCase[i];
            }
        if (disc) { getDisc(disc); continue; }
        // nothing urgent: save covers a little further out, ready for when the selection gets there
        Case *far = NULL;
        for (int d = KEEP + 1; d <= PREFETCH && !far; d++)
            for (int s = -1; s <= 1 && !far; s += 2) {
                int i = sel + s * d;
                if (i >= 0 && i < gCount && !gCase[i].prefetched && !SDL_AtomicGet(&gCase[i].state)) far = &gCase[i];
            }
        if (far) prefetchCover(far);
        else SDL_Delay(50);
    }
    return 0;
}

void carouselStop(void) {
    if (!gThread) return;
    SDL_AtomicSet(&gQuit, 1);
    SDL_WaitThread(gThread, NULL);
    gThread = NULL;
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
            p->position.x  = 2 * (640 + 1000 * X / Z); // drawn at twice the size, then shrunk
            p->position.y  = 2 * (350 - 1000 * y / Z);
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
            p->position.x = 2 * (640 + 1000 * X / Z);
            p->position.y = 2 * (350 - 1000 * y / Z);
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
    out->x = 2 * (640 + 1000 * X / Z);
    out->y = 2 * (350 - 1000 * ly / Z);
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
    SDL_Surface *pic = IMG_Load_RW(SDL_RWFromConstMem(default_disc_png, (int) default_disc_png_size), 1);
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
        if (abs(i - sel) > 2 && ds == 3) {
            SDL_DestroyTexture(g->disc);
            g->disc = NULL;
            SDL_AtomicSet(&g->dstate, 0);
        } else if (ds == 1) {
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

void carouselDraw(SDL_Renderer *ren, int sel) {
    static float pos;
    static SDL_Texture *big;
    if (!gCount) return;
    SDL_AtomicSet(&gSel, sel);
    start();
    upload(ren, sel, 6);
    if (!big) big = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, 2560, 1440);
    if (!big) return;
    SDL_SetTextureBlendMode(big, SDL_BLENDMODE_BLEND);
    SDL_Texture *screen = SDL_GetRenderTarget(ren);
    SDL_SetRenderTarget(ren, big);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 0);
    SDL_RenderClear(ren);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    if (fabsf(sel - pos) > NEAR) pos = sel;
    pos += (sel - pos) * 0.18f;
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
    for (int d = 3; d >= 0; d--)
        for (int s = -1; s <= 1; s += 2) {
            int i = sel + s * d;
            if ((!d && s > 0) || i < 0 || i >= gCount) continue;
            float off = i - pos, k = off < -1 ? -1 : off > 1 ? 1 : off;
            float sway = 0.5f * sinf(SDL_GetTicks() / 1100.0f) * (1 - fabsf(k));
            float yaw = sway - 0.7f * k, cx = off * 0.55f + k * 0.3f;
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
