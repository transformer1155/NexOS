/*
 * ttf_render.h - hardened TrueType text rendering for NexOS (native host).
 *
 * This is an EXTENSION of the GUI pipeline, not a replacement: the existing
 * Graphics::draw_text_* / font_vec.c paths keep working unchanged.  A managed
 * caller reaches this module through Gfx.TextTtf -> MFormsHost::text_ttf.
 *
 * Design contract (the reason this file exists):
 *   - stb_truetype v1.26 explicitly documents "NO SECURITY GUARANTEE ... does
 *     no range checking of offsets".  ttf_render_init() therefore validates
 *     the whole sfnt table directory AND the loca/glyf cross-reference before
 *     stb_truetype ever sees the bytes.
 *   - Rasterisation uses stbtt_MakeGlyphBitmapSubpixel() into a caller-owned
 *     buffer whose size comes from stbtt_GetGlyphBitmapBox(), after a hard
 *     clamp.  The library can never write past the allocation.
 *   - A fixed-capacity LRU glyph cache (hash + doubly-linked list) bounds both
 *     the entry count and the total byte budget.  Every glyph is rasterised
 *     at most once per (codepoint, px) until evicted.
 */
#ifndef TTF_RENDER_H
#define TTF_RENDER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Tightly packed 0x00RRGGBB surface (the GUI backbuffer).  The module clips
 * every write to [0,w) x [0,h); it never assumes a pitch because the backbuffer
 * is stored width-contiguous. */
typedef struct TtfSurface {
    uint32_t* pixels;
    int       w;
    int       h;
} TtfSurface;

/* Load + validate msyh.ttf from SFS through the kernel read_file bridge.
 * Returns 0 on success, <0 on failure (validation error code).  Idempotent. */
int  ttf_render_init(int (*read_file)(int fs_type, const char* name,
                                      uint8_t* buf, int bufsize));

int  ttf_render_ready(void);

/* Publish the destination surface.  Called by the native host thunk on every
 * draw (the backbuffer pointer is stable, but being explicit avoids coupling
 * this C module to the C++ Graphics object). */
void ttf_render_set_surface(const TtfSurface* srf);

/* THE low-level interface requested by the font migration task.
 * Draws UTF-8 `text` at (x,y) with glyph height `font_size` (1..72 px) and
 * packed RGB colour.  Returns the final pen x, or 0 when not ready.
 * Invalid UTF-8 is replaced with U+FFFD instead of reading past the string. */
int  render_text_ttf(const char* text, int x, int y, int font_size,
                     uint32_t color);

/* Width of the same string in pixels (uses exactly the same cache/raster
 * metrics as render_text_ttf, so centring is exact). */
int  ttf_measure(const char* text, int font_size);

/* 8bpp alpha-mask exit for consumers that own their own compositor (e.g. the
 * KerneTile IsGlyph atlas path).  Rasterises UTF-8 `text` into a caller-owned
 * mask with top-left origin; every write is clipped to [0,out_w)x[0,out_h).
 * `stride` may exceed out_w.  Returns the pen advance in pixels (0 means the
 * font is not ready or everything was clipped).  Optionally reports the final
 * advance through `out_advance` even when the text is off-screen. */
int  ttf_raster_mask(const char* text, int font_size,
                     uint8_t* out, int out_w, int out_h, int stride,
                     int* out_advance);

/* Diagnostic counters for the serial log / Pi_Turbo stress evidence.
 * sel: 0=hits 1=misses 2=evictions 3=rejected-glyphs 4=cached-glyphs
 *      5=cache bytes 6=TTF validation error (0=valid). */
int  ttf_render_stats(int sel);

/* Bounded self-test: re-validate, rasterise a stress set, force LRU churn.
 * 0 = pass, <0 = fail.  Safe to call at GUI init. */
int  ttf_render_self_test(void);

#ifdef __cplusplus
}
#endif

#endif /* TTF_RENDER_H */
