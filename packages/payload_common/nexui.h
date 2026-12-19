/* =====================================================================
 *  nexui.h - NexOS payload UI control library (P2f)
 * ---------------------------------------------------------------------
 *  A small IMMEDIATE-MODE widget set for ring-3 package payloads.  No
 *  libc, no malloc, no kernel headers: it sits on top of nexgfx.h and
 *  is compiled straight into each payload.
 *
 *  Controls: panel, label, button, toggle, progress bar, context menu.
 *
 *  Event model: one tick == one frame.  Call ui_begin() at the top of
 *  the frame, feed every NexEv from EV_POLL through ui_feed(), then
 *  draw widgets; a widget returns 1 in the frame its click completes.
 *  A right-button DOWN is exposed as `rdown` so a payload can open a
 *  context menu without having to interpret NexEv.c itself.
 *
 *  Banded surfaces: the desktop shell paints a 48-row band at a time.
 *  ui_menu_pick() runs ONCE per frame (hit-test), ui_menu_paint() runs
 *  once per band with `yoff` (the band's screen Y): menu geometry stays
 *  in SCREEN coordinates while pixels are clipped to the band.
 *  Full-window payloads use ui_menu_draw() = pick + paint.
 * =====================================================================
 */
#ifndef NEXUI_H
#define NEXUI_H

#include "nexgfx.h"
#include "nexfont_cjk.h"   /* M-061: UTF-8 + Chinese labels everywhere */

/* ---- theme --------------------------------------------------------- */
#define UI_C_PANEL    0x182230u
#define UI_C_PANEL_HI 0x21334Au
#define UI_C_BORDER   0x4C6480u
#define UI_C_BG       0x243448u
#define UI_C_HOVER    0x31527Au
#define UI_C_PRESS    0x1E5FA8u
#define UI_C_TEXT     0xF2F6FAu
#define UI_C_DIM      0xA8B4C4u
#define UI_C_SHADOW   0x060A10u
#define UI_C_ACCENT   0x3FA0FFu
#define UI_C_OK       0x6FE8A0u

typedef struct UiInput {
    int mx, my;          /* last pointer position (window coords)        */
    int down, up;        /* one-frame LEFT button pulses                 */
    int rdown;           /* one-frame RIGHT button pulse                */
    int pressed;         /* widget id holding the left button (-1 none) */
    /* M-062: where the LEFT button went down.  mx/my keep tracking the
     * pointer, so by the end of a frame that carried press + motion they
     * no longer describe the press -- a drag that started on row 4 would
     * be attributed to whatever row the pointer reached.  Anything that
     * needs "what did I grab" must read these. */
    int dx0, dy0;
} UiInput;

static inline void ui_input_init(UiInput* in){
    in->mx = -1; in->my = -1;
    in->down = 0; in->up = 0; in->rdown = 0;
    in->pressed = -1;
    in->dx0 = -1; in->dy0 = -1;
}

/* Begin a frame: clear pulses, KEEP the pressed widget so a release in
 * a later frame still completes the click. */
static inline void ui_begin(UiInput* in){
    in->down = 0; in->up = 0; in->rdown = 0;
}

static inline void ui_feed(UiInput* in, const NexEv* ev){
    if (!in || !ev) return;
    if (ev->type == NEX_EV_MOUSE_MOVE){
        in->mx = ev->a; in->my = ev->b;
    } else if (ev->type == NEX_EV_MOUSE_DOWN){
        in->mx = ev->a; in->my = ev->b;
        if (ev->c == NEX_MOUSE_RIGHT) in->rdown = 1;
        else { in->down = 1; in->dx0 = ev->a; in->dy0 = ev->b; }
    } else if (ev->type == NEX_EV_MOUSE_UP){
        in->mx = ev->a; in->my = ev->b;
        if (ev->c != NEX_MOUSE_RIGHT) in->up = 1;
    }
}

static inline int ui_hit(int x, int y, int mx, int my){
    return mx >= x && my >= y;
}

static inline int ui_in_rect(int x, int y, int w, int h, int mx, int my){
    return mx >= x && my >= y && mx < x + w && my < y + h;
}

static inline int ui_text_len(const char* s){
    int n = 0;
    while (s && s[n] && n < 128) n++;
    return n;
}

