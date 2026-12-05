/* =====================================================================
 *  font_engine.cpp - FreeType + HarfBuzz font engine for NexOS
 * ===================================================================== */

#include "font_engine.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_GLYPH_H
#include FT_OUTLINE_H
#include FT_SIZES_H
#include FT_TRUETYPE_TAGS_H
#include <hb.h>
#include <hb-ft.h>

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>   /* abs()            */
#include <strings.h>  /* strcasecmp()     */

/* ---- Kernel allocators ---------------------------------------------- */
/* memcpy/memset come from <string.h> (size_t prototypes).  Declaring them
 * again with `unsigned int` made every call ambiguous under gcc 16.
 * kmalloc/kfree are `extern "C"` in kernel64.cpp, so the declarations here
 * must be C linkage too or the linker looks for a mangled name that never
 * gets defined. */
extern "C" void* kmalloc(unsigned int size);
extern "C" void  kfree(void* ptr);

/* strcasestr() is declared by glibc's <string.h> (extern "C++" overloads).
 * The underlying C symbol is provided by font_kernel_shim.cpp. */

/* ---- Constants ------------------------------------------------------ */
#define MAX_FACES           32
#define MAX_GLYPH_CACHE     2048
#define MAX_ATLAS_PAGES     16
#define ATLAS_PAGE_SIZE     1024
#define MAX_RUN_GLYPHS      1024

/* ---- Internal types ------------------------------------------------- */

struct CachedGlyph {
    uint32_t key;         /* (face_id << 24) | (glyph_index << 8) | size */
    FT_Face face;
    FT_UInt glyph_index;
    int px;
    GlyphMetrics metrics;
    uint8_t* bitmap;      /* 8-bit alpha, owned by cache */
    int bitmap_w, bitmap_h;
    int lru_prev, lru_next;
};

struct FontFace {
    FT_Face ft_face;
    hb_font_t* hb_font;
    char family[64];
    char style[32];
    int weight;
    int stretch;
    int ref_count;
    int face_id;
};

struct AtlasPage {
    uint8_t* pixels;      /* A8 format */
    int width, height;
    int used_rows;        /* simple shelf packing */
    int current_y;
    int max_row_height;
};

/* ---- Module state --------------------------------------------------- */

static FT_Library g_ft_lib = NULL;
static hb_buffer_t* g_hb_buffer = NULL;

static FontFace g_faces[MAX_FACES];
static int g_face_count = 0;
static int g_next_face_id = 1;

static CachedGlyph g_glyph_cache[MAX_GLYPH_CACHE];
static int g_glyph_count = 0;
static int g_lru_head = -1, g_lru_tail = -1;
static int g_cache_hits = 0, g_cache_misses = 0;

static AtlasPage g_atlas[MAX_ATLAS_PAGES];
static int g_atlas_count = 0;
static int g_current_atlas = -1;

static FontSurface* g_surface = NULL;
static FontDescription g_default_font = { "sans-serif", FONT_WEIGHT_REGULAR, FONT_STYLE_NORMAL, 100 };

static int g_engine_ready = 0;
static char g_font_dir[256] = {0};

/* ---- Helpers -------------------------------------------------------- */

