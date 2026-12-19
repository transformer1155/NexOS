/* =====================================================================
 *  nexui_fx.h - interaction visuals for the native ring-3 desktop shell
 * ---------------------------------------------------------------------
 *  Pure-integer, freestanding drawing helpers layered on nexgfx.h's Gfx.
 *  No libc, no floating point, no syscall: everything works on the band
 *  buffer the shell already owns.  Kept in a SEPARATE header so the P2
 *  taskbar/desktop work in desktop.c stays untouched by this file.
 *
 *  Pixel format 0x00RRGGBB.  alpha is 0..255.
 * =====================================================================
 */
#ifndef NEXUI_FX_H
#define NEXUI_FX_H
#include "nexgfx.h"

/* Blend src over dst with a 0..255 alpha, integer-only (matches the
 * sRGB-ish blends the kernel GUI uses closely enough for chrome). */
static inline unsigned fx_mix(unsigned dst, unsigned src, int a){
    if (a <= 0) return dst;
    if (a >= 255) return src;
    int dr = (int)((dst >> 16) & 0xFF), dg = (int)((dst >> 8) & 0xFF), db = (int)(dst & 0xFF);
    int sr = (int)((src >> 16) & 0xFF), sg = (int)((src >> 8) & 0xFF), sb = (int)(src & 0xFF);
    int r = dr + ((sr - dr) * a) / 255;
    int g = dg + ((sg - dg) * a) / 255;
    int b = db + ((sb - db) * a) / 255;
    return ((unsigned)r << 16) | ((unsigned)g << 8) | (unsigned)b;
}

/* Integer square root (Newton, 3-4 iterations for our magnitudes).  Used by
 * the corner coverage below: one root per EDGE pixel only, so the cost stays
 * in the four r*r corner squares and never touches a straight run. */
static inline int fx_isqrt(int v){
    if (v <= 0) return 0;
    int x = v, y = (x >> 1) + 1;
    while (y < x){ x = y; y = (x + v / x) >> 1; }
    return x;
}

/* Coverage 0..255 of pixel (px,py) inside an x,y,w,h rounded rect of radius r.
 *
 * The old hard test (dx*dx+dy*dy <= r*r) gave a stair-stepped rim, which on a
 * 1:1 framebuffer with no scaling reads as "almost square" no matter how big
 * r is: the eye follows the jaggies, not the arc.  A one-pixel anti-aliased
 * band fixes the *perceived* radius far more than a few extra pixels does.
 *
 * The distance is evaluated in 1/16 px fixed point so a 1px transition band
 * maps cleanly onto 256 alpha steps: edge16 in [-8..8] => full ramp. */
static inline int fx_cov_round(int px, int py, int x, int y, int w, int h, int r){
    if (px < x || py < y || px >= x + w || py >= y + h) return 0;
    if (r <= 0) return 255;
    /* A radius past half the short side would overlap two corner circles and
     * make the corner tests below ambiguous (whole edges would classify as
     * corners); clamp instead, so callers may pass r+1 for outlines safely. */
    int maxr = (w < h ? w : h) / 2;
    if (r > maxr) r = maxr;
    if (r <= 0) return 255;
    int cx, cy;
    int right = x + w - 1, bottom = y + h - 1;
    if      (px < x + r && py < y + r)      { cx = x + r;     cy = y + r; }
    else if (px > right - r && py < y + r)  { cx = right - r; cy = y + r; }
    else if (px < x + r && py > bottom - r) { cx = x + r;     cy = bottom - r; }
    else if (px > right - r && py > bottom - r){ cx = right - r; cy = bottom - r; }
    else return 255;                      /* straight run: fully covered */
    int dx = px - cx, dy = py - cy;
    int d2 = dx * dx + dy * dy;
    int ri = r - 1, ro = r + 1;
    if (d2 <= ri * ri) return 255;        /* safely inside  */
    if (d2 >= ro * ro) return 0;          /* safely outside */
    /* d16 = sqrt(d2) * 16, edge16 = (r - d) * 16 */
    int d16  = fx_isqrt(d2 << 8);
    int edge = (r << 4) - d16;
    int cov  = 128 + edge * 16;           /* +-0.5 px band -> 0..255 */
    if (cov < 0) cov = 0;
    if (cov > 255) cov = 255;
    return cov;
}

/* True if pixel (px,py) lies inside an x,y,w,h rounded rectangle of radius r,
 * with the same anti-aliased rim as fx_cov_round (50% coverage threshold). */
static inline int fx_in_round(int px, int py, int x, int y, int w, int h, int r){
    return fx_cov_round(px, py, x, y, w, h, r) >= 128;
}

