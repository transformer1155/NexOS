/*
 * ttf_render.c - hardened TrueType text rasteriser for NexOS.
 * ============================================================================
 * WHY THIS MODULE EXISTS
 * ----------------------------------------------------------------------------
 * NexOS already had stb_truetype (font_vec.c) rendering glyphs, but:
 *   - stb_truetype v1.26 states in its own header: "NO SECURITY GUARANTEE --
 *     DO NOT USE THIS ON UNTRUSTED FONT FILES ... does no range checking of
 *     the offsets found in the file".  Nothing validated msyh.ttf before the
 *     parser followed its table offsets.
 *   - vec_glyph() checked `rw*rh > VEC_BUFMAX` only AFTER stb had rasterised
 *     into its own allocation; a corrupt glyf box could still make stb allocate
 *     an unbounded bitmap.  The GUI's LRU cache lived in C++ private fields,
 *     so no C-level low-level interface existed.
 *
 * This module is an EXTENSION: the existing Graphics::draw_text_* pipeline and
 * font_vec.c / fontvec.drv are untouched.  It provides
 *   render_text_ttf(text, x, y, font_size, color)
 * plus a strict sfnt validator, a bounded rasteriser and a fixed-capacity LRU
 * glyph cache with an explicit byte budget.
 *
 * MEMORY SAFETY INVARIANTS (the "越界炸 PF" defence)
 *   1. ttf_validate_sfnt() checks every table record offset+length against the
 *      real file size with overflow-safe arithmetic, requires the seven
 *      mandatory TrueType tables, checks head.magic/unitsPerEm/indexToLocFormat
 *      and walks loca[] to prove every glyph range is inside glyf[].
 *   2. A glyph is rasterised into a buffer sized from stbtt_GetGlyphBitmapBox()
 *      BEFORE the call, then clamped by TTF_GLYPH_MAX_DIM / _MAX_BYTES.  stb is
 *      given out_stride == out_w, so it cannot touch byte w*h or beyond.
 *   3. The cache has TTF_CACHE_SLOTS entries, TTF_CACHE_BUCKETS buckets and a
 *      TTF_CACHE_BYTES hard byte budget.  Oversize bitmaps are dropped, never
 *      cached.  Eviction frees the exact allocation; no per-frame allocation
 *      once the working set is warm.
 *   4. Blitting clips to the published surface with integer comparisons only
 *      (no unsigned wrap), and invalid UTF-8 degrades to U+FFFD.
 * ============================================================================
 */

#include "ttf_render.h"

#include <stdint.h>
#include <stddef.h>

/* ---- kernel imports (C linkage: this TU is compiled with -x c) --------- */
extern void* kmalloc(unsigned int size);
extern void  kfree(void* ptr);
extern void* memcpy(void* dst, const void* src, unsigned int n);
extern void* memset(void* dst, int v, unsigned int n);

/* ---- stb_truetype: redirect allocators + tiny libc shims --------------- */
#define STBTT_malloc(sz, u)  ((void)(u), kmalloc((unsigned)(sz)))
#define STBTT_free(p, u)     ((void)(u), kfree(p))
#define STBTT_memcpy         memcpy
#define STBTT_memset         memset
#define STBTT_assert(x)      ((void)0)

static unsigned ttf_strlen(const char* s) {
    unsigned n = 0;
    if (s) while (s[n]) n++;
    return n;
}
#define STBTT_strlen(x)      ttf_strlen(x)

/* tools/vecmath/math.h (on the -I path) supplies the freestanding float math.
 * Match font_vec.c's IEEE init: the 32-bit kernel boots with x87 in 80-bit
 * mode, which makes stb's scan converter emit degenerate glyphs. */
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

/* ---- hard limits ------------------------------------------------------- */
#define TTF_FILE_CAP        (1024 * 1024 + 256 * 1024)  /* msyh.ttf subset  */
#define TTF_MAX_PX          72
#define TTF_MIN_PX          1
#define TTF_SUPERSAMPLE     2          /* 2x area filter for px <= 20       */
#define TTF_GLYPH_MAX_DIM   128        /* supersampled buffer dimension     */
#define TTF_GLYPH_MAX_BYTES (128 * 128)
#define TTF_CACHE_SLOTS     192
#define TTF_CACHE_BUCKETS   256
#define TTF_CACHE_BYTES     (512 * 1024)