static inline unsigned int hash_str(const char* s) {
    unsigned int h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

static inline unsigned int glyph_key(int face_id, FT_UInt glyph_index, int px) {
    return ((unsigned)face_id << 24) | ((unsigned)glyph_index << 8) | (unsigned)px;
}

static void lru_remove(int idx) {
    int prev = g_glyph_cache[idx].lru_prev;
    int next = g_glyph_cache[idx].lru_next;
    if (prev >= 0) g_glyph_cache[prev].lru_next = next; else g_lru_head = next;
    if (next >= 0) g_glyph_cache[next].lru_prev = prev; else g_lru_tail = prev;
    g_glyph_cache[idx].lru_prev = g_glyph_cache[idx].lru_next = -1;
}

static void lru_push_front(int idx) {
    g_glyph_cache[idx].lru_prev = -1;
    g_glyph_cache[idx].lru_next = g_lru_head;
    if (g_lru_head >= 0) g_glyph_cache[g_lru_head].lru_prev = idx;
    else g_lru_tail = idx;
    g_lru_head = idx;
}

static void lru_touch(int idx) {
    if (idx == g_lru_head) return;
    lru_remove(idx);
    lru_push_front(idx);
}

static void cache_evict_one(void) {
    if (g_lru_tail < 0) return;
    int idx = g_lru_tail;
    if (g_glyph_cache[idx].bitmap) {
        kfree(g_glyph_cache[idx].bitmap);
        g_glyph_cache[idx].bitmap = NULL;
    }
    lru_remove(idx);
    g_glyph_count--;
}

/* ---- Atlas management ----------------------------------------------- */

static int atlas_alloc(int w, int h, int* out_x, int* out_y) {
    if (g_current_atlas < 0 || g_atlas[g_current_atlas].current_y + h > ATLAS_PAGE_SIZE) {
        /* Need new page */
        if (g_atlas_count >= MAX_ATLAS_PAGES) return -1;
        g_current_atlas = g_atlas_count++;
        AtlasPage* pg = &g_atlas[g_current_atlas];
        pg->pixels = (uint8_t*)kmalloc(ATLAS_PAGE_SIZE * ATLAS_PAGE_SIZE);
        if (!pg->pixels) return -1;
        memset(pg->pixels, 0, ATLAS_PAGE_SIZE * ATLAS_PAGE_SIZE);
        pg->width = pg->height = ATLAS_PAGE_SIZE;
        pg->used_rows = 0;
        pg->current_y = 0;
        pg->max_row_height = 0;
    }

    AtlasPage* pg = &g_atlas[g_current_atlas];

    if (w > ATLAS_PAGE_SIZE || h > ATLAS_PAGE_SIZE) return -1;

    if (pg->current_y + h > ATLAS_PAGE_SIZE) return -1; /* shelf full */

    *out_x = 0;
    *out_y = pg->current_y;
    pg->current_y += h;
    if (w > pg->max_row_height) pg->max_row_height = w;
    pg->used_rows++;
    return 0;
}

/* ---- Glyph cache lookup/insert -------------------------------------- */

static CachedGlyph* cache_lookup(unsigned int key) {
    for (int i = 0; i < g_glyph_count; i++) {
        if (g_glyph_cache[i].key == key) {
            g_cache_hits++;
            lru_touch(i);
            return &g_glyph_cache[i];
        }
    }
    g_cache_misses++;
    return NULL;
}

static CachedGlyph* cache_insert(FT_Face face, int face_id, FT_UInt glyph_index, int px) {
    if (g_glyph_count >= MAX_GLYPH_CACHE) cache_evict_one();
    if (g_glyph_count >= MAX_GLYPH_CACHE) return NULL;

    int idx = g_glyph_count++;
    CachedGlyph* cg = &g_glyph_cache[idx];
    cg->key = glyph_key(face_id, glyph_index, px);
    cg->face = face;
    cg->glyph_index = glyph_index;
    cg->px = px;
    cg->bitmap = NULL;
    cg->lru_prev = cg->lru_next = -1;
    lru_push_front(idx);
    return cg;
}

/* ---- Glyph rendering ------------------------------------------------ */

static int render_glyph_to_cache(CachedGlyph* cg) {
    FT_Face face = cg->face;
    FT_UInt glyph_index = cg->glyph_index;
    int px = cg->px;

    FT_Error err = FT_Set_Pixel_Sizes(face, 0, px);
    if (err) return -1;

    /* Load with hinting */
    err = FT_Load_Glyph(face, glyph_index, FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL);
    if (err) return -2;

    FT_GlyphSlot slot = face->glyph;
    if (slot->format != FT_GLYPH_FORMAT_BITMAP) {
        err = FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL);
        if (err) return -3;
    }

    int w = slot->bitmap.width;
    int h = slot->bitmap.rows;
    int pitch = slot->bitmap.pitch;

    if (w == 0 || h == 0) {
        cg->metrics.w = cg->metrics.h = 0;
        cg->metrics.xo = cg->metrics.yo = 0;
        cg->metrics.advance = slot->advance.x >> 6;
        return 0;
    }

    /* Allocate bitmap buffer */
    cg->bitmap = (uint8_t*)kmalloc(w * h);
    if (!cg->bitmap) return -4;

    /* Copy bitmap (handle pitch != width) */
    for (int y = 0; y < h; y++) {
        memcpy(cg->bitmap + y * w, slot->bitmap.buffer + y * pitch, w);
    }

    cg->bitmap_w = w;
    cg->bitmap_h = h;
    cg->metrics.w = w;
    cg->metrics.h = h;
    cg->metrics.xo = slot->bitmap_left;
    cg->metrics.yo = -slot->bitmap_top;  /* FreeType: top is positive up */
    cg->metrics.advance = slot->advance.x >> 6;

    return 0;
}