static inline void ui_label(Gfx* g, int x, int y, const char* s, unsigned col){
    gfx_text_u12(g, x, y, s ? s : "", col);
}

static inline void ui_panel(Gfx* g, int x, int y, int w, int h,
                            const char* title){
    gfx_fill(g, x - 2, y - 2, w + 4, h + 4, UI_C_SHADOW);
    gfx_fill(g, x, y, w, h, UI_C_PANEL);
    gfx_fill(g, x, y, w, 1, UI_C_BORDER);
    gfx_fill(g, x, y + h - 1, w, 1, UI_C_BORDER);
    gfx_fill(g, x, y, 1, h, UI_C_BORDER);
    gfx_fill(g, x + w - 1, y, 1, h, UI_C_BORDER);
    if (title && title[0]){
        gfx_fill(g, x + 1, y + 1, w - 2, 18, UI_C_PANEL_HI);
        gfx_text_u12(g, x + 8, y + 3, title, UI_C_TEXT);
    }
}

/* Button: returns 1 only on a complete press+release inside the rect. */
static inline int ui_button(Gfx* g, UiInput* in, int id,
                            int x, int y, int w, int h, const char* label){
    int over = ui_in_rect(x, y, w, h, in->mx, in->my);
    if (in->down && over) in->pressed = id;
    int clicked = 0;
    if (in->up){
        if (in->pressed == id && over) clicked = 1;
        if (in->pressed == id) in->pressed = -1;
    }
    unsigned c = UI_C_BG;
    if (over) c = (in->pressed == id) ? UI_C_PRESS : UI_C_HOVER;
    gfx_fill(g, x, y, w, h, UI_C_SHADOW);
    gfx_fill(g, x, y, w - 1, h - 1, c);
    gfx_fill(g, x, y, w - 1, 1, UI_C_BORDER);
    int tw = nx_text_w(label, NX_CJK_SMALL);
    int tx = x + (w - tw) / 2;
    int ty = y + (h - NX_CJK_SMALL) / 2;
    if (ty < y) ty = y;
    if (tx < x + 2) tx = x + 2;
    gfx_text_u12(g, tx, ty, label ? label : "", UI_C_TEXT);
    return clicked;
}

/* Checkbox / toggle.  `*on` is persistent payload state. */
static inline int ui_toggle(Gfx* g, UiInput* in, int id,
                            int x, int y, const char* label, int* on){
    if (in->down && ui_in_rect(x, y, 132, 20, in->mx, in->my))
        in->pressed = id;
    int changed = 0;
    if (in->up){
        if (in->pressed == id &&
            ui_in_rect(x, y, 132, 20, in->mx, in->my)){
            *on = !(*on);
            changed = 1;
        }
        if (in->pressed == id) in->pressed = -1;
    }
    gfx_fill(g, x, y, 18, 18, UI_C_BG);
    gfx_fill(g, x, y, 17, 17, UI_C_BORDER);
    gfx_fill(g, x + 1, y + 1, 15, 15, UI_C_BG);
    if (*on) gfx_fill(g, x + 4, y + 4, 10, 10, UI_C_ACCENT);
    gfx_text_u12(g, x + 26, y + 3, label ? label : "", UI_C_TEXT);
    return changed;
}

/* pct is clamped to 0..100. */
static inline void ui_progress(Gfx* g, int x, int y, int w, int h,
                               int pct, unsigned col){
    gfx_fill(g, x, y, w, h, UI_C_BG);
    gfx_fill(g, x, y, w - 1, h - 1, UI_C_BG);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int fill = (w - 2) * pct / 100;
    if (fill > 0) gfx_fill(g, x + 1, y + 1, fill, h - 2, col);
}

/* ---- context menu --------------------------------------------------- */
#define UI_MENU_MAX 10   /* M-062: the file manager needs 10 items */
#define UI_MENU_ROW 20

typedef struct UiMenu {
    int    open;
    int    x, y;                 /* top-left in SCREEN coordinates       */
    int    n;
    int    hover;
    int    pressed;
    char   label[UI_MENU_MAX][40];   /* UTF-8: 3 bytes per Chinese glyph */
    int    id[UI_MENU_MAX];
} UiMenu;

static inline void ui_menu_clear(UiMenu* m){
    m->open = 0; m->x = 0; m->y = 0; m->n = 0;
    m->hover = -1; m->pressed = -1;
}