/* ---- module state ------------------------------------------------------ */
static stbtt_fontinfo g_font;
static uint8_t*       g_ttf   = NULL;
static int            g_ttf_n = 0;
static int            g_ready = 0;
static int            g_validate_err = 0;

static TtfSurface     g_surf;          /* published by the native host thunk */

/* counters (also the Pi_Turbo stability evidence) */
static int g_hits, g_misses, g_evicts, g_rejects;

/* ---- fixed-capacity LRU glyph cache ----------------------------------- */
typedef struct {
    int      cp, px;
    int      w, h, xo, yo;
    int      bytes;
    uint8_t* bmp;
    int      hnext;                    /* hash bucket chain, -1 = end       */
    int      lru_prev, lru_next;       /* -1 = none                         */
} TtfCell;

static TtfCell g_cell[TTF_CACHE_SLOTS];
static int     g_bucket[TTF_CACHE_BUCKETS];
static int     g_lru_head = -1, g_lru_tail = -1;
static int     g_cell_count = 0, g_cache_bytes = 0;
static int     g_cache_init = 0;

static void ttf_cache_init(void) {
    if (g_cache_init) return;
    for (int i = 0; i < TTF_CACHE_BUCKETS; i++) g_bucket[i] = -1;
    for (int i = 0; i < TTF_CACHE_SLOTS; i++) {
        g_cell[i].bmp = NULL;
        g_cell[i].hnext = g_cell[i].lru_prev = g_cell[i].lru_next = -1;
    }
    g_lru_head = g_lru_tail = -1;
    g_cell_count = g_cache_bytes = 0;
    g_cache_init = 1;
}

static unsigned ttf_hash(int cp, int px) {
    return ((unsigned)cp * 2654435761u ^ (unsigned)px * 40503u)
           % (unsigned)TTF_CACHE_BUCKETS;
}

static void ttf_lru_unlink(int s) {
    int p = g_cell[s].lru_prev, n = g_cell[s].lru_next;
    if (p >= 0) g_cell[p].lru_next = n; else g_lru_head = n;
    if (n >= 0) g_cell[n].lru_prev = p; else g_lru_tail = p;
    g_cell[s].lru_prev = g_cell[s].lru_next = -1;
}

static void ttf_lru_mru(int s) {
    g_cell[s].lru_prev = -1;
    g_cell[s].lru_next = g_lru_head;
    if (g_lru_head >= 0) g_cell[g_lru_head].lru_prev = s;
    else g_lru_tail = s;
    g_lru_head = s;
}

static void ttf_hash_unlink(int s) {
    unsigned h = ttf_hash(g_cell[s].cp, g_cell[s].px);
    int cur = g_bucket[h], prev = -1;
    while (cur >= 0) {
        if (cur == s) {
            if (prev >= 0) g_cell[prev].hnext = g_cell[s].hnext;
            else g_bucket[h] = g_cell[s].hnext;
            g_cell[s].hnext = -1;
            return;
        }
        prev = cur; cur = g_cell[cur].hnext;
    }
}

static void ttf_evict_one(void) {
    int s = g_lru_tail;
    if (s < 0) return;
    ttf_hash_unlink(s);
    ttf_lru_unlink(s);
    if (g_cell[s].bmp) {
        kfree(g_cell[s].bmp);
        g_cell[s].bmp = NULL;
        g_cache_bytes -= g_cell[s].bytes;
        g_cell_count--;
        if (g_cache_bytes < 0) g_cache_bytes = 0;   /* defensive */
        if (g_cell_count < 0) g_cell_count = 0;
    }
    g_evicts++;
}

typedef struct { int w, h, xo, yo; } TtfMetrics;

/* Returns a cache-OWNED coverage bitmap (valid until evicted), or NULL.
 * `bmp` is adopted on success; on failure the caller still owns it. */