/* ---- Font matching -------------------------------------------------- */

static int face_match_score(const FontFace* f, const FontDescription* desc) {
    int score = 0;
    if (desc->family && f->family[0]) {
        if (strcasecmp(f->family, desc->family) == 0) score += 1000;
    }
    if (desc->weight > 0) {
        int diff = f->weight - desc->weight;
        if (diff < 0) diff = -diff;
        score -= diff / 10;
    }
    if (desc->style >= 0 && f->style[0]) {
        /* style matching would need parsing */
    }
    return score;
}

/* ---- Public API ----------------------------------------------------- */

int font_engine_init(const char* font_dir) {
    if (g_engine_ready) return 0;
    if (!font_dir) return -1;

    strncpy(g_font_dir, font_dir, sizeof(g_font_dir) - 1);

    /* Initialize FreeType */
    FT_Error err = FT_Init_FreeType(&g_ft_lib);
    if (err) return -2;

    /* Initialize HarfBuzz buffer */
    g_hb_buffer = hb_buffer_create();
    if (!g_hb_buffer) {
        FT_Done_FreeType(g_ft_lib);
        return -3;
    }

    /* Mark the engine ready BEFORE the initial load: font_engine_load_font()
     * refuses to run while g_engine_ready is 0.  Previously the "ready" flag
     * was set after this call, so the default font was always rejected and the
     * engine reported success with zero faces -- FreeType/HarfBuzz never even
     * parsed the TTF. */
    g_engine_ready = 1;

    /* Set up default font if available */
    char default_path[512];
    snprintf(default_path, sizeof(default_path), "%s/msyh.ttf", font_dir);
    font_engine_load_font(default_path);

    return 0;
}

int font_engine_ready(void) { return g_engine_ready; }

void font_engine_set_default(const FontDescription* desc) {
    if (desc) g_default_font = *desc;
}

int font_engine_load_font(const char* path) {
    if (!g_engine_ready) return -1;
    if (g_face_count >= MAX_FACES) return -2;

    FT_Face face;
    FT_Error err = FT_New_Face(g_ft_lib, path, 0, &face);
    if (err) return -3;

    /* Get family/style from font */
    FontFace* ff = &g_faces[g_face_count];
    ff->ft_face = face;
    ff->face_id = g_next_face_id++;
    ff->ref_count = 1;

    if (face->family_name) {
        strncpy(ff->family, face->family_name, sizeof(ff->family) - 1);
    } else {
        snprintf(ff->family, sizeof(ff->family), "Font%d", ff->face_id);
    }

    if (face->style_name) {
        strncpy(ff->style, face->style_name, sizeof(ff->style) - 1);
    } else {
        strcpy(ff->style, "Regular");
    }

    /* Weight from OS/2 table if available, else infer from style name */
    ff->weight = FONT_WEIGHT_REGULAR;
    if (strcasestr(ff->style, "Bold")) ff->weight = FONT_WEIGHT_BOLD;
    else if (strcasestr(ff->style, "Light")) ff->weight = FONT_WEIGHT_LIGHT;
    else if (strcasestr(ff->style, "Medium")) ff->weight = FONT_WEIGHT_MEDIUM;
    else if (strcasestr(ff->style, "Black")) ff->weight = FONT_WEIGHT_BLACK;
    else if (strcasestr(ff->style, "Thin")) ff->weight = FONT_WEIGHT_THIN;

    ff->stretch = 100;

    /* Create HarfBuzz font */
    ff->hb_font = hb_ft_font_create(face, NULL);
    if (!ff->hb_font) {
        FT_Done_Face(face);
        return -4;
    }

    g_face_count++;
    return 0;
}

