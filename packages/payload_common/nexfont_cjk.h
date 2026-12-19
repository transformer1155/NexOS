/* =====================================================================
 *  nexfont_cjk.h - UTF-8 text with Chinese glyphs for ring-3 payloads
 * ---------------------------------------------------------------------
 *  nexgfx.h carries a 5x7 ASCII font and nothing else; the payloads are
 *  freestanding, so there is no FreeType and no font file to fall back
 *  on.  Chinese therefore ships as the generated bitmap table in
 *  nexfont_cjk_data.h (two sizes: 16x16 and 12x12).
 *
 *  These helpers take UTF-8 strings and mix the two seamlessly:
 *    - ASCII        -> the 5x7 table, 6 px per cell, baseline aligned so
 *                      digits and Latin sit on the Chinese centre line
 *    - CJK / fullwidth -> the bitmap table, 16 or 12 px per cell
 *
 *  A code point that is not in the table renders as a hollow box, which
 *  is a visible bug instead of a silent blank (same policy as the ASCII
 *  table in nexgfx.h).
 *
 *  Regenerate the table with tools/font/gen_cjk_font.py after changing
 *  any UI string; it scans the sources, so a new label cannot be missed.
 * =====================================================================
 */
#ifndef NEXFONT_CJK_H
#define NEXFONT_CJK_H

#include "nexgfx.h"
#include "nexfont_cjk_data.h"

/* Largest glyph cell, used for baseline math and label truncation. */
#define NX_CJK_BIG   16
#define NX_CJK_SMALL 12

static inline const NxCjkGlyph* nx_cjk_find(unsigned cp){
    int lo = 0, hi = NX_CJK_N - 1;
    while (lo <= hi){
        int mid = (lo + hi) >> 1;
        unsigned v = NX_CJK[mid].cp;
        if (v == cp) return &NX_CJK[mid];
        if (v < cp) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

/* Decode one UTF-8 sequence; advances *ps. Invalid bytes are returned
 * as a single '?' and consumed one at a time so the caller cannot loop. */
static inline unsigned nx_utf8_next(const char** ps){
    const unsigned char* s = (const unsigned char*)*ps;
    unsigned c = s[0];
    if (c < 0x80){ (*ps)++; return c; }
    if ((c & 0xE0) == 0xC0 && s[1]){
        (*ps) += 2;
        return ((unsigned)(c & 0x1F) << 6) | (unsigned)(s[1] & 0x3F);
    }
    if ((c & 0xF0) == 0xE0 && s[1] && s[2]){
        (*ps) += 3;
        return ((unsigned)(c & 0x0F) << 12) | ((unsigned)(s[1] & 0x3F) << 6) |
               (unsigned)(s[2] & 0x3F);
    }
    if ((c & 0xF8) == 0xF0 && s[1] && s[2] && s[3]){
        (*ps) += 4;
        return ((unsigned)(c & 0x07) << 18) | ((unsigned)(s[1] & 0x3F) << 12) |
               ((unsigned)(s[2] & 0x3F) << 6) | (unsigned)(s[3] & 0x3F);
    }
    (*ps)++;
    return '?';
}

/* Advance of one code point, in pixels. */
static inline int nx_adv(unsigned cp, int px){
    if (cp < 0x80) return 6;                       /* 5x7 cell + 1 px gap  */
    if (cp >= 0x3000 && cp <= 0x303F) return px;    /* CJK punctuation      */
    if (cp >= 0xFF00 && cp <= 0xFF5F) return px;    /* fullwidth forms      */
    if (cp >= 0x4E00 && cp <= 0x9FFF) return px;
    return px;
}

/* Width of a UTF-8 string when drawn at `px` per CJK cell. */
static inline int nx_text_w(const char* s, int px){
    if (!s) return 0;
    int w = 0;
    const char* p = s;
    while (*p) w += nx_adv(nx_utf8_next(&p), px);
    return w;
}

/* ASCII glyphs are 7 px tall; centre them on a `px` tall CJK cell. */
static inline int nx_ascii_dy(int px){ return (px - 7) / 2; }

static inline void nx_put_cell(Gfx* g, int x, int y, const NxCjkGlyph* gl,
                               int px, unsigned col){
    for (int ry = 0; ry < px; ry++){
        int py = y + ry;
        if (py < 0 || py >= g->h) continue;
        unsigned bits = (px == NX_CJK_BIG) ? gl->r16[ry] : gl->r12[ry];
        if (!bits) continue;
        unsigned* row = g->px + (unsigned)py * (unsigned)g->w;
        for (int rx = 0; rx < px; rx++){
            if (!(bits & (1u << (px - 1 - rx)))) continue;
            int pxx = x + rx;
            if (pxx < 0 || pxx >= g->w) continue;
            row[pxx] = col;
        }
    }
}

/* Missing glyph: a hollow box, one pixel per side. */
static inline void nx_put_missing(Gfx* g, int x, int y, int px, unsigned col){
    for (int i = 0; i < px; i++){
        gfx_fill(g, x + i, y, 1, 1, col);
        gfx_fill(g, x + i, y + px - 1, 1, 1, col);
        gfx_fill(g, x, y + i, 1, 1, col);
        gfx_fill(g, x + px - 1, y + i, 1, 1, col);
    }
}

static inline void nx_text_max(Gfx* g, int x, int y, const char* s, int px,
                               int maxw, unsigned col){
    if (!g || !s) return;
    const char* p = s;
    int cx = x;
    while (*p){
        const char* before = p;
        unsigned cp = nx_utf8_next(&p);
        int adv = (cp < 0x80) ? 6 : px;
        if (maxw > 0 && cx - x + adv > maxw){ p = before; break; }
        if (cp < 0x80){
            gfx_char(g, cx, y + nx_ascii_dy(px), (char)cp, col);
        } else {
            const NxCjkGlyph* gl = nx_cjk_find(cp);
            if (gl) nx_put_cell(g, cx, y, gl, px, col);
            else    nx_put_missing(g, cx, y, px, col);
        }
        cx += adv;
    }
}

static inline void nx_text(Gfx* g, int x, int y, const char* s, int px,
                           unsigned col){
    nx_text_max(g, x, y, s, px, -1, col);
}

/* Same, but never draws wider than `maxw` pixels (taskbar buttons and icon
 * labels must not bleed into the next cell). */
static inline void gfx_text_max(Gfx* g, int x, int y, const char* s, int px,
                                int maxw, unsigned col){
    nx_text_max(g, x, y, s, px, maxw, col);
}

/* Centred variant: `cx0`/`cw` describe the cell the text belongs to. */
static inline void gfx_text_mid(Gfx* g, int cx0, int cw, int y,
                                const char* s, int px, int maxw, unsigned col){
    int w = nx_text_w(s, px);
    if (maxw > 0 && w > maxw) w = maxw;
    int x = cx0 + (cw - w) / 2;
    if (x < cx0) x = cx0;
    nx_text_max(g, x, y, s, px, maxw, col);
}

/* 16 px cells: desktop icon labels, window titles, big buttons. */
static inline void gfx_text_u(Gfx* g, int x, int y, const char* s, unsigned col){
    nx_text(g, x, y, s, NX_CJK_BIG, col);
}

/* 12 px cells: menus, taskbar, window body text. */
static inline void gfx_text_u12(Gfx* g, int x, int y, const char* s, unsigned col){
    nx_text(g, x, y, s, NX_CJK_SMALL, col);
}

#endif /* NEXFONT_CJK_H */
