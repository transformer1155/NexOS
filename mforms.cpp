// =====================================================================
//  mforms.cpp  -  native host for NexOS.Forms (the managed GUI shell)
// ---------------------------------------------------------------------
//  Two responsibilities, and deliberately nothing else:
//
//    * publish NexOS.Forms.Gfx / NexOS.Forms.Host as internal calls so
//      C# can draw and read machine state;
//    * expose a small C API so gui.cpp can paint a managed window and
//      route input into it.
//
//  Coordinate contract: managed code always works in *client* pixels
//  with the origin at the top-left of the window's content area.  This
//  file adds the window origin and clips to the client rectangle, so a
//  buggy C# app can smear inside its own window but never over the title
//  bar, the taskbar or a neighbouring window.
// =====================================================================
#include "mforms.h"
#include "clr.h"
#include "app_registry.h"
#include "nexos_compat.h"
#if defined(__x86_64__)
#include "ttf_render.h"     // render_text_ttf / ttf_render_stats (native TTF)
#endif

// ---------------------------------------------------------------------
//  Demo-only build switch (see Makefile: NEX_DEMO_ONLY).
//  Injected ONLY into mforms64.o's compile line, exactly like
//  HEADLESS_STAGE: putting it in CXX64FLAGS gives every 64-bit object a
//  different command line and make silently mixes staged objects.  The
//  value is published as a plain C function so gui_legacy.cpp can branch on
//  it at runtime without carrying the macro in its own translation unit.
//
//  NOTE: only Demo.mex still exists.  The #else branch in mforms_start()
//  (which clr_load()s "shell.mex") is a historical fallback kept for source
//  compatibility; all legacy applications and the desktop shell image were
//  removed, so NEX_DEMO_ONLY=0 is no longer a bootable configuration.
// ---------------------------------------------------------------------
#ifndef NEX_DEMO_ONLY
#define NEX_DEMO_ONLY 0
#endif
extern "C" int mforms_demo_only(void) { return NEX_DEMO_ONLY ? 1 : 0; }

// Keep-repainting flag polled by the GUI main loop.  DEFINED AT FILE SCOPE
// (outside any anonymous namespace) so both the 32-bit and the 64-bit link see
// the plain symbol "g_mforms_anim"; inside a namespace it was emitted mangled
// and the 64-bit kernel bound it to address 0.
extern "C" int g_mforms_anim = 0;

// ---------------------------------------------------------------------
//  Static-layer cache handshake with render_all() in gui_legacy.cpp.
//  1 == the host still holds a valid full-screen copy of the UI backdrop,
//  so demo_fullscreen_paint() may restore it with row copies and run ONLY
//  the dynamic managed paint.  0 == rebuild it via App.Main::PaintStatic.
//  Host.WallInvalid() (Ui.Invalidate) drops that copy on a theme change.
// ---------------------------------------------------------------------
extern "C" int g_demo_cache_hit = 0;
extern "C" void mforms_demo_cache_set(int hit) { g_demo_cache_hit = hit ? 1 : 0; }

// Display post-process settings read by gui.cpp (pixelate_framebuffer) and the
// text rasteriser.  Same rule: FILE scope, never inside the anonymous namespace.
extern "C" int g_pixel_mode  = 1;
extern "C" int g_pixel_scale = 1;
extern "C" int g_pixel_scan  = 0;
extern "C" int g_dpr         = 1;
extern "C" int g_text_aa     = 1;
#if defined(__x86_64__)
// Text coverage gamma (P2).  The state and the 4x256 LUT live in gfx_draw.inc
// (inside the anonymous namespace) and are reached through this C-linkage
// setter: a variable would not survive the namespace/linkage boundary -- the
// 64-bit link bound it to 0 and check-k64 caught it.  See gfx_draw.inc.
extern "C" int gui_set_text_gamma(int sel);
#endif

// ---- asynchronous inference worker -----------------------------------
// The 64-bit kernel owns a resumable generation job.  AiChat.cs starts it
// and polls the delta text every paint; mforms_paint_overlay() advances it
// a few transformer layers per frame.  On the 32-bit build there is no
// GGUF engine, so the icalls degrade to harmless empty results.
#if defined(__x86_64__)
extern "C" int  ai_async_start(const char* prompt, int max_new, float temp);
extern "C" int  ai_async_status(void);
extern "C" int  ai_async_take(char* out, int outsz);
extern "C" void ai_async_cancel(void);
extern "C" int  ai_async_tick(int layers);

static char g_ai_poll_buf[4096];
static int32_t h_ai_start(int32_t* a){
    const char* p = clr_str(a[0]);
    return ai_async_start(p ? p : "", 96, 0.8f);
}
static int32_t h_ai_poll(int32_t*){
    g_ai_poll_buf[0] = 0;
    ai_async_take(g_ai_poll_buf, (int)sizeof(g_ai_poll_buf));
    return clr_new_str(g_ai_poll_buf);
}
static int32_t h_ai_status(int32_t*){ return ai_async_status(); }
static int32_t h_ai_cancel(int32_t*){ ai_async_cancel(); return 0; }
#else
static int32_t h_ai_start(int32_t*)  { return -1; }
static int32_t h_ai_poll(int32_t*)   { return clr_new_str(""); }
static int32_t h_ai_status(int32_t*) { return 0; }
static int32_t h_ai_cancel(int32_t*) { return 0; }
#endif

// ---- manifest registry + APMS icalls ---------------------------------
// The 64-bit kernel parses sfs_files/apps.man at boot and owns the APMS
// event/log/screenshot subsystems.  Both are exposed verbatim to managed
// code; 32-bit builds degrade to empty results so the same Forms.cs can be
// compiled into either kernel.
#if defined(__x86_64__)
extern "C" int         apms_app_count(void);
extern "C" int         apms_app_kind(int);
extern "C" const char* apms_app_name(int);
extern "C" const char* apms_app_mex(int);
extern "C" uint32_t    apms_app_color(int);
extern "C" int         apms_app_letter(int);
extern "C" const char* apms_app_desc(int);
extern "C" int         apms_app_kind_by_mex(const char*);
extern "C" const char* apms_mex_for_kind(int);
extern "C" int         apms_event_count(void);
extern "C" int         apms_event_text(int, char*, int);
extern "C" int         apms_log_tail(char*, int);
extern "C" int         apms_capture(int);
extern "C" int         apms_report(const char*);
extern "C" void        apms_clear(void);
extern "C" void        apms_event(int, const char*, const char*);

static char g_apms_buf[1024];

static int32_t h_app_count(int32_t*)       { return apms_app_count(); }
static int32_t h_app_kind(int32_t* a)      { return apms_app_kind(a[0]); }
static int32_t h_app_name(int32_t* a)      { return clr_new_str(apms_app_name(a[0])); }
static int32_t h_app_mex(int32_t* a)       { return clr_new_str(apms_app_mex(a[0])); }
static int32_t h_app_color(int32_t* a)     { return (int32_t)apms_app_color(a[0]); }
static int32_t h_app_letter(int32_t* a)    { return apms_app_letter(a[0]); }
static int32_t h_app_desc(int32_t* a)      { return clr_new_str(apms_app_desc(a[0])); }
static int32_t h_app_kind_by_mex(int32_t* a) {
    const char* s = clr_str(a[0]);
    return apms_app_kind_by_mex(s ? s : "");
}
static int32_t h_apms_status(int32_t*)     { return apms_event_count(); }
static int32_t h_apms_event(int32_t* a) {
    g_apms_buf[0] = 0;
    apms_event_text(a[0], g_apms_buf, (int)sizeof(g_apms_buf));
    return clr_new_str(g_apms_buf);
}
static int32_t h_apms_log_tail(int32_t*) {
    g_apms_buf[0] = 0;
    apms_log_tail(g_apms_buf, 512);
    return clr_new_str(g_apms_buf);
}
static int32_t h_apms_capture(int32_t* a)  { return apms_capture(a[0]); }
static int32_t h_apms_report(int32_t* a) {
    const char* s = clr_str(a[0]);
    return apms_report(s ? s : "");
}
static int32_t h_apms_clear(int32_t*)      { apms_clear(); return 0; }
#else
static int32_t h_app_count(int32_t*)            { return 0; }
static int32_t h_app_kind(int32_t*)             { return -1; }
static int32_t h_app_name(int32_t*)             { return clr_new_str(""); }
static int32_t h_app_mex(int32_t*)              { return clr_new_str(""); }
static int32_t h_app_color(int32_t*)            { return 0x4A6FA5; }
static int32_t h_app_letter(int32_t*)           { return 'A'; }
static int32_t h_app_desc(int32_t*)             { return clr_new_str(""); }
static int32_t h_app_kind_by_mex(int32_t*)      { return -1; }
static int32_t h_apms_status(int32_t*)          { return 0; }
static int32_t h_apms_event(int32_t*)           { return clr_new_str(""); }
static int32_t h_apms_log_tail(int32_t*)        { return clr_new_str(""); }
static int32_t h_apms_capture(int32_t*)         { return -1; }
static int32_t h_apms_report(int32_t*)          { return -1; }
static int32_t h_apms_clear(int32_t*)           { return 0; }
#endif

// ---- Linux guest backend (WebView control) ----
// linux_manager.h gives us LinuxGuestFB + lifecycle functions.
// linux_guest_backend.h wraps vnc_client + linux_manager behind an interface.
extern "C" {
#include "plugins/linux_manager.h"
#include "plugins/linux_guest_backend.h"
}

// Clipboard is shared with the kernel (terminal copy/paste) so that text
// copied in a managed app can be pasted into the text terminal and vice
// versa.
extern char g_clipboard[256];
extern void clipboard_set(const char* text, int len);

// Independent-application dispatch.  Each standalone app is resident in its
// own CLR slot (1..N); the desktop (slot 0) loads them at boot and drives
// paint / input through Host.AppCall.  clr_use() swaps g_cur, which (via the
// g_* macros in clr.cpp) redirects that slot's image / heap / method table,
// so a clr_call into the target slot is fully isolated -- an app fault only
// poisons its own slot, never the desktop or sibling apps.
extern "C" int  clr_use(int slot);
extern "C" int  clr_current_slot(void);
extern "C" int  clr_load_slot(int slot, const char* filename);
extern "C" int  clr_call(const char* fqname, const int32_t* args, int nargs, int32_t* ret);

// Shared look + frame metrics, written by the desktop and read by every app
// so all windows render with the same theme / glass / edge-FX / wallpaper.
extern int  g_native_fps;          // updated each second in gui_legacy.cpp
int g_look_theme  = 0;              // 0=Light 1=Dark 2=Ocean 3=Rose
int g_look_glass  = 0;
int g_look_edgefx = 1;
int g_look_wall   = 0;
int g_native_fps  = 0;              // FPS measured in gui_legacy.cpp (both bitnesses)

// COM1 debug log.  Each freestanding TU keeps its own copy (there is no
// shared serial object to link against), so define one here too.
static inline void mf_outb(uint16_t port, uint8_t val) {
    __asm__ volatile("outb %0, %1" :: "a"(val), "Nd"(port));
}
static void serial_puts(const char* s) {
    while (s && *s) mf_outb(0x3F8, (uint8_t)*s++);
}
static void serial_putdec(int v) {
    char b[12]; int i = 0;
    if (v == 0) b[i++] = '0';
    else { int t = v; if (v < 0){ b[i++]='-'; t=-t; } while(t){ b[i++]=(char)('0'+t%10); t/=10; } }
    for (int j = i-1; j >= 0; j--) mf_outb(0x3F8, (uint8_t)b[j]);
}

// =====================================================================
//  OS API layer 0+1 icalls (osapi.cpp) -- declared at FILE scope
// ---------------------------------------------------------------------
//  LINKAGE NOTE (2026-11-12): these declarations used to sit INSIDE the
//  anonymous namespace that starts a few lines below.  A declaration inside
//  an anonymous namespace denotes a member of that namespace, so the
//  references resolved to internal-linkage symbols
//  (_ZN12_GLOBAL__N_1osapi_ic_...E) that no other translation unit can
//  define.  The 64-bit link therefore reported every osapi symbol as
//  undefined and refused to produce kernel64.elf.
//
//  The definitions live in osapi.cpp at FILE scope with ordinary C++
//  linkage, so the declarations must match: plain C++ declarations at
//  FILE scope, outside any namespace.  (They are NOT extern "C" -- that
//  would change the mangling and break the match with osapi.cpp.)
// =====================================================================
extern int32_t osapi_ic_set_last_error(int32_t*);
extern int32_t osapi_ic_get_last_error(int32_t*);
extern int32_t osapi_ic_clear_last_error(int32_t*);
extern int32_t osapi_ic_api_version(int32_t*);
extern int32_t osapi_ic_caps_mask(int32_t*);
extern int32_t osapi_ic_handle_alloc(int32_t*);
extern int32_t osapi_ic_handle_close(int32_t*);
extern int32_t osapi_ic_uid(int32_t*);
extern int32_t osapi_ic_fs_vol_mask(int32_t*);
extern int32_t osapi_ic_fs_prefix_count(int32_t*);
extern int32_t osapi_ic_fs_prefix_vol(int32_t*);
extern int32_t osapi_ic_fs_prefix_mode(int32_t*);
extern int32_t osapi_ic_fs_can_path(int32_t*);
extern int32_t osapi_ic_dev_allowed(int32_t*);
extern int32_t osapi_ic_net_port_allowed(int32_t*);
extern int32_t osapi_ic_net_addr_allowed(int32_t*);
extern int32_t osapi_ic_syscall_allowed(int32_t*);
// L2 processes + L3 glob (osapi.cpp)
extern int32_t osapi_ic_proc_spawn(int32_t*);
extern int32_t osapi_ic_proc_wait(int32_t*);
extern int32_t osapi_ic_proc_kill(int32_t*);
extern int32_t osapi_ic_proc_exit(int32_t*);
extern int32_t osapi_ic_proc_count(int32_t*);
extern int32_t osapi_ic_proc_pid_at(int32_t*);
extern int32_t osapi_ic_proc_state_at(int32_t*);
extern int32_t osapi_ic_proc_tick(int32_t*);
extern int32_t osapi_ic_proc_self_test(int32_t*);
extern int32_t osapi_ic_fs_glob(int32_t*);
// ---- OS API L12: configuration store ----
extern int32_t osapi_ic_cfg_open(int32_t*);
extern int32_t osapi_ic_cfg_get(int32_t*);
extern int32_t osapi_ic_cfg_set(int32_t*);
extern int32_t osapi_ic_cfg_del(int32_t*);
extern int32_t osapi_ic_cfg_key_at(int32_t*);
extern int32_t osapi_ic_cfg_flush(int32_t*);
extern int32_t osapi_ic_cfg_close(int32_t*);
extern int32_t osapi_ic_cfg_count(int32_t*);
extern int32_t osapi_ic_cfg_dirty(int32_t*);
extern int32_t osapi_ic_cfg_self_test(int32_t*);
// ---- OS API L4: memory (heap / arena / shm / mapping ledger) ----
extern int32_t osapi_ic_mem_heap_alloc(int32_t*);
extern int32_t osapi_ic_mem_heap_free(int32_t*);
extern int32_t osapi_ic_mem_heap_realloc(int32_t*);
extern int32_t osapi_ic_mem_heap_size(int32_t*);
extern int32_t osapi_ic_mem_heap_poke(int32_t*);
extern int32_t osapi_ic_mem_heap_peek(int32_t*);
extern int32_t osapi_ic_mem_arena_new(int32_t*);
extern int32_t osapi_ic_mem_arena_alloc(int32_t*);
extern int32_t osapi_ic_mem_arena_mark(int32_t*);
extern int32_t osapi_ic_mem_arena_release(int32_t*);
extern int32_t osapi_ic_mem_arena_used(int32_t*);
extern int32_t osapi_ic_mem_arena_free(int32_t*);
extern int32_t osapi_ic_mem_shm_create(int32_t*);
extern int32_t osapi_ic_mem_shm_open(int32_t*);
extern int32_t osapi_ic_mem_shm_size(int32_t*);
extern int32_t osapi_ic_mem_shm_close(int32_t*);
extern int32_t osapi_ic_mem_mmap(int32_t*);
extern int32_t osapi_ic_mem_unmap(int32_t*);
extern int32_t osapi_ic_mem_mappings(int32_t*);
extern int32_t osapi_ic_mem_live(int32_t*);
extern int32_t osapi_ic_mem_self_test(int32_t*);
extern int32_t osapi_ic_job_tick(int32_t*);
extern int32_t osapi_ic_proc_tick(int32_t*);
// L2
extern int32_t osapi_ic_mutex_new(int32_t*);
extern int32_t osapi_ic_mutex_lock(int32_t*);
extern int32_t osapi_ic_mutex_unlock(int32_t*);
extern int32_t osapi_ic_sem_new(int32_t*);
extern int32_t osapi_ic_sem_wait(int32_t*);
extern int32_t osapi_ic_sem_post(int32_t*);
extern int32_t osapi_ic_event_new(int32_t*);
extern int32_t osapi_ic_event_wait(int32_t*);
extern int32_t osapi_ic_event_set(int32_t*);
extern int32_t osapi_ic_event_clear(int32_t*);
extern int32_t osapi_ic_cond_new(int32_t*);
extern int32_t osapi_ic_cond_wait(int32_t*);
extern int32_t osapi_ic_cond_signal(int32_t*);
extern int32_t osapi_ic_job_start(int32_t*);
extern int32_t osapi_ic_job_status(int32_t*);
extern int32_t osapi_ic_job_progress(int32_t*);
extern int32_t osapi_ic_job_progress_total(int32_t*);
extern int32_t osapi_ic_job_cancel(int32_t*);
extern int32_t osapi_ic_job_tick(int32_t*);
extern int32_t osapi_ic_timer_new(int32_t*);
extern int32_t osapi_ic_timer_poll(int32_t*);
// L3
extern int32_t osapi_ic_vfs_resolve(int32_t*);
extern int32_t osapi_ic_file_open(int32_t*);
extern int32_t osapi_ic_file_read(int32_t*);
extern int32_t osapi_ic_file_write(int32_t*);
extern int32_t osapi_ic_file_seek(int32_t*);
extern int32_t osapi_ic_file_size(int32_t*);
extern int32_t osapi_ic_file_close(int32_t*);
extern int32_t osapi_ic_file_flush(int32_t*);
extern int32_t osapi_ic_file_rename(int32_t*);
extern int32_t osapi_ic_file_unlink(int32_t*);
extern int32_t osapi_ic_file_mkdir(int32_t*);
extern int32_t osapi_ic_dir_open(int32_t*);
extern int32_t osapi_ic_dir_next(int32_t*);
extern int32_t osapi_ic_file_lock(int32_t*);

// osapi_init / osapi_ic_self_test are called from the kernel directly.
extern void     osapi_init(void);
extern int32_t  osapi_ic_self_test(int32_t*);
extern int32_t  osapi_ic_l2l3_self_test(int32_t*);
extern int32_t  osapi_ic_proc_self_test(int32_t*);
extern int32_t  osapi_ic_l2l3_self_test(int32_t*);

// =====================================================================
//  local string helpers (freestanding: no libc)
// =====================================================================
namespace {

int slen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }

void scpy(char* d, const char* s, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}

void scat(char* d, const char* s, int cap) {
    int i = slen(d);
    int j = 0;
    while (s && s[j] && i < cap - 1) d[i++] = s[j++];
    d[i] = 0;
}

// Substring test, freestanding (no libc strstr).  Used by the BUG-9
// load-failure classifier to name which stage of clr_load() failed.
bool contains_(const char* hay, const char* needle) {
    if (!hay || !needle) return false;
    int hn = slen(hay), nn = slen(needle);
    if (nn == 0 || hn < nn) return false;
    for (int i = 0; i + nn <= hn; i++) {
        int j = 0;
        while (j < nn && hay[i + j] == needle[j]) j++;
        if (j == nn) return true;
    }
    return false;
}

// =====================================================================
//  host table + paint context
// =====================================================================
MFormsHost g_h;
bool       g_have_host = false;
bool       g_ready     = false;
char       g_report[128] = "mforms: not started";