ShapedRun* font_engine_shape(const char* text, int len, int px,
                             const FontDescription* font, int flags) {
    if (!g_engine_ready) return NULL;
    if (!text || len <= 0 || px <= 0) return NULL;

    /* Select font face */
    FontFace* ff = NULL;
    if (font && font->family[0]) {
        int best = -1, best_score = -10000;
        for (int i = 0; i < g_face_count; i++) {
            int score = face_match_score(&g_faces[i], font);
            if (score > best_score) { best_score = score; best = i; }
        }
        if (best >= 0) ff = &g_faces[best];
    }
    if (!ff && g_face_count > 0) ff = &g_faces[0];
    if (!ff) return NULL;

    /* Configure HarfBuzz buffer */
    hb_buffer_reset(g_hb_buffer);
    hb_buffer_add_utf8(g_hb_buffer, text, len, 0, len);
    hb_buffer_guess_segment_properties(g_hb_buffer);

    if (flags & FONT_FLAG_RTL) hb_buffer_set_direction(g_hb_buffer, HB_DIRECTION_RTL);
    if (flags & FONT_FLAG_VERTICAL) hb_buffer_set_direction(g_hb_buffer, HB_DIRECTION_TTB);

    /* Shape */
    hb_shape(ff->hb_font, g_hb_buffer, NULL, 0);

    /* Extract glyph info */
    unsigned int glyph_count = hb_buffer_get_length(g_hb_buffer);
    if (glyph_count == 0) return NULL;
    if (glyph_count > MAX_RUN_GLYPHS) glyph_count = MAX_RUN_GLYPHS;

    static ShapedRun run;
    static GlyphInfo glyphs[MAX_RUN_GLYPHS];
    run.glyphs = glyphs;
    run.num_glyphs = glyph_count;

    hb_glyph_info_t* info = hb_buffer_get_glyph_infos(g_hb_buffer, NULL);
    hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(g_hb_buffer, NULL);

    int total_w = 0, max_h = 0;
    int pen_x = 0, pen_y = 0;

    for (unsigned i = 0; i < glyph_count; i++) {
        GlyphInfo* gi = &glyphs[i];
        gi->codepoint = info[i].codepoint;
        gi->cluster = info[i].cluster;
        gi->x_offset = pen_x + (pos[i].x_offset >> 6);
        gi->y_offset = pen_y - (pos[i].y_offset >> 6);  /* HB y is up */

        /* Get glyph metrics from cache or render */
        unsigned int key = glyph_key(ff->face_id, info[i].codepoint, px);
        CachedGlyph* cg = cache_lookup(key);
        if (!cg) {
            cg = cache_insert(ff->ft_face, ff->face_id, info[i].codepoint, px);
            if (cg) render_glyph_to_cache(cg);
        }
        if (cg) {
            gi->metrics = cg->metrics;
        } else {
            gi->metrics.w = gi->metrics.h = 0;
            gi->metrics.xo = gi->metrics.yo = 0;
            gi->metrics.advance = pos[i].x_advance >> 6;
        }

        pen_x += pos[i].x_advance >> 6;
        pen_y += pos[i].y_advance >> 6;

        if (gi->x_offset + gi->metrics.w > total_w) total_w = gi->x_offset + gi->metrics.w;
        if (gi->y_offset + gi->metrics.h > max_h) max_h = gi->y_offset + gi->metrics.h;
    }

    run.width = total_w;
    run.height = max_h;
    run.direction = (flags & FONT_FLAG_RTL) ? 1 : 0;
    run.script = hb_buffer_get_script(g_hb_buffer);
    run.language = 0;  /* would need language tag */

    return &run;
}

