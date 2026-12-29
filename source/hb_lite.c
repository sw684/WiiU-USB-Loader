// The few HarfBuzz functions SDL2_ttf calls, without HarfBuzz: one glyph per character, left to right, with kerning.
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_ADVANCES_H
#include <stdlib.h>
#include <string.h>
#include <hb.h>

struct hb_font_t { FT_Face face; int flags; };
struct hb_buffer_t { hb_glyph_info_t *info; hb_glyph_position_t *pos; unsigned n, room; };

void hb_version(unsigned *a, unsigned *b, unsigned *c) { *a = HB_VERSION_MAJOR; *b = HB_VERSION_MINOR; *c = HB_VERSION_MICRO; }
hb_font_t *hb_ft_font_create(FT_Face face, hb_destroy_func_t destroy) {
    hb_font_t *f = calloc(1, sizeof *f);
    if (f) f->face = face;
    return f;
}
void hb_ft_font_changed(hb_font_t *f) {}
void hb_ft_font_set_load_flags(hb_font_t *f, int flags) { f->flags = flags; }
void hb_font_destroy(hb_font_t *f) { free(f); }
hb_buffer_t *hb_buffer_create(void) { return calloc(1, sizeof(hb_buffer_t)); }
void hb_buffer_destroy(hb_buffer_t *b) {
    if (!b) return;
    free(b->info);
    free(b->pos);
    free(b);
}
void hb_buffer_set_direction(hb_buffer_t *b, hb_direction_t d) {}
void hb_buffer_set_script(hb_buffer_t *b, hb_script_t s) {}
hb_glyph_info_t *hb_buffer_get_glyph_infos(hb_buffer_t *b, unsigned *n) { if (n) *n = b->n; return b->info; }
hb_glyph_position_t *hb_buffer_get_glyph_positions(hb_buffer_t *b, unsigned *n) { if (n) *n = b->n; return b->pos; }

void hb_buffer_add_utf8(hb_buffer_t *b, const char *text, int len, unsigned from, int count) {
    if (len < 0) len = (int) strlen(text);
    int end = count < 0 ? len : (int) from + count;
    b->info = calloc(end - from + 1, sizeof *b->info); // one character is at least one byte
    b->pos  = calloc(end - from + 1, sizeof *b->pos);
    b->n    = 0;
    if (!b->info || !b->pos) return;
    for (int i = (int) from; i < end;) {
        unsigned char c = (unsigned char) text[i];
        int more        = c >= 0xF0 && c < 0xF8 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        uint32_t u      = c < 0x80 ? c : more ? c & (0x3Fu >> more) : 0xFFFD;
        int at          = i++;
        if (c >= 0xF8) more = 0, u = 0xFFFD;
        for (; more; more--, i++) {
            if (i >= end || ((unsigned char) text[i] & 0xC0) != 0x80) { u = 0xFFFD; break; }
            u = u << 6 | ((unsigned char) text[i] & 0x3F);
        }
        b->info[b->n].codepoint = u;
        b->info[b->n++].cluster = (uint32_t) at;
    }
}
void hb_shape(hb_font_t *f, hb_buffer_t *b, const hb_feature_t *features, unsigned count) {
    for (unsigned i = 0; i < b->n; i++) {
        FT_Fixed advance = 0;
        FT_UInt g        = FT_Get_Char_Index(f->face, b->info[i].codepoint);
        FT_Get_Advance(f->face, g, f->flags, &advance);
        b->info[i].codepoint = g;
        b->pos[i].x_advance  = (int) ((advance + (1 << 9)) >> 10);
        FT_Vector k;
        if (i && FT_HAS_KERNING(f->face) && !FT_Get_Kerning(f->face, b->info[i - 1].codepoint, g, FT_KERNING_DEFAULT, &k)) b->pos[i - 1].x_advance += (int) k.x;
    }
}