// Current client origin and clip rectangle, in screen pixels.
// Right/bottom are exclusive.
int g_ox = 0, g_oy = 0;
int g_cl = 0, g_ct = 0, g_cr = 0, g_cbot = 0;
int g_cw = 0, g_ch = 0;          // client size handed to the managed app
int g_pan_x = 0, g_pan_y = 0;    // content scroll offset for the current paint
// Largest client-space extent drawn since the context was set.  Lets the
// window manager discover that a managed app's content overflows the client
// (and therefore needs a scrollbar) with no per-app cooperation.
int g_max_cw = 0, g_max_ch = 0;

// Pointer position in *screen* coordinates.  Kept in screen space so a
// single update per frame stays valid for every window painted after
// it; Gfx::MouseX/Y subtract the client origin on the way out.
int g_msx = -1, g_msy = -1;

// IME candidate / pre-edit popup anchor, in SCREEN pixels.  A managed text
// control publishes its caret (or input-box) origin with Host.SetImeAnchor
// while it paints; g_ox/g_oy (pan included) convert it to screen space.
// The publishing app id is kept alongside it so a paint of another window
// later in the same frame cannot steal the anchor from the focused field.
int g_paint_id      = -1;   // managed app id of the window currently painted
int g_ime_anchor_id = -1;
int g_ime_anchor_x  = -1;
int g_ime_anchor_y  = -1;

void set_context(int ox, int oy, int w, int h) {
    g_pan_x = 0; g_pan_y = 0;
    g_ox = ox; g_oy = oy;
    g_cw = w;  g_ch = h;
    g_cl = ox; g_ct = oy;
    g_cr = ox + w; g_cbot = oy + h;
    if (g_have_host) {
        if (g_cl < 0) g_cl = 0;
        if (g_ct < 0) g_ct = 0;
        if (g_cr > g_h.screen_w) g_cr = g_h.screen_w;
        if (g_cbot > g_h.screen_h) g_cbot = g_h.screen_h;
    }
    g_max_cw = w; g_max_ch = h;      // content is at least the client size
    // Every ordinary paint starts UNSCOLLED.  set_context_pan() sets these
    // right after, but a plain mforms_paint() used to inherit the pan of
    // whatever window painted last: after scrolling the File Explorer the next
    // window's W.Clear() filled at that stale offset -- outside its own client
    // rect -- so the window came up completely transparent (open a file "with
    // Notepad" right after scrolling and nothing was drawn at all).
    g_pan_x = 0; g_pan_y = 0;
}

// Pan variant: shift the drawing origin by (px,py) but keep the clip at the
// unscrolled client rect, so panned content is clipped to the window.
void set_context_pan(int ox, int oy, int w, int h, int px, int py) {
    set_context(ox, oy, w, h);
    g_pan_x = px; g_pan_y = py;
    g_ox = ox - px; g_oy = oy - py;
}

// Record a drawn client-space extent (x1,y1 = right/bottom, exclusive).
inline void track(int x1, int y1) {
    if (x1 > g_max_cw) g_max_cw = x1;
    if (y1 > g_max_ch) g_max_ch = y1;
}

// Intersect a screen-space rectangle with the clip box.
// Returns false when nothing survives.
bool clip_rect(int& x, int& y, int& w, int& h) {
    int x1 = x + w, y1 = y + h;
    if (x < g_cl) x = g_cl;
    if (y < g_ct) y = g_ct;
    if (x1 > g_cr) x1 = g_cr;
    if (y1 > g_cbot) y1 = g_cbot;
    w = x1 - x; h = y1 - y;
    return w > 0 && h > 0;
}

bool box_visible(int x, int y, int w, int h) {
    return x < g_cr && y < g_cbot && x + w > g_cl && y + h > g_ct;
}

bool box_inside(int x, int y, int w, int h) {
    return x >= g_cl && y >= g_ct && x + w <= g_cr && y + h <= g_cbot;
}

// =====================================================================
//  text clipping
// ---------------------------------------------------------------------
//  gui.cpp's text routines have no clip box, so a long label would run
//  straight out of the window.  Rather than teach Graphics about clips,
//  trim the string here: drop glyphs that fall left of the clip, stop at
//  the first glyph that would cross the right edge.  ASCII advances 8px,
//  3-byte UTF-8 (CJK) advances 16px, which matches draw_text_utf8.
// =====================================================================
constexpr int TEXTBUF = 512;
char g_textbuf[TEXTBUF];

// Returns the x at which g_textbuf should be drawn, or -1 to skip.
int clip_text(int sx, int sy, const char* s) {
    if (!s || !*s) return -1;
    if (sy + 16 <= g_ct || sy >= g_cbot) return -1;   // fully above/below

    int out = 0;
    int x   = sx;
    int startx = -1;

    while (*s) {
        unsigned char c = (unsigned char)*s;
        int adv, blen;
        if (c < 0x80) {
            if (c == '\n') break;                   // callers draw one line
            adv = 8; blen = 1;
        } else if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 &&
                                          (s[2] & 0xC0) == 0x80) {
            adv = 16; blen = 3;
        } else if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
            s += 2; continue;                       // unsupported, skip
        } else { s++; continue; }

        if (x + adv > g_cr) break;                  // would cross right edge
        if (x >= g_cl) {                            // fully visible glyph
            if (startx < 0) startx = x;
            if (out + blen >= TEXTBUF - 1) break;
            for (int i = 0; i < blen; i++) g_textbuf[out++] = s[i];
        }
        x += adv;
        s += blen;
    }
    g_textbuf[out] = 0;
    return out ? startx : -1;
}

// =====================================================================
//  NexOS.Forms.Gfx  --  drawing
//  Arguments arrive in client coordinates.
// =====================================================================
int32_t g_fill_rect(int32_t* a) {
    int x = g_ox + a[0], y = g_oy + a[1], w = a[2], h = a[3];
    track(a[0] + a[2], a[1] + a[3]);
    if (clip_rect(x, y, w, h)) g_h.fill_rect(x, y, w, h, (uint32_t)a[4]);
    return 0;
}

int32_t g_fill_round(int32_t* a) {
    int x = g_ox + a[0], y = g_oy + a[1], w = a[2], h = a[3];
    track(a[0] + a[2], a[1] + a[3]);
    if (!box_visible(x, y, w, h)) return 0;
    if (box_inside(x, y, w, h)) {
        g_h.fill_round(x, y, w, h, a[4], (uint32_t)a[5]);
    } else {
        // Partially off-screen: keep the pixels, lose the corners.
        if (clip_rect(x, y, w, h)) g_h.fill_rect(x, y, w, h, (uint32_t)a[5]);
    }
    return 0;
}

int32_t g_draw_round(int32_t* a) {
    int x = g_ox + a[0], y = g_oy + a[1], w = a[2], h = a[3];
    track(a[0] + a[2], a[1] + a[3]);
    if (box_inside(x, y, w, h)) g_h.draw_round(x, y, w, h, a[4], (uint32_t)a[5]);
    return 0;
}

int32_t g_draw_rect(int32_t* a) {
    int x = g_ox + a[0], y = g_oy + a[1], w = a[2], h = a[3];
    if (box_inside(x, y, w, h)) g_h.draw_rect(x, y, w, h, (uint32_t)a[4]);
    return 0;
}

int32_t g_draw_line(int32_t* a) {
    int x0 = g_ox + a[0], y0 = g_oy + a[1];
    int x1 = g_ox + a[2], y1 = g_oy + a[3];
    track((a[0] > a[2] ? a[0] : a[2]) + 1, (a[1] > a[3] ? a[1] : a[3]) + 1);
    // Only axis-aligned segments are clipped precisely; those are the
    // ones UI code actually draws (separators, rules, grid lines).
    if (y0 == y1) {
        if (y0 < g_ct || y0 >= g_cbot) return 0;
        if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
        if (x0 < g_cl) x0 = g_cl;
        if (x1 >= g_cr) x1 = g_cr - 1;
        if (x0 > x1) return 0;
    } else if (x0 == x1) {
        if (x0 < g_cl || x0 >= g_cr) return 0;
        if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
        if (y0 < g_ct) y0 = g_ct;
        if (y1 >= g_cbot) y1 = g_cbot - 1;
        if (y0 > y1) return 0;
    } else if (!box_inside(x0 < x1 ? x0 : x1, y0 < y1 ? y0 : y1,
                           (x0 < x1 ? x1 - x0 : x0 - x1) + 1,
                           (y0 < y1 ? y1 - y0 : y0 - y1) + 1)) {
        return 0;
    }
    g_h.draw_line(x0, y0, x1, y1, (uint32_t)a[4]);
    return 0;
}

int32_t g_fill_grad(int32_t* a) {
    int x = g_ox + a[0], y = g_oy + a[1], w = a[2], h = a[3];
    track(a[0] + a[2], a[1] + a[3]);
    if (box_inside(x, y, w, h))
        g_h.fill_grad(x, y, w, h, (uint32_t)a[4], (uint32_t)a[5]);
    return 0;
}

int32_t g_text(int32_t* a) {
    int sx = g_ox + a[0], sy = g_oy + a[1];
    track(a[0] + g_h.measure(clr_str(a[2])), a[1] + 16);
    int dx = clip_text(sx, sy, clr_str(a[2]));
    if (dx >= 0) g_h.text(dx, sy, g_textbuf, (uint32_t)a[3]);
    return 0;
}

int32_t g_text_bg(int32_t* a) {
    int sx = g_ox + a[0], sy = g_oy + a[1];
    track(a[0] + g_h.measure(clr_str(a[2])), a[1] + 16);
    int dx = clip_text(sx, sy, clr_str(a[2]));
    if (dx >= 0) g_h.text_bg(dx, sy, g_textbuf, (uint32_t)a[3], (uint32_t)a[4]);
    return 0;
}

// Text horizontally centred inside a client-space box.
int32_t g_text_center(int32_t* a) {
    const char* s = clr_str(a[3]);
    track(a[0] + a[2], a[1] + 16);
    int tw = g_h.measure(s);
    int sx = g_ox + a[0] + (a[2] - tw) / 2;
    if (sx < g_ox + a[0]) sx = g_ox + a[0];
    int sy = g_oy + a[1];
    int dx = clip_text(sx, sy, s);
    if (dx >= 0) g_h.text(dx, sy, g_textbuf, (uint32_t)a[4]);
    return 0;
}

int32_t g_fill_circle(int32_t* a) {
    int cx = g_ox + a[0], cy = g_oy + a[1], r = a[2];
    if (box_inside(cx - r, cy - r, 2 * r + 1, 2 * r + 1))
        g_h.fill_circle(cx, cy, r, (uint32_t)a[3]);
    return 0;
}

int32_t g_draw_circle(int32_t* a) {
    int cx = g_ox + a[0], cy = g_oy + a[1], r = a[2];
    if (box_inside(cx - r, cy - r, 2 * r + 1, 2 * r + 1))
        g_h.draw_circle(cx, cy, r, (uint32_t)a[3]);
    return 0;
}

// Coverage-AA annular arc.  Same all-or-nothing window clip as the circle
// wrappers; the native side additionally bounds-checks every pixel.
int32_t g_ring_aa(int32_t* a) {
    if (!g_h.ring_aa) return 0;
    int cx = g_ox + a[0], cy = g_oy + a[1], r = a[2], w = a[5];
    if (r < 1 || w < 1) return 0;
    int ext = r + w / 2 + 2;
    if (box_inside(cx - ext, cy - ext, 2 * ext + 1, 2 * ext + 1))
        g_h.ring_aa(cx, cy, r, a[3], a[4], w, (uint32_t)a[6]);
    return 0;
}

int32_t g_icon(int32_t* a) {
    int x = g_ox + a[0], y = g_oy + a[1], sz = a[2];
    track(a[0] + sz, a[1] + sz);
    if (box_inside(x, y, sz, sz))
        g_h.icon(x, y, sz, (uint32_t)a[3], (char)a[4], (uint32_t)a[5]);
    return 0;
}

int32_t g_glass(int32_t* a) {
    int x = g_ox + a[0], y = g_oy + a[1], w = a[2], h = a[3];
    if (box_inside(x, y, w, h))
        g_h.glass(x, y, w, h, a[4], (uint32_t)a[5], a[6], a[7]);
    return 0;
}

// =====================================================================
//  Extended UI primitives -- published to managed code as Gfx::* icalls
//  so the C# UI API layer can build shadows, scrims, glows, styled text
//  and pixel readback without duplicating the compositor's clipping.
//
//  EVERY new MFormsHost slot is NULL-checked.  g_h is zero-initialised and
//  is filled by a struct copy in mforms_init(); an older/staged host table
//  would otherwise leave the slot NULL and a bare indirect call would jump
//  to 0 (the exact silent triple-fault class check-k64 guards against).
// =====================================================================
int32_t g_blend_rect(int32_t* a) {
    if (!g_h.blend_rect) return 0;
    int x = g_ox + a[0], y = g_oy + a[1], w = a[2], h = a[3];
    track(a[0] + w, a[1] + h);
    if (clip_rect(x, y, w, h))
        g_h.blend_rect(x, y, w, h, (uint32_t)a[4], a[5]);
    return 0;
}

int32_t g_blend_round(int32_t* a) {
    if (!g_h.blend_round) return 0;
    int x = g_ox + a[0], y = g_oy + a[1], w = a[2], h = a[3];
    track(a[0] + w, a[1] + h);
    if (box_inside(x, y, w, h))
        g_h.blend_round(x, y, w, h, a[4], (uint32_t)a[5], a[6]);
    return 0;
}

int32_t g_glow(int32_t* a) {
    if (!g_h.glow) return 0;
    int cx = g_ox + a[0], cy = g_oy + a[1], rx = a[2], ry = a[3];
    if (rx < 1 || ry < 1) return 0;
    track(a[0] + rx, a[1] + ry);
    if (box_inside(cx - rx, cy - ry, rx * 2, ry * 2))
        g_h.glow(cx, cy, rx, ry, (uint32_t)a[4], a[5]);
    return 0;
}

int32_t g_put_pixel(int32_t* a) {
    if (!g_h.put_pixel) return 0;
    int x = g_ox + a[0], y = g_oy + a[1];
    if (box_inside(x, y, 1, 1)) g_h.put_pixel(x, y, (uint32_t)a[2]);
    return 0;
}

int32_t g_get_pixel(int32_t* a) {
    if (!g_h.get_pixel) return 0;
    int x = g_ox + a[0], y = g_oy + a[1];
    if (!box_inside(x, y, 1, 1)) return 0;
    return (int32_t)g_h.get_pixel(x, y);
}

// Styled text goes through the same clip_text()/g_textbuf path as g_text so
// partially visible strings are handled identically.  The legacy host has
// no text_bold/text_shadow slot, so fall back to plain transparent text.
int32_t g_text_bold(int32_t* a) {
    int sx = g_ox + a[0], sy = g_oy + a[1];
    const char* s = clr_str(a[2]);
    track(a[0] + g_h.measure(s), a[1] + 16);
    int dx = clip_text(sx, sy, s);
    if (dx >= 0) {
        if (g_h.text_bold) g_h.text_bold(dx, sy, g_textbuf, (uint32_t)a[3]);
        else               g_h.text(dx, sy, g_textbuf, (uint32_t)a[3]);
    }
    return 0;
}

int32_t g_text_shadow(int32_t* a) {
    int sx = g_ox + a[0], sy = g_oy + a[1];
    const char* s = clr_str(a[2]);
    track(a[0] + g_h.measure(s), a[1] + 16);
    int dx = clip_text(sx, sy, s);
    if (dx >= 0) {
        if (g_h.text_shadow)
            g_h.text_shadow(dx, sy, g_textbuf, (uint32_t)a[3], (uint32_t)a[4], a[5]);
        else
            g_h.text(dx, sy, g_textbuf, (uint32_t)a[3]);
    }
    return 0;
}

int32_t g_text_px(int32_t* a) {
    int sx = g_ox + a[0], sy = g_oy + a[1];
    int dx = clip_text(sx, sy, clr_str(a[2]));
    if (dx >= 0) g_h.text_px(dx, sy, g_textbuf, (uint32_t)a[3], a[4]);
    return 0;
}

// g_text_w(x, y, s, fg, px, weight): weighted text at an explicit glyph size.
// At px>16 the stock clip_text() (fixed 8/16px estimates) would clip the line
// far too early, so for large sizes we only do a coarse right-edge guard and
// pass the whole UTF-8 string straight through -- the native rasteriser is
// UTF-8 aware and bounds-clips each glyph itself.
int32_t g_text_w(int32_t* a) {
    int sx = g_ox + a[0], sy = g_oy + a[1];
    int px = a[4];
    const char* s = clr_str(a[2]);
    if (!g_h.text_w || !s || !*s) return 0;
    int hgt = px > 0 ? px : 16;
    int dx = sx;
    if (px > 16) {
        // coarse guard: skip only if the line origin is clearly outside the
        // clip rect; let the rasteriser handle per-glyph clipping.
        if (sy + hgt <= g_ct || sy >= g_cbot || sx >= g_cr) return 0;
        // conservative start-x clip so text scrolled off the left is skipped
        if (sx + g_h.measure_px(s, px) < g_cl) return 0;
    } else {
        dx = clip_text(sx, sy, s);
        if (dx < 0) return 0;
    }
    g_h.text_w(dx, sy, s, (uint32_t)a[3], px, a[5]);
    return 0;
}

int32_t g_measure_px(int32_t* a) {
    return g_h.measure_px(clr_str(a[0]), a[1]);
}

#if defined(__x86_64__)
// g_text_ttf(x,y,s,fg,px): the hardened TrueType path.  Same coarse clip
// discipline as g_text_w for px>16 (the stock clip_text uses fixed 8/16px
// estimates and would discard a 24px line prematurely).  The native engine
// clips every glyph to the framebuffer itself, so no further work is needed.
int32_t g_text_ttf(int32_t* a) {
    int sx = g_ox + a[0], sy = g_oy + a[1];
    int px = a[4];
    const char* s = clr_str(a[2]);
    if (!g_h.text_ttf || !s || !*s) return 0;
    int hgt = px > 0 ? px : 16;
    if (sy + hgt <= g_ct || sy >= g_cbot || sx >= g_cr) return 0;
    if (sx + ttf_measure(s, hgt) < g_cl) return 0;
    g_h.text_ttf(sx, sy, s, (uint32_t)a[3], px);
    return 0;
}

// Diagnostic counters: sel 0..5 -> hits/misses/evicts/rejects/cached/bytes.
int32_t g_ttf_stats(int32_t* a) {
    return ttf_render_stats(a[0]);
}
#endif

int32_t g_progress(int32_t* a) {
    int x = g_ox + a[0], y = g_oy + a[1], w = a[2], h = a[3];
    if (box_inside(x, y, w, h))
        g_h.progress(x, y, w, h, a[4], (uint32_t)a[5]);
    return 0;
}

int32_t g_measure(int32_t* a)  { return g_h.measure(clr_str(a[0])); }

// SFS texture cache (id -> .tex, see tools/tex_pack.py).  Coordinates are
// client-relative like every other Gfx call, so offset by the window origin
// and clip to the window box.
int32_t g_has_image(int32_t* a) {
    if (!g_h.has_image) return 0;
    return g_h.has_image(a[0]);
}
int32_t g_image(int32_t* a) {
    if (!g_h.image) return 0;
    track(a[1] + a[3], a[2] + a[4]);
    // BUG-CLIP: this used to draw with NO clip at all -- only the framebuffer
    // clipped it.  A managed app whose content overflows its window therefore
    // painted over the title bar, the caption buttons and neighbouring windows
    // (reported as "Settings options spill out of the window" and "the title
    // bar and min/max buttons disappear while scrolling").  Clip to the
    // context box like every other primitive; image_clip keeps the texture
    // mapping, so the image is CROPPED rather than squashed.
    int ix = g_ox + a[1], iy = g_oy + a[2];
    if (g_h.image_clip) {
        if (!box_visible(ix, iy, a[3], a[4])) return 0;
        g_h.image_clip(a[0], ix, iy, a[3], a[4], g_cl, g_ct, g_cr, g_cbot);
    } else {
        g_h.image(a[0], ix, iy, a[3], a[4]);
    }
    return 0;
}