ShapedRun* font_engine_fallback_run(void) {
    static ShapedRun run;
    static GlyphInfo glyphs[1];
    run.glyphs = glyphs;
    run.num_glyphs = 0;
    run.width = run.height = 0;
    return &run;
}

int font_engine_measure(const char* text, int len, int px,
                        const FontDescription* font, int flags,
                        int* out_width, int* out_height) {
    ShapedRun* run = font_engine_shape(text, len, px, font, flags);
    if (!run) return -1;
    if (out_width) *out_width = run->width;
    if (out_height) *out_height = run->height;
    return 0;
}

int font_engine_line_metrics(int px, const FontDescription* font,
                             int* ascent, int* descent, int* leading) {
    if (!g_engine_ready) return -1;

    FontFace* ff = g_face_count > 0 ? &g_faces[0] : NULL;
    if (!ff) return -2;

    FT_Error err = FT_Set_Pixel_Sizes(ff->ft_face, 0, px);
    if (err) return -3;

    if (ascent) *ascent = ff->ft_face->size->metrics.ascender >> 6;
    if (descent) *descent = - (ff->ft_face->size->metrics.descender >> 6);
    if (leading) *leading = (ff->ft_face->size->metrics.height >> 6) - (*ascent + *descent);

    return 0;
}

void font_engine_set_surface(const FontSurface* surf) {
    g_surface = (FontSurface*)surf;
}

void font_engine_draw_run(const ShapedRun* run, int x, int y, uint32_t color) {
    if (!g_surface || !g_surface->pixels || !run) return;
    if (run->num_glyphs == 0) return;

    int surf_w = g_surface->width;
    int surf_h = g_surface->height;
    int stride = g_surface->stride ? g_surface->stride : surf_w * 4;
    uint32_t* pixels = (uint32_t*)g_surface->pixels;

    int cr = (color >> 16) & 0xFF;
    int gc = (color >> 8) & 0xFF;   /* was `cg`, shadowed by CachedGlyph* below */
    int cb = color & 0xFF;
    int ca = (color >> 24) & 0xFF;
    if (ca == 0) ca = 255;

    for (int i = 0; i < run->num_glyphs; i++) {
        const GlyphInfo* gi = &run->glyphs[i];

        /* Find cached glyph */
        FontFace* ff = g_face_count > 0 ? &g_faces[0] : NULL;
        if (!ff) continue;
        unsigned int key = glyph_key(ff->face_id, gi->codepoint, 0);  /* px in key */
        CachedGlyph* cg = cache_lookup(key);
        if (!cg || !cg->bitmap) continue;

        int gx = x + gi->x_offset + gi->metrics.xo;
        int gy = y + gi->y_offset + gi->metrics.yo;
        int gw = gi->metrics.w;
        int gh = gi->metrics.h;

        /* Clip to surface */
        if (gx >= surf_w || gy >= surf_h) continue;
        if (gx + gw <= 0 || gy + gh <= 0) continue;

        int sx = 0, sy = 0, sw = gw, sh = gh;
        int dx = gx, dy = gy;

        if (dx < 0) { sx = -dx; sw += dx; dx = 0; }
        if (dy < 0) { sy = -dy; sh += dy; dy = 0; }
        if (dx + sw > surf_w) sw = surf_w - dx;
        if (dy + sh > surf_h) sh = surf_h - dy;
        if (sw <= 0 || sh <= 0) continue;

        /* Alpha blend */
        for (int ry = 0; ry < sh; ry++) {
            uint32_t* dst = pixels + (dy + ry) * (stride / 4) + dx;
            const uint8_t* src = cg->bitmap + (sy + ry) * gw + sx;
            for (int rx = 0; rx < sw; rx++) {
                int a = src[rx];
                if (a == 0) continue;
                if (a >= 255) {
                    dst[rx] = color;
                } else {
                    int ia = a * ca / 255;
                    uint32_t bg = dst[rx];
                    int br = (bg >> 16) & 0xFF;
                    int bg_ = (bg >> 8) & 0xFF;
                    int bb = bg & 0xFF;
                    int r = (br * (255 - ia) + cr * ia) / 255;
                    int g = (bg_ * (255 - ia) + gc * ia) / 255;
                    int b = (bb * (255 - ia) + cb * ia) / 255;
                    dst[rx] = (uint32_t)(r << 16) | (g << 8) | b;
                }
            }
        }
    }
}

