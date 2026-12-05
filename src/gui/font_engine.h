#ifndef FONT_ENGINE_H
#define FONT_ENGINE_H

#include <stdint.h>
#include <stddef.h>

/* =====================================================================
 *  font_engine.h - Unified vector font engine for NexOS
 *  Replaces font_vec.c + ttf_render.c with FreeType + HarfBuzz
 * =================================================================== */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Public types --------------------------------------------------- */

typedef struct {
    int w, h;           /* bitmap dimensions */
    int xo, yo;         /* left/top bearing (can be negative) */
    int advance;        /* advance width in pixels */
} GlyphMetrics;

typedef struct {
    uint32_t codepoint;
    int cluster;        /* UTF-8 cluster index for selection/hit-test */
    GlyphMetrics metrics;
    int x_offset, y_offset;  /* position offset from pen */
} GlyphInfo;

typedef struct {
    GlyphInfo* glyphs;
    int num_glyphs;
    int width, height;  /* total run dimensions */
    int direction;      /* 0=LTR, 1=RTL, 2=TTB, 3=BTT */
    int script;         /* ISO 15924 script tag (HarfBuzz) */
    int language;       /* language tag (HarfBuzz) */
} ShapedRun;

typedef enum {
    FONT_WEIGHT_THIN       = 100,
    FONT_WEIGHT_EXTRALIGHT = 200,
    FONT_WEIGHT_LIGHT      = 300,
    FONT_WEIGHT_REGULAR    = 400,
    FONT_WEIGHT_MEDIUM     = 500,
    FONT_WEIGHT_SEMIBOLD   = 600,
    FONT_WEIGHT_BOLD       = 700,
    FONT_WEIGHT_EXTRABOLD  = 800,
    FONT_WEIGHT_BLACK      = 900,
} FontWeight;

typedef enum {
    FONT_STYLE_NORMAL  = 0,
    FONT_STYLE_ITALIC  = 1,
    FONT_STYLE_OBLIQUE = 2,
} FontStyle;

typedef struct {
    const char* family;      /* e.g. "sans-serif", "Microsoft YaHei" */
    int weight;              /* FontWeight */
    int style;               /* FontStyle */
    int stretch;             /* 50-200, 100=normal */
} FontDescription;

/* ---- Engine initialization ------------------------------------------ */

/* Initialize font engine with font directory and config file.
 * font_dir: path on MKFS/SFS containing .ttf/.otf files and fonts.conf
 * Returns 0 on success, negative error code on failure. */
int font_engine_init(const char* font_dir);

/* Check if engine is ready */
int font_engine_ready(void);

/* Set default font description (used when family="" in DrawText) */
void font_engine_set_default(const FontDescription* desc);

/* ---- Text shaping --------------------------------------------------- */

/* Shape UTF-8 text into positioned glyphs.
 * text: UTF-8 string (not null-terminated, use len)
 * len: byte length of text
 * px: pixel size (em-height)
 * font: optional font description (NULL = default)
 * flags: FONT_FLAG_RTL, FONT_FLAG_VERTICAL, etc.
 * Returns shaped run (owned by engine, valid until next Shape call) */
#define FONT_FLAG_RTL        0x01
#define FONT_FLAG_VERTICAL   0x02
#define FONT_FLAG_KERNING    0x04
#define FONT_FLAG_LIGATURES  0x08
#define FONT_FLAG_HINTING    0x10
#define FONT_FLAG_SUBPIXEL   0x20

ShapedRun* font_engine_shape(const char* text, int len, int px,
                             const FontDescription* font, int flags);

/* Get fallback run for missing glyphs (always available) */
ShapedRun* font_engine_fallback_run(void);

/* ---- Text measurement ----------------------------------------------- */

/* Measure text without shaping (fast path for layout) */
int font_engine_measure(const char* text, int len, int px,
                        const FontDescription* font, int flags,
                        int* out_width, int* out_height);

/* Get line metrics for a font/size */
int font_engine_line_metrics(int px, const FontDescription* font,
                             int* ascent, int* descent, int* leading);

/* ---- Text rendering ------------------------------------------------- */

/* Surface for rendering (published by GUI) */
typedef struct {
    void* pixels;      /* RGBA8888 or BGRA8888 */
    int width, height;
    int stride;        /* bytes per row (0 = width*4) */
    int format;        /* 0=RGBA, 1=BGRA, 2=RGB565, 3=A8 */
} FontSurface;

/* Set the current render target */
void font_engine_set_surface(const FontSurface* surf);

/* Draw a shaped run at (x,y) with color */
void font_engine_draw_run(const ShapedRun* run, int x, int y, uint32_t color);

/* High-level: shape + draw in one call */
int font_engine_draw_text(const char* text, int len, int x, int y,
                          uint32_t color, int px,
                          const FontDescription* font, int flags);

/* ---- Font management ------------------------------------------------ */

/* Load a font file from disk into the engine */
int font_engine_load_font(const char* path);

/* List available font families */
int font_engine_list_families(char* buf, int bufsize);

/* Find best match for a description */
int font_engine_match_font(const FontDescription* desc,
                           FontDescription* out_match);

/* ---- Cache statistics ----------------------------------------------- */

typedef struct {
    int face_count;
    int glyph_count;
    int atlas_pages;
    int cache_bytes;
    int hits, misses;
} FontEngineStats;

void font_engine_get_stats(FontEngineStats* stats);

/* ---- Cleanup -------------------------------------------------------- */

void font_engine_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* FONT_ENGINE_H */