int32_t g_width(int32_t*)      { return g_cw; }
int32_t g_height(int32_t*)     { return g_ch; }
int32_t g_screen_w(int32_t*)   { return (int32_t)g_h.screen_w; }
int32_t g_screen_h(int32_t*)   { return (int32_t)g_h.screen_h; }
int32_t g_mouse_x(int32_t*)    { return g_msx < 0 ? -1 : g_msx - g_ox; }
int32_t g_mouse_y(int32_t*)    { return g_msy < 0 ? -1 : g_msy - g_oy; }
int32_t g_origin_x(int32_t*)   { return g_ox; }
int32_t g_origin_y(int32_t*)   { return g_oy; }

// Arm the shared button press animation (screen coords).  The managed
// Btn class turns this into a shrink-to-half-and-restore on whichever
// W.Button/Primary/Key sits under the point.
static void press_screen(int sx, int sy) {
    int32_t a[2] = { sx, sy }, r = 0;
    clr_call("NexOS.Forms.Btn::PressScreen", a, 2, &r);
}
// Synthetic pointer position for voice / automation clicks: set the native
// cursor to (x,y) in the CURRENT client context so Gfx.MouseX/Y report it.
int32_t g_set_mouse(int32_t* a) { g_msx = a[0] + g_ox; g_msy = a[1] + g_oy; return 0; }

// =====================================================================
//  NexOS.Forms.Host  --  machine state
// =====================================================================
// NOTE: these forward to function pointers in g_h. The Makefile compiles
// this file with -fno-optimize-sibling-calls so GCC emits `call *ptr`
// instead of a tail `jmp *ptr` (the latter faults in this build).
int32_t h_mem_total(int32_t*)  { return (int32_t)g_h.mem_total_kb(); }
int32_t h_pages_free(int32_t*) { return (int32_t)g_h.mem_free_pages(); }
int32_t h_pages_used(int32_t*) { return (int32_t)g_h.mem_used_pages(); }
int32_t h_pages_all(int32_t*)  { return (int32_t)g_h.mem_total_pages(); }
int32_t h_heap_alloc(int32_t*) { return (int32_t)g_h.heap_alloc_bytes(); }
int32_t h_heap_free(int32_t*)  { return (int32_t)g_h.heap_free_bytes(); }
int32_t h_heap_ac(int32_t*)    { return (int32_t)g_h.heap_alloc_count(); }
int32_t h_heap_fc(int32_t*)    { return (int32_t)g_h.heap_free_count(); }
int32_t h_optimize(int32_t*)   { if (g_h.optimize_memory) g_h.optimize_memory(); return 0; }

int32_t h_time_h(int32_t*) { int h=0,m=0,s=0; g_h.get_time(&h,&m,&s); return h; }
int32_t h_time_m(int32_t*) { int h=0,m=0,s=0; g_h.get_time(&h,&m,&s); return m; }
int32_t h_time_s(int32_t*) { int h=0,m=0,s=0; g_h.get_time(&h,&m,&s); return s; }

int32_t h_os_name(int32_t*)    { return clr_new_str(g_h.os_name ? g_h.os_name() : "NexOS"); }
int32_t h_cpu_vendor(int32_t*) { return clr_new_str(g_h.cpu_vendor ? g_h.cpu_vendor() : "unknown"); }
int32_t h_disk_model(int32_t*) { return clr_new_str(g_h.disk_model ? g_h.disk_model() : "unknown"); }
int32_t h_disk_mb(int32_t*)    { return g_h.disk_size_mb ? (int32_t)g_h.disk_size_mb() : 0; }
int32_t h_is64(int32_t*)       { return g_h.is_64bit ? g_h.is_64bit() : 0; }
int32_t h_pci(int32_t*)        { return g_h.pci_count ? g_h.pci_count() : 0; }
int32_t h_nic(int32_t*)        { return g_h.nic_present ? g_h.nic_present() : 0; }
extern "C" int gui_cpu_load_pct(void);   // defined in gui.cpp (C linkage)
int32_t h_cpu_load(int32_t*)    { return gui_cpu_load_pct(); }

int32_t h_ticks(int32_t*) {
    uint32_t t;
    __asm__ volatile("rdtsc" : "=a"(t) :: "edx");
    return (int32_t)(t >> 10);
}

// Managed code opens an app (e.g. Notepad from the File Explorer).
int32_t h_open_app(int32_t* a) {
    if (g_h.open_app) g_h.open_app(a ? a[0] : -1);
    return 0;
}

// Always create a new window of the app (multi-instance support).
// Focus a specific managed instance (taskbar button per window).
// Show / hide the drag ghost (the dragged item follows the pointer).
extern "C" void gui_drag_ghost(int on, const char* name);
int32_t h_drag_ghost(int32_t* a) {
    gui_drag_ghost(a && a[0] ? 1 : 0, a ? clr_str(a[1]) : "");
    return 0;
}

int32_t h_activate_managed(int32_t* a) {
    if (g_h.activate_managed) g_h.activate_managed(a ? a[0] : -1);
    return 0;
}

int32_t h_open_app_new(int32_t* a) {
    if (g_h.open_app_new) g_h.open_app_new(a ? a[0] : -1);
    return 0;
}

int32_t h_close_app(int32_t* a) {
    if (g_h.close_app) g_h.close_app(a ? a[0] : -1);
    return 0;
}

int32_t h_exit_gui(int32_t*) {
    if (g_h.exit_gui) g_h.exit_gui();
    return 0;
}

// ---- sign-in -------------------------------------------------------
// The lock screen is managed code; the password hashes are not.  These
// four thunks are the only way Login.cs can reach the account database.
// h_login_check returns the uid on success (and the kernel has committed
// the session by then) or -1 when the credentials are rejected.
int32_t h_login_check(int32_t* a) {
    if (!g_h.login_check) return -1;
    return (int32_t)g_h.login_check(clr_str(a[0]), clr_str(a[1]));
}

int32_t h_login_uid(int32_t*) {
    return g_h.login_uid ? (int32_t)g_h.login_uid() : -1;
}

int32_t h_user_count(int32_t*) {
    return g_h.user_count ? (int32_t)g_h.user_count() : 0;
}

int32_t h_user_name(int32_t* a) {
    if (!g_h.user_name) return clr_new_str("");
    const char* s = g_h.user_name(a ? (int)a[0] : -1);
    return clr_new_str(s ? s : "");
}

// Monotonic milliseconds (PIT-calibrated by gui.cpp).  Used by managed
// double-click detection; unlike h_ticks its rate is known.
int32_t h_tick_ms(int32_t*) { return g_h.tick_ms ? (int32_t)g_h.tick_ms() : 0; }

// ---- independent-application dispatch ------------------------------
// Each standalone app is a separate .mex resident in its own CLR slot.  The
// desktop (slot 0) loads them at boot via Host.LoadApp and forwards paint /
// input via Host.AppCall.  All entry points go through App.Main::{WndPaint,
// WndClick, WndKey, WndDrag, Init, WndTitle} so one registration serves every
// app.
static const char* app_method_name(int mid) {
    switch (mid) {
        case 0: return "App.Main::WndPaint";
        case 1: return "App.Main::WndClick";
        case 2: return "App.Main::WndKey";
        case 3: return "App.Main::WndDrag";
        case 4: return "App.Main::Init";
        case 5: return "App.Main::WndTitle";
        default: return 0;
    }
}
static int app_method_nargs(int mid) {
    switch (mid) {
        case 0: return 4;   // x, y, w, h   (client rect, absolute)
        case 1: return 2;   // x, y         (client-relative click)
        case 2: return 1;   // ch           (keystroke)
        case 3: return 3;   // x, y, phase  (drag)
        case 4: return 1;   // appId        (Init)
        case 5: return 0;   // (title, unused)
        default: return 0;
    }
}

// Per-slot persistent-heap watermarks (see h_app_call below): the value
// is the heap level right after the app's Init() returned, i.e. everything
// the app intentionally keeps.  Paint rewinds to the frame mark; faults
// rewind to this baseline.
static uint32_t g_app_persist[CLR_MAX_VMS];

int32_t h_load_app(int32_t* a) {
    int slot = a[0];
    if (slot < 1 || slot >= CLR_MAX_VMS) return -4;
    const char* name = clr_str(a[1]);
    // Capture the caller's slot BEFORE loading: clr_load_slot() already points
    // g_cur at the new slot, so asking clr_use(slot) afterwards would return
    // the new slot itself and never restore the desktop.
    int prev = clr_current_slot();
    int rc = clr_load_slot(slot, name);
    if (rc < 0) {
        serial_puts("[APP] load FAILED slot="); serial_putdec(slot);
        serial_puts(" name="); serial_puts(name ? name : "(null)");
        serial_puts("\n");
        if (prev >= 0) clr_use(prev);
        return rc;
    }
    // Hand the slot its app id so App.Main::Init knows which app it is.
    int32_t ia[1] = { a[2] };
    int32_t r = 0;
    if (prev >= 0) {
        clr_call("App.Main::Init", ia, 1, &r);
        // Baseline the app's persistent heap: everything allocated by Init
        // (cached listings, arrays) is intended to live forever; the app
        // slot's paint/event handlers rewind against this mark (h_app_call).
        clr_use(slot);
        g_app_persist[slot] = clr_heap_mark();
        clr_use(prev);
    }
    serial_puts("[APP] loaded slot="); serial_putdec(slot);
    serial_puts(" name="); serial_puts(name ? name : "(null)");
    serial_puts("\n");
    return slot;
}

// Forward declarations for the architecture hot-swap validator (defined
// further down, after gui_wall_invalid is declared).  A swapped-in profile
// stays "pending" until one clean WndPaint validates it; a fault rolls back.
void arch_validate_ok(void);
void arch_validate_fault(void);

int32_t h_app_call(int32_t* a) {
    int slot = a[0], mid = a[1];
    if (slot < 1 || slot >= CLR_MAX_VMS) return -4;
    const char* m = app_method_name(mid);
    if (!m) return -1;
    int nargs = app_method_nargs(mid);
    int32_t args[5];
    args[0] = a[2]; args[1] = a[3]; args[2] = a[4]; args[3] = a[5]; args[4] = 0;
    int32_t r = 0;
    // Save the currently active slot (the desktop, or a nested app) and
    // restore it afterwards -- re-entrant so an app may itself call an icall.
    int save = clr_current_slot();
    if (clr_use(slot) < 0) return -1;
    // HEAP DISCIPLINE for app slots (mirrors the shell's paint wrappers):
    // the per-VM heap is a bump allocator with no collector.  WndPaint
    // allocations (strings built per frame) are rewound after the frame;
    // event handlers (Click/Key) may grow persistent state (cached
    // listings, composed strings), so their watermark is re-baselined.
    // Without this an app rendering a large directory exhausted its heap
    // in under a minute ("[CLR] fault: managed heap exhausted").
    if (mid == 0) {                              // WndPaint: rewind
        uint32_t mark = clr_heap_mark();
        if (clr_call(m, args, nargs, &r) != 0) {
            clr_heap_reset(g_app_persist[slot]); // fault: rewind to baseline
            arch_validate_fault();               // reject a pending arch swap
        } else {
            clr_heap_reset(mark);
            arch_validate_ok();                  // one clean frame confirms it
        }
    } else {                                     // event: rebaseline
        if (clr_call(m, args, nargs, &r) != 0)
            clr_heap_reset(g_app_persist[slot]);
        else
            g_app_persist[slot] = clr_heap_mark();
    }
    clr_use(save);
    return r;
}

int32_t h_set_theme(int32_t* a)  { g_look_theme  = a[0]; return 0; }
int32_t h_get_theme(int32_t*)    { return g_look_theme; }
int32_t h_set_glass(int32_t* a)  { g_look_glass  = a[0] ? 1 : 0; return 0; }
int32_t h_get_glass(int32_t*)    { return g_look_glass; }
int32_t h_set_edgefx(int32_t* a) { g_look_edgefx = a[0] ? 1 : 0; return 0; }
int32_t h_get_edgefx(int32_t*)   { return g_look_edgefx; }
int32_t h_set_wall(int32_t* a)   { g_look_wall   = a[0]; return 0; }
int32_t h_get_wall(int32_t*)     { return g_look_wall; }
int32_t h_fps(int32_t*)          { return g_native_fps; }

// Shared power-save mode (0 = animated, 1 = power save).  The desktop owns
// it locally, but an independent Settings app must be able to flip it, so it
// lives in a native global that every slot reads via Host.GetPerf().
int g_look_perf = 0;
int32_t h_set_perf(int32_t* a)   { g_look_perf = a[0] ? 1 : 0; return 0; }
int32_t h_get_perf(int32_t*)     { return g_look_perf; }

// Shared APP-OWNED DESKTOP claim.  An independent app (its own CLR slot)
// may claim the shell desktop: while claimed, the SHELL renders this slot's
// wallpaper colour + accent strip instead of the stock wallpaper.  The
// state MUST live in native globals because the claimant runs in a
// different CLR slot than the shell -- per-slot C# statics cannot see it
// (same reason as the g_look_* theme globals above).
//   a) g_desk_slot   claiming CLR slot (0 = none / stock desktop)
//   b) g_desk_bg     wallpaper colour 0x00RRGGBB
//   c) g_desk_mode   icon mode: 0 hidden / 1 grid / 2 custom
//   d) g_desk_accent accent colour strip
int g_desk_slot   = 0;
int g_desk_bg     = 0;
int g_desk_mode   = 0;
int g_desk_accent = 0;
int32_t h_desk_claim(int32_t* a) {
    g_desk_slot   = a[0];
    g_desk_bg     = a[1];
    g_desk_mode   = a[2];
    g_desk_accent = a[3];
    return 0;
}
int32_t h_desk_release(int32_t* a) {
    if (g_desk_slot == a[0]) { g_desk_slot = 0; g_desk_bg = 0; g_desk_mode = 0; g_desk_accent = 0; }
    return 0;
}
int32_t h_desk_host(int32_t*)   { return g_desk_slot; }
int32_t h_desk_bg(int32_t*)     { return g_desk_bg; }
int32_t h_desk_mode(int32_t*)   { return g_desk_mode; }
int32_t h_desk_accent(int32_t*) { return g_desk_accent; }

// Which application kinds currently have a window open.  gui.cpp owns
// the window list, so it pushes a bitmask in before each frame and the
// managed taskbar reads it back here.
uint32_t g_run_mask = 0;
int32_t h_run_mask(int32_t*) { return (int32_t)g_run_mask; }

// ---- input method (IME) status --------------------------------------
// BUG-7 fix: the pinyin IME language mode (Chinese / English) lives in
// gui.cpp and was invisible to the managed shell, so neither the native
// topbar indicator nor the C# taskbar could show it.  gui.cpp pushes the
// mode here before every frame; the managed taskbar reads it back to draw
// the "CN"/"EN" indicator, and it is ALSO what makes the native topbar
// strip drawable at all (see gui.cpp: the indicator was gated on
// !managed_desk, so it never showed in the normal managed-desktop case).
// 1 = Chinese (pinyin) mode, 0 = English mode.
uint32_t g_ime_mode = 0;
int32_t h_ime_mode(int32_t*) { return (int32_t)g_ime_mode; }

// Host.SetImeAnchor(x, y): the focused managed text control reports where
// its caret / input box starts, in CLIENT coordinates.  The compositor asks
// for it back through mforms_ime_anchor() and places the pinyin candidate
// bar just above that point.  No heap allocation: paint calls are wrapped
// in a managed-heap mark/reset, so an icall used here must be side-effect
// only.
int32_t h_set_ime_anchor(int32_t* a) {
    if (!a) return 0;
    g_ime_anchor_id = g_paint_id;
    g_ime_anchor_x  = g_ox + a[0];
    g_ime_anchor_y  = g_oy + a[1];
    return 0;
}

// ---- BUG-9: per-window paint-fault flags -----------------------------
// One slot per managed window id.  mforms_paint sets 1 when the managed
// OnPaint faulted (unbound icall, heap exhaustion, bad method) and 0 on a
// successful frame.  The compositor reads it back through
// mforms_paint_failed() to decide whether to fall back to the native drawer
// instead of showing a transparent, empty client area.
#define MFORMS_MAX_WIN NEX_APP_MAX_WINDOWS
static int g_paint_fail[MFORMS_MAX_WIN] = {0};

// Standalone handles start at NEX_APP_HANDLE_BASE; map them back into the
// fault table so they never alias the shell-managed ids.
static int paint_fail_index(int id) {
    int idx = nex_handle_index(id);
    if (idx < 0) idx = id;
    if (idx < 0 || idx >= MFORMS_MAX_WIN) return 0;
    return idx;
}
extern "C" int mforms_paint_failed(int id) {
    return g_paint_fail[paint_fail_index(id)] ? 1 : 0;
}

// ---- display scaling (devicePixelRatio) -----------------------------
// BUG-3: the shell asks for a device-pixel ratio so glyphs can be
// supersampled (see font_vec.c vec_set_dpr) and the retro post-process can
// keep full 8-bit anti-aliasing (g_text_aa in gui.cpp).  Both live in the
// kernel / font_vec.c, so this just forwards the value and invalidates the
// glyph cache, which is keyed on px alone and would otherwise keep serving
// glyphs rasterised at the old factor.
extern "C" void vec_set_dpr(int factor);
extern "C" void gui_font_cache_clear(void);
extern "C" void gui_set_text_aa(int on);
// Definitions hoisted to FILE scope (see the block after the includes): inside
// this anonymous namespace they got internal linkage and mangled names, so
// gui64.o's extern references never resolved and the 64-bit kernel bound them
// to address 0.  check-k64 now fails the build on exactly that.
// One icall covers both halves of the BUG-3 fix: the supersampling factor AND
// the AA-preserving switch.  They are meaningless apart (a 2x rasterisation is
// wasted if the retro pass then quantises the coverage away), so the shell sets
// them together and there is no separate SetTextAa entry point to forget.
int32_t h_set_dpi(int32_t* a) {
    int d = (a && a[0] > 0) ? a[0] : 1;
    if (d > 4) d = 4;
    g_dpr = d;
    vec_set_dpr(d);
    gui_set_text_aa(1);        // keep 8-bit AA while the retro mode runs
    gui_font_cache_clear();    // cache is keyed on px only -> drop old bitmaps
    return 0;
}

// Called by gui.cpp once per frame with the IME language mode.  Keeping the
// push here (rather than reading gui.cpp state directly) means the managed
// side has a single, already-declared internal call to read.
extern "C" void mforms_set_ime(int mode) { g_ime_mode = mode ? 1u : 0u; }

// ---- file system -----------------------------------------------------
//  list_files() hands back one entry per line, directories prefixed with
//  "[D] ".  Parsing that in C# would need a string API we do not have,
//  so the listing is cached here and exposed as count/name/isdir.
constexpr int FLIST_MAX = 4096;
char g_flist[FLIST_MAX];
int  g_flist_fs = -1;
int  g_flist_n  = 0;
int  g_flist_off[128];           // byte offset of each line

void flist_load(int fs) {
    if (g_flist_fs == fs) return;      // already snapshotted this frame
    g_flist[0] = 0;
    g_flist_n  = 0;
    g_flist_fs = fs;
    if (!g_h.list_files) return;
    int n = g_h.list_files(fs, g_flist, FLIST_MAX - 1);
    if (n < 0) n = 0;
    // list_files() returns the number of DIRECTORY ENTRIES, not the number of
    // bytes written.  Writing the terminator at g_flist[n] therefore truncated
    // the whole listing to `n` bytes (e.g. 12 entries -> everything past byte
    // 12 was cut).  Terminate at the end of the buffer instead: the callee may
    // write at most FLIST_MAX-1 bytes, and the split loop below stops at the
    // first NUL, so this is correct whichever contract the callback uses.
    g_flist[FLIST_MAX - 1] = 0;
    // Split in place: record each line start, terminate at newline.
    int i = 0;
    while (g_flist[i] && g_flist_n < 128) {
        g_flist_off[g_flist_n++] = i;
        while (g_flist[i] && g_flist[i] != '\n') i++;
        if (g_flist[i] == '\n') { g_flist[i] = 0; i++; }
    }
    // Trailing empty line from a final '\n'.
    while (g_flist_n > 0 && g_flist[g_flist_off[g_flist_n - 1]] == 0) g_flist_n--;
}