int font_engine_draw_text(const char* text, int len, int x, int y,
                          uint32_t color, int px,
                          const FontDescription* font, int flags) {
    ShapedRun* run = font_engine_shape(text, len, px, font, flags);
    if (!run) return -1;
    font_engine_draw_run(run, x, y, color);
    return run->width;
}

int font_engine_list_families(char* buf, int bufsize) {
    if (!buf || bufsize <= 0) return -1;
    buf[0] = 0;
    int pos = 0;
    for (int i = 0; i < g_face_count; i++) {
        int n = strlen(g_faces[i].family);
        if (pos + n + 1 >= bufsize) break;
        memcpy(buf + pos, g_faces[i].family, n);
        pos += n;
        buf[pos++] = '\n';
    }
    buf[pos] = 0;
    return pos;
}

int font_engine_match_font(const FontDescription* desc, FontDescription* out_match) {
    if (!desc || !out_match) return -1;
    if (!g_face_count) return -2;

    int best = -1, best_score = -10000;
    for (int i = 0; i < g_face_count; i++) {
        int score = face_match_score(&g_faces[i], desc);
        if (score > best_score) { best_score = score; best = i; }
    }
    if (best < 0) return -3;

    FontFace* ff = &g_faces[best];
    strncpy(out_match->family, ff->family, 63);
    out_match->weight = ff->weight;
    out_match->style = FONT_STYLE_NORMAL;
    out_match->stretch = ff->stretch;
    return 0;
}

void font_engine_get_stats(FontEngineStats* stats) {
    if (!stats) return;
    stats->face_count = g_face_count;
    stats->glyph_count = g_glyph_count;
    stats->atlas_pages = g_atlas_count;
    stats->cache_bytes = 0;
    for (int i = 0; i < g_glyph_count; i++) {
        if (g_glyph_cache[i].bitmap) stats->cache_bytes += g_glyph_cache[i].metrics.w * g_glyph_cache[i].metrics.h;
    }
    stats->hits = g_cache_hits;
    stats->misses = g_cache_misses;
}

void font_engine_shutdown(void) {
    if (!g_engine_ready) return;

    for (int i = 0; i < g_glyph_count; i++) {
        if (g_glyph_cache[i].bitmap) kfree(g_glyph_cache[i].bitmap);
    }
    g_glyph_count = 0;

    for (int i = 0; i < g_atlas_count; i++) {
        if (g_atlas[i].pixels) kfree(g_atlas[i].pixels);
    }
    g_atlas_count = 0;

    for (int i = 0; i < g_face_count; i++) {
        if (g_faces[i].hb_font) hb_font_destroy(g_faces[i].hb_font);
        if (g_faces[i].ft_face) FT_Done_Face(g_faces[i].ft_face);
    }
    g_face_count = 0;

    if (g_hb_buffer) hb_buffer_destroy(g_hb_buffer);
    if (g_ft_lib) FT_Done_FreeType(g_ft_lib);

    g_engine_ready = 0;
}

/* ---- Backward compatibility shims for existing code ----------------- */
/*  gui_legacy.cpp / gfx_draw.inc still call the font_vec.c API
 *  (vec_init/ready/glyph/advance/set_dpr/last_err).  These are the *only*
 *  definitions of those symbols now: kernel64.cpp used to forward them to
 *  fontvec.drv, but that made the FreeType+HarfBuzz engine dead code -- the
 *  GUI kept rasterising through stb_truetype and the baked bitmap fonts.
 *
 *  IMPORTANT: these must have C linkage.  They were previously declared
 *  without extern "C" here (C++ mangled names), so the C definitions in
 *  kernel64.cpp shadowed them and nothing ever reached this file.
 *
 *  A single codepoint has no shaping to do, so use FreeType's charmap +
 *  glyph slot directly.  font_engine_shape() would also work for ASCII but
 *  it parses the codepoint as UTF-8, which is wrong for U+0080 and above. */