static const uint8_t* ttf_cache_put(int cp, int px, const uint8_t* bmp,
                                    int bytes, TtfMetrics m) {
    ttf_cache_init();
    if (bytes <= 0 || bytes > TTF_GLYPH_MAX_BYTES) return NULL;

    int slot = -1;
    for (int i = 0; i < TTF_CACHE_SLOTS; i++) {
        if (!g_cell[i].bmp) { slot = i; break; }
    }
    while ((slot < 0 || g_cache_bytes + bytes > TTF_CACHE_BYTES) &&
           g_lru_tail >= 0) {
        if (slot < 0) {
            ttf_evict_one();
            for (int i = 0; i < TTF_CACHE_SLOTS; i++) {
                if (!g_cell[i].bmp) { slot = i; break; }
            }
        } else {
            ttf_evict_one();
        }
    }
    if (slot < 0 || g_cache_bytes + bytes > TTF_CACHE_BYTES) return NULL;

    g_cell[slot].cp = cp; g_cell[slot].px = px;
    g_cell[slot].w = m.w; g_cell[slot].h = m.h;
    g_cell[slot].xo = m.xo; g_cell[slot].yo = m.yo;
    g_cell[slot].bytes = bytes;
    g_cell[slot].bmp = (uint8_t*)bmp;
    unsigned h = ttf_hash(cp, px);
    g_cell[slot].hnext = g_bucket[h];
    g_bucket[h] = slot;
    ttf_lru_mru(slot);
    g_cell_count++;
    g_cache_bytes += bytes;
    return bmp;
}

static const uint8_t* ttf_cache_get(int cp, int px, TtfMetrics* m) {
    ttf_cache_init();
    unsigned h = ttf_hash(cp, px);
    for (int s = g_bucket[h]; s >= 0; s = g_cell[s].hnext) {
        if (g_cell[s].bmp && g_cell[s].cp == cp && g_cell[s].px == px) {
            ttf_lru_unlink(s); ttf_lru_mru(s);
            m->w = g_cell[s].w; m->h = g_cell[s].h;
            m->xo = g_cell[s].xo; m->yo = g_cell[s].yo;
            g_hits++;
            return g_cell[s].bmp;
        }
    }
    g_misses++;
    return NULL;
}

/* ---- strict sfnt validation ------------------------------------------- */
static uint16_t be16(const uint8_t* p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}
static uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}
#define TAG_HEAD 0x68656164u
#define TAG_CMAP 0x636D6170u
#define TAG_GLYF 0x676C7966u
#define TAG_LOCA 0x6C6F6361u
#define TAG_MAXP 0x6D617870u
#define TAG_HHEA 0x68686561u
#define TAG_HMTX 0x686D7478u

/* Returns 0 = valid, negative = specific rejection reason.  Runs BEFORE
 * stbtt_InitFont() so a malformed font can never steer stb's offset reads. */
static int ttf_validate_sfnt(const uint8_t* d, int n) {
    if (!d || n < 12) return -1;
    uint32_t ver = be32(d);
    if (ver != 0x00010000u && ver != 0x74727565u &&
        ver != 0x74797031u && ver != 0x4F54544Fu) return -2;

    int nt = (int)be16(d + 4);
    if (nt < 7 || nt > 128) return -3;            /* need 7 mandatory tables */
    if (n < 12 + 16 * nt) return -4;              /* directory truncated     */

    uint32_t off_head=0, len_head=0, off_loca=0, len_loca=0;
    uint32_t len_glyf=0, off_maxp=0, len_maxp=0;
    int has_head=0, has_cmap=0, has_glyf=0, has_loca=0;
    int has_maxp=0, has_hhea=0, has_hmtx=0;

    for (int i = 0; i < nt; i++) {
        const uint8_t* t = d + 12 + 16 * i;
        uint32_t tag = be32(t);
        uint32_t off = be32(t + 8);
        uint32_t len = be32(t + 12);
        /* overflow-safe: off > n rejects; len > n-off rejects without wrap */
        if (off > (uint32_t)n || len > (uint32_t)n - off) return -5;
        switch (tag) {
        case TAG_HEAD: has_head=1; off_head=off; len_head=len; break;
        case TAG_CMAP: has_cmap=1; break;
        case TAG_GLYF: has_glyf=1; len_glyf=len; break;
        case TAG_LOCA: has_loca=1; off_loca=off; len_loca=len; break;
        case TAG_MAXP: has_maxp=1; off_maxp=off; len_maxp=len; break;
        case TAG_HHEA: has_hhea=1; break;
        case TAG_HMTX: has_hmtx=1; break;
        default: break;
        }
    }
    if (!(has_head && has_cmap && has_glyf && has_loca &&
          has_maxp && has_hhea && has_hmtx)) return -6;

    if (len_head < 54 || off_head > (uint32_t)n - 54) return -7;
    if (be32(d + off_head + 12) != 0x5F0F3CF5u) return -8;   /* head.magic */
    uint16_t upem = be16(d + off_head + 18);
    if (upem < 16 || upem > 16384) return -9;
    int16_t ilf = (int16_t)be16(d + off_head + 50);
    if (ilf != 0 && ilf != 1) return -10;

    if (len_maxp < 6) return -11;
    uint32_t num_glyphs = (uint32_t)be16(d + off_maxp + 4);
    uint64_t need = ((uint64_t)num_glyphs + 1u) * (ilf == 0 ? 2u : 4u);
    if (need > (uint64_t)len_loca) return -12;
    if ((uint64_t)off_loca + need > (uint64_t)n) return -13;

    /* Every loca entry must be monotonic and inside glyf[].  This is the
     * single most common malformed-font PF: a huge loca offset makes stb read
     * (and the rasteriser index) far outside the font buffer. */
    uint32_t prev = 0;
    for (uint32_t g = 0; g <= num_glyphs; g++) {
        uint32_t cur = (ilf == 0)
            ? (uint32_t)be16(d + off_loca + g * 2u) * 2u
            : be32(d + off_loca + g * 4u);
        if (cur < prev || cur > len_glyf) return -14;
        prev = cur;
    }
    return 0;
}