const char* flist_line(int fs, int idx) {
    flist_load(fs);
    if (idx < 0 || idx >= g_flist_n) return "";
    return g_flist + g_flist_off[idx];
}

int32_t h_file_count(int32_t* a) { flist_load(a[0]); return g_flist_n; }

int32_t h_file_is_dir(int32_t* a) {
    const char* l = flist_line(a[0], a[1]);
    return (l[0] == '[' && l[1] == 'D' && l[2] == ']') ? 1 : 0;
}

int32_t h_file_name(int32_t* a) {
    const char* l = flist_line(a[0], a[1]);
    if (l[0] == '[' && l[1] == 'D' && l[2] == ']') l += 3;
    while (*l == ' ') l++;
    // File names may contain spaces (e.g. desktop shortcuts "This PC.lnk",
    // "AI Agent.lnk").  The ONLY reliable name boundary is the SFS size
    // annotation " (digitsB)" the kernel appends after the name; MKFS and
    // the Desktop folder emit a bare "<name>\n" with no suffix, so for those
    // the name runs to end of line.  Stopping at the first space (the old
    // behaviour) made every space-containing file un-deletable / un-openable
    // / un-renamable, because FileDelete/Open/Rename then looked up a
    // truncated name ("This", "AI") and silently no-op'd.
    const char* end = l;
    while (end[0]) end++;                       // end -> NUL terminator
    for (const char* p = l; *p; p++) {
        if (*p == '(' && p > l && p[-1] == ' ' &&
            p[1] >= '0' && p[1] <= '9') {
            const char* q = p + 1;
            while (*q >= '0' && *q <= '9') q++;
            if (*q == 'B' && q[1] == ')') { end = p; break; }
        }
    }
    while (end > l && (end[-1] == '\n' || end[-1] == ' ')) end--;
    int len = (int)(end - l);
    char buf[64];
    if (len >= (int)sizeof(buf)) len = (int)sizeof(buf) - 1;
    for (int i = 0; i < len; i++) buf[i] = l[i];
    buf[len] = 0;
    return clr_new_str(buf);
}

// Invalidate the listing so the next query re-reads the medium.
int32_t h_file_refresh(int32_t*) { g_flist_fs = -1; return 0; }
// File Explorer folder navigation.  The medium keeps one current directory,
// so entering a folder invalidates the cached listing.
int32_t h_enter_dir(int32_t* a) {
    if (!g_h.enter_dir) return -1;
    g_flist_fs = -1;
    return g_h.enter_dir(a[0], a[1]);
}
int32_t h_dir_up(int32_t* a) {
    if (!g_h.dir_up) return -1;
    g_flist_fs = -1;
    return g_h.dir_up(a[0]);
}
// Move a file into a folder of the current directory (File Explorer drag).
// Restore a window's own directory before it touches the filesystem.
// Cross-window file move: source fs/path, file name, destination fs/path.
// Copy a file between two windows' directories (copy & paste).
// Resolve a file's byte size by NAME from the cached listing.  The kernel's
// gui_cb_file_size() only handles MKFS and returns -1 for SFS (fs==1), yet the
// SFS listing lines already carry "name (NNNB)".  Reusing the same cache that
// FileName/FileIsDir read guarantees the size always matches the displayed
// name -- including names containing spaces.  Returns -1 when the line has no
// size annotation (MKFS) so the caller can fall back to the host callback.
static int flist_size_by_name(int fs, const char* name) {
    if (!name) return -1;
    flist_load(fs);
    for (int idx = 0; idx < g_flist_n; idx++) {
        const char* l = g_flist + g_flist_off[idx];
        if (l[0] == '[' && l[1] == 'D' && l[2] == ']') continue; // dirs: no size
        while (*l == ' ') l++;
        const char* end = l;
        int size = -1;
        for (const char* p = l; *p; p++) {
            if (*p == '(' && p > l && p[-1] == ' ' &&
                p[1] >= '0' && p[1] <= '9') {
                const char* q = p + 1; int v = 0;
                while (*q >= '0' && *q <= '9') { v = v * 10 + (*q - '0'); q++; }
                if (*q == 'B' && q[1] == ')') { end = p; size = v; break; }
            }
        }
        while (end > l && (end[-1] == '\n' || end[-1] == ' ')) end--;
        int len = (int)(end - l), i = 0;
        for (; i < len && name[i]; i++) if (l[i] != name[i]) break;
        if (i == len && name[i] == 0) return size;  // -1 -> caller falls back
    }
    return -1;
}

// Size / type of a named file in the medium's current directory.
int32_t h_file_size(int32_t* a) {
    const char* name = clr_str(a[1]);
    int sz = flist_size_by_name(a[0], name);   // works for SFS (fs==1) too
    if (sz >= 0) return sz;
    if (!g_h.file_size) return -1;
    return g_h.file_size(a[0], name);
}
int32_t h_is_dir_name(int32_t* a) {
    if (!g_h.is_dir_name) return -1;
    return g_h.is_dir_name(a[0], clr_str(a[1]));
}
// Copy a byte range of a file into another directory (chunked copy / progress).
int32_t h_copy_range(int32_t* a) {
    if (!g_h.copy_range) return -1;
    int r = g_h.copy_range(a[0], clr_str(a[1]), clr_str(a[2]),
                           a[3], clr_str(a[4]), a[5], a[6]);
    if (r >= 0) g_flist_fs = -1;
    return r;
}


int32_t h_enter_path(int32_t* a) {
    if (!g_h.enter_path) return -1;
    g_flist_fs = -1;
    return g_h.enter_path(a[0], clr_str(a[1]));
}

int32_t h_move_file(int32_t* a) {
    if (!g_h.move_file) return -1;
    int r = g_h.move_file(a[0], clr_str(a[1]), a[2]);
    g_flist_fs = -1;                 // both listings changed
    return r;
}

int32_t h_cwd_path(int32_t* a) {
    static char pbuf[256];
    pbuf[0] = 0;
    if (g_h.cwd_path) g_h.cwd_path(a[0], pbuf, (int)sizeof(pbuf) - 1);
    pbuf[sizeof(pbuf) - 1] = 0;
    return clr_new_str(pbuf);
}

// File-system mutations, backed by the kernel SFS (mkfs).  These let the
// kernel-native context menus create / delete / rename files the same
// way the terminal's mkdir / rm / copy do.
int32_t h_file_mkdir(int32_t* a) {
    if (!g_h.mkdir) return -1;
    int r = g_h.mkdir(a[0], clr_str(a[1]));  // a[0]=fs, a[1]=name
    // BUG #2: a created directory changes the listing even when the mkdir
    // itself fails later in the chain, so drop the cache unconditionally.
    g_flist_fs = -1;
    return r;
}
int32_t h_file_delete(int32_t* a) {
    if (!g_h.remove) return -1;
    int r = g_h.remove(a[0], clr_str(a[1])); // a[0]=fs, a[1]=name
    g_flist_fs = -1;                 // listing changed; force re-read
    return r;
}
int32_t h_file_rename(int32_t* a) {
    if (!g_h.rename) return -1;
    int r = g_h.rename(a[0], clr_str(a[1]), clr_str(a[2])); // a[0]=fs
    g_flist_fs = -1;
    return r;
}

constexpr int TEXT_MAX = 3072;
char g_textread[TEXT_MAX + 1];

// Write buffer for Host.WriteText (settings + Notepad docs).  Large enough
// for a modest document; the kernel mkfs.create path truncates at the volume
// limit anyway, and the managed side keeps its own copy of the text.
constexpr int WRITE_MAX = 65536;
char g_textwrite[WRITE_MAX + 1];

int32_t h_read_text(int32_t* a) {
    if (!g_h.read_file) return clr_new_str("");
    int n = g_h.read_file(a[0], clr_str(a[1]),
                          (unsigned char*)g_textread, TEXT_MAX);
    if (n < 0) n = 0;
    // Managed strings are UTF-8 and NUL-terminated; scrub embedded NULs
    // and control bytes so a binary file cannot truncate the result.
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)g_textread[i];
        if (c == 0) g_textread[i] = ' ';
        else if (c < 0x20 && c != '\n' && c != '\t') g_textread[i] = '.';
    }
    g_textread[n] = 0;
    return clr_new_str(g_textread);
}

// Host.ReadHex(fs, name): read a file's RAW bytes and return them as a
// lower-case hex string (2 chars per byte).  h_read_text() scrubs control
// bytes, so a binary file would look like text; this lets the Notepad verify
// whether a file really is text and, when it is not, render a true binary
// (hex) view instead of mangled characters.
constexpr int HEXREAD_MAX = 2048;          // bytes -> up to 4096 hex chars
char g_hexread[HEXREAD_MAX];
char g_hexout[HEXREAD_MAX * 2 + 1];
int32_t h_read_hex(int32_t* a) {
    if (!g_h.read_file) return clr_new_str("");
    int n = g_h.read_file(a[0], clr_str(a[1]),
                          (unsigned char*)g_hexread, HEXREAD_MAX);
    if (n < 0) n = 0;
    const char* HX = "0123456789abcdef";
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)g_hexread[i];
        g_hexout[i * 2]     = HX[c >> 4];
        g_hexout[i * 2 + 1] = HX[c & 15];
    }
    g_hexout[n * 2] = 0;
    return clr_new_str(g_hexout);
}

// Host.WriteText(fs, name, text): persist a UTF-8 text body to stable
// storage.  Returns bytes written (>=0) or -1 on error.  Used by the
// managed shell to save personalization settings ("nexos.cfg") and Notepad
// documents.  Matches the read side's clr_str/a[] indexing convention.
//
// BUG #8 (SFS read-only penetration): the kernel's write_file callback
// already refuses every volume except MKFS(0) and its Desktop folder(3) with
// a dedicated EROFS code.  Surface that code verbatim so the managed shell
// can report "read-only medium" instead of a generic failure.
//
// BUG #2 (ghost new file): after a successful write the cached directory
// listing MUST be invalidated, otherwise FileCount()/FileName() keep serving
// the pre-create snapshot and the new file never appears in the UI.
int32_t h_write_text(int32_t* a) {
    if (!g_h.write_file) return -1;
    const char* s = clr_str(a[2]);
    int len = 0; while (s && s[len]) len++;          // local strlen (no libc in freestanding 64-bit)
    if (len > WRITE_MAX) len = WRITE_MAX;
    for (int i = 0; i < len; i++) g_textwrite[i] = s[i];
    int n = g_h.write_file(a[0], clr_str(a[1]), (const unsigned char*)g_textwrite, len);
    if (n >= 0) g_flist_fs = -1;        // BUG #2: listing changed -> force re-read
    return (int32_t)n;
}

constexpr int EXEC_MAX = 4096;
char g_execbuf[EXEC_MAX];

int32_t h_exec(int32_t* a) {
    if (!g_h.exec_command) return clr_new_str("");
    g_execbuf[0] = 0;
    g_h.exec_command(clr_str(a[0]), g_execbuf, EXEC_MAX - 1);
    g_execbuf[EXEC_MAX - 1] = 0;
    return clr_new_str(g_execbuf);
}

// Host.RunExe(name): execute a native Windows PE image through the
// win32/win64 loader and surface its windows.  This is what a double-click
// on a .exe in the File Explorer calls, so programs actually RUN instead of
// being dumped into Notepad.  Returns the window count (>=0) or a negative
// loader error code.
int32_t h_run_exe(int32_t* a) {
    if (!g_h.run_exe) return -1;
    return (int32_t)g_h.run_exe(clr_str(a[0]));
}

int32_t h_shutdown(int32_t*) { if (g_h.shutdown) g_h.shutdown(); return 0; }
int32_t h_reboot(int32_t*)   { if (g_h.reboot)   g_h.reboot();   return 0; }

int32_t h_log(int32_t* a) { serial_puts(clr_str(a[0])); serial_puts("\n"); return 0; }

int32_t h_http_get(int32_t* a) {
    if (!g_h.http_get) return clr_new_str("");
    const char* r = g_h.http_get(clr_str(a[0]));
    return clr_new_str(r ? r : "");
}