static inline void ui_menu_add(UiMenu* m, int id, const char* label){
    if (!m || m->n >= UI_MENU_MAX || !label) return;
    int k = 0;
    while (label[k] && k < 39){ m->label[m->n][k] = label[k]; k++; }
    m->label[m->n][k] = 0;
    m->id[m->n] = id;
    m->n++;
}

static inline void ui_menu_open_at(UiMenu* m, int x, int y){
    if (!m) return;
    m->open = 1; m->x = x; m->y = y;
    m->hover = -1; m->pressed = -1;
}

static inline void ui_menu_close(UiMenu* m){ if (m) m->open = 0; }

/* Menu hit-test / state machine.  Call ONCE per frame before drawing.
 * Returns the selected id (>= 0) or -1.  Consumes the frame's mouse
 * pulses while open so a click cannot also reach a widget underneath.
 * `sw,sh` are the full screen (or window) bounds used for clamping. */
static inline int ui_menu_pick(UiInput* in, UiMenu* m, int sw, int sh){
    if (!in || !m || !m->open || m->n <= 0) return -1;
    int pad = 4;
    int w = 172;
    int h = m->n * UI_MENU_ROW + pad * 2;
    if (m->x < 0) m->x = 0;
    if (m->y < 0) m->y = 0;
    if (m->x + w > sw) m->x = sw - w;
    if (m->x < 0) m->x = 0;
    if (m->y + h > sh) m->y = sh - h;
    if (m->y < 0) m->y = 0;

    int inside = ui_in_rect(m->x, m->y, w, h, in->mx, in->my);
    int hi = -1;
    if (inside){
        hi = (in->my - m->y - pad) / UI_MENU_ROW;
        if (hi < 0 || hi >= m->n) hi = -1;
    }
    m->hover = hi;

    int ret = -1;
    if (in->rdown){                       /* right click dismisses */
        m->open = 0;
        in->down = 0; in->up = 0;
        return -1;
    }
    if (in->down){
        if (!inside){                     /* outside click dismisses */
            m->open = 0;
            in->down = 0; in->up = 0;
            return -1;
        }
        m->pressed = hi;
    }
    if (in->up){
        if (m->pressed >= 0 && m->pressed == hi && hi >= 0) ret = m->id[hi];
        m->pressed = -1;
        in->down = 0; in->up = 0;          /* consumed either way */
    }
    if (ret >= 0) m->open = 0;
    return ret;
}

/* Paint one band of an open menu.  `yoff` is the band's screen Y; all
 * menu coordinates stay in screen space.  Pure drawing: no state. */
static inline void ui_menu_paint(Gfx* g, const UiMenu* m, int yoff){
    if (!g || !m || !m->open || m->n <= 0) return;
    int pad = 4;
    int w = 172;
    int h = m->n * UI_MENU_ROW + pad * 2;
    int bx = m->x, by = m->y - yoff;
    gfx_fill(g, bx + 3, by + 3, w, h, UI_C_SHADOW);
    gfx_fill(g, bx, by, w - 1, h - 1, UI_C_PANEL);
    gfx_fill(g, bx, by, w - 1, 1, UI_C_BORDER);
    gfx_fill(g, bx, by + h - 2, w - 1, 1, UI_C_BORDER);
    gfx_fill(g, bx, by, 1, h - 1, UI_C_BORDER);
    gfx_fill(g, bx + w - 2, by, 1, h - 1, UI_C_BORDER);
    int hi = m->hover;
    for (int i = 0; i < m->n; i++){
        int ry = by + pad + i * UI_MENU_ROW;
        if (i == hi) gfx_fill(g, bx + 2, ry, w - 5, UI_MENU_ROW - 2, UI_C_PRESS);
        gfx_text_u12(g, bx + 10, ry + 4, m->label[i],
                     (i == hi) ? UI_C_TEXT : UI_C_DIM);
    }
}

/* Convenience for full-window payloads: pick + paint in one call. */
static inline int ui_menu_draw(Gfx* g, UiInput* in, UiMenu* m){
    if (!g || !in || !m) return -1;
    int ret = ui_menu_pick(in, m, g->w, g->h);
    ui_menu_paint(g, m, 0);
    return ret;
}

#endif /* NEXUI_H */