/* ---- init -------------------------------------------------------------- */
int ttf_render_init(int (*read_file)(int, const char*, uint8_t*, int)) {
    if (g_ready) return 0;
    g_validate_err = 0;
    if (!read_file) { g_validate_err = -99; return -99; }

    /* stb assumes IEEE-754 double; see the identical fix in font_vec.c. */
    {
        static const uint16_t cw = 0x027F;
        static const uint32_t mxcsr = 0x1F80;
        __asm__ volatile ("fninit\n\t fldcw %0\n\t ldmxcsr %1\n\t"
                          : : "m"(cw), "m"(mxcsr) : "memory");
    }

    uint8_t* buf = (uint8_t*)kmalloc(TTF_FILE_CAP);
    if (!buf) { g_validate_err = -98; return -98; }
    int got = read_file(1, "msyh.ttf", buf, TTF_FILE_CAP);
    if (got < 100) { kfree(buf); g_validate_err = -97; return -97; }

    int v = ttf_validate_sfnt(buf, got);
    if (v != 0) { kfree(buf); g_validate_err = v; return v; }

    if (!stbtt_InitFont(&g_font, buf, 0)) {
        kfree(buf); g_validate_err = -96; return -96;
    }
    g_ttf = buf;
    g_ttf_n = got;
    g_ready = 1;
    ttf_cache_init();
    return 0;
}

int ttf_render_ready(void) { return g_ready; }

void ttf_render_set_surface(const TtfSurface* srf) {
    if (!srf || !srf->pixels || srf->w <= 0 || srf->h <= 0) return;
    g_surf.pixels = srf->pixels;
    g_surf.w = srf->w;
    g_surf.h = srf->h;
}

int ttf_render_stats(int sel) {
    switch (sel) {
    case 0: return g_hits;
    case 1: return g_misses;
    case 2: return g_evicts;
    case 3: return g_rejects;
    case 4: return g_cell_count;
    case 5: return g_cache_bytes;
    case 6: return g_validate_err;
    default: return 0;
    }
}

/* ---- bounded glyph rasterisation -------------------------------------- */
static int div_round(int v, int d) {
    return v >= 0 ? (v + d / 2) / d : -((-v + d / 2) / d);
}

/* Cache-owned coverage bitmap, or NULL.  No caller-held scratch buffer is
 * ever returned: stb's own allocation is freed immediately after the copy. */