// A one-character managed string.  Managed code has no char[]->string
// constructor, so text entry (terminal, notepad) builds strings a glyph
// at a time through this.  The argument is a Unicode codepoint, encoded
// here as UTF-8 so CJK input survives the C# <-> runtime boundary.
int32_t h_charstr(int32_t* a) {
    uint32_t cp = (uint32_t)a[0];
    char b[8];
    int n = 0;
    if (cp < 0x80) {
        b[n++] = (char)cp;
    } else if (cp < 0x800) {
        b[n++] = (char)(0xC0 | (cp >> 6));
        b[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        b[n++] = (char)(0xE0 | (cp >> 12));
        b[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        b[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x110000) {
        b[n++] = (char)(0xF0 | (cp >> 18));
        b[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        b[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        b[n++] = (char)(0x80 | (cp & 0x3F));
    }
    b[n] = 0;
    return clr_new_str(b);
}

// Host.GetClipboard(): return the shared kernel clipboard as a managed string.
int32_t h_clip_get(int32_t*) {
    return clr_new_str(g_clipboard);
}

// Host.SetAnim(on): the managed shell asks the host to keep repainting so
// its animations (AI desktop thinking dots, typewriter reveal) can progress.
// The GUI main loop polls g_mforms_anim and throttles render_all() to ~30 fps
// while set, because between input events nothing else triggers a repaint.
// NOTE: the definition moved to file scope below -- inside this anonymous
// namespace it was emitted as _ZN12_GLOBAL__N_1..g_mforms_animE, so
// gui64.o's extern reference never resolved and check-k64 rejected the link.
int32_t h_set_anim(int32_t* a) { g_mforms_anim = (a && a[0]) ? 1 : 0; return 0; }

// Host.WallInvalid(): the managed shell changed what the wallpaper/desktop layer
// looks like (desktop switch, animated AI desktop).  Drop the host's cached
// copy so the next desktop repaint re-runs the managed paint instead of
// re-blitting a stale snapshot.  Throttled inside the host.
extern "C" void gui_wall_invalid(void);
int32_t h_wall_invalid(int32_t*) { gui_wall_invalid(); return 0; }

// =====================================================================
//  Reconfigurable kernel architecture  --  hot-swappable profiles (MVP)
// ---------------------------------------------------------------------
// The architecture is no longer a compile-time constant.  A profile bundles
// a set of strategy choices (theme / glass / edge effects / wallpaper /
// power mode / text rendering backend).  Applying one NEVER restarts the CLR
// or the GUI: it builds a SHADOW MFormsHost table off to the side, then
// atomically publishes it by a single struct assignment (the kernel is
// cooperative -- no preemption -- so this cannot tear).  The previous table
// and look-state are kept as a rollback point.  A pending swap is confirmed
// after one clean WndPaint and rejected (rolled back) on the first fault.
//
// This is the minimal end-to-end proof of the design in
// build/reconfigurable_kernel_design.md: profile -> validate -> shadow build
// -> atomic swap -> migrate -> fault rollback, all with zero reboot.
// =====================================================================
struct ArchProfile {
    const char* name;
    int theme;       // g_look_theme
    int glass;       // g_look_glass
    int edgefx;      // g_look_edgefx
    int wall;        // g_look_wall
    int perf;        // g_look_perf
    int boldText;    // 1 -> shadow.text = text_bold backend
    int compute_slice;  // CPU-bound quantum: Leibniz iterations per paint tick
};

// Built-in profiles.  Index 0 is the "factory" architecture.
// The last two are the CPU-bound test architectures: they differ ONLY in
// compute_slice (500 vs 50000), so hot-swapping between them proves that an
// architecture switch can live-take-over a running compute task and change
// its throughput, not just its looks.  Iteration state lives in the managed
// Demo slot and is therefore preserved across the swap.
static const ArchProfile g_arch_profiles[] = {
    { "Balanced",  0, 1, 1, 0, 0, 0,  500 },  // Light, glass + edge FX, normal text
    { "Night",     1, 0, 1, 0, 0, 0,  500 },  // Dark, no glass (perf), normal text
    { "HighVis",   2, 0, 0, 0, 0, 1,  500 },  // Ocean, bold text backend
    { "Eclipse",   3, 1, 1, 0, 1, 1,  500 },  // Rose, glass + bold + power-save
    { "Pi_Coop",   0, 1, 1, 0, 0, 0,  500 },  // cooperation first: 500 iters/tick, silky UI
    { "Pi_Turbo",  2, 0, 0, 0, 0, 0, 50000 },  // compute first: 50000 iters/tick,榨干 CPU
};
static const int ARCH_PROFILE_COUNT =
    (int)(sizeof(g_arch_profiles) / sizeof(g_arch_profiles[0]));

static MFormsHost g_arch_saved_h;   // rollback point: previous host table
static MFormsHost g_arch_pristine;  // factory table: source of the normal text backend
static int  g_arch_has_pristine = 0;
static int  g_arch_saved_theme = 0, g_arch_saved_glass = 0;
static int  g_arch_saved_edgefx = 0, g_arch_saved_wall = 0;
static int  g_arch_saved_perf = 0;
static int  g_arch_cur    = 0;      // currently published profile index
static int  g_arch_gen    = 0;      // swap generation (increments per apply)
static int  g_arch_pending = 0;     // 1 = awaiting validation after a swap
static int  g_arch_rollbacks = 0;   // diagnostics: how many swaps were rejected

static void arch_publish_look(const ArchProfile& p) {
    g_look_theme  = p.theme;
    g_look_glass  = p.glass;
    g_look_edgefx = p.edgefx;
    g_look_wall   = p.wall;
    g_look_perf   = p.perf;
}

// Restore the exact look-state captured before the pending swap.
static void arch_restore_look(void) {
    g_look_theme  = g_arch_saved_theme;
    g_look_glass  = g_arch_saved_glass;
    g_look_edgefx = g_arch_saved_edgefx;
    g_look_wall   = g_arch_saved_wall;
    g_look_perf   = g_arch_saved_perf;
}

// Paint validator, called from h_app_call's WndPaint branch.
void arch_validate_ok(void) {
    if (g_arch_pending) g_arch_pending = 0;  // one clean frame confirms swap
}
void arch_validate_fault(void) {
    if (!g_arch_pending) return;
    g_h = g_arch_saved_h;                     // atomic restore of the vtable
    arch_restore_look();
    g_arch_pending = 0;
    g_arch_rollbacks++;
    gui_wall_invalid();
}

// Host.ApplyArch(idx): validate -> shadow-build -> atomic swap -> migrate.
// Returns the new generation on success, negative on invalid input.
int32_t h_arch_apply(int32_t* a) {
    int idx = a[0];
    if (idx < 0 || idx >= ARCH_PROFILE_COUNT) return -1;
    if (!g_have_host) return -2;
    const ArchProfile& p = g_arch_profiles[idx];

    // Capture the factory table once: it is the permanent source of the
    // normal text backend, so switching bold->normal cannot accidentally
    // "restore" a bold backend from a previously-swapped table.
    if (!g_arch_has_pristine) { g_arch_pristine = g_h; g_arch_has_pristine = 1; }

    // 1) snapshot the CURRENT active table + look-state as rollback point
    g_arch_saved_h     = g_h;
    g_arch_saved_theme = g_look_theme;
    g_arch_saved_glass = g_look_glass;
    g_arch_saved_edgefx= g_look_edgefx;
    g_arch_saved_wall  = g_look_wall;
    g_arch_saved_perf  = g_look_perf;

    // 2) build the SHADOW table: copy the live table, then rewrite the policy
    //    slots.  Swapping the text backend changes every later Gfx.Text call
    //    without touching a single app -- visible proof of a live arch swap.
    MFormsHost shadow = g_h;
    if (p.boldText && shadow.text_bold) shadow.text = shadow.text_bold;
    else                                shadow.text = g_arch_pristine.text;
    // normal text always comes from the captured factory table; bold from
    // the live table's own text_bold slot (identical signature).

    // 3) atomic publish: one struct assignment, no preemption in this kernel
    g_h = shadow;

    // 4) migrate strategy state and invalidate cached static layer
    arch_publish_look(p);
    g_arch_cur = idx;
    g_arch_gen++;
    g_arch_pending = 1;
    gui_wall_invalid();
    // Serial trace: proves the compute strategy travels WITH the architecture
    // swap.  Managed iteration state is untouched; only the slice changes.
    serial_puts("[ARCH] apply idx=");
    serial_putdec(idx);
    serial_puts(" name=");
    serial_puts(g_arch_profiles[idx].name);
    serial_puts(" gen=");
    serial_putdec(g_arch_gen);
    serial_puts(" compute_slice=");
    serial_putdec(p.compute_slice);
    serial_puts("\n");
    return g_arch_gen;
}

// Host.ArchInfo(sel): 0=current idx 1=generation 2=pending
//                     3=profile count 4=rollbacks 5..=profile name chars
//                     100=current profile's compute_slice
int32_t h_arch_info(int32_t* a) {
    int sel = a[0];
    switch (sel) {
        case 0: return g_arch_cur;
        case 1: return g_arch_gen;
        case 2: return g_arch_pending;
        case 3: return ARCH_PROFILE_COUNT;
        case 4: return g_arch_rollbacks;
        case 100:
            if (g_arch_cur < 0 || g_arch_cur >= ARCH_PROFILE_COUNT) return 0;
            return g_arch_profiles[g_arch_cur].compute_slice;
        default: {
            if (g_arch_cur < 0 || g_arch_cur >= ARCH_PROFILE_COUNT) return 0;
            const char* n = g_arch_profiles[g_arch_cur].name;
            int off = sel - 5;
            if (off < 0) return 0;
            return (unsigned char)n[off];  // 0 terminator ends the string
        }
    }
}

// Host.GetComputeSlice(): the CPU-bound quantum of the ACTIVE architecture.
// The managed compute loop calls this every tick, so a live arch swap
// instantly changes how many Leibniz iterations run per frame -- without
// restarting the app or losing its accumulated Pi / iteration state.
int32_t h_get_compute_slice(int32_t*) {
    if (g_arch_cur < 0 || g_arch_cur >= ARCH_PROFILE_COUNT) return 500;
    return g_arch_profiles[g_arch_cur].compute_slice;
}

// Host.ArchName(idx, out) is avoided (no array marshalling): the managed side
// reads the name one char at a time via ArchInfo(5+off).

// Host.PanX()/PanY(): the content scroll offset the host is currently applying
// to this paint.  Managed apps that own viewport-fixed chrome (a status bar, a
// pinned header) must offset it by this amount so it cancels out -- the host
// shifts EVERY primitive by (-panX,-panY) to implement scrolling.
int32_t h_pan_x(int32_t*) { return g_pan_x; }
int32_t h_pan_y(int32_t*) { return g_pan_y; }

// Host.WallpaperCount(): how many user wallpapers were packed from
// assets/wallpapers/ and loaded at boot.  The managed shell cycles through
// 1 + count wallpapers (index 0 is the built-in one), so dropping another PNG
// in that folder is all it takes to add one.
extern "C" int gui_wallpaper_count(void);
int32_t h_wallpaper_count(int32_t*) { return gui_wallpaper_count(); }

// Host.Repaint(): repaint the whole GUI synchronously, before a long blocking
// host call.  The managed shell paints its "busy" placeholder, calls this, and
// then runs the blocking call, so the placeholder frame is on screen for the
// whole stall instead of the window appearing dead.  Cheap enough to call once
// per user-visible operation (~one full managed frame).
extern "C" void gui_repaint_now(void);
int32_t h_repaint(int32_t*) { gui_repaint_now(); return 0; }

extern "C" void gui_win_action(int id, int code);
int32_t h_win_action(int32_t* a) {
    int id  = (a && a[0]) ? a[0] : -1;
    int code = (a && a[1]) ? a[1] : 0;
    gui_win_action(id, code);
    return 0;
}

// Host.SetPixel(mode, scale, scan): the managed shell (Theme) pushes its
// retro "pixel / CRT monitor" settings down to the kernel so the single
// framebuffer post-process in gui.cpp::pixelate_framebuffer() can read them.
//   mode  : 0 off, 1 on
//   scale : block size in pixels (1 = full detail, >1 = chunkier pixels)
//   scan  : 0 off, 1 on (CRT scanline darkening)
// g_pixel_mode / g_pixel_scale / g_pixel_scan are DEFINED at FILE scope (see
// the block after the includes) for the same reason as g_mforms_anim.
int32_t h_set_pixel(int32_t* a) {
    g_pixel_mode  = (a && a[0]) ? 1 : 0;
    g_pixel_scale = (a && a[1] > 1) ? a[1] : 1;
    g_pixel_scan  = (a && a[2]) ? 1 : 0;
    return 0;
}

#if defined(__x86_64__)
// Host.SetTextGamma(sel): the managed shell pushes Theme.TextGamma here.
// Unknown values fall back to the 1.30 default instead of leaving the
// rasteriser with a selector it does not understand.  Returns the value
// actually stored so the shell can confirm what took effect.
int32_t h_set_text_gamma(int32_t* a) {
    /* Clamping lives in gui_set_text_gamma() so there is exactly one place that
     * decides what an out-of-range value means.  It returns what took effect. */
    return (int32_t)gui_set_text_gamma(a ? a[0] : 2);
}
#endif

// Force the compositor to repaint its cached managed layers on the next
// frame (see gui.cpp).  Defined in gui.cpp; the 64-bit stub lives there too.
extern "C" void gui_invalidate_managed(void);

// NOTE: Host.SetPerf / Host.GetPerf resolve to the g_look_perf definition
// further up (mforms.cpp ~line 976), which is the power-save global the
// managed desktop and Settings app read every frame.  A duplicate handler
// that instead called gui_set_perf_opt() used to live here; it collided with
// the name and has been removed.  gui_set_perf_opt() (defined in
// gui_legacy.cpp) remains available but is not wired to Host.SetPerf so the
// managed power-save contract stays unambiguous.

// Host.SetWindowTransparent(on): toggle "whole window fully transparent".
// Forwards to the kernel compositor (gui.cpp); the kernel re-composites the
// desktop so every window's glassy chrome drops to zero opacity.
extern "C" void gui_set_window_transparent(int on);
int32_t h_set_window_transparent(int32_t* a) {
    gui_set_window_transparent((a && a[0]) ? 1 : 0);
    return 0;
}

// Host.SetClipboard(text): copy a managed string into the shared clipboard.
int32_t h_clip_set(int32_t* a) {
    const char* s = clr_str(a[0]);
    int len = slen(s);
    clipboard_set(s, len);
    return 0;
}

// ---- BUG-9: download icalls (previously unbound) ---------------------
// The managed shell declares Host.DownloadFile / DownloadAsync /
// DownloadStatus / DownloadCancel as InternalCall, but no native
// implementation was ever registered.  An unbound icall makes call_icall()
// fault, which aborts the managed method -- and when that happens inside a
// paint the client area is left empty, i.e. the transparent-window symptom.
// Register honest stubs instead: no HTTP client is wired to this bridge yet,
// so report "unsupported" rather than taking the CLR down.  Host.HttpGet
// remains the working network path.
int32_t h_download_file(int32_t* a) {
    (void)a;
    serial_puts("[MFORMS] Host.DownloadFile requested but not wired to the kernel\n");
    return -1;                      // -1 = unsupported
}
int32_t h_download_async(int32_t* a) {
    (void)a;
    serial_puts("[MFORMS] Host.DownloadAsync requested but not wired to the kernel\n");
    return -1;
}
int32_t h_download_status(int32_t* a) {
    (void)a;
    // A JSON-ish snapshot the managed side can parse without a second call.
    return clr_new_str("{\"code\":\"unsupported\",\"state\":\"idle\",\"total\":0,\"received\":0,\"percent\":0,\"slices\":0,\"done\":0,\"bps\":0}");
}
int32_t h_download_cancel(int32_t* a) {
    (void)a;
    return -1;
}

// =====================================================================
//  Linux guest / VNC framebuffer (WebView icalls)
// =====================================================================

// Host.LinuxStart(url): kick the linux_manager lifecycle.
int32_t h_linux_start(int32_t* a) {
    const char* url = clr_str(a && a[0] ? a[0] : 0);
    (void)url;  // reserved for future URL hint, currently ignored
    linux_manager_start();
    return 1;
}

// Host.LinuxStop(): shutdown the lifecycle.
int32_t h_linux_stop(int32_t* a) {
    linux_manager_stop();
    return 0;
}

// Host.LinuxActive(): returns 1 when LinuxGuestFB has a live frame.
int32_t h_linux_active(int32_t* a) {
    return linux_manager_active();
}

// Host.LinuxFb(): read the LinuxGuestFB shared struct.
// Returns 1 when ready, 0 when no framebuffer yet.
// Also writes 4 global statics that C# reads after the call.
extern "C" { int g_webview_fbptr = 0; int g_webview_fbw = 0; int g_webview_fbh = 0; int g_webview_fbcap = 0; }
int32_t h_linux_fb(int32_t* a) {
    LinuxGuestFB* fb = linux_manager_fb();
    if (!fb || !fb->have_frame) { g_webview_fbptr = 0; g_webview_fbw = 0; g_webview_fbh = 0; g_webview_fbcap = 0; return 0; }
    g_webview_fbptr = (int)(intptr_t)fb->fb_buf;
    g_webview_fbw    = fb->fb_w;
    g_webview_fbh    = fb->fb_h;
    g_webview_fbcap  = fb->cap;
    return 1;
}

// Host.LinuxFbW/H/Cap: cached FB dimension readers (called after LinuxFb).
int32_t h_linux_fbw(int32_t* a)   { (void)a; return g_webview_fbw;   }
int32_t h_linux_fbh(int32_t* a)   { (void)a; return g_webview_fbh;   }
int32_t h_linux_fbcap(int32_t* a) { (void)a; return g_webview_fbcap; }

// ---- Audio output (64-BIT ONLY) ---------------------------------------
// Guarded because mforms.cpp is compiled into BOTH kernels, and the 32-bit
// kernel's linked image sits 68 bytes below the EBDA at 0x9FC00.  These
// handlers plus their three icall table entries cost enough to push it over
// ("kernel.bin grew into the EBDA -- shrink the image").  The 32-bit kernel
// has no sound driver at all, so it has nothing to expose; leaving the
// entries out is the honest arrangement, not a limitation.
#if defined(__x86_64__)
// Host.AudioAvailable() -> 1 when an HD Audio codec is up.
int32_t h_audio_available(int32_t* a) {
    (void)a;
    if (!g_h.audio_available) return 0;
    return g_h.audio_available();
}

// Host.AudioInfo() -> one-line driver status for the Control Panel.
int32_t h_audio_info(int32_t* a) {
    (void)a;
    static char abuf[128];
    abuf[0] = 0;
    if (g_h.audio_info) g_h.audio_info(abuf, (int)sizeof(abuf) - 1);
    abuf[sizeof(abuf) - 1] = 0;
    return clr_new_str(abuf);
}

// Host.AudioPlay(pcmPtr, nframes) -> bytes consumed, or -1.
// The managed side cannot hand over a raw buffer, so this takes PCM packed
// into a managed STRING of little-endian 16-bit samples.  MiniCLR has no
// arrays-across-the-boundary, but clr_str gives us the bytes directly, and
// the Audio Player builds that string from the data chunk it already parsed.
int32_t h_audio_play(int32_t* a) {
    if (!g_h.audio_play) return -1;
    const char* s = clr_str(a[0]);              // PCM bytes, 16-bit LE pairs
    int want = (int)a[1];                       // how many frames were offered
    if (!s || want <= 0) return -1;
    int have = 0; while (s[have] && have < (want * 4)) have++;
    if (have < 4) return -1;
    // Re-interpret the string bytes as int16_t samples.  Alignment is not
    // guaranteed, so copy into an aligned scratch buffer first.
    static int16_t pcm[4096];
    int n = have / 2;
    if (n > 4096) n = 4096;
    const unsigned char* src = (const unsigned char*)s;
    for (int i = 0; i < n; i++) {
        pcm[i] = (int16_t)((uint16_t)src[i * 2] | ((uint16_t)src[i * 2 + 1] << 8));
    }
    return g_h.audio_play(pcm, n / 2);          // n/2 = stereo frames
}
#endif  // __x86_64__ : audio output exists only on the 64-bit kernel

// Host.LinuxInput(mx,my,buttons,key): forward a mouse/key event to VNC.
extern "C" { int gui_linux_input(int mx, int my, int buttons, int key); }
int32_t h_linux_input(int32_t* a) {
    if (!a) return 0;
    return gui_linux_input(a[0], a[1], a[2], a[3]);
}

// Host.LinuxBlit(dstX,dstY,dstW,dstH,srcX,srcY): blit rect from LinuxGuestFB
// into window client area at (dstX,dstY).  srcX/srcY is the top-left offset
// within the framebuffer.  Calls gui_blit_pixels (already exposed by gui.cpp).
extern "C" { void gui_blit_pixels(int x, int y, int w, int h, const uint32_t* src); }
int32_t h_linux_blit(int32_t* a) {
    if (!a) return 0;
    LinuxGuestFB* fb = linux_manager_fb();
    if (!fb || !fb->fb_buf) return 0;
    int dx = a[0], dy = a[1], dw = a[2], dh = a[3];
    int sx = a[4], sy = a[5];
    int cap = fb->fb_w * fb->fb_h;
    if (dw <= 0 || dh <= 0) return 0;
    if (sx < 0) sx = 0;
    if (sy < 0) sy = 0;
    if (sx + dw > fb->fb_w) dw = fb->fb_w - sx;
    if (sy + dh > fb->fb_h) dh = fb->fb_h - sy;
    if (dw <= 0 || dh <= 0) return 0;
    // Blit row by row to respect the VNC framebuffer's strided layout.
    for (int r = 0; r < dh; r++)
    {
        const uint32_t* row = fb->fb_buf + (sy + r) * fb->fb_w + sx;
        gui_blit_pixels(dx, dy + r, dw, 1, row);
    }
    return 1;
}

// =====================================================================
//  registration
// =====================================================================
struct Reg { const char* name; clr_icall_fn fn; };

// (The osapi icall declarations live at FILE scope near the top of this
// file -- they must NOT be inside the anonymous namespace, or the linker
// looks for internal-linkage symbols that osapi.cpp never defines.)

const Reg g_regs[] = {
    // ---- Gfx ----
    { "NexOS.Forms.Gfx::FillRect",    g_fill_rect    },
    { "NexOS.Forms.Gfx::FillRound",   g_fill_round   },
    { "NexOS.Forms.Gfx::DrawRound",   g_draw_round   },
    { "NexOS.Forms.Gfx::DrawRect",    g_draw_rect    },
    { "NexOS.Forms.Gfx::DrawLine",    g_draw_line    },
    { "NexOS.Forms.Gfx::Gradient",    g_fill_grad    },
    { "NexOS.Forms.Gfx::Text",        g_text         },
    { "NexOS.Forms.Gfx::TextBg",      g_text_bg      },
    { "NexOS.Forms.Gfx::TextCenter",  g_text_center  },
    { "NexOS.Forms.Gfx::FillCircle",  g_fill_circle  },
    { "NexOS.Forms.Gfx::DrawCircle",  g_draw_circle  },
    { "NexOS.Forms.Gfx::RingAA",      g_ring_aa      },
    { "NexOS.Forms.Gfx::Icon",        g_icon         },
    { "NexOS.Forms.Gfx::Progress",    g_progress     },
    { "NexOS.Forms.Gfx::Glass",       g_glass        },
    { "NexOS.Forms.Gfx::TextPx",      g_text_px      },
    { "NexOS.Forms.Gfx::TextW",       g_text_w       },
#if defined(__x86_64__)
    { "NexOS.Forms.Gfx::TextTtf",     g_text_ttf     },
    { "NexOS.Forms.Gfx::TtfStats",    g_ttf_stats    },
#endif
    { "NexOS.Forms.Gfx::MeasurePx",   g_measure_px   },
    { "NexOS.Forms.Gfx::HasImage",    g_has_image    },
    { "NexOS.Forms.Gfx::Image",       g_image        },
    { "NexOS.Forms.Gfx::Measure",     g_measure      },
    { "NexOS.Forms.Gfx::Width",       g_width        },
    { "NexOS.Forms.Gfx::Height",      g_height       },
    { "NexOS.Forms.Gfx::ScreenW",     g_screen_w     },
    { "NexOS.Forms.Gfx::ScreenH",     g_screen_h     },
    { "NexOS.Forms.Gfx::MouseX",      g_mouse_x      },
    { "NexOS.Forms.Gfx::MouseY",      g_mouse_y      },
    { "NexOS.Forms.Gfx::SetMouse",    g_set_mouse    },
    // ---- extended UI primitives (mforms.h / MFormsHost) ---------------
    { "NexOS.Forms.Gfx::BlendRect",   g_blend_rect   },
    { "NexOS.Forms.Gfx::BlendRound",  g_blend_round  },
    { "NexOS.Forms.Gfx::Glow",        g_glow         },
    { "NexOS.Forms.Gfx::Pixel",       g_put_pixel    },
    { "NexOS.Forms.Gfx::ReadPixel",   g_get_pixel    },
    { "NexOS.Forms.Gfx::TextBold",    g_text_bold    },
    { "NexOS.Forms.Gfx::TextShadow",  g_text_shadow  },
    { "NexOS.Forms.Gfx::OriginX",     g_origin_x     },
    { "NexOS.Forms.Gfx::OriginY",     g_origin_y     },
    // ---- Host ----
    { "NexOS.Forms.Host::MemTotalKb",   h_mem_total   },
    { "NexOS.Forms.Host::PagesFree",    h_pages_free  },
    { "NexOS.Forms.Host::PagesUsed",    h_pages_used  },
    { "NexOS.Forms.Host::PagesTotal",   h_pages_all   },
    { "NexOS.Forms.Host::HeapAlloc",    h_heap_alloc  },
    { "NexOS.Forms.Host::HeapFree",     h_heap_free   },
    { "NexOS.Forms.Host::HeapAllocCnt", h_heap_ac     },
    { "NexOS.Forms.Host::HeapFreeCnt",  h_heap_fc     },
    { "NexOS.Forms.Host::Optimize",     h_optimize    },
    { "NexOS.Forms.Host::Hour",         h_time_h      },
    { "NexOS.Forms.Host::Minute",       h_time_m      },
    { "NexOS.Forms.Host::Second",       h_time_s      },
    { "NexOS.Forms.Host::OsName",       h_os_name     },
    { "NexOS.Forms.Host::CpuVendor",    h_cpu_vendor  },
    { "NexOS.Forms.Host::DiskModel",    h_disk_model  },
    { "NexOS.Forms.Host::DiskSizeMb",   h_disk_mb     },
    { "NexOS.Forms.Host::Is64Bit",      h_is64        },
    { "NexOS.Forms.Host::PciCount",     h_pci         },
    { "NexOS.Forms.Host::NicPresent",   h_nic         },
    { "NexOS.Forms.Host::CpuLoad",      h_cpu_load    },
    { "NexOS.Forms.Host::Ticks",        h_ticks       },
    { "NexOS.Forms.Host::TickMs",       h_tick_ms     },
    { "NexOS.Forms.Host::SetAnim",      h_set_anim    },
    { "NexOS.Forms.Host::WallInvalid",  h_wall_invalid },
    { "NexOS.Forms.Host::PanX",         h_pan_x       },
    { "NexOS.Forms.Host::PanY",         h_pan_y       },
    { "NexOS.Forms.Host::WallpaperCount", h_wallpaper_count },
    { "NexOS.Forms.Host::Repaint",      h_repaint     },
    { "NexOS.Forms.Host::RunningMask",  h_run_mask    },
    { "NexOS.Forms.Host::ImeMode",     h_ime_mode    },
    { "NexOS.Forms.Host::SetImeAnchor", h_set_ime_anchor },
    { "NexOS.Forms.Host::SetDpi",      h_set_dpi     },
    { "NexOS.Forms.Host::FileCount",    h_file_count  },
    { "NexOS.Forms.Host::FileName",     h_file_name   },
    { "NexOS.Forms.Host::FileIsDir",    h_file_is_dir },
    { "NexOS.Forms.Host::FileRefresh",  h_file_refresh},
    { "NexOS.Forms.Host::EnterDir",     h_enter_dir   },
    { "NexOS.Forms.Host::DirUp",        h_dir_up      },
    { "NexOS.Forms.Host::CwdPath",      h_cwd_path    },
    { "NexOS.Forms.Host::EnterPath",     h_enter_path  },
    { "NexOS.Forms.Host::FileSize",       h_file_size   },
    { "NexOS.Forms.Host::IsDirByName",    h_is_dir_name },
    { "NexOS.Forms.Host::CopyRange",      h_copy_range  },
    { "NexOS.Forms.Host::FileMkDir",    h_file_mkdir  },
    { "NexOS.Forms.Host::FileDelete",   h_file_delete },
    { "NexOS.Forms.Host::FileRename",   h_file_rename },
    { "NexOS.Forms.Host::ReadText",     h_read_text   },
    { "NexOS.Forms.Host::ReadHex",      h_read_hex    },
    { "NexOS.Forms.Host::WriteText",    h_write_text  },
    { "NexOS.Forms.Host::Exec",         h_exec        },
    { "NexOS.Forms.Host::AiStart",      h_ai_start    },
    { "NexOS.Forms.Host::AiPoll",       h_ai_poll     },
    { "NexOS.Forms.Host::AiStatus",     h_ai_status   },
    { "NexOS.Forms.Host::AiCancel",     h_ai_cancel   },
    { "NexOS.Forms.Host::RunExe",       h_run_exe     },
    { "NexOS.Forms.Host::Shutdown",     h_shutdown    },
    { "NexOS.Forms.Host::Reboot",       h_reboot      },
    { "NexOS.Forms.Host::Log",          h_log         },
    { "NexOS.Forms.Host::CharStr",      h_charstr     },
    { "NexOS.Forms.Host::HttpGet",      h_http_get    },
    { "NexOS.Forms.Host::DownloadFile",   h_download_file  },
    { "NexOS.Forms.Host::DownloadAsync",  h_download_async },
    { "NexOS.Forms.Host::DownloadStatus", h_download_status},
    { "NexOS.Forms.Host::DownloadCancel", h_download_cancel},
    { "NexOS.Forms.Host::GetClipboard", h_clip_get    },
    { "NexOS.Forms.Host::SetClipboard", h_clip_set    },
    { "NexOS.Forms.Host::OpenApp",      h_open_app    },
    { "NexOS.Forms.Host::OpenAppNew",   h_open_app_new },
    { "NexOS.Forms.Host::ActivateManaged", h_activate_managed },
    { "NexOS.Forms.Host::DragGhost",     h_drag_ghost  },
    { "NexOS.Forms.Host::CloseApp",     h_close_app   },
    { "NexOS.Forms.Host::ExitGui",      h_exit_gui    },
    { "NexOS.Forms.Host::LoginCheck",   h_login_check },
    { "NexOS.Forms.Host::LoginUid",     h_login_uid   },
    { "NexOS.Forms.Host::UserCount",    h_user_count  },
    { "NexOS.Forms.Host::UserName",     h_user_name   },
    { "NexOS.Forms.Host::WinAction",     h_win_action  },
    { "NexOS.Forms.Host::SetPixel",     h_set_pixel   },
#if defined(__x86_64__)
    { "NexOS.Forms.Host::SetTextGamma", h_set_text_gamma },
#endif
    { "NexOS.Forms.Host::SetPerf",      h_set_perf    },
    { "NexOS.Forms.Host::DeskClaim",    h_desk_claim  },
    { "NexOS.Forms.Host::DeskRelease",  h_desk_release },
    { "NexOS.Forms.Host::DeskHost",     h_desk_host   },
    { "NexOS.Forms.Host::DeskBg",       h_desk_bg     },
    { "NexOS.Forms.Host::DeskMode",     h_desk_mode   },
    { "NexOS.Forms.Host::DeskAccent",   h_desk_accent },
    { "NexOS.Forms.Host::SetWindowTransparent", h_set_window_transparent },
    // ---- Linux guest / VNC framebuffer ----
    { "NexOS.Forms.Host::LinuxStart",    h_linux_start    },
    { "NexOS.Forms.Host::LinuxStop",     h_linux_stop     },
    { "NexOS.Forms.Host::LinuxActive",   h_linux_active   },
    { "NexOS.Forms.Host::LinuxFb",       h_linux_fb       },
    { "NexOS.Forms.Host::LinuxInput",    h_linux_input    },
    { "NexOS.Forms.Host::LinuxBlit",     h_linux_blit     },
    { "NexOS.Forms.Host::LinuxFbW",       h_linux_fbw      },
    { "NexOS.Forms.Host::LinuxFbH",       h_linux_fbh      },
    { "NexOS.Forms.Host::LinuxFbCap",     h_linux_fbcap    },
#if defined(__x86_64__)
    // ---- audio output (64-bit kernel only; absent on the 32-bit build) ----
    { "NexOS.Forms.Host::AudioAvailable", h_audio_available },
    { "NexOS.Forms.Host::AudioInfo",      h_audio_info      },
    { "NexOS.Forms.Host::AudioPlay",      h_audio_play      },
#endif
    // ---- standalone app registry (apps.man) ----
    { "NexOS.Forms.Host::AppCount",       h_app_count        },
    { "NexOS.Forms.Host::AppKind",        h_app_kind         },
    { "NexOS.Forms.Host::AppName",        h_app_name         },
    { "NexOS.Forms.Host::AppMex",         h_app_mex          },
    { "NexOS.Forms.Host::AppColor",       h_app_color        },
    { "NexOS.Forms.Host::AppLetter",      h_app_letter       },
    { "NexOS.Forms.Host::AppDesc",        h_app_desc         },
    { "NexOS.Forms.Host::AppKindByMex",   h_app_kind_by_mex  },
    // ---- APMS operations ----
    { "NexOS.Forms.Host::ApmsStatus",     h_apms_status      },
    { "NexOS.Forms.Host::ApmsEvent",      h_apms_event       },
    { "NexOS.Forms.Host::ApmsLogTail",    h_apms_log_tail    },
    { "NexOS.Forms.Host::ApmsCapture",    h_apms_capture     },
    { "NexOS.Forms.Host::ApmsReport",     h_apms_report      },
    { "NexOS.Forms.Host::ApmsClear",      h_apms_clear       },
    // ---- OS API layer 0+1 (osapi.cpp) ----
    { "NexOS.Forms.Host::SetLastError",     osapi_ic_set_last_error     },
    { "NexOS.Forms.Host::LastError",        osapi_ic_get_last_error     },
    { "NexOS.Forms.Host::ClearError",       osapi_ic_clear_last_error   },
    { "NexOS.Forms.Host::ApiVersion",       osapi_ic_api_version        },
    { "NexOS.Forms.Host::CapsMask",         osapi_ic_caps_mask          },
    { "NexOS.Forms.Host::HandleAlloc",      osapi_ic_handle_alloc       },
    { "NexOS.Forms.Host::HandleClose",      osapi_ic_handle_close       },
    { "NexOS.Forms.Perm::Uid",              osapi_ic_uid                },
    { "NexOS.Forms.Perm::FsVolMask",        osapi_ic_fs_vol_mask        },
    { "NexOS.Forms.Perm::FsPrefixCount",    osapi_ic_fs_prefix_count    },
    { "NexOS.Forms.Perm::FsPrefixVol",      osapi_ic_fs_prefix_vol      },
    { "NexOS.Forms.Perm::FsPrefixMode",     osapi_ic_fs_prefix_mode     },
    { "NexOS.Forms.Perm::FsCanPath",        osapi_ic_fs_can_path        },
    { "NexOS.Forms.Perm::DevAllowed",       osapi_ic_dev_allowed        },
    { "NexOS.Forms.Perm::NetPortAllowed",   osapi_ic_net_port_allowed   },
    { "NexOS.Forms.Perm::NetAddrAllowed",   osapi_ic_net_addr_allowed   },
    { "NexOS.Forms.Perm::SyscallAllowed",   osapi_ic_syscall_allowed    },
    // ---- OS API layer 2 (sync / job / timer) ----
    { "NexOS.Forms.Sync::MutexNew",       osapi_ic_mutex_new     },
    { "NexOS.Forms.Sync::Lock",           osapi_ic_mutex_lock    },
    { "NexOS.Forms.Sync::Unlock",         osapi_ic_mutex_unlock  },
    { "NexOS.Forms.Sync::SemNew",         osapi_ic_sem_new       },
    { "NexOS.Forms.Sync::SemWait",        osapi_ic_sem_wait      },
    { "NexOS.Forms.Sync::SemPost",        osapi_ic_sem_post      },
    { "NexOS.Forms.Sync::EventNew",       osapi_ic_event_new     },
    { "NexOS.Forms.Sync::EventWait",      osapi_ic_event_wait    },
    { "NexOS.Forms.Sync::EventSet",       osapi_ic_event_set     },
    { "NexOS.Forms.Sync::EventClear",     osapi_ic_event_clear   },
    { "NexOS.Forms.Sync::CondNew",        osapi_ic_cond_new      },
    { "NexOS.Forms.Sync::CondWait",       osapi_ic_cond_wait     },
    { "NexOS.Forms.Sync::CondSignal",     osapi_ic_cond_signal   },
    { "NexOS.Forms.Job::Start",           osapi_ic_job_start     },
    { "NexOS.Forms.Job::Status",          osapi_ic_job_status    },
    { "NexOS.Forms.Job::Progress",        osapi_ic_job_progress  },
    { "NexOS.Forms.Job::ProgressTotal",   osapi_ic_job_progress_total },
    { "NexOS.Forms.Job::CancelJob",       osapi_ic_job_cancel    },
    { "NexOS.Forms.Job::Tick",            osapi_ic_job_tick      },
    { "NexOS.Forms.Timer::New",           osapi_ic_timer_new     },
    { "NexOS.Forms.Timer::Poll",          osapi_ic_timer_poll    },
    // ---- OS API layer 3 (VFS / files / dirs) ----
    { "NexOS.Forms.Fs::Resolve",          osapi_ic_vfs_resolve   },
    { "NexOS.Forms.File::Open",           osapi_ic_file_open     },
    { "NexOS.Forms.File::Read",           osapi_ic_file_read     },
    { "NexOS.Forms.File::Write",          osapi_ic_file_write    },
    { "NexOS.Forms.File::Seek",           osapi_ic_file_seek     },
    { "NexOS.Forms.File::Size",           osapi_ic_file_size     },
    { "NexOS.Forms.File::Close",          osapi_ic_file_close    },
    { "NexOS.Forms.File::Flush",          osapi_ic_file_flush    },
    { "NexOS.Forms.File::Rename",         osapi_ic_file_rename   },
    { "NexOS.Forms.File::Unlink",         osapi_ic_file_unlink   },
    { "NexOS.Forms.File::MkDir",          osapi_ic_file_mkdir    },
    { "NexOS.Forms.Fs::DirOpen",          osapi_ic_dir_open      },
    { "NexOS.Forms.Fs::DirNext",          osapi_ic_dir_next      },
    { "NexOS.Forms.File::Lock",           osapi_ic_file_lock     },
    // ---- OS API layer 2 processes + layer 3 glob ----
    { "NexOS.Forms.Proc::Spawn",          osapi_ic_proc_spawn    },
    { "NexOS.Forms.Proc::Wait",           osapi_ic_proc_wait     },
    { "NexOS.Forms.Proc::Kill",           osapi_ic_proc_kill     },
    { "NexOS.Forms.Proc::Exit",           osapi_ic_proc_exit     },
    { "NexOS.Forms.Proc::Count",          osapi_ic_proc_count    },
    { "NexOS.Forms.Proc::PidAt",          osapi_ic_proc_pid_at   },
    { "NexOS.Forms.Proc::StateAt",        osapi_ic_proc_state_at },
    { "NexOS.Forms.Fs::Glob",             osapi_ic_fs_glob       },
    // ---- OS API layer 12 (configuration store) ----
    { "NexOS.Forms.Cfg::Open",            osapi_ic_cfg_open      },
    { "NexOS.Forms.Cfg::Get",             osapi_ic_cfg_get       },
    { "NexOS.Forms.Cfg::Set",             osapi_ic_cfg_set       },
    { "NexOS.Forms.Cfg::Del",             osapi_ic_cfg_del       },
    { "NexOS.Forms.Cfg::KeyAt",           osapi_ic_cfg_key_at    },
    { "NexOS.Forms.Cfg::Flush",           osapi_ic_cfg_flush     },
    { "NexOS.Forms.Cfg::Close",           osapi_ic_cfg_close     },
    { "NexOS.Forms.Cfg::Count",           osapi_ic_cfg_count     },
    { "NexOS.Forms.Cfg::Dirty",           osapi_ic_cfg_dirty     },
    // ---- OS API layer 4 (memory: handles only, never pointers) ----
    { "NexOS.Forms.Mem::HeapAlloc",       osapi_ic_mem_heap_alloc      },
    { "NexOS.Forms.Mem::HeapFree",        osapi_ic_mem_heap_free       },
    { "NexOS.Forms.Mem::HeapRealloc",     osapi_ic_mem_heap_realloc    },
    { "NexOS.Forms.Mem::HeapSize",        osapi_ic_mem_heap_size       },
    { "NexOS.Forms.Mem::HeapPoke",        osapi_ic_mem_heap_poke       },
    { "NexOS.Forms.Mem::HeapPeek",        osapi_ic_mem_heap_peek       },
    { "NexOS.Forms.Mem::ArenaNew",        osapi_ic_mem_arena_new       },
    { "NexOS.Forms.Mem::ArenaAlloc",      osapi_ic_mem_arena_alloc     },
    { "NexOS.Forms.Mem::ArenaMark",       osapi_ic_mem_arena_mark      },
    { "NexOS.Forms.Mem::ArenaRelease",    osapi_ic_mem_arena_release   },
    { "NexOS.Forms.Mem::ArenaUsed",       osapi_ic_mem_arena_used      },
    { "NexOS.Forms.Mem::ArenaFree",       osapi_ic_mem_arena_free      },
    { "NexOS.Forms.Mem::ShmCreate",       osapi_ic_mem_shm_create      },
    { "NexOS.Forms.Mem::ShmOpen",         osapi_ic_mem_shm_open        },
    { "NexOS.Forms.Mem::ShmSize",         osapi_ic_mem_shm_size        },
    { "NexOS.Forms.Mem::ShmClose",        osapi_ic_mem_shm_close       },
    { "NexOS.Forms.Mem::Mmap",            osapi_ic_mem_mmap            },
    { "NexOS.Forms.Mem::Unmap",           osapi_ic_mem_unmap           },
    { "NexOS.Forms.Mem::Mappings",        osapi_ic_mem_mappings        },
    { "NexOS.Forms.Mem::Live",            osapi_ic_mem_live            },
    // ---- independent-application dispatch + shared look ----
    { "NexOS.Forms.Host::LoadApp",   h_load_app   },
    { "NexOS.Forms.Host::AppCall",   h_app_call   },
    { "NexOS.Forms.Host::SetTheme",  h_set_theme  },
    { "NexOS.Forms.Host::GetTheme",  h_get_theme  },
    { "NexOS.Forms.Host::SetGlass",  h_set_glass  },
    { "NexOS.Forms.Host::GetGlass",  h_get_glass  },
    { "NexOS.Forms.Host::SetEdgeFx", h_set_edgefx },
    { "NexOS.Forms.Host::GetEdgeFx", h_get_edgefx },
    { "NexOS.Forms.Host::SetWall",   h_set_wall   },
    { "NexOS.Forms.Host::GetWall",   h_get_wall   },
    { "NexOS.Forms.Host::Fps",       h_fps        },
    { "NexOS.Forms.Host::SetPerf",   h_set_perf   },
    { "NexOS.Forms.Host::GetPerf",   h_get_perf   },
    { "NexOS.Forms.Host::DeskClaim",  h_desk_claim  },
    { "NexOS.Forms.Host::DeskRelease", h_desk_release },
    { "NexOS.Forms.Host::DeskHost",    h_desk_host    },
    { "NexOS.Forms.Host::DeskBg",      h_desk_bg      },
    { "NexOS.Forms.Host::DeskMode",    h_desk_mode    },
    { "NexOS.Forms.Host::DeskAccent",  h_desk_accent  },
    // ---- reconfigurable architecture (hot-swappable profiles) ----
    { "NexOS.Forms.Host::ApplyArch",      h_arch_apply        },
    { "NexOS.Forms.Host::ArchInfo",       h_arch_info         },
    { "NexOS.Forms.Host::GetComputeSlice", h_get_compute_slice },
};
const int G_REG_COUNT = (int)(sizeof(g_regs) / sizeof(g_regs[0]));

// ---------------------------------------------------------------------
//  Managed heap discipline
// ---------------------------------------------------------------------
//  The CLR heap is a bump allocator.  Painting allocates strings, so a
//  frame that did not rewind would exhaust it in seconds.  Persistent
//  state (created by Init/Open and mutated by Click/Key) must survive,
//  so the watermark is re-baselined after every event and rewound only
//  around a paint.
constexpr uint32_t CLR_HEAP_BYTES = 512u * 1024u;   // must match clr.cpp
uint32_t g_persist = 0;
bool     g_heap_warned = false;

void rebaseline() {
    g_persist = clr_heap_mark();
    if (!g_heap_warned && g_persist > CLR_HEAP_BYTES / 4 * 3) {
        g_heap_warned = true;
        serial_puts("[MFORMS] warning: persistent managed state above 75% of heap\n");
    }
}

// A managed event handler that faulted (typically by exhausting the bump
// heap) leaves the watermark at its high point.  Every later call would then
// fault immediately on its first allocation, so rewind to the last
// known-good persistent watermark and let the next frame try again.
// Without this the shell was one bad event away from being dead for good.
void heap_recover() {
    clr_heap_reset(g_persist);
    serial_puts("[MFORMS] managed heap rewound after fault\n");
}

char g_title[64];

} // namespace

// =====================================================================
//  public API
// =====================================================================
// diag_step (defined in kernel64.cpp for 64-bit, no-op stub in kernel.cpp for
// 32-bit) replaces colour beacons for progress tracing -- logs step name to
// serial, never paints the whole screen.
extern "C" void diag_step(uint32_t id, const char* name);

extern "C" void mforms_init(const MFormsHost* host) {
    if (!host) return;
    g_h = *host;
    g_have_host = true;
    // OS API layer 0+1: arm error channel + handle table + default token,
    // then run the serial self-test once (failures are visible on serial).
    // NOTE: declarations live at FILE scope (near the top of this file):
    // inside this extern "C" function body they would inherit C language
    // linkage and bind to unmangled names osapi.cpp never defines.
    osapi_init();
    osapi_ic_self_test(0);
    osapi_ic_l2l3_self_test(0);
    osapi_ic_proc_self_test(0);
    osapi_ic_proc_self_test(0);
    osapi_ic_cfg_self_test(0);
    // L4 self-test is pure C (no CLR strings) and idempotent: run it twice
    // so a skipped assertion cannot masquerade as a pass.
    osapi_ic_mem_self_test(0);
    osapi_ic_mem_self_test(0);
    for (int i = 0; i < G_REG_COUNT; i++)
        clr_register_icall(g_regs[i].name, g_regs[i].fn);
    set_context(0, 0, g_h.screen_w, g_h.screen_h);
}

extern "C" int mforms_start(void) {
    g_ready = false;
    if (!g_have_host) { scpy(g_report, "mforms: no host table", sizeof(g_report)); return -1; }
    if (!clr_ready())  { scpy(g_report, "mforms: CLR not initialised", sizeof(g_report)); return -1; }

#if NEX_DEMO_ONLY
    // ---- Demo-only full-screen UI ------------------------------------
    // shell.mex is deliberately NOT part of this build.  Demo.mex becomes
    // the sole managed image, resident in slot 0: clr_loaded() must stay
    // true or every mforms_* entry point would early-return and the GUI
    // would show the "shell.mex failed to load" banner.  render_all()
    // repaints it every frame at full-screen size, and all desktop input
    // is routed to App.Main::{Click,Key} below.
    {
        int drc = clr_load("Demo.mex");
        if (drc != 0) {
            scpy(g_report, "mforms: Demo.mex load failed: ", sizeof(g_report));
            scat(g_report, clr_last_report(), sizeof(g_report));
            serial_puts("[MFORMS] Demo.mex load FAILED (rc=");
            serial_putdec(drc);
            serial_puts(")\n");
            return -2;
        }
        int32_t dr = 0;
        if (clr_call("App.Main::Init", nullptr, 0, &dr) != 0) {
            scpy(g_report, "mforms: ", sizeof(g_report));
            scat(g_report, clr_last_report(), sizeof(g_report));
            return -3;
        }
        rebaseline();
        g_ready = true;
        scpy(g_report, "mforms: Demo.mex fullscreen ready", sizeof(g_report));
        serial_puts("[MFORMS] Demo-only fullscreen UI ready (shell.mex not loaded)\n");
        return 0;
    }
#endif

    // BUG-9: shell.mex failing to load used to surface only as a bare
    // "mforms: CLR: ..." one-liner, so the three real causes (unbound icall,
    // out-of-memory, corrupt/truncated image) were indistinguishable from the
    // serial log.  clr_load() already prints one "[CLR] unbound icall: <name>"
    // line per missing binding and a "bad mex section" fault for a damaged
    // image; carry that text through verbatim and tag which stage failed so
    // the report names the cause.
    int lrc = clr_load("shell.mex");
    if (lrc != 0) {
        const char* why = clr_last_report();
        if (why && contains_(why, "unbound internal call"))
            scpy(g_report, "mforms: shell.mex load failed - UNBOUND ICALL (see "
                           "serial log for the name): ", sizeof(g_report));
        else if (why && contains_(why, "managed heap exhausted"))
            scpy(g_report, "mforms: shell.mex load failed - OUT OF MEMORY: ",
                 sizeof(g_report));
        else if (why && contains_(why, "bad mex section"))
            scpy(g_report, "mforms: shell.mex load failed - CORRUPT IMAGE: ",
                 sizeof(g_report));
        else if (why && contains_(why, "file not found"))
            scpy(g_report, "mforms: shell.mex load failed - IMAGE MISSING: ",
                 sizeof(g_report));
        else
            scpy(g_report, "mforms: shell.mex load failed: ", sizeof(g_report));
        scat(g_report, why, sizeof(g_report));
        serial_puts("[MFORMS] shell.mex load FAILED (rc=");
        serial_putdec(lrc);
        serial_puts(") -- the managed desktop will not start; "
                    "every window falls back to the native drawer.\n");
        return -2;
    }

    int32_t r = 0;
    if (clr_call("NexOS.Forms.Shell::Init", nullptr, 0, &r) != 0) {
        scpy(g_report, "mforms: ", sizeof(g_report));
        scat(g_report, clr_last_report(), sizeof(g_report));
        return -3;
    }

    rebaseline();
    g_ready = true;
    scpy(g_report, "mforms: shell.mex ready", sizeof(g_report));
    serial_puts("[MFORMS] managed shell ready\n");

    // ---- instance pool self-check ------------------------------------
    // Prove that a SECOND assembly can be resident while the desktop shell is
    // still loaded in slot 0.  This is the whole premise of "applications are
    // real applications": before the pool existed, clr_load() would reset
    // g_resident and overwrite the single image, so a second .mex destroyed the
    // shell.  Loading hello.mex into slot 1 and switching back is the cheapest
    // end-to-end check of that.
    //
    // Deliberately non-fatal: if this fails the desktop must still work, so it
    // is reported on the serial line and then the shell is restored.
    {
        int prev = clr_current_slot();
        int slot = clr_load_slot(1, "Notepad.mex");
        if (slot == 1) {
            serial_puts("[MFORMS] pool: slot 1 loaded Notepad.mex (shell still in slot ");
            serial_putdec(prev);
            serial_puts(")\n");
            // Execute the standalone application's entry point while its slot is
            // active.  "App.Main::Init" is the contract slot_symbol() maps to for
            // any window this application owns.
            int32_t rr = 0;
            int rc2 = clr_call("App.Main::Init", nullptr, 0, &rr);
            serial_puts(rc2 == 0 ? "[MFORMS] pool: slot 1 ran App.Main::Init (standalone app live)\n"
                                 : "[MFORMS] pool: slot 1 entry FAILED\n");
            clr_use(prev);                       // back to the desktop shell
            // This is only a pool self-test.  Release the slot again so the
            // first real standalone window can allocate it -- leaving it
            // resident consumed one application slot before the desktop even
            // appeared.
            clr_close_slot(1);
            // Verify the shell is still intact after the switch back.
            serial_puts(clr_loaded() ? "[MFORMS] pool: shell intact after the switch\n"
                                     : "[MFORMS] pool: SHELL LOST after the switch\n");
        } else {
            serial_puts("[MFORMS] pool: slot 1 load FAILED -> ");
            serial_puts(clr_last_report());
            serial_puts("\n");
            clr_use(prev);
        }
    }
    return 0;
}

extern "C" int mforms_ready(void) { return g_ready && clr_loaded(); }
extern "C" const char* mforms_report(void) { return g_report; }

// ---- window -> CLR slot ownership -------------------------------------
// Slot 0 is the desktop shell (the default for every window that does not
// declare otherwise).  An application resident in slot N registers the windows
// it owns, and every later Paint / Click / Key for those windows is executed
// with that slot active.
// MFORMS_MAX_WIN is defined ONCE, next to g_paint_fail above.  This used to be
// a second #define (32 here, 16 there), which let ids 16..31 write past the
// end of g_paint_fail[].
static int g_win_slot[MFORMS_MAX_WIN];      // -1 = unassigned, default slot 0
static int g_win_slot_init = 0;

// One CLR slot PER standalone window: each window owns an independent image,
// managed heap and set of static fields, so two Notepad windows can no longer
// reset each other's document.  The handle is opaque to gui_legacy.cpp;
// g_handle_slot maps it back to the owning slot.
static int g_handle_slot[NEX_APP_MAX_SLOTS];   // handle index -> slot, -1 free
static int g_slot_handle[NEX_APP_MAX_SLOTS];   // slot -> handle, -1 free
static int g_handle_init = 0;

static void handle_table_init(void) {
    if (g_handle_init) return;
    for (int i = 0; i < NEX_APP_MAX_SLOTS; i++) {
        g_handle_slot[i] = -1;
        g_slot_handle[i] = -1;
    }
    g_handle_init = 1;
}

static void win_slot_init(void) {
    if (!g_win_slot_init) {
        for (int i = 0; i < MFORMS_MAX_WIN; i++) g_win_slot[i] = -1;
        g_win_slot_init = 1;
    }
    handle_table_init();
}

extern "C" void mforms_set_window_slot(int win, int slot) {
    win_slot_init();
    if (slot < 0 || slot >= CLR_MAX_VMS) return;
    int h = nex_handle_index(win);
    if (h >= 0) { g_handle_slot[h] = slot; return; }
    if (win < 0 || win >= MFORMS_MAX_WIN) return;
    g_win_slot[win] = slot;
}

// ---- slot-aware symbol dispatch ---------------------------------------
// clr_call() resolves by fully-qualified NAME, so the way to run a method in a
// DIFFERENT slot is simply to call a different name there.  Slot 0 (the desktop
// shell) keeps the historical contract "NexOS.Forms.Shell::<Method>"; an
// application resident in slot N exposes the same four methods under
// "App.Main::<Method>".
//
// That keeps the C# side simple: an app implements Paint/Click/Key/Title with
// the signatures it already uses, and mforms picks the right assembly by
// switching slots first.
//
// Only the four per-window entry points are redirected.  Everything genuinely
// shell-level (Init, Open, Close, the desktop/wallpaper/icon layers, the context
// menu) stays hard-wired to NexOS.Forms.Shell, because those belong to the
// desktop rather than to any single window.
static const char* slot_symbol(const char* shell_name, char* buf, int bufsz, int slot) {
    if (slot <= 0) return shell_name;              // slot 0 -> the shell itself
    // shell_name is always "NexOS.Forms.Shell::<Method>"; rebuild it as
    // "App.Main::<Method>" for the application slot.
    const char* cut = shell_name;
    while (*cut && !(cut[0] == ':' && cut[1] == ':')) cut++;
    if (!*cut) return shell_name;                  // unexpected shape: no rewrite
    cut += 2;
    const char* prefix = "App.Main::";
    int p = 0;
    for (int i = 0; prefix[i] && p < bufsz - 1; i++) buf[p++] = prefix[i];
    for (int i = 0; cut[i] && p < bufsz - 1; i++) buf[p++] = cut[i];
    buf[p] = 0;
    return buf;
}

static int window_owner_slot(int win) {
    win_slot_init();
    int h = nex_handle_index(win);
    if (h >= 0) {
        int s = g_handle_slot[h];
        return (s > 0 && s < CLR_MAX_VMS) ? s : 0;
    }
    if (win < 0 || win >= MFORMS_MAX_WIN) return 0;
    // -1 means "no explicit owner" -> the desktop shell draws it, exactly as
    // before this mechanism existed.
    return (g_win_slot[win] < 0) ? 0 : g_win_slot[win];
}

// ---- standalone application launch --------------------------------
// Every standalone WINDOW gets its own CLR slot: independent image, managed
// heap and static fields, so two Notepad windows cannot reset each other.
// Returns an opaque handle in the NEX_APP_HANDLE_BASE range (deliberately
// outside the 0..15 shell-managed app ids), or -1.
//
// Registration lives in app_registry.h.  The old code compared against 7,
// which is Kind.Notepad / APP_MEM_OPTIMIZER, while AppType APP_NOTEPAD is 11
// -- that mismatch is why the standalone path never fired.
extern "C" const char* mforms_standalone_mex(int app) {
    const NexAppEntry* e = nex_app_find(app);
    return e ? e->mex : 0;
}

// Advisory preferred slot; the allocator may choose a different free one.
extern "C" int mforms_standalone_slot_for(int app) {
    return nex_app_find(app) ? 1 : -1;
}

static int standalone_alloc_slot(int hint) {
    win_slot_init();
    if (hint > 0 && hint < CLR_MAX_VMS &&
        !clr_slot_loaded(hint) && g_slot_handle[hint] < 0) return hint;
    for (int s = 1; s < CLR_MAX_VMS; s++)
        if (!clr_slot_loaded(s) && g_slot_handle[s] < 0) return s;
    return -1;
}

extern "C" int mforms_open_standalone(const char* mex, int slot_hint) {
    if (!mforms_ready()) return -1;
    if (!mex || !mex[0]) return -1;
    win_slot_init();

    int h = -1;
    for (int i = 0; i < NEX_APP_MAX_SLOTS; i++)
        if (g_handle_slot[i] < 0) { h = i; break; }
    if (h < 0) {
        serial_puts("[MFORMS] standalone: no free window handle\n");
        return -1;
    }
    int slot = standalone_alloc_slot(slot_hint);
    if (slot < 0) {
        serial_puts("[MFORMS] standalone: all application slots are in use\n");
        return -1;
    }

    int prev = clr_current_slot();
    int rc = clr_load_slot(slot, mex);
    if (rc < 0) {
        serial_puts("[MFORMS] standalone load failed: ");
        serial_puts(mex);
        serial_puts(" -> ");
        serial_puts(clr_last_report());
        serial_puts("\n");
        clr_use(prev);
        return -1;
    }

    // Run the app entry point while its slot is active.
    int32_t r = 0;
    if (clr_call("App.Main::Init", nullptr, 0, &r) != 0) {
        serial_puts("[MFORMS] App.Main::Init failed: ");
        serial_puts(clr_last_report());
        serial_puts("\n");
        clr_use(prev);
        return -1;
    }

    int handle = NEX_APP_HANDLE_BASE + h;
    g_handle_slot[h] = slot;
    g_slot_handle[slot] = handle;
    clr_use(prev);
    serial_puts("[MFORMS] standalone app live in slot ");
    serial_putdec(slot);
    serial_puts(" handle ");
    serial_putdec(handle);
    serial_puts("\n");
    return handle;
}

extern "C" int mforms_open(int kind) {
    if (!mforms_ready()) return -1;
#if defined(__x86_64__)
    // =================================================================
    //  ALL applications are now independent .mex images.  shell.mex no
    //  longer contains a single App subclass: it is only the desktop,
    //  Start menu, taskbar and window-surface dispatcher.
    //
    //  The kernel parses sfs_files/apps.man at boot; apms_mex_for_kind()
    //  returns the image basename for this kind.  mforms_open_standalone()
    //  loads it into its own MiniCLR slot and binds a handle in the
    //  NEX_APP_HANDLE_BASE range, which mforms_title/paint/click/key
    //  already route to "App.Main::*" (see slot_symbol).
    // =================================================================
    const char* mex = apms_mex_for_kind(kind);
    if (!mex || !mex[0]) {
        scpy(g_report, "APMS: no apps.man entry for this kind", sizeof(g_report));
        serial_puts("[MFORMS] no standalone mex registered for kind ");
        serial_putdec(kind);
        serial_puts("\n");
        return -1;
    }
    int handle = mforms_open_standalone(mex, 1);
    if (handle < 0) {
        scpy(g_report, "APMS: standalone app could not be loaded (",
             sizeof(g_report));
        scat(g_report, mex, sizeof(g_report));
        scat(g_report, ")", sizeof(g_report));
        return -1;
    }
    // Record the launch so a bug report shows exactly which app was open.
    apms_event(3, "app-launch", mex);
    return handle;
#else
    // 32-bit WinHost / legacy kernel still hosts apps inside the shell.
    int32_t a = kind, r = -1;
    if (clr_call("NexOS.Forms.Shell::Open", &a, 1, &r) != 0) {
        scpy(g_report, clr_last_report(), sizeof(g_report));
        heap_recover();
        return -1;
    }
    // ---- BUG-9: a managed app that cannot paint must NOT become a window ----
    if (r < 0) {
        scpy(g_report, "mforms: managed app unavailable (Shell::Open returned ",
             sizeof(g_report));
        scat(g_report, clr_last_report(), sizeof(g_report));
        scat(g_report, ")", sizeof(g_report));
        serial_puts("[MFORMS] mforms_open refused: managed app ");
        serial_putdec(kind);
        serial_puts(" unavailable -> ");
        serial_puts(g_report);
        serial_puts("\n");
        return -1;
    }
    rebaseline();
    return (int)r;
#endif
}

extern "C" void mforms_close(int id) {
    if (!mforms_ready() || id < 0) return;
    // A closed window must not leave a stale caret anchor behind: a later
    // app may reuse the same managed id.
    if (g_ime_anchor_id == id) g_ime_anchor_id = -1;
    // A standalone window owns a whole CLR slot.  Release it on close so the
    // next window can reuse the slot instead of leaking ~840 KiB per launch.
    // clr_close_slot() used to have NO callers anywhere in the tree.
    int h = nex_handle_index(id);
    if (h >= 0) {
        win_slot_init();
        int slot = g_handle_slot[h];
        if (slot > 0 && slot < CLR_MAX_VMS) {
            g_slot_handle[slot] = -1;
            clr_close_slot(slot);
            serial_puts("[MFORMS] standalone slot ");
            serial_putdec(slot);
            serial_puts(" released\n");
        }
        g_handle_slot[h] = -1;
        return;
    }
    int32_t a = id, r = 0;
    // Only re-baseline on success: baselining after a fault would bake the
    // blown watermark into the persistent floor and never give it back.
    if (clr_call("NexOS.Forms.Shell::Close", &a, 1, &r) == 0) rebaseline();
    else heap_recover();
}

extern "C" const char* mforms_title(int id) {
    g_title[0] = 0;
    if (!mforms_ready() || id < 0) return g_title;
    // Previously hard-wired to Shell::Title, so a standalone window could
    // never show its own title.  Dispatch into the owning slot instead.
    int owner = window_owner_slot(id);
    int prev = clr_current_slot();
    if (owner > 0 && clr_use(owner) < 0) owner = 0;
    uint32_t mark = clr_heap_mark();
    int32_t a = id, r = 0;
    char sym[64];
    if (clr_call(slot_symbol("NexOS.Forms.Shell::Title", sym, sizeof(sym), owner),
                 &a, 1, &r) == 0 && r)
        scpy(g_title, clr_str(r), sizeof(g_title));
    clr_heap_reset(mark);
    if (owner > 0) clr_use(prev);
    return g_title;
}

extern "C" void mforms_paint(int id, int ox, int oy, int w, int h) {
    if (!mforms_ready() || id < 0) return;
    g_paint_id = id;              // tag any SetImeAnchor() from this paint
    set_context(ox, oy, w, h);
    g_flist_fs = -1;                 // listings are per-frame snapshots
    uint32_t mark = clr_heap_mark();
    int32_t a[3] = { id, w, h }, r = 0;
    // BUG-9: a paint that draws nothing (managed ctor faulted, the heap blew,
    // an unbound icall was hit) used to leave the client area completely empty.
    // The window body is alpha-blended glass, so the user saw a transparent,
    // contentless window.  Track that here so the compositor can fall back to
    // the native drawer (see gui.cpp mforms_paint_failed) and so the fault is
    // visible on the serial log instead of silently eating frames.
    // ---- dispatch to the SLOT that owns this window --------------------
    // A window can now belong to an application that lives in its own CLR slot
    // instead of to the desktop shell.  The slot decides WHICH assembly the
    // call executes in; the symbol is the same contract either way
    // (NexOS.Forms.Shell::Paint), so an app keeps calling the same API it always
    // did and mforms does not need a second entry-point naming scheme.
    //
    // clr_use() returns the previously active slot so we can restore it: the
    // compositor interleaves paint calls for several owners within one frame.
    int prev_slot = clr_current_slot();
    int owner_slot = window_owner_slot(id);
    // A failed clr_use() means that slot has no resident image.  Previously
    // the return value was ignored and the event SILENTLY ran in whatever
    // slot happened to be current (usually the shell).
    if (owner_slot > 0 && clr_use(owner_slot) < 0) owner_slot = 0;

    char sym[64];
    int rc = clr_call(slot_symbol("NexOS.Forms.Shell::Paint", sym, sizeof(sym), owner_slot),
                      a, 3, &r);

    if (owner_slot > 0) clr_use(prev_slot);
    clr_heap_reset(mark);
    int fidx = paint_fail_index(id);
    if (rc != 0) {
        g_paint_fail[fidx] = 1;
        serial_puts("[MFORMS] paint fault on window ");
        serial_putdec(id);
        serial_puts(": ");
        serial_puts(clr_last_report());
        serial_puts("\n");
        heap_recover();
    } else {
        g_paint_fail[fidx] = 0;
    }
}

// Pan variant: the managed app is told its client size as usual, but every
// primitive is drawn shifted by (-px,-py) while the clip stays at the client
// rect.  gui.cpp uses this to scroll a window whose content overflows it.
extern "C" void mforms_paint_pan(int id, int ox, int oy, int w, int h,
                                 int px, int py) {
    if (!mforms_ready() || id < 0) return;
    g_paint_id = id;              // tag any SetImeAnchor() from this paint
    set_context_pan(ox, oy, w, h, px, py);
    g_flist_fs = -1;
    int owner = window_owner_slot(id);
    int prev = clr_current_slot();
    if (owner > 0 && clr_use(owner) < 0) owner = 0;
    uint32_t mark = clr_heap_mark();
    int32_t a[3] = { id, w, h }, r = 0;
    char sym[64];
    clr_call(slot_symbol("NexOS.Forms.Shell::Paint", sym, sizeof(sym), owner),
             a, 3, &r);
    clr_heap_reset(mark);
    if (owner > 0) clr_use(prev);
}

extern "C" int mforms_content_w(void) { return g_max_cw; }
extern "C" int mforms_content_h(void) { return g_max_ch; }

extern "C" int mforms_click(int id, int ox, int oy, int w, int h,
                            int mx, int my) {
    if (!mforms_ready() || id < 0) return 0;
    set_context(ox, oy, w, h);
    g_msx = mx; g_msy = my;
    g_flist_fs = -1;
    press_screen(mx, my);            // arm button press animation (screen)
    int32_t a[3] = { id, mx - ox, my - oy }, r = 0;
    int prev_slot = clr_current_slot();
    int owner_slot = window_owner_slot(id);
    // A failed clr_use() means that slot has no resident image.  Previously
    // the return value was ignored and the event SILENTLY ran in whatever
    // slot happened to be current (usually the shell).
    if (owner_slot > 0 && clr_use(owner_slot) < 0) owner_slot = 0;
    char sym[64];
    int rc = clr_call(slot_symbol("NexOS.Forms.Shell::Click", sym, sizeof(sym), owner_slot),
                      a, 3, &r);
    if (owner_slot > 0) clr_use(prev_slot);
    if (rc != 0) { heap_recover(); return 0; }
    rebaseline();                    // a click may create durable state
    return (int)r;
}

extern "C" int mforms_drag(int id, int phase, int mx, int my,
                           int hit_id, int hx, int hy) {
    if (!mforms_ready() || id < 0) return 0;
    gui_invalidate_managed();
    set_context(0, 0, g_h.screen_w, g_h.screen_h);
    g_msx = mx; g_msy = my;
    g_flist_fs = -1;
    int32_t a[7] = { id, phase, mx, my, hit_id, hx, hy }, r = 0;
    // Standalone apps expose only Init/Paint/Click/Key/Title.  Rewriting this
    // to App.Main::WindowDrag would fault the managed heap on every drag, so
    // standalone windows deliberately opt out until the contract is extended.
    if (nex_handle_index(id) >= 0) return 0;
    if (clr_call("NexOS.Forms.Shell::WindowDrag", a, 7, &r) != 0) { heap_recover(); return 0; }
    rebaseline();
    if (phase != 1) {            // one line per press / release, not per sample
        serial_puts("[DRAGW] phase="); serial_putdec(phase);
        serial_puts(" id="); serial_putdec(id);
        serial_puts(" local="); serial_putdec(mx); serial_puts(","); serial_putdec(my);
        serial_puts(" hit="); serial_putdec(hit_id);
        serial_puts(" -> "); serial_putdec((int)r); serial_puts("\n");
    }
    return (int)r;
}

extern "C" int mforms_key(int id, int ch) {
    if (mforms_demo_only()) {
        // With no windows there is no valid app id; the sole managed image
        // is the full-screen Demo in slot 0, so ignore `id` entirely.
        if (!mforms_ready()) return 0;
        gui_invalidate_managed();   // typed characters must reach the next frame
        int32_t a[2] = { 0, ch }, r = 0;
        if (clr_call("App.Main::Key", a, 2, &r) != 0) { heap_recover(); return 0; }
        rebaseline();
        return (int)r;
    }
    if (!mforms_ready() || id < 0) return 0;
    int32_t a[2] = { id, ch }, r = 0;
    int prev_slot = clr_current_slot();
    int owner_slot = window_owner_slot(id);
    // A failed clr_use() means that slot has no resident image.  Previously
    // the return value was ignored and the event SILENTLY ran in whatever
    // slot happened to be current (usually the shell).
    if (owner_slot > 0 && clr_use(owner_slot) < 0) owner_slot = 0;
    char sym[64];
    int rc = clr_call(slot_symbol("NexOS.Forms.Shell::Key", sym, sizeof(sym), owner_slot),
                      a, 2, &r);
    if (owner_slot > 0) clr_use(prev_slot);
    if (rc != 0) { heap_recover(); return 0; }
    rebaseline();
    return (int)r;
}

extern "C" void mforms_set_mouse(int mx, int my) { g_msx = mx; g_msy = my; }

// IME candidate-bar anchor lookup for the compositor.  Returns 1 and fills
// screen-space (x,y) only when THIS managed app published an anchor; 0 lets
// the caller use its window-relative fallback instead.
extern "C" int mforms_ime_anchor(int id, int* x, int* y) {
    if (g_ime_anchor_id < 0 || g_ime_anchor_id != id) return 0;
    if (x) *x = g_ime_anchor_x;
    if (y) *y = g_ime_anchor_y;
    return 1;
}

// Deliver a keystroke to the desktop surface (inline rename editor).
extern "C" int mforms_desktop_key(int ch) {
    if (mforms_demo_only()) {
        if (!mforms_ready()) return 0;
        gui_invalidate_managed();   // caret / text changed: force a repaint
        int32_t a[2] = { 0, ch }, r = 0;
        if (clr_call("App.Main::Key", a, 2, &r) != 0) { heap_recover(); return 0; }
        rebaseline();
        return (int)r;
    }
    if (!mforms_ready()) return 0;
    gui_invalidate_managed();   // managed desktop state may change (rename etc.)
    int32_t a[1] = { ch }, r = 0;
    if (clr_call("NexOS.Forms.Desktop::Key", a, 1, &r) != 0) { heap_recover(); return 0; }
    rebaseline();
    return (int)r;
}

// Toggle / navigate the managed Start menu from the keyboard.
//   code 0 = toggle open/close, 1 = up, 2 = down, 3 = activate, 4 = close.
// Returns the app Kind to launch (>=0), or -1 when the shell consumed the code
// without a launch (e.g. a mere selection move or an open/close toggle).
extern "C" int mforms_desktop_menu(int code) {
    if (mforms_demo_only()) return -1;   // no Start menu in Demo-only
    if (!mforms_ready() || !mforms_has_desktop()) return -1;
    gui_invalidate_managed();   // menu sits above the taskbar: force a full repaint
    int32_t a[1] = { code }, r = -1;
    if (clr_call("NexOS.Forms.Shell::DesktopMenu", a, 1, &r) != 0) { heap_recover(); return -1; }
    rebaseline();
    return (int)r;
}

extern "C" int mforms_has_desktop(void) {
    if (!mforms_ready()) return 0;
    // The managed Win11 shell always owns the desktop surface once it is
    // up, so simply mirror the ready state.  (Probing the C# Shell::
    // HasDesktop via clr_call was fragile: it cached a 0 on a transient
    // first-call failure and then disabled all desktop input forever.)
    // Demo-only KEEPS returning 1: the input dispatcher uses this as
    // "the managed layer owns the surface", and its final branch is what
    // forwards clicks to mforms_desktop_click() -> App.Main::Click.
    return 1;
}

// ---------------------------------------------------------------------
//  Demo-only full-screen paint.
//  There is no window and no desktop shell: App.Main::Paint draws straight
//  into the framebuffer with a full-screen viewport, using the same three
//  arguments the standalone-app window path passes (id, w, h).  Heap
//  discipline mirrors mforms_paint(): rewind only frame-local allocations,
//  leaving the persistent app/anim state allocated by App.Main::Init()
//  (which ran in mforms_start() before any mark) intact.
// ---------------------------------------------------------------------
static void demo_fullscreen_paint(int w, int h) {
    if (!mforms_ready()) return;
    set_context(0, 0, w, h);
    g_flist_fs = -1;
    uint32_t mark = clr_heap_mark();
    int32_t a[3] = { 0, w, h }, r = 0;

    // STAGE 1 -- STATIC backdrop.  On a cache hit this is a ~3 MB row copy
    // instead of a full-screen gradient + blooms + card shadows + ~40 text
    // draws.  The managed PaintStatic() must NEVER draw dynamic state (window
    // positions, counters, clock, hover, caret) or it would be frozen.
    int restored = 0;
    if (g_demo_cache_hit && g_h.cache_restore) {
        g_h.cache_restore();
        restored = 1;
    }
    if (!restored) {
        int32_t s[2] = { w, h }, sr = 0;
        if (clr_call("App.Main::PaintStatic", s, 2, &sr) != 0) {
            // Older image without the two-stage entry: disable caching so we
            // never show a half-painted backdrop, and let Paint() draw all.
            g_demo_cache_hit = 0;
            serial_puts("[MFORMS] PaintStatic unavailable -- full paint fallback\n");
            heap_recover();
        } else if (g_h.cache_capture) {
            // Capture NOW: after the static stage, BEFORE any dynamic widget.
            g_h.cache_capture();
        }
    }

    // STAGE 2 -- dynamic layer: windows, controls, animation, clock, caret.
    if (clr_call("App.Main::Paint", a, 3, &r) != 0) {
        serial_puts("[MFORMS] Demo.mex paint fault: ");
        serial_puts(clr_last_report());
        serial_puts("\n");
        heap_recover();
    }
    clr_heap_reset(mark);
}

// Shared prologue/epilogue for a managed desktop-layer paint.
//
// `entry` is the NexOS.Forms.Shell:: static that draws the layer.  The old
// implementation re-ran ONE entry point (Shell::PaintDesktop, which paints
// wallpaper + icons together) for all three host functions, so a desktop
// repaint cost a full managed desktop paint (~50-55 ms measured) even when the
// host already had the wallpaper cached -- and the first frame paid for the
// same paint twice.  Shell::PaintWall / Shell::PaintIcons are the C# side of
// that split.
//
// `run_deferred` runs Desktop::DeferredRun (AI-desktop deferred work) and is
// true only for the wallpaper pass, so it executes at most once per desktop
// frame even when wall + icons are both drawn.
static void mforms_paint_layer(const char* entry, int w, int h, int run_deferred) {
    if (!mforms_ready()) return;
    diag_step(200, "mforms_paint_layer enter");
    // PERF-BUG fix: do NOT force g_clr_trace here.  Per-call tracing floods COM1
    // (~11 KB/s at 115200) and stalls the whole frame; leave it off.
    set_context(0, 0, w, h);
    g_flist_fs = -1;
    uint32_t mark = clr_heap_mark();
    int32_t a[2] = { w, h }, r = 0;
    if (clr_call(entry, a, 2, &r) != 0) { heap_recover(); return; }
    clr_heap_reset(mark);
    if (!run_deferred) return;
    diag_step(201, "mforms_paint_layer returned -> DeferredRun");
    // AI desktop deferred work (e.g. agent run) must happen AFTER the paint
    // heap is reset so its allocations survive as persistent state.
    //
    // PER-FRAME DISCIPLINE: whatever this leaves allocated is promoted to the
    // persistent watermark by rebaseline(), so a stray U.Cat()/U.I() here grows
    // the baseline until the managed heap is exhausted.  The guard below turns
    // a future regression into a loud warning instead of a slow-motion death.
    uint32_t before = clr_heap_mark();
    if (clr_call("NexOS.Forms.Desktop::DeferredRun", nullptr, 0, &r) == 0) {
        uint32_t after = clr_heap_mark();
        uint32_t grew  = after - before;
        // >256 B per frame is far above any legitimate one-shot work.
        if (grew > 256u && after > CLR_HEAP_BYTES / 2u) {
            serial_puts("[MFORMS] WARNING: DeferredRun leaked ");
            serial_putdec((int)grew);
            serial_puts(" B into the persistent baseline this frame\n");
        }
        rebaseline();
    } else {
        heap_recover();
    }
}

// Full desktop layer (wallpaper + icons) in one call.  Kept for any caller that
// wants the whole layer; the desktop stage in gui.cpp uses the split pair below.
extern "C" void mforms_paint_desktop(int w, int h) {
    if (mforms_demo_only()) { demo_fullscreen_paint(w, h); return; }
    mforms_paint_layer("NexOS.Forms.Shell::PaintDesktop", w, h, 1);
}

// Wallpaper-only layer: restores the real wallpaper (and handles the
// AI-desktop / lock-screen cases).  In a Demo-only build this IS the whole
// UI -- it paints Demo.mex over the entire framebuffer.
extern "C" void mforms_paint_wall(int w, int h) {
    if (mforms_demo_only()) { demo_fullscreen_paint(w, h); return; }
    mforms_paint_layer("NexOS.Forms.Shell::PaintWall", w, h, 1);
}

// Icons-only layer, painted over an already-present wallpaper.  This is the
// cheap pass the host re-runs on every desktop repaint.
extern "C" void mforms_paint_desk_icons(int w, int h) {
    if (mforms_demo_only()) return;   // Demo already covers the whole screen
    mforms_paint_layer("NexOS.Forms.Shell::PaintIcons", w, h, 0);
}

// Taskbar and Start menu, painted after the windows so the shell chrome
// is never covered by one.
extern "C" void mforms_paint_overlay(int w, int h) {
    if (mforms_demo_only()) return;   // no taskbar / Start menu in Demo-only
    if (!mforms_ready()) return;
    set_context(0, 0, w, h);
    g_flist_fs = -1;
    uint32_t mark = clr_heap_mark();
    int32_t a[2] = { w, h }, r = 0;
    clr_call("NexOS.Forms.Shell::PaintOverlay", a, 2, &r);
    clr_heap_reset(mark);
    // Voice: execute deferred synthetic clicks now that the paint heap is
    // reset, so any window/app a handler opens survives as persistent
    // state (mirrors the Desktop::DeferredRun pattern above).
    if (clr_call("NexOS.Forms.Voice::Dispatch", nullptr, 0, &r) != 0)
        heap_recover();
    else
        rebaseline();
#if defined(__x86_64__)
    // Cooperative async inference: advance at most 3 transformer layers per
    // frame.  Mouse/keyboard are polled between frames, so a running decode
    // never freezes the pointer the way the old blocking Host.Exec("ask ...")
    // did.  The job itself is pure native state (no CLR heap involved).
    if (ai_async_status() == 1) ai_async_tick(3);
    // OS API layer 2: advance generic async jobs each frame (small budget).
    int32_t job_budget = 2;
    osapi_ic_job_tick(&job_budget);
    // reap exited processes (frees their CLR slots)
    osapi_ic_proc_tick(0);
    // AI-assisted Win32 compat layer: read the external agent's commands,
    // advance the PE by a few API calls, sample health and publish events.
    // Same cooperative discipline as the job tick above -- bounded, never
    // blocking, and it keeps the frame loop turning while a PE runs.
    compat_pump(4);
#endif
}

// -2 == "not mine, hit-test your windows".  Note the failure path also
// returns -2: 0 is a valid Kind (ControlPanel) and must never be
// synthesised by an error.
// Desktop drag: forwards down/move/up so the managed desktop can move an icon
// (and pin it when released over the taskbar).  Only called while a drag is
// armed, so ordinary pointer motion never enters the CLR.
extern "C" int mforms_desktop_drag(int mx, int my, int phase) {
    if (mforms_demo_only()) {
        // The UI-API desktop owns its windows in managed code.  Forward all
        // three phases: 0 = press (return 1 to arm the gesture when a window
        // title bar was grabbed), 1 = move (reposition the window), 2 = up.
        if (!mforms_ready()) return 0;
        gui_invalidate_managed();
        set_context(0, 0, g_h.screen_w, g_h.screen_h);
        g_msx = mx; g_msy = my;
        int32_t a[3] = { mx, my, phase }, r = 0;
        if (clr_call("App.Main::Drag", a, 3, &r) != 0) { heap_recover(); return 0; }
        rebaseline();
        return (int)r;
    }
    if (!mforms_ready()) return 0;
    gui_invalidate_managed();   // the icon moves, so the desk layer is stale
    set_context(0, 0, g_h.screen_w, g_h.screen_h);
    g_msx = mx; g_msy = my;
    int32_t a[3] = { mx, my, phase }, r = 0;
    if (clr_call("NexOS.Forms.Shell::DesktopDrag", a, 3, &r) != 0) { heap_recover(); return 0; }
    rebaseline();
    if (phase != 1) {       // one line per press / release, not per motion sample
        serial_puts("[DRAG] phase="); serial_putdec(phase);
        serial_puts(" at "); serial_putdec(mx); serial_puts(","); serial_putdec(my);
        serial_puts(" -> "); serial_putdec((int)r); serial_puts("\n");
    }
    return (int)r;
}

// Implemented in gui.cpp / gui_legacy.cpp.

extern "C" int mforms_desktop_click(int mx, int my) {
    if (mforms_demo_only()) {
        if (!mforms_ready()) return -2;
        // The full-screen Demo UI uses SCREEN coordinates (no window origin
        // to subtract), so forward the point verbatim.  Always return -1:
        // a non-negative value is interpreted by the host as an app Kind to
        // launch, which would open a desktop window we do not want.
        gui_invalidate_managed();
        set_context(0, 0, g_h.screen_w, g_h.screen_h);
        g_msx = mx; g_msy = my;
        press_screen(mx, my);
        int32_t a[3] = { 0, mx, my }, r = 0;
        if (clr_call("App.Main::Click", a, 3, &r) != 0) { heap_recover(); return -1; }
        rebaseline();
        return -1;
    }
    if (!mforms_ready()) return -2;
    // A click on the desktop/taskbar surface can change managed UI state that
    // the native cache key cannot see (Start menu open/close, icon selection),
    // so the cached managed layers must be repainted for the next frame.
    gui_invalidate_managed();
    set_context(0, 0, g_h.screen_w, g_h.screen_h);
    g_msx = mx; g_msy = my;
    press_screen(mx, my);            // arm button press animation (screen)
    int32_t a[2] = { mx, my }, r = 0;
    if (clr_call("NexOS.Forms.Shell::DesktopClick", a, 2, &r) != 0) { heap_recover(); return -2; }
    rebaseline();
    return (int)r;
}

// Right-click on the desktop surface (taskbar / tray / wallpaper).
extern "C" int mforms_desktop_rclick(int mx, int my) {
    if (mforms_demo_only()) return -2;   // no context menu in Demo-only
    if (!mforms_ready()) return -2;
    set_context(0, 0, g_h.screen_w, g_h.screen_h);
    g_msx = mx; g_msy = my;
    int32_t a[2] = { mx, my }, r = 0;
    if (clr_call("NexOS.Forms.Shell::DesktopRClick", a, 2, &r) != 0) { heap_recover(); return -2; }
    rebaseline();
    return (int)r;
}

// Right-click inside a managed window (e.g. the File Explorer).
// mx,my are screen coordinates; the managed handler gets them local
// plus the window origin so it can position a popup.
extern "C" int mforms_rclick(int id, int ox, int oy, int w, int h,
                             int mx, int my) {
    if (!mforms_ready() || id < 0) return 0;
    // A standalone application slot only exposes App.Main::{Init,Paint,
    // Click,Key,Title}.  Calling Shell::RightClick there would raise an
    // unresolved-method fault in the MiniCLR and tear the frame down, so
    // standalone windows opt out until the contract is extended.  The
    // desktop still owns every context menu it shows.
    if (nex_handle_index(id) >= 0) return 0;
    set_context(ox, oy, w, h);
    g_msx = mx; g_msy = my;
    int32_t a[5] = { id, mx - ox, my - oy, ox, oy }, r = 0;
    if (clr_call("NexOS.Forms.Shell::RightClick", a, 5, &r) != 0) { heap_recover(); return 0; }
    rebaseline();
    return (int)r;
}

// True while the Start menu is up; the host then gives it every click.
extern "C" int mforms_desktop_menu_open(void) {
    if (mforms_demo_only()) return 0;
    if (!mforms_ready()) return 0;
    int32_t r = 0;
    if (clr_call("NexOS.Forms.Shell::DesktopMenuOpen", nullptr, 0, &r) != 0) return 0;
    return r ? 1 : 0;
}

extern "C" void mforms_set_running(uint32_t mask) { g_run_mask = mask; }

extern "C" int mforms_heap_pct(void) {
    // CLR_HEAP_SIZE is private to clr.cpp; the ratio is what callers
    // actually want and CLR_HEAP_BYTES mirrors the value both were built to.
    return (int)((clr_heap_used() * 100u) / CLR_HEAP_BYTES);
}
