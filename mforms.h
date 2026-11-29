#ifndef NexOS_MFORMS_H
#define NexOS_MFORMS_H
// =====================================================================
//  mforms.h  -  native host for the managed (C#) GUI shell
// ---------------------------------------------------------------------
//  NexOS.Forms is a Windows-Forms-shaped UI framework written in C# and
//  executed by MiniCLR.  Every window, control and application lives on
//  the managed side; this module is the only native code involved.  It
//  does two things:
//
//    1. Publishes an internal-call surface (NexOS.Forms.Gfx / Host) so
//       managed code can draw and read machine state.
//    2. Gives gui.cpp a handful of C entry points to paint a window,
//       route a click, or deliver a key.
//
//  gui.cpp owns the framebuffer but its Graphics type lives in an
//  anonymous namespace, so the drawing primitives arrive here as a
//  function table (MFormsHost) filled in at GUI start-up.  That keeps
//  this file free of any dependency on the window manager's internals.
// =====================================================================
#include <stdint.h>

extern "C" {

// ---------------------------------------------------------------------
//  Services gui.cpp lends to the managed shell.
//  All coordinates are absolute screen pixels; clipping to the client
//  area is mforms' job, not the caller's.
// ---------------------------------------------------------------------
struct MFormsHost {
    // ---- drawing ----------------------------------------------------
    void (*fill_rect)   (int x, int y, int w, int h, uint32_t c);
    void (*fill_round)  (int x, int y, int w, int h, int r, uint32_t c);
    void (*draw_round)  (int x, int y, int w, int h, int r, uint32_t c);
    void (*draw_rect)   (int x, int y, int w, int h, uint32_t c);
    void (*draw_line)   (int x0, int y0, int x1, int y1, uint32_t c);
    void (*fill_grad)   (int x, int y, int w, int h, uint32_t top, uint32_t bot);
    void (*text)        (int x, int y, const char* s, uint32_t fg);
    void (*text_bg)     (int x, int y, const char* s, uint32_t fg, uint32_t bg);
    void (*fill_circle) (int cx, int cy, int r, uint32_t c);
    void (*draw_circle) (int cx, int cy, int r, uint32_t c);
    void (*icon)        (int x, int y, int sz, uint32_t bg, char letter, uint32_t lc);
    void (*progress)    (int x, int y, int w, int h, int pct, uint32_t c);
    // Frosted-glass rounded panel (blurs the backdrop behind it, like the
    // Win11 Mica/Acrylic sign-in card). tint = base colour, alpha = opacity,
    // blur = blur radius in px.
    void (*glass)       (int x, int y, int w, int h, int r, uint32_t tint, int alpha, int blur);
    // Soft accent glow / bloom (sign-in card highlight, focus ring, AI
    // desktop halo).  Drives h.glow -> mh_glow(); matches the gui.cpp native
    // drawer mh_glow(int cx,int cy,int rx,int ry,uint32_t,int).
    void (*glow)        (int cx, int cy, int rx, int ry, uint32_t color, int alpha);
    // ---- extended UI primitives (UI API layer) ------------------------
    // Alpha-composite a solid rect / an AA rounded rect over whatever is
    // already in the backbuffer: shadows, tinted scrims, hover fades.
    void (*blend_rect)  (int x, int y, int w, int h, uint32_t c, int alpha);
    void (*blend_round) (int x, int y, int w, int h, int r, uint32_t c, int alpha);
    // Direct pixel access, SCREEN space (Graphics bounds-checks both).
    void (*put_pixel)   (int x, int y, uint32_t c);
    uint32_t (*get_pixel)(int x, int y);
    // Faux-bold and soft-shadow UTF-8 text at the default glyph height.
    void (*text_bold)   (int x, int y, const char* s, uint32_t fg);
    void (*text_shadow) (int x, int y, const char* s, uint32_t fg,
                         uint32_t sh, int so);
    // UTF-8 text at an explicit glyph height `px` (default Gfx.Text uses 16).
    void (*text_px)     (int x, int y, const char* s, uint32_t fg, int px);
    // Weighted UTF-8 text: explicit glyph height + faux-bold weight rendered
    // via coverage-domain swell (clean single-blend edges, CJK undilated).
    // weight 0=normal 1=bold 2=bold+tracking.
    void (*text_w)      (int x, int y, const char* s, uint32_t fg, int px,
                         int weight);
    // Hardened TrueType engine (ttf_render.c): draws UTF-8 text via the
    // validated/lru-cached render_text_ttf() path.  NULL on the 32-bit kernel.
    void (*text_ttf)    (int x, int y, const char* s, uint32_t fg, int px);
    // Coverage-AA annular arc (thick ring segment) with feathered end caps:
    // (cx, cy, r, a0, a1, thickness, color), angles in degrees 0=E 90=S.
    void (*ring_aa)     (int cx, int cy, int r, int a0, int a1, int w,
                         uint32_t c);
    // ---- full-screen STATIC-layer cache (frame-rate optimisation) ------
    // The managed UI paints its expensive, unchanging backdrop exactly once
    // and captures the resulting backbuffer here.  Every later frame restores
    // it with row copies (~3 MB memcpy) and re-runs only the cheap dynamic
    // paint.  Host.WallInvalid() drops the cache (theme / wallpaper change).
    void (*cache_capture)(void);
    void (*cache_restore)(void);
    // Pixel width of a UTF-8 string at glyph height `px` (for centring).
    int  (*measure_px)  (const char* s, int px);
    int  (*measure)     (const char* s);      // pixel width of a UTF-8 string
    // ---- texture cache (SFS-backed .tex files, see tools/tex_pack.py) --
    int  (*has_image)   (int id);
    void (*image)       (int id, int x, int y, int w, int h);  // stretch-blit
    // Stretch-blit clipped to a SCREEN-space box [cx0,cy0,cx1,cy1).  (x,y,w,h)
    // still describes the FULL destination rect, so the texture is cropped, not
    // squashed, when it overhangs the box.  The managed window paint uses this
    // so app content can never bleed over the title bar / other windows.
    void (*image_clip)  (int id, int x, int y, int w, int h,
                         int cx0, int cy0, int cx1, int cy1);
    int  screen_w;
    int  screen_h;

    // ---- machine state ----------------------------------------------
    uint32_t (*mem_total_kb)(void);
    uint32_t (*mem_free_pages)(void);
    uint32_t (*mem_used_pages)(void);
    uint32_t (*mem_total_pages)(void);
    uint32_t (*heap_alloc_bytes)(void);
    uint32_t (*heap_free_bytes)(void);
    uint32_t (*heap_alloc_count)(void);
    uint32_t (*heap_free_count)(void);
    void     (*optimize_memory)(void);
    // Millisecond counter (monotonic, wraps after 49 days).  Drives
    // double-click detection in managed code (File Explorer etc.).
    uint32_t (*tick_ms)(void);

    int  (*list_files)(int fs, char* buf, int bufsize);
    int  (*read_file) (int fs, const char* name, unsigned char* buf, int bufsize);
    // Write a file body to durable storage (MKFS data disk).  Used by the
    // managed shell to persist personalization settings ("nexos.cfg") and to
    // save Notepad documents.  fs selects the volume (0=MKFS). Returns bytes
    // written, or -1 on error.
    int  (*write_file)(int fs, const char* name, const unsigned char* buf, int size);
    int  (*mkdir)(int fs, const char* name);
    int  (*remove)(int fs, const char* name);
    int  (*rename)(int fs, const char* old_name, const char* new_name);
    // Directory navigation for File Explorer.  The filesystem keeps a single
    // current directory per medium, so the host owns it: enter index -1 to go
    // to the volume root, idx >= 0 to enter that listing entry (must be a dir).
    int  (*enter_dir)(int fs, int idx);
    // Move one level up inside the volume.  Returns 1 when already at the root.
    int  (*dir_up)(int fs);
    // Build the current path ("MKFS", "MKFS/Desktop/sub"); returns its length.
    int  (*cwd_path)(int fs, char* buf, int size);
    // Move a file into the folder at listing index dst_idx (drag & drop).
    int  (*move_file)(int fs, const char* name, int dst_idx);
    int  (*enter_path)(int fs, const char* path);
    int  (*file_size)(int fs, const char* name);
    int  (*is_dir_name)(int fs, const char* name);
    int  (*copy_range)(int src_fs, const char* src_path, const char* name,
                       int dst_fs, const char* dst_path, int off, int len);
    // Synchronous HTTP GET for the managed Browser control.  Returns the
    // response body (or an empty string on error).  Caller copies it.
    const char* (*http_get)(const char* url);
    void (*get_time)  (int* h, int* m, int* s);

    const char* (*os_name)(void);
    const char* (*cpu_vendor)(void);
    const char* (*disk_model)(void);
    uint32_t    (*disk_size_mb)(void);
    int         (*is_64bit)(void);
    int         (*pci_count)(void);
    int         (*nic_present)(void);

    void (*exec_command)(const char* cmd, char* out, int outsize);
    void (*shutdown)(void);
    void (*reboot)(void);
    // Managed code asks the kernel to open (or focus) an application of
    // this managed Kind (e.g. Notepad from the File Explorer).
    void (*open_app)(int kind);
    // Same as open_app but ALWAYS creates another window of the app, so one
    // app can have several live instances (two File Explorers, etc.).
    void (*open_app_new)(int kind);
    // Focus / restore the window hosting this managed app id (taskbar button
    // for a specific instance, multi-instance apps).
    void (*activate_managed)(int mid);
    // Managed code asks the kernel to close every window of a Kind
    // (taskbar right-click "Close window" / "End process").
    void (*close_app)(int kind);
    // Managed code asks the kernel to EXECUTE a native Windows PE image
    // (a .exe in SFS / mkfs) through the win32_run / win64_run loader and
    // surface the windows it creates on the desktop.  This is what makes
    // a double-click on foo.exe in the File Explorer actually *run* the
    // program instead of opening it in Notepad.  Returns the number of
    // desktop windows created, 0 when the image ran but drew nothing,
    // or a negative win32_run() error code when the load failed.
    int  (*run_exe)(const char* filename);
    // Managed code asks the kernel to leave GUI mode (text terminal).
    void (*exit_gui)(void);

    // ---- sign-in ------------------------------------------------------
    // The lock screen / sign-in page is managed code (Login.cs), but the
    // account database and the password hashes live in the kernel.  These
    // four slots are the whole contract:
    //   login_check  verify a username/password pair.  On success the
    //                kernel commits the session (current uid, euid, sudo
    //                state) and returns the uid; -1 means "rejected".
    //   login_uid    uid of the session already signed in, or -1 when the
    //                machine is still locked.  Lets the shell skip the
    //                login page when the desktop is re-entered from the
    //                text terminal.
    //   user_count / user_name  enumerate accounts so the page can show a
    //                Windows-style user picker instead of a blank field.
    int         (*login_check)(const char* user, const char* pass);
    int         (*login_uid)(void);
    int         (*user_count)(void);
    const char* (*user_name)(int idx);

    // ---- audio output (64-bit kernel only) --------------------------
    //   audio_available  1 when an HD Audio codec was brought up.
    //   audio_play       feed 16-bit stereo PCM at 44.1 kHz; returns the
    //                    number of bytes consumed, or -1 when unavailable.
    //   audio_info       one-line description for the Control Panel.
    //
    // These are NULL on the 32-bit kernel, which has no sound driver (its
    // load window is full), so every caller must check audio_available
    // rather than assuming a device exists.
#if defined(__x86_64__)
    int         (*audio_available)(void);
    int         (*audio_play)(const int16_t* frames, int nframes);
    void        (*audio_info)(char* buf, int n);
#endif
};

// ---------------------------------------------------------------------
//  Lifecycle
// ---------------------------------------------------------------------
// Publish the internal calls.  Safe to call more than once; the host
// table is copied.  Must run before mforms_start().
void mforms_init(const MFormsHost* host);

// Load shell.mex and run NexOS.Forms.Shell::Init.  0 on success.
//   -1 CLR not ready   -2 image load failed   -3 Init faulted
int  mforms_start(void);

// True once mforms_start() has succeeded.
int  mforms_ready(void);

// Non-zero in a "Demo-only" kernel build: shell.mex is NOT loaded at all,
// Demo.mex owns the full screen and receives every desktop-level input
// event.  Defined in mforms.cpp and queried at RUNTIME by gui_legacy.cpp, so
// only ONE translation unit needs the NEX_DEMO_ONLY macro (mforms64.o) --
// putting it in CXX64FLAGS would silently mix staged objects again.
int  mforms_demo_only(void);

// Static-layer cache handshake (gui_legacy.cpp -> mforms.cpp).  1 == the host
// holds a valid cached backdrop, so demo_fullscreen_paint() restores it and
// runs only the dynamic managed paint; 0 == rebuild via App.Main::PaintStatic.
void mforms_demo_cache_set(int hit);

// Human-readable reason the last operation failed.
const char* mforms_report(void);

// ---------------------------------------------------------------------
//  Applications
// ---------------------------------------------------------------------
// Ask the shell to instantiate application `kind` (indices agree with
// NexOS.Forms.AppKind on the managed side).  Returns an app id >= 0.
int  mforms_open(int kind);
void mforms_close(int id);

// Window title chosen by the managed app; "" when unavailable.
const char* mforms_title(int id);

// Paint app `id` into the client rectangle (screen coordinates).
void mforms_paint(int id, int ox, int oy, int w, int h);

// Paint with a content scroll offset: the drawing origin shifts by (px,py)
// while the clip stays the client rect, so content that overflows the client
// can be panned into view (window scrollbars).  px,py are >= 0.
void mforms_paint_pan(int id, int ox, int oy, int w, int h, int px, int py);

// Largest client-space extent drawn by the last mforms_paint[_pan]()
// (content size, >= client size).  Used to size the window scrollbars.
int  mforms_content_w(void);
int  mforms_content_h(void);

// Deliver a click at screen point (mx,my).  Returns non-zero when the
// app consumed it.  Client rect is passed so layout matches the paint.
int  mforms_click(int id, int ox, int oy, int w, int h, int mx, int my);
// Window drag & drop phases, in SCREEN coordinates:
//   phase 0 = press on a managed window (arms a drag)
//   phase 1 = pointer moved while held
//   phase 2 = released; hit_id/local coords say which window is under the
//             pointer, so the source can drop onto ANOTHER window (e.g. move a
//             file from one File Explorer into a second one).
int  mforms_drag(int id, int phase, int mx, int my, int hit_id, int hx, int hy);

// Deliver a key.  `ch` is an ASCII code, or a negative virtual key
// (-1 backspace, -2 enter, -3 up, -4 down, -5 left, -6 right, -7 esc).
int  mforms_key(int id, int ch);

// Publish the pointer position (screen coordinates) so managed code can
// draw hover states.  Call once per frame before painting.
void mforms_set_mouse(int mx, int my);

// ---------------------------------------------------------------------
//  Desktop / shell surface
// ---------------------------------------------------------------------
// Non-zero when shell.mex provides a managed desktop.
int  mforms_has_desktop(void);

// Managed shell requests continuous repaints (AI desktop thinking dots /
// typewriter reveal).  The GUI main loop polls this and throttles
// render_all() to ~30 fps while it is set, because nothing else triggers
// repaints between input events.
extern int g_mforms_anim;

// Layer 1: wallpaper + desktop icons, painted *behind* the windows.
void mforms_paint_desktop(int w, int h);

// Layer 1b: finer-grained paint hooks split out of render_all() -- the
// wallpaper layer and the desktop-icons layer, referenced by gui.cpp's Win11
// desktop renderer.  In this tree the managed C# Shell::PaintDesktop paints
// the whole layer at once, so both delegate to mforms_paint_desktop().
void mforms_paint_wall(int w, int h);
void mforms_paint_desk_icons(int w, int h);

// Layer 2: taskbar + Start menu, painted *above* the windows.
void mforms_paint_overlay(int w, int h);

// Route a click at screen (mx,my) into the shell.  Returns the app Kind
// to launch, -1 when the shell consumed the click, or -2 when the point
// belongs to no shell element and the caller should try its windows.
int  mforms_desktop_click(int mx, int my);
// Desktop drag phases: 0 = button down (arm), 1 = pointer moved while held,
// 2 = released.  Returns 1 when the desktop consumed the phase (a drag started).
int  mforms_desktop_drag(int mx, int my, int phase);

// Deliver a keystroke to the desktop surface when no window is focused
// (e.g. the desktop inline-rename editor).  Returns non-zero if consumed.
int  mforms_desktop_key(int ch);

// Right-click on the desktop surface (taskbar / tray / wallpaper).  Opens
// the kernel-native context menu; returns 0 (the menu is a popup, not a
// launch target).
int  mforms_desktop_rclick(int mx, int my);

// Right-click inside a managed window (e.g. the File Explorer).  mx,my are
// screen coordinates; ox,oy,w,h are the window's client rect.
int  mforms_rclick(int id, int ox, int oy, int w, int h, int mx, int my);

// Non-zero while the Start menu is open (it is modal: give it the click).
int  mforms_desktop_menu_open(void);

// Keyboard control of the Start menu / desktop UI.
//   code 0 = toggle open/close, 1 = up, 2 = down, 3 = activate, 4 = close.
// Returns the app Kind to launch (>=0) or -1 when nothing is to be launched.
int  mforms_desktop_menu(int code);

// Bit i set == a window of Kind i is open.  Drives the taskbar's
// running-app indicators; call once per frame before painting.
void mforms_set_running(uint32_t mask);

// BUG-7 fix: publish the pinyin IME language mode so the managed taskbar
// can show the CN / EN indicator (and the native topbar strip can draw it
// at all).  mode = 1 Chinese, 0 English.  Call once per frame before
// painting the overlay, exactly like mforms_set_running().
void mforms_set_ime(int mode);

// Managed text controls publish their caret / focused input-box origin with
// Host.SetImeAnchor(x,y) (client coordinates).  Returns 1 and fills
// screen-space (x,y) when app `id` published one; 0 when no anchor exists
// and the compositor should fall back to a window-relative position.
int mforms_ime_anchor(int id, int* x, int* y);

// Managed heap pressure, 0..100, for the task manager and diagnostics.
int  mforms_heap_pct(void);

// BUG-9: 1 when the last managed paint of window `id` faulted (unbound
// icall / managed-heap exhaustion / bad method).  The compositor uses this to
// fall back to the native drawer instead of leaving a transparent, empty
// client area on screen.  0 = healthy (or no managed shell at all).
int  mforms_paint_failed(int id);

} // extern "C"

#endif // NexOS_MFORMS_H