static const uint8_t* ttf_glyph(uint32_t cp, int px, TtfMetrics* out) {
    if (!g_ready || cp == 0 || px < TTF_MIN_PX || px > TTF_MAX_PX) return NULL;
    if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) return NULL;

    TtfMetrics m;
    const uint8_t* cached = ttf_cache_get((int)cp, px, &m);
    if (cached) { *out = m; return cached; }

    int glyph = stbtt_FindGlyphIndex(&g_font, (int)cp);
    if (glyph == 0) return NULL;                 /* .notdef */

    int ss = (px <= 20) ? TTF_SUPERSAMPLE : 1;
    float scale = stbtt_ScaleForPixelHeight(&g_font, (float)(px * ss));

    /* (1) Ask stb for the exact box first.  No allocation happens yet. */
    int bx0, by0, bx1, by1;
    stbtt_GetGlyphBitmapBox(&g_font, glyph, scale, scale,
                            &bx0, &by0, &bx1, &by1);
    int rw = bx1 - bx0, rh = by1 - by0;
    if (rw <= 0 || rh <= 0) { g_rejects++; return NULL; }

    /* (2) HARD clamp before any write.  This is the PF guard. */
    if (rw > TTF_GLYPH_MAX_DIM || rh > TTF_GLYPH_MAX_DIM ||
        rw * rh > TTF_GLYPH_MAX_BYTES) {
        g_rejects++;
        return NULL;
    }

    uint8_t* big = (uint8_t*)kmalloc((unsigned)(rw * rh));
    if (!big) return NULL;
    memset(big, 0, (unsigned)(rw * rh));
    /* out_stride == out_w: stb writes exactly [0, rw*rh) bytes. */
    stbtt_MakeGlyphBitmapSubpixel(&g_font, big, rw, rh, rw,
                                  scale, scale, 0.0f, 0.0f, glyph);

    int w, h;
    uint8_t* dst;
    if (ss == 1) {
        w = rw; h = rh;
        dst = (uint8_t*)kmalloc((unsigned)(w * h));
        if (!dst) { kfree(big); return NULL; }
        memcpy(dst, big, (unsigned)(w * h));
    } else {
        w = (rw + ss - 1) / ss;
        h = (rh + ss - 1) / ss;
        if (w <= 0) w = 1;
        if (h <= 0) h = 1;
        if (w * h > TTF_GLYPH_MAX_BYTES) { kfree(big); g_rejects++; return NULL; }
        dst = (uint8_t*)kmalloc((unsigned)(w * h));
        if (!dst) { kfree(big); return NULL; }
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                int sum = 0, cnt = 0;
                for (int dy = 0; dy < ss; dy++) {
                    int sy = y * ss + dy;
                    if (sy >= rh) break;
                    const uint8_t* row = big + (size_t)sy * rw;
                    for (int dx = 0; dx < ss; dx++) {
                        int sx = x * ss + dx;
                        if (sx >= rw) break;
                        sum += row[sx]; cnt++;
                    }
                }
                dst[(size_t)y * w + x] = cnt ? (uint8_t)(sum / cnt) : 0;
            }
        }
    }
    kfree(big);

    m.w = w; m.h = h;
    m.xo = div_round(bx0, ss);
    m.yo = div_round(by0, ss);
    const uint8_t* kept = ttf_cache_put((int)cp, px, dst, w * h, m);
    if (!kept) { kfree(dst); return NULL; }      /* cache full -> draw once  */
    *out = m;
    return kept;
}

static int ttf_advance(uint32_t cp, int px) {
    if (!g_ready) return px;
    int glyph = stbtt_FindGlyphIndex(&g_font, (int)cp);
    if (glyph == 0) return px >> 1;
    float scale = stbtt_ScaleForPixelHeight(&g_font, (float)px);
    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(&g_font, glyph, &adv, &lsb);
    int a = (int)(adv * scale + 0.5f);
    return a > 0 ? a : (px >> 1);
}

/* ---- clipped coverage blend ------------------------------------------- */
static void ttf_blit(const uint8_t* g, int w, int h, int bx, int by,
                     uint32_t color) {
    if (!g_surf.pixels || !g) return;
    int x0 = bx, y0 = by, x1 = bx + w, y1 = by + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g_surf.w) x1 = g_surf.w;
    if (y1 > g_surf.h) y1 = g_surf.h;
    if (x0 >= x1 || y0 >= y1) return;            /* fully clipped */

    int cr = (int)((color >> 16) & 0xFF);
    int cg = (int)((color >> 8) & 0xFF);
    int cb = (int)(color & 0xFF);
    for (int y = y0; y < y1; y++) {
        const uint8_t* s = g + (size_t)(y - by) * (size_t)w + (size_t)(x0 - bx);
        uint32_t* d = g_surf.pixels + (size_t)y * (size_t)g_surf.w + (size_t)x0;
        for (int x = x0; x < x1; x++, s++, d++) {
            int a = *s;
            if (a <= 4) continue;
            if (a >= 250) { *d = color; continue; }
            uint32_t bg = *d;
            int br = (int)((bg >> 16) & 0xFF);
            int bgg = (int)((bg >> 8) & 0xFF);
            int bb = (int)(bg & 0xFF);
            int r = (br * (255 - a) + cr * a) / 255;
            int gg = (bgg * (255 - a) + cg * a) / 255;
            int b = (bb * (255 - a) + cb * a) / 255;
            *d = ((uint32_t)r << 16) | ((uint32_t)gg << 8) | (uint32_t)b;
        }
    }
}