static CachedGlyph* engine_glyph_for(uint32_t cp, int px) {
    if (!g_engine_ready || g_face_count <= 0) return NULL;

    FontFace* ff = &g_faces[0];
    FT_UInt glyph_index = FT_Get_Char_Index(ff->ft_face, cp);
    if (!glyph_index) return NULL;

    unsigned int key = glyph_key(ff->face_id, glyph_index, px);
    CachedGlyph* cg = cache_lookup(key);
    if (!cg) {
        cg = cache_insert(ff->ft_face, ff->face_id, glyph_index, px);
        if (cg) render_glyph_to_cache(cg);
    }
    return cg;
}

extern "C" const uint8_t* vec_glyph(uint32_t cp, int px,
                                    int* w, int* h, int* xoff, int* yoff) {
    CachedGlyph* cg = engine_glyph_for(cp, px);
    if (!cg || !cg->bitmap) {
        if (w) *w = 0;
        if (h) *h = 0;
        if (xoff) *xoff = 0;
        if (yoff) *yoff = 0;
        return NULL;
    }
    if (w) *w = cg->metrics.w;
    if (h) *h = cg->metrics.h;
    if (xoff) *xoff = cg->metrics.xo;
    if (yoff) *yoff = cg->metrics.yo;
    return cg->bitmap;
}

extern "C" int vec_advance(uint32_t cp, int px) {
    /* Fast path: the GUI measures every ASCII character of every string on
     * every frame.  Once the engine serves the 16px cell this turned into a
     * linear glyph-cache scan per character (~1M lookups/frame at 1280x720),
     * which cost several fps.  ASCII advances are a pure function of
     * (codepoint, px), so memoise them in a tiny table. */
    static int adv_px = -1;
    static int adv_tab[128];
    if (cp < 128) {
        if (adv_px != px) {
            for (int i = 0; i < 128; i++) adv_tab[i] = -1;
            adv_px = px;
        }
        int cached = adv_tab[cp];
        if (cached >= 0) return cached;
        CachedGlyph* cg = engine_glyph_for(cp, px);
        int adv = (cg && cg->bitmap) ? cg->metrics.advance : 0;
        if (adv <= 0) adv = px * 3 / 5;
        adv_tab[cp] = adv;
        return adv;
    }

    CachedGlyph* cg = engine_glyph_for(cp, px);
    int adv = (cg && cg->bitmap) ? cg->metrics.advance : 0;
    if (adv <= 0) adv = px * 3 / 5;   /* same fallback ratio as the GUI */
    return adv;
}

extern "C" int vec_ready(void) {
    return (g_engine_ready && g_face_count > 0) ? 1 : 0;
}

extern "C" int vec_init(int (*read_file)(int, const char*, uint8_t*, int)) {
    (void)read_file;   /* the engine reads fonts through font_kernel_shim */
    if (g_engine_ready) return 0;
    return font_engine_init(g_font_dir[0] ? g_font_dir : "/fonts");
}

extern "C" void vec_set_dpr(int factor) {
    (void)factor;      /* FreeType renders at the exact pixel size */
}

extern "C" void vec_last_err(int* code, int* got, int* stb) {
    if (code) *code = g_engine_ready ? 0 : -1;
    if (got)  *got  = g_face_count;
    if (stb)  *stb  = 0;
}

/* Boot-time proof that the GUI is actually being served by this engine,
 * not by the baked bitmap fonts.  Reported once from the FPS block. */
extern "C" void font_engine_glyph_stats(int* glyphs, int* hits,
                                        int* misses, int* atlas_pages) {
    if (glyphs) *glyphs = g_glyph_count;
    if (hits) *hits = g_cache_hits;
    if (misses) *misses = g_cache_misses;
    if (atlas_pages) *atlas_pages = g_atlas_count;
}