/* Solid rounded rectangle, anti-aliased at the four corners. */
static inline void fx_fill_round(Gfx* g, int x, int y, int w, int h, int r, unsigned c){
    for (int py = y; py < y + h; py++){
        if (py < 0 || py >= g->h) continue;
        unsigned* row = g->px + (unsigned)py * (unsigned)g->w;
        for (int px = x; px < x + w; px++){
            if (px < 0 || px >= g->w) continue;
            int cv = fx_cov_round(px, py, x, y, w, h, r);
            if (cv >= 255) row[px] = c;
            else if (cv > 0) row[px] = fx_mix(row[px], c, cv);
        }
    }
}

/* Translucent rounded rectangle.  On top of the shell's smooth gradient
 * wallpaper this reads as frosted acrylic (blurring a linear gradient is
 * the gradient itself), so no separate blur pass is needed for chrome. */
static inline void fx_blend_round(Gfx* g, int x, int y, int w, int h, int r,
                                  unsigned c, int a){
    if (a <= 0) return;
    if (a >= 255){ fx_fill_round(g, x, y, w, h, r, c); return; }
    for (int py = y; py < y + h; py++){
        if (py < 0 || py >= g->h) continue;
        unsigned* row = g->px + (unsigned)py * (unsigned)g->w;
        for (int px = x; px < x + w; px++){
            if (px < 0 || px >= g->w) continue;
            int cv = fx_cov_round(px, py, x, y, w, h, r);
            if (cv > 0) row[px] = fx_mix(row[px], c, a * cv / 255);
        }
    }
}

/* Translucent plain rectangle (status bar / taskbar glass). */
static inline void fx_blend_rect(Gfx* g, int x, int y, int w, int h,
                                 unsigned c, int a){
    if (a <= 0) return;
    if (a >= 255){ gfx_fill(g, x, y, w, h, c); return; }
    for (int py = y; py < y + h; py++){
        if (py < 0 || py >= g->h) continue;
        unsigned* row = g->px + (unsigned)py * (unsigned)g->w;
        for (int px = x; px < x + w; px++){
            if (px < 0 || px >= g->w) continue;
            row[px] = fx_mix(row[px], c, a);
        }
    }
}

/* 1px rounded outline (acrylic edge highlight).
 *
 * Rendered as the difference of two coverage fields -- outer (the rect grown
 * by 1px, radius r+1) minus inner (the rect itself).  That is a true 1px
 * stroke that follows the arc, instead of the old "is a 4-neighbour inside?"
 * test which painted a jagged staircase around every corner. */
static inline void fx_stroke_round(Gfx* g, int x, int y, int w, int h, int r,
                                   unsigned c, int a){
    if (w <= 0 || h <= 0 || a <= 0) return;
    for (int py = y - 1; py <= y + h; py++){
        if (py < 0 || py >= g->h) continue;
        unsigned* row = g->px + (unsigned)py * (unsigned)g->w;
        for (int px = x - 1; px <= x + w; px++){
            if (px < 0 || px >= g->w) continue;
            int outer = fx_cov_round(px, py, x - 1, y - 1, w + 2, h + 2, r + 1);
            if (outer <= 0) continue;
            int ring = outer - fx_cov_round(px, py, x, y, w, h, r);
            if (ring > 0) row[px] = fx_mix(row[px], c, ring * a / 255);
        }
    }
}

/* Vertical shade across a rounded rect: top tint -> bottom tint.  Used
 * for icon tiles so a hovered tile lifts with a soft sheen. */
static inline void fx_shade_round(Gfx* g, int x, int y, int w, int h, int r,
                                  unsigned top, unsigned bot, int a){
    for (int py = y; py < y + h; py++){
        if (py < 0 || py >= g->h) continue;
        int t = h <= 1 ? 0 : (py - y) * 255 / (h - 1);
        unsigned c = fx_mix(top, bot, t);
        unsigned* row = g->px + (unsigned)py * (unsigned)g->w;
        for (int px = x; px < x + w; px++){
            if (px < 0 || px >= g->w) continue;
            int cv = fx_cov_round(px, py, x, y, w, h, r);
            if (cv > 0) row[px] = fx_mix(row[px], c, a * cv / 255);
        }
    }
}

/* Ease a value toward a target by `step`, clamped - usable for hover and
 * open/close animation with a per-frame constant step (no floats). */
static inline int fx_approach(int cur, int target, int step){
    if (cur < target){ cur += step; if (cur > target) cur = target; }
    else if (cur > target){ cur -= step; if (cur < target) cur = target; }
    return cur;
}

#endif /* NEXUI_FX_H */