/* ---- UTF-8 decode (strict enough to reject malformed sequences) ------- */
static uint32_t ttf_utf8(const char** pp) {
    const uint8_t* s = (const uint8_t*)*pp;
    uint8_t c = s[0];
    if (c < 0x80) { *pp = (const char*)(s + 1); return c; }
    if ((c & 0xE0) == 0xC0 && s[1] && (s[1] & 0xC0) == 0x80) {
        uint32_t cp = (uint32_t)((c & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
        *pp = (const char*)(s + 2);
        return cp >= 0x80 ? cp : 0xFFFDu;                 /* overlong */
    }
    if ((c & 0xF0) == 0xE0 && s[1] && s[2] &&
        (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        uint32_t cp = (uint32_t)((c & 0x0F) << 12) |
                      (uint32_t)((s[1] & 0x3F) << 6) | (uint32_t)(s[2] & 0x3F);
        *pp = (const char*)(s + 3);
        if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return 0xFFFDu;
        return cp;
    }
    if ((c & 0xF8) == 0xF0 && s[1] && s[2] && s[3] &&
        (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 &&
        (s[3] & 0xC0) == 0x80) {
        uint32_t cp = (uint32_t)((c & 0x07) << 18) |
                      (uint32_t)((s[1] & 0x3F) << 12) |
                      (uint32_t)((s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
        *pp = (const char*)(s + 4);
        return (cp >= 0x10000 && cp <= 0x10FFFF) ? cp : 0xFFFDu;
    }
    *pp = (const char*)(s + 1);
    return 0xFFFDu;                                /* lone continuation */
}

/* ---- THE native low-level interface ----------------------------------- */
int render_text_ttf(const char* text, int x, int y, int font_size,
                    uint32_t color) {
    if (!g_ready || !text || !g_surf.pixels) return 0;
    int px = font_size;
    if (px < TTF_MIN_PX) px = TTF_MIN_PX;
    if (px > TTF_MAX_PX) px = TTF_MAX_PX;

    int start = x, line_y = y;
    const char* p = text;
    while (*p) {
        uint32_t cp = ttf_utf8(&p);
        if (cp == '\n') { x = start; line_y += px + (px >> 3); continue; }
        if (cp == '\r') continue;
        if (cp < 0x20 || cp == 0x7F) continue;
        if (cp == ' ') { x += px >> 1; continue; }

        TtfMetrics m;
        const uint8_t* g = ttf_glyph(cp, px, &m);
        if (g) {
            /* The legacy Graphics::draw_text_weighted() contract treats y as
             * the TOP of the glyph bitmap (it applies xo but ignores yo).
             * Keep that contract so existing panel layouts do not need to
             * subtract the font ascender themselves. */
            ttf_blit(g, m.w, m.h, x + m.xo, line_y, color);
            x += ttf_advance(cp, px);
        } else {
            x += px >> 1;                          /* missing glyph: gap */
        }
    }
    return x - start;
}

int ttf_measure(const char* text, int font_size) {
    if (!g_ready || !text) return 0;
    int px = font_size;
    if (px < TTF_MIN_PX) px = TTF_MIN_PX;
    if (px > TTF_MAX_PX) px = TTF_MAX_PX;
    int total = 0, max = 0;
    const char* p = text;
    while (*p) {
        uint32_t cp = ttf_utf8(&p);
        if (cp == '\n') { if (total > max) max = total; total = 0; continue; }
        if (cp < 0x20 || cp == 0x7F) continue;
        total += (cp == ' ') ? (px >> 1) : ttf_advance(cp, px);
    }
    return total > max ? total : max;
}

/* ---- 8bpp alpha-mask exit ---------------------------------------------- */
/* Owned by the caller: the KerneTile compositor packs these masks into an R8
 * atlas and emits IsGlyph primitives.  Same cache + metrics as the surface
 * path, so advance/centring agree exactly.  Clipping is per row/column. */
int ttf_raster_mask(const char* text, int font_size,
                    uint8_t* out, int out_w, int out_h, int stride,
                    int* out_advance) {
    if (out_advance) *out_advance = 0;
    if (!g_ready || !text || !out || out_w <= 0 || out_h <= 0 || stride < out_w)
        return 0;

    int px = font_size;
    if (px < TTF_MIN_PX) px = TTF_MIN_PX;
    if (px > TTF_MAX_PX) px = TTF_MAX_PX;

    int pen = 0, wrote = 0;
    const char* p = text;
    while (*p) {
        uint32_t cp = ttf_utf8(&p);
        if (cp == '\n' || cp == '\r') continue;
        if (cp < 0x20 || cp == 0x7F) continue;
        if (cp == ' ') { pen += px >> 1; continue; }

        TtfMetrics m;
        const uint8_t* g = ttf_glyph(cp, px, &m);
        if (g) {
            /* ttf_blit() uses (x + m.xo, y) as the bitmap origin; mirror that
             * here so mask and surface text land on the same pixels. */
            int bx = pen + m.xo, by = 0;
            int x0 = bx, y0 = by, x1 = bx + m.w, y1 = by + m.h;
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > out_w) x1 = out_w;
            if (y1 > out_h) y1 = out_h;
            for (int y = y0; y < y1; y++) {
                const uint8_t* s = g + (size_t)(y - by) * (size_t)m.w + (size_t)(x0 - bx);
                uint8_t* d = out + (size_t)y * (size_t)stride + (size_t)x0;
                for (int x = x0; x < x1; x++, s++, d++) {
                    *d = *s;
                    wrote++;
                }
            }
            pen += ttf_advance(cp, px);
        } else {
            pen += px >> 1;
        }
    }
    if (out_advance) *out_advance = pen;
    return wrote ? pen : 0;
}

/* ---- bounded self-test ------------------------------------------------- */
int ttf_render_self_test(void) {
    if (!g_ready) return -1;
    if (ttf_validate_sfnt(g_ttf, g_ttf_n) != 0) return -2;

    /* Rasterise a mixed-script stress set at both ladder sizes.  Every glyph
     * goes through the clamped path; none may be rejected for an in-font cp. */
    /* Only codepoints the bundled msyh.ttf subset actually contains.  The
     * original probe used U+00E4 / U+FF0F / U+25B6, which this subset does
     * not cover, so stb returned glyph 0 and the test reported a false FAIL.
     * U+002F, U+FF1A and U+5F00 are the characters the Pi panel really draws. */
    static const uint32_t probe[] = {
        0x41, 0x61, 0x5A, 0x30, 0x39, 0x002F, 0x4E2D, 0x6587,
        0x8BA1, 0x7B97, 0xFF1A, 0x5F00
    };
    TtfMetrics m;
    for (unsigned i = 0; i < sizeof(probe) / sizeof(probe[0]); i++) {
        for (int px = 8; px <= 24; px += 8) {
            const uint8_t* g = ttf_glyph(probe[i], px, &m);
            if (!g) return -3;
            if (m.w <= 0 || m.h <= 0 || m.w > TTF_GLYPH_MAX_DIM ||
                m.h > TTF_GLYPH_MAX_DIM || m.w * m.h > TTF_GLYPH_MAX_BYTES)
                return -4;                         /* bbox escaped the clamp */
        }
    }
    /* Force LRU churn well past the slot count, then verify the hard caps. */
    for (int i = 0; i < TTF_CACHE_SLOTS + 64; i++) {
        uint32_t cp = (uint32_t)(0x4E00 + (i % 0x1000));
        (void)ttf_glyph(cp, 10 + (i % 3), &m);
        if (g_cell_count > TTF_CACHE_SLOTS) return -5;
        if (g_cache_bytes > TTF_CACHE_BYTES) return -6;
    }
    return 0;
}
