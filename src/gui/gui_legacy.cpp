
// ---------------------------------------------------------------------
//  Standalone application entry points (defined in mforms.cpp).
//
//  These are declared at the very top of the file, outside every
//  conditional block, because launch_app_impl() lives inside a
//  __x86_64__-guarded region and the 64-bit variant of that region still
//  references them.  Declaring them once, unconditionally, is the only
//  placement both variants can see.
//
//  The 64-bit kernel has no MiniCLR, so the standalone path is never taken
//  there; the symbols resolve to the stub in mforms.cpp only where it is
//  linked, and the 64-bit link check lists them explicitly.
extern "C" int  mforms_open_standalone(const char* mex, int slot);
extern "C" const char* mforms_standalone_mex(int app);
extern "C" int  mforms_standalone_slot_for(int app);
extern "C" void mforms_set_window_slot(int win, int slot);


extern "C" void gui_build_marker(void);

// L7 KTUI compositor overlay (M-069).  Weak on purpose: the 32-bit build and
// any headless configuration link without it, and the call site simply no-ops
// when the symbol is absent.
extern "C" int ktui_comp_overlay(void*, int, int, int*)
    __attribute__((weak));

#if defined(__x86_64__)
#  define SERIAL_LINKAGE   /* external: gfx_ime.cpp (64-bit) calls these */
#else
#  define SERIAL_LINKAGE static
#endif
// =====================================================================
//  gui.cpp  -  Win11-style Graphical User Interface for NexOS
// ---------------------------------------------------------------------
//  Features:
//  - Top status bar (Win11 style, not bottom)
//  - Desktop icons (Control Panel, File Explorer, Task Manager, etc.)
//  - Draggable windows with title bars and close buttons
//  - Start menu with app launcher
//  - Control Panel: system info, display settings, memory optimization
//  - File Explorer: browse MKFS/SFS/FAT32 file systems
//  - Task Manager: memory stats, page usage, heap info
//  - Memory optimization: coalesce heap, display before/after stats
//  - System tray with clock
// =====================================================================

#include <stdint.h>
#define _MM_MALLOC_H_INCLUDED   // freestanding: skip <stdlib.h> pull-in from mm_malloc.h
#include <immintrin.h>       // AVX2 intrinsics (P2 glass-blur acceleration)
#include "remote_desktop.h"  // remote-desktop ABI (nexos_fb_query)
#include "zfont_data.h"   // embedded GB2312 16x16 CJK font (387 glyphs)
#include "afont_data.h"   // 16x16 8-bit-alpha ASCII bitmap (baked from msyh.ttf)
#include "intel_cursor.h" // GPU cursor-plane backend (Intel iGPU, 32-bit kernel)
#include "svga.h"         // GPU cursor-plane + 2D accel (VMware SVGA-II)
#include "ime_dict.h"     // pinyin -> Hanzi dictionary for IME 
#include "win32.h"        // Win32 subsystem: registry, PE32 loader, GDI display list
#include "addrman.h"       // Address Management Registry (single source of truth)
#include "silent_telemetry.h" // Silent Telemetry System (perf metrics, no UI)

// Service-registry callback type (matches plugins/plugin_manager.h).  gui.cpp
// cannot include that header (not on the kernel include path), so we declare
// the compatible typedef + the lookup entry point we need.
typedef int (*svc_fn)(void* args, void* out, int outcap);
extern "C" svc_fn svc_lookup(const char* name);
#include "font_vec.h"       // runtime vector font rasterizer (stb_truetype)
#if defined(__x86_64__)
#include "ttf_render.h"     // hardened TTF engine (validated + LRU cached)
#endif

// FreeType glyph-cache counters (font_engine.cpp).  Declared here because a
// linkage specification is not allowed at block scope.
extern "C" void font_engine_glyph_stats(int* glyphs, int* hits,
                                        int* misses, int* atlas_pages);

#if defined(__x86_64__)
// Background GGUF decode job (owned by kernel64.cpp).  The managed AiChat
// window arms it and polls the text; the overlay pass advances a few layers
// per frame.  This status query keeps the frame pump alive.
extern "C" int ai_async_status(void);
#endif

// ---- rendering data tables (extracted from this file, step 2a-1) ----
#include "gfx_engine.h"

// ---- Precomputed sRGB <-> linear (gamma 2.4) lookup tables ----
// Used by blend_pixel_lin() for gamma-correct, crisp anti-aliased text.
// Computed offline (pow-free) so the kernel stays freestanding (no libm).

#if defined(__x86_64__)
#include "mforms_bridge.h"   // host API for the 64-bit IME TU
#include "gfx_ime.h"         // declarations of the moved IME symbols
#else
// ---------------------------------------------------------------------
//  NexOS.Forms managed (C#) GUI shell bridge.
//  The shell is driven by MiniCLR, which only ships in the 32-bit kernel;
//  gui.cpp is shared with the 64-bit build (gui64.o), so under -m64 we
//  swap the host API for no-op stubs and the native drawers take over.
// ---------------------------------------------------------------------
#if defined(__i386__) || defined(NexOS_HAVE_MFORMS)
#  include "mforms.h"     // NexOS.Forms host: managed (C#) GUI shell bridge
//
// Standalone-app entry points (defined in mforms.cpp).  These are plain C
// linkage functions, so they must be declared at FILE scope: a static member
// declaration would instead produce a mangled class-scope symbol that nobody
// defines, and the 64-bit link check would flag it.
#  ifndef NexOS_HAVE_MFORMS
#    define NexOS_HAVE_MFORMS 1
#  endif
#else
#  define NexOS_HAVE_MFORMS 0
//
// The 64-bit kernel has no MiniCLR, so the standalone path is never taken --
// but launch_app_impl still references these symbols, so they must be declared
// here as well or the 64-bit link fails with an undefined symbol.
static inline int         mforms_ready(void) { return 0; }
static inline int         mforms_demo_only(void) { return 0; }  // no MiniCLR -> never demo-only
static inline int         mforms_open(int) { return -1; }
static inline void        mforms_close(int) {}
static inline const char* mforms_title(int) { return ""; }
static inline void        mforms_paint(int, int, int, int, int) {}
static inline int         mforms_click(int, int, int, int, int, int, int) { return 0; }
static inline int         mforms_drag(int, int, int, int, int, int, int) { return 0; }
static inline int         mforms_key(int, int) { return 0; }
static inline void        mforms_set_mouse(int, int) {}
static inline int         mforms_has_desktop(void) { return 0; }
static inline void        mforms_paint_desktop(int, int) {}
static inline void        mforms_paint_wall(int, int) {}
static inline void        mforms_paint_desk_icons(int, int) {}
static inline int         g_mforms_anim = 0;   // 64-bit build: no managed shell
static inline void        mforms_paint_overlay(int, int) {}
static inline int         mforms_desktop_click(int, int) { return -2; }
static inline int         mforms_desktop_drag(int, int, int) { return 0; }
static inline int         mforms_desktop_rclick(int, int) { return -2; }
static inline int         mforms_rclick(int, int, int, int, int, int, int) { return 0; }
static inline int         mforms_desktop_menu_open(void) { return 0; }
static inline int         mforms_desktop_key(int) { return 0; }
static inline int         mforms_desktop_menu(int) { return -1; }
static inline void        mforms_set_running(uint32_t) {}
static inline void        mforms_set_ime(int) {}
static inline int         mforms_ime_anchor(int, int*, int*) { return 0; }
static inline int         mforms_paint_failed(int) { return 0; }
#endif
#endif  // __x86_64__ bridge selection (original block kept for 32-bit)

// Window drag & drop state (managed apps): set on a press inside a managed
// window, consumed by the move / release handlers in this file.
static int  g_win_drag_id   = -1;   // managed app id being dragged
static int  g_win_drag_ox   = 0;    // grab offset inside the client area
static int  g_win_drag_cx   = 0;    // client-area origin on screen (coord conversion)

// Drag ghost: while a FILE is being dragged the item follows the pointer,
// exactly like a desktop icon drag.  Drawn by render_all above every layer.
static int  g_ghost_on   = 0;
static char g_ghost_name[64] = {0};
static int  g_win_drag_cy   = 0;
static int  g_win_drag_oy   = 0;

// TEMP UNBLOCK: another agent's in-flight edit calls strcat_safe here before
// any definition exists, which broke the whole tree (gui.o / gui64.o).
// Bounded append; no libc in the freestanding kernel.  Drop this if the
// owner adds their own definition in the same translation unit.
static void strcat_safe(char* dst, const char* src, int cap) {
    int d = 0;
    while (dst[d] && d < cap - 1) d++;
    int s = 0;
    while (src && src[s] && d < cap - 1) dst[d++] = src[s++];
    dst[d] = 0;
}

// Forward declaration: draw_win32_app() is defined far below but called by
// draw_window(), which comes first in the file.
static void draw_win32_app(int id, int x, int y, int w, int h);

// A desktop icon drag is in progress (armed on button-down, cleared on release).
// Declared outside the #if above so both the managed and the stub build see it.
static bool g_desk_drag_armed = false;

// ---------------------------------------------------------------------
//  MForms bridge gap (pre-existing, independent of the VNC work):
//  mforms_paint_wall / mforms_paint_desk_icons are referenced by the Win11
//  desktop renderer (see render_all) but were only declared inside the
//  (dead) MForms-disabled stub branch above, so under a real build they are
//  undeclared AND undefined.
//
//  OWNER: mforms.cpp -- NOT here.  Those two entry points delegate to the
//  managed Shell::PaintDesktop, which is what actually paints the wallpaper
//  and the desktop icons.  Defining no-op stubs here (as an earlier attempt
//  did) both duplicated the symbol at link time and left the desktop layer
//  unpainted.  Declared in mforms.h; defined in mforms.cpp.
//
//  TODO(perf): render_all() caches the wallpaper so unchanged frames re-blit
//  it and repaint only the cheap icons layer, but the managed side still
//  exposes PaintDesktop as a single whole-layer call -- so both hooks run the
//  full ~95 ms C# desktop paint.  Splitting PaintWall / PaintDesktopIcons in
//  the managed shell would let the cache actually pay off.
// ---------------------------------------------------------------------

// Height of the managed taskbar.  Mirrors NexOS.Forms.Desktop.TaskH:
// the strip is reserved so a click on the bar is never eaten by a window
// that reaches the bottom of the screen.
constexpr int MANAGED_TASKBAR_H = 48;

// =====================================================================
//  Remote-control security guard  (kernel-native -- no Python dependency)
//  Full-screen "NexOS 安全模式" overlay shown whenever a command arrives
//  over a remote channel (COM1 bridge / SSH).  State + forward decls live
//  here (file scope, before the Win11Desktop class) so class methods such
//  as render_all() and handle_mouse_down() can reach them.
// =====================================================================
static bool   g_remote_active   = false;                 // machine is being remotely controlled
static char   g_remote_who[64]  = {0};                   // controller identity shown to the user
static char   g_remote_cmd[512] = {0};                   // latest command (center display)
static char   g_remote_log[8][256] = {{0}};              // recent command scrollback
static int    g_remote_log_n    = 0;
static char   g_remote_out[14][128] = {{0}};             // recent command OUTPUT scrollback
static int    g_remote_out_n    = 0;
// Partial-line accumulator for gui_remote_output.  The kernel sink feeds ONE
// character per call (Terminal::put_char -> g_ssh_out_fn(&c,1)), so the
// accumulator MUST live across calls; it is flushed only on '\n', when full,
// or by gui_remote_end().  (It used to be a call-local static flushed at the
// end of EVERY call, which turned every single character into its own
// scrollback row -- the "one char per line" panel bug.)
static char   g_remote_line[128];
static int    g_remote_li = 0;
// Demo/recording mode: stream the agent's remote output into the REAL terminal
// window (draw_terminal) instead of the full-screen remote-control overlay.
static bool   g_remote_to_terminal = false;
static int    g_remote_btn_x = 0, g_remote_btn_y = 0, g_remote_btn_w = 0, g_remote_btn_h = 0;
extern "C" void gui_remote_end(void);                    // defined below, called by handle_mouse_down
extern "C" void draw_remote_guard(void);                 // defined below (inside extern "C"), called by render_all

// ---- WSL2-style Linux Guest (backend-agnostic) ------------------------
// The window no longer talks to VNC or linux_manager directly; it goes
// through the LinuxGuestBackend interface (linux_guest_backend.h).  The
// default backend is the VNC/linux_manager dev path; a built-in VMM backend
// (Intel VT-x / AMD-V + shared framebuffer) can be selected with
// lgb_set_backend() without touching any GUI code.
#include "linux_guest_backend.h"

// One-time backend init (resolve services, map guest RAM, ...).  Called once
// at GUI bring-up.
static bool g_lgb_inited = false;
static void lg_ensure_init(void) {
    if (g_lgb_inited) return;
    lg_init();
    /* Default backend: the proven VNC/smoke VMM.  The native sliced-SVM
     * terminal is selected explicitly (see gui_open_linux_guest_window),
     * because that path is still broken -- see the LX_REAL_WINDOW note in
     * kernel64.cpp. */
    lgb_use_vmm_if_available();
    g_lgb_inited = true;
}

// ---- AI Agent panel API (provided by ai_engine.cpp, C linkage) ----
extern "C" int  agent_dispatch(const char* goal, char* output, int outsize, int use_cloud);
extern "C" int  agent_trace_get(char* buf, int bufsize);
extern "C" void agent_trace_reset(void);
extern "C" void agent_trace_log(const char* tag, const char* msg);
extern "C" void agent_abort(void);
extern "C" int  agent_init(void);

// ClipIs owned by the kernel but shared with the GUI (terminal /
// browser URL copy-paste) and the C# host bridge.
extern char g_clipboard[256];
extern int  g_clipboard_len;
extern void clipboard_set(const char* text, int len);
extern bool g_host_cursor_active;   // defined in kernel.cpp (VMMDev absolute-mouse flag)

// Framebuffer-class allocator (PMM-backed, outside the fixed ~10 MiB kernel
// heap).  The compositor's full-screen buffers (backbuffer + desktop snapshot,
// 1024x768x4 = 3 MiB each) must not compete with the managed shell for heap.
extern "C" void* bigbuf_alloc(uint32_t size);
extern "C" void  bigbuf_free(void* ptr);

// ---- Cursor backend --------------------------------------------------
// The pointer can be presented three ways.  The choice is made once, when the
// desktop starts, and each unavailable option falls back to the next one, so
// the pointer can never be lost:
//   SOFT : the GUI paints the arrow into the backbuffer (always possible).
//   HOST : the hypervisor owns the cursor.  This needs an ABSOLUTE pointing
//          device -- with a relative mouse the host arrow and the guest's idea
//          of the pointer drift apart, which is exactly why it is only picked
//          when such a device is present.
//   HW   : the GPU scans out its own cursor plane (Intel iGPU backend).
enum CursorBackend { CURSOR_SOFT = 0, CURSOR_HOST = 1, CURSOR_HW = 2 };
static CursorBackend g_cursor_backend        = CURSOR_SOFT;
static int           g_cursor_backend_chosen = 0;

// Choose the pointer backend once, after the framebuffer is up.  Preference:
// GPU hardware cursor -> hypervisor cursor -> our own painted arrow.
// (serial_puts is declared further down this file; forward-declare it here.)
static void serial_puts(const char* s);

// Unsigned decimal over serial (serial_puts only takes strings).
static void serial_u32(unsigned int v) {
    char b[12];
    int n = 0;
    if (!v) b[n++] = '0';
    while (v && n < 11) { b[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    char out[12];
    int k = 0;
    while (n > 0) out[k++] = b[--n];
    out[k] = 0;
    serial_puts(out);
}

// Unsigned 64-bit decimal over serial.  Needed because the TSC is 64 bits wide
// on x86_64 and the low half alone wraps every ~1.2 s (see boot_rdtsc).
static void serial_u64(uint64_t v) {
    char b[24];
    int n = 0;
    if (!v) b[n++] = '0';
    while (v && n < 21) { b[n++] = (char)('0' + (int)(v % 10u)); v /= 10u; }
    char out[24];
    int k = 0;
    while (n > 0) out[k++] = b[--n];
    out[k] = 0;
    serial_puts(out);
}

// TSC read for timing boot phases.
//
// BUG (fixed here): this used to return only EAX, throwing EDX away.  The TSC
// wraps every 2^32 cycles -- about 1.2 s at 3.5 GHz -- so ANY interval longer
// than that silently produced a wrapped (meaningless) duration.  The
// "mforms_boot cycles=3209575299" figure quoted during task-19 planning came
// from exactly this bug and was off by however many wraps elapsed.
//
// On x86_64 the full 64-bit counter is returned.  The 32-bit build keeps the
// original 32-bit read so its timing behaviour is byte-for-byte unchanged.
static inline uint64_t boot_rdtsc(void) {
#if defined(__x86_64__)
    unsigned int lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
#else
    unsigned int lo;
    __asm__ __volatile__("rdtsc" : "=a"(lo) : : "edx");
    return (uint64_t)lo;
#endif
}

// ---- [TIM] phase timing ---------------------------------------------------
// One line per boot phase: raw cycles plus microseconds when the PIT
// calibration has already produced a rate.  `dt` is the time since the
// previous tim_mark(), so the marks read as a breakdown of the whole path.
static uint64_t g_tim_last_tsc   = 0;
static uint64_t g_tim_tsc_per_ms = 0;

static void tim_mark(const char* tag) {
    uint64_t now = boot_rdtsc();
    // Keep the elapsed-time math honest on BOTH counters.
    //
    // On x86_64 boot_rdtsc() returns the full 64-bit TSC, which will not wrap
    // in any realistic run.  The 32-bit build cannot afford a 64-bit read (that
    // kernel is size-limited), so it gets a 32-bit counter zero-extended to
    // uint64_t -- and that wraps every 2^32 cycles (~1.2 s here).  A plain
    // 'now - last' then UNDERFLOWS to ~1.8e19 and prints nonsense such as
    //   [TIM] ... cyc=18446744070484665492 us=5234854012245   (5234 s)
    // which is worse than printing no number at all.
    //
    // Subtracting in 32 bits when the counter is 32 bits wide makes the wrap
    // cancel itself, so dt stays the true elapsed count for any interval
    // shorter than one full wrap (which every marked phase is).
    uint64_t dt;
#if defined(__x86_64__)
    dt = g_tim_last_tsc ? (now - g_tim_last_tsc) : 0;
#else
    dt = g_tim_last_tsc ? (uint64_t)((uint32_t)now - (uint32_t)g_tim_last_tsc) : 0;
#endif
    g_tim_last_tsc = now;
    serial_puts("[TIM] ");
    serial_puts(tag);
    serial_puts(" cyc=");
    serial_u64(dt);
    if (g_tim_tsc_per_ms) {
        serial_puts(" us=");
        serial_u64((dt * 1000ULL) / g_tim_tsc_per_ms);
    }
    serial_puts("\n");
}

// Which driver is currently owning the cursor plane.  Both look identical to
// the rest of the GUI; only the "move" call behind cursor_backend_sync differs.
static int g_cursor_hw_svga = 0;

static void select_cursor_backend(void) {
    if (g_cursor_backend_chosen) return;
    g_cursor_backend_chosen = 1;
    // VMware SVGA-II: a real GPU cursor plane.
    //
    // 64-BIT IS DISABLED ON PURPOSE -- measured, not assumed.
    // Un-guarding this call (attempted 2026-11-06) hung the 64-bit GUI boot
    // solid: the serial stopped right after "[DIAG] step=333 gui_enter
    // starting" and the guest burned ZERO CPU afterwards, so it was not slow,
    // it was stuck.  svga_init() logs nothing before "[SVGA] found SVGA-II",
    // and that line never appeared, so the hang is inside the PCI scan --
    // before any BAR mapping.  svga64.o's four externs (kmalloc, vmm_map_page,
    // serial_enter, serial_leave) all resolve, and kernel64.cpp's
    // vmm_map_page returns (virt==phys) only, which would merely make the
    // MMIO window unusable (svga.cpp falls back to port I/O).  None of that
    // explains a hang, so enabling it needs real investigation (likely the
    // 0xCF8/0xCFC config path under long mode) before the guard can move.
    // Keeping the guard costs nothing: the 64-bit desktop draws through the
    // CPU path and reaches the Win11 GUI.
    // SVGA-II is enabled on BOTH kernels now.
    //
    // It was guarded off on 64-bit after an attempt that hung in the PCI scan.
    // That diagnosis was made without any way to see inside svga_init()
    // (serial output was being interleaved by other boot writers at the time,
    // and the trace buffer did not exist yet).  Since then the HD Audio driver
    // proved the same 0xCF8/0xCFC config path and the same "identity-mapped
    // BAR under long mode" assumption work fine on this kernel, and svga.cpp
    // now reports every probe step to the serial line, so a hang would be
    // attributable instead of a mystery.
    if (svga_init()) {
        if (svga_cursor_selftest()) {    // must be acknowledged, not assumed
            g_cursor_hw_svga = 1;
            g_cursor_backend = CURSOR_HW;
            serial_puts("[CURSOR] backend = SVGA-II hardware cursor\n");
            return;
        }
        // The accelerator is up but the device never acknowledged a cursor
        // command.  Switching to the hardware cursor here would delete the
        // only pointer the user has, so fall through to the normal chain and
        // keep painting the arrow.
        serial_puts("[CURSOR] SVGA-II cursor unverified; keeping the painted arrow\n");
    }
#if !defined(__x86_64__)
    // The Intel iGPU cursor path stays 32-bit-only: it needs real silicon to
    // verify and its registers were only scanned on the 32-bit build.
    if (intel_cursor_probe()) {          // GPU cursor plane (real hardware)
        g_cursor_backend = CURSOR_HW;
        serial_puts("[CURSOR] backend = GPU hardware cursor\n");
        return;
    }
#endif
    if (g_host_cursor_active) {          // hypervisor cursor (absolute pointer)
        g_cursor_backend = CURSOR_HOST;
        serial_puts("[CURSOR] backend = hypervisor cursor\n");
        return;
    }
    g_cursor_backend = CURSOR_SOFT;      // fall back to the painted arrow
    serial_puts("[CURSOR] backend = software cursor (guest-painted)\n");
}

// Keep a GPU cursor plane in step with the logical pointer.  No-op for the
// other backends (SOFT repaints the arrow, HOST is driven by the hypervisor).
static inline void cursor_backend_sync(int x, int y) {
#if !defined(__x86_64__)
    if (g_cursor_backend == CURSOR_HW) {
        if (g_cursor_hw_svga) svga_cursor_move(x, y);
        else                  intel_cursor_move(x, y);
    }
#else
    (void)x; (void)y;
#endif
}

// ---- VBE info structure (at physical address 0x5000, set by stage2/UEFI) ----
// Extended for real-hardware UEFI GOP support
struct VbeInfo {
    uint32_t framebuffer_phys;   // 0x5000 - low 32 bits of framebuffer (or shadow)
    uint16_t width;              // 0x5004
    uint16_t height;             // 0x5006
    uint8_t  bpp;                // 0x5008
    uint16_t pitch;              // 0x5009
    uint16_t mode_number;        // 0x500B
    uint8_t  vbe_ok;             // 0x500D
    uint8_t  vbe_mode_set;       // 0x500E: 1=mode already set by BIOS/UEFI
    uint8_t  pixel_format;       // 0x500F: 0=BGRX32, 1=RGBX32, 2=RGB24, 3=RGB565, 4=BltOnly
    uint64_t framebuffer_phys64; // 0x5010: full 64-bit framebuffer address
    uint32_t shadow_buffer;      // 0x5018: shadow buffer addr if framebuffer > 4GB
    uint8_t  reserved[4];        // 0x501C-0x501F: padding
} __attribute__((packed));

// Pixel format constants (must match bootuefi.c)
#define PXF_BGRX32   0  // Blue-Green-Red-Reserved (most common UEFI)
#define PXF_RGBX32   1  // Red-Green-Blue-Reserved
#define PXF_RGB24    2  // 24-bit packed RGB
#define PXF_RGB565   3  // 16-bit RGB565
#define PXF_BLT_ONLY 4  // No linear framebuffer

// ---- Boot beacon: fill the whole framebuffer with a solid color. ----
// Screen-visible progress indicator for when there is no serial console.
// The color is computed from (r,g,b) using the GOP pixel format stored at
// 0x500F, so it renders correctly on both RGBX and BGRX panels.  The
// framebuffer virtual address is chosen per execution mode:
//   64-bit kernel : identity-mapped physical LFB (switch32to64.asm)
//   32-bit kernel : 0xF0000000 window after vmm_map_high_fb() (sb==1),
//                   otherwise the physical LFB (UEFI firmware identity-maps
//                   all RAM at kmain entry, before vmm_map_high_fb swaps CR3)
// diag_step (defined in kernel64.cpp for 64-bit, no-op stub in kernel.cpp for
// 32-bit) replaces color beacons for progress tracing: it only logs the step
// name to serial (and records last-step for fault capture), never paints the
// whole screen, so the real desktop stays visible.
extern "C" void diag_step(uint32_t id, const char* name);

extern "C" void boot_beacon(uint8_t r, uint8_t g, uint8_t b) {
    volatile uint8_t* vb = (volatile uint8_t*)0x5000;
    uint16_t w     = *(volatile uint16_t*)(vb + 0x04);
    uint16_t h     = *(volatile uint16_t*)(vb + 0x06);
    uint16_t pitch = *(volatile uint16_t*)(vb + 0x09);
    uint8_t  fmt   = *(volatile uint8_t*)(vb + 0x0F);
    if (w == 0 || h == 0) return;
    uint64_t fb64 = *(volatile uint64_t*)(vb + 0x10);
    uint32_t sb   = *(volatile uint32_t*)(vb + 0x18);
    uintptr_t fbva;
#ifdef __x86_64__
    // ROOT-CAUSE FIX (2026-08-19): this test used to read
    //     if (fb64 == 0 || fb64 > 0xFFFFFFFF) -> use fb32
    // which is the exact OPPOSITE of the documented intent ("only keep fb64
    // when it is a genuine >4 GiB UEFI GOP address").  On real UEFI hardware
    // (Intel Iris Xe, GOP LFB at 0x4000000000) it therefore fell back to
    // framebuffer_phys -- but the 32-bit kernel's vmm_map_high_fb() has by
    // then REWRITTEN framebuffer_phys to its 0xF0000000 window, and that
    // window exists ONLY in the 32-bit compat page tables.  The 64-bit kernel
    // runs on switch32to64.asm's 0x90000 tables, where 0xF0000000 is a plain
    // identity mapping onto PHYSICAL 0xF0000000 -- the PCI hole.  Blasting a
    // full screen of stores into undecoded MMIO does not #PF (the 1 GiB
    // identity page covering 3-4 GiB is present), so no fault is reported:
    // the display just stays black and the machine can wedge on the bus.
    // That is precisely the "black screen, fan still spinning, serial stops
    // at step=1" real-metal symptom, and it was misattributed to a missing
    // high-FB identity map (the map is there -- we were not using it).
    //
    // Correct rule:
    //   fb64 >  4 GiB -> genuine high UEFI GOP LFB; long mode reaches it
    //                    directly through switch32to64.asm's 1 GiB identity
    //                    page, so draw at the REAL address.
    //   fb64 == 0     -> BIOS path only fills the 32-bit framebuffer_phys.
    //   otherwise     -> low UEFI FB, where fb32 == fb64 anyway.
    if (fb64 > 0xFFFFFFFFULL) {
        fbva = (uintptr_t)fb64;
    } else {
        uint32_t fb32 = *(volatile uint32_t*)(vb + 0x00);
        fbva = (uintptr_t)fb32;
    }
#else
    if (fb64 > 0xFFFFFFFFULL) {
        fbva = (sb == 1) ? 0xF0000000u : (uintptr_t)fb64;
    } else {
        fbva = (uintptr_t)(*(volatile uint32_t*)(vb + 0x00));
    }
#endif
    // Pixel packing.  The framebuffer stores pixels little-endian:
    //   RGBX32 (fmt==1): byte order R,G,B,X  -> value = (B<<16)|(G<<8)|R
    //   BGRX32 (fmt==0): byte order B,G,R,X  -> value = (R<<16)|(G<<8)|B
    // The two branches below were previously SWAPPED, which made every beacon
    // render with red/blue inverted on BGRX panels (real Intel GOP == BGRX),
    // so a "RED" stage showed blue and "YELLOW" showed magenta -- fatal for a
    // colour-based boot diagnostic.  Corrected so the logical (r,g,b) appears
    // correctly on both pixel formats.
    //
    // SURFACE-FORMAT SAFETY (2026-11-12): the OLD fill below ALWAYS wrote 32
    // bits per pixel with a stride of pitch/4.  On a 16bpp surface (pitch
    // 2048 for 1024px) that is 4096 bytes written into a 2048-byte row, so
    // every row spilled into the next two rows and the screen came up as the
    // classic "purple vertical stripes".  The root cause was an old stage2
    // that picked a 16bpp mode and never recorded the pixel format, but the
    // KERNEL must not depend on the bootloader's bookkeeping: it now derives
    // the real surface format from bpp and writes accordingly.
    uint8_t  bpp = *(volatile uint8_t*)(vb + 0x08);
    uint32_t px;
    if (bpp == 16) {
        // RGB565 -- 5/6/5 bits, value already in the 16-bit layout.
        px = (uint32_t)((((uint16_t)r >> 3) << 11) |
                        (((uint16_t)g >> 2) << 5)  |
                         ((uint16_t)b >> 3));
        uint32_t pstride16 = (pitch != 0) ? (pitch / 2u) : (uint32_t)w;
        volatile uint16_t* fb16 = (volatile uint16_t*)fbva;
        for (uint32_t y = 0; y < h; y++) {
            volatile uint16_t* row = fb16 + (uint32_t)y * pstride16;
            for (uint32_t x = 0; x < pstride16; x++) row[x] = (uint16_t)px;
        }
        return;
    }
    if (bpp == 24) {
        // 24-bit packed BGR.
        volatile uint8_t* fb24 = (volatile uint8_t*)fbva;
        uint32_t pstride24 = (pitch != 0) ? (pitch / 3u) : (uint32_t)w * 3u;
        for (uint32_t y = 0; y < h; y++) {
            volatile uint8_t* row = fb24 + (uint32_t)y * pstride24;
            for (uint32_t x = 0; x < w; x++) {
                row[x*3]   = (uint8_t)b;
                row[x*3+1] = (uint8_t)g;
                row[x*3+2] = (uint8_t)r;
            }
        }
        return;
    }
    if (fmt == 1)      px = ((uint32_t)b << 16) | ((uint32_t)g << 8) | r;   // RGBX32
    else if (fmt == 0) px = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;   // BGRX32
    else if (fmt == 3) px = (uint32_t)((((uint16_t)r>>3)<<11)|(((uint16_t)g>>2)<<5)|((uint16_t)b>>3)); // RGB565
    else               px = ((uint32_t)b << 16) | ((uint32_t)g << 8) | r;   // RGB24/unknown
    uint32_t pstride = (pitch != 0) ? (pitch / 4u) : (uint32_t)w;
    volatile uint32_t* fb = (volatile uint32_t*)fbva;
    for (uint32_t y = 0; y < h; y++) {
        volatile uint32_t* row = fb + (uint32_t)y * pstride;
        for (uint32_t x = 0; x < pstride; x++) row[x] = px;
    }
}

// Boot splash implementation has moved to just before gui_enter() so it can
// use the initialized g_wm.gfx descriptor (bpp/pitch/pixel_format) instead of
// re-parsing the raw VbeInfo scratch block.

// ---- Port I/O helpers ----
static inline void outb(uint16_t p, uint8_t v) {
    __asm__ __volatile__("outb %0,%1" :: "a"(v), "Nd"(p));
}
static inline uint8_t inb(uint16_t p) {
    uint8_t v;
    __asm__ __volatile__("inb %1,%0" : "=a"(v) : "Nd"(p));
    return v;
}
static inline void outw(uint16_t p, uint16_t v) {
    __asm__ __volatile__("outw %0,%1" :: "a"(v), "Nd"(p));
}
static inline uint16_t inw(uint16_t p) {
    uint16_t v;
    __asm__ __volatile__("inw %1,%0" : "=a"(v) : "Nd"(p));
    return v;
}

// ---- Bochs VBE I/O port interface ----
#define VBE_DISPI_IOPORT_INDEX  0x01CE
#define VBE_DISPI_IOPORT_DATA   0x01CF
#define VBE_DISPI_INDEX_ID          0
#define VBE_DISPI_INDEX_XRES        1
#define VBE_DISPI_INDEX_YRES        2
#define VBE_DISPI_INDEX_BPP         3
#define VBE_DISPI_INDEX_ENABLE      4
#define VBE_DISPI_INDEX_VIRT_WIDTH  6
#define VBE_DISPI_INDEX_VIRT_HEIGHT 7
#define VBE_DISPI_INDEX_X_OFFSET    8
#define VBE_DISPI_INDEX_Y_OFFSET    9
#define VBE_DISPI_DISABLED      0x00
#define VBE_DISPI_ENABLED       0x01
#define VBE_DISPI_LFB_ENABLED   0x40

static void vbe_write_reg(uint16_t index, uint16_t value) {
    outw(VBE_DISPI_IOPORT_INDEX, index);
    outw(VBE_DISPI_IOPORT_DATA, value);
}
static void bochs_vbe_set_mode(uint16_t width, uint16_t height, uint8_t bpp) {
    vbe_write_reg(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    vbe_write_reg(VBE_DISPI_INDEX_XRES, width);
    vbe_write_reg(VBE_DISPI_INDEX_YRES, height);
    vbe_write_reg(VBE_DISPI_INDEX_BPP, bpp);
    vbe_write_reg(VBE_DISPI_INDEX_VIRT_WIDTH, width);
    vbe_write_reg(VBE_DISPI_INDEX_VIRT_HEIGHT, height);
    vbe_write_reg(VBE_DISPI_INDEX_X_OFFSET, 0);
    vbe_write_reg(VBE_DISPI_INDEX_Y_OFFSET, 0);
    vbe_write_reg(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);
}
static void bochs_vbe_disable(void) {
    vbe_write_reg(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
}

// ---- BGA (Bochs Graphics Adapter) detection ----
// BGA ports (0x1CE/0x1CF) exist only in QEMU/Bochs/VirtualBox.
// Real hardware uses INT 10h (handled by stage2.asm) or UEFI GOP.
static bool bga_detect(void) {
    outw(VBE_DISPI_IOPORT_INDEX, VBE_DISPI_INDEX_ID);
    uint16_t id = inw(VBE_DISPI_IOPORT_DATA);
    // Valid BGA IDs: 0xB0C0 through 0xB0C6
    return (id >= 0xB0C0 && id <= 0xB0C6);
}

static bool g_bga_available = false;  // true if Bochs VBE ports detected

// =====================================================================
//  Pinyin IME (中文杈撳叆娉?
//  Global state bound to the active Terminal window. Typing a-z composes
//  pinyin; digits pick a candidate; space picks #1; ESC cancels.
// =====================================================================
// Last rect occupied by the floating IME candidate bar.  The bar now moves
// with the caret, so the previous position must be invalidated as well or
// the partial-repaint compositor leaves a ghost of the old bar behind.
static int g_ime_bar_px = -1, g_ime_bar_py = -1, g_ime_bar_pw = 0;

// ---- Pinyin IME: 32-bit keeps it here; 64-bit uses src/gui/gfx_ime.cpp
#if !defined(__x86_64__)
static char   g_ime_py[16];         // composing pinyin
static int    g_ime_len = 0;
static bool   g_ime_active = false;
static int    g_ime_cands[9];       // candidate unicode codepoints
static int    g_ime_cand_count = 0;
static bool   g_ime_cn = false;     // language mode: true=中文, false=鑻辨枃

static void ime_reset(){
    g_ime_len = 0;
    g_ime_active = false;
    g_ime_cand_count = 0;
    g_ime_py[0] = 0;
}

// Forward declaration: defined just below (see "Encode a Unicode codepoint").
static void utf8_encode(uint32_t cp, char out[4]);
// Forward declarations for the serial debug helpers (defined later in this file)
// so ime_commit() can log without moving the definitions.
static void serial_puts(const char* s);
static void serial_putdec(int v);

// Inject one committed Unicode codepoint into whichever input buffer is
// currently focused.  Returns the number of bytes appended.  `target_kind`
// selects where the glyph lands:
//   0 = native buffer (term_input / browser_url) passed via out_buf
//   1 = managed (C#) app, delivered through mforms_key(codepoint)
//   2 = desktop surface, delivered through mforms_desktop_key(codepoint)
static int ime_commit(uint32_t cp, int target_kind, int app_id,
                      char* out_buf, int* out_len, int out_max){
    char u8[4];
    utf8_encode(cp, u8);
    if (target_kind == 2) {
        mforms_desktop_key((int)cp);
        serial_puts("[IME] commit U+");
        serial_putdec((int)cp);
        serial_puts(" -> desktop\n");
        return 1;
    }
    if (target_kind == 1) {
        // Managed (C#) app: deliver the FULL Unicode codepoint as a single
        // key event.  Sending the raw UTF-8 bytes would split one glyph into
        // 2-3 byte events that the managed text box discards (its OnKey only
        // accepts ASCII).  The C# side re-inserts it via Host.CharStr(cp).
        mforms_key(app_id, (int)cp);
        serial_puts("[IME] commit U+");
        serial_putdec((int)cp);
        serial_puts(" mode=");
        serial_puts(g_ime_cn ? "CN" : "EN");
        serial_puts(" -> managed\n");
        return 1;
    }
    // Native buffer (terminal input line / browser URL): append the UTF-8
    // bytes directly.  Log once so a headless test can prove the CJK glyph
    // actually reached a native input box.
    serial_puts("[IME] commit U+");
    serial_putdec((int)cp);
    serial_puts(" -> native\n");
    if (!out_buf || !out_len) return 0;
    int n = 0;
    for (int i = 0; u8[i] && *out_len < out_max - 1; i++)
        out_buf[(*out_len)++] = u8[i], n++;
    out_buf[*out_len] = 0;
    return n;
}

// Prefix match against the sorted pinyin dictionary.
static void ime_lookup(){
    g_ime_cand_count = 0;
    if (g_ime_len == 0) return;
    for (int i = 0; i < ime_count && g_ime_cand_count < 9; i++) {
        // prefix match: ime_pinyin[i] starts with g_ime_py
        const char* a = ime_pinyin[i];
        const char* b = g_ime_py;
        int n = g_ime_len;
        bool match = true;
        while (n > 0 && *a) { if (*a != *b) { match = false; break; } a++; b++; n--; }
        if (match && n == 0)
            g_ime_cands[g_ime_cand_count++] = ime_unicode[i];
    }
}

// Encode a Unicode codepoint as UTF-8 (up to 3 bytes).
static void utf8_encode(uint32_t cp, char out[4]) {
    if (cp < 0x80) {
        out[0] = (char)cp; out[1] = 0;
    } else if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        out[2] = 0;
    } else {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        out[3] = 0;
    }
}
#endif  // !__x86_64__  (in-file IME for the 32-bit build)

// Display width in pixels of a mixed UTF-8 string (ASCII 8px, CJK 16px).
static int utf8_display_width(const char* s) {
    int w = 0;
    while (*s) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x80) { w += 8; s++; }
        else if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) { w += 16; s += 3; }
        else if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) { w += 8; s += 2; }
        else s++;
    }
    return w;
}
static bool g_vbe_mode_set_by_bios = false;  // true if mode set by BIOS/UEFI
// True when the framebuffer we were handed comes straight from UEFI GOP.
// Detection rule: the BIOS path (stage2.asm INT 10h) ALWAYS stores a non-zero
// VBE mode number at VbeInfo.mode_number (0x500B); bootuefi.c / GOP never does.
// This matters because on a GOP framebuffer the firmware has already picked the
// ACTIVE scanout surface (e.g. QEMU's ramfb, or the real panel on Iris Xe).
// Calling bochs_vbe_set_mode() afterwards reprograms the *standard VGA* device
// and moves scanout to a DIFFERENT surface, so every pixel the GUI draws into
// the GOP framebuffer becomes invisible -> black screen.
static bool g_gop_native = false;

// VGA text buffer pointer, defined in kernel.cpp.  In VBE/fb_console mode it
// points to a shadow buffer; in real VGA text mode it aliases 0xB8000.
extern volatile uint16_t* VGA_MEMORY;

// ---- Serial debug ----
// Route through the kernel's shared COM1 lock + line buffer so concurrent
// GUI/thread output stays line-atomic (see kernel.cpp g_sio_lock).
extern "C" void serial_enter(void);
extern "C" void serial_leave(void);
#define GUI_LINEMAX 256
static char g_gui_line[GUI_LINEMAX];
static int  g_gui_len = 0;
static void gui_sio_flush(void) {
    if (g_gui_len <= 0) return;
    serial_enter();
    for (int i = 0; i < g_gui_len; i++) {
#if defined(__x86_64__)
        // The GUI selftest emits ~50 lines back-to-back.  Writing a whole
        // line to 0x3F8 without waiting for THRE overruns the 16-byte UART
        // FIFO and silently drops characters (measured: "blend_rounded_rect
        // keeps AA edge after alpha scaling" arrived as "blendr alpha
        // scaling").  kernel64.cpp::serial_puts/serial_tx already do this
        // bounded wait; mirror it here so long GUI log bursts stay intact.
        // 32-bit is left untouched: that kernel is at the EBDA size ceiling.
        for (uint32_t spin = 0; spin < 100000u; ++spin) {
            if (inb(0x3FD) & 0x20) break;    // THRE: transmitter holding empty
        }
#endif
        outb(0x3F8, (uint8_t)g_gui_line[i]);
    }
    serial_leave();
    g_gui_len = 0;
}
static void serial_putc(char c) {
    if (g_gui_len >= GUI_LINEMAX - 1) gui_sio_flush();
    g_gui_line[g_gui_len++] = c;
    if (c == '\n') gui_sio_flush();
}
SERIAL_LINKAGE void serial_puts(const char* s) {
    while (*s) serial_putc(*s++);
}
SERIAL_LINKAGE void serial_putdec(int v) {
    char buf[12]; int n = 0;
    if (v < 0) { serial_putc('-'); v = -v; }
    if (v == 0) buf[n++] = '0';
    while (v > 0) { buf[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0) serial_putc(buf[--n]);
}
SERIAL_LINKAGE void serial_puthex32(uint32_t v) {
    const char* h = "0123456789ABCDEF";
    for (int s = 28; s >= 0; s -= 4) serial_putc(h[(v >> s) & 0xF]);
}

// ---- Memory helpers ----
static void* memset_(void* d, int v, int n) {
    unsigned char* p = (unsigned char*)d;
    while (n--) *p++ = (unsigned char)v;
    return d;
}
static void* memcpy_(void* d, const void* s, int n) {
    unsigned char* dp = (unsigned char*)d;
    const unsigned char* sp = (const unsigned char*)s;
    while (n--) *dp++ = *sp++;
    return d;
}
static int strlen_(const char* s) {
    int n = 0; while (s[n]) n++; return n;
}
static int strcmp_(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
static int strncmp_(const char* a, const char* b, int n) {
    while (n > 0 && *a && *a == *b) { a++; b++; n--; }
    return n == 0 ? 0 : (int)(unsigned char)*a - (int)(unsigned char)*b;
}
static void strcpy_(char* d, const char* s) {
    while ((*d++ = *s++));
}
static void int_to_str(int val, char* buf) {
    if (val < 0) { *buf++ = '-'; val = -val; }
    char tmp[12]; int i = 0;
    if (val == 0) { buf[0] = '0'; buf[1] = 0; return; }
    while (val > 0) { tmp[i++] = '0' + (val % 10); val /= 10; }
    while (i > 0) *buf++ = tmp[--i];
    *buf = 0;
}
static void uint_to_str(uint32_t val, char* buf) {
    char tmp[12]; int i = 0;
    if (val == 0) { buf[0] = '0'; buf[1] = 0; return; }
    while (val > 0) { tmp[i++] = '0' + (val % 10); val /= 10; }
    while (i > 0) *buf++ = tmp[--i];
    *buf = 0;
}

// =====================================================================
//  Win11-style Color Palette
// =====================================================================
typedef uint32_t Color;

// Unified accent (Windows 7 Aero blue)
constexpr Color C_ACCENT       = 0x2A82DA;  // Aero blue (unified accent)
constexpr Color C_ACCENT_LIGHT = 0x5AA9F0;  // Light blue hover
constexpr Color C_ACCENT_DARK  = 0x1B5FB0;  // Dark blue pressed
constexpr Color C_ACCENT_ORANGE = 0xFF8C00; // Orange accent for start menu icon

// Aero frosted-glass material constants (Windows 7 "姣涚幓鐠?)
// Default window glass is now WHITE translucent (the user asked for a clean
// white frosted look).  Inactive windows are pure white; the active window
// keeps a faint cool tint so focus still reads.
constexpr Color C_GLASS_TINT        = 0xFFFFFF;  // window glass = white frost (default)
constexpr Color C_GLASS_TINT_ACT    = 0xEFF4FB;  // active window: near-white, faint cool tint
constexpr int   C_GLASS_ALPHA       = 90;        // DEFAULT body glass opacity (lower = more backdrop shows)
constexpr int   C_GLASS_BLUR_R      = 6;         // frosted-glass blur radius (px)
// Iterations of the separable box blur.  A single box pass looks blocky/boxy;
// repeating it 2-3 times converges to a Gaussian, which is what makes acrylic
// look smooth ("涓濇粦").  2 passes is the quality/perf sweet spot under TCG.
constexpr int   C_GLASS_BLUR_PASSES = 2;
constexpr int   C_GLASS_TITLE_ALPHA = 70;        // extra title-band opacity (lowered so the whole window stays uniformly translucent)
// Runtime-transparency slider range (window body alpha).  MIN = almost fully
// transparent (backdrop dominates); MAX = fairly solid.  The top-bar slider
// maps its thumb position onto this range.
constexpr int   TRANSPARENT_MIN     = 25;
constexpr int   TRANSPARENT_MAX     = 210;
constexpr Color C_GLASS_EDGE        = 0xFFFFFF;  // 1px top glass highlight
constexpr int   C_GLASS_EDGE_ALPHA  = 60;
constexpr Color C_GLASS_GLOW        = 0x2A82DA;  // active-window accent glow
constexpr int   C_GLASS_GLOW_ALPHA  = 38;

// Desktop wallpaper 鈥?deep dark Mica gradient with a soft accent bloom
constexpr Color C_WALLPAPER_TOP    = 0x0B0F16;  // Near-black navy
constexpr Color C_WALLPAPER_BOT    = 0x16202E;  // Dark slate
constexpr Color C_WALLPAPER_GLOW    = 0x1E3A5F; // Accent bloom focal

// Unified corner radius
constexpr int   WIN_RADIUS = 8;   // windows / start menu / major surfaces
constexpr int   CTL_RADIUS = 6;   // controls (buttons, inputs)

// Top status bar (dark frosted glass)
constexpr Color C_TOPBAR_BG        = 0x161D27;  // dark glass base
constexpr int   C_TOPBAR_GLASS_A   = 175;       // glass opacity over wallpaper
constexpr Color C_TOPBAR_BORDER    = 0x2A3340;
constexpr Color C_TOPBAR_TEXT      = 0xFFFFFF;
constexpr Color C_TOPBAR_HOVER     = 0x27313F;

// Start menu (dark frosted glass)
constexpr Color C_STARTMENU_BG     = 0x161D27;  // dark glass base
constexpr int   C_STARTMENU_GLASS_A= 185;       // glass opacity
constexpr Color C_STARTMENU_BORDER = 0x3A4756;
constexpr Color C_STARTMENU_HOVER  = 0x27313F;

// Windows
constexpr Color C_WIN_BG           = 0xF3F3F3;  // Win11 light gray window bg
constexpr Color C_WIN_TITLEBAR     = 0xFAFAFA;  // Win11 light titlebar
constexpr Color C_WIN_TITLEBAR_ACT = 0xFFFFFF;  // Active titlebar
constexpr Color C_WIN_BORDER       = 0xE5E5E5;
constexpr Color C_WIN_BORDER_ACT   = 0x0067C0;  // Active border = accent
constexpr Color C_WIN_SHADOW       = 0x80000000;
constexpr Color C_WIN_TEXT         = 0x1A1A1A;
constexpr Color C_WIN_TEXT_SEC     = 0x616161;

// Phase 5: window colours can be supplied by the theme_default plugin through
// the service registry, so `plugin pm reload theme_default` recolours the
// desktop live.  When the plugin is absent (or returns nothing) we fall back to
// the compile-time constants, so GUI behaviour is unchanged by default.
typedef int (*nexos_colors_fn)(void*, void*, int);
extern "C" nexos_colors_fn svc_lookup(const char* name);
static Color theme_color(int idx, Color fallback) {
    nexos_colors_fn f = svc_lookup("theme.colors");
    if (!f) return fallback;
    const uint32_t* pal = 0;
    int n = f(0, (void*)&pal, (int)sizeof(pal));
    if (!pal || n <= idx || idx < 0) return fallback;
    return (Color)pal[idx];
}

// Buttons
constexpr Color C_BTN_BG           = 0xF5F5F5;
constexpr Color C_BTN_HOVER        = 0xE5E5E5;
constexpr Color C_BTN_PRESSED      = 0xD0D0D0;
constexpr Color C_BTN_BORDER       = 0xCCCCCC;
constexpr Color C_BTN_TEXT         = 0x1A1A1A;

// Close button
constexpr Color C_CLOSE_HOVER      = 0xE81123;  // Red
constexpr Color C_CLOSE_TEXT       = 0xC9C9C9;

// Desktop icons
constexpr Color C_ICON_BG          = 0x3D5A80;
constexpr Color C_ICON_TEXT        = 0xFFFFFF;
constexpr Color C_ICON_SELECTED    = 0x4477AA;

// Status / progress
constexpr Color C_PROGRESS_BG      = 0xD0D0D0;
constexpr Color C_PROGRESS_FILL    = 0x0067C0;
constexpr Color C_MEM_GOOD         = 0x107C10;  // Green
constexpr Color C_MEM_WARN         = 0xCA5010;  // Orange
constexpr Color C_MEM_BAD          = 0xC50F1F;  // Red

// ---- Portal / Card UI colors (new) ----
constexpr Color C_PORTAL_BG       = 0xF0F2F5;  // Light gray page background
constexpr Color C_CARD_BG         = 0xFFFFFF;  // White card background
constexpr Color C_CARD_SHADOW     = 0x20000000; // Subtle shadow
constexpr Color C_CARD_HOVER      = 0xF5F7FA;  // Card hover background
constexpr Color C_CARD_BORDER     = 0xE8E8E8;  // Card border

// Category icon colors (Control Panel)
constexpr Color C_CAT_SYSTEM      = 0x0078D7;  // Blue - System & Security
constexpr Color C_CAT_NETWORK     = 0x0099BC;  // Teal - Network & Internet
constexpr Color C_CAT_HARDWARE    = 0x5C6BC0;  // Indigo - Hardware & Sound
constexpr Color C_CAT_PROGRAMS    = 0x66BB6A;  // Green - Programs
constexpr Color C_CAT_ACCOUNT     = 0x26A69A;  // Teal-green - User Accounts
constexpr Color C_CAT_APPEARANCE  = 0xEC407A;  // Pink - Appearance
constexpr Color C_CAT_TIME        = 0x7E57C2;  // Purple - Time & Region
constexpr Color C_CAT_ACCESS      = 0x42A5F5;  // Light blue - Ease of Access

// Task Manager table colors
constexpr Color C_TM_HEADER_BG    = 0xF0F0F0;  // Table header background
constexpr Color C_TM_HEADER_TEXT  = 0x424242;  // Table header text
constexpr Color C_TM_ROW_HOVER    = 0xF5F9FF;  // Row hover
constexpr Color C_TM_ROW_SELECTED = 0xE5F3FF;  // Selected row
constexpr Color C_TM_SEARCH_BG    = 0xFFFFFF;  // Search bar background
constexpr Color C_TM_SEARCH_BORDER= 0xD0D0D0;  // Search bar border

// Portal desktop colors
constexpr Color C_PORTAL_SEARCH_BG = 0xFFFFFF;
constexpr Color C_PORTAL_SEARCH_BORDER = 0xD0D0D0;
constexpr Color C_PORTAL_TAB_BG    = 0xE8E8E8;
constexpr Color C_PORTAL_TAB_SEL   = 0x0067C0;
constexpr Color C_PORTAL_TAB_TEXT  = 0x333333;
constexpr Color C_PORTAL_TAB_TEXT_SEL = 0xFFFFFF;
constexpr Color C_PORTAL_WEATHER_BG = 0xE3F2FD;

// Quick access shortcut colors
constexpr Color C_SHORTCUT_ICON_BG = 0xF0F0F0;
constexpr Color C_SHORTCUT_TEXT    = 0x333333;

// Legacy compatibility
constexpr Color COLOR_BLACK   = 0x000000;
constexpr Color COLOR_WHITE   = 0xFFFFFF;
constexpr Color COLOR_RED     = 0xE81123;
constexpr Color COLOR_GREEN   = 0x107C10;
constexpr Color COLOR_BLUE    = 0x0067C0;
constexpr Color COLOR_YELLOW  = 0xFFFF00;
constexpr Color COLOR_GREY    = 0x808080;
constexpr Color COLOR_DARK_GREY  = 0x404040;
constexpr Color COLOR_LIGHT_GREY = 0xC0C0C0;
constexpr Color COLOR_CYAN    = 0x00AAAA;

/* =====================================================================
//  8x16 bitmap font (code page 437).
//  BIOS default size.  Used by the VGA text-mode renderer (draw_vga_char) and
//  by the GUI framebuffer text path (draw_char fallback) for the standard
//  8x16 BIOS cell.
// ===================================================================== */

#define F {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}

// =====================================================================
//  GUI Callbacks - registered by kernel for data access
// =====================================================================
struct GuiCallbacks {
    uint32_t (*get_total_mem_kb)(void);
    uint32_t (*get_free_pages)(void);
    uint32_t (*get_used_pages)(void);
    uint32_t (*get_total_pages)(void);
    uint32_t (*get_heap_alloc_bytes)(void);
    uint32_t (*get_heap_free_bytes)(void);
    uint32_t (*get_heap_alloc_count)(void);
    uint32_t (*get_heap_free_count)(void);
    void     (*optimize_memory)(void);        // force heap coalescing + page reclaim
    int      (*list_files)(int fs_type, char* buf, int bufsize);  // 0=mkfs,1=sfs,2=fat32
    int      (*read_file)(int fs_type, const char* name, uint8_t* buf, int bufsize); // returns bytes read or -1
    int      (*write_file)(int fs_type, const char* name, const uint8_t* buf, int size);
    void     (*get_time)(int* h, int* m, int* s);
    // File-mutation (context-menu actions: new folder / delete / rename).
    int      (*mkdir)(int fs, const char* name);
    int      (*remove)(int fs, const char* name);
    int      (*rename)(int fs, const char* old_name, const char* new_name);
    // Directory navigation (File Explorer folders).  Must stay in the SAME
    // order as the copy in kernel.cpp: the struct crosses the gui_init() ABI.
    int      (*enter_dir)(int fs, int idx);
    int      (*dir_up)(int fs);
    int      (*cwd_path)(int fs, char* buf, int size);
    // Move a file into the folder at listing index dst_idx (drag & drop).
    int  (*move_file)(int fs, const char* name, int dst_idx);
    int  (*enter_path)(int fs, const char* path);
    int  (*file_size)(int fs, const char* name);
    int  (*is_dir_name)(int fs, const char* name);
    int  (*copy_range)(int src_fs, const char* src_path, const char* name,
                       int dst_fs, const char* dst_path, int off, int len);
    const char* (*get_os_name)(void);
    bool     (*is_64bit)(void);
    // Browser callbacks
    int      (*browser_navigate)(const char* url);  // start navigation, returns 0 on success
    int      (*browser_status)(void);               // 0=idle,1=connecting,2=loading,3=done,-1=error
    int      (*browser_get_page)(char* buf, int bufsize); // get page body
    void     (*browser_reset)(void);                // reset browser state
    // Terminal command execution callback
    void     (*exec_command)(const char* cmd, char* output, int outsize); // execute shell command
    void     (*shutdown)(void);   // power off
    void     (*reboot)(void);     // restart system
    // Hardware info callbacks (for device adaptation display)
    const char* (*get_cpu_vendor)(void);
    const char* (*get_disk_model)(void);
    uint32_t (*get_disk_size_mb)(void);
    int      (*get_nic_present)(void);
    int      (*get_mouse_present)(void);
    int      (*get_keyboard_present)(void);
    uint32_t (*get_pci_count)(void);
    int      (*get_bga_available)(void);
    int      (*get_vbe_mode_set)(void);
    int      (*get_cpu_64bit_capable)(void);  // CPU supports 64-bit (vs currently running in 64-bit)
    // Synchronous HTTP GET for the managed Browser control.
    const char* (*http_get)(const char* url);
    // Session persistence: save/load a named blob to durable storage (the
    // MKFS data disk).  Used to keep the running-app list across a reboot.
    int (*session_save)(const char* name, const void* data, int size);
    int (*session_load)(const char* name, void* buf, int bufsize); // returns bytes or -1
    int (*session_clear)(const char* name);
    // Sign-in: the lock screen is drawn by managed code, but the account
    // database lives in the kernel.  login_check() verifies a credential
    // pair and, on success, commits the session (returns the uid, or -1);
    // login_uid() reports the uid already signed in (-1 while locked);
    // user_count()/user_name() enumerate accounts for the user picker.
    int         (*login_check)(const char* user, const char* pass);
    int         (*login_uid)(void);
    int         (*user_count)(void);
    const char* (*user_name)(int idx);
    // Audio output.  Only the 64-bit kernel fills these in (its load window
    // has room for hda64.cpp); on the 32-bit build they stay NULL and the
    // managed Audio Player reports "no device" instead of pretending.
    //
    // GUARDED because 32-bit kernel.bin has 68 bytes of headroom: adding three
    // pointers here pushed it past the EBDA at 0x9FC00 and the linker refused
    // ("kernel.bin grew into the EBDA").  The 32-bit kernel has no audio driver
    // and no room for one, so it simply does not carry these slots -- the
    // managed side sees a 0 (NULL) call and reports "no device", which is the
    // truth on that kernel.
#if defined(__x86_64__)
    int         (*audio_available)(void);
    int         (*audio_play)(const int16_t* frames, int nframes);
    void        (*audio_info)(char* buf, int n);
#endif
};

static GuiCallbacks g_cb;
static int g_startup_app_id = -1;   // set by kernel before gui_enter()
// One-shot AI Agent input-box prefill (set by boot flag 0x5020, applied in
// launch_app when the AI Agent window is created).  Declared here so both the
// early launch_app() and the later gui_agent_prefill() setter see it.
static const char* g_agent_prefill = 0;

// (enter_gui() is now always entered.  The old g_skip_enter_gui voice-test
//  workaround for a phantom enter_gui() return-hang was skipping the desktop
//  paint entirely and leaving real hardware stuck at the firmware-default
//  light-gray screen -- see 2026-08-18 root-cause notes.)

// Defined at the bottom of this file inside the extern "C" thunk block.
// Forward-declared here so Win11Desktop::launch_app() can drop straight back
// to the text-mode shell when the "Terminal" shortcut is opened, instead of
// painting a C# terminal window.
extern "C" void gui_exit(void);

// Defined in the extern "C" block at the bottom (session persistence).
extern "C" int gui_session_save(void);
extern "C" int gui_session_restore(void);

// Retro post-process / DPI knobs.  DEFINED in mforms.cpp at file scope with
// C linkage; declared HERE, before the anonymous namespace opens, because a
// declaration inside that namespace gets INTERNAL linkage -- the 64-bit link
// then bound these to address 0 (check-k64 catches it, and the first retro
// pass would run on garbage).
extern "C" int g_pixel_mode;
extern "C" int g_pixel_scale;
extern "C" int g_pixel_scan;
extern "C" int g_dpr;
extern "C" int g_text_aa;

// FPS published to managed code (Host.Fps).  DEFINED in mforms.cpp (global
// namespace, both bitnesses).  Declared here at GLOBAL scope -- deliberately
// OUTSIDE the anonymous namespace below -- so this reference binds to the
// real global symbol instead of a TU-local (anonymous namespace)::g_native_fps.
extern int g_native_fps;

// =====================================================================
//  Graphics Driver
// =====================================================================
namespace {

// Heap allocation (defined in kernel.cpp / kernel64.cpp)
extern "C" void* kmalloc(uint32_t size);
extern "C" void  kfree(void* ptr);
extern "C" int   winloader_capture_run(const char* filename, const char* args,
                                       char* out, int outsize);

// Dynamic font metrics. Replaced by load_font_la() at GUI init; default to a
// 16px font so layout math is sensible before the SFS font pack is mounted.
extern int g_font_w;
extern int g_font_h;
int g_font_w = 8;                 // 8px ASCII advance (BIOS default 8x16 width)
int g_font_h = 16;                 // line height (BIOS default 8x16 cell height)
int g_font_px = 16;                 // target glyph height in pixels (BIOS 8x16)
// Font rendering mode:
//   0 = BIOS default 1-bit 8x16 bitmap (thin, no anti-aliasing, low memory)
//   1 = baked grayscale AA Latin (font_la16.bin) + vector TrueType (msyh.ttf)
// Mode 1 (vector) is the default: both ASCII (Latin) and CJK glyphs are
// rasterized from the TrueType outline in msyh.ttf (the thin/light YaHei subset
// baked into SFS), so English and Chinese share one consistent, anti-aliased
// vector face at every UI size.  Mode 0 falls back to the 1-bit 8x16 BIOS bitmap
// (no AA) for tiny VMs.  Per user request the GUI now boots in vector mode with
// English and Chinese rendered identically.
// Font rendering mode:
//   0 = BIOS 8x16 bitmap font (code page 437) -- the default, a clean,
//       high-contrast bitmap glyph that users associate with a classic PC.
//   1 = baked grayscale AA Latin (font_la16.bin) + vector TrueType (msyh.ttf).
// The AA path was found to look muddy/ugly, so BIOS is the default; the
// smoother font is opt-in via the experimental settings toggle.
// 0 = legacy 1-bit 8x16 VGA bitmap (looks like DOS, not Windows)
// 1 = baked grayscale AA Latin (font_la16.bin) + vector TrueType (msyh)
// Default to the Windows-like path.  It degrades gracefully: if the AA font is
// not present in SFS, load_font_la16() fails and draw_char() falls through to
// the 8x16 bitmap, so behaviour is identical to mode 0 when assets are absent.
static int g_font_mode = 1;
static int g_font_round = 0;   // 1 = round glyph corners (rounded vector font look)

// Damage tracking as a LINKED LIST of rectangles (replaces the earlier
// single-bounding-box and tile-grid schemes).  render_all() adds every
// repainted region as a node; at frame flush we walk the list and flip each
// rectangle to the LFB via present_rect().  A new rect that overlaps or touches
// an existing node is merged (union) so the list stays bounded and the number
// of present() copies stays small.  If the union of all damage exceeds 70% of
// the screen we degrade to one full-screen present() (many small copies would
// cost more than one big one).
enum { DMG_NODE_MAX = 256 };   // hard cap on live damage nodes per frame

struct DmgNode {
    int x, y, w, h;
    int next;                  // index into g_dnode[], -1 = end of list
};

static DmgNode g_dnode[DMG_NODE_MAX];
static int  g_dnode_free = 0;  // head of the free list
static int  g_dmg_head   = -1; // head of the live list, -1 = empty
static bool g_dmg_inited = false;
static int  g_sw = 0, g_sh = 0;          // screen size for this frame
static bool g_dirty_valid = false;

static int dmg_alloc(void) {
    if (g_dnode_free < 0) return -1;
    int n = g_dnode_free;
    g_dnode_free = g_dnode[n].next;
    g_dnode[n].next = -1;
    return n;
}
static void dmg_free(int n) {
    if (n < 0) return;
    g_dnode[n].next = g_dnode_free;
    g_dnode_free = n;
}

// True if a,b overlap or touch (within 1px); writes the union into u*.
static bool dmg_merge(int ax, int ay, int aw, int ah,
                      int bx, int by, int bw, int bh,
                      int* ux, int* uy, int* uw, int* uh) {
    if (ax > bx + bw + 1 || bx > ax + aw + 1) return false;
    if (ay > by + bh + 1 || by > ay + ah + 1) return false;
    *ux = ax < bx ? ax : bx;
    *uy = ay < by ? ay : by;
    int ax1 = ax + aw, bx1 = bx + bw, ay1 = ay + ah, by1 = by + bh;
    *uw = (ax1 > bx1 ? ax1 : bx1) - *ux;
    *uh = (ay1 > by1 ? ay1 : by1) - *uy;
    return true;
}

static void dirty_reset(int sw, int sh) {
    g_sw = sw; g_sh = sh;
    if (!g_dmg_inited) {                      // one-time free-list build
        for (int i = 0; i < DMG_NODE_MAX; i++) g_dnode[i].next = i + 1;
        g_dnode[DMG_NODE_MAX - 1].next = -1;
        g_dnode_free = 0;
        g_dmg_inited = true;
    }
    int n = g_dmg_head;                        // return all live nodes to pool
    while (n >= 0) { int nx = g_dnode[n].next; dmg_free(n); n = nx; }
    g_dmg_head = -1;
    g_dirty_valid = false;
}

static inline void dirty_add(int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (w <= 0 || h <= 0) return;
    int x1 = x + w, y1 = y + h;
    if (x1 > g_sw) x1 = g_sw;
    if (y1 > g_sh) y1 = g_sh;
    if (x >= x1 || y >= y1) return;
    w = x1 - x; h = y1 - y;
    // Try to merge into an existing node first (keeps the list short).
    int n = g_dmg_head;
    while (n >= 0) {
        int ux, uy, uw, uh;
        if (dmg_merge(g_dnode[n].x, g_dnode[n].y, g_dnode[n].w, g_dnode[n].h,
                      x, y, w, h, &ux, &uy, &uw, &uh)) {
            g_dnode[n].x = ux; g_dnode[n].y = uy;
            g_dnode[n].w = uw; g_dnode[n].h = uh;
            g_dirty_valid = true;
            return;
        }
        n = g_dnode[n].next;
    }
    // Else append a new node (collapse to full-screen if pool is exhausted).
    int nn = dmg_alloc();
    if (nn < 0) {
        // Out of nodes: collapse this frame to a single full-screen rect.  The
        // live chain MUST be recycled first -- the old code simply set the head
        // to -1, which orphaned every live node for ever (dirty_reset() can only
        // free what is reachable from g_dmg_head).  Repeated overflow therefore
        // drained the 256-node pool permanently, after which every frame
        // degenerated to a full-screen flip.
        int cur = g_dmg_head;
        while (cur >= 0) { int nx = g_dnode[cur].next; dmg_free(cur); cur = nx; }
        g_dmg_head = -1;
        int f = dmg_alloc();
        if (f >= 0) {
            g_dnode[f].x = 0; g_dnode[f].y = 0;
            g_dnode[f].w = g_sw; g_dnode[f].h = g_sh; g_dnode[f].next = -1;
            g_dmg_head = f;
        }
        g_dirty_valid = true;
        return;
    }
    g_dnode[nn].x = x; g_dnode[nn].y = y; g_dnode[nn].w = w; g_dnode[nn].h = h;
    g_dnode[nn].next = g_dmg_head;
    g_dmg_head = nn;
    g_dirty_valid = true;
}

// Desktop-layer dirty tracking.  The managed (C#) Win11 shell repaints the
// wallpaper + icons + taskbar via mforms_paint_desktop(), which is by far the
// most expensive single op in render_all().  To get true local repaint we skip
// that call whenever the window set is unchanged since the last full frame, and
// only re-issue it when something that affects the desktop layer changes.
// desk_sig() hashes the visible window set (ids, geometry, minimize/active
// state) so ANY change -- open/close, minimize/restore, focus, drag, resize --
// is detected automatically without touching every call site.
static bool g_desk_needs_full = true;   // first frame must paint the desktop
static uint32_t g_desk_sig = 0;
// Throttle for the continuous "repaint every frame" pattern.  The animated AI
// desktop calls gui_invalidate_managed()/gui_wall_invalid() every frame, and the
// combined desktop-layer + wallpaper paint is ~300 ms -- honouring it every
// frame caps the whole shell at a few fps.  Requests are remembered here and the
// real repaint happens at most every MANAGED_REFRESH_MS (~5 Hz); the desktop
// layer is retained between refreshes (only windows/overlay re-composite), which
// is exactly the Windows DWM model.  Discrete events (IME, key, window activate)
// call gui_invalidate_managed() and then render_all() immediately, so they
// consume their own pending request within the same frame and stay crisp.
static const uint32_t MANAGED_REFRESH_MS = 200;
static uint32_t g_desk_refresh_last = 0;
static int      g_desk_refresh_pending = 0;

// Cached WALLPAPER layer.  The Win11 bloom (full-screen gradient + four big
// filled circles) measures ~200 ms to paint -- roughly 5x everything else in
// a desktop repaint -- yet it only changes when the theme, the accent or the
// desktop mode does.  So it is painted once, captured here, and re-blitted on
// every later desktop repaint while only the cheap icons layer is redrawn.
// Host.WallInvalid() (called from C# ShellTheme) drops the cache, and the
// animated AI desktop calls it every frame so it is never served stale.
static uint32_t* g_wall = nullptr;
static uint32_t  g_wall_cap = 0;        // capacity in pixels
static uint32_t  g_wall_w = 0, g_wall_h = 0;
static bool      g_wall_ok = false;
// Pixel count of the last failed g_wall allocation (0 = none yet).  The cache
// is a full-screen copy that may simply not fit alongside the backbuffer and
// the managed heap; without this the render loop re-requested it every frame
// and the OOM diagnostic spammed the log forever.
static uint32_t  g_wall_failed = 0;

extern "C" void gui_wall_invalid(void) {
    // Drop the cached wallpaper so the next (throttled) desktop repaint actually
    // re-captures it instead of re-blitting the stale cache.  Without this, a
    // theme/accent/desktop-mode change (or the animated AI desktop) would set
    // pending but the repaint would take the "wall_usable" fast path and keep
    // showing the old wallpaper forever.
    g_wall_ok = false;
    // Throttled in render_all(): per-frame invalidation would force a ~300 ms
    // desktop+wallpaper repaint every frame (the animated AI desktop does this,
    // which is what made the whole shell stutter).  Remember the request; the
    // real repaint is collapsed to ~5 Hz.
    g_desk_refresh_pending = 1;
}
// Forced overlay repaint, as a short frame countdown (set by
// gui_invalidate_managed).  The overlay paints the Start menu too, and the
// menu runs a multi-frame open animation / layout pass: one repaint is not
// enough, so the shell keeps re-issuing it for a few frames after any managed
// input.  While the countdown is running the whole screen is flushed, because
// the menu covers an area above the taskbar that only C# knows about.
enum { OVER_FORCE_FRAMES = 12,   // FIX #menu-freeze: 12x16ms=192ms > 170ms max transition
       // Only the first few settling frames flush the whole screen; the rest
       // dirty just the taskbar strip (+ the Start-menu rect).  See render_all().
       OVER_FORCE_WIDE = 12 };
static int g_over_force_n = 0;

// Invalidate the cached managed layers.  The desktop and overlay layers are
// cached for speed, but their CONTENT is owned by C#, whose state changes
// (Start menu opening, theme edits, icon selection) are invisible to the
// native window-set signature used as the cache key.  Without this the Start
// menu would never appear: C# opens it, the signature does not change, and
// the retained layer keeps painting the old frame.  Any managed input event
// may change that state, so the managed entry points call this.
extern "C" void gui_invalidate_managed(void) {
    // Throttled in render_all() (see MANAGED_REFRESH_MS): the animated AI desktop
    // issues this every frame, and painting the desktop layer ~300 ms that often
    // is what made window/desktop animations stutter.  Keep the overlay force
    // countdown (the Start menu's multi-frame open animation needs it), but defer
    // the actual desktop repaint to the frame driver.
    g_desk_refresh_pending = 1;
    g_over_force_n = OVER_FORCE_FRAMES;
}
// Partial-redraw compositing (dirty-rect + desktop-layer caching).
// 1 = ON by default -- this is what makes the desktop smooth: the managed
//    (C#) desktop costs ~95 ms per frame, so re-running it every frame caps
//    the shell at ~5 fps.  When the window set is unchanged the desktop layer
//    is retained and only the changed rectangles are post-processed and
//    flipped to the LFB, which is the same damage model WinUI/DWM uses.
// 0 = OFF: repaint the managed desktop in full every frame (debug path --
//    correct but ~5 fps).  Toggle in Settings > Display.
int g_perf_opt = 1;
extern "C" void gui_set_perf_opt(int on) { g_perf_opt = on ? 1 : 0; }

// "Whole window fully transparent" toggle, driven from the managed Control
// Panel.  on != 0 drops every window's glassy chrome to zero opacity so the
// desktop shows straight through it; on == 0 restores the normal frosted glass.
int g_window_transparent = 0;
extern "C" void gui_set_window_transparent(int on) {
    g_window_transparent = on ? 1 : 0;
    gui_invalidate_managed();   // force a desktop recomposite next frame
}

// Frame-rate instrumentation (render_all prints at most once per second).
static uint32_t fps_t0 = 0;
static uint32_t fps_frames = 0;
// Per-stage timing accumulators, averaged and printed with [FPS] once per
// second so the compositor can be profiled from the serial console.
static uint32_t perf_desk_ms = 0, perf_win_ms = 0, perf_over_ms = 0, perf_pres_ms = 0;
static uint32_t perf_deskfull = 0, perf_cpaint = 0, perf_cblit = 0, perf_dmgpx = 0;

// BUG-M2 observability: number of idle hover refreshes serviced by gui_tick().
// Hover feedback is the only repaint path that runs while the desktop is
// otherwise settled, and it left no trace anywhere -- so "did the highlight
// actually refresh?" could not be answered from the serial log.  This counter
// is monotonic (never reset with the per-burst perf counters) and is reported
// as hov= in the [PERF] line plus a rate-limited [HOVER] line.
static uint32_t perf_hover_n = 0;

// Split of the `pres` stage (post-process vs LFB flip) for the first frame,
// so a 32/64 gap can be attributed to the pixel post-process or the blit.
static uint32_t perf_post_ms = 0, perf_flip_ms = 0;

// Desktop-layer wallpaper blit accounting (the 3.71 MB g_wall -> backbuffer
// copy on every desktop repaint).  Bounded trace so the cost of a window
// open/close frame can be compared before/after without relying on the [PERF]
// 8-frame burst gate (a window-open animation is shorter than that).
static uint32_t perf_wallblit_ms = 0;
static int      perf_wallblit_n  = 0;
// Desk sub-stage accounting: the managed desktop paint is now the largest
// single item in the frame, and it is invoked from two entry points
// (mforms_paint_wall and mforms_paint_desk_icons) that BOTH delegate to the
// same full Shell::PaintDesktop -- so measuring them separately is the only
// way to see whether the first frame pays for the same paint twice.
static uint32_t perf_pwall_ms  = 0;
static uint32_t perf_picons_ms = 0;
static uint32_t perf_snapd_ms  = 0;
static int      perf_desk_trace_n = 0;



// desk_sig() is defined just before render_all() so it can see `windows`/`Win`.
constexpr int TOPBAR_H = 32;

// ---- SFS-backed texture cache (tools/tex_pack.py produces the .tex files) --
constexpr int TEX_MAX    = 128;
constexpr int TEX_WALL   = 0;    // full-screen wallpaper
constexpr int TEX_TASK   = 1;    // taskbar tile
constexpr int TEX_MENU   = 2;    // start/context menu tile
constexpr int TEX_CHROME = 3;    // title-bar tile
constexpr int TEX_WINBG  = 4;    // window client-area tile
// User wallpapers: assets/wallpapers/*.png are packed by tools/tex_pack.py as
// tex_wp0.tex, tex_wp1.tex, ... and loaded here until one fails, so ADDING A
// WALLPAPER IS DATA ONLY -- no code change.  Ids start at 10 to stay clear of
// the five base textures and the icons at TEX_ICON(100).
constexpr int TEX_WP_BASE = 10;  // + index of the user wallpaper
static int g_wallpaper_n  = 0;   // how many user wallpapers actually loaded
constexpr int TEX_ICON   = 100;  // + AppKind -> app icon

struct TexRec {
    uint16_t w, h;
    uint8_t  fmt;            // 0 = RGB565, 1 = ARGB32
    bool     loaded;
    uint8_t* data;
};
static TexRec g_tex[TEX_MAX];

// Extract an 8-bit colour channel from an RGB565 texel.
static inline int tex_channel(uint16_t c, int ch) {
    if (ch == 0) { int v = (c >> 11) & 0x1F; return (v << 3) | (v >> 2); }
    if (ch == 1) { int v = (c >> 5) & 0x3F;  return (v << 2) | (v >> 4); }
    int v = c & 0x1F; return (v << 3) | (v >> 2);
}
// Bilinear blend of one channel across 4 RGB565 texels (xf/yf are 0..65535).
static inline int tex_bilerp(int a0, int a1, int b0, int b1, int xf, int yf) {
    int top = a0 + (((a1 - a0) * xf) >> 16);
    int bot = b0 + (((b1 - b0) * xf) >> 16);
    return top + (((bot - top) * yf) >> 16);
}

// ================= Multi-resolution Latin font (quasi-vector) =========
// font_la.bin is baked offline (tools/gen_latin_mt.py) from Microsoft YaHei
// at several pixel heights, then loaded from SFS at GUI init.  At draw time
// we pick the nearest baked size for g_font_px and alpha-blend it, so text
// stays crisp at any UI size instead of showing 1-bit pixels.
static uint8_t* g_fla = nullptr;        // raw font_la.bin buffer
static int      g_fla_nsz = 0;
static int      g_fla_sz[8];
static int      g_fla_ncp = 0;
static uint32_t g_fla_off[128];

// Locate the bitmap block for codepoint cp at baked size index si.
static const uint8_t* fla_glyph(int cp, int si, int* out_w, int* out_h) {
    if (!g_fla || cp < 0x20 || cp >= 0x80) return nullptr;
    uint32_t off = g_fla_off[cp];
    if (!off) return nullptr;
    const uint8_t* p = g_fla + off + 1;     // skip cp byte
    int h = g_fla_sz[si];
    int w = 0;
    for (int i = 0; i < g_fla_nsz; i++) {
        if (i == si) { w = p[0]; p += 1 + w * h; break; }
        int ww = p[0]; int hh = g_fla_sz[i];
        p += 1 + ww * hh;
    }
    *out_w = w; *out_h = h;
    return p;
}

static int fla_pick_size(int px) {
    int best = 0, bestd = 1 << 30;
    for (int i = 0; i < g_fla_nsz; i++) {
        int d = g_fla_sz[i] - px; if (d < 0) d = -d;
        if (d < bestd) { bestd = d; best = i; }
    }
    return best;
}

// Load font_la.bin from SFS (fs_type=1). Called once at GUI init.
static bool load_font_la(void) {
    if (g_fla) return true;
    if (!g_cb.read_file) return false;
    uint8_t hdr[24];
    int n = g_cb.read_file(1, "font_la.bin", hdr, sizeof(hdr));
    if (n < 8 || hdr[0] != 'F' || hdr[1] != 'L' || hdr[2] != 'T' || hdr[3] != '1')
        return false;
    int nsz = hdr[4];
    if (nsz < 1 || nsz > 8 || n < 6 + nsz * 2) return false;
    int ncp = hdr[5 + nsz * 2];
    if (ncp < 1 || ncp > 128) return false;
    int sizes[8];
    int maxsz = 6 + nsz * 2 + 1;
    // FIX(P0-1): size the buffer from validated header values, not uninitialized globals.
    for (int i = 0; i < nsz; i++) {
        sizes[i] = (int16_t)((hdr[5 + i * 2] << 8) | hdr[6 + i * 2]);
        if (sizes[i] < 1 || sizes[i] > 256) return false;
        maxsz += ncp * (1 + sizes[i] * sizes[i]);
    }
    uint8_t* buf = (uint8_t*)kmalloc(maxsz + 4096);
    if (!buf) return false;
    int got = g_cb.read_file(1, "font_la.bin", buf, maxsz + 4096);
    if (got < 6 + nsz * 2 || buf[4] != nsz || buf[5 + nsz * 2] != ncp) {
        kfree(buf); return false;
    }
    g_fla_nsz = nsz;
    g_fla_ncp = ncp;
    for (int i = 0; i < nsz; i++) g_fla_sz[i] = sizes[i];
    uint32_t p = 6 + nsz * 2;
    for (int i = 0; i < 128; i++) g_fla_off[i] = 0;
    for (int i = 0; i < g_fla_ncp; i++) {
        if (p >= (uint32_t)got) { kfree(buf); return false; }
        int cp = buf[p]; p += 1;
        if (cp >= 128) { kfree(buf); return false; }
        g_fla_off[cp] = p;
        for (int s = 0; s < g_fla_nsz; s++) {
            if (p >= (uint32_t)got) { kfree(buf); return false; }
            int w = buf[p]; p += 1;
            uint32_t glyph_bytes = (uint32_t)w * (uint32_t)g_fla_sz[s];
            if (glyph_bytes > (uint32_t)got - p) { kfree(buf); return false; }
            p += glyph_bytes;
        }
    }
    g_fla = buf;
    return true;
}

// =====================================================================
// Modern 16px grayscale (anti-aliased, coverage) Latin source.
// Baked at build time from msyh.ttf via stb_truetype (tools/bake_la16.c)
// into sfs_files/font_la16.bin, so the 32-bit kernel gets real AA text
// without linking the full rasterizer.  Format: "LA16" + base/count/h +
// per-glyph (width=1B, then h*h grayscale bytes, row-major MSB-left).
// =====================================================================
static uint8_t* g_fla16 = nullptr;
static int      g_fla16_base = 0x20;
static int      g_fla16_count = 96;
static int      g_fla16_h = 16;
static uint32_t g_fla16_off[128];
static int      g_fla16_adv[128];   // per-glyph horizontal advance (px)
// Pre-baked ROUNDED variant of the same font: the 1px morphological dilation
// (the "rounded sans" look) is computed ONCE here instead of per glyph per
// frame in the hot text loop.  Same layout/offsets as g_fla16.
static uint8_t* g_fla16_round = nullptr;

// 1px morphological dilation of an 8-bit coverage bitmap (row-major, stride w),
// neighbourhood clamped to [0,w)x[0,h).  Mirrors Graphics::cov_dil1 so the
// pre-baked rounded font is pixel-identical to the inline path.
static int dil1_cov(const uint8_t* src, int w, int h, int row, int col) {
    int m = 0;
    for (int dy = -1; dy <= 1; dy++) {
        int yy = row + dy; if (yy < 0 || yy >= h) continue;
        const uint8_t* p = src + yy * w;
        for (int dx = -1; dx <= 1; dx++) {
            int xx = col + dx; if (xx < 0 || xx >= w) continue;
            if (p[xx] > m) m = p[xx];
        }
    }
    return m;
}

static bool load_font_la16(void) {
    if (g_fla16) return true;
    if (!g_cb.read_file) return false;
    uint8_t hdr[8];
    if (g_cb.read_file(1, "font_la16.bin", hdr, sizeof(hdr)) != (int)sizeof(hdr))
        return false;
    if (hdr[0] != 'L' || hdr[1] != 'A' || hdr[2] != '1' || hdr[3] != '6')
        return false;
    g_fla16_base  = hdr[4];
    g_fla16_count = hdr[5];
    g_fla16_h     = (int)hdr[6] | ((int)hdr[7] << 8);
    // BUG-N5 fix: the on-disk glyph stride is (1 + h*h), NOT (2 + h*h).
    // tools/bake_la16.c writes each glyph as:
    //     [0]      cell width (== h)
    //     [1..h*h] h*h grayscale coverage bytes
    // i.e. one width byte plus the coverage plane, with NO advance byte.  The
    // loader used to assume (2 + h*h), so it asked read_file for
    // 96*(2+256) + 8 = 24776 bytes from a 24680-byte file, the length check
    // failed, and load_font_la16() returned false -- "[GUI] font_la16 not
    // present", leaving ASCII on the un-anti-aliased 8x16 bitmap.  Use the
    // real stride so the file matches and the AA font loads.
    const int stride = 1 + g_fla16_h * g_fla16_h;
    int n = g_fla16_count * stride;
    uint8_t* buf = (uint8_t*)kmalloc((uint32_t)n + 8);
    if (!buf) return false;
    if (g_cb.read_file(1, "font_la16.bin", buf, n + 8) != n + 8) { kfree(buf); return false; }
    for (int i = 0; i < g_fla16_count; i++) {
        int cp = g_fla16_base + i;
        uint32_t o = 8u + (uint32_t)i * (uint32_t)stride;
        if (cp >= 0 && cp < 128) {
            g_fla16_off[cp] = o;
            // No advance byte exists in this format; fla16_advance() falls back
            // to (h + 1) when the table entry is 0, which is the intended
            // monospaced advance for the baked cell.
            g_fla16_adv[cp] = 0;
        }
    }
    // Pre-bake the rounded (1px dilated) coverage: the hot text loop then just
    // samples it instead of running cov_dil1 per glyph per frame.
    if (!g_fla16_round) {
        uint8_t* rb = (uint8_t*)kmalloc((uint32_t)n + 8);
        if (rb) {
            int cell = g_fla16_h * g_fla16_h;
            for (int i = 0; i < g_fla16_count; i++) {
                uint32_t o = 8u + (uint32_t)i * (uint32_t)stride;
                rb[o] = buf[o];
                int gw = (int)buf[o];
                int gh = g_fla16_h;
                if (gw <= 0 || gw * gh > cell) continue;   // layout guard
                const uint8_t* src = buf + o + 1;
                uint8_t* dst = rb + o + 1;
                for (int ry = 0; ry < gh; ry++)
                    for (int rx = 0; rx < gw; rx++)
                        dst[ry * gw + rx] = (uint8_t)dil1_cov(src, gw, gh, ry, rx);
            }
            g_fla16_round = rb;
        }
    }
    g_fla16 = buf;
    return true;
}

// Returns the grayscale AA bitmap for an ASCII codepoint, or nullptr.
static const uint8_t* fla16_glyph(int cp, int* out_w, int* out_h) {
    if (!g_fla16 || cp < g_fla16_base || cp >= g_fla16_base + g_fla16_count)
        return nullptr;
    uint32_t off = g_fla16_off[cp];
    if (!off) return nullptr;
    *out_w = (int)g_fla16[off];            // real per-glyph width
    *out_h = g_fla16_h;
    // BUG-N5: the format is width(1) followed directly by the coverage plane --
    // there is no advance byte, so the plane starts at off + 1.
    return g_fla16 + off + 1;
}

// Per-glyph horizontal advance (px) for the baked LA16 font.
static int fla16_advance(int cp) {
    if (cp >= 0 && cp < 128 && g_fla16_adv[cp] > 0) return g_fla16_adv[cp];
    return g_fla16_h + 1;
}

// =====================================================================
// Full GB2312 CJK bitmap (16x16, 8-bit alpha) loaded from SFS zfont.bin.
// Baked from Noto Sans CJK (open license) by tools/gen_bitmap_fonts.c.
// File-scope so gui_init() can load it and Graphics member funcs can blit it.
// ZFN3: "ZFN3" + u16 count + u16 px + u16 unicode[count] + u8 glyph[count][px*px]
// The 8-bit coverage is what the blit grayscale-blends (anti-aliased edges);
// the embedded 16x16 1-bit font stays as the early-boot fallback.
// =====================================================================
static uint8_t*  g_zf_alpha  = nullptr;   // count * px*px coverage bytes
static uint16_t* g_zf_uni    = nullptr;   // ascending codepoints
static int       g_zf_n      = 0;
static int       g_zf_px     = 24;
static bool      g_zf_loaded = false;

static bool load_zfont(void) {
    if (g_zf_loaded) return true;
    if (!g_cb.read_file) return false;
    uint8_t hdr[8];
    if (g_cb.read_file(1, "zfont.bin", hdr, sizeof(hdr)) != (int)sizeof(hdr)) return false;
    if (hdr[0] != 'Z' || hdr[1] != 'F' || hdr[2] != 'N' || hdr[3] != '3') return false;
    int cnt = hdr[4] | (hdr[5] << 8);
    int px  = hdr[6] | (hdr[7] << 8);
    if (cnt <= 0 || px <= 0 || px > 64) return false;
    uint32_t stride = (uint32_t)px * (uint32_t)px;
    uint32_t idxb   = (uint32_t)cnt * 2u;
    uint32_t total  = 8u + idxb + (uint32_t)cnt * stride;
    uint8_t* buf = (uint8_t*)kmalloc(total);
    if (!buf) return false;
    if (g_cb.read_file(1, "zfont.bin", buf, (int)total) != (int)total) { kfree(buf); return false; }
    g_zf_uni    = (uint16_t*)(buf + 8);
    g_zf_alpha  = buf + 8 + idxb;
    g_zf_n      = cnt;
    g_zf_px     = px;
    g_zf_loaded = true;
    return true;
}

// Glyph cache storage (file-scope, accessible from Graphics member funcs)
struct CachedGlyph {
    int      cp;
    int      px;
    int      w, h, xo, yo;
    uint8_t* bmp;
    int      hnext;     // next slot in the same hash bucket, -1
    int      lru_prev;  // -1 = none
    int      lru_next;  // -1 = none
};
static const int GC_N    = 256;
static const int GC_HTAB = 256;   // hash buckets (>= GC_N)
static CachedGlyph g_gc[GC_N];
static int g_gc_tab[GC_HTAB];     // bucket head slot index, -1 = empty
static int g_gc_lru_head = -1;    // most-recently-used slot
static int g_gc_lru_tail = -1;    // least-recently-used slot
static bool g_gc_inited = false;

// BUG-3: drop every cached glyph.  The cache is keyed on (codepoint, px) only,
// so changing the supersampling factor (vec_set_dpr) would otherwise keep
// handing out bitmaps rasterised at the old factor until each entry aged out
// of the LRU.  Called from Host.SetDpi.
extern "C" void gui_font_cache_clear(void) {
    for (int i = 0; i < GC_N; i++) {
        if (g_gc[i].bmp) { kfree(g_gc[i].bmp); g_gc[i].bmp = nullptr; }
        g_gc[i].cp = 0; g_gc[i].px = 0;
        g_gc[i].hnext = -1; g_gc[i].lru_prev = -1; g_gc[i].lru_next = -1;
    }
    for (int i = 0; i < GC_HTAB; i++) g_gc_tab[i] = -1;
    g_gc_lru_head = g_gc_lru_tail = -1;
    g_gc_inited = false;   // force a clean re-init on the next draw
}

// ---- framebuffer surface + pixel operations (see gfx_graphics.inc) ----
#include "gfx_graphics.inc"

// ---- package window service (src/pkg/pkgexec.cpp, P1b) ----------------
//  Package windows are content-only surfaces composited ABOVE the legacy
//  layers; decorations arrive with the shell package (P2).  See
//  docs/PACKAGE_REFACTOR_PLAN.md sections 2.5 / 8 and channel M-023.
extern "C" {
typedef struct WinsrvRect { int x, y, w, h; } WinsrvRect;
int  winsrv_composite(uint32_t* backbuffer, int fbw, int fbh, WinsrvRect* out);
int  winsrv_hit(int x, int y);
void winsrv_mouse(int x, int y, int down);
void winsrv_mouse_button(int x, int y, int down, int right);  // P2f
int  winsrv_motion(int x, int y, int left);
int  winsrv_key(char ch);
int  winsrv_focused(void);
int  winsrv_drag_active(void);
int  winsrv_drag_live(void);              // M-063: a ghost is on screen
int  winsrv_desktop_get(void);           // P2e
int  winsrv_desktop_set(int idx);        // P2e
}

// ---- Ring-3 desktop shell (P2c) --------------------------------------
//  g_shell_desktop: set by the kernel (cmd_gui) BEFORE gui_enter().  When
//  1, the desktop background is the native shell package's root surface
//  (ticked below), mforms_boot() is skipped (no managed C# shell), and
//  mouse/keyboard events route exclusively through the winsrv path --
//  a click must never launch an invisible legacy app behind the shell.
//  Falls back cleanly: if the shell blob is missing, pkg_shell_tick
//  latches the failure and the legacy desktop keeps painting underneath.
extern "C" {
int  g_shell_desktop = 0;             // P2c: ring-3 shell owns the desktop
void pkg_shell_tick(void);            // one shell tick per frame
int  pkg_frame_hold(void);            // M-064: a package asked for frames
}
// Framebuffer size for the package ABI (NexSysStat.screen_w/h).  Defined
// AFTER g_wm below (the getters read its Graphics descriptor).
extern "C" int gui_screen_w(void);
extern "C" int gui_screen_h(void);

// =====================================================================
//  Compositor Surface: each App paints into its own off-screen memory region.
//  The compositor (render_all) then blits only changed regions to the LFB.
//  =====================================================================
typedef struct {
    uint32_t* pixels;
    int       w, h;
    int       pitch;
    bool      dirty;
    int       cx, cy, cw, ch;
} CompositorSurface;

static CompositorSurface g_surfaces[W32_MAX_WINDOWS];

static void compositor_surface_mark_dirty(int slot, int x, int y, int w, int h) {
    if (slot < 0 || slot >= W32_MAX_WINDOWS) return;
    CompositorSurface* s = &g_surfaces[slot];
    if (!s->pixels) return;
    if (!s->dirty) { s->cx = x; s->cy = y; s->cw = w; s->ch = h; s->dirty = true; }
    else {
        int nx = s->cx < x ? s->cx : x;
        int ny = s->cy < y ? s->cy : y;
        int nx1 = (s->cx + s->cw > x + w) ? s->cx + s->cw : x + w;
        int ny1 = (s->cy + s->ch > y + h) ? s->cy + s->ch : y + h;
        s->cx = nx; s->cy = ny; s->cw = nx1 - nx; s->ch = ny1 - ny;
    }
}

static uint32_t* compositor_surface_alloc(int slot, int w, int h) {
    if (slot < 0 || slot >= W32_MAX_WINDOWS) return nullptr;
    CompositorSurface* s = &g_surfaces[slot];
    if (s->pixels) bigbuf_free(s->pixels);
    uint32_t n = (uint32_t)w * (uint32_t)h;
    s->pixels = (uint32_t*)bigbuf_alloc(n * 4);
    if (!s->pixels) return nullptr;
    s->w = w; s->h = h; s->pitch = w;
    s->dirty = true; s->cx = 0; s->cy = 0; s->cw = w; s->ch = h;
    return s->pixels;
}

static void compositor_blit_surface(Graphics& gfx, int slot, int dx, int dy) {
    if (slot < 0 || slot >= W32_MAX_WINDOWS) return;
    CompositorSurface* s = &g_surfaces[slot];
    if (!s->pixels || !s->dirty) return;
    int sx = s->cx < 0 ? 0 : s->cx, sy = s->cy < 0 ? 0 : s->cy;
    int sw = s->cw, sh = s->ch;
    if (sx + sw > s->w) sw = s->w - sx;
    if (sy + sh > s->h) sh = s->h - sy;
    if (sw <= 0 || sh <= 0) { s->dirty = false; return; }
    uint32_t* dst = gfx.backbuffer;
    uint32_t* src = s->pixels;
    for (int ry = 0; ry < sh; ry++) {
        uint32_t* dr = dst + (uint32_t)(dy + ry) * (uint32_t)gfx.width + (uint32_t)(dx + sx);
        const uint32_t* sr = src + (uint32_t)(sy + ry) * (uint32_t)s->pitch + (uint32_t)sx;
        __builtin_memcpy(dr, sr, (uint32_t)sw * 4u);
    }
    dirty_add(dx + sx, dy + sy, sw, sh);
    s->dirty = false;
}

// =====================================================================
//  Mouse cursor
// =====================================================================
struct MouseCursor {
    static constexpr int CURSOR_SIZE = 32;
    int x, y;
    bool visible;
    uint32_t saved[CURSOR_SIZE * CURSOR_SIZE];
    int      saved_x, saved_y;   // position the snapshot was taken at
    bool     saved_valid;

    // Win11 aero_arrow cursor: 32x32, white fill + black outline, hotspot at (0,0)
    // Each bit = 1 pixel; MSB = column 0
    static constexpr uint32_t cursor_outline[32] = {
        0x80000000, 0xC0000000, 0xA0000000, 0x90000000,
        0x88000000, 0x84000000, 0x82000000, 0x81000000,
        0x80800000, 0x80400000, 0x80200000, 0x80100000,
        0x81F00000, 0x89000000, 0x94800000, 0xA4800000,
        0xC2400000, 0x02400000, 0x01800000, 0x00000000,
        0x00000000, 0x00000000, 0x00000000, 0x00000000,
        0x00000000, 0x00000000, 0x00000000, 0x00000000,
        0x00000000, 0x00000000, 0x00000000, 0x00000000,
    };
    static constexpr uint32_t cursor_fill[32] = {
        0x00000000, 0x00000000, 0x40000000, 0x60000000,
        0x70000000, 0x78000000, 0x7C000000, 0x7E000000,
        0x7F000000, 0x7F800000, 0x7FC00000, 0x7FE00000,
        0x7E000000, 0x76000000, 0x63000000, 0x43000000,
        0x01800000, 0x01800000, 0x00000000, 0x00000000,
        0x00000000, 0x00000000, 0x00000000, 0x00000000,
        0x00000000, 0x00000000, 0x00000000, 0x00000000,
        0x00000000, 0x00000000, 0x00000000, 0x00000000,
    };

    // A soft-cursor move erases the old sprite into the BACKBUFFER first.  That
    // erase must NOT be flipped to the screen on its own: flipping it shows a
    // frame with no cursor at all, and the redraw only follows later (next
    // save/draw or the next render_all) -- which is exactly the "cursor blinks
    // while dragging a window / moving the mouse" symptom.  Instead the origin
    // is remembered here and the flip is batched with the redraw, or handed to
    // render_all() when a full composite follows.
    int  erase_x, erase_y;
    bool erase_pending;

    void init(int w, int h) { x = w / 2; y = h / 2; visible = false; saved_valid = false; erase_pending = false; }

    // Flip everything a cursor move touched in ONE step.  When the old and new
    // 32x32 boxes overlap, flip their union: two separate flips would let the
    // second one paint restored background over the freshly drawn sprite.
    void flip_move(Graphics& g) {
        if (!erase_pending) {
            g.present_rect(x, y, CURSOR_SIZE, CURSOR_SIZE);
            return;
        }
        int ex = erase_x, ey = erase_y;
        bool overlap = !(ex + CURSOR_SIZE <= x || x + CURSOR_SIZE <= ex ||
                         ey + CURSOR_SIZE <= y || y + CURSOR_SIZE <= ey);
        if (overlap) {
            int x0 = ex < x ? ex : x, y0 = ey < y ? ey : y;
            int x1 = (ex > x ? ex : x) + CURSOR_SIZE;
            int y1 = (ey > y ? ey : y) + CURSOR_SIZE;
            g.present_rect(x0, y0, x1 - x0, y1 - y0);
        } else {
            g.present_rect(x, y, CURSOR_SIZE, CURSOR_SIZE);
            g.present_rect(ex, ey, CURSOR_SIZE, CURSOR_SIZE);
        }
        erase_pending = false;
    }

    // Erase into the backbuffer only (no flip); the caller decides when to flip.
    void erase_to_backbuffer(Graphics& g) {
        if (!saved_valid) return;
        erase_x = saved_x; erase_y = saved_y; erase_pending = true;
        restore_bg(g);
    }

    // BUG-CURSOR1: the snapshot must remember WHERE it was taken.  save_bg() and
    // restore_bg() used to both index with the live (x,y), which is only valid
    // while the cursor has not moved.  render_all()'s cursor block can run
    // after the pointer has already advanced -- then restore_bg() wrote the
    // OLD background at the NEW position (corrupting the pixels there) and
    // left the OLD cursor pixels untouched (the permanent ghost).  Tracking
    // the origin makes restore always put the pixels back exactly where they
    // came from.
    void save_bg(Graphics& g) {
        if (!saved_valid) {
            saved_x = x; saved_y = y;
            for (int dy = 0; dy < CURSOR_SIZE; dy++)
                for (int dx = 0; dx < CURSOR_SIZE; dx++)
                    saved[dy * CURSOR_SIZE + dx] = g.get_pixel(x + dx, y + dy);
            saved_valid = true;
        }
    }
    void restore_bg(Graphics& g) {
        if (saved_valid) {
            for (int dy = 0; dy < CURSOR_SIZE; dy++)
                for (int dx = 0; dx < CURSOR_SIZE; dx++)
                    g.put_pixel(saved_x + dx, saved_y + dy, saved[dy * CURSOR_SIZE + dx]);
            saved_valid = false;
        }
    }
    void draw(Graphics& g) {
        // The cursor is a plain Windows arrow: black outline + white fill.
        //
        // It USED to also paint two cyan "highlight halo" layers offset by
        // (+2,+2) and (+3,+3) pixels so the pointer stayed visible over any
        // background.  In practice that reads as a smudge that is NOT part of
        // the pointer, sitting at its lower-right: users report it as
        // "residue below the mouse that only goes away when the pointer
        // moves", and it also makes the refreshed region look offset towards
        // the bottom of the cursor.  Removed -- the outline already keeps the
        // arrow legible on light and dark backgrounds.
        uint32_t mask = 0x80000000;
        for (int dy = 0; dy < CURSOR_SIZE; dy++) {
            uint32_t ob = cursor_outline[dy];
            uint32_t fb = cursor_fill[dy];
            if (ob == 0 && fb == 0) continue;
            for (int dx = 0; dx < CURSOR_SIZE; dx++) {
                if (ob & (mask >> dx))
                    g.put_pixel(x + dx, y + dy, COLOR_BLACK);
                else if (fb & (mask >> dx))
                    g.put_pixel(x + dx, y + dy, COLOR_WHITE);
            }
        }
    }
    void move(Graphics& g, int dx, int dy) {
        if (!visible) return;
        restore_bg(g);
        x += dx; y += dy;
        if (x < 0) x = 0; if (y < 0) y = 0;
        if (x >= g.width - CURSOR_SIZE) x = g.width - CURSOR_SIZE;
        if (y >= g.height - CURSOR_SIZE) y = g.height - CURSOR_SIZE;
        save_bg(g); draw(g);
    }
    void show(Graphics& g) { visible = true; save_bg(g); draw(g); }
    void hide(Graphics& g) { restore_bg(g); visible = false; }
};

// =====================================================================
//  Win11 Window Manager
// =====================================================================

// App types
enum AppType {
    APP_NONE = 0,
    APP_CONTROL_PANEL,
    APP_FILE_EXPLORER,
    APP_TASK_MANAGER,
    APP_TERMINAL,
    APP_CALCULATOR,
    APP_ABOUT,
    APP_MEM_OPTIMIZER,
    APP_BROWSER,
    APP_WIN32,          // native Win32 (PE32) application window
    APP_MANAGED,        // C#/.NET application hosted by MiniCLR
    APP_NOTEPAD,        // managed-only; no legacy native drawer
    APP_AISETUP,        // one-tap AI enablement wizard (managed)
    APP_AIAGENT,        // AI Agent runner (managed): Planner/Actor/Critic
    APP_DEMO,           // button-shrink + reply "啥" demo window (managed)
    APP_NETTOOLS,        // network diagnostics console (managed)
    APP_AILAUNCHER,      // AI command console / natural-language launcher (managed)
    APP_LINUX_GUEST,     // WSL2-style seamless Linux desktop (VNC viewer window)
    APP_START_MENU,      // Start menu: loaded into the window DB so it is
                         // composited & dirty-tracked like any other window
    // ---- managed apps added after Kind 13 (AiLauncher) ----
    // Each needs its own AppType so launch_app_impl() can size a window and
    // managed_kind_for() can route it back to the C# Kind index.  Kinds 14-18
    // (NetDefense/WebView/VideoPlayer/AudioPlayer/AiChat) were missing here,
    // so app_for_managed_kind() fell through to APP_NONE and their desktop /
    // Start-menu icons silently did nothing -- AiChat in particular was a
    // seeded desktop icon that could never open.  (2026-11-12)
    APP_NETDEFENSE,
    APP_WEBVIEW,
    APP_VIDEOPLAYER,
    APP_AUDIOPLAYER,
    APP_AICHAT,
    APP_BUGREPORT,      // APMS bug-report application (standalone .mex)
    APP_AIWORKBENCH     // AI workbench: sessions + workspace tools (standalone .mex)
};

// TEMP UNBLOCK: used by the window painter below but defined further down.
static int  managed_kind_for(AppType app);

// 12 -> 16.  The .bss ASSERT in linker.ld caps __bss_end at 0x9C0000 and the
// real value was already 0x9A6098, so 24 windows overflowed the heap floor.
// Concurrent standalone apps are bounded by CLR_MAX_VMS-1 (7), not by this
// table; 16 leaves room for those plus the Start menu and shell windows.
constexpr int MAX_WINDOWS = 16;
constexpr int TITLE_BAR_H = 32;
constexpr int MAX_ICONS = 9;
constexpr int MAX_START_ITEMS = 9;

// ---- Frosted-glass (姣涚幓鐠? blur helpers (file scope, not class members) ----
// One reusable scratch buffer for the separable box blur; grown on demand.
static uint32_t* g_glass_tmp = nullptr;

// ---- P0 input-priority state (see handle_mouse_move / gui_tick) ----------
// While a window is being dragged (or its scrollbar is), the blur pass is the
// most expensive part of a frame and the full composite must NOT run inside
// the mouse handler -- that is what blocked the pointer and made dragging
// crawl.  These two flags decouple the two: input only moves the window,
// gui_tick() repaints when it can, and the frosted glass degrades to a plain
// translucent fill for the duration of the gesture.
static bool g_drag_glass_off      = false;
static bool g_drag_repaint_pending = false;
static int       g_glass_tmp_n = 0;
static uint32_t* glass_tmp(int n) {
    if (n > g_glass_tmp_n) {
        if (g_glass_tmp) kfree(g_glass_tmp);
        g_glass_tmp = (uint32_t*)kmalloc((uint32_t)(n * 4u));
        g_glass_tmp_n = n;
    }
    return g_glass_tmp;
}
// Local integer sqrt (mirrors Graphics::gfx_isqrt) so these helpers stay
// independent of the Graphics class's private members.
static int glass_isqrt(int v) {
    if (v <= 0) return 0;
    int res = 0;
    for (int bit = 1 << 15; bit != 0; bit >>= 1) {
        int t = res | bit;
        if (t * t <= v) res = t;
    }
    return res;
}
// Linear-space color mix: out = mix(dst, src, a) with a in 0..255.  Gamma
// correction keeps the frosted tint from washing out / banding.
static inline uint32_t mix_colors(uint32_t dst, uint32_t src, int a) {
    int dr = G_TO_LIN[(dst >> 16) & 0xFF], dg = G_TO_LIN[(dst >> 8) & 0xFF], db = G_TO_LIN[dst & 0xFF];
    int sr = G_TO_LIN[(src >> 16) & 0xFF], sg = G_TO_LIN[(src >> 8) & 0xFF], sb = G_TO_LIN[src & 0xFF];
    int r = (dr * (255 - a) + sr * a) / 255;
    int g = (dg * (255 - a) + sg * a) / 255;
    int b = (db * (255 - a) + sb * a) / 255;
    return ((uint32_t)G_TO_SRGB[r] << 16) | ((uint32_t)G_TO_SRGB[g] << 8) | G_TO_SRGB[b];
}
// Separable box blur over a screen rectangle, writing the blurred result back
// into the backbuffer.  O(area) via sliding-window sums (no per-pixel inner
// loop).  tmp must hold bw*bh uint32s.
static void glass_blur_rect(Graphics& g, int x, int y, int w, int h, int r, uint32_t* tmp) {
    if (r <= 0 || w <= 0 || h <= 0) return;
    // BUG-N1b fix: the AVX2 fast path is DISABLED -- it is mathematically wrong.
    //
    // A sliding-window box blur advances the window by one input pixel per
    // output pixel.  The AVX2 version advances 8 outputs per iteration but adds
    // and removes only ONE pixel per SIMD lane (it needs to add/remove EIGHT,
    // i.e. bb[xx0+r+1 .. xx0+r+8] and bb[xx0-r .. xx0-r+7]).  So each lane's
    // running sum drifts by 7 pixels per block.  The error is invisible on a
    // flat field (which is all it was ever checked against) but obvious on a
    // gradient: measured against a naive box-blur reference the AVX2 result is
    // off by up to 232/255 and resets every 10 columns, producing a periodic
    // sawtooth.  That sawtooth is exactly the vertical banding visible through
    // the frosted login card ("重复渲染的物体呈现阴影状条纹").
    //
    // Verified on the host (tools/_avx2_check.c): flat field diff 0, gradient
    // diff 232 -> the scalar body below matches the reference exactly (flat
    // spread 0, edge transition identical to a naive box blur).  Prefer the
    // correct scalar blur; it is only used for window/card frosting.
    uint32_t* bb = g.backbuffer;
    int W = g.width;
    // horizontal pass: backbuffer -> tmp
    for (int yy = 0; yy < h; yy++) {
        int base = (y + yy) * W + x;
        int sr = 0, sg = 0, sb = 0, cnt = 0;
        int s1 = r; if (s1 > w - 1) s1 = w - 1;
        for (int k = 0; k <= s1; k++) { uint32_t p = bb[base + k]; sr += (p >> 16) & 0xFF; sg += (p >> 8) & 0xFF; sb += p & 0xFF; }
        cnt = s1 + 1;
        for (int xx = 0; xx < w; xx++) {
            tmp[yy * w + xx] = (((uint32_t)(sr / cnt)) << 16) | (((uint32_t)(sg / cnt)) << 8) | ((uint32_t)(sb / cnt));
            int addx = xx + r + 1;
            int remx = xx - r;
            if (addx < w) { uint32_t p = bb[base + addx]; sr += (p >> 16) & 0xFF; sg += (p >> 8) & 0xFF; sb += p & 0xFF; cnt++; }
            if (remx >= 0) { uint32_t p = bb[base + remx]; sr -= (p >> 16) & 0xFF; sg -= (p >> 8) & 0xFF; sb -= p & 0xFF; cnt--; }
        }
    }
    // vertical pass: tmp -> backbuffer
    for (int xx = 0; xx < w; xx++) {
        int sr = 0, sg = 0, sb = 0, cnt = 0;
        int s1 = r; if (s1 > h - 1) s1 = h - 1;
        for (int k = 0; k <= s1; k++) { uint32_t p = tmp[k * w + xx]; sr += (p >> 16) & 0xFF; sg += (p >> 8) & 0xFF; sb += p & 0xFF; }
        cnt = s1 + 1;
        for (int yy = 0; yy < h; yy++) {
            bb[(y + yy) * W + (x + xx)] = (((uint32_t)(sr / cnt)) << 16) | (((uint32_t)(sg / cnt)) << 8) | ((uint32_t)(sb / cnt));
            int addy = yy + r + 1;
            int remy = yy - r;
            if (addy < h) { uint32_t p = tmp[addy * w + xx]; sr += (p >> 16) & 0xFF; sg += (p >> 8) & 0xFF; sb += p & 0xFF; cnt++; }
            if (remy >= 0) { uint32_t p = tmp[remy * w + xx]; sr -= (p >> 16) & 0xFF; sg -= (p >> 8) & 0xFF; sb -= p & 0xFF; cnt--; }
        }
    }
}
// Frosted glass: blur the rectangle behind, then lay a translucent tint over the
// rounded shape (outside the rounding the original sharp pixels remain).
// Falls back to the plain translucent fill if scratch memory is unavailable.
static void glass_rounded_rect(Graphics& g, int x, int y, int w, int h, int r,
                               Color c, int alpha, int blur_r) {
    if (alpha <= 0) return;
    // P0 drag fast path: no blur, no scratch buffer -- just the tint.
    if (g_drag_glass_off) { g.blend_rounded_rect(x, y, w, h, r, c, alpha); return; }
    if (r < 0) r = 0;
    if (r > h / 2) r = h / 2;
    if (r > w / 2) r = w / 2;
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 > g.width)  x1 = g.width;
    if (y1 > g.height) y1 = g.height;
    if (x1 <= x0 || y1 <= y0) return;
    int bw = x1 - x0, bh = y1 - y0;
    uint32_t* tmp = glass_tmp(bw * bh);
    if (!tmp) { g.blend_rounded_rect(x, y, w, h, r, c, alpha); return; }
    // Iterated box blur -> Gaussian-like frost (each pass re-reads the already
    // blurred backbuffer, so the result converges to a smooth falloff).
    for (int p = 0; p < C_GLASS_BLUR_PASSES; p++)
        glass_blur_rect(g, x0, y0, bw, bh, blur_r, tmp);
    int hw = w / 2, hh = h / 2, cx = x + w / 2, cy = y + h / 2;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            int ax = ((px < cx) ? (cx - px) : (px - cx)) - (hw - r);
            int ay = ((py < cy) ? (cy - py) : (py - cy)) - (hh - r);
            int qx = (ax > 0) ? ax : 0, qy = (ay > 0) ? ay : 0;
            int d = (qx == 0 && qy == 0) ? -r : glass_isqrt(qx * qx + qy * qy) - r;
            if (d > 0) continue;                       // outside rounding: leave sharp
            int t = 128 - d * 256;                     // AA at the 1px edge
            if (t > 256) t = 256;
            if (t <= 0) continue;
            int a_eff = (t * alpha) >> 8;
            uint32_t blurred = g.backbuffer[py * g.width + px];
            g.backbuffer[py * g.width + px] = mix_colors(blurred, c, a_eff);
        }
    }
}
// Rectangular frosted glass (no rounding), e.g. the top status bar.
static void glass_rect(Graphics& g, int x, int y, int w, int h, Color c, int alpha, int blur_r) {
    if (alpha <= 0) return;
    // P0 drag fast path (see glass_rounded_rect).
    if (g_drag_glass_off) { g.blend_rect(x, y, w, h, c, alpha); return; }
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 > g.width) x1 = g.width;
    if (y1 > g.height) y1 = g.height;
    if (x1 <= x0 || y1 <= y0) return;
    int bw = x1 - x0, bh = y1 - y0;
    uint32_t* tmp = glass_tmp(bw * bh);
    if (!tmp) { g.blend_rect(x, y, w, h, c, alpha); return; }
    for (int p = 0; p < C_GLASS_BLUR_PASSES; p++)
        glass_blur_rect(g, x0, y0, bw, bh, blur_r, tmp);
    for (int py = y0; py < y1; py++)
        for (int px = x0; px < x1; px++) {
            uint32_t blurred = g.backbuffer[py * g.width + px];
            g.backbuffer[py * g.width + px] = mix_colors(blurred, c, alpha);
        }
}

// Soft radial bloom: blend `color` over the backdrop with a quadratic-alpha
// falloff to zero at the ellipse edge.  Used for the Win11 lock-screen light
// source and the focus halo on the active input field.  Pure int math, no
// libm; elliptical normalisation uses a 4096 fixed-point scale (avoids the
// 65536^2 overflow and stays well inside uint32_t).
static void glow_ellipse(Graphics& g, int cx, int cy, int rx, int ry, Color color, int alpha) {
    if (alpha <= 0 || rx <= 0 || ry <= 0) return;
    if (alpha > 255) alpha = 255;
    int x0 = cx - rx, y0 = cy - ry, x1 = cx + rx, y1 = cy + ry;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 > g.width)  x1 = g.width;
    if (y1 > g.height) y1 = g.height;
    if (x1 <= x0 || y1 <= y0) return;
    for (int py = y0; py < y1; py++) {
        int64_t dy = (int64_t)(py - cy) * 4096 / ry;
        for (int px = x0; px < x1; px++) {
            int64_t dx = (int64_t)(px - cx) * 4096 / rx;
            int64_t d2 = dx * dx + dy * dy;          // 0 centre .. ~2*4096^2 edge
            if (d2 >= (int64_t)4096 * 4096) continue; // outside the ellipse
            int64_t fall = 4096 - glass_isqrt((uint32_t)d2);   // 4096 centre -> 0 edge
            int a = (int)((alpha * fall * fall) >> 24);      // alpha * (fall/4096)^2
            if (a <= 0) continue;
            if (a > 255) a = 255;
            int bi = py * g.width + px;
            g.backbuffer[bi] = mix_colors(g.backbuffer[bi], color, a);
        }
    }
}

struct Win11Window {
    int x, y, w, h;
    char title[40];
    bool visible;
    bool active;
    AppType app;
    // App-specific state
    int scroll_offset;
    int selected_item;
    bool mem_optimized;
    uint32_t mem_before_kb;
    uint32_t mem_after_kb;
    int calc_display;       // calculator display value
    int calc_prev;          // previous operand
    int calc_op;            // 0=none,1=+,2=-,3=*,4=/
    bool calc_new_input;    // true = start new number
    char term_buf[8192];    // terminal output scrollback buffer
    int term_len;
    char term_input[128];
    int term_input_len;
    int term_scroll;        // terminal scrollback: lines scrolled up from bottom (0 = follow tail)
    char sel_file[64];      // selected file name in file explorer
    int sel_file_idx;       // selected file index (-1 = none)
    int file_scroll;        // file list scroll offset
    // Browser state
    char browser_url[256];  // URL input buffer
    int browser_url_len;    // URL input length
    char browser_page[6144];// page content buffer
    int browser_page_len;   // page content length
    int browser_scroll;     // scroll offset for page content
    int browser_status;     // 0=idle,1=connecting,2=loading,3=done,-1=error
    bool browser_url_focused; // URL bar is focused for input

    // AI Agent panel state
    bool agent_cloud;       // use cloud API pipeline for the next run

    // Undo buffers for text input fields (Ctrl+Z).  -1 == nothing to undo.
    char term_undo[128];
    int  term_undo_len = -1;
    char url_undo[256];
    int  url_undo_len  = -1;

    // Control Panel category view state
    int cp_category;        // -1 = category list, 0-7 = selected category
    // Task Manager search state
    char tm_search[64];     // search text
    int tm_search_len;      // search text length
    bool tm_search_focused; // search bar focused
    int tm_selected_proc;   // selected process index (-1 = none)
    // Window manager state
    bool minimized;         // hidden but kept in taskbar
    bool fullscreen;        // covers whole screen (floats over taskbar)
    bool floating;          // always-on-top
    int restore_x, restore_y, restore_w, restore_h; // pre-fullscreen rect
    int snap;               // 0=free-floating, 1=tiled/snap (纾佽创绐楀彛)
    int snap_rx, snap_ry, snap_rw, snap_rh; // pre-snap rect, for un-snapping
    // Portal desktop state
    int portal_tab;         // selected navigation tab (0=home,1=apps,2=system,3=tools)
    // Win32 application state
    int  w32_index;         // index into the win32 subsystem window table (-1 = none)
    char w32_file[48];      // source PE32 file name
    // Managed (C#) application state: which class inside shell.mex owns
    // this window.  All per-app state lives on the managed side.
    int  managed_app;       // NexOS.Forms app id (-1 = none)
    // Which application this window *is*, independent of whether it ended
    // up managed or native.  Lets the shell focus an already-open app
    // instead of stacking a second copy of it (Win11 taskbar behaviour).
    AppType launch_kind;
    // Managed content panning.  content_w/h is the measured extent of what the
    // app drew (client px, from the previous paint); scroll_x/y is the current
    // pan offset.  A scrollbar shows on each axis whose content overflows the
    // client area, and dragging it pans the content into view.
    int scroll_cw, scroll_ch;   // measured content extent (client px)
    int scroll_x, scroll_y;     // current pan offset
    // Last rect actually drawn (includes the shadow margin).  The compositor
    // uses it to erase a moved/closed window from the cached desktop snapshot.
    int last_rx, last_ry, last_rw, last_rh;
    bool last_valid;
    // Cached client bitmap of a managed window's content.  While the window is
    // animating (open/close/minimize/restore) the content is not re-rendered
    // through the (slow) C# OnPaint -- the cached bitmap is blitted at the new
    // position instead, exactly like DWM moving a redirection surface.
    uint32_t* cbmp;
    int  cbw, cbh;
    bool cvalid;
    // Pixel count of the last failed content-bitmap allocation (0 = none yet);
    // see content_buf() for why a failed size is remembered.
    int  cbmp_failed;

    // WSL2-style Linux Guest view (VNC framebuffer + FIT letterbox mapping).
    // lgv_fb points at the shared VncState::fb buffer owned by the vnc_client
    // plugin; the compositor scales it into the window client area every frame.
    struct {
        uint32_t* fb;     // remote RFB pixels (row-major, NexOS 0x00RRGGBB) or 0
        int w, h;         // remote framebuffer dimensions (0 until connected)
        int off_x, off_y; // letterbox offset inside the client area (black bars)
        int scale_w, scale_h; // drawn framebuffer size inside the client area
    } lgv;

    // Animation state (Phase 2 visual polish)
    int anim_state;   // 0=none,1=opening,2=closing,3=minimizing,4=restoring
    int anim_p;       // progress 0..1000 (per-mille)

    bool contains(int px, int py) {
        return px >= x && px < x + w && py >= y && py < y + h;
    }
    // Title-bar button geometry: which 0=close 1=fullscreen 2=minimize 3=float
    void title_btn_rect(int which, int& bx, int& by) const {
        bx = x + w - 28 - which * 24;
        by = y + 4;
    }
    bool title_contains(int px, int py) {
        return px >= x && px < x + w && py >= y && py < y + TITLE_BAR_H;
    }
    // Content area (below title bar)
    int content_y() { return y + TITLE_BAR_H; }
    int content_h() { return h - TITLE_BAR_H; }
    bool content_contains(int px, int py) {
        return px >= x && px < x + w && py >= content_y() && py < y + h;
    }
};

struct DesktopIcon {
    int x, y;
    char label[24];
    AppType app;
    Color icon_color;
    char icon_letter;
    bool selected;
};

struct StartMenuItem {
    char label[24];
    AppType app;
    Color color;
    char letter;
};

    // ---- Web Browser ----
    // =====================================================================
    //  NexOS native browser engine
    //  (a lightweight HTML/CSS renderer + tab/history/bookmark manager)
    // =====================================================================
    namespace browser {

    constexpr int MAX_TABS  = 8;
    constexpr int PAGE_CAP  = 16384;
    constexpr int MAX_LINKS = 640;
    constexpr int MAX_BM    = 12;

    struct Tab {
        char url[256];
        char title[64];
        char page[PAGE_CAP];
        int  page_len;
        int  scroll;
        int  status;     // 0 idle,1 connecting,2 loading,3 done,-1 err
        bool loading;
        char back[16][256];
        int  back_n;
        char fwd[16][256];
        int  fwd_n;
    };

    struct Rect {
        int x, y, w, h;
        char href[256];
        void set(int a, int b, int c, int d){ x=a; y=b; w=c; h=d; href[0]=0; }
        bool has(int mx, int my) const { return mx>=x && mx<x+w && my>=y && my<y+h; }
    };

    static Tab       g_tabs[MAX_TABS];
    static int       g_ntabs = 0;
    static int       g_active = 0;
    static Rect      g_links[MAX_LINKS];
    static int       g_nlinks = 0;
    static struct { char name[28]; char url[160]; } g_bm[MAX_BM];
    static int       g_nbm = 0;
    static char      g_search[160] = "https://www.bing.com/search?q=";
    static Rect      g_tab_rects[MAX_TABS];
    static Rect      g_tab_close[MAX_TABS];
    static Rect      g_newtab_rect;
    static Rect      g_nav_rects[5];
    static Rect      g_bm_rects[MAX_BM];
    static Rect      g_scroll_rect;
    static int       g_scroll_max = 0;
    static bool      g_inited = false;

    static const char* HOME_HTML =
        "<!DOCTYPE html><html><head><title>NexOS - Bing</title>"
        "<style>"
        "body { color: #1a1a1a; }"
        ".b1 { color: #0067C0; font-weight: bold; }"
        ".b2 { color: #008373; font-weight: bold; }"
        ".b3 { color: #C50F1F; font-weight: bold; }"
        ".b4 { color: #FFB900; font-weight: bold; }"
        ".b5 { color: #0067C0; font-weight: bold; }"
        ".searchbox { background: #E8F4FF; }"
        ".card { background: #f0f0f0; }"
        ".cardtitle { color: #0067C0; font-weight: bold; }"
        ".lnk { color: #0067C0; text-decoration: underline; }"
        ".muted { color: #666666; }"
        "</style></head><body>"
        "<h1><span class='b1'>B</span><span class='b2'>i</span><span class='b3'>n</span>"
        "<span class='b4'>g</span></h1>"
        "<div class='searchbox'>Search the web with NexOS Browser &mdash; type a keyword in the address bar above.</div>"
        "<h2 class='cardtitle'>Quick Links</h2>"
        "<div class='card'>"
        "<ul>"
        "<li><a class='lnk' href='http://10.0.2.15:8080/'>NexOS local Web server (NexOS AI)</a></li>"
        "<li><a class='lnk' href='https://www.bing.com/search?q=NexOS'>Bing Search</a></li>"
        "<li><a class='lnk' href='https://duckduckgo.com/html/'>DuckDuckGo Search</a></li>"
        "</ul>"
        "</div>"
        "<h2 class='cardtitle'>Tips</h2>"
        "<p class='muted'>Type a URL to visit it directly, or a keyword to search with the "
        "default engine <b>Bing</b>. Use the tab bar for multiple pages and the bookmark bar for favorites.</p>"
        "<hr>"
        "<p class='muted'><b>Note:</b> only plain HTTP is supported today; HTTPS/TLS is not yet "
        "implemented. Visit the kernel's built-in server at "
        "<a class='lnk' href='http://10.0.2.15:8080/'>http://10.0.2.15:8080/</a> to see a real page.</p>"
        "</body></html>";

    static bool eqi(const char* a, const char* b){
        while (*a && *b){ char ca=*a, cb=*b;
            if (ca>='A'&&ca<='Z') ca+=32; if (cb>='A'&&cb<='Z') cb+=32;
            if (ca!=cb) return false; a++; b++; }
        return *a==0 && *b==0;
    }
    static void cpy(char* d, const char* s, int n){ int i=0; while(s[i] && i<n-1){ d[i]=s[i]; i++; } d[i]=0; }
    static bool is_about(const char* u){ return u[0]=='a'&&u[1]=='b'&&u[2]=='o'&&u[3]=='u'&&u[4]=='t'&&u[5]==':'; }

    static void set_about(Tab& t){
        const char* h = eqi(t.url, "about:blank") ? "<html><body><h1>New Tab</h1></body></html>" : HOME_HTML;
        int l = (int)strlen_(h); if (l > PAGE_CAP-1) l = PAGE_CAP-1;
        memcpy_(t.page, h, l); t.page[l]=0; t.page_len=l;
        t.loading=false; t.status=3; cpy(t.title, eqi(t.url,"about:blank")?"New Tab":"NexOS - Bing", 64);
    }

    static void extract_title(Tab& t){
        if (t.title[0]) return;
        // derive a simple title from the host
        const char* u = t.url;
        if (is_about(u)) { cpy(t.title, "NexOS - New Tab", 64); return; }
        const char* s = u; while (*s && *s!='/') s++;
        int n = (int)(s - u); if (n>56) n=56;
        int i=0; t.title[i++]='M'; t.title[i++]='i'; t.title[i++]='n'; t.title[i++]='i'; t.title[i++]='O'; t.title[i++]='S'; t.title[i++]=' '; t.title[i++]='-'; t.title[i++]=' ';
        for (int k=0;k<n && i<63;k++) t.title[i++]=u[k];
        t.title[i]=0;
    }

    static void normalize(const char* raw, char out[256]){
        // trim leading spaces
        while (*raw==' ') raw++;
        const char* p = raw;
        bool has_scheme=false, has_dot=false, has_space=false;
        for (const char* q=raw; *q; q++){ if (*q==':'&&q[1]=='/'&&q[2]=='/') has_scheme=true; if (*q=='.') has_dot=true; if (*q==' ') has_space=true; }
        if (is_about(raw)) { cpy(out, raw, 256); return; }
        if (has_scheme) { cpy(out, raw, 256); return; }
        if (has_dot && !has_space) { out[0]='h';out[1]='t';out[2]='t';out[3]='p';out[4]=':';out[5]='/';out[6]='/'; cpy(out+7, raw, 249); return; }
        // search query
        int pos = 0;
        for (int k=0; g_search[k] && pos<150; k++) out[pos++]=g_search[k];
        for (const char* q=raw; *q && pos<250; q++){
            char c=*q;
            if ((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-'||c=='_'||c=='.'||c=='~') out[pos++]=c;
            else if (c==' ') out[pos++]='+';
            else { out[pos++]='%'; static const char* hx="0123456789ABCDEF"; out[pos++]=hx[(c>>4)&0xF]; out[pos++]=hx[c&0xF]; }
        }
        out[pos]=0;
    }

    static void reload(int ti);
    static void navigate(int ti, const char* raw){
        if (ti<0||ti>=g_ntabs) return;
        Tab& t = g_tabs[ti];
        char url[256]; normalize(raw, url);
        if (t.url[0] && t.back_n<16) cpy(t.back[t.back_n++], t.url, 256);
        t.fwd_n = 0;
        cpy(t.url, url, 256);
        t.title[0]=0; t.scroll=0;
        if (is_about(url)) { set_about(t); return; }
        t.page_len=0; t.status=1; t.loading=true;
        if (g_cb.browser_navigate) g_cb.browser_navigate(url);
    }
    static void reload(int ti){
        if (ti<0||ti>=g_ntabs) return;
        Tab& t = g_tabs[ti];
        if (!t.url[0]) return;
        t.scroll=0;
        if (is_about(t.url)) { set_about(t); return; }
        t.page_len=0; t.status=1; t.loading=true;
        if (g_cb.browser_navigate) g_cb.browser_navigate(t.url);
    }
    static void go_back(int ti){
        if (ti<0||ti>=g_ntabs) return; Tab& t=g_tabs[ti];
        if (t.back_n==0) return;
        if (t.fwd_n<16) cpy(t.fwd[t.fwd_n++], t.url, 256);
        cpy(t.url, t.back[--t.back_n], 256); t.back_n = t.back_n<0?0:t.back_n; reload(ti);
    }
    static void go_forward(int ti){
        if (ti<0||ti>=g_ntabs) return; Tab& t=g_tabs[ti];
        if (t.fwd_n==0) return;
        if (t.back_n<16) cpy(t.back[t.back_n++], t.url, 256);
        cpy(t.url, t.fwd[--t.fwd_n], 256); t.fwd_n = t.fwd_n<0?0:t.fwd_n; reload(ti);
    }
    static void stop(int ti){
        if (ti<0||ti>=g_ntabs) return; Tab& t=g_tabs[ti];
        t.loading=false; t.status=0; if (g_cb.browser_reset) g_cb.browser_reset();
    }
    static void home(int ti){ navigate(ti, "https://www.bing.com/"); }

    static void new_tab(const char* raw){
        if (g_ntabs >= MAX_TABS) g_ntabs = MAX_TABS-1;
        int ti = g_ntabs++;
        Tab& t = g_tabs[ti];
        t.url[0]=0; t.title[0]=0; t.page[0]=0; t.page_len=0; t.scroll=0; t.status=0; t.loading=false;
        t.back_n=0; t.fwd_n=0;
        g_active = ti;
        if (raw && raw[0]) navigate(ti, raw);
        else navigate(ti, "https://www.bing.com/");
    }
    static void close_tab(int ti){
        if (ti<0||ti>=g_ntabs) return;
        for (int i=ti; i<g_ntabs-1; i++) g_tabs[i] = g_tabs[i+1];
        g_ntabs--;
        if (g_ntabs==0) { new_tab("about:home"); return; }
        if (g_active >= g_ntabs) g_active = g_ntabs-1;
        if (g_active < 0) g_active = 0;
    }

    static void ensure_init(){
        if (g_inited) return;
        g_inited = true;
        // default bookmarks
        const char* defs[][2] = {
            {"New Tab", "about:home"},
            {"NexOS AI", "http://10.0.2.15:8080/"},
            {"Bing", "https://www.bing.com/search?q=NexOS"},
            {"DuckDuckGo", "https://duckduckgo.com/html/"},
        };
        for (int i=0;i<4 && g_nbm<MAX_BM;i++){ cpy(g_bm[g_nbm].name, defs[i][0], 28); cpy(g_bm[g_nbm].url, defs[i][1], 160); g_nbm++; }
        new_tab("about:home");
    }

    // ---- Minimal CSS engine (C-1): styling for the HTML renderer ----
    struct CssRule {
        char sel[28];
        uint32_t color, bg, border_color;
        bool bold, underline;
        bool has_color, has_bg, has_bold, has_underline;
        int border_w, pad_l, pad_r, pad_t, pad_b, radius;
        int align;   // 0 left, 1 center, 2 right
        int display; // 0 block, 1 inline, 2 inline-block
        int width;   // 0 = auto (fill parent)
        int ml, mr, mt, mb;
        bool ml_auto, mr_auto;
        bool bg_fill; // paint box background
    };
    static CssRule g_css[40];
    static int     g_ncss = 0;

    struct StyleState {
        uint32_t color, bg, border_color;
        bool bold, underline;
        bool has_color, has_bg, has_bold, has_underline;
        int border_w, pad_l, pad_r, pad_t, pad_b, radius;
        int align;
        int display;
        int width;
        int ml, mr, mt, mb;
        bool ml_auto, mr_auto;
        bool bg_fill;
    };
    static StyleState g_ss[24];
    static int        g_sp = 0;

    static uint32_t css_color(const char* s){
        if (!s||!*s) return 0x1A1A1A;
        if (s[0]=='#'){
            int v=0,k=1;
            while (s[k]){ char d=s[k]; if(d>='0'&&d<='9')v=v*16+d-'0'; else if(d>='a'&&d<='f')v=v*16+d-'a'+10; else if(d>='A'&&d<='F')v=v*16+d-'A'+10; k++; }
            return (uint32_t)(0x00FFFFFF & (unsigned)v);
        }
        if (eqi(s,"red")) return 0x00FF0000;
        if (eqi(s,"blue")) return 0x000000FF;
        if (eqi(s,"green")) return 0x0000FF00;
        if (eqi(s,"black")) return 0x00000000;
        if (eqi(s,"white")) return 0x00FFFFFF;
        if (eqi(s,"gray")||eqi(s,"grey")) return 0x00808080;
        if (eqi(s,"orange")) return 0x00FFA500;
        if (eqi(s,"yellow")) return 0x00FFFF00;
        if (eqi(s,"purple")) return 0x00800080;
        if (eqi(s,"teal")) return 0x00808000;
        if (eqi(s,"navy")) return 0x00800000;
        return 0x1A1A1A;
    }
    // Parse a length list like "8px", "4px 8px", "1 2 3 4" (strips "px") into 4 sides.
    static void css_set_padding(int* pl,int* pr,int* pt,int* pb,const char* v){
        int a[4]; int n=0; const char* p=v;
        while(*p && n<4){
            while(*p && (*p==' '||*p=='p'||*p=='x'||*p=='\t')) p++;
            if(!*p) break;
            int x=0; while(*p>='0'&&*p<='9'){ x=x*10+(*p-'0'); p++; }
            a[n++]=x; while(*p && *p!=' ') p++;
        }
        if(n==1){*pl=*pr=*pt=*pb=a[0];}
        else if(n==2){*pt=*pb=a[0];*pl=*pr=a[1];}
        else if(n==3){*pt=a[0];*pl=*pr=a[1];*pb=a[2];}
        else if(n>=4){*pt=a[0];*pr=a[1];*pb=a[2];*pl=a[3];}
    }
    // Parse margin shorthand / detect "auto". Sets s.ml/mr/mt/mb and auto flags.
    static void css_set_margin(StyleState& s, const char* v){
        int a[4]; int n=0; const char* p=v; bool auto_=false;
        while(*p && n<4){
            while(*p && (*p==' '||*p=='p'||*p=='x'||*p=='\t')) p++;
            if(!*p) break;
            if(*p=='a'){ auto_=true; while(*p && *p!=' ') p++; continue; }
            int x=0; while(*p>='0'&&*p<='9'){ x=x*10+(*p-'0'); p++; }
            a[n++]=x; while(*p && *p!=' ') p++;
        }
        if(auto_){ s.ml_auto=true; s.mr_auto=true; return; }
        if(n==1){ s.ml=s.mr=s.mt=s.mb=a[0]; }
        else if(n==2){ s.mt=s.mb=a[0]; s.ml=s.mr=a[1]; }
        else if(n>=3){ s.mt=a[0]; s.mr=a[1]; s.mb=a[2]; s.ml=(n>=4)?a[3]:a[1]; }
    }
    static int css_int(const char* v){
        int x=0; const char* p=v;
        while(*p && (*p<'0'||*p>'9')) p++;
        while(*p>='0'&&*p<='9'){ x=x*10+(*p-'0'); p++; }
        return x;
    }
    static bool css_class_has(const char* cls, const char* name){
        if (!cls||!*cls||!name[0]) return false;
        int nl = (int)strlen_(name);
        const char* p=cls;
        while(*p){
            while(*p==' ') p++;
            const char* s=p; while(*p && *p!=' ') p++;
            int n=(int)(p-s);
            if (n==nl){
                bool eq=true; for(int i=0;i<n;i++){ char a=s[i],b=name[i]; if(a>='A'&&a<='Z')a+=32; if(b>='A'&&b<='Z')b+=32; if(a!=b){eq=false;break;} }
                if(eq) return true;
            }
        }
        return false;
    }
    static bool css_match(const char* sel, const char* tag, const char* cls){
        if (!sel||!sel[0]) return false;
        if (sel[0]=='.') return css_class_has(cls, sel+1);
        if (sel[0]=='#') return false;
        return eqi(sel, tag);
    }
    static void parse_css(const char* css){
        g_ncss=0;
        const char* p=css;
        while(*p && g_ncss<40){
            while(*p && *p!='{') p++;
            if(!*p) break;
            char sel[28]; int sl=0;
            const char* s2=p-1;
            while(s2>css && *s2!='}' && *s2!='\n' && *s2!='\r') s2--;
            if(s2>=css) s2++;
            while(s2<p && sl<27 && *s2!='{'){ char c=*s2; if(c!=' '&&c!='\t'&&c!='\n'&&c!='\r') sel[sl++]=c; s2++; }
            sel[sl]=0;
            p++;
            const char* be=p; while(*p && *p!='}') p++;
            if(!*p) break;
            CssRule r; cpy(r.sel, sel, 28); r.color=0x1A1A1A; r.bg=0xFFFFFF; r.border_color=0x888888; r.bold=false; r.underline=false;
            r.has_color=r.has_bg=r.has_bold=r.has_underline=false;
            r.border_w=0; r.pad_l=r.pad_r=r.pad_t=r.pad_b=0; r.radius=0;
            r.align=0; r.display=0; r.width=0; r.ml=r.mr=r.mt=r.mb=0; r.ml_auto=r.mr_auto=false; r.bg_fill=false;
            const char* d=be;
            while(d<p){
                while(d<p && (*d==';'||*d==' '||*d=='\t'||*d=='\n'||*d=='\r')) d++;
                if(d>=p) break;
                const char* ps=d; while(d<p && *d!=':') d++;
                char prop[24]; int pl=0; for(const char* a=ps;a<d&&pl<23;a++) prop[pl++]=*a; prop[pl]=0;
                if(d>=p) break; d++;
                const char* vs=d; while(d<p && *d!=';') d++;
                char val[64]; int vl=0; for(const char* a=vs;a<d&&vl<63;a++){ char c=*a; if(c==' '||c=='\t'||c=='\n'||c=='\r') continue; val[vl++]=c; } val[vl]=0;
                if(eqi(prop,"color")){ r.color=css_color(val); r.has_color=true; }
                else if(eqi(prop,"background")||eqi(prop,"background-color")){ r.bg=css_color(val); r.has_bg=true; r.bg_fill=true; }
                else if(eqi(prop,"font-weight")){ r.bold=eqi(val,"bold"); r.has_bold=true; }
                else if(eqi(prop,"text-decoration")){ r.underline=eqi(val,"underline"); r.has_underline=true; }
                else if(eqi(prop,"text-align")){ if(eqi(val,"center")) r.align=1; else if(eqi(val,"right")) r.align=2; else r.align=0; }
                else if(eqi(prop,"display")){ if(eqi(val,"inline-block")) r.display=2; else if(eqi(val,"inline")) r.display=1; else r.display=0; }
                else if(eqi(prop,"width")){ r.width=css_int(val); }
                else if(eqi(prop,"border-radius")){ r.radius=css_int(val); }
                else if(eqi(prop,"border")){
                    r.border_w=css_int(val);
                    const char* q=val; while(*q && (*q<'0'||*q>'9')) q++;
                    while(*q>='0'&&*q<='9') q++;
                    while(*q==' ') q++;
                    if(*q && *q!='s' && *q!='S'){ r.border_color=css_color(q); }
                }
                else if(eqi(prop,"border-width")){ r.border_w=css_int(val); }
                else if(eqi(prop,"border-color")){ r.border_color=css_color(val); }
                else if(eqi(prop,"padding")){ css_set_padding(&r.pad_l,&r.pad_r,&r.pad_t,&r.pad_b,val); }
                else if(eqi(prop,"padding-left")){ r.pad_l=css_int(val); }
                else if(eqi(prop,"padding-right")){ r.pad_r=css_int(val); }
                else if(eqi(prop,"padding-top")){ r.pad_t=css_int(val); }
                else if(eqi(prop,"padding-bottom")){ r.pad_b=css_int(val); }
                else if(eqi(prop,"margin")){
                    int a[4]; int n=0; const char* q=val; bool au=false;
                    while(*q && n<4){
                        while(*q && (*q==' '||*q=='p'||*q=='x'||*q=='\t')) q++;
                        if(!*q) break;
                        if(*q=='a'){ au=true; while(*q && *q!=' ') q++; continue; }
                        int x=0; while(*q>='0'&&*q<='9'){ x=x*10+(*q-'0'); q++; } a[n++]=x; while(*q && *q!=' ') q++;
                    }
                    if(au){ r.ml_auto=true; r.mr_auto=true; }
                    else if(n==1){ r.ml=r.mr=r.mt=r.mb=a[0]; }
                    else if(n==2){ r.mt=r.mb=a[0]; r.ml=r.mr=a[1]; }
                    else if(n>=3){ r.mt=a[0]; r.mr=a[1]; r.mb=a[2]; r.ml=(n>=4)?a[3]:a[1]; }
                }
                else if(eqi(prop,"margin-left")){ if(eqi(val,"auto")) r.ml_auto=true; else r.ml=css_int(val); }
                else if(eqi(prop,"margin-right")){ if(eqi(val,"auto")) r.mr_auto=true; else r.mr=css_int(val); }
                else if(eqi(prop,"margin-top")){ r.mt=css_int(val); }
                else if(eqi(prop,"margin-bottom")){ r.mb=css_int(val); }
            }
            g_css[g_ncss++]=r;
            p++;
        }
    }
    static void css_apply(const char* tag, const char* cls){
        StyleState& s = g_ss[g_sp];
        for (int i=0;i<g_ncss;i++){
            if (css_match(g_css[i].sel, tag, cls)){
                if (g_css[i].has_color){ s.color=g_css[i].color; s.has_color=true; }
                if (g_css[i].has_bg){ s.bg=g_css[i].bg; s.has_bg=true; s.bg_fill=true; }
                if (g_css[i].has_bold){ s.bold=g_css[i].bold; s.has_bold=true; }
                if (g_css[i].has_underline){ s.underline=g_css[i].underline; s.has_underline=true; }
                s.border_color=g_css[i].border_color; s.border_w=g_css[i].border_w;
                s.pad_l=g_css[i].pad_l; s.pad_r=g_css[i].pad_r; s.pad_t=g_css[i].pad_t; s.pad_b=g_css[i].pad_b;
                s.radius=g_css[i].radius; s.align=g_css[i].align; s.display=g_css[i].display; s.width=g_css[i].width;
                s.ml=g_css[i].ml; s.mr=g_css[i].mr; s.mt=g_css[i].mt; s.mb=g_css[i].mb;
                s.ml_auto=g_css[i].ml_auto; s.mr_auto=g_css[i].mr_auto;
            }
        }
    }
    static void css_apply_inline(const char* style){
        if (!style||!*style) return;
        StyleState& s = g_ss[g_sp];
        const char* d=style;
        while(*d){
            while(*d && (*d==';'||*d==' '||*d=='\t')) d++;
            if(!*d) break;
            const char* ps=d; while(*d && *d!=':') d++;
            char prop[24]; int pl=0; for(const char* a=ps;a<d&&pl<23;a++) prop[pl++]=*a; prop[pl]=0;
            if(*d!=':') break; d++;
            const char* vs=d; while(*d && *d!=';') d++;
            char val[64]; int vl=0; for(const char* a=vs;a<d&&vl<63;a++){ char c=*a; if(c==' '||c=='\t') continue; val[vl++]=c; } val[vl]=0;
            if(eqi(prop,"color")){ s.color=css_color(val); s.has_color=true; }
            else if(eqi(prop,"background")||eqi(prop,"background-color")){ s.bg=css_color(val); s.has_bg=true; s.bg_fill=true; }
            else if(eqi(prop,"font-weight")){ s.bold=eqi(val,"bold"); s.has_bold=true; }
            else if(eqi(prop,"text-decoration")){ s.underline=eqi(val,"underline"); s.has_underline=true; }
            else if(eqi(prop,"text-align")){ if(eqi(val,"center")) s.align=1; else if(eqi(val,"right")) s.align=2; else s.align=0; }
            else if(eqi(prop,"display")){ if(eqi(val,"inline-block")) s.display=2; else if(eqi(val,"inline")) s.display=1; else s.display=0; }
            else if(eqi(prop,"width")){ s.width=css_int(val); }
            else if(eqi(prop,"border-radius")){ s.radius=css_int(val); }
            else if(eqi(prop,"border")){ s.border_w=css_int(val); const char* q=val; while(*q && (*q<'0'||*q>'9')) q++; while(*q>='0'&&*q<='9') q++; while(*q==' ') q++; if(*q && *q!='s' && *q!='S') s.border_color=css_color(q); }
            else if(eqi(prop,"border-width")){ s.border_w=css_int(val); }
            else if(eqi(prop,"border-color")){ s.border_color=css_color(val); }
            else if(eqi(prop,"padding")){ css_set_padding(&s.pad_l,&s.pad_r,&s.pad_t,&s.pad_b,val); }
            else if(eqi(prop,"padding-left")){ s.pad_l=css_int(val); }
            else if(eqi(prop,"padding-right")){ s.pad_r=css_int(val); }
            else if(eqi(prop,"padding-top")){ s.pad_t=css_int(val); }
            else if(eqi(prop,"padding-bottom")){ s.pad_b=css_int(val); }
            else if(eqi(prop,"margin")){ css_set_margin(s, val); }
            else if(eqi(prop,"margin-left")){ if(eqi(val,"auto")) s.ml_auto=true; else s.ml=css_int(val); }
            else if(eqi(prop,"margin-right")){ if(eqi(val,"auto")) s.mr_auto=true; else s.mr=css_int(val); }
            else if(eqi(prop,"margin-top")){ s.mt=css_int(val); }
            else if(eqi(prop,"margin-bottom")){ s.mb=css_int(val); }
        }
    }
    static bool is_block(const char* t){
        if (t[0]=='h'&&t[1]>='1'&&t[1]<='6') return true;
        return eqi(t,"p")||eqi(t,"div")||eqi(t,"section")||eqi(t,"article")||eqi(t,"header")||eqi(t,"footer")||eqi(t,"aside")||eqi(t,"nav")||eqi(t,"main")||eqi(t,"blockquote")||eqi(t,"ul")||eqi(t,"ol")||eqi(t,"li")||eqi(t,"pre")||eqi(t,"table")||eqi(t,"tr")||eqi(t,"td")||eqi(t,"th");
    }

    // ---- HTML layout / render ----
    static void emit_text(Graphics& gfx, const char* s, int n, int& x, int& y,
                          int lx, int rx, int indent, bool bold, bool link,
                          const char* href, uint32_t color, int heading){
        char dec[640]; int dl=0;
        // FIX(P2-2): reserve room for the largest 41-byte entity expansion and NUL.
        for (int i=0;i<n && dl<580;i++){
            char c=s[i];
            if (c=='&'){
                int j=i+1; char e[40]; int el=0;
                while (j<n && s[j]!=';' && el<39 && s[j]!=' ' && s[j]!='<') e[el++]=s[j++];
                if (j<n && s[j]==';'){ e[el]=0; i=j; } else { e[el]=0; i=j-1; }
                if (eqi(e,"amp")) dec[dl++]='&';
                else if (eqi(e,"lt")) dec[dl++]='<';
                else if (eqi(e,"gt")) dec[dl++]='>';
                else if (eqi(e,"quot")) dec[dl++]='"';
                else if (eqi(e,"nbsp")) dec[dl++]=' ';
                else if (eqi(e,"mdash")) { dec[dl++]='-'; dec[dl++]='-'; }
                else if (eqi(e,"ndash")) dec[dl++]='-';
                else if (eqi(e,"hellip")) { dec[dl++]='.'; dec[dl++]='.'; dec[dl++]='.'; }
                else if (eqi(e,"copy")) { dec[dl++]='('; dec[dl++]='c'; dec[dl++]=')'; }
                else if (eqi(e,"reg")) { dec[dl++]='('; dec[dl++]='R'; dec[dl++]=')'; }
                else if (eqi(e,"trade")) { dec[dl++]='('; dec[dl++]='T'; dec[dl++]='M'; dec[dl++]=')'; }
                else if (eqi(e,"apos")) dec[dl++]='\'';
                // FIX(P2-3): accumulate numeric entities modulo one byte to avoid signed overflow.
                else if (e[0]=='#'){ int v=0; if(e[1]=='x'||e[1]=='X'){ for(int k=2;k<el;k++){char d=e[k]; if(d>='0'&&d<='9')v=(v*16+d-'0')&0xFF; else if(d>='a'&&d<='f')v=(v*16+d-'a'+10)&0xFF; else if(d>='A'&&d<='F')v=(v*16+d-'A'+10)&0xFF;} } else { for(int k=1;k<el;k++){ if(e[k]>='0'&&e[k]<='9') v=(v*10+e[k]-'0')&0xFF; } } dec[dl++]=(char)v; }
                else { dec[dl++]='&'; for(int k=0;k<el;k++) dec[dl++]=e[k]; dec[dl++]=';'; }
            } else if (c=='\n'||c=='\r'||c=='\t'){ dec[dl++]=' '; }
            else dec[dl++]=(c==0)?' ':c;
        }
        dec[dl]=0;
        int lh = heading ? (24 - heading*2) : 16;
        if (heading==0 && (bold || g_ss[g_sp].bold)) lh = 16;
        const StyleState& st = g_ss[g_sp];
        uint32_t base = st.has_color ? st.color : color;
        uint32_t col = link ? 0x0000C0 : ((st.bold||bold) ? 0x000000 : base);
        char* tok = dec;
        while (*tok){
            while (*tok==' ') tok++;
            if (!*tok) break;
            char* start = tok;
            while (*tok && *tok!=' ') tok++;
            char saved = *tok; *tok=0;
            int tw = (int)strlen_(start) * g_font_w;
            if (x + tw > rx && x > lx + indent + 4){ y += lh; x = lx + indent; }
            gfx.draw_text(x, y, start, col, COLOR_WHITE);
            if (link || st.underline){
                gfx.draw_line(x, y + lh - 2, x + tw - 1, y + lh - 2, col);
                if (link && g_nlinks < MAX_LINKS){
                    Rect& L = g_links[g_nlinks++];
                    L.set(x, y, tw, lh); cpy(L.href, href, 256);
                }
            }
            x += tw;
            *tok = saved;
            if (saved==' ') { x += g_font_w; tok++; }
        }
    }

    static void render(Graphics& gfx, int cx0, int cy0, int cw, int ch){
        g_nlinks = 0;
        if (g_ntabs==0) return;
        Tab& t = g_tabs[g_active];
        const char* html = t.page;
        int lx = cx0 + 8, rx = cx0 + cw - 12;
        int x = lx, y = cy0 - t.scroll;
        bool bold=false, in_link=false, pre=false, in_title=false, skip=false;
        char linkhref[256]; linkhref[0]=0;
        int indent=0; uint32_t color=0x1A1A1A; int heading=0;
        uint32_t hcolors[7] = {0, 0x0067C0, 0x0078D7, 0x0080C0, 0x1A1A1A, 0x1A1A1A, 0x1A1A1A};

        // ---- style stack init ----
        g_sp = 0;
        g_ss[0].color = 0x1A1A1A; g_ss[0].bg = 0xFFFFFF;
        g_ss[0].bold = false; g_ss[0].underline = false;
        g_ss[0].has_color = false; g_ss[0].has_bg = false;
        g_ss[0].has_bold = false; g_ss[0].has_underline = false;
        bool in_style = false; static char stylebuf[2048]; int stylelen = 0;
        int bg_stack[12]; int bg_sp = 0;

        const char* p = html;
        while (*p){
            if (*p == '<'){
                const char* te = p+1;
                while (*te && *te != '>') te++;
                if (*te != '>'){ // literal '<'
                    if (x+g_font_w>rx && x>lx+indent+4){ y+=16; x=lx+indent; }
                    gfx.draw_text(x, y, "<", color, COLOR_WHITE); x+=g_font_w; p++; continue;
                }
                // tag name (lowercased, no attrs)
                char tag[32]; int tl=0;
                const char* q=p+1;
                bool closing = false;
                if (q<te && *q=='/') { closing=true; q++; }
                while (q<te && tl<31 && *q && *q!=' ' && *q!='\t' && *q!='/' && *q!='>') tag[tl++]=*q++;
                tag[tl]=0;
                // closing?
                char* ct = tag;
                // attributes
                char a_href[256]={0}, a_color[32]={0}, a_alt[128]={0}, a_class[64]={0}, a_style[256]={0}, a_id[64]={0};
                const char* r = p+1;
                while (r < te){
                    while (r<te && (*r==' '||*r=='\t'||*r=='\n'||*r=='\r'||*r=='/')) r++;
                    if (r>=te) break;
                    const char* ns=r; while(r<te && *r!='=' && *r!=' ' && *r!='\t' && *r!='>') r++;
                    char nm[24]; int nl=0; for(const char* a=ns;a<r&&nl<23;a++) nm[nl++]=*a; nm[nl]=0;
                    while(r<te && *r==' ') r++;
                    if (r<te && *r=='='){ r++; while(r<te && *r==' ') r++;
                        char val[256]; int vl=0; char qc=0;
                        if (r<te && (*r=='"'||*r=='\'')){ qc=*r++; while(r<te && *r!=qc && vl<255) val[vl++]=*r++; if(r<te)r++; }
                        else { while(r<te && *r!=' ' && *r!='\t' && *r!='>' && vl<255) val[vl++]=*r++; }
                        val[vl]=0;
                        if (eqi(nm,"href")) cpy(a_href,val,256);
                        else if (eqi(nm,"color")) cpy(a_color,val,32);
                        else if (eqi(nm,"alt")) cpy(a_alt,val,128);
                        else if (eqi(nm,"class")) cpy(a_class,val,64);
                        else if (eqi(nm,"style")) cpy(a_style,val,256);
                        else if (eqi(nm,"id")) cpy(a_id,val,64);
                    }
                }
                bool void_el = eqi(ct,"br")||eqi(ct,"hr")||eqi(ct,"img")||eqi(ct,"meta")||eqi(ct,"link")||eqi(ct,"input");
                bool no_push = eqi(ct,"style")||eqi(ct,"script")||eqi(ct,"head")||eqi(ct,"!doctype");
                if (!closing){
                    if (eqi(ct,"style")){ in_style=true; stylelen=0; }
                    else if (eqi(ct,"script")||eqi(ct,"head")){ skip=true; }
                    else if (eqi(ct,"title")){ in_title=true; t.title[0]=0; }
                    else if (is_block(ct) && !void_el && g_ss[g_sp].has_bg && bg_sp<12) bg_stack[bg_sp++]=y;
                    if (!void_el && !no_push && g_sp<23){ g_sp++; g_ss[g_sp] = g_ss[g_sp-1]; css_apply(ct, a_class); css_apply_inline(a_style); }
                    if (eqi(ct,"br")) { y+=16; x=lx+indent; }
                    else if (eqi(ct,"p")||eqi(ct,"div")||eqi(ct,"section")||eqi(ct,"article")||eqi(ct,"blockquote")) { y+=16; x=lx+indent; }
                    else if (ct[0]=='h' && ct[1]>='1'&&ct[1]<='6') { heading = ct[1]-'0'; if(!g_ss[g_sp].has_color) color = hcolors[heading]; y+=16; x=lx+indent; }
                    else if (eqi(ct,"ul")) { indent+=16; y+=8; }
                    else if (eqi(ct,"ol")) { indent+=16; y+=8; }
                    else if (eqi(ct,"li")) { gfx.draw_text(lx+indent, y, "-", 0x666666, COLOR_WHITE); x=lx+indent+16; }
                    else if (eqi(ct,"a")) { in_link=true; cpy(linkhref,a_href,256); }
                    else if (eqi(ct,"b")||eqi(ct,"strong")) { bold=true; }
                    else if (eqi(ct,"hr")) { gfx.draw_line(lx, y+8, rx, y+8, 0x0067C0); y+=16; x=lx+indent; }
                    else if (eqi(ct,"img")) { int bw=80,bh=58; gfx.fill_rect(lx+indent, y, bw, bh, 0xE8E8E8); gfx.draw_rect(lx+indent, y, bw, bh, 0xBBBBBB); gfx.draw_text(lx+indent+4, y+4, a_alt[0]?a_alt:"[image]", 0x666666, 0xE8E8E8); gfx.draw_line(lx+indent+4, y+bh-6, lx+indent+bw-4, y+bh-6, 0x0067C0); y+=bh+8; x=lx+indent; }
                    else if (eqi(ct,"pre")) { pre=true; }
                    else if (eqi(ct,"font")) { if (a_color[0]=='#'){ int v=0; for(int k=1;a_color[k];k++){char d=a_color[k]; if(d>='0'&&d<='9')v=v*16+d-'0'; else if(d>='a'&&d<='f')v=v*16+d-'a'+10; else if(d>='A'&&d<='F')v=v*16+d-'A'+10;} color=0x00FFFFFF & v; } }
                } else {
                    if (!void_el && !no_push && g_sp>0){
                        if (is_block(ct) && bg_sp>0){ int sy=bg_stack[--bg_sp]; int hh=y-sy; if(hh>0) gfx.fill_rect(lx, sy, rx-lx, hh, g_ss[g_sp].bg); }
                        g_sp--;
                    }
                    if (eqi(ct,"b")||eqi(ct,"strong")) bold=false;
                    else if (eqi(ct,"a")) { in_link=false; linkhref[0]=0; }
                    else if (eqi(ct,"pre")) pre=false;
                    else if (ct[0]=='h' && ct[1]>='1'&&ct[1]<='6') { heading=0; if(!g_ss[g_sp].has_color) color=0x1A1A1A; }
                    else if (eqi(ct,"font")) color=0x1A1A1A;
                    else if (eqi(ct,"title")) in_title=false;
                    else if (eqi(ct,"style")){ in_style=false; stylebuf[stylelen]=0; parse_css(stylebuf); }
                    else if (eqi(ct,"script")||eqi(ct,"head")) { skip=false; }
                    else if (eqi(ct,"p")||eqi(ct,"div")||eqi(ct,"section")||eqi(ct,"article")||eqi(ct,"blockquote")||eqi(ct,"ul")||eqi(ct,"ol")||eqi(ct,"li")) { y+=16; x=lx+indent; }
                }
                p = (*te) ? te+1 : te;
                continue;
            }
            if (in_style){ while (*p && *p!='<'){ if(stylelen<2047) stylebuf[stylelen++]=*p; p++; } continue; }
            if (skip){ while (*p && *p!='<') p++; continue; }
            const char* run = p;
            while (*p && *p!='<') p++;
            int runlen = (int)(p - run);
            if (runlen>0){
                if (in_title){
                    int tl=(int)strlen_(t.title);
                    for (int k=0;k<runlen && tl<63;k++){ char c=run[k]; if(c=='\n'||c=='\r') continue; t.title[tl++]=c; }
                    t.title[tl]=0;
                } else {
                    emit_text(gfx, run, runlen, x, y, lx, rx, indent, bold, in_link, linkhref, color, heading);
                }
            }
        }
    }

    static void poll(){
        if (g_ntabs==0) return;
        Tab& t = g_tabs[g_active];
        if (!t.loading) return;
        int st = g_cb.browser_status ? g_cb.browser_status() : 0;
        if (st==3){
            int n = g_cb.browser_get_page ? g_cb.browser_get_page(t.page, PAGE_CAP-1) : 0;
            if (n<0) n=0; t.page[n]=0; t.page_len=n; t.loading=false; t.status=3; extract_title(t);
        } else if (st==-1){
            const char* e="Error: could not load the page.\nThe host may be unreachable, or HTTPS/TLS is not yet implemented in NexOS.\nTry an HTTP URL such as http://10.0.2.15:8080/";
            int l=(int)strlen_(e); memcpy_(t.page, e, l); t.page[l]=0; t.page_len=l; t.loading=false; t.status=-1;
        } else t.status = st;
    }

    static bool hit_link(int mx, int my, char href[256]){
        for (int i=0;i<g_nlinks;i++){
            if (g_links[i].has(mx,my)){ cpy(href, g_links[i].href, 256); return true; }
        }
        return false;
    }

    // ---- draw full browser chrome + content ----
    static void draw(Graphics& gfx, int id, Win11Window& win, int x, int y, int w, int h, int mx, int my){
        ensure_init();
        poll();
        Tab& t = g_tabs[g_active];

        // Tab bar
        int tabbar_h = 28;
        gfx.fill_rect(x, y, w, tabbar_h, 0xE0E0E0);
        gfx.draw_line(x, y+tabbar_h-1, x+w, y+tabbar_h-1, 0xC0C0C0);
        int tx = x+4;
        for (int i=0;i<g_ntabs;i++){
            int tw=150; bool act=(i==g_active);
            Color tbg = act ? COLOR_WHITE : 0xDCDCDC;
            gfx.fill_rounded_rect(tx, y+3, tw, tabbar_h-5, 4, tbg);
            if (act) gfx.draw_line(tx, y+tabbar_h-2, tx+tw, y+tabbar_h-2, COLOR_WHITE);
            const char* lbl = g_tabs[i].title[0]?g_tabs[i].title:(g_tabs[i].url[0]?g_tabs[i].url:"New Tab");
            char sh[40]; sh[0]=0; int sl=0; for(int k=0;lbl[k]&&sl<26;k++) sh[sl++]=lbl[k]; sh[sl]=0;
            gfx.draw_text(tx+6, y+8, sh, act?0x000000:0x333333, tbg);
            gfx.draw_text(tx+tw-14, y+7, "x", 0x666666, tbg);
            g_tab_rects[i].set(tx, y+3, tw, tabbar_h-5);
            g_tab_close[i].set(tx+tw-16, y+3, 14, tabbar_h-5);
            tx += tw+4;
        }
        gfx.fill_rounded_rect(tx+2, y+4, 22, tabbar_h-7, 4, 0xDCDCDC);
        gfx.draw_text(tx+8, y+7, "+", 0x1A1A1A, 0xDCDCDC);
        g_newtab_rect.set(tx+2, y+4, 22, tabbar_h-7);
        y += tabbar_h; h -= tabbar_h;

        // Nav bar
        int nav_h = 34;
        gfx.fill_rect(x, y, w, nav_h, 0xF2F2F2);
        const char* labels[5] = {"<",">","R","X","H"};
        int bx=x+4, bw=32;
        for (int i=0;i<5;i++){
            bool hover = g_nav_rects[i].has(mx, my);
            Color bbg = hover ? 0xE0E0E0 : COLOR_WHITE;
            gfx.fill_rounded_rect(bx, y+4, bw, nav_h-10, 5, bbg);
            gfx.draw_rounded_rect(bx, y+4, bw, nav_h-10, 5, 0xCCCCCC);
            gfx.draw_text(bx+11, y+10, labels[i], 0x1A1A1A, bbg);
            g_nav_rects[i].set(bx, y+4, bw, nav_h-10);
            bx+=bw+5;
        }
        int url_x = bx+4, url_w = x+w - url_x - 12;
        if (url_w < 40) url_w = 40;
        Color url_bg = win.browser_url_focused ? COLOR_WHITE : 0xFFFFFF;
        gfx.fill_rounded_rect(url_x, y+4, url_w, nav_h-10, 6, url_bg);
        gfx.draw_rounded_rect(url_x, y+4, url_w, nav_h-10, 6, win.browser_url_focused ? 0x0067C0 : 0xCCCCCC);
        const char* shown = t.url[0] ? t.url : "about:home";
        if (win.browser_url_focused && win.browser_url_len > 0) shown = win.browser_url;
        char sh2[140]; sh2[0]=0; int s2=0; for(int k=0;shown[k]&&s2<130;k++) sh2[s2++]=shown[k]; sh2[s2]=0;
        gfx.draw_text(url_x+8, y+10, sh2, 0x1A1A1A, url_bg);
        if (win.browser_url_focused){ int cx=url_x+8+(int)strlen_(sh2)*g_font_w; if(cx<url_x+url_w-4) gfx.fill_rect(cx, y+9, 2, 16, 0x1A1A1A); }
        y += nav_h; h -= nav_h;

        // Bookmarks bar
        int bm_h = 26;
        gfx.fill_rect(x, y, w, bm_h, 0xF8F8F8);
        gfx.draw_line(x, y+bm_h-1, x+w, y+bm_h-1, 0xE0E0E0);
        int bmx = x+6;
        for (int i=0;i<g_nbm;i++){
            const char* nm = g_bm[i].name;
            int nw = (int)strlen_(nm)*g_font_w + 14; if (nw<44) nw=44;
            bool bmh = g_bm_rects[i].has(mx, my);
            Color bmbg = bmh ? 0xE8E8E8 : 0xF8F8F8;
            gfx.fill_rounded_rect(bmx, y+3, nw, bm_h-7, 4, bmbg);
            gfx.draw_text(bmx+7, y+7, nm, 0x124FB0, bmbg);
            g_bm_rects[i].set(bmx, y+3, nw, bm_h-7);
            bmx += nw+4;
        }
        y += bm_h; h -= bm_h;

        // Content
        int status_h = 18;
        int content_x = x+2, content_y = y+2, content_w = w-16, content_h = h-4-status_h;
        if (content_w < 20) content_w = 20; if (content_h < 20) content_h = 20;
        gfx.fill_rect(content_x, content_y, content_w, content_h, COLOR_WHITE);
        gfx.draw_rect(content_x, content_y, content_w, content_h, 0xCCCCCC);
        render(gfx, content_x+6, content_y+4, content_w-12, content_h-8);

        // Scrollbar
        int sbx = content_x + content_w - 2;
        gfx.fill_rect(sbx, content_y, 8, content_h, 0xE8E8E8);
        int est = (t.page_len/70 + 16)*16; int maxs = est - (content_h-8); if (maxs<0) maxs=0;
        int th = (content_h-8 < est && est>0) ? ((content_h-8)*(content_h-8)/est) : (content_h-8);
        if (th<16) th=16;
        int toff = maxs>0 ? (t.scroll * ((content_h-8)-th) / maxs) : 0;
        gfx.fill_rect(sbx, content_y+toff, 8, th, 0xAAAAAA);
        g_scroll_rect.set(sbx, content_y, 8, content_h);
        g_scroll_max = maxs;

        // Status bar
        int status_y = content_y + content_h;
        gfx.fill_rect(content_x, status_y, content_w, status_h, 0xF8F8F8);
        gfx.draw_line(content_x, status_y, content_x+content_w, status_y, 0xE0E0E0);
        const char* stt;
        switch (t.status){ case 1: stt="Connecting..."; break; case 2: stt="Loading..."; break; case 3: stt="Done"; break; case -1: stt="Error"; break; default: stt="Ready"; }
        gfx.draw_text(content_x+6, status_y+3, stt, 0x666666, 0xF8F8F8);
    }

    } // namespace browser

// Retro "pixel / CRT monitor" post-process knobs, pushed down from the managed
// shell (Theme -> Host.SetPixel).  DEFINED in mforms.cpp inside an extern "C"
// block, so the declaration must carry C linkage too -- and it must sit at file
// scope: a member declaration may not specify a storage class.
// (declared at file scope, above the anonymous namespace)

// Drag ghost shown by the host while a file is dragged.
extern "C" void gui_drag_ghost(int on, const char* name) {
    g_ghost_on = on ? 1 : 0;
    if (on && name) {
        int i = 0;
        while (name[i] && i < 63) { g_ghost_name[i] = name[i]; i++; }
        g_ghost_name[i] = 0;
    } else {
        g_ghost_name[0] = 0;
    }
}

// (declared at file scope, above the anonymous namespace)
// (declared at file scope, above the anonymous namespace)

// ---- BUG-3: high-DPI font scaling + AA-preserving retro mode -----------
// The GUI is a fixed 16 px vector font, so on a high-resolution framebuffer
// every glyph is drawn at its native 16 px cell no matter how many device
// pixels that covers: the result is the reported "pre-rendered font looks
// blurry / not scaled for the display".  g_dpr is the device-pixel ratio the
// shell asks for (1 = 1 GUI px per device px, 2 = supersample 2x).  It is
// pushed from the managed side through Host.SetDpi() exactly like the pixel
// knobs above, and 0 means "not set" -> fall back to 1.
// (g_dpr declared above)

// 1 = keep full 8-bit anti-aliasing on text while the retro post-process is
// active.  The RGB565 + Bayer-dither pass quantises every coverage ramp on
// the screen, and a gamma-correct AA glyph edge is exactly such a ramp --
// quantising it is what made the "pre-rendered" font look muddy.  With this
// flag on, the post-process leaves text pixels alone and only retro-ifies
// the surrounding chrome (see pixelate_rect).
// (declared at file scope, above the anonymous namespace)

// BUG-3: setter for the AA-preserving flag above (Host.SetTextAa).  Lives next
// to the knobs so the retro post-process and the text-quality switch are in
// one place.
extern "C" void gui_set_text_aa(int on) { g_text_aa = on ? 1 : 0; }

// ---- BUG-#12: per-pixel "already post-processed since it was last drawn" --
// The retro post-process (pixelate_rect) is a DESTRUCTIVE in-place transform on
// the backbuffer and it is NOT idempotent:
//   * CRT scanline dim  r = (r * 21) >> 5  loses ~34% per run;
//   * the RGB565 quantiser + Bayer offset can also step a value up by 8 when the
//     source sits at the top of a bucket.
// A dirty rect is only an APPROXIMATION of "what was actually redrawn this
// frame": dirty_add() merges rects into their union box, the >=70% coverage
// branch re-runs a whole-screen pass, and the managed overlay claims a
// FULL-SCREEN dirty rect while a C# animation runs.  So retained (unchanged)
// pixels were post-processed over and over -- with scanlines enabled the whole
// desktop crept darker every frame.
//
// Fix: remember, IN the pixel, that it has been processed.  Every drawing
// primitive writes alpha 0x00 (fill_rect / blend_rect / blend_pixel / blit_rect)
// or 0xFF (the managed shell's ARGB constants), never 0x01, so the otherwise
// unused top byte is a free per-pixel flag that any redraw clears by itself:
//   * pixelate_rect() skips a pixel whose flag is already set;
//   * it sets the flag when it writes the transformed value back.
// Result: every pixel is post-processed exactly once per redraw, no matter how
// badly the damage rects over-approximate -- which is precisely the invariant
// the partial-pass design always assumed.  The flag only reaches the LFB's X
// byte (ignored by the DAC) on the verbatim BGRX32 copy path.
static const uint32_t PIX_DONE = 0x01000000u;

// Ordered (Bayer 4x4) dither matrix used by pixelate_framebuffer().  Kept at
// file scope so it is a real definition (an in-class static array initialiser
// is only a declaration and would not link).
static const uint8_t BAYER4[16] = {
     0,  8,  2, 10,
    12,  4, 14,  6,
     3, 11,  1,  9,
    15,  7, 13,  5
};

// Precomputed easing tables (file-scope, like the BAYER4 matrix / g_pixel_*).
static int  g_ease_out[1001]   = {0};
static int  g_ease_inout[1001] = {0};
static bool g_ease_inited      = false;

struct Win11Desktop {
    Graphics gfx;
    MouseCursor cursor;
    Win11Window windows[MAX_WINDOWS];
    int window_count;
    int active_window;
    int drag_window;
    int drag_off_x, drag_off_y;
    // Managed-window scrollbar drag (axis: 1 = vertical, 2 = horizontal).
    int scroll_drag_win;
    int scroll_drag_axis;
    // BUG-#1: grab offset inside the scrollbar thumb (thumb_edge - pointer).
    // The drag mapping is world = (pointer - track_origin - grab_offset) *
    // range / travel, so the thumb tracks the pointer 1:1 from the moment it
    // is grabbed instead of snapping its centre under the cursor.
    int scroll_drag_off;

    // Desktop snapshot: the composited background WITHOUT any window, so a
    // window that moves / animates / closes can be erased by restoring its
    // previous rect instead of re-running the ~95 ms managed desktop paint.
    // This is the Windows-compositor model (each layer cached; motion is a
    // blit, not a content redraw).
    uint32_t* g_snap;
    int       g_snap_cap;
    // Pixel count of the last failed g_snap allocation (0 = none yet), so a
    // full-screen snapshot that does not fit is requested once, not per frame.
    int       g_snap_failed;
    // True while anything is moving (window animation / drag / scroll drag):
    // the acrylic blur is skipped then -- it is invisible in motion and very
    // expensive (Windows degrades acrylic the same way while moving).
    bool      g_no_glass;

    // Window body glass opacity, controlled live by the top-bar transparency
    // slider.  Lower = more transparent.  Defaults to C_GLASS_ALPHA (white
    // frost, more transparent than the old 140 look).
    int       glass_alpha;
    // Transparency-slider geometry on the top bar (filled in by draw_topbar so
    // hit-testing and drag can reuse exactly the same rects).

    DesktopIcon icons[MAX_ICONS];
    int icon_count;
    int selected_icon;

    StartMenuItem start_items[MAX_START_ITEMS];
    int start_item_count;
    bool start_menu_open;
    int start_menu_id = -1;   // reserved window-DB slot for the Start menu

    bool gui_mode;
    int mouse_x, mouse_y;
    // Hover refresh owed after the pointer moved.  handle_mouse_move() must not
    // run a full render_all() per raw MouseEvent packet (each managed window
    // repaint is ~14 ms, and blocking the poll loop drops i8042 bytes -> the
    // pointer would stutter), so a plain move only repaints the cursor sprite
    // and sets this.  gui_tick() services it once the pointer has come to REST,
    // which is when the user actually expects the highlight to light up.
    bool     mouse_hover_pending;
    uint32_t mouse_hover_ms;

    bool mouse_left;
    int drag_counter;
    bool prev_mouse_left;

    // Clock
    int clock_h, clock_m, clock_s;

    // Animation frame driver (Phase 2 visual polish)
    int anim_tsc_per_ms;       // calibrated TSC ticks per ms, 0 = no usable clock
    uint32_t last_anim_tsc;    // timestamp of last animated frame
    bool anim_active_prev;     // was any window animating last frame
    int anim_stall;            // consecutive throttled passes (deadlock guard)
    uint32_t anim_ms_scale;    // 0xFFFFFFFF / anim_tsc_per_ms (tick_ms_now)
    uint32_t last_ai_repaint_ms; // last AI-desktop animation repaint (ms)

    // Frame counter (fallback ms source for managed double-click when the
    // TSC calibration was rejected) and desktop double-click state.
    uint32_t frame_counter;
    uint32_t dbl_t, dbl_kind;
    int      dbl_x, dbl_y;

    // Monotonic milliseconds for double-click detection.  Uses the
    // PIT-calibrated TSC rate when calibrate_tsc() succeeded; otherwise
    // falls back to the frame counter (~16 ms/frame is plenty for a
    // 500 ms window).
    //
    // The low 32 bits of rdtsc wrap every ~1.7 s at 2.5 GHz, so a naive
    // (uint32_t)rdtsc / per_ms restarts every couple of seconds and any
    // click separated by a slow move_to() looks like a "double click".
    // Use the full 64-bit TSC instead:
    //     ms = hi * (2^32 / per_ms) + lo / per_ms
    // The scale is precomputed in calibrate_tsc() with a plain 32-bit
    // divide (no libgcc), and hi*scale is one imul.  The 32-bit result
    // wraps only after ~49 days, which uint-difference arithmetic in the
    // callers tolerates.
    uint32_t tick_ms_now() {
        if (anim_tsc_per_ms > 0) {
            uint32_t lo, hi;
            __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
            uint32_t ms = (uint32_t)((uint64_t)hi * anim_ms_scale)
                        + lo / (uint32_t)anim_tsc_per_ms;
            return ms;
        }
        return frame_counter;
    }

    void init() {
        gfx.init();
        if (!gfx.initialized) return;
        cursor.init(gfx.width, gfx.height);
        window_count = 0;
        active_window = -1;
        drag_window = -1;
        scroll_drag_win = -1;
        scroll_drag_axis = 0;
        scroll_drag_off = 0;
        g_snap = nullptr; g_snap_cap = 0; g_snap_failed = 0; g_no_glass = false;
        glass_alpha = C_GLASS_ALPHA;   // white frost, more transparent by default
        g_window_transparent = 0;      // whole-window transparency off by default
        gui_mode = false;
        mouse_left = false;
        drag_counter = 0;
        prev_mouse_left = false;
        mouse_hover_pending = false;
        mouse_hover_ms      = 0;
        start_menu_open = false;
        // The fe_menu / fe_info structs are only closed by fe_menu_close();
        // since g_wm is zero-initialised they otherwise start with win==0 (a
        // "valid" slot) and fe_menu_paint() draws four stray menu strings
        // ("Properties/Refresh/New folder/Delete") on the login / lock screen.
        fe_menu_close();
        // Reserve a window-DB slot for the Start menu so it is composited and
        // dirty-tracked exactly like any other window.  It stays invisible until
        // opened; render_all() syncs its geometry/visibility from start_menu_open.
        start_menu_id = create_window(8, TOPBAR_H + 2, 380, 248, "Start", APP_START_MENU);
        if (start_menu_id >= 0) {
            windows[start_menu_id].visible   = false;
            windows[start_menu_id].active    = false;
            windows[start_menu_id].floating  = true;
            windows[start_menu_id].minimized = false;
            // setup_window() set active_window = start_menu_id (slot 0); the menu
            // is closed now, so it must NOT claim keyboard focus.  Reset to "none"
            // or the lock screen / desktop would never receive keystrokes.
            active_window = -1;
        }
        anim_active_prev = false;
        anim_tsc_per_ms = 0;
        anim_ms_scale = 0;
        last_anim_tsc = 0;
        anim_stall = 0;
        frame_counter = 0;
        last_ai_repaint_ms = 0;
        dbl_t = 0; dbl_kind = 0xFFFFFFFFu; dbl_x = -9999; dbl_y = -9999;
        selected_icon = -1;
        clock_h = 0; clock_m = 0; clock_s = 0;

        // Setup desktop icons
        icon_count = 0;
        int icon_y = TOPBAR_H + 20;
        int icon_x = 16;
        struct { const char* name; AppType app; Color c; char l; } icon_defs[] = {
            {"Control Panel", APP_CONTROL_PANEL, 0x0067C0, 'C'},
            {"File Explorer", APP_FILE_EXPLORER, 0xF0C800, 'F'},
            {"Task Manager",  APP_TASK_MANAGER,  0x107C10, 'T'},
            {"Memory Optim.", APP_MEM_OPTIMIZER, 0x8B5CF6, 'M'},
            {"Terminal",      APP_TERMINAL,      0x1A1A1A, '>'},
            {"Browser",       APP_BROWSER,       0x0078D7, 'W'},
            {"Calculator",    APP_CALCULATOR,    0xCA5010, '#'},
            {"About NexOS",  APP_ABOUT,         0x0099BC, 'i'},
        };
        for (int i = 0; i < 8 && icon_count < MAX_ICONS; i++) {
            icons[icon_count].x = icon_x;
            icons[icon_count].y = icon_y + i * 76;
            strcpy_(icons[icon_count].label, icon_defs[i].name);
            icons[icon_count].app = icon_defs[i].app;
            icons[icon_count].icon_color = icon_defs[i].c;
            icons[icon_count].icon_letter = icon_defs[i].l;
            icons[icon_count].selected = false;
            icon_count++;
        }

        // Setup start menu items
        start_item_count = 0;
        struct { const char* name; AppType app; Color c; char l; } start_defs[] = {
            {"Control Panel", APP_CONTROL_PANEL, 0x0067C0, 'C'},
            {"File Explorer", APP_FILE_EXPLORER, 0xF0C800, 'F'},
            {"Task Manager",  APP_TASK_MANAGER,  0x107C10, 'T'},
            {"Memory Optimizer", APP_MEM_OPTIMIZER, 0x8B5CF6, 'M'},
            {"Terminal",      APP_TERMINAL,      0x1A1A1A, '>'},
            {"Browser",       APP_BROWSER,       0x0078D7, 'W'},
            {"Calculator",    APP_CALCULATOR,    0xCA5010, '#'},
            {"About",         APP_ABOUT,         0x0099BC, 'i'},
            {"Linux",         APP_LINUX_GUEST,   0xE95420, 'L'},
        };
        for (int i = 0; i < 9 && start_item_count < MAX_START_ITEMS; i++) {
            strcpy_(start_items[start_item_count].label, start_defs[i].name);
            start_items[start_item_count].app = start_defs[i].app;
            start_items[start_item_count].color = start_defs[i].c;
            start_items[start_item_count].letter = start_defs[i].l;
            start_item_count++;
        }
    }

    int create_window(int x, int y, int w, int h, const char* title, AppType app) {
        if (window_count >= MAX_WINDOWS) {
            // Find a closed window slot
            for (int i = 0; i < window_count; i++) {
                if (!windows[i].visible) {
                    return setup_window(i, x, y, w, h, title, app);
                }
            }
            return -1;
        }
        int id = window_count++;
        return setup_window(id, x, y, w, h, title, app);
    }

    int setup_window(int id, int x, int y, int w, int h, const char* title, AppType app) {
        windows[id].x = x; windows[id].y = y;
        windows[id].w = w; windows[id].h = h;
        windows[id].visible = true;
        windows[id].active = true;
        windows[id].app = app;
        windows[id].scroll_offset = 0;
        windows[id].selected_item = 0;
        windows[id].mem_optimized = false;
        windows[id].mem_before_kb = 0;
        windows[id].mem_after_kb = 0;
        windows[id].calc_display = 0;
        windows[id].calc_prev = 0;
        windows[id].calc_op = 0;
        windows[id].calc_new_input = true;
        windows[id].term_len = 0;
        windows[id].term_input_len = 0;
        windows[id].term_buf[0] = 0;
        windows[id].cp_category = -1;
        windows[id].tm_search[0] = 0;
        windows[id].tm_search_len = 0;
        windows[id].tm_search_focused = false;
        windows[id].tm_selected_proc = -1;
        windows[id].portal_tab = 0;
        windows[id].minimized = false;
        windows[id].fullscreen = false;
        windows[id].floating = false;
        windows[id].restore_x = x; windows[id].restore_y = y;
        windows[id].restore_w = w; windows[id].restore_h = h;
        windows[id].w32_index = -1;
        windows[id].w32_file[0] = 0;
        windows[id].managed_app = -1;
        windows[id].launch_kind = APP_NONE;
        windows[id].anim_state = 1;   // play opening animation
        windows[id].anim_p = 0;
        windows[id].term_input[0] = 0;
        windows[id].sel_file[0] = 0;
        windows[id].sel_file_idx = -1;
        windows[id].file_scroll = 0;
        windows[id].cbmp = nullptr; windows[id].cbw = 0; windows[id].cbh = 0;
        windows[id].cvalid = false;
        windows[id].cbmp_failed = 0;
        windows[id].last_valid = false;
        windows[id].browser_url[0] = 0;
        windows[id].browser_url_len = 0;
        windows[id].browser_page[0] = 0;
        windows[id].browser_page_len = 0;
        windows[id].browser_scroll = 0;
        windows[id].browser_status = 0;
        windows[id].browser_url_focused = true;
        int tlen = strlen_(title);
        if (tlen > 39) tlen = 39;
        memcpy_(windows[id].title, title, tlen);
        windows[id].title[tlen] = 0;
        for (int i = 0; i < window_count; i++) {
            if (i != id) windows[i].active = false;
        }
        active_window = id;
        return id;
    }

    void close_window(int id) {
        // Defer the actual removal to the close animation (finish_close),
        // so the window can fade out smoothly instead of vanishing.
        if (windows[id].anim_state == 2) return; // already closing
        if (windows[id].anim_state == 0) {
            windows[id].anim_state = 2; // closing
            windows[id].anim_p = 0;
        }
    }

    // ---- Drawing functions ----

    void draw_wallpaper() {
        // Deep dark Mica vertical gradient (the "desktop material")
        gfx.fill_gradient(0, TOPBAR_H, gfx.width, gfx.height - TOPBAR_H,
                          C_WALLPAPER_TOP, C_WALLPAPER_BOT);
        // Soft accent "Aero bloom": faint accent wash in the upper region so
        // the frosted glass windows sitting on top pick up a coloured glow.
        int wb = gfx.width, hb = gfx.height - TOPBAR_H;
        gfx.blend_rect(0, TOPBAR_H, wb, hb / 3, C_WALLPAPER_GLOW, 14);
        gfx.blend_rect(0, TOPBAR_H, wb, hb / 6, C_WALLPAPER_GLOW, 12);
    }

    void draw_portal_desktop() {
        // ---- Portal-style desktop (below top bar) ----
        int dx = 0;
        int dy = TOPBAR_H;
        int dw = gfx.width;
        (void)dy; // used indirectly via calculations below

        // ---- Search bar (centered, prominent) ----
        int search_w = 400;
        if (search_w > dw - 40) search_w = dw - 40;
        int search_h = 36;
        int sx = dx + (dw - search_w) / 2;
        int sy = dy + 24;

        // Search bar with magnifying glass icon
        gfx.fill_rounded_rect(sx, sy, search_w, search_h, search_h/2, C_PORTAL_SEARCH_BG);
        gfx.draw_rounded_rect(sx, sy, search_w, search_h, search_h/2, C_PORTAL_SEARCH_BORDER);
        // Search icon
        int six = sx + 14, siy = sy + search_h/2;
        gfx.draw_circle(six, siy, 5, C_WIN_TEXT_SEC);
        gfx.draw_line(six + 4, siy + 4, six + 9, siy + 9, C_WIN_TEXT_SEC);
        // Placeholder text
        gfx.draw_text_transparent(sx + 28, sy + (search_h - g_font_h)/2,
                                  "Search NexOS...", C_WIN_TEXT_SEC);

        // NexOS logo text above search
        const char* logo = "NexOS";
        int logo_w = strlen_(logo) * g_font_w * 2; // larger spacing
        gfx.draw_text_shadow(dx + (dw - logo_w)/2, sy - 28, logo, C_ACCENT, 0x0A0A0A, 1);

        // ---- Quick access shortcuts grid ----
        int grid_y = sy + search_h + 24;
        int tile_w = 80;
        int tile_h = 60;
        int tile_gap = 12;
        int grid_cols = 8;
        int grid_w = grid_cols * tile_w + (grid_cols - 1) * tile_gap;
        if (grid_w > dw - 32) {
            grid_cols = (dw - 32) / (tile_w + tile_gap);
            grid_w = grid_cols * tile_w + (grid_cols - 1) * tile_gap;
        }
        int grid_x = dx + (dw - grid_w) / 2;

        // Shortcut definitions (reuse desktop icon definitions)
        struct { const char* name; AppType app; Color c; char l; } shortcuts[] = {
            {"Control",  APP_CONTROL_PANEL, 0x0067C0, 'C'},
            {"Files",    APP_FILE_EXPLORER, 0xF0C800, 'F'},
            {"Tasks",    APP_TASK_MANAGER,  0x107C10, 'T'},
            {"Memory",   APP_MEM_OPTIMIZER, 0x8B5CF6, 'M'},
            {"Terminal", APP_TERMINAL,      0x1A1A1A, '>'},
            {"Browser",  APP_BROWSER,       0x0078D7, 'W'},
            {"Calc",     APP_CALCULATOR,    0xCA5010, '#'},
            {"About",    APP_ABOUT,         0x0099BC, 'i'},
        };

        for (int i = 0; i < 8; i++) {
            int col = i % grid_cols;
            int row = i / grid_cols;
            int tx = grid_x + col * (tile_w + tile_gap);
            int ty = grid_y + row * (tile_h + tile_gap);

            bool hover = (mouse_x >= tx && mouse_x < tx + tile_w &&
                          mouse_y >= ty && mouse_y < ty + tile_h);

            gfx.draw_shortcut_tile(tx, ty, tile_w, tile_h,
                                   shortcuts[i].c, shortcuts[i].l,
                                   shortcuts[i].name, hover);
        }

        // ---- Navigation tabs ----
        int tab_y = grid_y + 2 * (tile_h + tile_gap) + 16;
        int tab_h = 28;
        const char* tabs[] = {"Home", "Apps", "System", "Tools"};
        int ntabs = 4;
        int tab_w = 80;
        int tab_gap = 4;
        int tabs_w = ntabs * tab_w + (ntabs - 1) * tab_gap;
        int tab_x = dx + (dw - tabs_w) / 2;

        for (int i = 0; i < ntabs; i++) {
            int tx = tab_x + i * (tab_w + tab_gap);
            bool selected = (i == 0); // Home is always selected on desktop
            gfx.draw_nav_tab(tx, tab_y, tab_w, tab_h, tabs[i], selected);
        }

        // ---- Content cards below tabs ----
        int card_y = tab_y + tab_h + 16;
        int card_w = (dw - 48) / 3;
        int card_h = 100;

        // Card 1: System Status
        {
            int cx = dx + 16;
            gfx.draw_card(cx, card_y, card_w, card_h, C_CARD_BG);
            gfx.draw_text_bold(cx + 12, card_y + 8, "System Status", C_ACCENT);
            gfx.draw_line(cx + 12, card_y + 26, cx + card_w - 12, card_y + 26, C_WIN_BORDER);

            char buf[64];
            if (g_cb.is_64bit) {
                strcpy_(buf, g_cb.is_64bit() ? "Mode: 64-bit" : "Mode: 32-bit");
                gfx.draw_text_transparent(cx + 12, card_y + 32, buf, C_WIN_TEXT);
            }
            if (g_cb.get_total_mem_kb) {
                uint32_t total = g_cb.get_total_mem_kb();
                strcpy_(buf, "RAM: ");
                uint_to_str(total / 1024, buf + strlen_(buf));
                strcat_safe(buf, " MB", sizeof(buf));
                gfx.draw_text_transparent(cx + 12, card_y + 50, buf, C_WIN_TEXT);
            }
            // Memory usage bar
            if (g_cb.get_used_pages && g_cb.get_total_pages) {
                uint32_t used = g_cb.get_used_pages();
                uint32_t tp = g_cb.get_total_pages();
                int pct = tp > 0 ? (int)(used * 100 / tp) : 0;
                gfx.draw_progress(cx + 12, card_y + 72, card_w - 24, 8, pct,
                                  pct < 50 ? C_MEM_GOOD : (pct < 80 ? C_MEM_WARN : C_MEM_BAD));
            }
        }

        // Card 2: Clock
        {
            int cx = dx + 16 + card_w + 16;
            gfx.draw_card(cx, card_y, card_w, card_h, C_CARD_BG);
            gfx.draw_text_transparent(cx + 12, card_y + 8, "Clock", C_ACCENT);
            gfx.draw_line(cx + 12, card_y + 26, cx + card_w - 12, card_y + 26, C_WIN_BORDER);

            char time_str[16];
            time_str[0] = '0' + (clock_h / 10);
            time_str[1] = '0' + (clock_h % 10);
            time_str[2] = ':';
            time_str[3] = '0' + (clock_m / 10);
            time_str[4] = '0' + (clock_m % 10);
            time_str[5] = ':';
            time_str[6] = '0' + (clock_s / 10);
            time_str[7] = '0' + (clock_s % 10);
            time_str[8] = 0;
            // Draw time in large style (centered)
            gfx.draw_text_centered(cx, card_y + 36, card_w, time_str, C_ACCENT);

            // Date placeholder
            gfx.draw_text_centered(cx, card_y + 60, card_w, "NexOS Desktop", C_WIN_TEXT_SEC);
        }

        // Card 3: Quick Actions
        {
            int cx = dx + 16 + 2 * (card_w + 16);
            gfx.draw_card(cx, card_y, card_w, card_h, C_CARD_BG);
            gfx.draw_text_transparent(cx + 12, card_y + 8, "Quick Actions", C_ACCENT);
            gfx.draw_line(cx + 12, card_y + 26, cx + card_w - 12, card_y + 26, C_WIN_BORDER);

            gfx.draw_text_transparent(cx + 12, card_y + 34, "Click shortcuts above", C_WIN_TEXT_SEC);
            gfx.draw_text_transparent(cx + 12, card_y + 52, "or use Start menu", C_WIN_TEXT_SEC);
            gfx.draw_text_transparent(cx + 12, card_y + 70, "to launch apps", C_WIN_TEXT_SEC);
        }
    }

    void draw_topbar() {
        // Top status bar 鈥?dark frosted glass over the Mica wallpaper.
        glass_rect(gfx, 0, 0, gfx.width, TOPBAR_H, C_TOPBAR_BG, C_TOPBAR_GLASS_A, C_GLASS_BLUR_R);
        // 1px bottom glass hairline (highlight + border sandwich)
        gfx.blend_rect(0, TOPBAR_H - 1, gfx.width, 1, C_GLASS_EDGE, 40);
        gfx.draw_line(0, TOPBAR_H, gfx.width, TOPBAR_H, C_TOPBAR_BORDER);

        // Start button (Win logo square)
        int sbx = 8, sby = 6;
        int sbw = 44, sbh = 20;
        bool sb_hover = (mouse_x >= sbx && mouse_x < sbx + sbw && mouse_y >= 0 && mouse_y < TOPBAR_H)
                        || start_menu_open;
        gfx.blend_rounded_rect(sbx, sby, sbw, sbh, 4, C_TOPBAR_HOVER, sb_hover ? 150 : 80);
        // 4 squares logo
        gfx.fill_rect(sbx + 8, sby + 3, 6, 6, C_ACCENT);
        gfx.fill_rect(sbx + 16, sby + 3, 6, 6, C_ACCENT_LIGHT);
        gfx.fill_rect(sbx + 8, sby + 11, 6, 6, C_ACCENT_LIGHT);
        gfx.fill_rect(sbx + 16, sby + 11, 6, 6, C_ACCENT_ORANGE);
        gfx.draw_text_transparent(sbx + 26, sby + 2, "Start", C_TOPBAR_TEXT);

        // Running app indicators (center area)
        int ax = sbx + sbw + 16;
        for (int i = 0; i < window_count; i++) {
            if (!windows[i].visible) continue;
            int aw = strlen_(windows[i].title) * g_font_w + 24;
            bool ahover = (mouse_x >= ax && mouse_x < ax + aw && mouse_y >= 0 && mouse_y < TOPBAR_H);
            gfx.blend_rounded_rect(ax, 4, aw, TOPBAR_H - 8, 4, C_TOPBAR_HOVER,
                                   (ahover || windows[i].active) ? 150 : 70);
            gfx.draw_text_transparent(ax + 8, 8, windows[i].title, C_TOPBAR_TEXT);
            // Active indicator line
            if (windows[i].active) {
                gfx.fill_rect(ax, TOPBAR_H - 4, aw, 3, C_ACCENT);
            }
            ax += aw + 4;
        }

        // Right side: clock removed by request; language indicator is drawn
        // in render_all() so it overlays the managed C# desktop as well.
        int rx = gfx.width - 8;

        // Memory indicator (compact)
        if (g_cb.get_total_mem_kb) {
            uint32_t used_p = g_cb.get_used_pages ? g_cb.get_used_pages() : 0;
            uint32_t total_p = g_cb.get_total_pages ? g_cb.get_total_pages() : 1;
            int pct = total_p > 0 ? (int)(used_p * 100 / total_p) : 0;
            char mem_str[8];
            mem_str[0] = 'M';
            int_to_str(pct, mem_str + 1);
            int ml = strlen_(mem_str);
            mem_str[ml] = '%'; mem_str[ml+1] = 0;
            int mw = strlen_(mem_str) * g_font_w + 8;
            gfx.draw_text_transparent(rx - mw, 8, mem_str, C_TOPBAR_TEXT);
            rx -= mw + 8;
        }

        // 64-bit indicator
        if (g_cb.is_64bit && g_cb.is_64bit()) {
            gfx.draw_text_transparent(rx - 3*g_font_w, 8, "64b", C_MEM_GOOD);
            rx -= 3 * g_font_w + 8;
        }
    }

    // ---- BUG-#6: the top-right transparent drag strip is GONE ----------
    // The old floating "transparent" transparency-slider pill lived in the
    // top-right corner of the screen.  Two things were wrong with it:
    //   1. it was redundant chrome nobody asked for (window transparency is
    //      already owned by the whole-window toggle / Control Panel);
    //   2. it was drawn AFTER every window and grabbed BEFORE any window
    //      hit-test, so it sat exactly on top of a fullscreen window close
    //      button (screen right edge, y < TITLE_BAR_H) and stole its click --
    //      the button became unclickable.
    // The control, its geometry (tr_*), its drag state (slider_drag) and both
    // grab sites in handle_mouse_down() are removed.  Window glass keeps the
    // fixed C_GLASS_ALPHA default; it is no longer editable from the desktop.

    void draw_desktop_icons() {
        for (int i = 0; i < icon_count; i++) {
            DesktopIcon& ic = icons[i];
            int sz = 48;
            // Selection background
            if (ic.selected) {
                gfx.fill_rounded_rect(ic.x - 4, ic.y - 4, sz + 8, 60, 4, C_ICON_SELECTED);
            }
            // Icon
            gfx.draw_icon(ic.x, ic.y, sz, ic.icon_color, ic.icon_letter, COLOR_WHITE);
            // Label (centered under icon)
            int lw = strlen_(ic.label) * g_font_w;
            int lx = ic.x + (sz - lw) / 2;
            if (lx < ic.x) lx = ic.x;
            gfx.draw_text_transparent(lx, ic.y + sz + 4, ic.label, C_ICON_TEXT);
        }
    }

    void draw_start_menu() {
        const int mw = 380, mh = 248;
        const int mx = 8, my = TOPBAR_H + 2;

        // Shadow + dark frosted-glass background
        gfx.blend_rounded_rect(mx + 3, my + 3, mw, mh, WIN_RADIUS + 2, 0x000000, 40);
        if (g_no_glass)
            gfx.blend_rounded_rect(mx, my, mw, mh, WIN_RADIUS, C_STARTMENU_BG, C_STARTMENU_GLASS_A);
        else
            glass_rounded_rect(gfx, mx, my, mw, mh, WIN_RADIUS, C_STARTMENU_BG, C_STARTMENU_GLASS_A, C_GLASS_BLUR_R);
        gfx.draw_rounded_rect(mx, my, mw, mh, WIN_RADIUS, C_STARTMENU_BORDER);

        // Header
        gfx.draw_text_transparent(mx + 16, my + 12, "Pinned", C_TOPBAR_TEXT);
        gfx.draw_text_transparent(mx + mw - 16 - 8 * g_font_w, my + 12, "All apps", C_ACCENT);

        // Pinned grid: 4 columns x 2 rows of app tiles (translucent glass)
        const int tile_w = 80, tile_h = 64, gap = 8;
        const int grid_x = mx + 16, grid_y = my + 40;
        for (int i = 0; i < start_item_count; i++) {
            int col = i % 4, row = i / 4;
            int tx = grid_x + col * (tile_w + gap);
            int ty = grid_y + row * (tile_h + gap);
            bool hover = (mouse_x >= tx && mouse_x < tx + tile_w &&
                          mouse_y >= ty && mouse_y < ty + tile_h);
            gfx.blend_rounded_rect(tx, ty, tile_w, tile_h, CTL_RADIUS,
                                   C_STARTMENU_HOVER, hover ? 160 : 70);
            gfx.draw_icon(tx + (tile_w - 32) / 2, ty + 8, 32,
                          start_items[i].color, start_items[i].letter, COLOR_WHITE);
            int lw = strlen_(start_items[i].label) * g_font_w;
            int lx = tx + (tile_w - lw) / 2; if (lx < tx) lx = tx;
            gfx.draw_text_transparent(lx, ty + tile_h - 16, start_items[i].label, C_TOPBAR_TEXT);
        }

        // Power bar (bottom): Shut down / Restart
        const int pbar_y = my + mh - 44;
        gfx.draw_line(mx + 8, pbar_y - 6, mx + mw - 8, pbar_y - 6, C_STARTMENU_BORDER);
        int pw = (mw - 32 - 12) / 2;
        int sx = mx + 16, rx = sx + pw + 12;
        bool sh_hover = (mouse_x >= sx && mouse_x < sx + pw && mouse_y >= pbar_y && mouse_y < pbar_y + 32);
        bool rs_hover = (mouse_x >= rx && mouse_x < rx + pw && mouse_y >= pbar_y && mouse_y < pbar_y + 32);
        gfx.blend_rounded_rect(sx, pbar_y, pw, 32, CTL_RADIUS, C_STARTMENU_HOVER, sh_hover ? 170 : 80);
        gfx.blend_rounded_rect(rx, pbar_y, pw, 32, CTL_RADIUS, C_STARTMENU_HOVER, rs_hover ? 170 : 80);
        gfx.draw_text_transparent(sx + 10, pbar_y + 9, "Shut down", C_TOPBAR_TEXT);
        gfx.draw_text_transparent(rx + 10, pbar_y + 9, "Restart",   C_TOPBAR_TEXT);
    }

    void draw_window(int id, int rx = -1, int ry = -1, int rw = -1, int rh = -1, int alpha = 255) {
        Win11Window& win = windows[id];
        if (!win.visible || win.minimized) return;
        // Start menu: drawn as a frosted panel (no title bar / shadow / controls).
        if (win.app == APP_START_MENU) {
            win.last_rx = 0; win.last_ry = TOPBAR_H;
            win.last_rw = 412; win.last_rh = 296; win.last_valid = true;
            draw_start_menu(); return;
        }
        if (rx < 0) { rx = win.x; ry = win.y; rw = win.w; rh = win.h; }
        // Record what this frame actually paints (incl. the shadow margin) so
        // the compositor can erase exactly this rect next frame.
        //
        // BUG-N1 fix: blend_rounded_rect(x,y,w,h) covers x in [x-1, x+w] and
        // y in [y-1, y+h] (it extends one pixel past the nominal box on each
        // side).  The outermost shadow layer is drawn at
        // (rx-14, ry-10, rw+28, rh+26), so it actually reaches
        // y = ry-10 + rh+26 + 1 = ry+rh+17, but the recorded erase rect only
        // reached ry-16 + (rh+32) - 1 = ry+rh+15.  The bottom row of the shadow
        // was therefore NEVER erased.  Because the desktop layer is retained
        // (not repainted every frame), that stray row re-accumulated the shadow
        // blend on every frame -- the "duplicate-rendered object shows a
        // shadow-like line" artefact.  Expand the margin by 2px on every side
        // so the recorded rect strictly contains every shadow layer.
        // FIX(P1-1): damage bounds include every blended shadow pixel.
        win.last_rx = rx - 17; win.last_ry = ry - 17;
        win.last_rw = rw + 34; win.last_rh = rh + 34; win.last_valid = true;

        // ---- Win11-style soft drop shadow (acrylic float) ----
        // The gfx backend's fill_/put_pixel are hard-replace and ignore alpha,
        // so a real translucent shadow must be *blended* over the surface that
        // is already in the backbuffer (the desktop / window behind).  Several
        // concentric low-alpha layers accumulate into a soft blurred shadow.
        // Drawn before the opaque body, so only the outer band survives.
        if (!win.fullscreen) {
            gfx.blend_rounded_rect(rx - 14, ry - 10, rw + 28, rh + 26, 20, 0x000000, 14);
            gfx.blend_rounded_rect(rx - 10, ry -  7, rw + 20, rh + 19, 18, 0x000000, 18);
            gfx.blend_rounded_rect(rx -  6, ry -  4, rw + 12, rh + 12, 16, 0x000000, 24);
        }

        // ---- Frosted translucent rim (glass edge) ----
        // A thin band just outside the frame, alpha-blended so the surface
        // behind shows through 鈥?the Windows 11 acrylic edge.  Neutral light
        // gray for both states: the accent belongs on the title bar, not on
        // the edge (the old blue glow was what the user rejected).
        if (!win.fullscreen) {
            gfx.blend_rounded_rect(rx - 3, ry - 3, rw + 6, rh + 6, 9, 0xD2D2D2, 55);
        }

        // ---- Aero frosted-glass window (Windows 7 "姣涚幓鐠? over dark Mica) ----
        Color glass = win.active ? C_GLASS_TINT_ACT : C_GLASS_TINT;
        if (win.fullscreen) {
            gfx.fill_rect(rx, ry, rw, rh, theme_color(6, C_WIN_BG));
            gfx.fill_rect(rx, ry, rw, TITLE_BAR_H,
                          win.active ? C_GLASS_TINT_ACT : C_GLASS_TINT);
        } else {
            // "Whole window transparent" mode forces the glassy chrome to
            // zero opacity: the desktop/wallpaper shows straight through the
            // body AND the title band, leaving only the faint rim outline and
            // the (opaque) content/text floating on the desktop.
            int body_alpha  = g_window_transparent ? 0 : glass_alpha;
            int title_alpha = g_window_transparent ? 0 : C_GLASS_TITLE_ALPHA;
            // Frosted translucent body: blurred desktop/wallpaper shows through.
            // While anything is moving, skip the (expensive) blur -- it is not
            // perceptible in motion, exactly like Windows degrading acrylic.
            if (g_no_glass)
                gfx.blend_rounded_rect(rx, ry, rw, rh, WIN_RADIUS, glass, body_alpha);
            else
                glass_rounded_rect(gfx, rx, ry, rw, rh, WIN_RADIUS, glass, body_alpha, C_GLASS_BLUR_R);
            // Active-window accent glow across the title band (skipped when the
            // window is fully transparent so nothing tints the bare backdrop).
            if (win.active && !g_window_transparent)
                gfx.blend_rect(rx + WIN_RADIUS, ry, rw - 2*WIN_RADIUS, TITLE_BAR_H,
                               C_GLASS_GLOW, C_GLASS_GLOW_ALPHA);
            // Title-band glass (extra opacity so text stays crisp).
            gfx.blend_rect(rx + WIN_RADIUS, ry, rw - 2*WIN_RADIUS, TITLE_BAR_H,
                           glass, title_alpha);
            // 1px top glass highlight + bottom separator under the title.
            gfx.blend_rect(rx + WIN_RADIUS, ry + 1, rw - 2*WIN_RADIUS, 1,
                           C_GLASS_EDGE, C_GLASS_EDGE_ALPHA);
            gfx.blend_rect(rx + WIN_RADIUS, ry + TITLE_BAR_H - 1, rw - 2*WIN_RADIUS, 1,
                           0x000000, 40);
        }

        // Title text (centered) 鈥?uses the same 16x16/24x24 alpha bitmap font as
        // the rest of the UI (no faux-bold smear) so it matches body text.
        gfx.draw_text_centered(rx, ry + 8, rw, win.title, C_WIN_TEXT);

        // Title-bar control buttons: which 0=close 1=fullscreen 2=minimize 3=float
        for (int b = 0; b < 4; b++) {
            int bx = rx + rw - 28 - b * 24;
            int by = ry + 4;
            bool hover = (mouse_x >= bx && mouse_x < bx + 24 &&
                          mouse_y >= by && mouse_y < by + 24);
            // translucent button plate (glass), or red on close-hover
            if (hover && b == 0)
                gfx.fill_rounded_rect(bx, by, 24, 24, CTL_RADIUS, C_CLOSE_HOVER);
            else
                gfx.blend_rounded_rect(bx, by, 24, 24, CTL_RADIUS, C_TOPBAR_HOVER,
                                       hover ? 150 : 60);
            const char* g = (b == 0) ? "X" : (b == 1) ? "M" : (b == 2) ? "_" : "T";
            bool active_state = (b == 1 && win.fullscreen) || (b == 3 && win.floating);
            Color gcol = active_state ? C_ACCENT : (hover ? COLOR_WHITE : C_CLOSE_TEXT);
            gfx.draw_text_transparent(bx + 8, by + 4, g, gcol);
        }

        // Border 鈥?1px hairline.  Active window gets a soft accent hairline.
        Color border = win.active ? C_ACCENT : C_WIN_BORDER;
        if (win.fullscreen)
            gfx.draw_rect(rx, ry, rw, rh, border);
        else
            gfx.draw_rounded_rect(rx, ry, rw, rh, WIN_RADIUS, border);

        // Separator line below title bar
        gfx.draw_line(rx + 1, ry + TITLE_BAR_H, rx + rw - 2, ry + TITLE_BAR_H, C_WIN_BORDER);

        // Draw app content
        draw_app_content(id, rx, ry, rw, rh);

        // Fade overlay for open/close/minimize animations
        if (alpha < 255) gfx.blend_rect(rx - 17, ry - 17, rw + 34, rh + 34, 0x000000, 255 - alpha);
    }

    // ---- App content rendering ----
    void draw_app_content(int id, int rx, int ry, int rw, int rh) {
        Win11Window& win = windows[id];
        int cx = rx + 8;
        int cy = ry + TITLE_BAR_H + 8;
        int cw = rw - 16;
        int ch = rh - TITLE_BAR_H - 16;

        switch (win.app) {
            case APP_CONTROL_PANEL:   draw_control_panel(id, cx, cy, cw, ch); break;
            case APP_FILE_EXPLORER:   draw_file_explorer(id, cx, cy, cw, ch); break;
            case APP_TASK_MANAGER:    draw_task_manager(id, cx, cy, cw, ch); break;
            case APP_MEM_OPTIMIZER:   draw_mem_optimizer(id, cx, cy, cw, ch); break;
            case APP_CALCULATOR:      draw_calculator(id, cx, cy, cw, ch); break;
            case APP_TERMINAL:        draw_terminal(id, cx, cy, cw, ch); break;
            case APP_ABOUT:           draw_about(id, cx, cy, cw, ch); break;
            case APP_BROWSER:         draw_browser(id, cx, cy, cw, ch); break;
            case APP_AIAGENT:         draw_agent(id, cx, cy, cw, ch); break;
            case APP_LINUX_GUEST:     draw_linux_guest(id, cx, cy, cw, ch); break;
            case APP_WIN32:           draw_win32_app(id, rx + 2, ry + TITLE_BAR_H + 2,
                                                     rw - 4, rh - TITLE_BAR_H - 4); break;
            case APP_MANAGED: {
                // Hand the whole client area to the managed shell.  It
                // paints in client pixels; mforms.cpp adds this origin and
                // clips to the rectangle, so a buggy C# app cannot smear
                // over the title bar or a neighbouring window.
                int ox = rx + 1;
                int oy = ry + TITLE_BAR_H;
                int mw = rw - 2;
                int mh = rh - TITLE_BAR_H;
                // While the window is ANIMATING, blit the cached client bitmap
                // instead of re-running the (slow) C# OnPaint: a moving window
                // is a composite of its cached surface, never a content redraw
                // (the DWM model).  Idle frames repaint AND refresh the cache,
                // so carets / hover stay live whenever nothing is moving.
                bool reuse = ((win.anim_state != 0) || (drag_window == id)) && win.cvalid &&
                             win.cbmp && win.cbw == mw && win.cbh == mh;
                if (reuse) {
                    perf_cblit++;
                    for (int yy = 0; yy < mh; yy++) {
                        int sy = oy + yy;
                        if (sy < 0 || sy >= gfx.height) continue;
                        const uint32_t* src = win.cbmp + yy * mw;
                        uint32_t* dst = gfx.backbuffer + sy * gfx.width;
                        int x0 = ox, x1 = ox + mw;
                        if (x0 < 0) x0 = 0;
                        if (x1 > gfx.width) x1 = gfx.width;
                        for (int xx = x0; xx < x1; xx++) dst[xx] = src[xx - ox];
                    }
                } else {
                    perf_cpaint++;
                    // Clamp the scroll to the content measured last frame, then
                    // paint the content shifted by (-scroll_x,-scroll_y) so the
                    // off-screen part can be scrolled into view.
                    int maxx = win.scroll_cw - mw; if (maxx < 0) maxx = 0;
                    int maxy = win.scroll_ch - mh; if (maxy < 0) maxy = 0;
                    if (win.scroll_x > maxx) win.scroll_x = maxx;
                    if (win.scroll_x < 0)    win.scroll_x = 0;
                    if (win.scroll_y > maxy) win.scroll_y = maxy;
                    if (win.scroll_y < 0)    win.scroll_y = 0;
                    mforms_set_mouse(mouse_x, mouse_y);
                    mforms_paint_pan(win.managed_app, ox, oy, mw, mh, win.scroll_x, win.scroll_y);
                    win.scroll_cw = mforms_content_w();
                    win.scroll_ch = mforms_content_h();
                    // BUG-9: the managed app faulted while painting.  The body
                    // is alpha-blended glass, so an empty client area reads as a
                    // transparent window.  Paint an opaque panel with the reason
                    // so the failure is visible and the window is never see-through.
                    if (mforms_paint_failed(win.managed_app)) {
                        gfx.fill_rect(ox, oy, mw, mh, 0xFF1B1B1B);
                        gfx.draw_rect(ox + 1, oy + 1, mw - 2, mh - 2, 0xFFC42B1C);
                        const char* msg = "This app failed to load.";
                        gfx.draw_text_transparent(ox + 12, oy + 12, msg, 0xFFFFFFFF);
                        gfx.draw_text_transparent(ox + 12, oy + 30,
                                                 "Close and reopen it, or check the serial log.",
                                                 0xFFBBBBBB);
                        serial_puts("[GUI] managed window ");
                        serial_putdec(id);
                        serial_puts(": paint fault -> native fallback panel\n");
                    }
                    // Refresh the cache with exactly what was just painted.
                    uint32_t* cb = content_buf(win, mw, mh);
                    if (cb) {
                        for (int yy = 0; yy < mh; yy++) {
                            int sy = oy + yy;
                            if (sy < 0 || sy >= gfx.height) continue;
                            const uint32_t* src = gfx.backbuffer + sy * gfx.width;
                            uint32_t* dst = cb + yy * mw;
                            int x0 = ox, x1 = ox + mw;
                            if (x0 < 0) x0 = 0;
                            if (x1 > gfx.width) x1 = gfx.width;
                            for (int xx = x0; xx < x1; xx++) dst[xx - ox] = src[xx];
                        }
                        win.cvalid = true;
                    } else {
                        win.cvalid = false;
                    }
                }
                draw_managed_scrollbars(win, ox, oy, mw, mh);
                break;
            }
            default: break;
        }
    }

    // ---- Managed-window scrollbars -------------------------------------
    // Shown on any axis whose measured content exceeds the client area.
    // Drawn and dragged natively, so a managed app needs no scrollbar code
    // and every window (current and future) gets the behaviour for free.
    static const int SB_W = 10;
    // Ignore small overruns (a label drawn a few px past the edge): only a
    // real overflow should raise a scrollbar.
    static const int SB_TOL = 16;

    void draw_managed_scrollbars(Win11Window& win, int ox, int oy, int mw, int mh) {
        if (mw <= 0 || mh <= 0) return;
        if (win.scroll_ch > mh + SB_TOL) {
            int track_x = ox + mw - SB_W;
            gfx.fill_rect(track_x, oy, SB_W, mh, 0xD8D8D8);
            int denom = win.scroll_ch - mh; if (denom < 1) denom = 1;
            int thumb_h = (mh * mh) / win.scroll_ch;
            if (thumb_h < 24) thumb_h = 24;
            if (thumb_h > mh) thumb_h = mh;
            int thumb_y = oy + (mh - thumb_h) * win.scroll_y / denom;
            if (thumb_y < oy) thumb_y = oy;
            if (thumb_y + thumb_h > oy + mh) thumb_y = oy + mh - thumb_h;
            gfx.fill_rect(track_x + 2, thumb_y, SB_W - 4, thumb_h, 0x8C8C8C);
        }
        if (win.scroll_cw > mw + SB_TOL) {
            int track_y = oy + mh - SB_W;
            gfx.fill_rect(ox, track_y, mw, SB_W, 0xD8D8D8);
            int denom = win.scroll_cw - mw; if (denom < 1) denom = 1;
            int thumb_w = (mw * mw) / win.scroll_cw;
            if (thumb_w < 24) thumb_w = 24;
            if (thumb_w > mw) thumb_w = mw;
            int thumb_x = ox + (mw - thumb_w) * win.scroll_x / denom;
            if (thumb_x < ox) thumb_x = ox;
            if (thumb_x + thumb_w > ox + mw) thumb_x = ox + mw - thumb_w;
            gfx.fill_rect(thumb_x, track_y + 2, thumb_w, SB_W - 4, 0x8C8C8C);
        }
    }

    // Which scrollbar of window `win` covers screen point (px,py):
    // 1 = vertical, 2 = horizontal, 0 = none.
    int scrollbar_hit(Win11Window& win, int px, int py) {
        if (win.app != APP_MANAGED) return 0;
        int ox = win.x + 1, oy = win.y + TITLE_BAR_H;
        int mw = win.w - 2, mh = win.h - TITLE_BAR_H;
        if (win.scroll_ch > mh + SB_TOL) {
            int track_x = ox + mw - SB_W;
            if (px >= track_x && px < ox + mw && py >= oy && py < oy + mh) return 1;
        }
        if (win.scroll_cw > mw + SB_TOL) {
            int track_y = oy + mh - SB_W;
            if (py >= track_y && py < oy + mh && px >= ox && px < ox + mw) return 2;
        }
        return 0;
    }

    // Per-window client-bitmap cache (lazily allocated, freed on close).
    uint32_t* content_buf(Win11Window& win, int mw, int mh) {
        if (mw <= 0 || mh <= 0) return nullptr;
        if (win.cbmp && win.cbw == mw && win.cbh == mh) return win.cbmp;
        if (win.cbmp) { kfree(win.cbmp); win.cbmp = nullptr; }
        win.cbw = 0; win.cbh = 0; win.cvalid = false;
        // Like the desktop snapshot, a window's content bitmap is optional:
        // the caller falls back to painting straight into the backbuffer when
        // this returns null.  Remember a failed size so we do not re-request
        // it on every frame of a drag/resize.
        // FIX(P1-3): retry allocation when the requested bitmap size changes.
        if (win.cbmp_failed == mw * mh) return nullptr;  // FIX(P1-#8): exact-size retry
        uint32_t* b = (uint32_t*)kmalloc((uint32_t)(mw * mh) * 4u);
        if (!b) { win.cbmp_failed = mw * mh; return nullptr; }
        win.cbmp_failed = 0;
        win.cbmp = b; win.cbw = mw; win.cbh = mh;
        return b;
    }

    // ---- Desktop snapshot (cached background for window erase) ----------
    // The compositor keeps the "background" (desktop layer) cached so a window
    // that moves only needs its previous rect restored, never a C# repaint.
    void snapshot_alloc() {
        int n = gfx.width * gfx.height;
        if (n <= 0 || !gfx.backbuffer) return;
        if (g_snap && g_snap_cap >= n) return;
        // The snapshot is a full-screen copy (1280*720*4 = 3.5 MiB) that
        // competes with the backbuffer and the managed heap for a fixed
        // budget.  When it does not fit we simply run without it -- the
        // window-erase paths are all guarded by `if (g_snap)`.  Retrying
        // every frame produced the same OOM forever and buried the boot
        // log in noise, so remember the failure and stop asking.
        // FIX(P1-2): retry allocation when the requested snapshot size changes.
        if (g_snap_failed == n) return;   // FIX(P1-#7): exact-size retry only
        if (g_snap) { bigbuf_free(g_snap); g_snap = nullptr; g_snap_cap = 0; }
        g_snap = (uint32_t*)bigbuf_alloc((uint32_t)n * 4u);
        g_snap_cap = g_snap ? n : 0;
        if (!g_snap) g_snap_failed = n;
    }
    // Copy a rect between the backbuffer and the snapshot.
    //   to_snap = true  : backbuffer -> snapshot (capture background)
    //   to_snap = false : snapshot   -> backbuffer (restore background)
    void snapshot_blit(int x, int y, int w, int h, bool to_snap) {
        if (!g_snap || !gfx.backbuffer) return;
        if (x < 0) { w += x; x = 0; }
        if (y < 0) { h += y; y = 0; }
        if (x + w > gfx.width)  w = gfx.width - x;
        if (y + h > gfx.height) h = gfx.height - y;
        if (w <= 0 || h <= 0) return;
        int W = gfx.width;
        for (int yy = 0; yy < h; yy++) {
            uint32_t* a = gfx.backbuffer + (y + yy) * W + x;
            uint32_t* b = g_snap        + (y + yy) * W + x;
            if (to_snap) { for (int xx = 0; xx < w; xx++) b[xx] = a[xx]; }
            else         { for (int xx = 0; xx < w; xx++) a[xx] = b[xx]; }
        }
    }

    // ---- Control Panel ----
    void draw_control_panel(int id, int x, int y, int w, int h) {
        Win11Window& win = windows[id];
        char buf[128];

        // Category definitions
        struct CatDef { const char* title; const char* desc; Color color; char letter; };
        static const CatDef cats[] = {
            {"System & Security",  "Check system status",       C_CAT_SYSTEM,     'S'},
            {"Network & Internet", "View network status",       C_CAT_NETWORK,    'N'},
            {"Hardware & Sound",   "View devices",              C_CAT_HARDWARE,   'H'},
            {"Programs",           "Uninstall programs",        C_CAT_PROGRAMS,   'P'},
            {"User Accounts",      "Change account type",       C_CAT_ACCOUNT,    'U'},
            {"Appearance",         "Display settings",          C_CAT_APPEARANCE, 'A'},
            {"Time & Region",      "Change date, time",         C_CAT_TIME,       'T'},
            {"Ease of Access",     "Optimize display",          C_CAT_ACCESS,     'E'},
        };

        if (win.cp_category < 0) {
            // ---- Category list view (like Windows Control Panel) ----
            // Header: "Adjust your computer's settings"
            gfx.draw_text_transparent(x, y, "Adjust your ", C_WIN_TEXT_SEC);
            int hw = strlen_("Adjust your ") * g_font_w;
            gfx.draw_text_transparent(x + hw, y, "computer", C_ACCENT);
            hw += strlen_("computer") * g_font_w;
            gfx.draw_text_transparent(x + hw, y, "'s settings", C_WIN_TEXT_SEC);
            y += 24;

            // View selector (right-aligned)
            const char* view_label = "View by: Category";
            int vw = strlen_(view_label) * g_font_w;
            gfx.draw_text_transparent(x + w - vw, y - 20, view_label, C_WIN_TEXT_SEC);
            gfx.draw_line(x, y, x + w, y, C_WIN_BORDER);
            y += 12;

            // 2-column grid of categories
            int col_w = (w - 12) / 2;  // 2 columns with gap
            int row_h = 64;
            int gap = 8;

            for (int i = 0; i < 8; i++) {
                int col = i % 2;
                int row = i / 2;
                int cx = x + col * (col_w + gap);
                int cy = y + row * (row_h + gap);

                // Check hover
                bool hover = (mouse_x >= cx && mouse_x < cx + col_w &&
                              mouse_y >= cy && mouse_y < cy + row_h);

                // Card background
                Color card_bg = hover ? C_CARD_HOVER : C_CARD_BG;
                gfx.fill_rounded_rect(cx, cy, col_w, row_h, 6, card_bg);
                if (hover) gfx.draw_rounded_rect(cx, cy, col_w, row_h, 6, C_ACCENT_LIGHT);

                // Category icon (circle)
                int icon_cx = cx + 28;
                int icon_cy = cy + row_h / 2;
                gfx.fill_circle(icon_cx, icon_cy, 18, cats[i].color);
                // Letter
                int lx = icon_cx - g_font_w / 2;
                int ly = icon_cy - g_font_h / 2;
                gfx.draw_char(lx, ly, cats[i].letter, COLOR_WHITE, cats[i].color);

                // Title (bold blue)
                gfx.draw_text_transparent(cx + 56, cy + 10, cats[i].title, C_ACCENT);
                // Description (gray)
                gfx.draw_text_transparent(cx + 56, cy + 28, cats[i].desc, C_WIN_TEXT_SEC);
            }
        } else {
            // ---- Category detail view ----
            int cat = win.cp_category;

            // Back button
            draw_action_button(x, y, 80, 24, "< Back", false, win);
            y += 32;

            // Category title with icon
            gfx.fill_circle(x + 16, y + 10, 14, cats[cat].color);
            gfx.draw_char(x + 12, y + 2, cats[cat].letter, COLOR_WHITE, cats[cat].color);
            gfx.draw_text_transparent(x + 38, y + 2, cats[cat].title, C_ACCENT);
            y += 28;
            gfx.draw_line(x, y, x + w, y, C_WIN_BORDER);
            y += 8;

            switch (cat) {
            case 0: // System & Security
                gfx.draw_text_transparent(x, y, "System Information", C_ACCENT);
                y += 20;
                gfx.draw_line(x, y, x + w, y, C_WIN_BORDER);
                y += 8;

                if (g_cb.get_os_name) {
                    strcpy_(buf, "OS: ");
                    strcat_safe(buf, g_cb.get_os_name(), sizeof(buf));
                } else {
                    strcpy_(buf, "OS: NexOS");
                }
                gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;

                if (g_cb.is_64bit) {
                    strcpy_(buf, "Arch: ");
                    strcat_safe(buf, g_cb.is_64bit() ? "x86-64 (Long Mode)" : "x86 (Protected Mode)", sizeof(buf));
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;
                }

                strcpy_(buf, "Display: ");
                uint_to_str(gfx.width, buf + strlen_(buf));
                strcat_safe(buf, "x", sizeof(buf));
                uint_to_str(gfx.height, buf + strlen_(buf));
                gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;

                if (g_cb.get_total_mem_kb) {
                    uint32_t total = g_cb.get_total_mem_kb();
                    strcpy_(buf, "Memory: ");
                    uint_to_str(total / 1024, buf + strlen_(buf));
                    strcat_safe(buf, " MB total", sizeof(buf));
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;
                }

                if (g_cb.get_used_pages && g_cb.get_total_pages) {
                    uint32_t used = g_cb.get_used_pages();
                    uint32_t total = g_cb.get_total_pages();
                    int pct = total > 0 ? (int)(used * 100 / total) : 0;
                    strcpy_(buf, "Page Usage: ");
                    uint_to_str(pct, buf + strlen_(buf));
                    strcat_safe(buf, "%", sizeof(buf));
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 20;
                    Color bar_color = pct < 50 ? C_MEM_GOOD : (pct < 80 ? C_MEM_WARN : C_MEM_BAD);
                    gfx.draw_progress(x, y, w, 12, pct, bar_color); y += 24;
                }

                if (g_cb.get_heap_alloc_bytes) {
                    uint32_t ha = g_cb.get_heap_alloc_bytes();
                    uint32_t hf = g_cb.get_heap_free_bytes();
                    strcpy_(buf, "Heap: ");
                    uint_to_str(ha / 1024, buf + strlen_(buf));
                    strcat_safe(buf, "KB used / ", sizeof(buf));
                    uint_to_str(hf / 1024, buf + strlen_(buf));
                    strcat_safe(buf, "KB free", sizeof(buf));
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;
                }

                y += 8;
                gfx.draw_text_transparent(x, y, "Quick Actions", C_ACCENT); y += 20;
                gfx.draw_line(x, y, x + w, y, C_WIN_BORDER); y += 8;
                draw_action_button(x, y, 140, 28, "Optimize Memory", win.mem_optimized, win);
                draw_action_button(x + 150, y, 140, 28, "Task Manager", false, win);
                if (win.mem_optimized) {
                    y += 36;
                    strcpy_(buf, "Saved ");
                    uint_to_str(win.mem_before_kb - win.mem_after_kb, buf + strlen_(buf));
                    strcat_safe(buf, " KB", sizeof(buf));
                    gfx.draw_text_transparent(x, y, buf, C_MEM_GOOD);
                }
                break;

            case 1: // Network & Internet
                gfx.draw_text_transparent(x, y, "Network Status", C_ACCENT); y += 20;
                gfx.draw_line(x, y, x + w, y, C_WIN_BORDER); y += 8;

                if (g_cb.get_nic_present) {
                    strcpy_(buf, "NIC: ");
                    strcat_safe(buf, g_cb.get_nic_present() ? "NE2000/PCI detected" : "No NIC", sizeof(buf));
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;

                    if (g_cb.get_nic_present()) {
                        gfx.draw_text_transparent(x, y, "Status: Connected", C_MEM_GOOD); y += 18;
                        gfx.draw_text_transparent(x, y, "Driver: NE2000", C_WIN_TEXT_SEC); y += 18;
                    }
                } else {
                    gfx.draw_text_transparent(x, y, "No network interface found", C_WIN_TEXT_SEC); y += 18;
                }
                break;

            case 2: // Hardware & Sound
                gfx.draw_text_transparent(x, y, "Devices", C_ACCENT); y += 20;
                gfx.draw_line(x, y, x + w, y, C_WIN_BORDER); y += 8;

                if (g_cb.get_cpu_vendor) {
                    strcpy_(buf, "CPU: ");
                    strcat_safe(buf, g_cb.get_cpu_vendor(), sizeof(buf));
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;
                }
                if (g_cb.get_disk_model && g_cb.get_disk_size_mb) {
                    strcpy_(buf, "Disk: ");
                    strcat_safe(buf, g_cb.get_disk_model(), sizeof(buf));
                    strcat_safe(buf, " (", sizeof(buf));
                    uint_to_str(g_cb.get_disk_size_mb(), buf + strlen_(buf));
                    strcat_safe(buf, " MB)", sizeof(buf));
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;
                }
                if (g_cb.get_keyboard_present) {
                    strcpy_(buf, "Keyboard: ");
                    strcat_safe(buf, g_cb.get_keyboard_present() ? "PS/2 detected" : "Not found", sizeof(buf));
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;
                }
                if (g_cb.get_mouse_present) {
                    strcpy_(buf, "Mouse: ");
                    strcat_safe(buf, g_cb.get_mouse_present() ? "PS/2 detected" : "Not found", sizeof(buf));
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;
                }
                if (g_cb.get_pci_count) {
                    strcpy_(buf, "PCI Devices: ");
                    uint_to_str(g_cb.get_pci_count(), buf + strlen_(buf));
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;
                }
                if (g_cb.get_bga_available && g_cb.get_vbe_mode_set) {
                    strcpy_(buf, "Display: ");
                    if (g_cb.get_bga_available()) strcat_safe(buf, "BGA ", sizeof(buf));
                    if (g_cb.get_vbe_mode_set()) strcat_safe(buf, "BIOS-mode ", sizeof(buf));
                    strcat_safe(buf, g_bga_available ? "(emulator)" : "(real HW)", sizeof(buf));
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT_SEC); y += 18;
                }
                break;

            case 3: // Programs
                gfx.draw_text_transparent(x, y, "Running Programs", C_ACCENT); y += 20;
                gfx.draw_line(x, y, x + w, y, C_WIN_BORDER); y += 8;

                {
                    int proc = 0;
                    for (int i = 0; i < window_count; i++) {
                        if (!windows[i].visible) continue;
                        strcpy_(buf, "  ");
                        strcat_safe(buf, windows[i].title, sizeof(buf));
                        gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += g_font_h;
                        proc++;
                    }
                    strcpy_(buf, "  NexOS Shell (PID 1)");
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += g_font_h;
                    strcpy_(buf, "Total: ");
                    int_to_str(proc + 1, buf + strlen_(buf));
                    strcat_safe(buf, " programs", sizeof(buf));
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT_SEC);
                }
                break;

            case 4: // User Accounts
                gfx.draw_text_transparent(x, y, "Account Information", C_ACCENT); y += 20;
                gfx.draw_line(x, y, x + w, y, C_WIN_BORDER); y += 8;
                gfx.draw_text_transparent(x, y, "User: Administrator", C_WIN_TEXT); y += 18;
                gfx.draw_text_transparent(x, y, "Type: Local Account", C_WIN_TEXT); y += 18;
                gfx.draw_text_transparent(x, y, "Privileges: Full", C_WIN_TEXT); y += 18;
                gfx.draw_text_transparent(x, y, "Groups: Administrators", C_WIN_TEXT_SEC); y += 18;
                break;

            case 5: // Appearance
                gfx.draw_text_transparent(x, y, "Display Settings", C_ACCENT); y += 20;
                gfx.draw_line(x, y, x + w, y, C_WIN_BORDER); y += 8;
                strcpy_(buf, "Resolution: ");
                uint_to_str(gfx.width, buf + strlen_(buf));
                strcat_safe(buf, "x", sizeof(buf));
                uint_to_str(gfx.height, buf + strlen_(buf));
                gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;

                strcpy_(buf, "Color Depth: ");
                uint_to_str(gfx.bpp, buf + strlen_(buf));
                strcat_safe(buf, " bpp", sizeof(buf));
                gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;

                {
                    const char* fmt = gfx.pixel_format == 0 ? "BGRX32" :
                                      gfx.pixel_format == 1 ? "RGBX32" :
                                      gfx.pixel_format == 2 ? "RGB24" :
                                      gfx.pixel_format == 3 ? "RGB565" : "Unknown";
                    strcpy_(buf, "Pixel Format: ");
                    strcat_safe(buf, fmt, sizeof(buf));
                    gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 18;
                }
                strcpy_(buf, "Double Buffering: ");
                strcat_safe(buf, gfx.backbuffer ? "Enabled" : "Disabled", sizeof(buf));
                gfx.draw_text_transparent(x, y, buf, C_MEM_GOOD); y += 18;
                break;

            case 6: // Time & Region
                gfx.draw_text_transparent(x, y, "Date and Time", C_ACCENT); y += 20;
                gfx.draw_line(x, y, x + w, y, C_WIN_BORDER); y += 8;

                {
                    char time_str[32];
                    strcpy_(time_str, "Time: ");
                    time_str[6] = '0' + (clock_h / 10);
                    time_str[7] = '0' + (clock_h % 10);
                    time_str[8] = ':';
                    time_str[9] = '0' + (clock_m / 10);
                    time_str[10] = '0' + (clock_m % 10);
                    time_str[11] = ':';
                    time_str[12] = '0' + (clock_s / 10);
                    time_str[13] = '0' + (clock_s % 10);
                    time_str[14] = 0;
                    gfx.draw_text_transparent(x, y, time_str, C_WIN_TEXT); y += 18;
                }
                gfx.draw_text_transparent(x, y, "Region: System Default", C_WIN_TEXT_SEC); y += 18;
                gfx.draw_text_transparent(x, y, "Format: English (US)", C_WIN_TEXT_SEC); y += 18;
                break;

            case 7: // Ease of Access
                gfx.draw_text_transparent(x, y, "Accessibility", C_ACCENT); y += 20;
                gfx.draw_line(x, y, x + w, y, C_WIN_BORDER); y += 8;
                gfx.draw_text_transparent(x, y, "High Contrast: Off", C_WIN_TEXT); y += 18;
                gfx.draw_text_transparent(x, y, "Cursor Size: Standard", C_WIN_TEXT); y += 18;
                gfx.draw_text_transparent(x, y, "Font Scale: 100%", C_WIN_TEXT); y += 18;
                gfx.draw_text_transparent(x, y, "Screen Reader: Not available", C_WIN_TEXT_SEC); y += 18;
                break;
            }
        }
    }

    // ---- File type detection ----
    enum FileType { FT_TEXT, FT_BMP, FT_AUDIO, FT_VIDEO, FT_DIR, FT_UNKNOWN };

    FileType detect_file_type(const char* name) {
        // Check for directory prefix
        if (name[0] == '[' && name[1] == 'D') return FT_DIR;

        // Find extension - look for last '.'
        const char* ext = 0;
        for (int i = 0; name[i]; i++) {
            if (name[i] == '.') ext = name + i + 1;
        }
        if (!ext) return FT_UNKNOWN;

        // Compare extension (case-insensitive)
        auto ext_eq = [](const char* a, const char* b) -> bool {
            while (*a && *b) {
                char ca = *a, cb = *b;
                if (ca >= 'A' && ca <= 'Z') ca += 32;
                if (cb >= 'A' && cb <= 'Z') cb += 32;
                if (ca != cb) return false;
                a++; b++;
            }
            return *a == 0 && *b == 0;
        };

        if (ext_eq(ext, "txt") || ext_eq(ext, "c") || ext_eq(ext, "h") ||
            ext_eq(ext, "cpp") || ext_eq(ext, "asm") || ext_eq(ext, "s") ||
            ext_eq(ext, "log") || ext_eq(ext, "md") || ext_eq(ext, "cfg") ||
            ext_eq(ext, "ini") || ext_eq(ext, "bat") || ext_eq(ext, "sh"))
            return FT_TEXT;
        if (ext_eq(ext, "bmp")) return FT_BMP;
        if (ext_eq(ext, "wav") || ext_eq(ext, "mp3") || ext_eq(ext, "ogg") || ext_eq(ext, "flac"))
            return FT_AUDIO;
        if (ext_eq(ext, "avi") || ext_eq(ext, "mp4") || ext_eq(ext, "mkv") || ext_eq(ext, "mov"))
            return FT_VIDEO;
        return FT_UNKNOWN;
    }

    // Extract clean filename from list entry (strip "[D] ", "    ", " (sizeB)")
    void extract_filename(const char* entry, char* out, int outsize) {
        const char* p = entry;
        // Skip "[D] " or "    " prefix
        if (p[0] == '[' && p[1] == 'D' && p[2] == ']' && p[3] == ' ') p += 4;
        while (*p == ' ') p++;
        // Copy until newline or '(' or end
        int i = 0;
        while (*p && *p != '\n' && *p != '(' && i < outsize - 1) {
            out[i++] = *p++;
        }
        // Trim trailing spaces
        while (i > 0 && out[i-1] == ' ') i--;
        out[i] = 0;
    }

    // ---- File Explorer ----
    void draw_file_explorer(int id, int x, int y, int w, int h) {
        Win11Window& win = windows[id];
        gfx.draw_text_transparent(x, y, "File Explorer", C_WIN_TEXT);
        y += 24;

        // File system tabs: MKFS, SFS, FAT32
        int tab_w = 70;
        const char* tabs[] = {"MKFS", "SFS", "FAT32"};
        for (int i = 0; i < 3; i++) {
            int tx = x + i * (tab_w + 4);
            bool active = (win.selected_item == i);
            bool hover = (mouse_x >= tx && mouse_x < tx + tab_w &&
                         mouse_y >= y && mouse_y < y + 22);
            Color bg = active ? C_ACCENT : (hover ? C_BTN_HOVER : C_BTN_BG);
            gfx.fill_rounded_rect(tx, y, tab_w, 22, 4, bg);
            gfx.draw_text(tx + 12, y + 3, tabs[i], active ? COLOR_WHITE : C_BTN_TEXT, bg);
        }
        y += 30;

        // Separator
        gfx.draw_line(x, y, x + w, y, C_WIN_BORDER);
        y += 4;

        // Layout: left = file list (220px), right = preview
        int list_w = 220;
        int preview_x = x + list_w + 4;
        int preview_w = w - list_w - 8;
        int list_h = h - (y - win.content_y() - 8);

        // Draw divider between list and preview
        gfx.draw_line(x + list_w + 2, y, x + list_w + 2, y + list_h, C_WIN_BORDER);

        // Get file list from kernel.
        // BUG-B1 fix: do NOT hit the disk on every frame.  draw_file_explorer is
        // called from render_all(), which runs on every mouse move / hover /
        // animation frame; re-listing (gui_cb_list_files -> ata_read_sector
        // storms) each time made the File Explorer (and the mouse) grind to a
        // halt.  Cache the listing per FS tab and only refresh when the tab
        // changes or an explicit refresh/modify invalidates it.
        int fs_type = win.selected_item; // 0=MKFS, 1=SFS, 2=FAT32
        static char filebuf[4096];
        int file_count = 0;
        bool need_refresh = (fs_type != fe_cache_fs) || !fe_cache_valid;
        if (need_refresh) {
            fe_file_count = 0;
            if (g_cb.list_files) {
                file_count = g_cb.list_files(fs_type, filebuf, sizeof(filebuf));
            }
            // Parse into fe_files (mirrors the original per-frame parse) only
            // when we actually re-fetched.
            if (file_count > 0) {
                char* p = filebuf;
                while (*p && fe_file_count < 64) {
                    char fname[64];
                    int fi = 0;
                    while (*p && *p != '\n' && fi < 63) fname[fi++] = *p++;
                    fname[fi] = 0;
                    if (*p == '\n') p++;
                    memcpy_(fe_files[fe_file_count], fname, fi + 1);
                    fe_file_count++;
                }
            }
            fe_cache_fs    = fs_type;
            fe_cache_valid = true;
            // BUG-FE3: a refreshed listing may have changed the selected file's
            // contents (or the selection itself), so drop the preview cache too.
            fe_prev_valid = false;
        } else {
            // Reuse the cached listing (no disk I/O this frame).
            file_count = fe_file_count;
        }

        if (file_count <= 0) {
            gfx.draw_text_transparent(x + 8, y + 8, "(no files or FS not mounted)", C_WIN_TEXT_SEC);
            // Preview pane placeholder
            gfx.fill_rect(preview_x, y, preview_w, list_h, theme_color(6, C_WIN_BG));
            gfx.draw_text_transparent(preview_x + 8, y + 8, "Preview", C_WIN_TEXT_SEC);
            return;
        }

        // Display files from the (cached) fe_files list - left pane.
        // BUG-B1 fix: fe_files / fe_file_count are filled once per FS tab (above);
        // this loop only renders, it never touches the disk.
        int line_y = y + 4;
        int max_lines = list_h / 18;
        for (int line = 0; line < fe_file_count && line < max_lines; line++) {
            // Use the cached entry directly.
            char* fname = fe_files[line];

            // Extract clean filename for type detection
            char clean_name[64];
            extract_filename(fname, clean_name, sizeof(clean_name));
            FileType ftype = detect_file_type(fname);

            // Determine icon color based on file type
            Color icon_color;
            const char* icon_letter;
            if (ftype == FT_DIR) {
                icon_color = 0xFFD700; icon_letter = "D";
            } else if (ftype == FT_TEXT) {
                icon_color = 0x4FC3F7; icon_letter = "T";
            } else if (ftype == FT_BMP) {
                icon_color = 0x66BB6A; icon_letter = "I";
            } else if (ftype == FT_AUDIO) {
                icon_color = 0xAB47BC; icon_letter = "A";
            } else if (ftype == FT_VIDEO) {
                icon_color = 0xEF5350; icon_letter = "V";
            } else {
                icon_color = 0xF0C800; icon_letter = "F";
            }

            // Highlight selected file
            bool selected = (win.sel_file_idx == line);
            if (selected) {
                gfx.fill_rect(x + 2, line_y - 1, list_w - 4, 17, C_ACCENT_LIGHT);
            }

            // Draw file icon
            gfx.fill_rounded_rect(x + 4, line_y + 2, 14, 14, 2, icon_color);
            gfx.draw_text(x + 6, line_y + 3, icon_letter, COLOR_WHITE, icon_color);

            // Draw filename (use clean name for display)
            gfx.draw_text_transparent(x + 24, line_y, clean_name,
                                       selected ? C_ACCENT : C_WIN_TEXT);

            line_y += 18;
        }

        // ---- Preview pane (right side) ----
        gfx.fill_rect(preview_x, y, preview_w, list_h, 0xFAFAFA);

        if (win.sel_file_idx < 0 || win.sel_file_idx >= fe_file_count) {
            gfx.draw_text_transparent(preview_x + 8, y + 8, "Preview", C_WIN_TEXT_SEC);
            gfx.draw_text_transparent(preview_x + 8, y + 28, "(select a file to preview)", C_WIN_TEXT_SEC);
            return;
        }

        // Get selected file name
        char sel_name[64];
        extract_filename(fe_files[win.sel_file_idx], sel_name, sizeof(sel_name));
        FileType ftype = detect_file_type(fe_files[win.sel_file_idx]);

        // BUG-FE3 fix: only re-read the file from SFS when the selection or FS
        // tab changed (or the listing cache was invalidated).  Otherwise reuse
        // the cached bytes so we do not hit the disk on every animation frame.
        bool prev_stale = !fe_prev_valid
                       || fe_prev_cache_fs  != fs_type
                       || fe_prev_cache_idx != win.sel_file_idx;
        if (prev_stale) {
            fe_prev_len = 0;
            if (g_cb.read_file) {
                int got = g_cb.read_file(fs_type, sel_name,
                                         fe_prev_buf, sizeof(fe_prev_buf));
                if (got > 0) fe_prev_len = got;
            }
            fe_prev_cache_fs  = fs_type;
            fe_prev_cache_idx = win.sel_file_idx;
            fe_prev_valid     = true;
        }
        // All subsequent branches read from fe_prev_buf / fe_prev_len only.
        uint8_t* pbuf = fe_prev_buf;
        int      plen = fe_prev_len;

        int py = y + 8;

        // Preview header
        gfx.draw_text_transparent(preview_x + 8, py, "Preview: ", C_WIN_TEXT_SEC);
        gfx.draw_text_transparent(preview_x + 8 + 8*8, py, sel_name, C_ACCENT);
        py += 24;

        // File type label
        const char* type_label;
        switch (ftype) {
            case FT_DIR:   type_label = "Type: Directory"; break;
            case FT_TEXT:  type_label = "Type: Text File"; break;
            case FT_BMP:   type_label = "Type: Bitmap Image"; break;
            case FT_AUDIO: type_label = "Type: Audio File"; break;
            case FT_VIDEO: type_label = "Type: Video File"; break;
            default:       type_label = "Type: Unknown"; break;
        }
        gfx.draw_text_transparent(preview_x + 8, py, type_label, C_WIN_TEXT_SEC);
        py += 20;

        // Separator in preview
        gfx.draw_line(preview_x + 4, py, preview_x + preview_w - 4, py, C_WIN_BORDER);
        py += 8;

        // Content area
        int content_h = list_h - (py - y) - 8;

        if (ftype == FT_DIR) {
            // Directory preview - folder icon
            gfx.fill_rounded_rect(preview_x + 20, py + 10, 60, 45, 4, 0xFFD700);
            gfx.fill_rect(preview_x + 20, py + 10, 25, 8, 0xFFD700);
            gfx.draw_text_transparent(preview_x + 8, py + 65, "Directory contents", C_WIN_TEXT);
            gfx.draw_text_transparent(preview_x + 8, py + 83, "listed in file list ->", C_WIN_TEXT_SEC);
        }
        else if (ftype == FT_TEXT) {
            // Display cached text file content (read once on selection change).
            int bytes = plen;
            if (bytes > 0) {
                int term = bytes < (int)sizeof(fe_prev_buf) ? bytes : (int)sizeof(fe_prev_buf) - 1;
                pbuf[term] = 0;
                // Display text line by line
                char* tp = (char*)pbuf;
                int ty = py;
                int max_lines = content_h / 16;
                int tline = 0;
                while (*tp && tline < max_lines) {
                    // Extract one line
                    char tline_buf[81];
                    int ti = 0;
                    while (*tp && *tp != '\n' && *tp != '\r' && ti < 80) {
                        if (*tp >= 32 || *tp == '\t') tline_buf[ti++] = *tp;
                        tp++;
                    }
                    tline_buf[ti] = 0;
                    if (*tp == '\n') { tp++; if (*tp == '\r') tp++; }
                    else if (*tp == '\r') { tp++; if (*tp == '\n') tp++; }

                    gfx.draw_text_transparent(preview_x + 8, ty, tline_buf, C_WIN_TEXT);
                    ty += g_font_h;
                    tline++;
                }
                // Show byte count
                char info[64];
                strcpy_(info, "(");
                uint_to_str(bytes, info + strlen_(info));
                strcat_safe(info, " bytes)", sizeof(info));
                gfx.draw_text_transparent(preview_x + 8, y + list_h - 18, info, C_WIN_TEXT_SEC);
            } else {
                gfx.draw_text_transparent(preview_x + 8, py, "Unable to read file.", C_MEM_BAD);
                gfx.draw_text_transparent(preview_x + 8, py + 18, "(File system may not support reading)", C_WIN_TEXT_SEC);
            }
        }
        else if (ftype == FT_BMP) {
            // Render cached BMP (read once on selection change).
            int bytes = plen;
            if (bytes >= 54 && pbuf[0] == 'B' && pbuf[1] == 'M') {
                // Parse BMP header
                uint32_t data_offset = *(uint32_t*)(pbuf + 10);
                uint32_t img_width = *(uint32_t*)(pbuf + 18);
                uint32_t img_height = *(uint32_t*)(pbuf + 22);
                uint16_t bpp = *(uint16_t*)(pbuf + 28);

                // Display info
                char info[64];
                strcpy_(info, "Size: ");
                uint_to_str(img_width, info + strlen_(info));
                strcat_safe(info, "x", sizeof(info));
                uint_to_str(img_height, info + strlen_(info));
                strcat_safe(info, " ", sizeof(info));
                uint_to_str(bpp, info + strlen_(info));
                strcat_safe(info, "bpp", sizeof(info));
                gfx.draw_text_transparent(preview_x + 8, py, info, C_WIN_TEXT_SEC);
                py += 20;

                // Render BMP if it fits in our buffer and is 24/32bpp
                if ((bpp == 24 || bpp == 32) && data_offset < bytes && img_width > 0 && img_height > 0) {
                    int row_size = ((bpp * img_width + 31) / 32) * 4;
                    int max_render_w = preview_w - 16;
                    int max_render_h = content_h - 30;

                    // Calculate scaled dimensions (keep aspect ratio)
                    int render_w = img_width;
                    int render_h = img_height;
                    if (render_w > max_render_w) {
                        render_h = render_h * max_render_w / render_w;
                        render_w = max_render_w;
                    }
                    if (render_h > max_render_h) {
                        render_w = render_w * max_render_h / render_h;
                        render_h = max_render_h;
                    }
                    if (render_w < 1) render_w = 1;
                    if (render_h < 1) render_h = 1;

                    // Draw border around preview area
                    gfx.draw_line(preview_x + 8, py, preview_x + 8 + render_w + 1, py, C_WIN_BORDER);
                    gfx.draw_line(preview_x + 8, py + render_h + 1, preview_x + 8 + render_w + 1, py + render_h + 1, C_WIN_BORDER);
                    gfx.draw_line(preview_x + 8, py, preview_x + 8, py + render_h + 1, C_WIN_BORDER);
                    gfx.draw_line(preview_x + 8 + render_w + 1, py, preview_x + 8 + render_w + 1, py + render_h + 1, C_WIN_BORDER);

                    // Render pixels (BMP is stored bottom-up)
                    for (int dy = 0; dy < render_h; dy++) {
                        int src_y = img_height - 1 - (dy * img_height / render_h);
                        for (int dx = 0; dx < render_w; dx++) {
                            int src_x = dx * img_width / render_w;
                            int offset = data_offset + src_y * row_size + src_x * (bpp / 8);
                            if (offset + 2 < bytes) {
                                uint8_t b = pbuf[offset];
                                uint8_t g = pbuf[offset + 1];
                                uint8_t r = pbuf[offset + 2];
                                Color c = (r << 16) | (g << 8) | b;
                                gfx.put_pixel(preview_x + 9 + dx, py + 1 + dy, c);
                            }
                        }
                    }
                } else {
                    gfx.draw_text_transparent(preview_x + 8, py, "Unsupported BMP format", C_MEM_WARN);
                    gfx.draw_text_transparent(preview_x + 8, py + 18, "(only 24/32bpp supported)", C_WIN_TEXT_SEC);
                }
            } else {
                gfx.draw_text_transparent(preview_x + 8, py, "Unable to read BMP file.", C_MEM_BAD);
            }
        }
        else if (ftype == FT_AUDIO) {
            // Audio file preview - draw music note icon and info
            // Draw music note (circle + stem)
            int cx = preview_x + 40;
            int cy = py + 30;
            gfx.fill_rounded_rect(cx, cy + 15, 18, 14, 4, 0xAB47BC);
            gfx.fill_rect(cx + 14, cy, 4, 20, 0xAB47BC);
            gfx.fill_rect(cx + 14, cy, 14, 4, 0xAB47BC);

            gfx.draw_text_transparent(preview_x + 8, py + 60, "Audio file", C_WIN_TEXT);
            gfx.draw_text_transparent(preview_x + 8, py + 78, "Cannot play audio in", C_WIN_TEXT_SEC);
            gfx.draw_text_transparent(preview_x + 8, py + 94, "this environment.", C_WIN_TEXT_SEC);

            // Show file size from cached read (no per-frame disk I/O).
            {
                int ab = plen;
                if (ab > 0) {
                    // Check for WAV header
                    if (ab >= 12 && pbuf[0] == 'R' && pbuf[1] == 'I' && pbuf[2] == 'I' && pbuf[3] == 'F') {
                        gfx.draw_text_transparent(preview_x + 8, py + 114, "Format: WAV", C_MEM_GOOD);
                    }
                }
            }
        }
        else if (ftype == FT_VIDEO) {
            // Video file preview - draw film icon and info
            int cx = preview_x + 30;
            int cy = py + 20;
            // Film strip body
            gfx.fill_rect(cx, cy, 50, 36, 0xEF5350);
            // Perforations (top and bottom)
            for (int i = 0; i < 5; i++) {
                gfx.fill_rect(cx + 3 + i * 10, cy + 2, 6, 4, 0xFAFAFA);
                gfx.fill_rect(cx + 3 + i * 10, cy + 30, 6, 4, 0xFAFAFA);
            }
            // Play triangle in center
            int px2 = cx + 20, py2 = cy + 13;
            for (int r = 0; r < 5; r++) {
                for (int c = 0; c <= r; c++) {
                    gfx.put_pixel(px2 + c, py2 + r, COLOR_WHITE);
                }
            }

            gfx.draw_text_transparent(preview_x + 8, py + 65, "Video file", C_WIN_TEXT);
            gfx.draw_text_transparent(preview_x + 8, py + 83, "Cannot play video in", C_WIN_TEXT_SEC);
            gfx.draw_text_transparent(preview_x + 8, py + 99, "this environment.", C_WIN_TEXT_SEC);
        }
        else {
            // Unknown file type
            gfx.fill_rounded_rect(preview_x + 20, py + 10, 50, 40, 4, 0xBDBDBD);
            gfx.draw_text_transparent(preview_x + 35, py + 22, "?", C_WIN_TEXT_SEC);

            gfx.draw_text_transparent(preview_x + 8, py + 60, "Unknown file type", C_WIN_TEXT_SEC);

            // Show file size from cached read (no per-frame disk I/O).
            {
                int ub = plen;
                if (ub >= 0) {
                    char info[64];
                    strcpy_(info, "Size: >= ");
                    uint_to_str(ub, info + strlen_(info));
                    strcat_safe(info, " bytes", sizeof(info));
                    gfx.draw_text_transparent(preview_x + 8, py + 80, info, C_WIN_TEXT_SEC);
                }
            }
        }
    }

    // ---- Task Manager ----
    void draw_task_manager(int id, int x, int y, int w, int h) {
        Win11Window& win = windows[id];
        char buf[128];

        // ---- Search bar ----
        int search_h = 28;
        gfx.draw_search_bar(x, y, w - 180, search_h,
                            "Search name or PID",
                            win.tm_search, win.tm_search_len,
                            win.tm_search_focused);
        // Action buttons (right-aligned)
        int btn_w = 80;
        int btn_gap = 8;
        int bx = x + w - 180 + 8;
        draw_action_button(bx, y, btn_w, search_h, "End Task", false, win);
        bx += btn_w + btn_gap;
        draw_action_button(bx, y, btn_w, search_h, "Run New", false, win);
        y += search_h + 8;

        // ---- Summary bar (memory usage, CPU) ----
        int sum_h = 36;
        gfx.fill_rounded_rect(x, y, w, sum_h, 4, C_CARD_BG);
        gfx.draw_rounded_rect(x, y, w, sum_h, 4, C_CARD_BORDER);

        // Memory summary
        if (g_cb.get_total_mem_kb) {
            uint32_t total = g_cb.get_total_mem_kb();
            uint32_t total_p = g_cb.get_total_pages ? g_cb.get_total_pages() : 1;
            uint32_t used_p = g_cb.get_used_pages ? g_cb.get_used_pages() : 0;
            int pct = total_p > 0 ? (int)(used_p * 100 / total_p) : 0;

            // Memory label
            strcpy_(buf, "Memory: ");
            uint_to_str(pct, buf + strlen_(buf));
            strcat_safe(buf, "%", sizeof(buf));
            gfx.draw_text_transparent(x + 8, y + 4, buf, C_WIN_TEXT);

            // Mini progress bar
            int bar_w = 120;
            int bar_x = x + 8 + strlen_(buf) * g_font_w + 8;
            gfx.draw_progress(bar_x, y + 8, bar_w, 8, pct,
                              pct < 50 ? C_MEM_GOOD : (pct < 80 ? C_MEM_WARN : C_MEM_BAD));

            // RAM total
            strcpy_(buf, "RAM: ");
            uint_to_str(total / 1024, buf + strlen_(buf));
            strcat_safe(buf, " MB", sizeof(buf));
            gfx.draw_text_transparent(bar_x + bar_w + 8, y + 4, buf, C_WIN_TEXT_SEC);
        }

        // Process count
        {
            int proc_count = 0;
            for (int i = 0; i < window_count; i++) {
                if (windows[i].visible) proc_count++;
            }
            proc_count += 3; // Shell + Network + AI
            strcpy_(buf, "Processes: ");
            int_to_str(proc_count, buf + strlen_(buf));
            gfx.draw_text_transparent(x + w - strlen_(buf) * g_font_w - 12, y + 4, buf, C_WIN_TEXT_SEC);
        }
        y += sum_h + 8;

        // ---- Process table ----
        // Table headers
        const char* headers[] = {"Name", "Status", "CPU", "Memory", "Disk"};
        int col_w[] = {w - 280, 70, 60, 80, 60};
        int ncols = 5;
        int header_h = 24;

        gfx.draw_table_header(x, y, w, header_h, headers, col_w, ncols);
        y += header_h;

        // Process list
        int row_h = 20;
        int max_rows = (h - (y - (win.content_y() + 8))) / row_h;
        if (max_rows < 1) max_rows = 1;

        int row_idx = 0;

        // Build process list
        struct ProcEntry { const char* name; const char* status; int cpu; uint32_t mem_kb; int disk; Color icon_color; char letter; };
        ProcEntry procs[16];
        int nproc = 0;

        // Add window processes
        for (int i = 0; i < window_count && nproc < 16; i++) {
            if (!windows[i].visible) continue;
            procs[nproc].name = windows[i].title;
            procs[nproc].status = "Running";
            procs[nproc].cpu = i == active_window ? 5 : 1;
            procs[nproc].mem_kb = 50 + i * 30;
            procs[nproc].disk = 0;
            procs[nproc].icon_color = C_ACCENT;
            procs[nproc].letter = windows[i].title[0];
            nproc++;
        }

        // System processes
        if (nproc < 16) {
            procs[nproc].name = "NexOS Shell"; procs[nproc].status = "Running";
            procs[nproc].cpu = 2; procs[nproc].mem_kb = 120; procs[nproc].disk = 0;
            procs[nproc].icon_color = C_CAT_SYSTEM; procs[nproc].letter = 'S'; nproc++;
        }
        if (nproc < 16) {
            procs[nproc].name = "NE2000 Network"; procs[nproc].status = "Running";
            procs[nproc].cpu = 0; procs[nproc].mem_kb = 15; procs[nproc].disk = 0;
            procs[nproc].icon_color = C_CAT_NETWORK; procs[nproc].letter = 'N'; nproc++;
        }
        if (nproc < 16) {
            procs[nproc].name = "AI Engine"; procs[nproc].status = "Running";
            procs[nproc].cpu = 0; procs[nproc].mem_kb = 85; procs[nproc].disk = 0;
            procs[nproc].icon_color = C_CAT_PROGRAMS; procs[nproc].letter = 'A'; nproc++;
        }
        if (nproc < 16) {
            procs[nproc].name = "Desktop Window Mgr"; procs[nproc].status = "Running";
            procs[nproc].cpu = 1; procs[nproc].mem_kb = 95; procs[nproc].disk = 0;
            procs[nproc].icon_color = C_CAT_APPEARANCE; procs[nproc].letter = 'D'; nproc++;
        }

        // Draw process rows
        for (int i = 0; i < nproc && row_idx < max_rows; i++) {
            int ry = y + row_idx * row_h;
            bool hover = (mouse_x >= x && mouse_x < x + w &&
                          mouse_y >= ry && mouse_y < ry + row_h);
            bool selected = (win.tm_selected_proc == i);

            // Row background
            if (selected) {
                gfx.fill_rect(x, ry, w, row_h, C_TM_ROW_SELECTED);
            } else if (hover) {
                gfx.fill_rect(x, ry, w, row_h, C_TM_ROW_HOVER);
            }

            // Alternating row color
            if (!hover && !selected && (i % 2 == 1)) {
                gfx.fill_rect(x, ry, w, row_h, 0xF8F9FA);
            }

            // Icon (small circle)
            int icx = x + 12;
            int icy = ry + row_h / 2;
            gfx.fill_circle(icx, icy, 7, procs[i].icon_color);
            gfx.draw_char(icx - g_font_w/2, icy - g_font_h/2, procs[i].letter,
                          COLOR_WHITE, procs[i].icon_color);

            // Name
            gfx.draw_text_transparent(x + 26, ry + 2, procs[i].name, C_WIN_TEXT);

            // Status (column 2)
            int cx = x + col_w[0] + 4;
            gfx.draw_text_transparent(cx, ry + 2, procs[i].status, C_MEM_GOOD);

            // CPU (column 3 - right aligned)
            cx = x + col_w[0] + col_w[1];
            strcpy_(buf, "");
            int_to_str(procs[i].cpu, buf);
            strcat_safe(buf, "%", sizeof(buf));
            int cpu_tw = strlen_(buf) * g_font_w;
            Color cpu_color = procs[i].cpu > 10 ? C_MEM_BAD : (procs[i].cpu > 5 ? C_MEM_WARN : C_WIN_TEXT);
            gfx.draw_text_transparent(cx + col_w[2] - cpu_tw - 4, ry + 2, buf, cpu_color);

            // Memory (column 4 - right aligned)
            cx = x + col_w[0] + col_w[1] + col_w[2];
            strcpy_(buf, "");
            uint_to_str(procs[i].mem_kb, buf);
            strcat_safe(buf, " MB", sizeof(buf));
            int mem_tw = strlen_(buf) * g_font_w;
            gfx.draw_text_transparent(cx + col_w[3] - mem_tw - 4, ry + 2, buf, C_WIN_TEXT);

            // Disk (column 5 - right aligned)
            cx = x + col_w[0] + col_w[1] + col_w[2] + col_w[3];
            strcpy_(buf, "");
            int_to_str(procs[i].disk, buf);
            strcat_safe(buf, " MB/s", sizeof(buf));
            int disk_tw = strlen_(buf) * g_font_w;
            gfx.draw_text_transparent(cx + col_w[4] - disk_tw - 4, ry + 2, buf, C_WIN_TEXT_SEC);

            row_idx++;
        }

        // Separator line below table
        gfx.draw_line(x, y + row_idx * row_h, x + w, y + row_idx * row_h, C_WIN_BORDER);

        // Heap stats at the bottom
        y += row_idx * row_h + 8;
        if (g_cb.get_heap_alloc_bytes && y < win.y + win.h - 40) {
            uint32_t ha = g_cb.get_heap_alloc_bytes();
            uint32_t hf = g_cb.get_heap_free_bytes();
            strcpy_(buf, "Heap: ");
            uint_to_str(ha / 1024, buf + strlen_(buf));
            strcat_safe(buf, "KB / ", sizeof(buf));
            uint_to_str(hf / 1024, buf + strlen_(buf));
            strcat_safe(buf, "KB free", sizeof(buf));
            gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT_SEC);
        }
    }

    // ---- Memory Optimizer ----
    void draw_mem_optimizer(int id, int x, int y, int w, int h) {
        Win11Window& win = windows[id];
        gfx.draw_text_transparent(x, y, "Memory Optimizer", C_WIN_TEXT);
        y += 24;

        char buf[128];

        // Before optimization
        gfx.draw_text_transparent(x, y, "Current State", C_ACCENT);
        y += 20;
        gfx.draw_line(x, y, x + w, y, C_WIN_BORDER);
        y += 8;

        if (g_cb.get_total_pages) {
            uint32_t used = g_cb.get_used_pages();
            uint32_t total = g_cb.get_total_pages();
            int pct = total > 0 ? (int)(used * 100 / total) : 0;

            strcpy_(buf, "Page Usage: ");
            uint_to_str(pct, buf + strlen_(buf));
            strcat_safe(buf, "%  (", sizeof(buf));
            uint_to_str(used, buf + strlen_(buf));
            strcat_safe(buf, "/", sizeof(buf));
            uint_to_str(total, buf + strlen_(buf));
            strcat_safe(buf, " pages)", sizeof(buf));
            gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 22;

            gfx.draw_progress(x, y, w, 16, pct, pct < 50 ? C_MEM_GOOD : (pct < 80 ? C_MEM_WARN : C_MEM_BAD));
            y += 26;
        }

        if (g_cb.get_heap_alloc_bytes) {
            uint32_t ha = g_cb.get_heap_alloc_bytes();
            uint32_t hf = g_cb.get_heap_free_bytes();
            uint32_t total_h = ha + hf;
            int hpct = total_h > 0 ? (int)(ha * 100 / total_h) : 0;

            strcpy_(buf, "Heap Usage: ");
            uint_to_str(hpct, buf + strlen_(buf));
            strcat_safe(buf, "%  (", sizeof(buf));
            uint_to_str(ha/1024, buf + strlen_(buf));
            strcat_safe(buf, "KB/", sizeof(buf));
            uint_to_str(total_h/1024, buf + strlen_(buf));
            strcat_safe(buf, "KB)", sizeof(buf));
            gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT); y += 22;

            gfx.draw_progress(x, y, w, 16, hpct, C_ACCENT);
            y += 26;
        }

        // Optimize button
        draw_action_button(x, y, 160, 32, "Optimize Now", false, win);
        y += 42;

        // Results
        if (win.mem_optimized) {
            gfx.draw_text_transparent(x, y, "Optimization Complete!", C_MEM_GOOD);
            y += 22;

            if (win.mem_before_kb > 0) {
                strcpy_(buf, "Before: ");
                uint_to_str(win.mem_before_kb, buf + strlen_(buf));
                strcat_safe(buf, " KB used", sizeof(buf));
                gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT_SEC); y += 18;

                strcpy_(buf, "After:  ");
                uint_to_str(win.mem_after_kb, buf + strlen_(buf));
                strcat_safe(buf, " KB used", sizeof(buf));
                gfx.draw_text_transparent(x, y, buf, C_WIN_TEXT_SEC); y += 18;

                int saved = (int)win.mem_before_kb - (int)win.mem_after_kb;
                strcpy_(buf, "Saved:  ");
                if (saved > 0) uint_to_str((uint32_t)saved, buf + strlen_(buf));
                else strcpy_(buf + strlen_(buf), "0");
                strcat_safe(buf, " KB", sizeof(buf));
                gfx.draw_text_transparent(x, y, buf, C_MEM_GOOD);
            }
        }
    }

    // ---- Calculator ----
    void draw_calculator(int id, int x, int y, int w, int h) {
        Win11Window& win = windows[id];

        // Display
        gfx.fill_rounded_rect(x, y, w, 36, 6, 0x1A1A1A);
        char disp[24];
        int_to_str(win.calc_display, disp);
        int dw = strlen_(disp) * g_font_w;
        gfx.draw_text(x + w - dw - 8, y + 10, disp, COLOR_WHITE, 0x1A1A1A);
        y += 44;

        // Buttons: 7 8 9 +  4 5 6 -  1 2 3 *  0 = C /
        const char* labels[] = {"7","8","9","+","4","5","6","-","1","2","3","*","0","=","C","/"};
        int bw = (w - 20) / 4;
        int bh = 32;
        for (int i = 0; i < 16; i++) {
            int bx = x + (i % 4) * (bw + 4);
            int by = y + (i / 4) * (bh + 4);
            const char* lbl = labels[i];
            bool is_op = (lbl[0]=='+'||lbl[0]=='-'||lbl[0]=='*'||lbl[0]=='/'||lbl[0]=='=');
            bool is_clear = (lbl[0]=='C');
            Color bg = is_clear ? C_CLOSE_HOVER : (is_op ? C_ACCENT : C_BTN_BG);
            Color fg = is_clear ? COLOR_WHITE : (is_op ? COLOR_WHITE : C_BTN_TEXT);
            // Hover
            if (mouse_x >= bx && mouse_x < bx + bw && mouse_y >= by && mouse_y < by + bh) {
                bg = is_clear ? 0xFF3344 : (is_op ? C_ACCENT_DARK : C_BTN_HOVER);
            }
            gfx.fill_rounded_rect(bx, by, bw, bh, 4, bg);
            int lx = bx + (bw - g_font_w) / 2;
            int ly = by + (bh - g_font_h) / 2;
            gfx.draw_text(lx, ly, lbl, fg, bg);
        }
    }

    // ---- Terminal ----
    // Overflow-safe append: keep only the most recent output in term_buf.
    // When the buffer would overflow, evict the oldest whole line(s) so the
    // tail (newest content) is always retained -- this is what makes the
    // terminal auto-scroll to the latest output instead of freezing on the
    // oldest screenful.
    void term_append(Win11Window& w, const char* s) {
        if (!s) return;
        int cap = (int)sizeof(w.term_buf) - 2;
        int need = strlen_(s);
        while (w.term_len > 0 && w.term_len + need > cap) {
            // Drop the oldest whole line to make room for the new output.
            int drop = w.term_len;
            for (int i = 0; i < w.term_len; i++) {
                if (w.term_buf[i] == '\n') { drop = i + 1; break; }
            }
            // Leftward shift (dest < src) is safe with a simple copy.
            for (int i = drop; i < w.term_len; i++) w.term_buf[i - drop] = w.term_buf[i];
            w.term_len -= drop;
        }
        int room = cap - w.term_len;
        if (need > room) need = room;
        if (need > 0) { memcpy_(w.term_buf + w.term_len, s, need); w.term_len += need; }
        w.term_buf[w.term_len] = 0;
    }

    void draw_terminal(int id, int x, int y, int w, int h) {
        Win11Window& win = windows[id];
        // Terminal background (black)
        gfx.fill_rect(win.x + 1, win.content_y(), win.w - 2, win.content_h(), 0x0C0C0C);

        // Demo/recording mode: stream the agent's remote output into this REAL
        // terminal window instead of the (suppressed) remote-control overlay.
        if (g_remote_active && g_remote_to_terminal) {
            int ty = y;
            // Show the latest command (masked key) as the prompt, then the
            // streamed output lines (g_remote_out is a 14-line ring scrollback).
            if (g_remote_cmd[0]) {
                gfx.draw_text_transparent(x, ty, "> ", 0x00FF66);
                gfx.draw_text_utf8_transparent(x + 16, ty, g_remote_cmd, 0xCCCCCC);
                ty += g_font_h;
            }
            for (int k = 0; k < 14 && ty - y < win.content_h() - g_font_h; k++) {
                if (!g_remote_out[k][0]) continue;
                gfx.draw_text_utf8_transparent(x, ty, g_remote_out[k], 0xCCCCCC);
                ty += g_font_h;
            }
            // Blinking input caret (no live input in demo mode)
            gfx.fill_rect(x + 4, ty, 8, 16, 0xCCCCCC);
            return;
        }

        // Terminal output (UTF-8 aware), auto-scroll to the tail.
        // The view follows the newest output by default (term_scroll == 0);
        // scrolling the wheel up sets term_scroll > 0 to review history.
        int max_lines = h / g_font_h;
        int total = 0;
        for (int i = 0; i < win.term_len; i++)
            if (win.term_buf[i] == '\n') total++;
        int view_total = total + 1;                 // +1 for the live input line
        int maxscroll = (view_total > max_lines) ? (view_total - max_lines) : 0;
        if (win.term_scroll > maxscroll) win.term_scroll = maxscroll;
        if (win.term_scroll < 0) win.term_scroll = 0;
        int start_view = view_total - max_lines - win.term_scroll;
        if (start_view < 0) start_view = 0;
        int end_view = start_view + max_lines;       // exclusive upper bound

        // Render the visible output lines, then the live input line.
        const char* p = win.term_buf;
        int cur = 0, ty = y;
        while (*p && cur < total) {
            char t[200];
            int ti = 0;
            while (*p && *p != '\n' && ti < 199) t[ti++] = *p++;
            t[ti] = 0;
            if (*p == '\n') p++;
            if (cur >= start_view && cur < end_view) {
                gfx.draw_text_utf8_transparent(x, ty, t, 0xCCCCCC);
                ty += g_font_h;
            }
            cur++;
        }
        // Live input line (only when it falls inside the viewport).
        if (total < end_view) {
            gfx.draw_text_transparent(x, ty, "> ", 0x00FF66);
            gfx.draw_text_utf8_transparent(x + 16, ty, win.term_input, 0xCCCCCC);
            int cw = utf8_display_width(win.term_input);
            int cx = x + 16 + cw;
            gfx.fill_rect(cx, ty, 8, 16, 0xCCCCCC);
            ty += g_font_h;
        }

        // ---- IME candidate bar (drawn just above the input line, inside window) ----
        if (g_ime_active && g_ime_cand_count > 0) {
            int cy = ty - 20;     // ty = input-line y; place bar above it
            gfx.fill_rect(x, cy, w - 2, 24, 0x1E1E1E);
            // [pinyin]
            gfx.draw_text_transparent(x + 4, cy + 4, "[", 0x8888FF);
            gfx.draw_text_transparent(x + 12, cy + 4, g_ime_py, 0x8888FF);
            int ccx = x + 12 + g_ime_len * 8 + 14;
            for (int i = 0; i < g_ime_cand_count; i++) {
                char num[2]; num[0] = '1' + i; num[1] = 0;
                gfx.draw_text_transparent(ccx, cy + 4, num, 0xFFCC00);
                gfx.draw_cjk_transparent(ccx + 10, cy + 3, (uint32_t)g_ime_cands[i], 0xFFFFFF);
                ccx += 34;
            }
        }
    }

    // ---- About ----
    void draw_about(int id, int x, int y, int w, int h) {
        gfx.draw_text_transparent(x, y, "About NexOS", C_WIN_TEXT);
        y += 28;

        gfx.draw_text_transparent(x, y, "NexOS v2.0", C_ACCENT); y += 20;
        gfx.draw_text_transparent(x, y, "Win11-style GUI Desktop", C_WIN_TEXT_SEC); y += 20;

        gfx.draw_text_transparent(x, y, "Features:", C_WIN_TEXT); y += 20;
        gfx.draw_text_transparent(x, y, "  - 32-bit protected-mode kernel", C_WIN_TEXT_SEC); y += g_font_h;
        gfx.draw_text_transparent(x, y, "  - VBE framebuffer GUI", C_WIN_TEXT_SEC); y += g_font_h;
        gfx.draw_text_transparent(x, y, "  - MKFS/SFS/FAT32 support", C_WIN_TEXT_SEC); y += g_font_h;
        gfx.draw_text_transparent(x, y, "  - AI engine (Markov+GPT)", C_WIN_TEXT_SEC); y += g_font_h;
        gfx.draw_text_transparent(x, y, "  - NE2000 networking", C_WIN_TEXT_SEC); y += g_font_h;
        gfx.draw_text_transparent(x, y, "  - Memory optimization", C_WIN_TEXT_SEC); y += g_font_h;
        gfx.draw_text_transparent(x, y, "  - Control Panel", C_WIN_TEXT_SEC); y += g_font_h;
        gfx.draw_text_transparent(x, y, "  - File Explorer", C_WIN_TEXT_SEC); y += g_font_h;
        gfx.draw_text_transparent(x, y, "  - Task Manager", C_WIN_TEXT_SEC); y += g_font_h;
        gfx.draw_text_transparent(x, y, "  - Calculator", C_WIN_TEXT_SEC); y += g_font_h;

        y += 8;
        if (g_cb.is_64bit) {
            char buf[64];
            strcpy_(buf, "Mode: ");
            strcat_safe(buf, g_cb.is_64bit() ? "64-bit Long Mode" : "32-bit Protected Mode", sizeof(buf));
            gfx.draw_text_transparent(x, y, buf, C_MEM_GOOD);
            y += g_font_h;
        }
    }


        void draw_browser(int id, int x, int y, int w, int h) {
        browser::draw(gfx, id, windows[id], x, y, w, h, mouse_x, mouse_y);
    }

    // ---- Shared IME candidate / pre-edit bar -------------------------
    // Managed text controls publish their caret position through
    // Host.SetImeAnchor(), so the bar can sit directly above the focused
    // field.  Its width now fits the actual pinyin + candidates instead of
    // spanning the whole screen, which is what makes left-alignment with an
    // input box possible.
    int ime_bar_width() const {
        int bw = 16 + g_ime_len * 8 + 14 + g_ime_cand_count * 34 + 12;
        if (bw < 120) bw = 120;
        if (bw > gfx.width - 16) bw = gfx.width - 16;
        return bw;
    }

    void draw_ime_bar(int bx, int by, int bw) {
        if (!g_ime_active || g_ime_cand_count <= 0) return;
        gfx.fill_rounded_rect(bx, by, bw, 28, 6, 0x1E1E1E);
        gfx.draw_rounded_rect(bx, by, bw, 28, 6, 0x3A3A3A);
        // [pinyin]
        gfx.draw_text_transparent(bx + 8, by + 6, "[", 0x8888FF);
        gfx.draw_text_transparent(bx + 16, by + 6, g_ime_py, 0x8888FF);
        int ccx = bx + 16 + g_ime_len * 8 + 14;
        for (int i = 0; i < g_ime_cand_count; i++) {
            char num[2]; num[0] = '1' + i; num[1] = 0;
            gfx.draw_text_transparent(ccx, by + 6, num, 0xFFCC00);
            gfx.draw_cjk_transparent(ccx + 10, by + 5, (uint32_t)g_ime_cands[i], 0xFFFFFF);
            ccx += 34;
        }
    }


    // ---- Helper: AI Agent panel button geometry (shared with click handler) ----
    void agent_rects(int x, int y, int w, int h, int idx,
                    int& bx, int& by, int& bw, int& bh) const {
        int headH = 22, pad = 8;
        int out_y = y + headH + 4;
        int out_h = h - headH - 4 - 92;          // bottom strip reserved
        if (out_h < 40) out_h = 40;
        int bww = (w - pad * 5) / 4;
        bx = x + pad + idx * (bww + pad);
        by = out_y + out_h + 6;
        bw = bww; bh = 26;
    }

    // ---- AI Agent output panel ----
    // Renders the agent's activity trace (plan -> tool -> result), an input
    // box, and Run / Cloud / Abort / Clear buttons.  The trace is fed by
    // agent_trace_get() (ai_engine.cpp) so the panel shows exactly what the
    // agent did, not just the final answer.
    void draw_agent(int id, int x, int y, int w, int h) {
        Win11Window& win = windows[id];
        int pad = 8, headH = 22;
        // Header
        gfx.draw_text(x, y, "AI Agent  -  plan / tools / cloud", C_BTN_TEXT, COLOR_WHITE);
        int out_y = y + headH + 4;
        int out_h = h - headH - 4 - 92;
        if (out_h < 40) out_h = 40;

        // Output (trace) area
        gfx.fill_rect(x, out_y, w, out_h, 0x0E0E16);
        gfx.draw_rounded_rect(x, out_y, w, out_h, 4, C_BTN_BORDER);
        static char trace[4096];
        agent_trace_get(trace, (int)sizeof(trace));
        // Count lines, then show the last `maxl` that fit (scroll to bottom).
        int nlines = 1;
        for (int i = 0; trace[i]; i++) if (trace[i] == '\n') nlines++;
        const int lh = 16;
        int maxl = out_h / lh;
        int first = (nlines > maxl) ? nlines - maxl : 0;
        int li = 0, ly = out_y + 4;
        const char* p = trace;
        int maxchars = (w - 12) / g_font_w;
        while (*p) {
            if (li < first) {
                while (*p && *p != '\n') p++;
                if (*p == '\n') p++;
                li++;
                continue;
            }
            char line[160]; int lc = 0;
            while (*p && *p != '\n' && lc < maxchars && lc < 159) line[lc++] = *p++;
            line[lc] = 0;
            gfx.draw_text(x + 6, ly, line, COLOR_WHITE, 0x0E0E16);
            if (*p == '\n') p++;
            li++; ly += lh;
            if (ly > out_y + out_h - lh) break;
        }

        // Buttons row (geometry mirrored in handle_app_click via agent_rects)
        int by = out_y + out_h + 6;
        int bw = (w - pad * 5) / 4;
        draw_action_button(x + pad + 0 * (bw + pad), by, bw, 26, "Run", false, win);
        draw_action_button(x + pad + 1 * (bw + pad), by, bw, 26,
                          win.agent_cloud ? "Cloud:ON" : "Cloud:OFF", win.agent_cloud, win);
        draw_action_button(x + pad + 2 * (bw + pad), by, bw, 26, "Abort", false, win);
        draw_action_button(x + pad + 3 * (bw + pad), by, bw, 26, "Clear", false, win);

        // Input box
        int iy = by + 26 + 6;
        gfx.fill_rect(x, iy, w, 24, 0x0A0A12);
        gfx.draw_rounded_rect(x, iy, w, 24, 4, C_BTN_BORDER);
        gfx.draw_text(x + 6, iy + 5, win.term_input, C_BTN_TEXT, 0x0A0A12);
        // Solid caret at end of input
        int cw = utf8_display_width(win.term_input) * g_font_w;
        gfx.draw_rect(x + 6 + cw, iy + 4, 2, 16, COLOR_WHITE);
        // Hint
        gfx.draw_text(x, iy + 28,
                      "!cmd=shell   goal=agent   plugin:/shell:=tools",
                      C_BTN_TEXT, COLOR_WHITE);
    }


    // Submit the agent panel input.  A leading '!' runs a NexOS shell command
    // through the kernel shell (g_cb.exec_command captures the output); any
    // other text is a goal handed to agent_dispatch(), which uses the cloud
    // pipeline when the Cloud toggle is on, otherwise the local ReAct agent
    // (which may in turn call plugins / Linux commands).  All activity lands in
    // the shared trace the panel renders.
    void gui_agent_submit(Win11Window& win) {
        if (win.term_input_len <= 0) return;
        char goal[256]; int n = 0;
        for (int i = 0; i < win.term_input_len && n < 255; i++) goal[n++] = win.term_input[i];
        goal[n] = 0;
        win.term_input_len = 0; win.term_input[0] = 0;
        if (goal[0] == '!') {
            const char* cmd = goal + 1;
            while (*cmd == ' ') cmd++;
            agent_trace_log("shell", cmd);
            static char out[2048];
            if (g_cb.exec_command) g_cb.exec_command(cmd, out, (int)sizeof(out));
            else { out[0] = 0; }
            agent_trace_log("out", out[0] ? out : "(no output)");
        } else {
            static char out[6000];
            agent_dispatch(goal, out, (int)sizeof(out), win.agent_cloud ? 1 : 0);
        }
    }


    // ---- Helper: draw an action button ----
    void draw_action_button(int x, int y, int w, int h, const char* label,
                            bool pressed, Win11Window& win) {
        bool hover = (mouse_x >= x && mouse_x < x + w &&
                     mouse_y >= y && mouse_y < y + h);
        Color bg = pressed ? C_BTN_PRESSED : (hover ? C_BTN_HOVER : C_BTN_BG);
        gfx.fill_rounded_rect(x, y, w, h, 4, bg);
        gfx.draw_rounded_rect(x, y, w, h, 4, C_BTN_BORDER);
        int lw = strlen_(label) * g_font_w;
        gfx.draw_text(x + (w - lw) / 2, y + (h - g_font_h) / 2, label, C_BTN_TEXT, bg);
    }

    // Bit i set == a window of managed Kind i is on screen.  The C#
    // taskbar turns those into running-app indicators.
    uint32_t running_mask() const {
        uint32_t m = 0;
        for (int i = 0; i < window_count; i++) {
            if (!windows[i].visible) continue;
            if (windows[i].app == APP_START_MENU) continue;   // not a running app
            int k = managed_kind_for(windows[i].launch_kind);
            if (k >= 0 && k < 32) m |= (1u << k);
        }
        return m;
    }

    // ---- Animation (Phase 2 visual polish) ----
    // Duration, open/close slide distance, and the nominal frame step
    // (~60 fps).  ANIM_STALL_MAX is the deadlock escape hatch: if the TSC
    // pacing never lets a frame through, force one anyway rather than
    // stranding a window mid-animation (which would wedge every click,
    // because close/minimise are no-ops while anim_state != 0).
    enum { ANIM_MS = 160, ANIM_SLIDE = 12, ANIM_STEP_MS = 16,
           ANIM_STALL_MAX = 100000 };

    static uint32_t rdtsc32() {
        uint32_t lo;
        __asm__ volatile("rdtsc" : "=a"(lo) : : "edx");
        return lo;
    }

    // Derive TSC ticks per millisecond from PIT channel 2 (mode 0, one-shot).
    // Channel 2 drives the PC speaker and is otherwise unused, so borrowing
    // it is safe.  The result is only a *pacing hint*: on any doubt we leave
    // anim_tsc_per_ms at 0 and animate_frame() paces by main-loop pass
    // instead.  A wrong value here used to strand windows mid-animation for
    // seconds, so the sanity check is deliberately strict.
    // ---- TSC rate: measurement and cross-check (x86_64 only) -------------
    // A 10 ms PIT one-shot plus two rdtsc reads gives ticks/ms.  Under load
    // (several QEMU guests on one vCPU) the guest is preempted mid-window, the
    // PIT and the TSC stop advancing together, and the derived rate comes out
    // INFLATED: measured 5.3-5.6M with two guests, 7.28M with more, against
    // 3,792,888 / 3,792,905 / 3,792,924 when idle (spread 0.001%).  Every
    // "[TIM] ... us=" value is divided by this rate, so an inflated rate makes
    // every reported duration smaller than reality, with nothing to show it.
    //
    // Sampling 3x and keeping the SMALLEST works because the contamination is
    // one-directional.  Returns 0 if the PIT never fires.
#if defined(__x86_64__)
    uint32_t sample_tsc_per_ms(uint32_t* out_worst) {
        const uint16_t count = 11932;        // 1.193182 MHz * 10 ms
        uint32_t best = 0, worst = 0;
        for (int sample = 0; sample < 3; sample++) {
            uint8_t pc = inb(0x61);
            outb(0x61, (uint8_t)(pc & ~0x03));   // speaker off, gate LOW (stop)
            outb(0x43, 0xB0);                    // ch2, lo/hi byte, mode 0, binary
            outb(0x42, (uint8_t)(count & 0xFF));
            outb(0x42, (uint8_t)(count >> 8));
            outb(0x61, (uint8_t)((pc & ~0x02) | 0x01));   // gate HIGH -> counting
            uint32_t t0 = rdtsc32();
            uint32_t guard = 0;
            bool done = false;
            while (guard++ < 2000000u) {
                if (inb(0x61) & 0x20) { done = true; break; }
            }
            uint32_t t1 = rdtsc32();
            outb(0x61, pc);                      // restore original state
            if (!done) return 0;
            uint32_t one = (t1 - t0) / 10;
            if (best == 0 || one < best) best = one;
            if (one > worst) worst = one;
        }
        if (out_worst) *out_worst = worst;
        return best;
    }

    // Second opinion, taken late in boot.  If the rate measured now disagrees
    // with the one the boot timings were derived from by more than 20%, that
    // earlier reading was taken under load and every us= figure is suspect --
    // so drop to cycles-only rather than keep publishing wrong microseconds.
    // This catches the case a within-run spread check cannot: load that is
    // evenly spread makes all three samples agree, just at the wrong value.
    void verify_tsc_rate() {
        if (anim_tsc_per_ms <= 0) return;         // already rejected / absent
        uint32_t first = (uint32_t)anim_tsc_per_ms;
        uint32_t second = sample_tsc_per_ms(0);
        if (second == 0) return;                  // PIT unavailable now; keep first
        uint32_t d = (second > first) ? (second - first) : (first - second);
        if ((uint64_t)d * 100u > (uint64_t)first * 20u) {
            char b[16];
            uint_to_str(first, b);
            serial_puts("[ANIM] WARN: TSC rate unstable (boot ");
            serial_puts(b);
            uint_to_str(second, b);
            serial_puts(" vs now ");
            serial_puts(b);
            serial_puts(" tsc/ms); [TIM] us= disabled, cycles only\n");
            anim_tsc_per_ms = 0;
            g_tim_tsc_per_ms = 0;                 // makes tim_mark() print cycles only
        }
    }
#endif

    void calibrate_tsc() {
        anim_tsc_per_ms = 0;
#if defined(__x86_64__)
        uint32_t worst = 0;
        uint32_t per_ms = sample_tsc_per_ms(&worst);
        if (per_ms == 0) {
            serial_puts("[ANIM] PIT ch2 never fired; pacing by frame\n");
            return;
        }
#else
        const uint16_t count = 11932;        // 1.193182 MHz * 10 ms
        uint8_t pc = inb(0x61);
        outb(0x61, (uint8_t)(pc & ~0x03));   // speaker off, gate LOW (stop)
        outb(0x43, 0xB0);                    // ch2, lo/hi byte, mode 0, binary
        outb(0x42, (uint8_t)(count & 0xFF));
        outb(0x42, (uint8_t)(count >> 8));
        outb(0x61, (uint8_t)((pc & ~0x02) | 0x01));   // gate HIGH -> counting
        uint32_t t0 = rdtsc32();
        uint32_t guard = 0;
        bool done = false;
        // Bit 5 of port 0x61 mirrors channel 2's OUT line: low while
        // counting, high at terminal count.
        while (guard++ < 2000000u) {
            if (inb(0x61) & 0x20) { done = true; break; }
        }
        uint32_t t1 = rdtsc32();
        outb(0x61, pc);                      // restore original state
        if (!done) {
            serial_puts("[ANIM] PIT ch2 never fired; pacing by frame\n");
            return;
        }
        uint32_t per_ms = (t1 - t0) / 10;
#endif
        char b[16];
        // 1.0 .. 4.2 GHz.  Clean readings on this machine are 3.79M with a
        // 0.001% spread, so 4.2M is +10.8% headroom -- and it now rejects the
        // 5.3-5.6M mild contamination that the old 10 GHz ceiling let through.
        if (per_ms < 1000000u || per_ms > 4200000u) {
            uint_to_str(per_ms, b);
            serial_puts("[ANIM] TSC calibration rejected ("); serial_puts(b);
            serial_puts(" tsc/ms); timing by cycles only\n");
            return;
        }
#if defined(__x86_64__)
        if (worst > per_ms * 2u) {
            uint_to_str(worst, b);
            serial_puts("[ANIM] WARN: TSC samples unstable under load (max ");
            serial_puts(b);
            serial_puts(" vs min ");
            uint_to_str(per_ms, b);
            serial_puts(b);
            serial_puts(" tsc/ms); durations may be unreliable -- re-run serially\n");
        }
#endif
        anim_tsc_per_ms = (int)per_ms;
        telem_set_ticks_per_ms((uint64_t)per_ms);
        anim_ms_scale   = 0xFFFFFFFFu / per_ms;
        uint_to_str(per_ms, b);
        serial_puts("[ANIM] TSC "); serial_puts(b); serial_puts(" ticks/ms\n");
    }

    bool any_animating() {
        for (int i = 0; i < window_count; i++)
            if (windows[i].anim_state != 0) return true;
        return false;
    }

    void finish_close(int id) {
        if (windows[id].app == APP_START_MENU) return;   // Start menu is not a closable window
        if (windows[id].app == APP_WIN32 && windows[id].w32_index >= 0) {
            win32_window_close(windows[id].w32_index);
            windows[id].w32_index = -1;
        }
        if (windows[id].app == APP_MANAGED && windows[id].managed_app >= 0) {
            mforms_close(windows[id].managed_app);
            windows[id].managed_app = -1;
        }
        if (windows[id].app == APP_LINUX_GUEST) {
            // Closing the Linux Guest window tears down the backend session AND
            // the nested Linux VM (mirrors WSL2: close the distro window -> stop).
            lg_shutdown();
        }
        if (windows[id].cbmp) { kfree(windows[id].cbmp); windows[id].cbmp = nullptr; }
        windows[id].cbw = 0; windows[id].cbh = 0; windows[id].cvalid = false;
        windows[id].visible = false;
        if (active_window == id) {
            active_window = -1;
            for (int i = window_count - 1; i >= 0; i--)
                if (windows[i].visible) { windows[i].active = true; active_window = i; break; }
        }
    }

    void step_animations(int dt) {
        for (int i = 0; i < window_count; i++) {
            Win11Window& w = windows[i];
            if (w.anim_state == 0) continue;
            w.anim_p += (dt * 1000) / ANIM_MS;
            if (w.anim_p >= 1000) {
                w.anim_p = 1000;
                if (w.anim_state == 1)       w.anim_state = 0;              // opening done
                else if (w.anim_state == 2) { finish_close(i); w.anim_state = 0; } // closing done
                else if (w.anim_state == 3) { // minimizing done
                    w.minimized = true; w.anim_state = 0;
                    if (active_window == i) {
                        active_window = -1;
                        for (int k = window_count - 1; k >= 0; k--)
                            if (windows[k].visible && !windows[k].minimized) {
                                windows[k].active = true; active_window = k; break;
                            }
                    }
                } // minimizing done
                else if (w.anim_state == 4)  w.anim_state = 0;              // restoring done
            }
        }
    }

    void animate_frame() {
        bool now = any_animating();
        // anim_active_prev makes sure the frame that *ends* an animation
        // (window fully open / gone) is still painted once.
        if (!now && !anim_active_prev) return;

        int dt;
        if (anim_tsc_per_ms > 0) {
            uint32_t t  = rdtsc32();
            uint32_t el = t - last_anim_tsc;   // wraps correctly modulo 2^32
            dt = (int)(el / (uint32_t)anim_tsc_per_ms);
            if (now && dt < ANIM_STEP_MS) {
                // Throttle to ~60 fps -- but never spin here forever.
                if (++anim_stall < ANIM_STALL_MAX) return;
                dt = ANIM_STEP_MS;
            }
            anim_stall = 0;
            last_anim_tsc = t;
        } else {
            dt = ANIM_STEP_MS;                 // no usable clock: one step per pass
        }
        if (dt < 1)  dt = 1;
        if (dt > 64) dt = 64;                  // don't teleport after a long stall
        step_animations(dt);
        render_all();
        anim_active_prev = any_animating();
    }

    // ---- CPU load sampling (lightweight, measurement-only) ----------------
    // ---- Smooth easing curves (涓濇粦鍔ㄧ敾) --------------------------------
    // p is 0..1000 (per-mille); returns eased 0..1000.  Cubic easing removes
    // the robotic constant-speed feel of the old linear ramp.
    // All math stays in int32: 1000^3 = 1e9 < INT32_MAX, so no 64-bit helpers.
    // Precomputed easing tables: 1001 samples for p in [0,1000].  Generated once
    // (guarded by g_ease_inited -- a plain flag, NOT a C++ magic-static, so it
    // links cleanly in the freestanding -nostdlib kernel) and then looked up in
    // O(1).  The math is identical to the original integer cubic, so animation is
    // visually unchanged; we just skip the per-call multiply/divide per frame.
    // g_ease_out / g_ease_inout / g_ease_inited are declared at file scope
    // (inside this anonymous namespace, just above struct Win11Desktop) -- a
    // class-static non-const member may not be initialised in-class, so they
    // live at namespace scope like the BAYER4 matrix / g_pixel_* below.
    static void ease_init(void) {
        if (g_ease_inited) return;
        for (int p = 0; p <= 1000; p++) {
            if (p <= 0)          { g_ease_out[p] = 0;    g_ease_inout[p] = 0; }
            else if (p >= 1000)   { g_ease_out[p] = 1000; g_ease_inout[p] = 1000; }
            else {
                int u = 1000 - p;
                g_ease_out[p]   = 1000 - (u * u * u) / 1000000;
                g_ease_inout[p] = (p < 500) ? 4 * ((p * p * p) / 1000000)
                                            : 1000 - 4 * ((u * u * u) / 1000000);
            }
        }
        g_ease_inited = true;
    }
    static int ease_out_cubic(int p) {
        if (p <= 0) return 0;
        if (p >= 1000) return 1000;
        if (!g_ease_inited) ease_init();
        return g_ease_out[p];
    }
    static int ease_in_out_cubic(int p) {
        if (p <= 0) return 0;
        if (p >= 1000) return 1000;
        if (!g_ease_inited) ease_init();
        return g_ease_inout[p];
    }

    void draw_window_animated(int id) {
        Win11Window& w = windows[id];
        int rx = w.x, ry = w.y, rw = w.w, rh = w.h, alpha = 255;
        int ty = gfx.height - 48; // top of taskbar
        if (w.anim_state == 1 || w.anim_state == 2) {
            int a = (w.anim_state == 1) ? ease_out_cubic(w.anim_p)
                                        : (1000 - ease_in_out_cubic(w.anim_p));
            alpha = (a * 255) / 1000;
            ry = w.y + ((1000 - a) * ANIM_SLIDE) / 1000;
        } else if (w.anim_state == 3) { // minimize: collapse toward taskbar
            int p = ease_in_out_cubic(w.anim_p);
            ry = w.y + ((ty - w.y) * p) / 1000;
            rh = w.h - (w.h * 900 * p) / 10000;
            rw = w.w - (w.w * 700 * p) / 10000;
            rx = w.x + (w.w - rw) / 2;
            alpha = 255 - (p * 180) / 1000;
        } else if (w.anim_state == 4) { // restore: expand from taskbar
            int p = ease_out_cubic(w.anim_p);
            ry = ty + ((w.y - ty) * p) / 1000;
            rh = w.h - (w.h * 900 * (1000 - p)) / 10000;
            rw = w.w - (w.w * 700 * (1000 - p)) / 10000;
            rx = w.x + (w.w - rw) / 2;
            alpha = 75 + (p * 180) / 1000;
        }
        draw_window(id, rx, ry, rw, rh, alpha);
    }

    // ---- Win32 TrackPopupMenu rendering / hit-testing ----------------
    // The active menu's screen rect.  Shared by draw and hit so they can
    // never disagree.  Returns false when no menu session is active.
    bool w32_popup_rect(int* x, int* y, int* w, int* h) {
        int px, py; uint32_t hw;
        if (!win32_menu_active(&px, &py, &hw)) return false;
        const int item_h = 28, pad_y = 6, pad_x = 14;
        int n = win32_menu_item_count();
        if (n <= 0) return false;
        int mw = 150;
        for (int i = 0; i < n; i++) {
            if (win32_menu_item_flags(i) & 0x800) continue;   // separator
            int len = 0;
            const char* s = win32_menu_item_text(i);
            while (s && s[len]) len++;
            int tw = len * 8 + 2 * pad_x;
            if (tw > mw) mw = tw;
        }
        int mh = n * item_h + pad_y * 2;
        if (px + mw > gfx.width)  px = gfx.width - mw - 4;
        if (px < 4) px = 4;
        if (py + mh > gfx.height) py = gfx.height - mh - 4;
        if (py < 4) py = 4;
        if (x) *x = px; if (y) *y = py; if (w) *w = mw; if (h) *h = mh;
        return true;
    }

    // ---- native File Explorer context menu / properties dialog -------
    // The managed Popup only covers desktop/taskbar menus; the native
    // File Explorer window (APP_FILE_EXPLORER) renders its own small menu
    // right here in gui.cpp because its right-click never reaches the
    // managed shell (managed_app == -1).
    struct {
        int win;                    // owning window id, -1 = closed
        int x, y, w, h;             // menu box (screen)
        int sel;                    // selected file row when opened
        int fs;                     // fs type at open (0..2)
        char name[64];              // selected file name
    } fe_menu;
    int fe_info;                    // 1 = properties dialog open
    char fe_info_name[64], fe_info_ty[32], fe_info_fs[24];
    char fe_files[64][64];          // file list parsed by draw_file_explorer
    int  fe_file_count;
    // BUG-B1 fix: cache the directory listing so we don't re-read the disk
    // on every frame (draw_file_explorer runs inside render_all, which is
    // invoked on every mouse move / hover / animation frame).  The list is
    // only re-fetched when the FS tab changes or an explicit refresh/modify
    // invalidates it.
    int  fe_cache_fs   = -1;         // fs type the cache currently holds (-1 = stale)
    bool fe_cache_valid = false;

    // BUG-FE3 fix: the preview pane used to call g_cb.read_file() EVERY frame
    // for the selected file (text body, BMP pixels, audio/unknown size probe).
    // draw_file_explorer runs inside render_all(), i.e. on every mouse move /
    // hover / animation frame, so that was a per-frame disk read storm -- the
    // same class of stall as BUG-B1 but on the preview side.  Cache the read
    // result and only re-read when the selected file (index) or FS tab changes,
    // or when an explicit refresh / modify invalidates the listing.
    int   fe_prev_cache_fs  = -1;    // fs type whose preview is cached
    int   fe_prev_cache_idx = -1;    // selected file index whose preview is cached
    uint8_t fe_prev_buf[8192];       // cached file bytes (text / BMP / probe)
    int   fe_prev_len       = 0;     // bytes currently cached (0 = no cache)
    bool  fe_prev_valid     = false;

    void fe_menu_close() {
        bool was_open = fe_menu.win >= 0 || fe_info;
        fe_menu.win = -1;
        fe_info = 0;
        if (was_open) {
            // FIX(P1-4): repaint the desktop and windows beneath the closed popup.
            g_desk_needs_full = true;
        }
    }

    // Open the context menu for the File Explorer window `id`.  The list
    // row under (mx,my) becomes the selected file (mirrors the left-click
    // hit-test in handle_mouse_down_left).
    void fe_menu_open(int id, int mx, int my) {
        Win11Window& win = windows[id];
        fe_menu_close();
        fe_menu.win = id;
        fe_menu.x = mx; fe_menu.y = my;
        fe_menu.w = 190;
        fe_menu.h = 4 * 30 + 12;             // Properties/Refresh/New folder/Delete
        if (fe_menu.x + fe_menu.w > gfx.width) fe_menu.x = gfx.width - fe_menu.w - 4;
        if (fe_menu.y + fe_menu.h > gfx.height) fe_menu.y = gfx.height - fe_menu.h - 4;
        if (fe_menu.x < 4) fe_menu.x = 4;
        if (fe_menu.y < 4) fe_menu.y = 4;
        fe_menu.fs = win.selected_item;      // 0=MKFS,1=SFS,2=FAT32
        // Hit-test the file list row (same geometry as draw_file_explorer
        // and the left-click handler).
        int x = win.x, y = win.content_y();
        int list_w = 220;
        int list_start_y = y + 24 + 30 + 4;
        int list_h = win.h - TITLE_BAR_H - 16 - (list_start_y - y);
        fe_menu.sel = -1;
        fe_menu.name[0] = 0;
        if (mx >= x && mx < x + list_w && my >= list_start_y &&
            my < list_start_y + list_h) {
            int line = (my - list_start_y - 4) / 18;
            if (line >= 0 && line < fe_file_count) {
                fe_menu.sel = line;
                extract_filename(fe_files[line], fe_menu.name, sizeof(fe_menu.name));
                win.sel_file_idx = line;
            }
        } else {
            fe_menu.sel = -1;
        }
    }

    int fe_menu_hit(int mx, int my) {
        if (mx < fe_menu.x || mx >= fe_menu.x + fe_menu.w ||
            my < fe_menu.y || my >= fe_menu.y + fe_menu.h) return -1;
        return (my - fe_menu.y - 6) / 30;
    }

    void fe_menu_paint() {
        if (fe_menu.win < 0) return;
        gfx.fill_rounded_rect(fe_menu.x, fe_menu.y, fe_menu.w, fe_menu.h, 8, 0xF7F9FC);
        gfx.draw_rounded_rect(fe_menu.x, fe_menu.y, fe_menu.w, fe_menu.h, 8, 0xD5DDE8);
        const char* items[4] = { "Properties", "Refresh", "New folder", "Delete" };
        for (int i = 0; i < 4; i++) {
            int iy = fe_menu.y + 6 + i * 30;
            bool hover = (mouse_x >= fe_menu.x && mouse_x < fe_menu.x + fe_menu.w &&
                          mouse_y >= iy && mouse_y < iy + 30);
            if (hover) gfx.fill_rounded_rect(fe_menu.x + 4, iy + 1, fe_menu.w - 8, 28, 4, 0xE7EEF8);
            gfx.draw_text_transparent(fe_menu.x + 14, iy + 7, items[i],
                                      i == 3 ? 0xC42B1C : 0x1B1B1B);
        }
    }

    void fe_info_paint() {
        if (!fe_info) return;
        int w = 360, h = 168;
        int x = (gfx.width - w) / 2, y = (gfx.height - h) / 2 - 40;
        gfx.fill_rounded_rect(x, y, w, h, 10, 0xF7F9FC);
        gfx.draw_rounded_rect(x, y, w, h, 10, 0xD5DDE8);
        gfx.draw_text_transparent(x + 16, y + 12, "Properties", 0x0078D4);
        gfx.draw_line(x + 12, y + 32, x + w - 12, y + 32, 0xD5DDE8);
        gfx.draw_text_transparent(x + 16, y + 44, fe_info_name, 0x1B1B1B);
        gfx.draw_text_transparent(x + 16, y + 66, fe_info_ty, 0x1B1B1B);
        gfx.draw_text_transparent(x + 16, y + 88, fe_info_fs, 0x1B1B1B);
        // Close button
        int bw = 80, bh = 28, bx = x + w - bw - 14, by = y + h - bh - 12;
        bool hover = (mouse_x >= bx && mouse_x < bx + bw && mouse_y >= by && mouse_y < by + bh);
        gfx.fill_rounded_rect(bx, by, bw, bh, 6, hover ? 0xE7EEF8 : 0xE9EDF3);
        gfx.draw_rounded_rect(bx, by, bw, bh, 6, 0xCCD4E0);
        gfx.draw_text_transparent(bx + 24, by + 6, "Close", 0x1B1B1B);
    }

    // Execute a native File Explorer menu item (index 0..3).
    void fe_menu_action(int idx) {
        if (idx == 0) {                      // Properties
            int fs = fe_menu.fs;
            const char* fsn = fs == 0 ? "Local Disk (MKFS)"
                            : fs == 1 ? "System (SFS)"
                                      : "FAT32";
            strcpy_(fe_info_name, fe_menu.sel >= 0 ? fe_menu.name : "(no selection)");
            if (fe_menu.sel >= 0) {
                FileType ft = detect_file_type(fe_menu.name);
                strcpy_(fe_info_ty, ft == FT_DIR ? "Type: Folder"
                       : ft == FT_TEXT ? "Type: Text File"
                       : ft == FT_BMP ? "Type: Bitmap Image"
                       : ft == FT_AUDIO ? "Type: Audio File"
                       : ft == FT_VIDEO ? "Type: Video File" : "Type: File");
            } else {
                strcpy_(fe_info_ty, "Type: File");
            }
            strcpy_(fe_info_fs, "Volume: ");
            strcat_safe(fe_info_fs, fsn, sizeof(fe_info_fs));
            fe_info = 1;
        } else if (idx == 1) {               // Refresh
            for (int i = 0; i < window_count; i++)
                if (windows[i].app == APP_FILE_EXPLORER) windows[i].sel_file_idx = -1;
            fe_cache_valid = false;          // BUG-B1 fix: force re-list next paint
        } else if (idx == 2) {               // New folder
            if (g_cb.mkdir) g_cb.mkdir(fe_menu.fs, "New Folder");
            fe_cache_valid = false;          // BUG-B1 fix: contents changed
        } else if (idx == 3) {               // Delete
            if (fe_menu.sel >= 0 && fe_menu.name[0] && g_cb.remove)
                g_cb.remove(fe_menu.fs, fe_menu.name);
            fe_cache_valid = false;          // BUG-B1 fix: contents changed
        }
        fe_menu_close();
    }

    // Paint the active Win32 popup menu over everything (taskbar included),
    // in the same flat style as the managed context menus.
    void draw_win32_popup() {
        int px, py, pw, ph;
        if (!w32_popup_rect(&px, &py, &pw, &ph)) return;
        const int item_h = 28, pad_y = 6, pad_x = 14;
        int n = win32_menu_item_count();

        gfx.fill_rounded_rect(px, py, pw, ph, 8, 0xF7F9FC);
        gfx.draw_rounded_rect(px, py, pw, ph, 8, 0xD5DDE8);

        int hy = -1;
        if (mouse_x >= px && mouse_x < px + pw && mouse_y >= py && mouse_y < py + ph)
            hy = (mouse_y - py - pad_y) / item_h;

        for (int i = 0; i < n; i++) {
            int iy = py + pad_y + i * item_h;
            int fl = win32_menu_item_flags(i);
            if (fl & 0x800) {   // separator
                gfx.draw_line(px + 10, iy + item_h / 2, px + pw - 10, iy + item_h / 2, 0xD5DDE8);
                continue;
            }
            if (i == hy && !(fl & 0x3))
                gfx.fill_rounded_rect(px + 4, iy + 1, pw - 8, item_h - 2, 4, 0xE7EEF8);
            uint32_t col = (fl & 0x3) ? 0x909090 : 0x1B1B1B;   // grayed/disabled -> faint
            gfx.draw_text_transparent(px + pad_x, iy + (item_h - 16) / 2,
                                      win32_menu_item_text(i), col);
            if (fl & 0x8)   // checked: small dot at the left edge
                gfx.fill_rounded_rect(px + 5, iy + item_h / 2 - 3, 6, 6, 2, col);
        }
    }

    // Which menu item is under (mx,my), or -1 for none / -2 outside.
    int w32_popup_hit(int mx, int my) {
        int px, py, pw, ph;
        if (!w32_popup_rect(&px, &py, &pw, &ph)) return -1;
        if (mx < px || mx >= px + pw || my < py || my >= py + ph) return -2;
        const int item_h = 28, pad_y = 6;
        int idx = (my - py - pad_y) / item_h;
        int n = win32_menu_item_count();
        if (idx < 0 || idx >= n) return -2;
        if (win32_menu_item_flags(idx) & 0x800) return -2;   // separator
        if (win32_menu_item_flags(idx) & 0x3)  return -2;    // disabled
        return idx;
    }

    // ---- Rendering ----
    // =====================================================================
    //  Retro "pixel / CRT monitor" post-process.
    //
    //  Runs once per frame, AFTER gfx.present(), over the whole linear
    //  framebuffer.  Because the managed C# shell, the native window chrome
    //  and the cursor are all composited into this one buffer, a single pass
    //  gives EVERY UI surface the same limited-colour, slightly-inaccurate
    //  look of an old pixel monitor -- without touching any draw call.
    //
    //  The effect is driven by three kernel globals pushed down from C#
    //  (Theme -> Host.SetPixel):  g_pixel_mode (on/off), g_pixel_scale
    //  (block size; 1 = full spatial detail, higher = chunkier pixels) and
    //  g_pixel_scan (scanline darkening on/off).  Colour is reduced with
    //  ordered (Bayer 4x4) dithering + per-channel level posterization, so
    //  gradients keep their detail instead of banding hard.
    // =====================================================================
    //  g_pixel_mode / g_pixel_scale / g_pixel_scan and the BAYER4 dither matrix
    //  live at FILE scope (just above `struct Win11Desktop`), NOT here:
    //    * a class member declaration may not specify a storage class, so
    //      `extern int g_pixel_mode;` inside the struct is a compile error
    //      ("storage class specified for ...");
    //    * an in-class `static const uint8_t BAYER4[16] = {...}` is only a
    //      declaration -- indexing it needs an out-of-class definition, else the
    //      link fails with `undefined reference to Win11Desktop::BAYER4`.

    void pixelate_framebuffer() { pixelate_rect(0, 0, (int)gfx.width, (int)gfx.height); }

    // Retro post-process over ONE rectangle.  Block boundaries stay on the
    // same grid as a full-screen pass (multiples of `scale` from the origin),
    // so a partial pass is pixel-identical to a full one -- that is what lets
    // us post-process only the region that was actually redrawn.
    void pixelate_rect(int rx, int ry, int rw, int rh) {
        if (g_pixel_mode == 0) return;
        if (!gfx.backbuffer || gfx.width == 0 || gfx.height == 0) return;

        // Simulate an old pixel-monitor display on the backbuffer (internal
        // 0x00RRGGBB == BGRx in memory).  Running here -- before gfx.present()
        // -- means the effect is format-agnostic and present() converts the
        // already-retro image to whatever the real LFB needs (BGRX32, RGBX32,
        // RGB565, etc.).
        //
        // Default quality: 15-bit RGB565 colour depth (5-6-5) keeps text
        // readable and gradients smooth, but is visibly "not truecolour".
        // Subtle ordered dither (amplitude +/-4) prevents banding in large
        // gradients without turning flat UI colours into noisy stripes.
        static uint8_t r5[256], g6[256], b5[256];
        static bool tab_ready = false;
        if (!tab_ready) {
            for (int v = 0; v < 256; v++) {
                r5[v] = (uint8_t)((v >> 3) << 3);   // 5 bits
                g6[v] = (uint8_t)((v >> 2) << 2);   // 6 bits
                b5[v] = (uint8_t)((v >> 3) << 3);   // 5 bits
            }
            tab_ready = true;
        }

        const int scale = g_pixel_scale > 1 ? g_pixel_scale : 1;
        const int W = (int)gfx.width, H = (int)gfx.height;
        int x0 = rx, y0 = ry, x1 = rx + rw, y1 = ry + rh;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > W) x1 = W;
        if (y1 > H) y1 = H;
        if (x0 >= x1 || y0 >= y1) return;
        x0 = (x0 / scale) * scale;      // stay on the block grid
        y0 = (y0 / scale) * scale;
        uint32_t* fb = gfx.backbuffer;

        // Common case (scale == 1): a flat per-pixel pass.  The general block
        // loop below re-enters its inner loops once per pixel here, and that
        // overhead dominated the frame (a full screen was ~63 ms).
        if (scale == 1) {
            for (int y = y0; y < y1; y++) {
                const uint8_t* brow = &BAYER4[(y & 3) * 4];
                const bool dim = (g_pixel_scan != 0) && ((y & 1) != 0);
                uint32_t* row = fb + (uint32_t)y * (uint32_t)W;
                for (int x = x0; x < x1; x++) {
                    uint32_t p = row[x];
                    // BUG-#12: this pixel was already post-processed since it was
                    // last DRAWN -> leave it alone.  A damage rect is only an
                    // over-approximation of "what was repainted" (dirty_add merges
                    // rects into their union box, the >=70% branch re-runs a
                    // whole-screen pass, and the managed overlay claims a FULL
                    // SCREEN dirty rect while a C# animation runs), so without this
                    // test retained pixels were dimmed again on every frame and the
                    // desktop crept darker as soon as scanlines were enabled.
                    if ((p & 0xFF000000u) == PIX_DONE) continue;
                    int sb = (int)(p & 0xFF);
                    int sg = (int)((p >> 8) & 0xFF);
                    int sr = (int)((p >> 16) & 0xFF);
                    // Non-negative dither: quantisation stays idempotent, so a
                    // block processed twice keeps its value instead of
                    // drifting a step darker every frame.
                    int off = (int)brow[x & 3] >> 2;   // 0 .. +3
                    int qr = sr + off; if (qr > 255) qr = 255;
                    int qg = sg + off; if (qg > 255) qg = 255;
                    int qb = sb + off; if (qb > 255) qb = 255;
                    // BUG-3: with g_text_aa on, do NOT posterise to RGB565.
                    // A gamma-correct AA glyph edge is a smooth 0..255 coverage
                    // ramp; quantising it to 5/6/5 steps (plus dither) is what
                    // made the pre-rendered font look muddy.  Full 8-bit colour
                    // keeps every edge sharp while the scanline dim and the
                    // block/scale effects below still give the CRT look.
                    int r, g, b;
                    if (g_text_aa) {
                        // BUG-#0/#10: IDEMPOTENT 8-bit path.  Do NOT add the
                        // Bayer offset here.  With the RGB565 quantisation the
                        // dither is idempotent (a value already nudged up lands on
                        // the same 5/6/5 level again), but full 8-bit output has no
                        // levels to land on: every re-run of this pass added another
                        // 0..3 per channel to the SAME retained pixel.  Because the
                        // overlay claims a full-screen dirty rect while a C# animation
                        // runs (60 fps), the whole desktop brightened a little every
                        // frame -- the desktop visibly washed out while the Start menu
                        // was open, and left a permanent tint afterwards.  Dither only
                        // exists to hide 5/6/5 banding, which 8-bit does not have.
                        r = sr; g = sg; b = sb;
                    }
                    else           { r = r5[qr]; g = g6[qg]; b = b5[qb]; }
                    if (dim) {
                        r = (r * 21) >> 5; g = (g * 21) >> 5; b = (b * 21) >> 5;
                    }
                    // BUG-#12: stamp the pixel as processed.  Every drawing
                    // primitive writes alpha 0x00 (fill_rect / blend_rect /
                    // blend_pixel / blit_rect) or 0xFF (the managed shell's ARGB
                    // constants), never 0x01, so the next redraw clears this flag
                    // by itself and the pixel is transformed exactly once per
                    // paint -- the invariant the partial-pass design assumed.
                    row[x] = (uint32_t)b | ((uint32_t)g << 8) | ((uint32_t)r << 16)
                             | PIX_DONE;
                }
            }
            return;
        }

        for (int by = y0; by < y1; by += scale) {
            int ylim = by + scale; if (ylim > H) ylim = H;
            for (int bx = x0; bx < x1; bx += scale) {
                int xlim = bx + scale; if (xlim > W) xlim = W;

                uint32_t p = fb[by * W + bx];   // block origin colour
                // BUG-#12: the whole block is rebuilt from this origin colour and
                // every pixel in it carries the same flag, so one test covers the
                // block (same reasoning as the scale==1 path above).
                if ((p & 0xFF000000u) == PIX_DONE) continue;
                int sb = (int)(p & 0xFF);       // BGRx layout in memory
                int sg = (int)((p >> 8) & 0xFF);
                int sr = (int)((p >> 16) & 0xFF);

                for (int y = by; y < ylim; y++) {
                    const uint8_t* brow = &BAYER4[(y & 3) * 4];
                    const bool dim = (g_pixel_scan != 0) && ((y & 1) != 0);
                    int rowbase = y * W;
                    for (int x = bx; x < xlim; x++) {
                        // Very light dither: +/-4 prevents smooth gradients
                        // from banding, but does not disturb flat UI fills.
                        // Dither must be NON-NEGATIVE: quantisation is then
                        // idempotent (a block processed twice keeps its value
                        // instead of drifting a step darker every frame),
                        // which is what makes partial passes safe.
                        int off = (int)brow[x & 3] >> 2;   // 0 .. +3

                        int qr = sr + off; if (qr < 0) qr = 0; else if (qr > 255) qr = 255;
                        int qg = sg + off; if (qg < 0) qg = 0; else if (qg > 255) qg = 255;
                        int qb = sb + off; if (qb < 0) qb = 0; else if (qb > 255) qb = 255;

                        // BUG-3: same AA-preservation as the scale==1 path.
                        int r, g, b;
                        if (g_text_aa) {
                            r = sr; g = sg; b = sb;   // idempotent, see scale==1
                        }
                        else           { r = r5[qr]; g = g6[qg]; b = b5[qb]; }
                        if (dim) {   // subtle CRT scanline (~66% on odd rows)
                            r = (r * 21) >> 5; g = (g * 21) >> 5; b = (b * 21) >> 5;
                        }

                        fb[rowbase + x] = (uint32_t)b | ((uint32_t)g << 8) | ((uint32_t)r << 16)
                                        | PIX_DONE;   // BUG-#12: processed

                    }
                }
            }
        }
    }

    // Draw a window and mark exactly the rect it painted as damaged (the
    // compositor keeps the background cached, so no full-screen repaint).
    void draw_window_damaged(int i) {
        draw_window_animated(i);
        Win11Window& w = windows[i];
        if (w.last_valid) dirty_add(w.last_rx, w.last_ry, w.last_rw, w.last_rh);
    }

    // ---- WSL2-style Linux Guest (VNC viewer) content --------------------
    // Scales the remote RFB framebuffer into the window's client area with a
    // FIT letterbox (preserve aspect ratio, black bars for the remainder),
    // then composites it via gfx.blit_rect (which is already clip-capable and
    // will never write outside the VRAM backbuffer).
    void draw_linux_guest(int id, int cx, int cy, int cw, int ch) {
        Win11Window& win = windows[id];
        // Black backdrop for the letterbox bars.
        gfx.fill_rect(cx - 8, cy - (TITLE_BAR_H + 8), cw + 16, ch + (TITLE_BAR_H + 16), 0x000000);

        // Refresh the shared framebuffer pointer/dimensions from the active
        // backend (VNC dev path or built-in VMM shared framebuffer).
        void* fb = nullptr; int fw = 0, fh = 0;
        int ok = lg_read_fb(&fb, &fw, &fh);
        uint32_t* fbp = (uint32_t*)fb;
        win.lgv.fb = fbp;
        win.lgv.w = fw; win.lgv.h = fh;

        if (!ok || !fb || fw <= 0 || fh <= 0) {
            // Not connected yet — show the status watermark.
            const char* s = lg_status();
            if (!s) s = "Connecting to Linux...";
            gfx.draw_text_transparent(cx + cw / 2 - 80, cy + ch / 2 - 8, s, C_CLOSE_TEXT);
            win.lgv.off_x = win.lgv.off_y = win.lgv.scale_w = win.lgv.scale_h = 0;
            return;
        }

        // FIT: fit (fw,fh) into (cw,ch) preserving aspect ratio.
        int avail_w = cw, avail_h = ch;
        int scale_w, scale_h;
        if ((int64_t)fw * avail_h <= (int64_t)avail_w * fh) {
            scale_h = avail_h;
            scale_w = (int)((int64_t)avail_h * fw / fh);
        } else {
            scale_w = avail_w;
            scale_h = (int)((int64_t)avail_w * fh / fw);
        }
        if (scale_w <= 0) scale_w = 1;
        if (scale_h <= 0) scale_h = 1;
        int off_x = cx + (avail_w - scale_w) / 2;
        int off_y = cy + (avail_h - scale_h) / 2;

        win.lgv.off_x = off_x; win.lgv.off_y = off_y;
        win.lgv.scale_w = scale_w; win.lgv.scale_h = scale_h;

        // Nearest-neighbour scale from the remote fb into a temporary line
        // buffer, then blit_rect (clip-capable) per source row.  This keeps the
        // remote framebuffer fully bounded and never writes outside VRAM.
        const int MAXLINE = 4096;
        static uint32_t s_line[MAXLINE];
        for (int sy = 0; sy < fh; sy++) {
            int dy = off_y + (int64_t)sy * scale_h / fh;
            int dy2 = off_y + (int64_t)(sy + 1) * scale_h / fh;
            if (dy2 <= dy) dy2 = dy + 1;
            if (dy >= cy + ch) break;
            // Build one scaled source row.
            int row_w = scale_w;
            if (row_w > MAXLINE) row_w = MAXLINE;
            for (int dx = 0; dx < row_w; dx++) {
                int sx = (int64_t)dx * fw / scale_w;
                if (sx < 0) sx = 0; if (sx >= fw) sx = fw - 1;
                s_line[dx] = fbp[(uint64_t)sy * (uint64_t)fw + sx];
            }
            // Blit that row across its destination height span (clip-safe).
            for (int yy = dy; yy < dy2 && yy < cy + ch; yy++) {
                if (yy < cy) continue;
                gfx.blit_rect(off_x, yy, row_w, 1, s_line);
            }
        }
        // Remember the mapped client rect so input can be inverse-translated.
        win.lgv.off_x = off_x; win.lgv.off_y = off_y;
        win.lgv.scale_w = scale_w; win.lgv.scale_h = scale_h;
    }

    // ---- Overlay damage test -------------------------------------------
    // The managed overlay (taskbar strip + telemetry HUD) is painted ABOVE the
    // windows.  A window erase restores pixels from the wallpaper-only snapshot,
    // so it wipes whatever overlay content was under the window.  Overlay
    // pixels are therefore clobbered by ANY window movement that touches them,
    // and the overlay must be repainted in that same frame or the HUD stays
    // clipped in half until something else forces a repaint.
    //
    // The old test only looked at the 48 px taskbar strip, but the HUD reaches
    // much higher (measured ~y=496..719 on a 720p screen), so window drags over
    // its upper half left it torn.
    //
    // These two bounds are deliberately conservative; they must cover the
    // managed HUD anchor (bottom-right).  Keep in sync with TelemetryHud in
    // csharp/apps/Shell/Desktop.cs.
    static constexpr int OVERLAY_HUD_W = 336;
    static constexpr int OVERLAY_HUD_H = 260;

    static inline bool rect_hits_overlay(int x, int y, int w, int h,
                                         int sw, int sh, int taskbar_y) {
        if (w <= 0 || h <= 0) return false;
        if (x >= sw || x + w <= 0 || y >= sh || y + h <= 0) return false;
        if (y + h > taskbar_y) return true;                 // bottom strip
        int hx = sw - OVERLAY_HUD_W, hy = sh - OVERLAY_HUD_H;
        return (x + w > hx && y + h > hy);                  // HUD anchor
    }

    void render_all() {
        if (!gfx.initialized) return;
        if (!gui_mode) return;   // never paint after gui_exit() (e.g. "Terminal" shortcut)
        telem_frame_begin();
        frame_counter++;
        dirty_reset(gfx.width, gfx.height);   // begin damage tracking for this frame
        uint32_t tS = tick_ms_now();          // per-stage timing clock

        // ---------------------------------------------------------------
        // BUG-CURSOR3: erase the soft cursor BEFORE any layer paints.
        //
        // The sprite is composited last, so while the desktop / window /
        // overlay layers repaint, the backbuffer still holds LAST frame's
        // cursor pixels.  Restoring the snapshot at the END (the old place)
        // corrupted it: when a layer rewrote the pixels under the pointer --
        // e.g. the taskbar painting a NEW hover highlight -- the restore wrote
        // the previous background back OVER that fresh highlight, and the
        // following save_bg() then captured the polluted patch as "clean
        // background".  The highlight ended up looking bitten-out and shifted
        // towards the cursor, and the stale patch stuck until a full repaint.
        //
        // Erasing HERE (into the backbuffer, no flip) means every layer paints
        // over a cursor-free buffer, so the snapshot taken at the end of the
        // frame is always the real background.  No "was it rewritten?"
        // heuristic is needed any more.
        // ---------------------------------------------------------------
        if (g_cursor_backend == CURSOR_SOFT && cursor.visible) {
            if (cursor.saved_valid) {
                int ox = cursor.saved_x, oy = cursor.saved_y;
                cursor.restore_bg(gfx);          // backbuffer only, no flip
                dirty_add(ox, oy, MouseCursor::CURSOR_SIZE, MouseCursor::CURSOR_SIZE);
            }
            // A move may already have restored the sprite into the backbuffer;
            // this frame's damage list owns that flip.
            if (cursor.erase_pending) {
                dirty_add(cursor.erase_x, cursor.erase_y,
                          MouseCursor::CURSOR_SIZE, MouseCursor::CURSOR_SIZE);
                cursor.erase_pending = false;
            }
            cursor.saved_valid = false;
        }

        // The Linux window backend is pumped from animate_frame() on EVERY
        // GUI loop pass.  Rendering only on damage means render_all() can go
        // minutes without running on a settled desktop; pumping here made the
        // guest look frozen.  Keep this frame path free of VMM work.
        // DIAG markers moved to AFTER the managed (C#) paint (see cyan/
        // yellow/magenta below) so they survive on screen -- the managed
        // desktop fills the whole framebuffer and would otherwise erase a
        // pre-paint marker.

        // The managed (C#) Win11 shell paints in two layers so windows
        // land between the wallpaper and the taskbar, exactly as they do
        // on Windows.  Layer 2 goes in after the window loop below.
        // Default: ON.  The VM desktop must match csharp/winhost pixel for
        // pixel (same Desktop::PaintDesktop/PaintOverlay source).  The old
        // DIAG-TEMP bypass was for the real-machine >4GB LFB crash; QEMU's
        // fb32=0xFD000000 (<4GB) and the 64-bit fb64=0 fix mean the managed
        // path is safe to re-enable here.
        const bool managed_desk = true;
        // Desktop-layer dirty: only repaint the managed shell when the window
        // set changed since the last full frame.  Static desktop (most of the
        // time) skips mforms_paint_desktop() entirely and keeps the backbuffer
        // as-is, so the expensive C# wallpaper+icon+taskbar paint is avoided.
        // Hash the visible window set (id + geometry + minimize/active state) so
        // any change -- open/close, minimize/restore, focus, drag, resize -- is
        // detected automatically without touching every call site.
        // IMPORTANT: the signature deliberately EXCLUDES window geometry.  A
        // moving / animating window does not change the desktop behind it, so
        // re-running the (~95 ms) C# desktop paint for every animation frame
        // was the single biggest stall.  Window motion is handled by erasing
        // the previous rect from the cached snapshot and redrawing the window
        // (the Windows DWM model: motion is a composite, not a content redraw).
        uint32_t cur_sig = 0x9E3779B9u;
        for (int i = 0; i < window_count; i++) {
            if (!windows[i].visible) continue;
            Win11Window& w = windows[i];
            cur_sig ^= (uint32_t)(i + 1) * 1009u
                      + (w.minimized ? 31u : 0u) + (w.active ? 17u : 0u)
                      + (w.floating ? 7u : 0u);
        }
        // Pixelate (retro CRT) mode is pushed from C# Theme via Host.SetPixel
        // and changes the whole-frame post-process, so it needs a full repaint.
        // BUG-#12: track ALL THREE knobs, not just on/off.  Every pixel now
        // carries a "already post-processed" flag that only a redraw clears, so
        // turning scanlines (or the block scale) on must force one full desktop
        // repaint -- otherwise the retained pixels keep their flag and the new
        // scanline pattern would only appear in newly drawn regions.
        static int g_pixel_prev = -1, g_pscan_prev = -1, g_pscale_prev = -1;
        if (g_pixel_prev < 0) {
            g_pixel_prev = g_pixel_mode;
            g_pscan_prev = g_pixel_scan;
            g_pscale_prev = g_pixel_scale;
        }
        if (g_pixel_mode != g_pixel_prev ||
            g_pixel_scan != g_pscan_prev ||
            g_pixel_scale != g_pscale_prev) {
            g_desk_needs_full = true;
            g_pixel_prev = g_pixel_mode;
            g_pscan_prev = g_pixel_scan;
            g_pscale_prev = g_pixel_scale;
        }
        // Collapse the continuous "repaint every frame" requests to ~5 Hz.  The
        // animated AI desktop calls gui_invalidate_managed()/gui_wall_invalid()
        // every frame; painting the desktop layer (~95 ms) + wallpaper (~200 ms)
        // that often caps the whole shell at a few fps.  Remember the request and
        // honour it at most every MANAGED_REFRESH_MS, retaining the desktop layer
        // between refreshes.  When the TSC clock is NOT calibrated
        // (anim_tsc_per_ms == 0, tick_ms_now falls back to a frame counter) we
        // CANNOT measure a real interval, so we honour the request immediately --
        // this restores the old "repaint every frame" behaviour and avoids the
        // regression where the desktop would freeze after the first frame (the
        // pending flag would otherwise never convert to g_desk_needs_full).
        if (g_desk_refresh_pending) {
            if (anim_tsc_per_ms > 0) {
                uint32_t nd = tick_ms_now();
                if (nd - g_desk_refresh_last >= MANAGED_REFRESH_MS) {
                    g_desk_needs_full = true;
                    g_desk_refresh_pending = 0;
                    g_desk_refresh_last = nd;
                }
            } else {
                g_desk_needs_full = true;
                g_desk_refresh_pending = 0;
            }
        }
        bool repaint_desk = false;
        if (managed_desk) {
            // Partial-redraw compositing: only repaint the managed desktop when
            // its window set changed.  The C# desktop costs ~95 ms/frame, so
            // this is the difference between ~5 fps and an interactive shell.
            repaint_desk = (g_perf_opt == 0)
                                ? true
                                : (g_desk_needs_full || cur_sig != g_desk_sig);
            // Demo-only: the full-screen UI is drawn by the desktop layer,
            // so it must be re-run EVERY frame.  With the partial-redraw
            // optimisation the click/hover state would otherwise stay
            // frozen until some unrelated window-set change forced a frame.
            if (mforms_demo_only()) repaint_desk = true;
            // P2c: the ring-3 shell owns the whole desktop surface -- the
            // legacy/managed desktop layer (and its "shell.mex failed to
            // load" error banner, which fires precisely because the managed
            // shell is intentionally gone) must never paint again.
            if (g_shell_desktop) repaint_desk = false;
            if (repaint_desk) {
                mforms_set_mouse(mouse_x, mouse_y);
                mforms_set_running(running_mask());
                // BUG-7: publish the IME language mode so the managed
                // taskbar (and the native topbar strip) can show CN/EN.
                mforms_set_ime(g_ime_cn ? 1 : 0);
                diag_step(101, "render_all before desktop layer");
                int npix = gfx.width * gfx.height;
                // Never trust the cache unless the managed shell is actually
                // up: if shell.mex failed to load, the "paint" calls are
                // no-ops and we would capture a black framebuffer as the
                // wallpaper and then happily re-blit it forever.
                bool wall_usable = g_wall_ok && g_wall && (mforms_ready() != 0) &&
                    !mforms_demo_only() &&
                    g_wall_w == (uint32_t)gfx.width && g_wall_h == (uint32_t)gfx.height;
                if (wall_usable) {
                    // Wallpaper unchanged: re-blit the cached copy (a few ms)
                    // instead of re-running the ~200 ms C# bloom paint, then
                    // redraw the cheap icons/tiles layer on top.
                    uint32_t wb0 = tick_ms_now();
                    for (int ry = 0; ry < gfx.height; ry++)
                        Graphics::lfb_row_copy(gfx.backbuffer + (size_t)ry * gfx.width,
                                               g_wall + (size_t)ry * gfx.width,
                                               gfx.width);
                    uint32_t wb1 = tick_ms_now();
                    perf_wallblit_ms += wb1 - wb0;
                    if (perf_wallblit_n < 6) {
                        serial_puts("[WALLBLIT] n="); serial_putdec(perf_wallblit_n);
                        serial_puts(" blit="); serial_putdec((int)(wb1 - wb0));
                        serial_puts(" desk="); serial_putdec((int)(tick_ms_now() - tS));
                        serial_puts(" px="); serial_putdec(gfx.width * gfx.height);
                        serial_puts("\n");
                    }
                    perf_wallblit_n++;
                    uint32_t pi0 = tick_ms_now();
                    mforms_paint_desk_icons(gfx.width, gfx.height);
                    perf_picons_ms += tick_ms_now() - pi0;
                } else {
                    // Demo-only / UI-API desktop: decide whether the STATIC
                    // layer can simply be restored from the host cache.  The
                    // cache is dropped by Host.WallInvalid() (theme, accent or
                    // wallpaper change), so a miss means "repaint the backdrop
                    // once", not "repaint it every frame".
                    if (mforms_demo_only()) {
                        int hit = (g_wall_ok && g_wall &&
                                   g_wall_w == (uint32_t)gfx.width &&
                                   g_wall_h == (uint32_t)gfx.height) ? 1 : 0;
                        mforms_demo_cache_set(hit);
                    }
                    // Optimistically mark the cache valid BEFORE the paint:
                    // C# raises WallInvalid() from inside PaintWall for the
                    // animated AI desktop, and that must leave the cache
                    // disabled (it repaints every frame by design).  The
                    // Demo-only cache is managed by mh_cache_capture instead.
                    int mf_ready = mforms_ready();
                    if (!mforms_demo_only()) g_wall_ok = (mf_ready != 0);
                    uint32_t pw0 = tick_ms_now();
                    mforms_paint_wall(gfx.width, gfx.height);
                    perf_pwall_ms += tick_ms_now() - pw0;

                    // --- BLACK-SCREEN FIX (2026-10-18) ---
                    // When shell.mex has not loaded yet, mforms_paint_wall is a
                    // no-op and leaves the backbuffer at whatever it was (black
                    // from force_clear_lfb).  The OLD code then memcpy'd that
                    // BLACK frame into g_wall, permanently poisoning the cache
                    // so every subsequent frame re-blitted black forever.
                    // Fix: draw a visible red error banner instead of caching
                    // the blackness, and skip g_wall entirely until managed
                    // code is actually live.  Also log once per transition so
                    // the serial console shows exactly how long mforms stayed
                    // down.
                    if (mf_ready == 0) {
                        // --- Diagnostic: prints ONCE only (static latch) ---
                        static int g_mforms_not_ready_reported = 0;
                        if (!g_mforms_not_ready_reported) {
                            g_mforms_not_ready_reported = 1;
                            serial_puts("[GUI] render_all: mforms NOT ready -- shell.mex not loaded, drawing error banner\n");
                        }
                        // --- Visible error banner so the user does NOT stare
                        // at a dead black screen and can tell what's wrong ---
                        int W = gfx.width, H = gfx.height;
                        // 1) Deep-red backdrop rectangle filling the top third
                        gfx.fill_rect(0, 0, W, H / 3, 0xFF1A1A2E);
                        // 2) Bright red horizontal accent line at the top
                        gfx.fill_rect(0, 0, W, 4, 0xFFFF3B30);
                        // 3) Error headline (bold white)
                        const char* hdr = "NexOS -- Fatal Boot Error";
                        int hw = (int)strlen_(hdr) * 8;
                        gfx.draw_text_transparent((W - hw) / 2, H / 12, hdr, 0xFFFFFFFF);
                        // 4) Sub-line explaining the problem
                        const char* sub = "Managed shell (shell.mex) failed to load";
                        int sw = (int)strlen_(sub) * 8;
                        gfx.draw_text_transparent((W - sw) / 2, H / 12 + 24, sub, 0xFFE0E0E0);
                        // 5) Second sub-line with hint (SFS / CLR_MAX_STRINGS)
                        const char* hint = "Check serial log: SFS mount, CLR_MAX_STRINGS";
                        int xw = (int)strlen_(hint) * 8;
                        gfx.draw_text_transparent((W - xw) / 2, H / 12 + 44, hint, 0xFFB0B0B0);
                        // 6) Skip g_wall caching entirely -- managed code not up
                        g_wall = nullptr;
                        g_wall_cap = 0;
                        g_wall_ok = false;
                    } else if (mforms_demo_only()) {
                        // The STATIC layer was captured INSIDE
                        // demo_fullscreen_paint() -- mh_cache_capture() runs
                        // right after App.Main::PaintStatic, BEFORE any window
                        // or widget is drawn.  Keep g_wall_ok exactly as that
                        // routine left it; the next frame restores it with row
                        // copies and re-runs only the cheap dynamic paint.
                    } else {
                        // mforms IS ready: paint succeeded, safe to cache
                        if ((!g_wall || g_wall_cap < (uint32_t)npix) &&
                            (uint32_t)npix > g_wall_failed) {
                            if (g_wall) { kfree(g_wall); g_wall = nullptr; g_wall_cap = 0; }
                            g_wall = (uint32_t*)kmalloc((uint32_t)npix * 4u);
                            g_wall_cap = g_wall ? (uint32_t)npix : 0;
                            if (!g_wall) g_wall_failed = (uint32_t)npix;
                        }
                        if (g_wall) {
                            for (int ry = 0; ry < gfx.height; ry++)
                                Graphics::lfb_row_copy(g_wall + (size_t)ry * gfx.width,
                                                       gfx.backbuffer + (size_t)ry * gfx.width,
                                                       gfx.width);
                            g_wall_w = (uint32_t)gfx.width;
                            g_wall_h = (uint32_t)gfx.height;
                        } else {
                            g_wall_ok = false;
                        }
                        // Icons layer: mforms_paint_wall() now draws ONLY the
                        // wallpaper (Shell::PaintWall), so the icons must be
                        // painted here.  Ordering matters: the g_wall cache above
                        // is captured from the wallpaper-only backbuffer, which is
                        // what makes a later repaint cheap (blit wallpaper + redraw
                        // just this icon layer).  Before the C# split both host
                        // entry points re-ran the entire desktop paint, which cost
                        // 50-55 ms per repaint and made the cache pointless.
                        uint32_t piW = tick_ms_now();
                        mforms_paint_desk_icons(gfx.width, gfx.height);
                        perf_picons_ms += tick_ms_now() - piW;
                    }
                }
                diag_step(102, "render_all after desktop layer");
                g_desk_needs_full = false;
                g_desk_refresh_pending = 0;   // consumed: next refresh waits a full interval
                g_desk_sig = cur_sig;
                dirty_add(0, 0, gfx.width, gfx.height);   // full-screen repaint
                // Cache the freshly painted background (without windows) so a
                // moving window can be erased by restoring its old rect.
                // The Demo-only desktop owns all of its windows in managed
                // code and repaints the whole surface every frame, so this
                // clean-base snapshot would be a second full-screen 3 MB copy
                // with no reader.  Skip it -- worth several ms per frame.
                if (!mforms_demo_only()) {
                    snapshot_alloc();
                    uint32_t sd0 = tick_ms_now();
                    snapshot_blit(0, 0, gfx.width, gfx.height, true);
                    perf_snapd_ms += tick_ms_now() - sd0;
                }
                if (perf_desk_trace_n < 6) {
                    serial_puts("[DESK] pwall="); serial_putdec((int)perf_pwall_ms);
                    serial_puts(" picons="); serial_putdec((int)perf_picons_ms);
                    serial_puts(" blit=");   serial_putdec((int)perf_wallblit_ms);
                    serial_puts(" snapd=");  serial_putdec((int)perf_snapd_ms);
                    serial_puts(" desk=");   serial_putdec((int)(tick_ms_now() - tS));
                    serial_puts(" n=");      serial_putdec(perf_desk_trace_n);
                    serial_puts("\n");
                    perf_desk_trace_n++;
                    perf_pwall_ms = perf_picons_ms = perf_wallblit_ms = perf_snapd_ms = 0;
                } else {
                    perf_pwall_ms = perf_picons_ms = perf_wallblit_ms = perf_snapd_ms = 0;
                }
            }
            // else: desktop layer retained from previous frame (no repaint)
        } else {
            draw_wallpaper();
            draw_topbar();
            draw_portal_desktop();
            dirty_add(0, 0, gfx.width, gfx.height);
        }
        perf_desk_ms += tick_ms_now() - tS;   // stage 1: managed desktop layer
        if (repaint_desk) perf_deskfull++;
        tS = tick_ms_now();

        // Start menu lives in the window DB: sync its state/geometry from the
        // open flag so it is composited (and dirty-tracked) like any other
        // window.  When it toggles, cur_sig changes below and the desktop layer
        // is repainted, so the menu appears/disappears correctly.
        if (start_menu_id >= 0) {
            Win11Window& sm = windows[start_menu_id];
            sm.visible   = start_menu_open;
            sm.active    = start_menu_open;
            sm.floating  = true;
            sm.x = 8; sm.y = TOPBAR_H + 2; sm.w = 380; sm.h = 248;
        }

        // Anything moving (window animation, drag, scrollbar drag) drops the
        // acrylic blur for this frame.
        g_no_glass = any_animating() || (drag_window >= 0) || (scroll_drag_win >= 0);

        // Erase last frame's window pixels from the cached snapshot so a moving
        // window leaves no trail.  This replaces the old "damage the whole
        // screen while animating" hack (which also forced the C# repaint).
        for (int i = 0; i < window_count; i++) {
            Win11Window& w = windows[i];
            if (!w.last_valid) continue;
            if (!repaint_desk && g_snap) {
                snapshot_blit(w.last_rx, w.last_ry, w.last_rw, w.last_rh, false);
                dirty_add(w.last_rx, w.last_ry, w.last_rw, w.last_rh);
            } else if (!g_snap) {
                // No snapshot (allocation failed): fall back to the old
                // full-desktop repaint so windows never leave trails.
                g_desk_needs_full = true;
            }
            w.last_valid = false;
        }

        // Draw windows with proper z-order:
        //  normal inactive -> normal active -> floating inactive -> floating active
        for (int i = 0; i < window_count; i++)
            if (windows[i].visible && !windows[i].minimized && !windows[i].floating && !windows[i].active) draw_window_damaged(i);
        for (int i = 0; i < window_count; i++)
            if (windows[i].visible && !windows[i].minimized && !windows[i].floating && windows[i].active) draw_window_damaged(i);
        for (int i = 0; i < window_count; i++)
            if (windows[i].visible && !windows[i].minimized && windows[i].floating && !windows[i].active) draw_window_damaged(i);
        for (int i = 0; i < window_count; i++)
            if (windows[i].visible && !windows[i].minimized && windows[i].floating && windows[i].active) draw_window_damaged(i);
        perf_win_ms += tick_ms_now() - tS;    // stage 2: window compositing
        tS = tick_ms_now();

        // BUG-#6: the top-right transparency slider used to be drawn HERE,
        // after every window, so that it stayed visible and grabbable.  That
        // is exactly what let it sit on top of a fullscreen window close
        // button (right screen edge, y < TITLE_BAR_H) and swallow its click.
        // The control is gone; see the note where transp_layout used to live.

        // Layer 2 of the managed shell: taskbar + Start menu, on top of
        // every window.  The native start menu only exists as a fallback.
        // The taskbar strip is the only part of the overlay that changes every
        // frame (clock), so we only mark that strip dirty -- the Start menu
        // itself is covered by the desktop full-repaint when focus changes.
        if (managed_desk) {
            // The taskbar overlay is the second C# paint and costs ~14 ms, so
            // it is also cached.  Its content only changes on: a clock tick,
            // pointer hover over the taskbar, Start-menu open/close, a change
            // in the running-app set, or a full desktop repaint (which must
            // restore the strip it just overwrote).  A periodic refresh is
            // kept as a safety net for state we cannot observe from here
            // (toasts, network/AI indicators).
            static uint32_t g_over_sig  = 0xFFFFFFFFu;
            static int      g_over_idle = 0;
            bool menu_up = mforms_desktop_menu_open();
            // BUG-#menu-residue fix: the managed (C#) Start menu runs a 220 ms
            // close tween after menuOpen flips to false.  Anim.Tick() clears
            // Host.SetAnim the moment that tween settles, so g_mforms_anim goes
            // to 0 and this overlay block stops being dirty BEFORE the last
            // (already-opaque) transition frame is ever flushed -- the menu
            // panel is then left permanently on screen until something else
            // repaints.  Keep forcing the overlay while the menu was visible in
            // either this frame or the previous one, and remember the previous
            // state so the transition is not missed.
            static bool s_menu_was_up = false;
            bool menu_transition = menu_up || s_menu_was_up;
            s_menu_was_up = menu_up;
            // BUG-#11: the same "remember the previous frame" trick is needed for
            // the NATIVE (gui.cpp fallback) Start menu.  start_menu_open is
            // already false by the time this block runs on the closing frame, so
            // the dirty_add guarded by `if (start_menu_open ...)` below could never
            // fire on the frame that actually has to erase the panel -- the
            // translucent backdrop stayed in the backbuffer (the ghost menu).
            static bool s_native_menu_was_up = false;
            bool native_menu_transition = start_menu_open || s_native_menu_was_up;
            s_native_menu_was_up = start_menu_open;
            uint32_t osig = running_mask();
            osig ^= start_menu_open ? 0x5A5A5A5Au : 0u;
            // FIX #menu-freeze (2026-10-23): managed (C#) Start menu / popup state
            // was invisible to this signature -- start_menu_open only tracks the
            // native fallback.  A popup opened via right-click changed NO osig
            // component, so once g_over_force_n drained the overlay was never
            // repainted again (menu stuck half-drawn until a mouse event).
            // menu_up comes from mforms_desktop_menu_open() (IsMenuOpen|ContextOpen).
            osig ^= menu_up ? 0xA5A5A5A5u : 0u;
            // BUG-#menu-residue: fold the transition state into the signature so
            // the final close frame is never considered "unchanged".
            if (menu_transition) osig ^= 0x5A5A5A5Au;
            // BUG-#11: the native menu's close frame must also count as a change.
            if (native_menu_transition) osig ^= 0x33CC33CCu;
            // Taskbar hover highlight.  Deliberately skipped while a window is
            // animating: the pointer position feeding this hash changes as the
            // mouse moves, which forced a full C# taskbar repaint (~20-30 ms)
            // on every animation frame.  A hover state cannot change without a
            // new mouse event, and that event invalidates the overlay itself,
            // so nothing is lost by ignoring the position mid-animation.
            if (!any_animating() && (mouse_y >= gfx.height - MANAGED_TASKBAR_H || menu_up))
                osig ^= (uint32_t)mouse_x * 31u + (uint32_t)mouse_y * 17u;
            bool taskbar_damaged = false;
            int taskbar_y = gfx.height - MANAGED_TASKBAR_H;
            for (int n = g_dmg_head; n >= 0; n = g_dnode[n].next) {
                DmgNode& r = g_dnode[n];
                // Covers the taskbar strip AND the taller bottom-right HUD
                // anchor -- see rect_hits_overlay().
                if (rect_hits_overlay(r.x, r.y, r.w, r.h,
                                      gfx.width, gfx.height, taskbar_y)) {
                    taskbar_damaged = true;
                    break;
                }
            }
            // With an animation pending (toasts, AI dots, the Start menu's
            // open transition) the overlay has to be repainted EVERY frame:
            // the C# animation advances one step per paint, so down-sampling
            // it freezes the motion (the menu used to stay stuck showing only
            // its panel background until the next click).
            bool over_dirty = repaint_desk            // desktop overwrote the strip
                            || taskbar_damaged        // redraw overlay over changed pixels
                            || (g_mforms_anim != 0)   // animation: repaint EVERY frame (no down-sampling -> buttery motion)
                            || menu_transition       // BUG-#menu-residue: menu open/close tween must reach the LFB
                            || native_menu_transition // BUG-#11: native menu close frame must reach the LFB
                            || g_over_force_n > 0     // managed state settling
                            // BUG-#0: the old unconditional `g_over_idle >= 2`
                            // keepalive repainted the overlay every third frame even
                            // on a completely settled desktop, re-blending the
                            // translucent chrome each time (moire).  Keep the safety
                            // net ONLY while a menu is actually up, which is the case
                            // it was introduced for (FIX #menu-freeze: a half-drawn
                            // menu must not stay frozen).
                            || (g_over_idle >= 2 && (menu_up || start_menu_open))
                            || osig != g_over_sig;
            // A pending managed-desktop refresh is still inside its throttle
            // window. Defer overlay painting until that refresh restores a clean
            // base; otherwise animated alpha content accumulates on the retained
            // backbuffer between desktop repaints.
            // SPEED: the clean-base snapshot is an optimisation, not a
            // requirement.  Requiring it (or escalating to a full desktop
            // repaint when it is missing) made every Start-menu close re-blit
            // the wallpaper (~136 ms on QEMU) and blocked input until it
            // finished.  Composite over the retained backbuffer instead.
            if (over_dirty && !g_desk_refresh_pending && (repaint_desk || g_snap || 1)) {
                // BUG-#0 (moire): the overlay is painted ON TOP of a retained
                // backbuffer that still holds last frame's chrome.  Alpha-blended
                // chrome (taskbar tint, rounded corners, AA label glyphs) blended
                // over its own previous output accumulates coverage, and the
                // accumulated coverage modulates with the pixel grid -> moire
                // bands that get stronger the longer the shell runs.  Reset the
                // chrome strip to the cached background FIRST so every overlay
                // pass composites onto a known-clean surface.
                //
                // The snapshot keeps the clean desktop layer, without the
                // translucent overlay. Restore it before each alpha composite
                // so successive animation frames never blend over old output.
                // FIX(P0-3): restore clean taskbar pixels before alpha blending.
                if (!repaint_desk && g_snap) {
                    snapshot_blit(0, gfx.height - MANAGED_TASKBAR_H, gfx.width,
                                  MANAGED_TASKBAR_H, false);
                    // BUG-#0 (moire, still reproducible): the Start-menu panel
                    // lives at y~=TOPBAR_H+2 and is ~248 px tall -- FAR outside
                    // the 48 px taskbar strip restored above.  Its translucent
                    // panel was therefore alpha-blended onto the RETAINED
                    // backbuffer on every overlay frame; repeatedly blending a
                    // translucent surface over its own previous output
                    // accumulates coverage, which is exactly the moire/ghosting
                    // reported on an idle desktop.  Restore the menu rect as
                    // well -- it is a window in the DB, so its rect is known.
                    if (start_menu_id >= 0 && windows[start_menu_id].visible) {
                        Win11Window& smr = windows[start_menu_id];
                        snapshot_blit(smr.x, smr.y, smr.w, smr.h, false);
                    }
                }
                // BUG-M7 fix: the overlay (taskbar + Start menu) hit-tests and
                // draws its hover state through NexOS.Forms.Controls::Hot() ->
                // Gfx::MouseX/MouseY, which read the pointer g_msx/g_msy that the
                // host publishes via mforms_set_mouse().  That publish only
                // happened inside `if (repaint_desk)` (desktop-layer repaint) and
                // in the per-window managed paint, so on an ordinary pointer move
                // -- desktop layer retained, only the overlay repainted -- the
                // taskbar composited with a STALE pointer: the Start button and
                // the pinned-app plates could never light up, no matter how many
                // frames were drawn for them (this is why the hover-refresh frames
                // added for BUG-M2 still produced a pixel diff of exactly
                // 0).  Publish the position before every overlay pass.
                mforms_set_mouse(mouse_x, mouse_y);
                mforms_paint_overlay(gfx.width, gfx.height);
                g_over_sig  = osig;
                g_over_idle = 0;
                // The overlay owns the Start menu, whose rect reaches well above
                // the taskbar.  A blanket full-screen flush here costs ~921k px
                // of extra flip on EVERY settling frame -- the single largest
                // per-frame cost during window animation.  So: flush everything
                // only for the first couple of settling frames (managed popups
                // can live anywhere, and we cannot see their rect), then dirty
                // exactly the taskbar strip plus the Start-menu rect, which is
                // known because the menu is a window in the DB.
                if (g_mforms_anim != 0 || menu_up || menu_transition || g_over_force_n > 0)
                    dirty_add(0, 0, gfx.width, gfx.height);
                else {
                    dirty_add(0, gfx.height - MANAGED_TASKBAR_H, gfx.width, MANAGED_TASKBAR_H);
                    if (start_menu_open && start_menu_id >= 0) {
                        Win11Window& sm = windows[start_menu_id];
                        dirty_add(sm.x, sm.y, sm.w, sm.h);
                    }
                    // BUG-C1 fix: a managed (C#) popup / sub-menu can appear ANYWHERE
                    // on screen (the overlay paints it but its rect is unknown here),
                    // so its items never reached the LFB -- only the panel background
                    // showed until the next click forced a refresh.  When the overlay
                    // is dirty, also mark every visible window's rect dirty: popups
                    // live over/inside windows, so this guarantees their pixels flip.
                    // (Cheap: only runs on overlay-dirty frames, not every frame.)
                    for (int i = 0; i < window_count; i++) {
                        if (windows[i].visible && !windows[i].minimized)
                            dirty_add(windows[i].x, windows[i].y, windows[i].w, windows[i].h);
                    }
                }
                // BUG-#11: dirty the native Start-menu rect on the transitions
                // too.  The `if (start_menu_open ...)` above is inside the
                // low-animation else branch AND is false on the closing frame, so
                // it can never erase the panel by itself.  native_menu_transition
                // is true on both the open and the close frame, which is exactly
                // when the backdrop pixels have to be flipped.
                if (native_menu_transition && start_menu_id >= 0) {
                    Win11Window& smn = windows[start_menu_id];
                    dirty_add(smn.x, smn.y, smn.w, smn.h);
                }
                if (g_over_force_n > 0) g_over_force_n--;
            }
   // close the overlay pass after removing the full-repaint escalation
            g_over_idle++;
        }
        perf_over_ms += tick_ms_now() - tS;   // stage 3: taskbar / Start overlay
        tS = tick_ms_now();
        // NOTE: the Start menu is now a window in the DB and is drawn by the
        // window loop above (draw_window -> draw_start_menu).  It is no longer
        // drawn here.

        // A Win32 TrackPopupMenu sits above everything, taskbar included.
        draw_win32_popup();
        int ppx, ppy, ppw, pph;
        if (w32_popup_rect(&ppx, &ppy, &ppw, &pph)) dirty_add(ppx, ppy, ppw, pph);

        // Native File Explorer context menu / properties dialog.
        fe_menu_paint();
        if (fe_menu.win >= 0) dirty_add(fe_menu.x, fe_menu.y, fe_menu.w, fe_menu.h);
        fe_info_paint();
        if (fe_info) { int iw = 360, ih = 168; int ix = (gfx.width - iw) / 2, iy = (gfx.height - ih) / 2 - 40; dirty_add(ix, iy, iw, ih); }

        // Floating IME candidate bar for every input surface except the
        // terminal (which draws its own bar inside its window).
        // active_window < 0 is the desktop surface (lock screen / inline
        // rename).  The bar is anchored to the focused field rather than
        // pinned to the top of the screen:
        //   * managed apps publish their caret via Host.SetImeAnchor();
        //   * native / desktop surfaces fall back to a window-relative spot
        //     (or the pointer on the desktop), never the screen topbar.
        if (g_ime_active && g_ime_cand_count > 0 &&
            (active_window < 0 ||
             (active_window < window_count &&
              windows[active_window].app != APP_TERMINAL))) {
            const int bh = 28;
            int bw = ime_bar_width();
            int bx = 8, by = TOPBAR_H + 4;
            int ax = -1, ay = -1;
            bool anchored = false;
            if (active_window >= 0 && active_window < window_count) {
                Win11Window& w = windows[active_window];
                if (mforms_ime_anchor(w.managed_app, &ax, &ay)) {
                    anchored = true;
                    bx = ax;                    // left-align with the field
                    by = ay - bh - 4;          // directly above the caret
                    // Not enough room above (title bar): flip below the line.
                    if (by < w.content_y() + 2) by = ay + g_font_h + 4;
                } else if (g_ime_bar_px >= 0) {
                    // Anchor publish missed a frame (the app only reports it
                    // while it paints).  Keep the last placed position instead
                    // of jumping to a fallback: a mid-composition reposition
                    // looked like the bar "following the mouse".
                    bx = g_ime_bar_px;
                    by = g_ime_bar_py;
                } else {
                    bx = w.x + 9;
                    by = w.content_y() + 44;   // inside the window, near inputs
                }
            } else {
                // Desktop surface.  Anchor ONCE at composition start; do not
                // re-read the pointer every frame, otherwise the bar glides
                // after the mouse for as long as the composition is open.
                if (g_ime_bar_px < 0) {
                    bx = mouse_x;
                    by = mouse_y - bh - 4;
                } else {
                    bx = g_ime_bar_px;
                    by = g_ime_bar_py;
                }
            }
            if (bx < 4) bx = 4;
            if (bx + bw > gfx.width - 4) bx = gfx.width - 4 - bw;
            if (by < TOPBAR_H + 2) by = TOPBAR_H + 2;
            if (by + bh > gfx.height - 4) by = gfx.height - 4 - bh;
            // Erase the bar's previous position before drawing the new one.
            if (g_ime_bar_px >= 0 &&
                (g_ime_bar_px != bx || g_ime_bar_py != by))
                dirty_add(g_ime_bar_px, g_ime_bar_py, g_ime_bar_pw, bh);
            draw_ime_bar(bx, by, bw);
            dirty_add(bx, by, bw, bh);
            g_ime_bar_px = bx; g_ime_bar_py = by; g_ime_bar_pw = bw;
            serial_puts("[IME] bar anchored=");
            serial_putdec(anchored ? 1 : 0);
            serial_puts(" at ");
            serial_putdec(bx); serial_puts(","); serial_putdec(by);
            serial_puts("\n");
        } else {
            // Composition ended: the last bar must be erased from the cache.
            if (g_ime_bar_px >= 0) {
                dirty_add(g_ime_bar_px, g_ime_bar_py, g_ime_bar_pw, 28);
                g_ime_bar_px = -1;
            }
        }

        // Top-right language indicator: CN = Chinese IME, EN = English.
        // BUG-7 fix: this strip used to be gated on `!managed_desk`, so it was
        // NEVER drawn in the normal case -- the managed Win11 shell owns the
        // desktop surface (managed_desk == true), which is exactly when the user
        // needs to see which input mode is active.  Draw it unconditionally now:
        // it sits on the topbar strip, above the managed wallpaper/taskbar, so
        // it is visible in both modes.
        {
            const char* lang = g_ime_cn ? "CN" : "EN";
            int lw = g_ime_cn ? 16 : (2 * g_font_w);
            int lx = gfx.width - 8 - lw - 12;
            Color fg = g_ime_cn ? 0xFFCC00 : C_TOPBAR_TEXT;
            gfx.fill_rect(lx - 4, 0, lw + 8, TOPBAR_H, C_TOPBAR_BG);
            gfx.draw_text_transparent(lx, 8, lang, fg);
            // Flush just this strip so the indicator reaches the LFB even on a
            // frame that did not otherwise repaint the topbar.
            dirty_add(lx - 4, 0, lw + 8, TOPBAR_H);
        }

        // Remote-control security guard overlay (drawn on top of everything)
        draw_remote_guard();

        // Composite the sprite on top.  The backbuffer is cursor-free here
        // (see BUG-CURSOR3 at the top of this function), so this snapshot is
        // always the real background.
        //
        // The old code consulted a "rewritten" heuristic to decide whether to
        // restore here; that heuristic could not see the managed overlay's
        // repaint, which is exactly the taskbar hover highlight case: it
        // restored a stale patch over the new highlight and then snapshotted
        // it.  Erasing at frame start removes the need for the guess entirely.
        // ---- drag ghost: the dragged item follows the pointer ---------
        //  M-063: ICON ONLY.  This used to draw the item's NAME on an accent
        //  plate: a 12 px label riding on the pointer is unreadable, and it
        //  paints the name of the dragged thing over whatever window it
        //  crosses.  Same page shape the kernel's package ghost uses
        //  (winsrv_composite), so desktop drags and window drags look alike.
        if (g_ghost_on && g_ghost_name[0]) {
            int gx = mouse_x + 12, gy = mouse_y + 8;
            if (gx + 36 > gfx.width)  gx = gfx.width - 38;
            if (gy + 42 > gfx.height) gy = gfx.height - 44;
            if (gx < 0) gx = 0;
            if (gy < 0) gy = 0;
            gfx.fill_rect(gx + 2, gy + 2, 22, 28, 0x000E1620);   // shadow
            gfx.fill_rect(gx, gy, 22, 28, 0x00E8EEF7);           // page
            gfx.fill_rect(gx, gy, 22, 1, 0x008FA2BA);            // border
            gfx.fill_rect(gx, gy + 27, 22, 1, 0x008FA2BA);
            gfx.fill_rect(gx, gy, 1, 28, 0x008FA2BA);
            gfx.fill_rect(gx + 21, gy, 1, 28, 0x008FA2BA);
            gfx.fill_rect(gx + 4, gy + 11, 12, 1, 0x009AAAC0);   // ruled lines
            gfx.fill_rect(gx + 4, gy + 15, 12, 1, 0x009AAAC0);
            gfx.fill_rect(gx + 4, gy + 19, 12, 1, 0x009AAAC0);
            gfx.fill_rect(gx + 16, gy + 22, 9, 9, 0x002F7BE0);   // copy badge
            gfx.fill_rect(gx + 18, gy + 26, 5, 1, 0x00FFFFFF);
            gfx.fill_rect(gx + 20, gy + 24, 1, 5, 0x00FFFFFF);
            dirty_add(gx, gy, 36, 42);
        }

        // ---- Package windows (winsrv): composited ABOVE the legacy layers.
        //  Content-only surfaces painted by ring-3 packages; the union rect
        //  is added to the damage list so the existing flip walks it.
        {
            // P2c: one tick of the ring-3 desktop shell before compositing,
            // so the root surface committed by THIS frame is composited
            // from THIS frame's pixels.
            if (g_shell_desktop) pkg_shell_tick();
            WinsrvRect wr;
            if (winsrv_composite(gfx.backbuffer, (int)gfx.width,
                                 (int)gfx.height, &wr)) {
                dirty_add(wr.x, wr.y, wr.w, wr.h);
            }
        }

        if (g_cursor_backend == CURSOR_SOFT && cursor.visible) {
            cursor.save_bg(gfx);
            cursor.draw(gfx);
            dirty_add(cursor.x, cursor.y,
                      MouseCursor::CURSOR_SIZE, MouseCursor::CURSOR_SIZE);
        }

        // Retro pixel / CRT-monitor post-process over the whole backbuffer
        // BEFORE presenting.  The backbuffer is always in the internal 0x00RRGGBB
        // (= BGRx in memory) format, so this path is independent of the real
        // framebuffer pixel format and avoids double-conversion artefacts.
        // Post-process only the region that was actually redrawn this frame.
        // Retained (cached) pixels were already processed when they were
        // first painted and must not be touched again.
        // Walk the damage linked list.  Flip only the damaged rectangles to the
        // LFB.  If their union exceeds 70% of the screen we degrade to a single
        // full-screen flip (cheaper than many small copies).
        // Split `pres` into post-process vs flip so a 32/64 difference (or a
        // before/after optimisation) is attributable to one of them.
        //
        // ---- L7 KTUI compositor overlay (M-069) -------------------------
        // Weak hook, no-op until `ktui demo` attaches a view.  The compositor
        // owns its own dirty tiles; we only need to tell the flipper which
        // screen rectangle the overlay landing changed.
        {
            int ktd[4] = {0, 0, 0, 0};
            if (ktui_comp_overlay &&
                ktui_comp_overlay(gfx.backbuffer, gfx.width, gfx.height, ktd) > 0)
                dirty_add(ktd[0], ktd[1], ktd[2], ktd[3]);
        }
        if (g_dirty_valid) {
            int total = 0;
            for (int n = g_dmg_head; n >= 0; n = g_dnode[n].next)
                total += g_dnode[n].w * g_dnode[n].h;
            perf_dmgpx += (uint32_t)total;
            if (total > (g_sw * g_sh * 7) / 10) {
                uint32_t a = tick_ms_now();
                pixelate_framebuffer();
                uint32_t b2 = tick_ms_now();
                gfx.present();
                uint32_t c = tick_ms_now();
                perf_post_ms += b2 - a; perf_flip_ms += c - b2;
            } else {
                uint32_t a = tick_ms_now();
                for (int n = g_dmg_head; n >= 0; n = g_dnode[n].next) {
                    DmgNode& r = g_dnode[n];
                    pixelate_rect(r.x, r.y, r.w, r.h);
                    gfx.present_rect(r.x, r.y, r.w, r.h);
                }
                // Small rects: not worth splitting further.
                perf_flip_ms += tick_ms_now() - a;
            }
        } else {
            uint32_t a = tick_ms_now();
            pixelate_framebuffer();
            uint32_t b2 = tick_ms_now();
            gfx.present();
            uint32_t c = tick_ms_now();
            perf_post_ms += b2 - a; perf_flip_ms += c - b2;
        }
        perf_pres_ms += tick_ms_now() - tS;   // stage 4: post-process + flip

        // ---- One-shot first-frame stage breakdown (32-bit vs 64-bit perf) ----
        // The [PERF] line above only prints on an 8-frame burst, so the very
        // FIRST render_all -- the one that paints the whole desktop from cold --
        // was never broken down.  Emit the split exactly once so that a 32/64
        // difference -- or a before/after optimisation -- can be attributed to a
        // stage instead of guessed at.
        //   desk = managed desktop layer (C# PaintDesktop / wallpaper blit)
        //   win  = native window compositing
        //   over = taskbar + Start overlay (C# PaintOverlay)
        //   pres = retro post-process + LFB flip
        {
            static bool s_first_perf_done = false;
            if (!s_first_perf_done) {
                s_first_perf_done = true;
                serial_puts("[PERF1] desk="); serial_putdec((int)perf_desk_ms);
                serial_puts(" win=");  serial_putdec((int)perf_win_ms);
                serial_puts(" over="); serial_putdec((int)perf_over_ms);
                serial_puts(" pres="); serial_putdec((int)perf_pres_ms);
                serial_puts(" post="); serial_putdec((int)perf_post_ms);
                serial_puts(" flip="); serial_putdec((int)perf_flip_ms);
                serial_puts(" dmgpx="); serial_putdec((int)perf_dmgpx);
                serial_puts(" px="); serial_putdec((int)(gfx.width * gfx.height));
                serial_puts(" snap="); serial_putdec(g_snap ? 1 : 0);
                serial_puts(" wall="); serial_putdec(g_wall_ok ? 1 : 0);
                serial_puts(" bpp=");  serial_putdec(gfx.bpp);
                serial_puts(" pitch="); serial_putdec(gfx.pitch);
                serial_puts("\n");
            }
        }

        // ---------------------------------------------------------------
        // Frame-rate instrumentation.  Prints AT MOST once per second, so it
        // costs ~40 bytes/s of serial output instead of the previous two
        // per-frame prints (which dominated the frame budget: every character
        // is a polled port write).  Lets the compositor be profiled from the
        // serial console using nothing but external observation.
        // ---------------------------------------------------------------
        fps_frames++;
        uint32_t now_ms = tick_ms_now();
        // Expose the rolling fps to managed code (each app reads it through
        // Host.Fps so the monitor window shows the real compositor rate).
        { uint32_t ddt = (fps_t0 == 0) ? 1u : (now_ms - fps_t0);
          g_native_fps = (uint32_t)(fps_frames * 1000u) / (ddt ? ddt : 1u); }
        // Reset the window whenever we are NOT in a burst, so a burst always
        // measures only its own frames: idle frames accrue dt without raising
        // fps_frames past the gate, so drop them and start fresh next burst.
        if (fps_t0 == 0 || (now_ms - fps_t0) - (uint32_t)fps_frames * 32u > 500u) {
            fps_t0 = now_ms; fps_frames = 1;
        }
        uint32_t dt = now_ms - fps_t0;
        // Print every ~1 s when the TSC clock is calibrated (dt is real ms).
        // When it is NOT (dt is a frame count), also print once we've drawn
        // ~120 frames so a slow shell still reports its (low) fps instead of
        // never printing -- that was the exact reason the old "stutter" felt
        // invisible: the probe only fired at 1000 frames and never did.
        // Print on a real animation burst (>=8 frames spanning >=80 ms) so a
        // single ~160 ms window open/close is enough to report, instead of only
        // firing at 1000 frames (which a short animation never reaches).  Idle
        // frames are 1/sec so they never satisfy fps_frames>=8 and stay silent.
        if ((fps_frames >= 8 && dt >= 80) || dt >= 4000) {
            uint32_t fps = (uint32_t)(((uint64_t)fps_frames * 1000u) / (dt ? dt : 1u));
            serial_puts("[FPS] ");
            serial_putdec((int)fps);
            serial_puts(" fps\n");
            // Per-stage averages (ms/frame): desk = managed desktop layer,
            // win = window compositing, over = taskbar/Start overlay,
            // pres = post-process + flip.  dfull = full desktop repaints,
            // cpaint/cblit = managed content re-rendered vs cached-blitted,
            // dmgkpx = damaged kilopixels/frame.
            uint32_t pf = fps_frames ? fps_frames : 1u;
            serial_puts("[PERF] desk=");
            serial_putdec((int)(perf_desk_ms / pf));
            serial_puts(" win=");
            serial_putdec((int)(perf_win_ms / pf));
            serial_puts(" over=");
            serial_putdec((int)(perf_over_ms / pf));
            serial_puts(" pres=");
            serial_putdec((int)(perf_pres_ms / pf));
            serial_puts(" dfull=");
            serial_putdec((int)perf_deskfull);
            serial_puts(" cpaint=");
            serial_putdec((int)perf_cpaint);
            serial_puts(" cblit=");
            serial_putdec((int)perf_cblit);
            serial_puts(" dmgkpx=");
            serial_putdec((int)(perf_dmgpx / 1000));
            // wall=1 when the cached wallpaper layer was usable (blit path),
            // 0 when the expensive C# bloom had to be repainted.  sn=1 when the
            // desktop snapshot buffer is present (window-erase path).
            serial_puts(" anim=");
            serial_putdec(g_mforms_anim);
            serial_puts(" drp=");
            serial_putdec(g_desk_refresh_pending);
            serial_puts(" ofn=");
            serial_putdec(g_over_force_n);
            serial_puts(" dfn=");
            serial_putdec(g_desk_needs_full ? 1 : 0);
            serial_puts(" fr=");
            serial_putdec((int)fps_frames);
            serial_puts(" wall=");
            serial_putdec(g_wall_ok ? 1 : 0);
            serial_puts(" hov=");
            serial_putdec((int)perf_hover_n);
            serial_puts(" sn=");
            serial_putdec(g_snap ? 1 : 0);
            serial_puts("\n");
            perf_desk_ms = 0; perf_win_ms = 0; perf_over_ms = 0; perf_pres_ms = 0;
            perf_deskfull = 0; perf_cpaint = 0; perf_cblit = 0; perf_dmgpx = 0;
            fps_t0 = now_ms;
            fps_frames = 0;
            telem_frame_end(perf_dmgpx);
            // One-shot: prove the GUI text path is served by the FreeType
            // engine rather than the baked bitmap fonts.  glyphs=0 means the
            // engine was never asked for a GUI glyph.
            {
                static int font_stats_done = 0;
                if (!font_stats_done) {
                    int fgc = 0, fhit = 0, fmiss = 0, fatl = 0;
                    font_engine_glyph_stats(&fgc, &fhit, &fmiss, &fatl);
                    font_stats_done = 1;
                    serial_puts("[K64-FONT] engine serving GUI: glyphs=");
                    serial_putdec(fgc);
                    serial_puts(" hits=");
                    serial_putdec(fhit);
                    serial_puts(" misses=");
                    serial_putdec(fmiss);
                    serial_puts(" atlas=");
                    serial_putdec(fatl);
                    serial_puts("\n");
                }
            }
        }
    }


        void enter_gui() {
        diag_step(110, "enter_gui enter");
        if (!gfx.initialized) { serial_puts("[GUI] No VBE\n"); return; }
        diag_step(111, "enter_gui gfx initialized");
        gfx.enable_vbe_mode();  // Sets BGA mode (emulator) or uses BIOS-set mode (real HW)
        diag_step(112, "enter_gui vbe mode set");
        tim_mark("enter_gui: entry");
        gfx.force_clear_lfb();  // wipe bootuefi/OVMF residue
        tim_mark("enter_gui: clear LFB");
        diag_step(113, "enter_gui lfb cleared");
        serial_puts("[GUI] LFB cleared\n");
        gui_mode = true;
        // Calibrated already by gui_enter() (so the [TIM] marks before this
        // point could report microseconds); only redo it if that failed.
        if (anim_tsc_per_ms == 0) calibrate_tsc();
        g_tim_tsc_per_ms = (uint64_t)anim_tsc_per_ms;
        tim_mark("enter_gui: vbe+cursor");
        telem_init_early();
        telem_init_full();
        telem_app_register("Terminal", 1);
        telem_app_register("Calculator", 2);
        telem_app_register("FileExplorer", 3);
        telem_app_register("TaskManager", 4);
        telem_app_register("ControlPanel", 5);
        telem_app_register("AITodo", 6);
        telem_app_register("Browser", 7);
        last_anim_tsc = rdtsc32();
        cursor.visible = true;       // Make cursor visible on entry
        cursor.saved_valid = false;  // Force background re-capture
        ime_reset();
        serial_puts("[GUI] IME reset done\n");
        tim_mark("enter_gui: telem init");
        render_all();   // draws everything + cursor + presents to screen
        tim_mark("enter_gui: FIRST render_all (desktop painted)");
#if defined(__x86_64__)
        verify_tsc_rate();   // second opinion on the boot clock
#endif
        // Auto-open a Terminal for immediate IME testing
        // (disabled while debugging Win32 window rendering)
        // if (window_count == 0) launch_app(APP_TERMINAL);
        if (g_startup_app_id >= 0) {
            launch_app((AppType)g_startup_app_id);
            g_startup_app_id = -1;
            // A startup app may have exited the GUI (the "Terminal" shortcut
            // drops back to the text shell); don't repaint or log "entered"
            // in that case.
            if (gui_mode) { render_all(); serial_puts("[GUI] Entered GUI mode\n"); }
            return;
        }
        // Reopen the previous session (apps left running when the GUI was
        // exited) if a saved one exists.  The user can clear it with the
        // `session` shell command.
#if defined(__x86_64__)
        // 64-bit: restoring a saved session re-opens managed windows through
        // mforms while the shell is still settling, and the kernel triple
        // faults right here (serial stops between the FIRST render_all mark
        // and "[GUI] Entered GUI mode").  Start with a clean desktop until
        // that path is fixed -- the window set is restored on demand anyway.
        serial_puts("[GE64] session restore skipped\n");
#else
        if (gui_session_restore() > 0) render_all();
#endif
        serial_puts("[GE64] enter_gui tail reached\n");
        serial_puts("[GUI] Entered GUI mode\n");
    }

    // ---- Event handling ----
    void update_clock() {
        if (g_cb.get_time) {
            g_cb.get_time(&clock_h, &clock_m, &clock_s);
        }
    }

    // ---------------------------------------------------------------------
    // True when the pointer rests over the BARE desktop surface: above the
    // managed taskbar strip and not inside any visible, non-minimised window.
    //
    // The managed ICON layer (desktop icons / portal tiles / search bar) is
    // drawn by mforms_paint_desk_icons(), which only runs when the desktop
    // layer is invalidated.  A mouse move never invalidates it, so hovering an
    // icon used to change nothing at all: measured 0/1408 pixels inside the
    // 'This PC' tile while the taskbar Start button changed 306/357 in the very
    // same run (the overlay layer repaints on every frame, the desk layer does
    // not).  gui_tick()'s rest-refresh uses this to ask for an icon-layer
    // repaint; the cheap path (blit cached wallpaper + PaintIcons) is ~10 ms.
    // ---------------------------------------------------------------------
    bool pointer_over_desktop_surface() {
        // Taskbar / Start menu strip is the overlay's business, not the icons'.
        if (mouse_y >= gfx.height - MANAGED_TASKBAR_H) return false;
        for (int i = 0; i < window_count; i++) {
            Win11Window& w = windows[i];
            if (!w.visible || w.minimized) continue;
            if (mouse_x >= w.x && mouse_x < w.x + w.w &&
                mouse_y >= w.y && mouse_y < w.y + w.h) return false;
        }
        return true;
    }

    void handle_mouse_move(int dx, int dy) {
        if (!gui_mode) return;
        telem_mouse_move(dx, dy);
        bool was_drag = (drag_window >= 0 && drag_window < window_count);

        // When we own the cursor (no hardware sprite -- QEMU / headless /
        // VMMDev absent) the previous soft-cursor pixels must be put back
        // *before* the pointer moves, otherwise a stale sprite stays pinned
        // where the pointer last was.
        //
        // BUG-CURSOR2: this used to flip the erased rect to the LFB right here
        // and then redraw + flip again below.  That produced two separate
        // presents per movement: the first one showed a frame with NO cursor
        // A press on a managed window may be a FILE drag: forward the motion
        // (the app decides whether it is inside a draggable row).  No
        // compositing here -- the cursor keeps full rate; the frame driver
        // repaints on its own schedule.
        if (g_win_drag_id >= 0 && mouse_left) {
            mforms_drag(g_win_drag_id, 1, mouse_x - g_win_drag_cx, mouse_y - g_win_drag_cy, -1, 0, 0);
        }
        // Pointer moved with the button held and a desktop icon drag armed:
        // follow the pointer.  mforms_desktop_drag(..,1) repaints the desktop.
        if (g_desk_drag_armed && mouse_left) {
            mforms_desktop_drag(mouse_x, mouse_y, 1);
            // MOUSE PRIORITY: do NOT composite here.  mforms_desktop_drag already
            // set the managed dirty flag, so the throttled frame driver repaints on
            // its own schedule while the cursor keeps moving at full rate.  Calling
            // render_all() from the input path is exactly what made window dragging
            // and the earlier cursor work stutter.
        }
        // (the "cursor blinks while dragging a window" report), and on the drag
        // path -- which returns straight into render_all() -- the vacated rect
        // was never flipped at all, leaving stale pixels behind the gesture.
        // Erase into the backbuffer only; a single flip follows, either here
        // (flip_move) or from render_all(), which consumes erase_pending.
        if (g_cursor_backend == CURSOR_SOFT && cursor.visible && cursor.saved_valid) {
            cursor.erase_to_backbuffer(gfx);
        }

        // The pointer position is always recorded so a later click routes right.
        cursor.x += dx; cursor.y += dy;
        // BUG-#5 fix: the clamp used to subtract the whole 32x32 sprite, so the
        // LOGICAL pointer could never reach the right/bottom screen edge -- the
        // last 31 columns/rows were dead.  A fullscreen window's close button
        // sits at x = width-28..width-4, i.e. inside that dead band, so it was
        // literally unclickable.  Clamp the pointer to the SCREEN
        // [0,width-1] x [0,height-1] (absolute edge reachable) and let the
        // sprite painter clip itself: MouseCursor::save_bg / restore_bg / draw
        // all go through Graphics::get_pixel / put_pixel, which bounds-check
        // and no-op outside the framebuffer, so a sprite hanging off the edge
        // is harmless.
        if (cursor.x < 0) cursor.x = 0;
        if (cursor.y < 0) cursor.y = 0;
        if (cursor.x >= gfx.width)  cursor.x = gfx.width  - 1;
        if (cursor.y >= gfx.height) cursor.y = gfx.height - 1;
        mouse_x = cursor.x;
        mouse_y = cursor.y;
        cursor_backend_sync(cursor.x, cursor.y);

        // ---- P2d: package-window drag + pointer routing ----------------
        //  While the kernel-side winsrv drag is armed (title-bar press),
        //  EVERY motion moves the package window 1:1 and the frame loop
        //  composites it from the next gui_tick on (no render_all here --
        //  the same P0 input-priority rule as the legacy drag below).
        //  Otherwise the motion is delivered as NEX_EV_MOUSE_MOVE to the
        //  window under the pointer (or the shell's root queue on a
        //  miss), which is how package apps track hover today.
        if (g_shell_desktop) {
            if (winsrv_motion(mouse_x, mouse_y, mouse_left ? 1 : 0)) {
                g_drag_repaint_pending = true;   // composite from gui_tick
            }
            // NOTE: no return -- the soft-cursor bookkeeping below still
            // runs (the legacy layers are inert in shell mode, so nothing
            // else consumes the motion).
        }

        // Forward pointer motion to the Linux Guest (no window-drag in progress).
        if (!was_drag && !scroll_drag_win && linux_guest_capture_input()) {
            int rx = 0, ry = 0;
            if (linux_guest_map(mouse_x, mouse_y, rx, ry))
                linux_guest_send(rx, ry, mouse_left ? 1 : 0, 0);
        }

        // A scrollbar drag pans the managed window's content (not the window).
        //
        // BUG-#1 (screen <-> world mapping): the old code mapped the pointer as
        //     rel = pointer - track_origin - 12
        // which forces the thumb top to sit 12 px above the cursor the instant
        // the button goes down and keeps that bias for the whole gesture, so
        // dragging the thumb DOWN yanks the content UP by the grab bias --
        // exactly the reported "drag down, the background moves up" symptom.
        // Preserve the grab offset (scroll_drag_off, captured at mouse-down)
        // instead, so the world offset moves 1:1 with the pointer from the
        // position it was grabbed at:
        //     world = (pointer - track_origin - grab_offset) * range / travel
        if (scroll_drag_win >= 0 && scroll_drag_win < window_count) {
            Win11Window& w = windows[scroll_drag_win];
            int ox = w.x + 1, oy = w.y + TITLE_BAR_H;
            int mw = w.w - 2, mh = w.h - TITLE_BAR_H;
            if (scroll_drag_axis == 1 && mh > 0 && w.scroll_ch > mh) {
                int denom = w.scroll_ch - mh; if (denom < 1) denom = 1;
                int thumb = (mh * mh) / w.scroll_ch;
                if (thumb < 24) thumb = 24;
                if (thumb > mh) thumb = mh;
                int span = mh - thumb; if (span < 1) span = 1;
                int rel = mouse_y - oy - scroll_drag_off;
                if (rel < 0) rel = 0; if (rel > span) rel = span;
                w.scroll_y = rel * denom / span;
                g_drag_repaint_pending = true;   // P0: repaint from gui_tick
            } else if (scroll_drag_axis == 2 && mw > 0 && w.scroll_cw > mw) {
                int denom = w.scroll_cw - mw; if (denom < 1) denom = 1;
                int thumbw = (mw * mw) / w.scroll_cw;
                if (thumbw < 24) thumbw = 24;
                if (thumbw > mw) thumbw = mw;
                int span = mw - thumbw; if (span < 1) span = 1;
                int rel = mouse_x - ox - scroll_drag_off;
                if (rel < 0) rel = 0; if (rel > span) rel = span;
                w.scroll_x = rel * denom / span;
                g_drag_repaint_pending = true;   // P0: repaint from gui_tick
            }
            return;
        }

        // P0 INPUT PRIORITY: dragging must never call render_all() here.  A full
        // composite takes tens of milliseconds in a VM, which blocked the next
        // i8042 poll and made the pointer crawl/jump exactly while dragging.
        // Move the window logically, drop the frosted glass for the duration of
        // the gesture, and let gui_tick() run the actual repaint when the input
        // path is idle.  The pointer itself is still redrawn below with a single
        // present_rect() of its 32x32 box, so it stays at full rate.
        if (was_drag) {
            Win11Window& dw = windows[drag_window];
            dw.x = mouse_x - drag_off_x;
            dw.y = mouse_y - drag_off_y;
            if (dw.y < TOPBAR_H) dw.y = TOPBAR_H;
            g_drag_glass_off      = true;   // blur pass off while moving (P0)
            g_drag_repaint_pending = true;  // gui_tick() owns the composite
            // fall through: the cursor fast path below repaints just the sprite
        }

        // No hardware cursor: repaint the soft cursor at its new position and
        // flip just its rect (the cursor-move fast path).  With a hardware
        // cursor this branch is skipped -- the GPU owns the sprite.
        //
        // Hover feedback (caption buttons, app buttons, desktop icons) can only
        // change through render_all(); flag it here and let gui_tick() repaint
        // once the pointer rests, so moving the mouse stays cheap.
        mouse_hover_pending = true;
        mouse_hover_ms      = tick_ms_now();
        if (g_cursor_backend == CURSOR_SOFT && cursor.visible) {
            cursor.save_bg(gfx);
            cursor.draw(gfx);
            cursor.flip_move(gfx);   // one batched flip: sprite is never absent
        }
    }

    void set_mouse_position(int x, int y) {
        if (!gui_mode) return;
        // BUG-#5 fix: same absolute-edge clamp as handle_mouse_move() -- the
        // pointer must be able to reach the last column/row of the screen so a
        // fullscreen window's title buttons (right edge) stay clickable.
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (x >= gfx.width)  x = gfx.width  - 1;
        if (y >= gfx.height) y = gfx.height - 1;
        // BUG-A1 fix: the absolute-pointer path (USB tablet / VMMDev) moves the
        // cursor in one jump instead of by a delta, so we must erase the PREVIOUS
        // soft-cursor pixels before adopting the new position -- otherwise the old
        // cursor stays pinned on screen (ghost / double cursor).  Mirror the
        // restore-before-move sequence used by handle_mouse_move().
        if (g_cursor_backend == CURSOR_SOFT && cursor.visible && cursor.saved_valid) {
            cursor.erase_to_backbuffer(gfx);   // see handle_mouse_move()
        }
        cursor.x = x; cursor.y = y;
        mouse_x = x; mouse_y = y;
        cursor_backend_sync(x, y);
        if (drag_window >= 0 && drag_window < window_count) {
            windows[drag_window].x = mouse_x - drag_off_x;
            windows[drag_window].y = mouse_y - drag_off_y;
            if (windows[drag_window].y < TOPBAR_H) windows[drag_window].y = TOPBAR_H;
            // P0: same rule as handle_mouse_move -- input never blocks on a
            // composite; mark the frame and let gui_tick() repaint it.
            drag_counter++;
            g_drag_glass_off      = true;
            g_drag_repaint_pending = true;
        }
        // Repaint the soft cursor at the new (absolute) position and flip its rect.
        // Absolute (tablet / VMMDev) pointer: same hover-refresh contract as
        // handle_mouse_move().
        mouse_hover_pending = true;
        mouse_hover_ms      = tick_ms_now();
        if (g_cursor_backend == CURSOR_SOFT && cursor.visible) {
            cursor.save_bg(gfx);
            cursor.draw(gfx);
            cursor.flip_move(gfx);   // one batched flip: sprite is never absent
        }
    }

    void toggle_fullscreen(int i) {
        Win11Window& win = windows[i];
        if (win.fullscreen) {
            win.x = win.restore_x; win.y = win.restore_y;
            win.w = win.restore_w; win.h = win.restore_h;
            win.fullscreen = false;
        } else {
            win.restore_x = win.x; win.restore_y = win.y;
            win.restore_w = win.w; win.restore_h = win.h;
            win.x = 0; win.y = 0;
            win.w = gfx.width; win.h = gfx.height;
            win.fullscreen = true;
        }
        for (int j = 0; j < window_count; j++) windows[j].active = false;
        win.active = true; active_window = i;
    }

    // Returns true if the click was consumed by window i (title button / drag / content)
    bool window_click(int i) {
        Win11Window& win = windows[i];
        if (!win.visible || win.minimized) return false;
        // Title bar region
        if (win.title_contains(mouse_x, mouse_y)) {
            for (int b = 0; b < 4; b++) {
                int bx, by; win.title_btn_rect(b, bx, by);
                if (mouse_x >= bx && mouse_x < bx + 24 &&
                    mouse_y >= by && mouse_y < by + 24) {
                    if (b == 0) {
                        close_window(i);
                    } else if (b == 1) {
                        toggle_fullscreen(i);
                    } else if (b == 2) {
                        // Start a minimize animation (finish_close-style collapse).
                        if (win.anim_state == 0 && !win.minimized) {
                            win.anim_state = 3; // minimizing
                            win.anim_p = 0;
                        }
                    } else { // b == 3 float
                        win.floating = !win.floating;
                        for (int j = 0; j < window_count; j++) windows[j].active = false;
                        win.active = true; active_window = i;
                    }
                    render_all();
                    return true;
                }
            }
            // Title drag (ignore in fullscreen)
            if (!win.fullscreen) {
                drag_window = i;
                drag_off_x = mouse_x - win.x;
                drag_off_y = mouse_y - win.y;
            }
            for (int j = 0; j < window_count; j++) windows[j].active = false;
            win.active = true; active_window = i;
            render_all();
            return true;
        }
        // Content region
        if (win.contains(mouse_x, mouse_y)) {
            for (int j = 0; j < window_count; j++) windows[j].active = false;
            win.active = true; active_window = i;
            handle_app_click(i);
            render_all();
            return true;
        }
        return false;
    }

    // ---- WSL2-style Linux Guest input interception ---------------------
    // When the active window is the Linux Guest, translate the NexOS client
    // coordinates into remote (RFB) coordinates and forward mouse/key via the
    // vnc.input service.  Returns true if the event was consumed by the guest.
    bool linux_guest_capture_input() {
        if (active_window < 0) return false;
        Win11Window& win = windows[active_window];
        if (win.app != APP_LINUX_GUEST) return false;
        // Only capture while the pointer is inside the letterboxed frame area.
        if (!win.lgv.fb || win.lgv.w <= 0 || win.lgv.h <= 0) return false;
        // A backend is always installed (default VNC), so just gate on a frame.
        return true;
    }
    // Inverse-map a client pixel to guest coords; returns false if outside
    // the drawn frame (i.e. inside the black letterbox bars).
    bool linux_guest_map(int px, int py, int& rx, int& ry) {
        Win11Window& win = windows[active_window];
        int lx = px - win.lgv.off_x;
        int ly = py - win.lgv.off_y;
        if (lx < 0 || ly < 0 || lx >= win.lgv.scale_w || ly >= win.lgv.scale_h)
            return false;
        rx = (int)((int64_t)lx * win.lgv.w / win.lgv.scale_w);
        ry = (int)((int64_t)ly * win.lgv.h / win.lgv.scale_h);
        if (rx < 0) rx = 0; if (rx >= win.lgv.w) rx = win.lgv.w - 1;
        if (ry < 0) ry = 0; if (ry >= win.lgv.h) ry = win.lgv.h - 1;
        return true;
    }
    void linux_guest_send(int rx, int ry, int btn, int keysym) {
        lg_send_input(rx, ry, btn, keysym);
    }
    // Map a delivered ASCII char to an RFB/X11 keysym.  Returns 0 if the char
    // cannot (or should not) be forwarded.  Control keys are mapped to their
    // X11 symbols so the guest sees real Enter/Backspace/Tab/Esc events.
    int linux_guest_keysym(char ch) {
        unsigned char c = (unsigned char)ch;
        switch (ch) {
            case 0x08: return 0xFF08; // Backspace
            case 0x09: return 0xFF09; // Tab
            case 0x0D: return 0xFF0D; // Enter (CR)
            case 0x1B: return 0xFF1B; // Escape
            case 0x7F: return 0xFF08; // DEL -> Backspace
            default:
                if (c >= 0x20 && c < 0x7F) return (int)c; // printable ASCII
                return 0;
        }
    }

    // BUG-#6 helper: hit-test the caption buttons (close / fullscreen /
    // minimize / float) of every visible window in z-order and run the same
    // action window_click() would.  Returns true when a button consumed the
    // click.  Order mirrors click_windows_z(): floating windows first, then
    // the active window, then the rest topmost-first -- so the button that
    // is visually on top is the one that responds.
    bool title_button_click() {
        for (int pass = 0; pass < 3; pass++) {
            for (int i = window_count - 1; i >= 0; i--) {
                Win11Window& win = windows[i];
                if (!win.visible || win.minimized) continue;
                if (pass == 0 && !win.floating) continue;
                if (pass == 1 && (win.floating || i != active_window)) continue;
                if (pass == 2 && (win.floating || i == active_window)) continue;
                if (!win.title_contains(mouse_x, mouse_y)) continue;
                for (int b = 0; b < 4; b++) {
                    int bx, by; win.title_btn_rect(b, bx, by);
                    if (mouse_x < bx || mouse_x >= bx + 24) continue;
                    if (mouse_y < by || mouse_y >= by + 24) continue;
                    if (b == 0) {
                        close_window(i);
                    } else if (b == 1) {
                        toggle_fullscreen(i);
                    } else if (b == 2) {
                        // Start a minimize animation (finish_close-style collapse).
                        if (win.anim_state == 0 && !win.minimized) {
                            win.anim_state = 3; // minimizing
                            win.anim_p = 0;
                        }
                    } else { // b == 3 float
                        win.floating = !win.floating;
                        for (int j = 0; j < window_count; j++) windows[j].active = false;
                        win.active = true; active_window = i;
                    }
                    render_all();
                    return true;
                }
            }
        }
        return false;
    }

    void handle_mouse_down() {
        if (!gui_mode) return;
        telem_click_begin();
        // ---- Remote-control security guard: modal overlay ----
        // While the machine is being remotely controlled, the only interactive
        // element is the "缁撴潫鎺у埗" button; every other click is swallowed.
        if (g_remote_active) {
            if (mouse_x >= g_remote_btn_x && mouse_x < g_remote_btn_x + g_remote_btn_w &&
                mouse_y >= g_remote_btn_y && mouse_y < g_remote_btn_y + g_remote_btn_h) {
                gui_remote_end();
            }
            render_all();
            return;
        }
        mouse_left = true;
        mouse_hover_pending = false;   // the click path repaints everything
        start_menu_open = false; // close by default, reopen if clicked

        // ---- P2c: ring-3 shell owns the desktop surface ----
        //  Every click goes through the winsrv path ONLY.  A miss lands in
        //  the shell's root queue (winsrv_mouse handles the fall-through);
        //  the legacy icon/taskbar hit-tests below must never fire, or a
        //  click would launch an invisible legacy app behind the shell.
        if (g_shell_desktop) {
            winsrv_mouse(mouse_x, mouse_y, 1);   // left button down
            render_all();
            return;
        }

        // ---- Package windows (winsrv) sit ABOVE every legacy layer ----
        //  A click inside a package window belongs to that package and must
        //  not reach the desktop / taskbar / legacy windows underneath.
        if (winsrv_hit(mouse_x, mouse_y) >= 0) {
            winsrv_mouse(mouse_x, mouse_y, 1);   // left button down
            render_all();
            return;
        }

        // ---- BUG-#6: window caption buttons have the HIGHEST priority ------
        // They used to be reached only through window_click(), which runs
        // after the taskbar strip, the (now removed) transparency slider and
        // every desktop-surface hit-test.  A fullscreen window puts its close
        // button on the absolute top-right corner of the screen -- the same
        // corner the taskbar tray / slider / overlays also claim -- so the
        // button was routinely swallowed.  Test the three caption buttons of
        // every visible window FIRST, in z-order (floating = topmost), and
        // consume the click before anything else can see it.
        if (title_button_click()) return;

        // WSL2-style Linux Guest: a left-click inside its client area is
        // forwarded to the nested Linux desktop (and does NOT hit-test our
        // own desktop/taskbar/title-bar routing in a way that steals it).
        // We still let the title bar (y < content_y()) drive drag/close so
        // the user can move or close the window normally.
        if (g_remote_active == false && linux_guest_capture_input() &&
            mouse_y >= windows[active_window].content_y()) {
            int rx = 0, ry = 0;
            if (linux_guest_map(mouse_x, mouse_y, rx, ry)) {
                linux_guest_send(rx, ry, 1, 0);   // button 1 = left down
                render_all();
                return;
            }
            // Click inside the window but in the letterbox bars -> ignore
            // (do not let it fall through to NexOS desktop routing).
            render_all();
            return;
        }

        // A Win32 popup menu is modal: a click selects the item under the
        // cursor (WM_COMMAND to its owner) or dismisses the menu.
        if (w32_popup_hit(mouse_x, mouse_y) >= 0) {
            win32_menu_choose(w32_popup_hit(mouse_x, mouse_y));
            render_all();
            return;
        }
        if (win32_menu_active(nullptr, nullptr, nullptr)) {
            win32_menu_dismiss();
            render_all();
            return;
        }

        // ---- Native File Explorer context menu / properties dialog ----
        // These sit on top of everything the native explorer draws, so a
        // click on them is consumed before any window/desktop routing.
        if (fe_info) {
            // Close button box (mirrors fe_info_paint geometry).
            int w = 360, h = 168;
            int x = (gfx.width - w) / 2, y = (gfx.height - h) / 2 - 40;
            int bw = 80, bh = 28, bx = x + w - bw - 14, by = y + h - bh - 12;
            if (mouse_x >= bx && mouse_x < bx + bw && mouse_y >= by && mouse_y < by + bh)
                fe_menu_close();             // hit Close
            else fe_menu_close();            // click anywhere else dismisses too
            render_all();
            return;
        }
        if (fe_menu.win >= 0) {
            int it = fe_menu_hit(mouse_x, mouse_y);
            if (it < 0) { fe_menu_close(); }
            else        { fe_menu_action(it); }
            render_all();
            return;
        }

        // ---- Managed (C#) Win11 shell owns the desktop surface -------
        // Layer order at paint time is wallpaper -> windows -> taskbar,
        // so input has to be tested in the mirror order: taskbar first,
        // then windows, then the desktop icons underneath them.
        if (mforms_has_desktop()) {
            // While the Start menu is up it is modal, exactly as on
            // Windows: every click goes to the shell, and clicking away
            // just dismisses it.
            if (mforms_desktop_menu_open()) {
                int r = mforms_desktop_click(mouse_x, mouse_y);
                gui_invalidate_managed();
                if (r >= 0) launch_app(app_for_managed_kind(r));
                render_all();
                return;
            }
            if (mouse_y >= gfx.height - MANAGED_TASKBAR_H) {
                int r = mforms_desktop_click(mouse_x, mouse_y);
                gui_invalidate_managed();
                if (r >= 0) taskbar_activate(app_for_managed_kind(r));
                render_all();
                return;
            }
            // BUG-#6: the transparency slider grab that used to sit here is
            // gone.  It ran BEFORE click_windows_z(), so a fullscreen window
            // close button under it could never receive the click.
            if (click_windows_z()) return;
            // Desktop icons: a single click only selects (no launch);
            // launching requires a double-click, like Windows.  A second
            // click is a double-click when it lands on the same icon
            // within 500 ms.
            // Arm an icon drag before the click so ONE press can start a drag.
            g_desk_drag_armed = (mforms_desktop_drag(mouse_x, mouse_y, 0) == 1);
            int r = mforms_desktop_click(mouse_x, mouse_y);
            gui_invalidate_managed();
            if (r >= 0) {
                // The Terminal shortcut drops straight to the text shell on
                // a single click (task 1: "open terminal -> close GUI"),
                // bypassing the double-click rule other desktop icons use.
                if (app_for_managed_kind(r) == APP_TERMINAL) {
                    launch_app(APP_TERMINAL);
                    render_all();
                } else {
                    uint32_t now = tick_ms_now();
                    bool is_dbl = (r == (int)dbl_kind) &&
                                  (now - dbl_t) < 500u &&
                                  (mouse_x - dbl_x) < 60 && (mouse_x - dbl_x) > -60 &&
                                  (mouse_y - dbl_y) < 60 && (mouse_y - dbl_y) > -60;
                    dbl_t = now; dbl_kind = (uint32_t)r;
                    dbl_x = mouse_x; dbl_y = mouse_y;
                    if (is_dbl) { launch_app(app_for_managed_kind(r)); render_all(); }
                    else        render_all();   // selection state refresh
                }
            }
            else if (r == -1) render_all();
            return;
        }

        // Check top bar (Start button)
        if (mouse_y < TOPBAR_H) {
            if (mouse_x >= 8 && mouse_x < 52) {
                start_menu_open = true;
                render_all();
                return;
            }
            // Check running app buttons in top bar (toggle minimize)
            int ax = 52 + 16;
            for (int i = 0; i < window_count; i++) {
                if (!windows[i].visible) continue;
                if (windows[i].app == APP_START_MENU) continue;
                int aw = strlen_(windows[i].title) * g_font_w + 24;
                if (mouse_x >= ax && mouse_x < ax + aw) {
                    if (windows[i].minimized) {
                        windows[i].minimized = false;
                        for (int j = 0; j < window_count; j++) windows[j].active = false;
                        windows[i].active = true; active_window = i;
                    } else if (i == active_window) {
                        windows[i].minimized = true;
                        for (int j = 0; j < window_count; j++) windows[j].active = false;
                        active_window = -1;
                        for (int k = window_count - 1; k >= 0; k--)
                            if (windows[k].visible && !windows[k].minimized) {
                                windows[k].active = true; active_window = k; break;
                            }
                    } else {
                        for (int j = 0; j < window_count; j++) windows[j].active = false;
                        windows[i].active = true; active_window = i;
                    }
                    render_all();
                    return;
                }
                ax += aw + 4;
            }
            render_all();
            return;
        }

        // Check start menu (Win11-style: pinned grid + power bar)
        if (start_menu_open) {
            start_menu_open = true;
            const int mw = 380, mh = 248, mx = 8, my = TOPBAR_H + 2;
            // Power bar buttons
            const int pbar_y = my + mh - 44;
            int pw = (mw - 32 - 12) / 2;
            int sx = mx + 16, rx = sx + pw + 12;
            if (mouse_x >= sx && mouse_x < sx + pw && mouse_y >= pbar_y && mouse_y < pbar_y + 32) {
                start_menu_open = false;
                if (g_cb.shutdown) g_cb.shutdown();
                return;
            }
            if (mouse_x >= rx && mouse_x < rx + pw && mouse_y >= pbar_y && mouse_y < pbar_y + 32) {
                start_menu_open = false;
                if (g_cb.reboot) g_cb.reboot();
                return;
            }
            // Pinned grid tiles
            const int tile_w = 80, tile_h = 64, gap = 8;
            const int grid_x = mx + 16, grid_y = my + 40;
            for (int i = 0; i < start_item_count; i++) {
                int col = i % 4, row = i / 4;
                int tx = grid_x + col * (tile_w + gap);
                int ty = grid_y + row * (tile_h + gap);
                if (mouse_x >= tx && mouse_x < tx + tile_w &&
                    mouse_y >= ty && mouse_y < ty + tile_h) {
                    start_menu_open = false;
                    launch_app(start_items[i].app);
                    return;
                }
            }
            start_menu_open = false;
            render_all();
            return;
        }

        // Check portal desktop shortcuts (quick access grid)
        {
            int dw = gfx.width;
            int dy = TOPBAR_H;
            int search_h = 36;
            int sy = dy + 24;
            int grid_y = sy + search_h + 24;
            int tile_w = 80;
            int tile_h = 60;
            int tile_gap = 12;
            int grid_cols = 8;
            int grid_w = grid_cols * tile_w + (grid_cols - 1) * tile_gap;
            if (grid_w > dw - 32) {
                grid_cols = (dw - 32) / (tile_w + tile_gap);
                grid_w = grid_cols * tile_w + (grid_cols - 1) * tile_gap;
            }
            int grid_x = (dw - grid_w) / 2;

            AppType shortcut_apps[] = {
                APP_CONTROL_PANEL, APP_FILE_EXPLORER, APP_TASK_MANAGER,
                APP_MEM_OPTIMIZER, APP_TERMINAL, APP_BROWSER,
                APP_CALCULATOR, APP_ABOUT
            };

            for (int i = 0; i < 8; i++) {
                int col = i % grid_cols;
                int row = i / grid_cols;
                int tx = grid_x + col * (tile_w + tile_gap);
                int ty = grid_y + row * (tile_h + tile_gap);
                if (mouse_x >= tx && mouse_x < tx + tile_w &&
                    mouse_y >= ty && mouse_y < ty + tile_h) {
                    launch_app(shortcut_apps[i]);
                    render_all();
                    return;
                }
            }
        }

        click_windows_z();
    }

    // Hit-test the open windows in correct z-order so a covered lower
    // window's buttons are never clicked through an upper window.
    // Returns true when a window consumed the click.
    bool click_windows_z() {
        // 0) Managed-window scrollbars sit above the content: begin a scroll
        //    drag instead of delivering the click to the app.
        for (int i = window_count - 1; i >= 0; i--) {
            Win11Window& win = windows[i];
            if (!win.visible || win.minimized) continue;
            int ax = scrollbar_hit(win, mouse_x, mouse_y);
            if (ax != 0) {
                scroll_drag_win = i; scroll_drag_axis = ax;
                // BUG-#1: remember where inside the thumb the pointer grabbed
                // it, so the drag keeps that offset for its whole duration
                // (the same convention drag_off_x/y uses for window dragging).
                {
                    int sox = win.x + 1, soy = win.y + TITLE_BAR_H;
                    int smw = win.w - 2, smh = win.h - TITLE_BAR_H;
                    if (ax == 1 && smh > 0 && win.scroll_ch > smh) {
                        int sden = win.scroll_ch - smh; if (sden < 1) sden = 1;
                        int sthumb = (smh * smh) / win.scroll_ch;
                        if (sthumb < 24) sthumb = 24;
                        if (sthumb > smh) sthumb = smh;
                        int stop = soy + (smh - sthumb) * win.scroll_y / sden;
                        if (stop < soy) stop = soy;
                        scroll_drag_off = mouse_y - stop;
                    } else if (ax == 2 && smw > 0 && win.scroll_cw > smw) {
                        int sden = win.scroll_cw - smw; if (sden < 1) sden = 1;
                        int sthumw = (smw * smw) / win.scroll_cw;
                        if (sthumw < 24) sthumw = 24;
                        if (sthumw > smw) sthumw = smw;
                        int sleft = sox + (smw - sthumw) * win.scroll_x / sden;
                        if (sleft < sox) sleft = sox;
                        scroll_drag_off = mouse_x - sleft;
                    } else {
                        scroll_drag_off = 0;
                    }
                }
                for (int j = 0; j < window_count; j++) windows[j].active = false;
                win.active = true; active_window = i;
                render_all();
                return true;
            }
        }
        // 1) Floating windows are always on top
        for (int i = window_count - 1; i >= 0; i--) {
            if (!windows[i].visible || windows[i].minimized || !windows[i].floating) continue;
            if (window_click(i)) return true;
        }
        // 2) Active window
        if (active_window >= 0 && windows[active_window].visible &&
            !windows[active_window].minimized) {
            if (window_click(active_window)) return true;
        }
        // 3) Inactive (non-floating) windows, topmost first
        for (int i = window_count - 1; i >= 0; i--) {
            if (i == active_window) continue;
            if (!windows[i].visible || windows[i].minimized || windows[i].floating) continue;
            if (window_click(i)) return true;
        }
        return false;
    }

    // Taskbar semantics: clicking a running app focuses it; clicking the
    // focused app again minimises it.  Anything else launches.
    void taskbar_activate(AppType app) {
        // The Terminal pin is a shortcut back to the text shell, never a
        // toggle for a (hypothetical) terminal window: always drop the GUI,
        // even if some path ever leaves a terminal window open.  This keeps
        // the taskbar Terminal button working exactly like the desktop one.
        if (app == APP_TERMINAL) { launch_app(app); return; }
        int ex = find_window_for_kind(app);
        if (ex < 0) { launch_app(app); return; }
        if (ex == active_window && !windows[ex].minimized) {
            // Clicking the focused taskbar button again -> animate minimize.
            if (windows[ex].anim_state == 0) {
                windows[ex].anim_state = 3; // minimizing
                windows[ex].anim_p = 0;
            }
            return;
        }
        // Restore if minimized (animate expand); otherwise just focus.
        if (windows[ex].minimized && windows[ex].anim_state == 0) {
            windows[ex].minimized = false;
            windows[ex].anim_state = 4; // restoring
            windows[ex].anim_p = 0;
        }
        for (int j = 0; j < window_count; j++) windows[j].active = false;
        windows[ex].active = true;
        active_window = ex;
    }

    // ---- Snap layouts (纾佽创绐楀彛) ----------------------------------------
    // Dragging a window's title bar into a screen edge or corner tiles it to a
    // half / quarter of the desktop (Windows 11 snap layouts).
    void apply_snap(int id) {
        if (id < 0 || id >= window_count) return;
        Win11Window& w = windows[id];
        const int TASKBAR_H = 48;        // bottom taskbar height
        const int EDGE      = 24;        // snap trigger distance, px
        int avail_y = TOPBAR_H;
        int avail_h = gfx.height - TASKBAR_H - avail_y;
        if (avail_h < 120) return;

        int mx = cursor.x, my = cursor.y;
        bool at_left   = (mx <= EDGE);
        bool at_right  = (mx >= gfx.width - 1 - EDGE);
        bool at_top    = (my <= avail_y + EDGE);
        bool at_bottom = (my >= avail_y + avail_h - 1 - EDGE);
        int  half_w    = gfx.width / 2;
        int  half_h    = avail_h / 2;

        int nx = w.x, ny = w.y, nw = w.w, nh = w.h;
        if      (at_left  && at_top)    { nx = 0;      ny = avail_y;          nw = half_w;             nh = half_h; }
        else if (at_right && at_top)    { nx = half_w; ny = avail_y;          nw = gfx.width - half_w; nh = half_h; }
        else if (at_left  && at_bottom) { nx = 0;      ny = avail_y + half_h; nw = half_w;             nh = avail_h - half_h; }
        else if (at_right && at_bottom) { nx = half_w; ny = avail_y + half_h; nw = gfx.width - half_w; nh = avail_h - half_h; }
        else if (at_left)               { nx = 0;      ny = avail_y;          nw = half_w;             nh = avail_h; }
        else if (at_right)              { nx = half_w; ny = avail_y;          nw = gfx.width - half_w; nh = avail_h; }
        else if (at_top)                { nx = 0;      ny = avail_y;          nw = gfx.width;          nh = avail_h; }
        else {
            // Dropped away from every edge: a tiled window springs back to its
            // pre-snap size and follows the pointer (Windows 11 behaviour).
            if (w.snap) {
                if (w.snap_rw > 0) w.w = w.snap_rw;
                if (w.snap_rh > 0) w.h = w.snap_rh;
                w.snap = 0;
                if (w.x + w.w > gfx.width)          w.x = gfx.width - w.w;
                if (w.y + w.h > avail_y + avail_h)  w.y = avail_y + avail_h - w.h;
                if (w.x < 0)      w.x = 0;
                if (w.y < avail_y) w.y = avail_y;
            }
            return;
        }

        if (!w.snap) {   // remember the free-floating rect before tiling
            w.snap_rx = w.x; w.snap_ry = w.y; w.snap_rw = w.w; w.snap_rh = w.h;
        }
        w.snap = 1;
        w.x = nx; w.y = ny; w.w = nw; w.h = nh;
        w.fullscreen = false;
    }

    // Mouse-wheel scroll: pan the managed window under the pointer when its
    // content overflows vertically.  dz > 0 = wheel up.
    void handle_mouse_wheel(int dz) {
        if (!gui_mode || dz == 0) return;
        for (int i = window_count - 1; i >= 0; i--) {
            Win11Window& w = windows[i];
            if (!w.visible || w.minimized) continue;
            if (!w.contains(mouse_x, mouse_y)) continue;
            if (w.app == APP_MANAGED) {
                int mh = w.h - TITLE_BAR_H;
                int maxy = w.scroll_ch - mh;
                if (maxy <= 0) return;                 // nothing overflows
                w.scroll_y -= dz * 28;
                if (w.scroll_y < 0) w.scroll_y = 0;
                if (w.scroll_y > maxy) w.scroll_y = maxy;
                render_all();
                return;
            } else if (w.app == APP_TERMINAL) {
                // dz > 0 = wheel up -> reveal older lines (scroll up).
                int mh = w.h - TITLE_BAR_H;
                int max_lines = mh / g_font_h;
                int total = 0;
                for (int k = 0; k < w.term_len; k++)
                    if (w.term_buf[k] == '\n') total++;
                int view_total = total + 1;
                int maxscroll = view_total > max_lines ? view_total - max_lines : 0;
                w.term_scroll += dz;
                if (w.term_scroll < 0) w.term_scroll = 0;
                if (w.term_scroll > maxscroll) w.term_scroll = maxscroll;
                render_all();
                return;
            }
        }
    }

    void handle_mouse_up() {
        // ---- P2c: ring-3 shell owns the desktop surface (see
        //  handle_mouse_down).  The release routes through winsrv only.
        if (g_shell_desktop) {
            winsrv_mouse(mouse_x, mouse_y, 0);   // left button up
            render_all();
            return;
        }
        // ---- Package windows (winsrv): release inside a package window
        //  belongs to the package, not to the legacy window underneath.
        if (winsrv_hit(mouse_x, mouse_y) >= 0) {
            winsrv_mouse(mouse_x, mouse_y, 0);   // left button up
            render_all();
            return;
        }
        // Finish a window drag: tell the source which managed window is under
        // the pointer (so it can drop a file into ANOTHER window).
        if (g_win_drag_id >= 0) {
            int src = g_win_drag_id;
            g_win_drag_id = -1;
            int hit_id = -1, hx = 0, hy = 0;
            for (int i = window_count - 1; i >= 0; i--) {
                Win11Window& w = windows[i];
                if (!w.visible || w.minimized || w.managed_app < 0) continue;
                if (!w.contains(mouse_x, mouse_y)) continue;
                hit_id = w.managed_app;
                hx = mouse_x - (w.x + 1);
                hy = mouse_y - w.content_y();
                break;
            }
            mforms_drag(src, 2, mouse_x - g_win_drag_cx, mouse_y - g_win_drag_cy, hit_id, hx, hy);
            // Safety net: whatever the managed side decided, the ghost must not
            // survive the release (a click that never became a drag left it
            // stuck on the pointer before).
            gui_drag_ghost(0, 0);
        }
        // Finish a desktop icon drag (drop: move the icon or pin it).
        if (g_desk_drag_armed) {
            g_desk_drag_armed = false;
            mforms_desktop_drag(mouse_x, mouse_y, 2);
        }
        mouse_left = false;
        // P0: end of gesture -- re-enable the frosted glass (it was degraded to
        // a plain tint while moving) and drop any deferred composite so the
        // repaint below is the one that draws the full-quality chrome.
        bool was_scroll_drag = (scroll_drag_win >= 0);
        g_drag_glass_off       = false;
        g_drag_repaint_pending = false;
        scroll_drag_win = -1;
        scroll_drag_axis = 0;
        scroll_drag_off = 0;
        int dw = drag_window;
        drag_window = -1;

        // Forward the pointer release to the Linux Guest (if its window is
        // active and had captured the button).
        if (linux_guest_capture_input()) {
            int rx = 0, ry = 0;
            if (linux_guest_map(mouse_x, mouse_y, rx, ry))
                linux_guest_send(rx, ry, 0, 0);   // button 0 = all up
        }

        if (dw >= 0 && gui_mode) {
            apply_snap(dw);
            render_all();
        } else if (was_scroll_drag && gui_mode) {
            render_all();   // restore the full-quality chrome after a scroll drag
        }
    }

    // Right mouse button: open the kernel-native context menus.  Only
    // the C# shell (mforms) understands them, so this is a no-op when the
    // legacy desktop is active.
    void handle_mouse_down_right() {
        if (!gui_mode) return;
        // ---- P2f: ring-3 shell owns the desktop surface --------------
        //  Right clicks are context-menu gestures: deliver them through
        //  winsrv with c=NEX_MOUSE_RIGHT (root queue for the taskbar /
        //  wallpaper, window queue for applications).  Never let the
        //  legacy managed-desktop menu code below see a shell click --
        //  that would open a menu the ring-3 shell never paints.
        if (g_shell_desktop) {
            winsrv_mouse_button(mouse_x, mouse_y, 1, 1);
            render_all();
            return;
        }
        // A right-click outside a Win32 popup menu dismisses it; a right
        // click on an item also chooses it (same as the left button).
        if (w32_popup_hit(mouse_x, mouse_y) >= 0) {
            win32_menu_choose(w32_popup_hit(mouse_x, mouse_y));
            render_all();
            return;
        }
        if (win32_menu_active(nullptr, nullptr, nullptr)) {
            win32_menu_dismiss();
            render_all();
            return;
        }
        // A right-click is never part of a left-button double-click; reset
        // the desktop double-click state so the next left click is judged
        // on its own.
        dbl_kind = 0xFFFFFFFFu; dbl_t = 0; dbl_x = -9999; dbl_y = -9999;
        if (!mforms_has_desktop()) return;

        // A menu is already up: any click dismisses / selects it.
        if (mforms_desktop_menu_open()) {
            mforms_desktop_click(mouse_x, mouse_y);
            render_all();
            return;
        }
        // Taskbar strip or wallpaper -> the desktop / taskbar / tray menu.
        if (mouse_y >= gfx.height - MANAGED_TASKBAR_H) {
            mforms_desktop_rclick(mouse_x, mouse_y);
            gui_invalidate_managed();
            render_all();
            return;
        }
        // Otherwise test windows topmost-first for a managed one.
        for (int i = window_count - 1; i >= 0; i--) {
            Win11Window& win = windows[i];
            if (!win.visible || win.minimized) continue;
            // Native File Explorer: right-click builds its own native
            // context menu (managed_app == -1, so the managed route below
            // would skip it and the click would fall through to the
            // desktop wallpaper menu).
            if (win.app == APP_FILE_EXPLORER) {
                if (win.contains(mouse_x, mouse_y)) {
                    fe_menu_open(i, mouse_x, mouse_y);
                    render_all();
                    return;
                }
                continue;
            }
            if (win.managed_app < 0) continue;
            if (win.contains(mouse_x, mouse_y)) {
                // Same client rect as the paint / left-click path: the
                // managed handler receives window-LOCAL coordinates, so
                // using win.y here (instead of content_y()) would shift
                // every right-click down by the title-bar height and hit
                // the wrong file row.
                mforms_rclick(win.managed_app, win.x + 1, win.content_y(),
                              win.w - 2, win.content_h(), mouse_x, mouse_y);
                gui_invalidate_managed();   // force overlay repaint for managed popup
                render_all();
                return;
            }
        }
        // Fall back to the desktop menu (wallpaper).
        mforms_desktop_rclick(mouse_x, mouse_y);
        gui_invalidate_managed();   // force overlay repaint for managed popup
        render_all();
    }

    void handle_app_click(int win_id) {
        Win11Window& win = windows[win_id];
        int x = win.x + 8;
        int y = win.content_y() + 8;
        int w = win.w - 16;
        int h = win.content_h() - 16;

        // ---- Native Win32 app: forward the click as WM_LBUTTONDOWN/UP ----
        if (win.app == APP_WIN32) {
            if (win.w32_index < 0) return;
            int lx = mouse_x - (win.x + 2);
            int ly = mouse_y - (win.content_y() + 2);
            if (lx < 0) lx = 0;
            if (ly < 0) ly = 0;
            uint32_t lp = ((uint32_t)(ly & 0xFFFF) << 16) | (uint32_t)(lx & 0xFFFF);
            win32_window_dispatch(win.w32_index, 0x0201, 1, lp);   // WM_LBUTTONDOWN
            win32_window_dispatch(win.w32_index, 0x0202, 0, lp);   // WM_LBUTTONUP
            // If a BUTTON child control was hit, synthesise a WM_COMMAND so
            // the app's WndProc can react to the click (BN_CLICKED).
            int hit_id = win32_window_button_hit(win.w32_index, lx, ly);
            if (hit_id) {
                serial_puts("[gui] win32 button hit id="); serial_putdec(hit_id); serial_puts("\n");
                win32_window_dispatch(win.w32_index, 0x0111, (uint32_t)hit_id, 0); // WM_COMMAND
            }
            win32_window_repaint(win.w32_index);
            return;
        }

        // ---- Managed (C#) app: route the click into NexOS.Forms ----
        if (win.app == APP_MANAGED) {
            int ox = win.x + 1 - win.scroll_x, oy = win.content_y() - win.scroll_y;
            int mw = win.w - 2, mh = win.content_h();
            mforms_click(win.managed_app, ox, oy, mw, mh, mouse_x, mouse_y);
            // Arm a window drag: the same press may become a file drag.
            g_win_drag_id = win.managed_app;
            g_win_drag_ox = mouse_x - ox;
            g_win_drag_oy = mouse_y - oy;
            g_win_drag_cx = ox;              // client origin on screen
            g_win_drag_cy = oy;
            // Managed apps work in CLIENT pixels: convert before sending.
            mforms_drag(g_win_drag_id, 0, mouse_x - ox, mouse_y - oy, -1, 0, 0);
            return;   // caller repaints
        }

        if (win.app == APP_FILE_EXPLORER) {
            // Check tab clicks
            int tab_w = 70;
            int tab_y = y + 24;
            for (int i = 0; i < 3; i++) {
                int tx = x + i * (tab_w + 4);
                if (mouse_x >= tx && mouse_x < tx + tab_w &&
                    mouse_y >= tab_y && mouse_y < tab_y + 22) {
                    win.selected_item = i;
                    win.sel_file_idx = -1; // reset selection on tab change
                    return;
                }
            }

            // Check file list clicks
            int list_w = 220;
            int list_start_y = y + 24 + 30 + 4; // after title + tabs + separator
            int list_h = win.h - TITLE_BAR_H - 16 - (list_start_y - y);
            if (mouse_x >= x && mouse_x < x + list_w &&
                mouse_y >= list_start_y && mouse_y < list_start_y + list_h) {
                int clicked_line = (mouse_y - list_start_y - 4) / 18;
                if (clicked_line >= 0) {
                    win.sel_file_idx = clicked_line;
                }
                return;
            }
        }
        else if (win.app == APP_CONTROL_PANEL) {
            if (win.cp_category < 0) {
                // Category list view - check category card clicks
                int col_w = (w - 12) / 2;
                int row_h = 64;
                int gap = 8;
                int list_y = y + 24 + 12; // after header + separator

                for (int i = 0; i < 8; i++) {
                    int col = i % 2;
                    int row = i / 2;
                    int cx = x + col * (col_w + gap);
                    int cy = list_y + row * (row_h + gap);
                    if (mouse_x >= cx && mouse_x < cx + col_w &&
                        mouse_y >= cy && mouse_y < cy + row_h) {
                        win.cp_category = i;
                        return;
                    }
                }
            } else {
                // Detail view - check back button
                if (mouse_x >= x && mouse_x < x + 80 &&
                    mouse_y >= y && mouse_y < y + 24) {
                    win.cp_category = -1;
                    return;
                }
                // Check quick action buttons (only in System & Security category)
                if (win.cp_category == 0) {
                    // Calculate button Y positions (same as draw_control_panel)
                    int by = y + 32 + 28 + 8; // after back button + title + separator
                    by += 20 + 8; // "System Information" header + separator
                    // OS line + Arch line + Display line + Memory line + Page usage (if present)
                    by += 18 + 18 + 18 + 18; // 4 info lines
                    if (g_cb.get_used_pages && g_cb.get_total_pages) by += 20 + 24; // progress bar
                    if (g_cb.get_heap_alloc_bytes) by += 18; // heap line
                    by += 8 + 20 + 8; // "Quick Actions" header + separator

                    // Optimize Memory button
                    if (mouse_x >= x && mouse_x < x + 140 &&
                        mouse_y >= by && mouse_y < by + 28) {
                        do_memory_optimize(win_id);
                        return;
                    }
                    // Task Manager button
                    if (mouse_x >= x + 150 && mouse_x < x + 290 &&
                        mouse_y >= by && mouse_y < by + 28) {
                        launch_app(APP_TASK_MANAGER);
                        return;
                    }
                }
            }
        }
        else if (win.app == APP_MEM_OPTIMIZER) {
            // Optimize button
            int by = y + 24 + 20 + 8 + 22 + 26 + 22 + 26; // approximate
            if (mouse_x >= x && mouse_x < x + 160 &&
                mouse_y >= by && mouse_y < by + 32) {
                do_memory_optimize(win_id);
                return;
            }
        }
        else if (win.app == APP_CALCULATOR) {
            // Check calculator buttons
            int cy = y + 44;
            int bw = (w - 20) / 4;
            int bh = 32;
            const char* labels[] = {"7","8","9","+","4","5","6","-","1","2","3","*","0","=","C","/"};
            for (int i = 0; i < 16; i++) {
                int bx = x + (i % 4) * (bw + 4);
                int btn_y = cy + (i / 4) * (bh + 4);
                if (mouse_x >= bx && mouse_x < bx + bw &&
                    mouse_y >= btn_y && mouse_y < btn_y + bh) {
                    calc_button(win_id, labels[i][0]);
                    return;
                }
            }
        }
        else if (win.app == APP_TASK_MANAGER) {
            int search_h = 28;
            int search_w = w - 180;
            // Check search bar click
            if (mouse_x >= x && mouse_x < x + search_w &&
                mouse_y >= y && mouse_y < y + search_h) {
                win.tm_search_focused = true;
                return;
            }
            win.tm_search_focused = false;

            // Check action buttons
            int btn_w = 80;
            int btn_gap = 8;
            int bx = x + search_w + 8;
            // End Task button
            if (mouse_x >= bx && mouse_x < bx + btn_w &&
                mouse_y >= y && mouse_y < y + search_h) {
                // Close selected process window
                if (win.tm_selected_proc >= 0 && win.tm_selected_proc < window_count) {
                    close_window(win.tm_selected_proc);
                }
                return;
            }
            // Run New button
            int bx2 = bx + btn_w + btn_gap;
            if (mouse_x >= bx2 && mouse_x < bx2 + btn_w &&
                mouse_y >= y && mouse_y < y + search_h) {
                launch_app(APP_TERMINAL);
                return;
            }

            // Check process row clicks
            int sum_h = 36;
            int header_h = 24;
            int row_h = 20;
            int table_y = y + search_h + 8 + sum_h + 8 + header_h;
            int max_rows = (h - (table_y - y)) / row_h;

            // Count processes (same as draw_task_manager)
            int nproc = 0;
            for (int i = 0; i < window_count; i++) {
                if (windows[i].visible) nproc++;
            }
            nproc += 4; // Shell + Network + AI + DWM

            for (int i = 0; i < nproc && i < max_rows; i++) {
                int ry = table_y + i * row_h;
                if (mouse_x >= x && mouse_x < x + w &&
                    mouse_y >= ry && mouse_y < ry + row_h) {
                    win.tm_selected_proc = i;
                    return;
                }
            }
        }
        else if (win.app == APP_BROWSER) {
            browser::ensure_init();
            win.browser_url_focused = false;
            // Tab bar: close (x) then switch
            for (int i = 0; i < browser::g_ntabs; i++) {
                if (browser::g_tab_close[i].has(mouse_x, mouse_y)) { browser::close_tab(i); return; }
                if (browser::g_tab_rects[i].has(mouse_x, mouse_y)) { browser::g_active = i; return; }
            }
            if (browser::g_newtab_rect.has(mouse_x, mouse_y)) { browser::new_tab("about:home"); return; }
            // Navigation buttons: back, forward, reload, stop, home
            if (browser::g_nav_rects[0].has(mouse_x, mouse_y)) { browser::go_back(browser::g_active); return; }
            if (browser::g_nav_rects[1].has(mouse_x, mouse_y)) { browser::go_forward(browser::g_active); return; }
            if (browser::g_nav_rects[2].has(mouse_x, mouse_y)) { browser::reload(browser::g_active); return; }
            if (browser::g_nav_rects[3].has(mouse_x, mouse_y)) { browser::stop(browser::g_active); return; }
            if (browser::g_nav_rects[4].has(mouse_x, mouse_y)) { browser::home(browser::g_active); return; }
            // URL field (to the right of the nav buttons)
            if (mouse_x >= browser::g_nav_rects[4].x + browser::g_nav_rects[4].w + 4 &&
                mouse_y >= browser::g_nav_rects[4].y && mouse_y <= browser::g_nav_rects[4].y + browser::g_nav_rects[4].h) {
                // Seed the editable buffer with the active tab's current URL
                const char* cu = browser::g_tabs[browser::g_active].url[0] ? browser::g_tabs[browser::g_active].url : "about:home";
                win.browser_url_len = 0;
                for (int k = 0; cu[k] && win.browser_url_len < 254; k++) win.browser_url[win.browser_url_len++] = cu[k];
                win.browser_url[win.browser_url_len] = 0;
                win.browser_url_focused = true;
                serial_puts("[browser] addr="); serial_puts(win.browser_url); serial_puts("\n");
                return;
            }
            // Bookmarks bar
            for (int i = 0; i < browser::g_nbm; i++) {
                if (browser::g_bm_rects[i].has(mouse_x, mouse_y)) { browser::navigate(browser::g_active, browser::g_bm[i].url); return; }
            }
            // Scrollbar
            if (browser::g_scroll_rect.has(mouse_x, mouse_y)) {
                int sc = browser::g_tabs[browser::g_active].scroll + ((mouse_y > browser::g_scroll_rect.y + browser::g_scroll_rect.h/2) ? 60 : -60);
                if (sc < 0) sc = 0;
                if (browser::g_scroll_max > 0 && sc > browser::g_scroll_max) sc = browser::g_scroll_max;
                browser::g_tabs[browser::g_active].scroll = sc;
                return;
            }
            // Clickable hyperlink
            char href[256];
            if (browser::hit_link(mouse_x, mouse_y, href)) { browser::navigate(browser::g_active, href); return; }
        }
        else if (win.app == APP_AIAGENT) {
            // Run / Cloud / Abort / Clear buttons (geometry from agent_rects).
            int bx, by, bw, bh;
            for (int i = 0; i < 4; i++) {
                agent_rects(x, y, w, h, i, bx, by, bw, bh);
                if (mouse_x >= bx && mouse_x < bx + bw &&
                    mouse_y >= by && mouse_y < by + bh) {
                    if      (i == 0) gui_agent_submit(win);          // Run
                    else if (i == 1) win.agent_cloud = !win.agent_cloud; // Cloud toggle
                    else if (i == 2) agent_abort();                   // Abort
                    else             agent_trace_reset();             // Clear
                    return;
                }
            }
        }
    }

    void calc_button(int win_id, char ch) {
        Win11Window& win = windows[win_id];
        if (ch >= '0' && ch <= '9') {
            int digit = ch - '0';
            if (win.calc_new_input) {
                win.calc_display = digit;
                win.calc_new_input = false;
            } else {
                win.calc_display = win.calc_display * 10 + digit;
            }
        } else if (ch == 'C') {
            win.calc_display = 0;
            win.calc_prev = 0;
            win.calc_op = 0;
            win.calc_new_input = true;
        } else if (ch == '+' || ch == '-' || ch == '*' || ch == '/') {
            win.calc_prev = win.calc_display;
            win.calc_op = (ch == '+') ? 1 : (ch == '-') ? 2 : (ch == '*') ? 3 : 4;
            win.calc_new_input = true;
        } else if (ch == '=') {
            switch (win.calc_op) {
                case 1: win.calc_display = win.calc_prev + win.calc_display; break;
                case 2: win.calc_display = win.calc_prev - win.calc_display; break;
                case 3: win.calc_display = win.calc_prev * win.calc_display; break;
                case 4: win.calc_display = win.calc_display != 0 ? win.calc_prev / win.calc_display : 0; break;
            }
            win.calc_op = 0;
            win.calc_new_input = true;
        }
    }

    void do_memory_optimize(int win_id) {
        Win11Window& win = windows[win_id];
        // Record before
        if (g_cb.get_used_pages && g_cb.get_total_pages) {
            uint32_t used = g_cb.get_used_pages();
            win.mem_before_kb = used * 4; // 4KB per page
        }
        if (g_cb.get_heap_alloc_bytes) {
            win.mem_before_kb += g_cb.get_heap_alloc_bytes() / 1024;
        }

        // Call kernel optimization
        if (g_cb.optimize_memory) {
            g_cb.optimize_memory();
            serial_puts("[GUI] Memory optimization triggered\n");
        }

        // Record after
        if (g_cb.get_used_pages && g_cb.get_total_pages) {
            uint32_t used = g_cb.get_used_pages();
            win.mem_after_kb = used * 4;
        }
        if (g_cb.get_heap_alloc_bytes) {
            win.mem_after_kb += g_cb.get_heap_alloc_bytes() / 1024;
        }

        win.mem_optimized = true;
    }

    // =================================================================
    //  Native Win32 application window
    //  The PE32 app paints into a GDI display list (win32.cpp); here we
    //  rasterize that list into the window's client area.
    // =================================================================
    void draw_win32_app(int id, int x, int y, int w, int h) {
        Win11Window& win = windows[id];

        // Win32 default client background (COLOR_WINDOW)
        gfx.fill_rect(x, y, w, h, 0xF0F0F0);
        gfx.draw_rect(x, y, w, h, 0xA8A8A8);

        if (win.w32_index < 0) {
            gfx.draw_text(x + 10, y + 10, "[Win32] process has exited", 0x808080, 0xF0F0F0);
            return;
        }

        const W32DrawCmd* cmds = nullptr;
        int n = win32_window_cmds(win.w32_index, &cmds);
        if (n <= 0 || !cmds) {
            gfx.draw_text(x + 10, y + 10, "[Win32] no paint output", 0x808080, 0xF0F0F0);
            char fb[64];
            fb[0] = 0;
            int p = 0;
            const char* s = "file: ";
            while (*s && p < 60) fb[p++] = *s++;
            for (int i = 0; win.w32_file[i] && p < 60; i++) fb[p++] = win.w32_file[i];
            fb[p] = 0;
            gfx.draw_text(x + 10, y + 30, fb, 0x808080, 0xF0F0F0);
            return;
        }

        int cl = x, ct = y, cr = x + w, cb = y + h;

        for (int i = 0; i < n; i++) {
            const W32DrawCmd& c = cmds[i];
            int rx = x + c.x;
            int ry = y + c.y;
            int rw = c.w;
            int rh = c.h;

            switch (c.kind) {
            case W32_CMD_FILLRECT:
            case W32_CMD_FRAMERECT: {
                if (rw < 0) { rx += rw; rw = -rw; }
                if (rh < 0) { ry += rh; rh = -rh; }
                if (rx < cl) { rw -= (cl - rx); rx = cl; }
                if (ry < ct) { rh -= (ct - ry); ry = ct; }
                if (rx + rw > cr) rw = cr - rx;
                if (ry + rh > cb) rh = cb - ry;
                if (rw <= 0 || rh <= 0) break;
                if (c.kind == W32_CMD_FILLRECT) gfx.fill_rect(rx, ry, rw, rh, c.color);
                else                            gfx.draw_rect(rx, ry, rw, rh, c.color);
                break;
            }
            case W32_CMD_ELLIPSE: {
                if (rw <= 0 || rh <= 0) break;
                int ecx = rx + rw / 2, ecy = ry + rh / 2;
                int r = (rw < rh ? rw : rh) / 2;
                if (ecx - r < cl || ecy - r < ct || ecx + r > cr || ecy + r > cb) {
                    if (ecx < cl || ecx > cr || ecy < ct || ecy > cb) break;
                    int m = ecx - cl; if (cr - ecx < m) m = cr - ecx;
                    if (ecy - ct < m) m = ecy - ct;
                    if (cb - ecy < m) m = cb - ecy;
                    if (r > m) r = m;
                }
                if (r > 0) gfx.fill_circle(ecx, ecy, r, c.color);
                break;
            }
            case W32_CMD_LINE: {
                int x0 = rx, y0 = ry;
                int x1 = rx + rw, y1 = ry + rh;
                if (x0 < cl) x0 = cl;
                if (x0 > cr) x0 = cr;
                if (x1 < cl) x1 = cl;
                if (x1 > cr) x1 = cr;
                if (y0 < ct) y0 = ct;
                if (y0 > cb) y0 = cb;
                if (y1 < ct) y1 = ct;
                if (y1 > cb) y1 = cb;
                gfx.draw_line(x0, y0, x1, y1, c.color);
                break;
            }
            case W32_CMD_BUTTON: {
                if (rw <= 0) rw = 76;
                if (rh <= 0) rh = 26;
                if (rx + rw > cr) rw = cr - rx;
                if (ry + rh > cb) rh = cb - ry;
                if (rw <= 4 || rh <= 4) break;
                gfx.fill_rounded_rect(rx, ry, rw, rh, 3, 0xE1E1E1);
                gfx.draw_rounded_rect(rx, ry, rw, rh, 3, 0x808080);
                int tw = strlen_(c.text) * g_font_w;
                int tx = rx + (rw - tw) / 2;
                int ty = ry + (rh - g_font_h) / 2;
                if (tx < rx + 2) tx = rx + 2;
                gfx.draw_text(tx, ty, c.text, 0x101010, 0xE1E1E1);
                break;
            }
            case W32_CMD_TEXT: {
                if (rx >= cr || ry >= cb) break;
                if (ry + g_font_h > cb) break;
                if (c.bkcolor == 0xFFFFFFFF)
                    gfx.draw_text_utf8_transparent(rx, ry, c.text, c.color);
                else
                    gfx.draw_text_utf8(rx, ry, c.text, c.color, c.bkcolor);
                break;
            }
            case W32_CMD_PIXEL: {
                if (rx >= cl && rx < cr && ry >= ct && ry < cb)
                    gfx.fill_rect(rx, ry, 1, 1, c.color);
                break;
            }
            default: break;
            }
        }
    }

    // Map a native AppType to the managed NexOS.Forms.Kind index the C#
    // shell understands.  -1 means "no managed equivalent, stay native".
    // Indices must agree with csharp/apps/Shell/Shell.cs (Kind.*).
    static int managed_kind_for(AppType app) {
        switch (app) {
            case APP_CONTROL_PANEL: return 0;   // Kind.ControlPanel
            case APP_FILE_EXPLORER: return 1;   // Kind.FileExplorer
            case APP_TASK_MANAGER:  return 2;   // Kind.TaskManager
            case APP_TERMINAL:      return 3;   // Kind.Terminal
            case APP_CALCULATOR:    return 4;   // Kind.Calculator
            case APP_ABOUT:         return 5;   // Kind.About
            case APP_MEM_OPTIMIZER: return 6;   // Kind.MemOptimizer
            case APP_NOTEPAD:       return 7;   // Kind.Notepad (managed only)
            case APP_BROWSER:       return 8;   // Kind.Browser
            case APP_AISETUP:       return 9;   // Kind.AiSetup
            case APP_AIAGENT:       return 10;  // Kind.AiAgent
            case APP_DEMO:          return 11;  // Kind.Demo
            case APP_NETTOOLS:      return 12;  // Kind.NetTools
            case APP_AILAUNCHER:    return 13;  // Kind.AiLauncher
            case APP_NETDEFENSE:    return 14;  // Kind.NetDefense
            case APP_WEBVIEW:       return 15;  // Kind.WebView
            case APP_VIDEOPLAYER:   return 16;  // Kind.VideoPlayer
            case APP_AUDIOPLAYER:   return 17;  // Kind.AudioPlayer
            case APP_AICHAT:        return 18;  // Kind.AiChat
            case APP_BUGREPORT:     return 19;  // Kind.BugReport
            case APP_AIWORKBENCH:   return 20;  // Kind.AiWorkbench
            default:                return -1;   // Win32 stay native
        }
    }

    // Inverse of managed_kind_for: turn the Kind the C# shell asked for
    // back into the AppType launch_app understands.
    static AppType app_for_managed_kind(int kind) {
        switch (kind) {
            case 0: return APP_CONTROL_PANEL;
            case 1: return APP_FILE_EXPLORER;
            case 2: return APP_TASK_MANAGER;
            case 3: return APP_TERMINAL;
            case 4: return APP_CALCULATOR;
            case 5: return APP_ABOUT;
            case 6: return APP_MEM_OPTIMIZER;
            case 7: return APP_NOTEPAD;
            case 8: return APP_BROWSER;
            case 9: return APP_AISETUP;
            case 10: return APP_AIAGENT;
            case 11: return APP_DEMO;
            case 12: return APP_NETTOOLS;
            case 13: return APP_AILAUNCHER;
            case 14: return APP_NETDEFENSE;
            case 15: return APP_WEBVIEW;
            case 16: return APP_VIDEOPLAYER;
            case 17: return APP_AUDIOPLAYER;
            case 18: return APP_AICHAT;
            case 19: return APP_BUGREPORT;
            case 20: return APP_AIWORKBENCH;
            default: return APP_NONE;
        }
    }

    // First visible window that *is* this application, or -1.  Clicking a
    // taskbar/desktop icon for a running app focuses it (and un-minimises
    // it) rather than opening a duplicate, which is what Windows does.
    int find_window_for_kind(AppType app) const {
        for (int i = window_count - 1; i >= 0; i--)
            if (windows[i].visible && windows[i].launch_kind == app) return i;
        return -1;
    }

    // Close (fade out) every visible window of a given app kind.  Used by
    // the taskbar right-click "Close window" / "End process" menu.
    void close_window_for_kind(AppType app) {
        for (int i = 0; i < window_count; i++) {
            if (windows[i].visible && windows[i].launch_kind == app)
                close_window(i);
        }
    }

    // Loads and EXECUTES a native Windows PE image (.exe) through the
    // win32_run / win64_run loader and surfaces the windows it creates on
    // the desktop -- exactly what `winapp <file>` does at the prompt.
    // Defined below (after gui_launch_win32).
    int launch_pe_exe(const char* filename);

    // The desktop "Browser" icon runs a real PE.  This tree is 32-bit only,
    // so the browser shell is Internet Explorer built for i386 (PE32).
    int launch_browser_pe(void) {
        if (launch_pe_exe("iexplore.exe") > 0) return 1;
        serial_puts("[GUI] iexplore.exe did not load\n");
        return 0;
    }

        static int telem_kind_from_app(AppType a) {
        switch (a) {
            case APP_TERMINAL:      return 1;
            case APP_CALCULATOR:    return 2;
            case APP_FILE_EXPLORER: return 3;
            case APP_TASK_MANAGER:  return 4;
            case APP_CONTROL_PANEL: return 5;
            case APP_AIAGENT:       return 6;
            case APP_BROWSER:       return 7;
            case APP_NOTEPAD:       return 8;
            default:                return 0;
        }
    }

    void launch_app_impl(AppType app, bool force_new) {
        int tk = telem_kind_from_app(app);
        telem_app_launch_start(tk);
        // The Terminal is opened as a managed C# GUI window (just like
        // Notepad/Browser) so it gets the same Chinese-IME support on every
        // keypress (Shift toggles 中文/EN, pinyin commits via mforms_key).
        // The text-mode shell remains reachable by exiting the GUI (Esc on
        // the desktop); this entry point no longer drops out of the GUI.

        // The desktop "Browser" icon is a REAL WinPE-style binary loaded
        // and executed by the PE loader (iexplore.exe, PE32 i386).  Route it
        // through the same winapp path and fall back to the managed
        // BrowserApp only if the image is missing or fails to load, so the
        // icon never dead-ends.
        if (app == APP_BROWSER) {
            if (launch_browser_pe() > 0) return;
            serial_puts("[GUI] no PE browser available; using managed browser\n");
        }

        int gw = gfx.width;
        int gh = gfx.height;
        int ww, wh, wx, wy;
        const char* title = "";

        switch (app) {
            case APP_CONTROL_PANEL:
                ww = 520; wh = 440; title = "Control Panel"; break;
            case APP_FILE_EXPLORER:
                ww = 520; wh = 360; title = "File Explorer"; break;
            case APP_TASK_MANAGER:
                ww = 560; wh = 420; title = "Task Manager"; break;
            case APP_MEM_OPTIMIZER:
                ww = 360; wh = 320; title = "Memory Optimizer"; break;
            case APP_CALCULATOR:
                ww = 220; wh = 240; title = "Calculator"; break;
            case APP_TERMINAL:
                ww = 400; wh = 280; title = "Terminal"; break;
            case APP_ABOUT:
                ww = 360; wh = 360; title = "About NexOS"; break;
            case APP_NOTEPAD:
                ww = 480; wh = 360; title = "Notepad"; break;
            case APP_BROWSER:
                ww = 600; wh = 440; title = "Web Browser"; break;
            case APP_AISETUP:
                ww = 380; wh = 320; title = "AI Setup"; break;
            case APP_AIAGENT:
                ww = 420; wh = 440; title = "AI Agent"; break;
            case APP_DEMO:
                ww = 600; wh = 660; title = "Demo"; break;
            case APP_NETTOOLS:
                ww = 640; wh = 560; title = "Net Tools"; break;
            case APP_AILAUNCHER:
                ww = 640; wh = 480; title = "AI Launcher"; break;
            case APP_NETDEFENSE:
                ww = 640; wh = 520; title = "Net Defense"; break;
            case APP_WEBVIEW:
                ww = 720; wh = 560; title = "WebView (Linux VNC)"; break;
            case APP_VIDEOPLAYER:
                ww = 560; wh = 420; title = "Video Player"; break;
            case APP_AUDIOPLAYER:
                ww = 420; wh = 320; title = "Audio Player"; break;
            case APP_AICHAT:
                ww = 520; wh = 440; title = "AI 对话"; break;
            case APP_BUGREPORT:
                ww = 640; wh = 520; title = "Bug 上报"; break;
            case APP_AIWORKBENCH:
                ww = 760; wh = 540; title = "AI 工作台"; break;
            case APP_LINUX_GUEST:
                // WSL2-style seamless Linux desktop: a large window so the
                // nested Linux GUI has room to breathe.
                ww = 760; wh = 560; title = "Linux"; break;
            default: return;
        }

        // Already running?  Focus + restore instead of stacking a clone.
        if (!force_new)
        {
            // force_new: same-app multi-instance (two File Explorers, etc.)
            int ex = find_window_for_kind(app);
            if (ex >= 0) {
                windows[ex].minimized = false;
                for (int j = 0; j < window_count; j++) windows[j].active = false;
                windows[ex].active = true;
                active_window = ex;
                return;
            }
        }

        wx = (gw - ww) / 2;
        wy = (gh - wh) / 2;
        // Offset for cascading
        wy += TOPBAR_H + 10;
        if (wy + wh > gh - 10) wy = gh - wh - 10;

        // ---- Prefer the C# implementation for every app that has one ----
        // The whole point of the managed shell: these windows are painted
        // and driven entirely by NexOS.Forms.  Fall back to the legacy
        // native drawer only if the shell failed to load.
        // APP_AIAGENT is forced to the native drawer: its managed Kind.AiAgent
        // form faults inside the CLR (Shell::Open(10)), and a CLR fault there
        // takes the whole managed desktop paint down with it -> black screen.
        // The native draw_agent renderer is complete (trace / buttons / input).
        // ---- standalone applications ------------------------------------
        // Notepad is a REAL standalone assembly (csharp/apps/mex/Notepad,
        // loaded into its own CLR slot).  Opening it through Shell::Open
        // instantiated the shell-side COPY instead, so the window kept the old
        // appearance even though Notepad.mex was loaded and its entry point had
        // run.  -2 marks "standalone slot app" and routes to the branch below.
        // APP_AIAGENT is no longer forced onto the native draw_agent: the
        // old CLR fault was an in-shell-app problem, and AiAgent now lives
        // in its own .mex / own CLR slot.  Only the Linux VNC guest stays
        // native (it has no managed equivalent).
        int mkind = (app == APP_LINUX_GUEST) ? -1
                  : (app == APP_NOTEPAD) ? -2
                  : managed_kind_for(app);
        if (mkind == -2 && NexOS_HAVE_MFORMS) {
            serial_puts("[gui] opening standalone app ");
            serial_putdec((int)app);
            serial_puts("\n");
            int slot = mforms_standalone_slot_for((int)app);
            int mid  = mforms_open_standalone(mforms_standalone_mex((int)app), slot);
            if (mid >= 0) {
                int wid = create_window(wx, wy, ww, wh, title, APP_MANAGED);
                if (wid >= 0) {
                    windows[wid].managed_app = mid;
                    windows[wid].launch_kind = app;
                    // mforms_open_standalone() already bound this handle to
                    // its own CLR slot.  Re-binding it with the hint slot here
                    // would point every event at the wrong assembly.
                    const char* mt = mforms_title(mid);
                    if (mt && mt[0]) {
                        int tl = strlen_(mt); if (tl > 39) tl = 39;
                        memcpy_(windows[wid].title, mt, tl);
                        windows[wid].title[tl] = 0;
                    }
                    for (int j = 0; j < window_count; j++) windows[j].active = false;
                    windows[wid].active = true;
                    active_window = wid;
                    render_all();
                }
                return;
            }
            serial_puts("[gui] standalone open failed; falling back to the shell\n");
            // mkind=-1 used to skip the managed block below AND then hit
            // "if (app == APP_NOTEPAD) return", so a failed standalone launch
            // produced NO window at all.  Fall back to the shell-managed copy.
            mkind = managed_kind_for(app);
        }
        if (mkind >= 0 && mforms_ready()) {
            int mid = mforms_open(mkind);
            // BUG-9: mforms_open now refuses (returns -1, with the reason in
            // mforms_report()) when the managed app cannot be instantiated --
            // unbound icall, managed-heap exhaustion, or a ctor fault.  Before
            // that, the code still created the window and handed the client area
            // to an app that paints nothing: because the body is alpha-blended
            // glass the user got a transparent, contentless ".mex window".
            // Log the reason once so the failure is diagnosable, then fall
            // through to the native drawer below.
            if (mid < 0) {
                serial_puts("[gui] managed open refused for app ");
                serial_putdec((int)app);
                serial_puts(" (mkind ");
                serial_putdec(mkind);
                serial_puts("): ");
                serial_puts(mforms_report());
                serial_puts("\n");
            }
            if (mid >= 0) {
                int wid = create_window(wx, wy, ww, wh, title, APP_MANAGED);
                // BUG-9: the window could not be created (slot table full).
                // Release the managed app instead of leaking its id: an orphan
                // id is never painted but keeps its state in the managed heap
                // forever, which is one of the ways the shell ran out of room.
                if (wid < 0) {
                    serial_puts("[gui] create_window failed for managed app ");
                    serial_putdec(mid);
                    serial_puts(" -- releasing it\n");
                    mforms_close(mid);
                    return;
                }
                if (wid >= 0) {
                    windows[wid].managed_app = mid;
                    windows[wid].launch_kind = app;   // for taskbar / focus
                    // Title chosen by the managed app, when it offers one.
                    const char* mt = mforms_title(mid);
                    if (mt && mt[0]) {
                        int tl = strlen_(mt); if (tl > 39) tl = 39;
                        memcpy_(windows[wid].title, mt, tl);
                        windows[wid].title[tl] = 0;
                    }
                    // Give the freshly opened managed window keyboard focus so
                    // it receives keystrokes immediately (e.g. the AI goal box
                    // must accept typing without the user clicking it first).
                    serial_puts("[gui] managed focus wid="); serial_putdec(wid); serial_puts("\n");
                    for (int j = 0; j < window_count; j++) windows[j].active = false;
                    windows[wid].active = true;
                    active_window = wid;
                    // Apply the one-shot demo prefill (boot flag 0x5020) to the
                    // AI Agent goal box so the auto-opened desktop shows a
                    // ready-to-run goal.
                    if (app == APP_AIAGENT && g_agent_prefill) {
                        int pl = 0;
                        while (g_agent_prefill[pl] && pl < 255)
                            windows[wid].term_input[pl] = g_agent_prefill[pl], pl++;
                        windows[wid].term_input_len = pl;
                        windows[wid].term_input[pl] = 0;
                        g_agent_prefill = 0;
                    }
                }
                return;
            }
        }

        // Fallback: the legacy native drawer.  Notepad never had one, so
        // without a managed shell there is simply nothing to open.
        if (app == APP_NOTEPAD) return;
        int id = create_window(wx, wy, ww, wh, title, app);
        if (id >= 0) windows[id].launch_kind = app;
        if (id >= 0 && app == APP_LINUX_GUEST) {
            // One-click seamless launch: the window opens immediately showing
            // "Starting Linux...", and the active backend (driven from
            // render_all) boots the nested Linux VM and connects in the
            // background.  No blocking, no VM/VNC visible to the user.
            windows[id].lgv.fb = nullptr;
            windows[id].lgv.w = windows[id].lgv.h = 0;
            lg_ensure_init();
            lg_launch();
        }
        if (id >= 0 && app == APP_TERMINAL) {
            // Initialize terminal
            Win11Window& win = windows[id];
            strcpy_(win.term_buf, "NexOS Terminal v2.0\nType 'help' for commands.\n\n");
            win.term_len = strlen_(win.term_buf);
            win.term_scroll = 0;
        }
        // AI Agent native window: apply the one-shot demo prefill (boot flag
        // 0x5020).  The managed branch above handles the (now-disabled) managed
        // path; APP_AIAGENT is forced native, so it must be applied here too.
        if (id >= 0 && app == APP_AIAGENT && g_agent_prefill) {
            int pl = 0;
            while (g_agent_prefill[pl] && pl < 255)
                windows[id].term_input[pl] = g_agent_prefill[pl], pl++;
            windows[id].term_input_len = pl;
            windows[id].term_input[pl] = 0;
            g_agent_prefill = 0;
        }
    }

    // Reuse-or-focus (desktop icons, taskbar pins): the Windows behaviour.
    void launch_app(AppType app) { launch_app_impl(app, false); }
    // Always create another window of the same app ("New window").
    void launch_app_new_instance(AppType app) { launch_app_impl(app, true); }

    // ---- Open a Windows executable file inside the GUI ----
    // Detects the file type (via winloader) and opens a viewer window.
    // For .bat/.ps1 scripts the engine actually executes them and the
    // output is shown inside the GUI window.
    void open_file_in_gui(const char* filename, const char* args) {
        if (!filename) return;
        // 鍒涘缓绐楀彛
        int gw = gfx.width, gh = gfx.height;
        int ww = 460, wh = 320;
        int wx = (gw - ww) / 2, wy = TOPBAR_H + 40;
        int id = create_window(wx, wy, ww, wh, filename, APP_FILE_EXPLORER);
        if (id < 0) return;
        Win11Window& win = windows[id];
        // 鍏堟樉绀烘枃浠跺ご淇℃伅
        char* dst = win.term_buf;
        int   len = 0;
        const char* hdr = "=== NexOS Windows App Launcher ===\n\nFile: ";
        while (*hdr && len < 1023) dst[len++] = *hdr++;
        while (*filename && len < 1023) dst[len++] = *filename++;
        dst[len++] = '\n';
        if (args && args[0]) {
            const char* an = "Args: ";
            while (*an && len < 1023) dst[len++] = *an++;
            while (*args && len < 1023) dst[len++] = *args++;
            dst[len++] = '\n';
        }
        dst[len++] = '\n';
        dst[len] = 0;
        win.term_len = len;
        // 瀹為檯鎵ц winloader (BAT/PS1 寮曟搸鎵ц, PE/COM 妫€娴? 鎹曡幏杈撳嚭
        if (g_cb.read_file) {
            // 鍏堢‘璁ゆ枃浠跺瓨鍦?
            static uint8_t probe[4];
            int rd = g_cb.read_file(0, filename, probe, sizeof(probe));
            if (rd < 0) rd = g_cb.read_file(1, filename, probe, sizeof(probe));
            if (rd >= 0) {
                // winloader_capture_run 杈撳嚭鍒扮獥鍙ｇ紦鍐?
                static char wl_out[1800];
                winloader_capture_run(filename, args ? args : "", wl_out, sizeof(wl_out));
                // 杩藉姞杈撳嚭鍒扮獥鍙?
                int o = 0;
                while (wl_out[o] && len < 1023) dst[len++] = wl_out[o++];
                dst[len] = 0;
                win.term_len = len;
            } else {
                const char* nf = "\n[!] File not found in SFS/MKFS.\n";
                while (*nf && len < 1023) dst[len++] = *nf++;
                dst[len] = 0;
                win.term_len = len;
            }
        }
        render_all();
    }

    // =================================================================
    //  Launch a native Win32 (PE32) application and show its windows.
    //  win32_run() has already executed the image; every top-level HWND
    //  it created gets a real NexOS desktop window here.
    //  Returns the number of windows created (0 = app created none).
    // =================================================================
    int launch_win32_windows(const char* filename) {
        int wn = win32_window_count();
        int made = 0;
        int gw = gfx.width, gh = gfx.height;
        for (int i = 0; i < wn; i++) {
            W32WinInfo wi;
            if (!win32_window_info(i, &wi)) continue;
            if (!wi.visible) continue;

            int ww = wi.w + 4;
            int wh = wi.h + TITLE_BAR_H + 4;
            if (ww < 240) ww = 240;
            if (wh < 140) wh = 140;
            if (ww > gw - 20) ww = gw - 20;
            if (wh > gh - TOPBAR_H - 20) wh = gh - TOPBAR_H - 20;

            int wx = wi.x;
            int wy = wi.y + TOPBAR_H;
            if (wi.is_msgbox) {                 // centre message boxes
                wx = (gw - ww) / 2;
                wy = (gh - wh) / 2;
            }
            wx += made * 24;
            wy += made * 24;
            if (wx < 4) wx = 4;
            if (wy < TOPBAR_H + 4) wy = TOPBAR_H + 4;
            if (wx + ww > gw - 4) wx = gw - ww - 4;
            if (wy + wh > gh - 4) wy = gh - wh - 4;

            int id = create_window(wx, wy, ww, wh, wi.title, APP_WIN32);
            if (id < 0) break;
            windows[id].w32_index = i;
            // Focus the freshly launched window so it receives keyboard
            // input immediately.  Without this, active_window stays on the
            // desktop / previously-focused window and every keystroke is
            // routed away from the app, so typing into it appears dead.
            for (int j = 0; j < window_count; j++) windows[j].active = false;
            windows[id].active = true;
            active_window = id;
            serial_puts("[WIN32] placed hwnd=0x");
            serial_puthex32(wi.hwnd);
            serial_puts(" at sx="); serial_putdec(wx);
            serial_puts(" sy="); serial_putdec(wy);
            serial_puts(" sw="); serial_putdec(ww);
            serial_puts(" sh="); serial_putdec(wh);
            serial_puts(" (client origin sx=");
            serial_putdec(wx + 2);
            serial_puts(" sy=");
            serial_putdec(wy + TITLE_BAR_H + 2);
            serial_puts(")\n");
            int fl = 0;
            if (filename) { while (filename[fl] && fl < 47) { windows[id].w32_file[fl] = filename[fl]; fl++; } }
            windows[id].w32_file[fl] = 0;
            win32_window_repaint(i);
            made++;
        }
        if (made) render_all();
        return made;
    }

    // ---- Shared pinyin IME router (ALL text input boxes) ----
    // target_kind: 0 = native buffer, 1 = managed window (mforms_key),
    //              2 = desktop surface (mforms_desktop_key: lock screen /
    //                  inline rename).  force_target >= 0 overrides the
    //                  per-window default.
    // `out_buf`/`out_len`/`out_max` are only used for the native buffers.
    bool ime_route(char ch, char* out_buf, int* out_len, int out_max,
                   int force_target = -1) {
        if (!g_ime_cn) return false;
        bool desk = (active_window < 0);
        if (desk && force_target != 2) return false;
        if (!desk && active_window >= window_count) return false;
        Win11Window& w = windows[desk ? 0 : active_window];
        bool text_box = desk
                     || (w.app == APP_TERMINAL)
                     || (w.app == APP_BROWSER)
                     || (w.app == APP_MANAGED)
                     || (w.app == APP_AIAGENT);
        if (!text_box) return false;
        int target = (force_target >= 0) ? force_target
                   : ((!desk && w.app == APP_MANAGED) ? 1 : 0);
        int app_id = desk ? 0 : w.managed_app;

        if (ch >= 'a' && ch <= 'z') {
            if (g_ime_len < 15) {
                g_ime_py[g_ime_len++] = ch;
                g_ime_py[g_ime_len] = 0;
                g_ime_active = true;
                ime_lookup();
            }
            return true;
        }
        if (ch == 0x08) { // Backspace
            if (g_ime_active && g_ime_len > 0) {
                g_ime_len--;
                g_ime_py[g_ime_len] = 0;
                ime_lookup();
                return true;
            }
            return false; // let the window delete a real character
        }
        if (ch == ' ') {   // Space -> candidate #1 (or flush if none)
            if (g_ime_active) {
                if (g_ime_cand_count > 0)
                    ime_commit((uint32_t)g_ime_cands[0], target, app_id,
                               out_buf, out_len, out_max);
                else
                    ime_flush_raw(w, out_buf, out_len, out_max, target);
                ime_reset();
            }
            return true;
        }
        if (ch >= '1' && ch <= '9' && g_ime_active && g_ime_cand_count > 0) {
            int idx = ch - '1';
            if (idx < g_ime_cand_count)
                ime_commit((uint32_t)g_ime_cands[idx], target, app_id,
                           out_buf, out_len, out_max);
            ime_reset();
            return true;
        }
        if (ch == '\n' || ch == 0x0D) { // Enter flushes raw pinyin as text
            if (g_ime_active) ime_flush_raw(w, out_buf, out_len, out_max, target);
            return false; // let the window run its own Enter action
        }
        // Any other printable char while composing: drop the syllable and let
        // the character through as normal English input.
        if (g_ime_active && ch >= 32 && ch < 127) {
            ime_flush_raw(w, out_buf, out_len, out_max, target);
            return false;
        }
        return false;
    }

    // Flush the raw (un-committed) pinyin as literal ASCII into the active box.
    void ime_flush_raw(Win11Window& w, char* out_buf, int* out_len,
                       int out_max, int target) {
        if (target == 1) {
            for (int i = 0; i < g_ime_len; i++)
                mforms_key(w.managed_app, (int)g_ime_py[i]);
        } else if (target == 2) {
            for (int i = 0; i < g_ime_len; i++)
                mforms_desktop_key((int)g_ime_py[i]);
        } else if (out_buf && out_len) {
            for (int i = 0; i < g_ime_len && *out_len < out_max - 1; i++)
                out_buf[(*out_len)++] = g_ime_py[i];
            if (out_buf) out_buf[*out_len] = 0;
        }
        ime_reset();
    }

    // Route ONE key through the composer for every focused input surface.
    // Called once at the top of handle_key(), before app-specific dispatch,
    // so no text control can be skipped.  ime_route() used to be called from
    // four separate app branches, which left the lock screen, inline rename
    // and every future input control with no Chinese input at all.
    bool ime_route_global(char ch) {
        if (!g_ime_cn) return false;
        if (active_window < 0)
            return ime_route(ch, nullptr, nullptr, 0, 2);
        if (active_window >= window_count) return false;
        Win11Window& w = windows[active_window];
        if (w.app == APP_MANAGED)
            return ime_route(ch, nullptr, nullptr, 0, 1);
        if (w.app == APP_TERMINAL || w.app == APP_AIAGENT)
            return ime_route(ch, w.term_input, &w.term_input_len, 127, 0);
        if (w.app == APP_BROWSER)
            return ime_route(ch, w.browser_url, &w.browser_url_len, 255, 0);
        return false;
    }

    // Flip Chinese/English input mode (bound to Shift).  Resets any
    // in-progress pinyin composition so a half-typed syllable never leaks
    // across a language toggle.
    void gui_toggle_ime() {
        g_ime_cn = !g_ime_cn;
        ime_reset();
        if (g_ime_cn) serial_puts("[GUI] IME mode -> Chinese (中文)\n");
        else          serial_puts("[GUI] IME mode -> English (EN)\n");
        if (gui_mode) { g_desk_needs_full = true; render_all(); }
    }

    // ---- Keyboard navigation + Win-key Start menu --------------------
    // Cycle keyboard focus to the next/previous visible window (dir>0 = next).
    void cycle_active_window(int dir) {
        int idx[MAX_WINDOWS]; int n = 0;
        for (int i = 0; i < window_count; i++) {
            if (!windows[i].visible || windows[i].minimized) continue;
            if (windows[i].app == APP_START_MENU) continue;
            idx[n++] = i;
        }
        if (n == 0) return;
        int cur = -1;
        for (int k = 0; k < n; k++) if (idx[k] == active_window) { cur = k; break; }
        int nxt = (dir > 0) ? (cur + 1) : (cur - 1);
        if (nxt >= n) nxt = 0;
        if (nxt < 0)  nxt = n - 1;
        int id = idx[nxt];
        for (int j = 0; j < window_count; j++) windows[j].active = false;
        windows[id].active = true;
        active_window = id;
        g_desk_needs_full = true;
        render_all();
    }

    // Win key: toggle the Start menu.  The managed shell owns it; the native
    // Start menu is only the fallback when no managed desktop is present.
    void toggle_start_menu() {
        if (!gui_mode) return;
        if (mforms_has_desktop()) {
            gui_invalidate_managed();
            int kind = mforms_desktop_menu(0);      // 0 = toggle open/close
            if (kind >= 0) launch_app(app_for_managed_kind(kind));
        } else {
            start_menu_open = !start_menu_open;
            g_desk_needs_full = true;
        }
        render_all();
    }

    // Keyboard navigation from the arrow keys / Tab.
    //   code 1=up 2=down 3=left 4=right 5=tab
    // The managed window that currently has keyboard focus, or -1.
    //
    // A window is "managed" when its app is APP_MANAGED and it is backed by a
    // live NexOS.Forms instance.  Only such a window can receive a special
    // key -- forwarding to anything else would send the code to an app id
    // that does not exist.
    int focused_managed_window() {
        if (!gui_mode) return -1;
        if (active_window < 0 || active_window >= MAX_WINDOWS) return -1;
        Win11Window& w = windows[active_window];
        if (!w.visible || w.minimized) return -1;
        if (w.app != APP_MANAGED) return -1;
        if (w.managed_app < 0) return -1;
        return w.managed_app;
    }

    void desktop_nav(int code) {
        if (!gui_mode) return;
        if (mforms_desktop_menu_open()) {           // Start menu is modal: navigate it
            gui_invalidate_managed();
            int m = (code == 1 || code == 3) ? 1 : 2;   // up/left -> up, else -> down
            int kind = mforms_desktop_menu(m);
            if (kind >= 0) launch_app(app_for_managed_kind(kind));
            render_all();
            return;
        }
        cycle_active_window((code == 3) ? -1 : 1);  // left = previous, else next
    }

    bool handle_key(char ch) {
        if (!gui_mode) return false;

        // ---- Package windows (winsrv): a focused package window owns the
        //  keyboard; its events go to the package's queue, the desktop does
        //  not see them.  (Special keys reach packages in P2 with the
        //  shell package; P1b routes printable characters only.)
        //  P2c: in shell mode winsrv_key also consumes keys when NO window
        //  has focus -- they land in the shell's root queue (launcher
        //  hotkeys).  Legacy desktop shortcuts are inert behind the shell.
        if (g_shell_desktop && winsrv_key(ch)) {
            render_all();
            return true;
        }
        if (winsrv_focused() >= 0 && winsrv_key(ch)) {
            render_all();
            return true;
        }

        // WSL2-style Linux Guest: forward the keystroke to the nested Linux
        // desktop.  Return true so no NexOS app/desktop sees the key.
        if (linux_guest_capture_input()) {
            int keysym = linux_guest_keysym(ch);
            if (keysym != 0) linux_guest_send(0, 0, 0, keysym);   // press
            if (keysym != 0) linux_guest_send(0, 0, 0, -keysym);  // release
            render_all();
            return true;
        }

        // Start menu is modal and keyboard-navigable: Esc closes, Enter activates.
        {
            int _mo = mforms_desktop_menu_open();
            serial_puts("[gui] menuopen=");
            serial_putdec(_mo);
            serial_puts(" ch=");
            serial_putdec((int)ch);
            serial_puts(" ");
        }
        if (mforms_desktop_menu_open()) {
            serial_puts("[gui] start menu open");
            serial_putdec((int)ch);
            serial_puts(" ");
            gui_invalidate_managed();
            int kind = -1;
            if (ch == 27)                     kind = mforms_desktop_menu(4);  // esc  -> close
            else if (ch == '\n' || ch == 0x0D) kind = mforms_desktop_menu(3); // enter-> activate
            if (kind >= 0) launch_app(app_for_managed_kind(kind));
            render_all();
            return true;
        }
        if (ch == 27) { // ESC: cancel the IME, never leave the desktop
            // Demo-only: ESC is the "leave input mode" key.  The generic
            // branch below consumed it without telling the managed UI, so
            // a focused text field could never be blurred from the keyboard.
            if (mforms_demo_only()) {
                if (g_ime_active) ime_reset();
                mforms_desktop_key(27);
                gui_invalidate_managed();
                g_desk_needs_full = true;
                render_all();
                return true;
            }
            if (g_ime_active) {
                ime_reset();
                g_desk_needs_full = true;   // IME composition bar (desktop-surface overlay) is being removed
                render_all();
                return true;
            }
            // The desktop is the primary interface: ESC used to drop the
            // whole session back to the text terminal, which made a stray
            // keypress look like a crash.  The terminal is still reachable
            // through the Start menu / desktop "Terminal" shortcut, which
            // calls gui_exit() deliberately.
            serial_puts("[GUI] ESC ignored (desktop stays up)\n");
            return true;
        }

        // ---- Chinese IME for EVERY focused input surface ----
        // One router for windows AND the desktop surface.  Running it here,
        // before the per-app dispatch below, is what lets the lock screen,
        // inline rename and every C# text box receive Chinese.  Previously
        // four app branches called ime_route() individually and everything
        // else was silently left in English-only mode.
        if (ime_route_global(ch)) {
            g_desk_needs_full = true;
            render_all();
            return true;
        }

        // ---- Desktop surface (inline rename editor, etc.) ----
        // When no window is focused and no popup menu is up, hand the
        // keystroke to the managed desktop (it is a no-op unless the
        // desktop is in rename mode).
        if (active_window < 0 && !mforms_desktop_menu_open()) {
            mforms_desktop_key((int)(unsigned char)ch);
            // A keystroke mutates desktop-surface content (lock-screen password
            // field, inline rename editor, IME bar).  The desktop layer is cached
            // by window-set signature in render_all(), which does NOT change on a
            // plain key press, so without this flag the managed desktop paint is
            // skipped and the typed characters never reach the screen.
            g_desk_needs_full = true;
            render_all();
            return true;
        }
        // ---- Native Win32 app: forward keystrokes as WM_KEYDOWN + WM_CHAR ----
        if (active_window >= 0 && windows[active_window].app == APP_WIN32) {
            Win11Window& wa = windows[active_window];
            if (wa.w32_index >= 0) {
                uint32_t vk = (uint32_t)(uint8_t)ch;
                if (ch >= 'a' && ch <= 'z') vk = (uint32_t)(ch - 'a' + 'A');
                if (ch == '\n' || ch == 0x0D) vk = 0x0D;
                if (ch == 8) vk = 0x08;
                win32_window_dispatch(wa.w32_index, 0x0100, vk, 1);              // WM_KEYDOWN
                // TranslateMessage() also synthesises a WM_CHAR for the control
                // keys (VK_BACK -> 8, VK_TAB -> 9, VK_RETURN -> 13), so we do
                // too.  A window procedure must therefore act on a backspace in
                // exactly ONE of the two messages, never both.
                win32_window_dispatch(wa.w32_index, 0x0102, (uint32_t)(uint8_t)ch, 1); // WM_CHAR
                win32_window_dispatch(wa.w32_index, 0x0101, vk, 1);              // WM_KEYUP
                win32_window_repaint(wa.w32_index);
                render_all();
            }
            return true;
        }

        // ---- Managed (C#) app: route the key into NexOS.Forms ----
        // ch is ASCII from the keyboard driver; translate the few control
        // codes into mforms' negative virtual keys (-1 bksp, -2 enter).
        if (active_window >= 0 && windows[active_window].app == APP_MANAGED) {
            Win11Window& wa = windows[active_window];
            // Chinese IME is routed once, above, by ime_route_global().
            int k = 0;
            if (ch == 0x08)                        k = -1;   // backspace
            else if (ch == '\n' || ch == 0x0D)     k = -2;   // enter
            else if ((unsigned char)ch >= 0x20 &&
                     (unsigned char)ch < 0x7F)     k = (int)(unsigned char)ch;
            if (k != 0) {
                mforms_key(wa.managed_app, k);
                render_all();
            }
            return true;
        }

        // Handle terminal input
        if (active_window >= 0 && windows[active_window].app == APP_TERMINAL) {
            Win11Window& win = windows[active_window];
            // Chinese IME is routed once, above, by ime_route_global().
            if (ch == '\n' || ch == 0x0D) { // Enter
                if (win.term_input_len > 0) {
                    // Echo the command line into the scrollback buffer.
                    char echo[200];
                    int ek = 0;
                    echo[ek++] = '>';
                    for (int i = 0; i < win.term_input_len && ek < 199; i++)
                        echo[ek++] = win.term_input[i];
                    echo[ek++] = '\n';
                    echo[ek] = 0;
                    term_append(win, echo);

                    // Execute command via kernel callback (full shell)
                    if (g_cb.exec_command) {
                        static char cmd_out[2048];
                        g_cb.exec_command(win.term_input, cmd_out, sizeof(cmd_out));
                        term_append(win, cmd_out);   // overflow-safe append
                    } else {
                        // Fallback: simple built-in commands
                        if (strcmp_(win.term_input, "help") == 0) {
                            term_append(win, "Commands: help, mem, clear, exit, ls, cat, etc.\nFull shell commands available.\n");
                        } else if (strcmp_(win.term_input, "clear") == 0) {
                            win.term_len = 0;
                            win.term_buf[0] = 0;
                        } else if (strcmp_(win.term_input, "exit") == 0) {
                            close_window(active_window);
                        } else {
                            term_append(win, "Shell not available. Try: help\n");
                        }
                    }
                    // New output arrived: jump back to the tail (auto-scroll).
                    win.term_scroll = 0;
                    win.term_input_len = 0;
                    win.term_input[0] = 0;
                }
                render_all();
                return true;
            } else if (ch == 0x08) { // Backspace
                if (win.term_input_len > 0) {
                    memcpy_(win.term_undo, win.term_input, 128);
                    win.term_undo_len = win.term_input_len;
                    win.term_input_len--;
                    win.term_input[win.term_input_len] = 0;
                    render_all();
                }
                return true;
            } else if (ch >= 32 && ch < 127 && win.term_input_len < 126) {
                memcpy_(win.term_undo, win.term_input, 128);
                win.term_undo_len = win.term_input_len;
                win.term_input[win.term_input_len++] = ch;
                win.term_input[win.term_input_len] = 0;
                render_all();
                return true;
            }
        }
        // Handle AI Agent panel input (reuses the window's term_input field).
        else if (active_window >= 0 && windows[active_window].app == APP_AIAGENT) {
            Win11Window& win = windows[active_window];
            if (ch == '\n' || ch == 0x0D) { // Enter -> submit goal / command
                gui_agent_submit(win);
                render_all();
                return true;
            } else if (ch == 0x08) { // Backspace
                if (win.term_input_len > 0) {
                    memcpy_(win.term_undo, win.term_input, 128);
                    win.term_undo_len = win.term_input_len;
                    win.term_input_len--;
                    win.term_input[win.term_input_len] = 0;
                    render_all();
                }
                return true;
            } else if (ch >= 32 && ch < 127 && win.term_input_len < 126) {
                memcpy_(win.term_undo, win.term_input, 128);
                win.term_undo_len = win.term_input_len;
                win.term_input[win.term_input_len++] = ch;
                win.term_input[win.term_input_len] = 0;
                render_all();
                return true;
            }
        }
        // Handle browser URL input
        else if (active_window >= 0 && windows[active_window].app == APP_BROWSER) {
            Win11Window& win = windows[active_window];
            browser::ensure_init();
            if (win.browser_url_focused) {
                if (ch == '\n' || ch == 0x0D) { // Enter = navigate
                    if (win.browser_url_len > 0) {
                        browser::navigate(browser::g_active, win.browser_url);
                        win.browser_url_focused = false;
                    }
                    render_all();
                    return true;
                } else if (ch == 0x08) { // Backspace
                    if (win.browser_url_len > 0) {
                        memcpy_(win.url_undo, win.browser_url, 256);
                        win.url_undo_len = win.browser_url_len;
                        win.browser_url_len--;
                        win.browser_url[win.browser_url_len] = 0;
                        serial_puts("[browser] addr="); serial_puts(win.browser_url); serial_puts("\n");
                        render_all();
                    }
                    return true;
                } else if (ch >= 32 && ch < 127 && win.browser_url_len < 254) {
                    memcpy_(win.url_undo, win.browser_url, 256);
                    win.url_undo_len = win.browser_url_len;
                    win.browser_url[win.browser_url_len++] = ch;
                    win.browser_url[win.browser_url_len] = 0;
                    serial_puts("[browser] addr="); serial_puts(win.browser_url); serial_puts("\n");
                    render_all();
                    return true;
                } else if (ch == 0x1B) { // Escape = unfocus
                    win.browser_url_focused = false;
                    render_all();
                    return true;
                }
            }
        }
        return false;
    }

    // ---- Ctrl+key shortcuts (Ctrl+C / Ctrl+V / Ctrl+Z / Ctrl+A) ----
    // Delivered by the GUI event loop via gui_handle_ctrl(code).
    //   code 1 = Ctrl+C   2 = Ctrl+V   3 = Ctrl+Z   4 = Ctrl+A
    void handle_ctrl(int code) {
        if (!gui_mode) return;

        // Virtual-desktop switch (Ctrl+Left=default / Right=AI / Up=toggle).
        // The GUI kernel shortcut was changed from Ctrl+Win+arrows to plain
        // Ctrl+arrows (see kernel.cpp Keyboard::process).  Routed as negative
        // virtual keys straight to the managed desktop so it works even when
        // no window is focused.
        if (code == 5 || code == 6 || code == 7) {
            // BUG-#11 (ghost Start menu): this branch used to switch the
            // virtual desktop WITHOUT touching the native Start-menu state, so
            // when the fallback menu was what the user had opened (i.e. the
            // managed shell never reported it via mforms_desktop_menu_open()),
            // start_menu_open stayed true forever.  The menu window in the DB
            // then kept being composited -- and because the switch repaints the
            // desktop underneath it, the content was gone while its translucent
            // backdrop stayed painted on screen (the "ghost Start menu").
            // Close the native menu first, then force a full desktop repaint so
            // the backdrop pixels are actually overwritten by the wallpaper in
            // the same frame (repaint_desk -> full-screen dirty_add).
            start_menu_open = false;
            g_desk_needs_full = true;
            int k = (code == 5) ? -7 : (code == 6) ? -8 : -9;
            mforms_desktop_key(k);
            render_all();
            return;
        }

        // ---- Desktop inline-rename editor (no window focused) ----
        // The desktop key path already forwards every keystroke to
        // Desktop.Key(), which is a no-op unless a rename is in progress.
        // Mirror that for the Ctrl combos so Ctrl+Z/Ctrl+A reach the
        // rename box too.  Desktop.Key ignores them when not renaming.
        if (active_window < 0) {
            int k = 0;
            if      (code == 1) k = -3;   // Ctrl+C -> copy whole name
            else if (code == 2) k = -4;   // Ctrl+V -> paste
            else if (code == 3) k = -5;   // Ctrl+Z -> undo
            else if (code == 4) k = -6;   // Ctrl+A -> select all
            else if (code == 8) k = -10;  // Ctrl+S -> save
            if (k != 0) { mforms_desktop_key(k); render_all(); }
            return;
        }
        if (active_window >= window_count) return;
        Win11Window& w = windows[active_window];

        // ---- Managed (C#) app: forward as negative virtual keys (-3..-6) ----
        if (w.app == APP_MANAGED) {
            int k = 0;
            if      (code == 1) k = -3;   // Ctrl+C -> copy
            else if (code == 2) k = -4;   // Ctrl+V -> paste
            else if (code == 3) k = -5;   // Ctrl+Z -> undo
            else if (code == 4) k = -6;   // Ctrl+A -> select all
            else if (code == 8) k = -10;  // Ctrl+S -> save
            if (k != 0) { mforms_key(w.managed_app, k); render_all(); }
            return;
        }

        // ---- GUI Terminal window ----
        if (w.app == APP_TERMINAL) {
            if (code == 1) {              // Ctrl+C: copy input line
                if (w.term_input_len > 0) clipboard_set(w.term_input, w.term_input_len);
                render_all();
            } else if (code == 2) {       // Ctrl+V: paste clipboard
                for (int i = 0; i < g_clipboard_len && w.term_input_len < 126; i++) {
                    char c = g_clipboard[i];
                    if (c == '\n' || c == '\r') continue;
                    w.term_input[w.term_input_len++] = c;
                }
                w.term_input[w.term_input_len] = 0;
                render_all();
            } else if (code == 3) {       // Ctrl+Z: undo
                if (w.term_undo_len >= 0) {
                    int n = w.term_undo_len; if (n > 128) n = 128;
                    for (int i = 0; i < n; i++) w.term_input[i] = w.term_undo[i];
                    w.term_input_len = n;
                    w.term_input[w.term_input_len] = 0;
                    w.term_undo_len = -1;
                    render_all();
                }
            } else if (code == 4) {       // Ctrl+A: select all -> copy whole line
                if (w.term_input_len > 0) clipboard_set(w.term_input, w.term_input_len);
                render_all();
            }
            return;
        }

        // ---- Browser URL bar (when focused) ----
        if (w.app == APP_BROWSER && w.browser_url_focused) {
            if (code == 1) {              // Ctrl+C: copy URL
                if (w.browser_url_len > 0) clipboard_set(w.browser_url, w.browser_url_len);
                render_all();
            } else if (code == 2) {       // Ctrl+V: paste
                for (int i = 0; i < g_clipboard_len && w.browser_url_len < 254; i++) {
                    char c = g_clipboard[i];
                    if (c == '\n' || c == '\r') continue;
                    w.browser_url[w.browser_url_len++] = c;
                }
                w.browser_url[w.browser_url_len] = 0;
                serial_puts("[browser] addr="); serial_puts(w.browser_url); serial_puts("\n");
                render_all();
            } else if (code == 3) {       // Ctrl+Z: undo
                if (w.url_undo_len >= 0) {
                    int n = w.url_undo_len; if (n > 256) n = 256;
                    for (int i = 0; i < n; i++) w.browser_url[i] = w.url_undo[i];
                    w.browser_url_len = n;
                    w.browser_url[w.browser_url_len] = 0;
                    w.url_undo_len = -1;
                    serial_puts("[browser] addr="); serial_puts(w.browser_url); serial_puts("\n");
                    render_all();
                }
            } else if (code == 4) {       // Ctrl+A: select all -> copy
                if (w.browser_url_len > 0) clipboard_set(w.browser_url, w.browser_url_len);
                render_all();
            }
            return;
        }

        // ---- Native Win32 app (e.g. 32-bit IE): forward the combo as a
        //      private message (WM_NexOS_CTRL = 0x8001, see winpe/minipe.h).
        //      The PE's window procedure maps code 1..4 to copy/paste/undo/
        //      select-all on its focused field. ----
        if (w.app == APP_WIN32 && w.w32_index >= 0) {
            win32_window_dispatch(w.w32_index, 0x8001 /*WM_NexOS_CTRL*/, code, 0);
            render_all();
            return;
        }
    }

    // ---- String helper ----
    void strcat_safe(char* dst, const char* src, int dstsize) {
        int dl = strlen_(dst);
        int sl = strlen_(src);
        if (dl + sl >= dstsize) sl = dstsize - dl - 1;
        if (sl <= 0) return;
        memcpy_(dst + dl, src, sl);
        dst[dl + sl] = 0;
    }
};

} // anonymous namespace

// =====================================================================
//  C interface for kernel integration
// =====================================================================
static Win11Desktop g_wm;

// Called from nexos_lx_guest_request() when LX_REAL_WINDOW is enabled.
// Opens the SAME APP_LINUX_GUEST window the legacy shell has always used, so
// it is draggable/minimisable/closable and composited like any other window.
// Experimental: the native sliced-SVM backend it selects still does not paint
// or advance reliably (see the LX_REAL_WINDOW note in kernel64.cpp), which is
// why the desktop icon currently takes the full-screen text path instead.
extern "C" void gui_open_linux_guest_window(void) {
    if (!g_wm.gfx.initialized) return;
    if (!g_lgb_inited) { lg_init(); g_lgb_inited = true; }
    lgb_use_native_linux_window();      // the real Kali guest, sliced
    g_wm.launch_app(APP_LINUX_GUEST);
}

// P2c: framebuffer size for NexSysStat (see the forward decl above).
extern "C" int gui_screen_w(void){ return g_wm.gfx.initialized ? (int)g_wm.gfx.width  : 0; }
extern "C" int gui_screen_h(void){ return g_wm.gfx.initialized ? (int)g_wm.gfx.height : 0; }
// P2c: the shell's SURFACE_ROOT commits bands straight into the retained
// backbuffer (kernel memory, reachable from the shell's CR3 via the shared
// PML4[0]) -- no second 3.7 MiB kernel copy, which would exhaust the
// <32 MiB low-frame pool the user-space page tables allocate from.
extern "C" uint32_t* gui_backbuffer(void){
    return g_wm.gfx.initialized ? g_wm.gfx.backbuffer : 0;
}

// ---- CPU load accounting (external linkage) -------------------------
// gui_cpu_account(idle) is called once per GUI loop iteration from
// kernel.cpp: idle==1 when the loop hit its idle-throttle (no input was
// pending, so it busy-waited on the TSC), 0 when it did real work.  We
// accumulate TSC time and derive the fraction spent NOT idle -- a
// meaningful system-load figure.  gui_cpu_load_pct() returns 0..100 and
// resets the window (the C# telemetry HUD samples it ~2 Hz).  This never
// alters scheduling: it is purely observational.  Defined OUTSIDE the
// anonymous namespace so kernel.cpp (gui_cpu_account) and mforms.cpp
// (gui_cpu_load_pct via Host.CpuLoad) can link to them.
static uint32_t g_cpu_busy, g_cpu_total, g_cpu_lt;   // zero-init (BSS)

static inline uint32_t gui_rdtsc32(void) {
    uint32_t lo;
    __asm__ __volatile__("rdtsc" : "=a"(lo) : : "edx");
    return lo;
}

extern "C" void gui_cpu_account(int idle) {
    uint32_t n = gui_rdtsc32();
    if (g_cpu_lt == 0) { g_cpu_lt = n; return; }   // prime on first call
    uint32_t dt = n - g_cpu_lt;
    g_cpu_lt = n;
    g_cpu_total += dt;
    if (!idle) {
        g_cpu_busy += dt;
    } else if (dt > 3000000u) {
        // idle throttle is ~3M TSC ticks; the small remainder is real work
        g_cpu_busy += (dt - 3000000u);
    }
}

extern "C" int gui_cpu_load_pct(void) {
    uint32_t total = g_cpu_total;
    if (total == 0) return 0;
    uint32_t busy = g_cpu_busy;
    uint32_t pct = (busy * 100u) / total;
    if (pct > 100) pct = 100;
    g_cpu_busy = 0; g_cpu_total = 0;
    return (int)pct;
}

// Programmatic window geometry action (WAct.*).  Called from the managed
// shell via Host.WinAction(id, code).  Mirrors the title-bar / taskbar
// gestures that set the same window flags.
extern "C" void gui_win_action(int id, int code) {
    if (id < 0 || id >= g_wm.window_count) return;
    Win11Window& w = g_wm.windows[id];
    switch (code) {
        case 13: // WAct.Minimize
            if (!w.minimized) {
                w.minimized = true;
                if (g_wm.active_window == id) {
                    g_wm.active_window = -1;
                    for (int k = g_wm.window_count - 1; k >= 0; k--)
                        if (g_wm.windows[k].visible && !g_wm.windows[k].minimized) {
                            g_wm.windows[k].active = true; g_wm.active_window = k; break;
                        }
                }
            }
            break;
        case 14: // WAct.Maximize
            w.fullscreen = !w.fullscreen;
            break;
        case 10: // WAct.Restore
            w.minimized = false;
            break;
        case 11: // WAct.Move   (host drag gesture; nothing to do headless)
        case 12: // WAct.Size   (host drag gesture; nothing to do headless)
        default:
            break;
    }
}

// =====================================================================
//  NexOS.Forms host bridge
// ---------------------------------------------------------------------
//  g_wm.gfx exposes its drawing primitives as *member* functions, and
//  both Graphics and Win11Desktop live in an anonymous namespace, so
//  mforms.cpp cannot reach them directly.  These free thunks bounce each
//  call onto the live window manager (plain C linkage so their address
//  fits an MFormsHost slot), and mforms_boot() packs them together with
//  the machine-state callbacks the native apps already use.
// =====================================================================
#if NexOS_HAVE_MFORMS
namespace {

// [DIAG] Per-host-callback colour beacons.  The 64-bit kernel installs a NULL
// IDT, so a page fault during desktop paint triple-faults silently and the
// last framebuffer write stays on screen.  Each drawing callback paints the
// whole screen its own colour at entry, so the frozen colour = the LAST
// callback that started before the fault.  Legend (ask assistant / see
// build/beacon_legend.md):
//   RED=fill_rect GREEN=fill_round BLUE=draw_round YELLOW=draw_rect
//   MAGENTA=draw_line CYAN=fill_grad ORANGE=text PINK=text_bg
//   PURPLE=fill_circle LIME=draw_circle NAVY=icon MAROON=progress GRAY=image
void mh_fill_rect  (int x,int y,int w,int h,uint32_t c){ diag_step(300, "mh_fill_rect");   g_wm.gfx.fill_rect(x,y,w,h,c); }
void mh_fill_round (int x,int y,int w,int h,int r,uint32_t c){ diag_step(301, "mh_fill_round"); g_wm.gfx.fill_rounded_rect(x,y,w,h,r,c); }
void mh_draw_round (int x,int y,int w,int h,int r,uint32_t c){ diag_step(302, "mh_draw_round"); g_wm.gfx.draw_rounded_rect(x,y,w,h,r,c); }
void mh_draw_rect  (int x,int y,int w,int h,uint32_t c){ diag_step(303, "mh_draw_rect");   g_wm.gfx.draw_rect(x,y,w,h,c); }
void mh_draw_line  (int x0,int y0,int x1,int y1,uint32_t c){ diag_step(304, "mh_draw_line"); g_wm.gfx.draw_line(x0,y0,x1,y1,c); }
void mh_fill_grad  (int x,int y,int w,int h,uint32_t t,uint32_t b){ diag_step(305, "mh_fill_grad"); g_wm.gfx.fill_gradient(x,y,w,h,t,b); }
void mh_text       (int x,int y,const char* s,uint32_t fg){
    diag_step(306, "mh_text");
    g_wm.gfx.draw_text_utf8_transparent(x,y,s,fg);
}
void mh_text_bg    (int x,int y,const char* s,uint32_t fg,uint32_t bg){ diag_step(307, "mh_text_bg"); g_wm.gfx.draw_text_utf8(x,y,s,fg,bg); }
void mh_fill_circle(int cx,int cy,int r,uint32_t c){ diag_step(308, "mh_fill_circle"); g_wm.gfx.fill_circle(cx,cy,r,c); }
void mh_draw_circle(int cx,int cy,int r,uint32_t c){ diag_step(309, "mh_draw_circle"); g_wm.gfx.draw_circle(cx,cy,r,c); }
void mh_icon       (int x,int y,int sz,uint32_t bg,char letter,uint32_t lc){ diag_step(310, "mh_icon"); g_wm.gfx.draw_icon(x,y,sz,bg,letter,lc); }
void mh_progress   (int x,int y,int w,int h,int pct,uint32_t c){ diag_step(311, "mh_progress"); g_wm.gfx.draw_progress(x,y,w,h,pct,c); }
// Frosted-glass rounded panel (Win11 Mica/Acrylic sign-in card look).
void mh_glass(int x,int y,int w,int h,int r,uint32_t tint,int alpha,int blur){
    diag_step(312, "mh_glass");
    // r <= 0 => rectangular (no corner rounding) frosted panel.  This is what a
    // full-width strip (taskbar) wants: a sharp translucent bar that preserves
    // its base colour while the wallpaper shows through.  r > 0 keeps the
    // rounded SDF path used by windows / the start menu.
    if (r <= 0)
        glass_rect(g_wm.gfx, x, y, w, h, (Color)tint, alpha, blur);
    else
        glass_rounded_rect(g_wm.gfx, x, y, w, h, r, (Color)tint, alpha, blur);
}
// Soft radial bloom / focus halo (Win11 lock-screen light source).
void mh_glow(int cx,int cy,int rx,int ry,uint32_t color,int alpha){
    diag_step(318, "mh_glow");
    glow_ellipse(g_wm.gfx, cx, cy, rx, ry, (Color)color, alpha);
}
// ---- extended UI primitives (MFormsHost, published as Gfx.* icalls) --
// These are thin, pure forwarding thunks: unlike the legacy callbacks they
// are not diagnostic beacons (all 300..333 step ids are already assigned),
// and mforms.cpp NULL-checks every slot before calling it.
void mh_blend_rect(int x,int y,int w,int h,uint32_t c,int a){
    g_wm.gfx.blend_rect(x,y,w,h,(Color)c,a);
}
void mh_blend_round(int x,int y,int w,int h,int r,uint32_t c,int a){
    g_wm.gfx.blend_rounded_rect(x,y,w,h,r,(Color)c,a);
}
void mh_put_pixel(int x,int y,uint32_t c){ g_wm.gfx.put_pixel(x,y,(Color)c); }
uint32_t mh_get_pixel(int x,int y){ return (uint32_t)g_wm.gfx.get_pixel(x,y); }
void mh_text_bold(int x,int y,const char* s,uint32_t fg){
    g_wm.gfx.draw_text_bold(x,y,s,(Color)fg);
}
void mh_text_shadow(int x,int y,const char* s,uint32_t fg,uint32_t sh,int so){
    g_wm.gfx.draw_text_shadow(x,y,s,(Color)fg,(Color)sh,so);
}
// UTF-8 text at an explicit glyph height (the default Gfx.Text uses g_font_px).
void mh_text_px(int x,int y,const char* s,uint32_t fg,int px){
    diag_step(313, "mh_text_px");
    if (!s || !*s) return;
    int old = g_font_px;
    if (px > 0 && px <= 72) g_font_px = px;
    g_wm.gfx.draw_text_utf8_transparent(x, y, s, fg);
    g_font_px = old;
}
// Weighted UTF-8 text at explicit px: coverage-domain bold, CJK undilated.
void mh_text_w(int x,int y,const char* s,uint32_t fg,int px,int weight){
    if (!s || !*s) return;
    int old = g_font_px;
    if (px > 0 && px <= 72) g_font_px = px;
    g_wm.gfx.draw_text_weighted(x, y, s, fg, weight);
    g_font_px = old;
}
#if defined(__x86_64__)
// Native host thunk for the hardened TTF engine.  It only publishes the
// backbuffer surface; all clipping, validation, bounding-box clamping and
// cache accounting live in ttf_render.c.  No existing draw path is altered.
void mh_text_ttf(int x,int y,const char* s,uint32_t fg,int px){
    if (!s || !*s || !g_wm.gfx.backbuffer) return;
    TtfSurface srf;
    srf.pixels = g_wm.gfx.backbuffer;
    srf.w = g_wm.gfx.width;
    srf.h = g_wm.gfx.height;
    ttf_render_set_surface(&srf);
    render_text_ttf(s, x, y, px, fg);
}
#endif
// Pixel width of a UTF-8 string at glyph height px (matches mh_text_px draws).
int mh_measure_px(const char* s, int px){
    diag_step(314, "mh_measure_px");
    if (!s || px <= 0) return 0;
    int w = 0;
    while (*s) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x80) { w += vec_ready() ? vec_advance(c, px) : (px * 3 / 5); s += 1; }
        else if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) { w += px; s += 3; }
        else if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) { s += 2; }
        else { s += 1; }
    }
    return w;
}
// ---- coverage-AA annular arc -------------------------------------------
// Bhaskara I integer sine/cosine, degrees -> [-1000..1000].  Matches the C#
// NexOS.Forms.Trig approximation, so managed and native arcs agree.
static int ring_sin1000(int deg){
    int d = deg % 360; if (d < 0) d += 360;
    int sign = (d > 180) ? -1 : 1;
    int x = d % 180; if (x > 90) x = 180 - x;
    // sin(x) ≈ 4x(180-x)/(40500 - x(180-x)), scaled to 1000.
    int num = 4 * x * (180 - x);
    int den = 40500 - x * (180 - x);
    return sign * (num * 1000 / den);
}
static int ring_cos1000(int deg){
    int d = deg % 360; if (d < 0) d += 360;
    return ring_sin1000(d + 90);
}
static inline int ring_clamp255(int v){ return v < 0 ? 0 : (v > 255 ? 255 : v); }

// Anti-aliased annular arc with feathered end caps.  Angles in degrees,
// 0 = east, 90 = south (screen y grows downward, matching Draw.Arc);
// w = ring thickness in px (band centred on radius r); a full 360° arc has
// no caps.  Every pixel of the bounding box gets an exact-integer coverage
// from the SQUARED distance to the centre (no isqrt quantisation, so the
// inner/outer edges are smooth 1-px gradients) and, when capped, from the
// signed distance to each cap's tangent line.  Pixels are composited with
// blend_pixel_lin, the same linear-light blender the glyph rasteriser uses.
void mh_ring_aa(int cx, int cy, int r, int a0, int a1, int w, uint32_t c){
    if (r < 1 || w < 1) return;
    if (a1 < a0) a1 += 360;
    // Managed code convention is 0..359 for a full circle (Draw.Ring and the
    // gauge track both pass that), so a 359-degree span must count as full --
    // treating it as a partial arc would cap it and cull nearly the whole ring.
    bool full = (a1 - a0) >= 359;

    // Band edges.  Odd widths bias one pixel outward so the centreline sits
    // inside the band; total width is exactly w.
    int half_in  = w / 2;
    int r_in  = r - half_in;
    int r_out = r_in + w;               // r_out - r_in == w
    if (r_in < 0) { r_in = 0; if (r_out < 1) r_out = 1; }
    long rin2_a = (long)(r_in - 1) * (long)(r_in - 1);   // inner ramp start
    long rin2   = (long)r_in * (long)r_in;               // inner edge (opaque)
    long rout2  = (long)r_out * (long)r_out;             // outer edge (opaque)
    long rout2_b = (long)(r_out + 1) * (long)(r_out + 1);// outer ramp end
    long rin_den = rin2 - rin2_a; if (rin_den < 1) rin_den = 1;
    long rout_den = rout2_b - rout2; if (rout_den < 1) rout_den = 1;

    // Cap geometry: P = centreline point at the cap angle, T = unit TANGENT
    // (direction of increasing angle) = (-sin, cos) in millidegrees scale.
    // s = (p - P)·T is the signed pixel distance along the ring past the
    // cap: positive inside the arc, negative outside.  (The radial vector
    // must NOT be used here: band pixels are perpendicular to it, so every
    // pixel beyond ~1px of arc length would be culled.)
    int c0x = 0, c0y = 0, c1x = 0, c1y = 0, p0x = 0, p0y = 0, p1x = 0, p1y = 0;
    if (!full) {
        int cos0 = ring_cos1000(a0), sin0 = ring_sin1000(a0);
        int cos1 = ring_cos1000(a1), sin1 = ring_sin1000(a1);
        p0x = cx + (int)(((long)r * cos0) / 1000);
        p0y = cy + (int)(((long)r * sin0) / 1000);
        p1x = cx + (int)(((long)r * cos1) / 1000);
        p1y = cy + (int)(((long)r * sin1) / 1000);
        c0x = -sin0; c0y = cos0;            // tangent at a0
        c1x = -sin1; c1y = cos1;            // tangent at a1
    }

    int ext = r_out + 2;
    int x0 = cx - ext, x1 = cx + ext, y0 = cy - ext, y1 = cy + ext;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 >= g_wm.gfx.width)  x1 = g_wm.gfx.width - 1;
    if (y1 >= g_wm.gfx.height) y1 = g_wm.gfx.height - 1;

    Color col = (Color)c;
    for (int y = y0; y <= y1; y++) {
        long dy = y - cy;
        long dy2 = dy * dy;
        for (int x = x0; x <= x1; x++) {
            long dx = x - cx;
            long d2 = dx * dx + dy2;
            // Radial band coverage.
            long band;
            if (d2 <= rin2_a) continue;
            if (d2 < rin2)      band = ((d2 - rin2_a) * 255) / rin_den;
            else if (d2 <= rout2) band = 255;
            else if (d2 < rout2_b) band = ((rout2_b - d2) * 255) / rout_den;
            else continue;
            if (band <= 0) continue;
            // Angular caps (only for partial arcs).
            if (!full) {
                long dxp0 = (long)x - p0x, dyp0 = (long)y - p0y;
                long s0 = dxp0 * c0x + dyp0 * c0y;          // >0 inside
                long a0c = (s0 <= -1000) ? 0
                         : (s0 >= 1000) ? 255 : ring_clamp255(128 + (int)(s0 / 8));
                if (a0c <= 0) continue;
                long dxp1 = (long)x - p1x, dyp1 = (long)y - p1y;
                long s1 = dxp1 * c1x + dyp1 * c1y;          // <0 inside
                long a1c = (s1 >= 1000) ? 0
                         : (s1 <= -1000) ? 255 : ring_clamp255(128 - (int)(s1 / 8));
                if (a1c <= 0) continue;
                if (a0c < 255 || a1c < 255) {
                    long cap = (a0c < a1c) ? a0c : a1c;
                    if (cap < band) band = cap;
                }
            }
            g_wm.gfx.blend_pixel_lin(x, y, col, (int)band);
        }
    }
}

// ---------------------------------------------------------------------
//  Static-layer cache for the Demo-only / UI-API desktop.
//
//  Before this existed, every frame re-ran the WHOLE managed paint: a
//  full-screen vertical gradient (w*h pixel blends), two large radial
//  blooms, several AA rounded blobs, 3 card shadows and ~40 text draws.
//  At 1024x768 that is well over a million per-pixel operations per frame,
//  which is why the UI sat at single-digit fps even on a fast VM.
//
//  App.Main::PaintStatic() draws ONLY the parts that cannot change without
//  a theme/wallpaper/size change.  mh_cache_capture() copies that finished
//  backbuffer into the host wall cache; mh_cache_restore() puts it back with
//  row copies.  The managed dynamic paint then overlays windows, controls,
//  animations and the clock on top.  Host.WallInvalid() (Ui.Invalidate)
//  clears g_wall_ok so the static layer is rebuilt on the next frame.
// ---------------------------------------------------------------------
void mh_cache_capture(void) {
    // `gfx` is a local alias inside Win11WM::render_all(), not a global.
    Graphics& gfx = g_wm.gfx;
    uint32_t npix = (uint32_t)gfx.width * (uint32_t)gfx.height;
    if (!g_wall || g_wall_cap < npix) {
        if (g_wall) { kfree(g_wall); g_wall = nullptr; }
        g_wall_cap = 0;
        if (npix > g_wall_failed) g_wall = (uint32_t*)kmalloc(npix * 4u);
        g_wall_cap = g_wall ? npix : 0;
        if (!g_wall) g_wall_failed = npix;
    }
    if (!g_wall) { g_wall_ok = false; return; }
    for (int ry = 0; ry < gfx.height; ry++)
        Graphics::lfb_row_copy(g_wall + (size_t)ry * gfx.width,
                               gfx.backbuffer + (size_t)ry * gfx.width,
                               gfx.width);
    g_wall_w = (uint32_t)gfx.width;
    g_wall_h = (uint32_t)gfx.height;
    g_wall_ok = true;
}
void mh_cache_restore(void) {
    if (!g_wall || !g_wall_ok) return;
    Graphics& gfx = g_wm.gfx;
    for (int ry = 0; ry < gfx.height; ry++)
        Graphics::lfb_row_copy(gfx.backbuffer + (size_t)ry * gfx.width,
                               g_wall + (size_t)ry * gfx.width,
                               gfx.width);
}

// Pixel width of a UTF-8 string: ASCII glyphs advance 8px, 3-byte CJK
// 16px, 2-byte sequences carry no glyph (matches draw_text_utf8).
// BUG-FIX (font alignment): the precise text width used by the on-screen
// rasteriser (Graphics::text_width, via draw_text_centered) measures every
// ASCII glyph with its real proportional advance (vec_advance) and CJK with
// g_font_px.  This function MUST agree with that, otherwise any layout that
// positions text relative to other text -- Tx.Clip truncation, Tx.Right /
// Tx.KV right-align, Tx.Wrap line breaking -- places glyphs on an 8px
// mono grid while Gfx.Text actually draws them proportionally.  The result
// was visible misalignment: narrow letters (l/i) splayed with extra space,
// wide letters (m/w) crammed into an 8px cell and overlapping the next.
// Align both sources on vec_advance(c, g_font_px) (same as text_width).
int mh_measure(const char* s){
    int w = 0;
    if (!s) return 0;
    while (*s){
        unsigned char c = (unsigned char)*s;
        if (c < 0x80)                                      { w += vec_ready() ? vec_advance(c, g_font_px) : (g_font_px * 3 / 5); s += 1; }
        else if ((c & 0xF0)==0xE0 && (s[1]&0xC0)==0x80 &&
                                      (s[2]&0xC0)==0x80)   { w += g_font_px; s += 3; }
        else if ((c & 0xE0)==0xC0 && (s[1]&0xC0)==0x80)    {          s += 2; }
        else                                               {          s += 1; }
    }
    return w;
}

// Return-type adapters: g_cb hands these back as bool / uint32_t, but the
// MFormsHost slots are int.
int mh_is_64bit(void){ return (g_cb.is_64bit && g_cb.is_64bit()) ? 1 : 0; }
int mh_pci_count(void){ return g_cb.get_pci_count ? (int)g_cb.get_pci_count() : 0; }

// Monotonic milliseconds for managed double-click detection.  Uses the
// PIT-calibrated TSC rate when calibrate_tsc() succeeded; otherwise falls
// back to a frame counter (~16 ms/frame is plenty for a 500 ms window).
uint32_t mh_tick_ms(void) { return g_wm.tick_ms_now(); }

// Managed code (e.g. the File Explorer's "Open"/"Edit" actions) asks the
// kernel to open or focus an application of a managed Kind.
void mh_open_app(int kind) { g_wm.launch_app(g_wm.app_for_managed_kind(kind)); }
// Same, but stack a NEW window instead of focusing an existing one.
void mh_open_app_new(int kind) { g_wm.launch_app_new_instance(g_wm.app_for_managed_kind(kind)); }

// Focus (and un-minimize) the window that hosts a specific managed app id.
void mh_activate_managed(int mid) {
    if (mid < 0) return;
    for (int i = 0; i < g_wm.window_count; i++) {
        Win11Window& w = g_wm.windows[i];
        if (!w.visible || w.managed_app != mid) continue;
        w.minimized = false;
        for (int j = 0; j < g_wm.window_count; j++) g_wm.windows[j].active = false;
        w.active = true;
        g_wm.active_window = i;
        return;
    }
}
void mh_close_app(int kind) {
    AppType a = g_wm.app_for_managed_kind(kind);
    if (a != APP_NONE) g_wm.close_window_for_kind(a);
}
void mh_exit_gui(void) { gui_exit(); }

// ---- Texture cache: load SFS .tex files once (tools/tex_pack.py) ----
static bool g_tex_loaded = false;

static inline uint32_t tex_rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool tex_load_one(int id, const char* file) {
    if (id < 0 || id >= TEX_MAX) return false;
    TexRec& t = g_tex[id];
    if (t.loaded) return true;
    t.loaded = false; t.data = 0; t.w = t.h = 0; t.fmt = 0;
    if (!g_cb.read_file) return false;

    // Read the 24-byte header first, then allocate exactly the pixel payload.
    // The obvious `kmalloc(2 MiB)` up front cost that much *per texture*
    // (tex_load_all walks five of them) at a moment when the heap is also
    // fighting the 3.5 MiB backbuffer -- with a small heap every texture
    // load failed on a request far larger than the file, and the boot log
    // filled with "[HEAP] OOM: request 00200000".  The header is all we
    // need to size the real buffer.
    const int kHdr = 24;
    uint8_t hdr[kHdr];
    int nh = g_cb.read_file(1, file, hdr, kHdr);
        if (nh < kHdr) { serial_puts("[TEX] short hdr "); serial_puts(file); serial_puts(" got="); serial_putdec(nh); serial_puts("\n"); return false; }
        if (hdr[0] != 'T' || hdr[1] != 'E' || hdr[2] != 'X' || hdr[3] != '1') {
            serial_puts("[TEX] bad magic "); serial_puts(file); serial_puts("\n"); return false; }

    {
        const uint8_t* p = hdr + 4;
        uint32_t ver   = tex_rd32(p); p += 4;
        uint32_t w     = tex_rd32(p); p += 4;
        uint32_t h     = tex_rd32(p); p += 4;
        uint32_t fmt   = tex_rd32(p); p += 4;
        uint32_t bytes = tex_rd32(p); p += 4;
        if (ver != 1 || w == 0 || h == 0 || w > 4096 || h > 4096 || fmt > 1)
            goto fail;

        // One buffer sized to the payload, read straight into it.
        uint8_t* data = (uint8_t*)kmalloc(bytes ? bytes : 1);
        if (!data) { serial_puts("[TEX] oom "); serial_puts(file); serial_puts(" bytes="); serial_putdec((int)bytes); serial_puts("\n"); return false; }
        int got = g_cb.read_file(1, file, data, (int)bytes);
        if (got != (int)bytes) { serial_puts("[TEX] short payload "); serial_puts(file); serial_puts(" got="); serial_putdec(got); serial_puts(" want="); serial_putdec((int)bytes); serial_puts("\n"); kfree(data); return false; }

        t.w = (uint16_t)w; t.h = (uint16_t)h; t.fmt = (uint8_t)fmt;
        t.data = data; t.loaded = true;
    }
    return true;

fail:
    serial_puts("[TEX] load failed: "); serial_puts(file); serial_puts("\n");
    return false;
}

// "tex_wp" + decimal index + ".tex" -- freestanding, so no snprintf.
static void tex_wp_name(int i, char* out) {
    const char* pre = "tex_wp";
    int n = 0;
    while (pre[n]) { out[n] = pre[n]; n++; }
    if (i >= 100) out[n++] = (char)('0' + (i / 100) % 10);
    if (i >= 10)  out[n++] = (char)('0' + (i / 10) % 10);
    out[n++] = (char)('0' + i % 10);
    out[n++] = '.'; out[n++] = 't'; out[n++] = 'e'; out[n++] = 'x'; out[n] = 0;
}
// Count of user wallpapers the folder produced (queried by the managed shell).
extern "C" int gui_wallpaper_count(void) { return g_wallpaper_n; }

static void tex_load_all(void) {
    if (g_tex_loaded) return;
    g_tex_loaded = true;
    static const char* names[] = {
        "tex_wall.tex", "tex_task.tex", "tex_menu.tex",
        "tex_chrome.tex", "tex_winbg.tex",
    };
    for (int i = 0; i < 5 && i < TEX_MAX; i++) tex_load_one(i, names[i]);
    static const char* icons[] = {
        "tex_k0.tex", "tex_k1.tex", "tex_k2.tex", "tex_k3.tex", "tex_k4.tex",
        "tex_k5.tex", "tex_k6.tex", "tex_k7.tex", "tex_k8.tex",
    };
    for (int i = 0; i < 9; i++) {
        int id = TEX_ICON + i;
        if (id < TEX_MAX) tex_load_one(id, icons[i]);
    }
    // User wallpapers from assets/wallpapers/ (packed as tex_wp0..tex_wpN).
    // PROBE ONLY at boot: read each file's 24-byte header to learn the COUNT
    // and defer the pixel payload.  Loading them all here cost ~5 MB of disk
    // reads on the boot path (4.5 s in the 64-bit build) for wallpapers the
    // user may never switch to; tex_lazy_wallpaper() loads one on first use.
    g_wallpaper_n = 0;
    for (int i = 0; i < 64 && TEX_WP_BASE + i < TEX_MAX; i++) {
        char nm[24];
        tex_wp_name(i, nm);
        uint8_t hdr[24];
        if (!g_cb.read_file) break;
        int nh = g_cb.read_file(1, nm, hdr, 24);
        if (nh < 24 || hdr[0] != 'T' || hdr[1] != 'E' || hdr[2] != 'X' || hdr[3] != '1') break;
        g_wallpaper_n++;
    }
    serial_puts("[TEX] user wallpapers available: "); serial_putdec(g_wallpaper_n); serial_puts("\n");
}

// Load one user wallpaper on demand (the first time it is drawn).  Boot only
// probes their headers, so this is what brings the pixels in.
static void tex_lazy_wallpaper(int id) {
    if (id < TEX_WP_BASE || id >= TEX_WP_BASE + g_wallpaper_n) return;
    if (g_tex[id].loaded) return;
    char nm[24];
    tex_wp_name(id - TEX_WP_BASE, nm);
    tex_load_one(id, nm);
}

void mh_image(int id, int x, int y, int w, int h) {
    diag_step(320, "mh_image enter");
    if (id < 0 || id >= TEX_MAX) return;
    if (!g_tex[id].loaded) {
        tex_lazy_wallpaper(id);          // wallpapers load on first use
        if (!g_tex[id].loaded) return;
    }
    g_wm.gfx.draw_image(g_tex[id], x, y, w, h);
}
void mh_image_clip(int id, int x, int y, int w, int h,
                   int cx0, int cy0, int cx1, int cy1) {
    if (id < 0 || id >= TEX_MAX || !g_tex[id].loaded) return;
    g_wm.gfx.draw_image_clip(g_tex[id], x, y, w, h, cx0, cy0, cx1, cy1);
}
int mh_has_image(int id) {
    return (id >= 0 && id < TEX_MAX && g_tex[id].loaded) ? 1 : 0;
}

// Managed code (File Explorer double-click, desktop shortcut, "Run" in a
// context menu) asks the kernel to EXECUTE a real Windows PE image.  This
// is the same code path as typing `winapp foo.exe` at the prompt: the PE
// loader maps the image, resolves its imports against the Win32 API that
// win32.cpp implements, calls the entry point, and any window the program
// created is surfaced on the desktop.
int mh_run_exe(const char* filename) {
    if (!filename || !filename[0]) return -1;
    return g_wm.launch_pe_exe(filename);
}

} // namespace

// Load the managed shell (shell.mex) and publish the host table.  Idempotent
// and cheap after the first success; a failed start is not retried so a
// missing image cannot stall every frame.  Requires clr_ensure_init() to
// have run and gui_set_callbacks() to have filled g_cb (both happen in
// cmd_gui before gui_enter()).
static bool g_mforms_booted = false;

static void mforms_boot(void) {
    if (g_mforms_booted) return;
    g_mforms_booted = true;

    tim_mark("mforms: entry");
    tex_load_all();     // SFS textures (fallback: flat colours if absent)
    tim_mark("mforms: tex_load_all");
    diag_step(321, "mforms_boot textures loaded");

    MFormsHost h;
    // ---- drawing ----
    h.fill_rect    = mh_fill_rect;
    h.fill_round   = mh_fill_round;
    h.draw_round   = mh_draw_round;
    h.draw_rect    = mh_draw_rect;
    h.draw_line    = mh_draw_line;
    h.fill_grad    = mh_fill_grad;
    h.text         = mh_text;
    h.text_bg      = mh_text_bg;
    h.fill_circle  = mh_fill_circle;
    h.draw_circle  = mh_draw_circle;
    h.icon         = mh_icon;
    h.progress     = mh_progress;
    h.glass        = mh_glass;
    h.glow         = mh_glow;
    h.cache_capture = mh_cache_capture;
    h.cache_restore = mh_cache_restore;
    h.blend_rect   = mh_blend_rect;
    h.blend_round  = mh_blend_round;
    h.put_pixel    = mh_put_pixel;
    h.get_pixel    = mh_get_pixel;
    h.text_bold    = mh_text_bold;
    h.text_shadow  = mh_text_shadow;
    h.text_px      = mh_text_px;
    h.text_w       = mh_text_w;
#if defined(__x86_64__)
    h.text_ttf     = mh_text_ttf;
#else
    h.text_ttf     = 0;
#endif
    h.measure_px   = mh_measure_px;
    h.ring_aa      = mh_ring_aa;
    h.has_image    = mh_has_image;
    h.image        = mh_image;
    h.image_clip   = mh_image_clip;
    h.measure      = mh_measure;
    h.screen_w     = g_wm.gfx.width;
    h.screen_h     = g_wm.gfx.height;

    // ---- machine state (same callbacks the legacy native apps read) ----
    h.mem_total_kb     = g_cb.get_total_mem_kb;
    h.mem_free_pages   = g_cb.get_free_pages;
    h.mem_used_pages   = g_cb.get_used_pages;
    h.mem_total_pages  = g_cb.get_total_pages;
    h.heap_alloc_bytes = g_cb.get_heap_alloc_bytes;
    h.heap_free_bytes  = g_cb.get_heap_free_bytes;
    h.heap_alloc_count = g_cb.get_heap_alloc_count;
    h.heap_free_count  = g_cb.get_heap_free_count;
    h.optimize_memory  = g_cb.optimize_memory;
    h.tick_ms          = mh_tick_ms;
    h.list_files       = g_cb.list_files;
    h.read_file        = g_cb.read_file;
    h.write_file       = g_cb.write_file;
    h.get_time         = g_cb.get_time;
    h.enter_dir        = g_cb.enter_dir;
    h.dir_up           = g_cb.dir_up;
    h.cwd_path         = g_cb.cwd_path;
    h.move_file        = g_cb.move_file;
    h.enter_path       = g_cb.enter_path;
    h.file_size        = g_cb.file_size;
    h.is_dir_name      = g_cb.is_dir_name;
    h.copy_range       = g_cb.copy_range;
    h.mkdir            = g_cb.mkdir;
    h.remove           = g_cb.remove;
    h.rename           = g_cb.rename;
    h.http_get         = g_cb.http_get;
    h.os_name          = g_cb.get_os_name;
    h.cpu_vendor       = g_cb.get_cpu_vendor;
    h.disk_model       = g_cb.get_disk_model;
    h.disk_size_mb     = g_cb.get_disk_size_mb;
    h.is_64bit         = mh_is_64bit;
    h.pci_count        = mh_pci_count;
    h.nic_present      = g_cb.get_nic_present;
    h.exec_command     = g_cb.exec_command;
    h.shutdown         = g_cb.shutdown;
    h.reboot           = g_cb.reboot;
    h.open_app         = mh_open_app;
    h.open_app_new     = mh_open_app_new;
    h.activate_managed = mh_activate_managed;
    h.close_app        = mh_close_app;
    h.exit_gui         = mh_exit_gui;
    h.run_exe          = mh_run_exe;
    h.login_check      = g_cb.login_check;
    h.login_uid        = g_cb.login_uid;
    h.user_count       = g_cb.user_count;
    h.user_name        = g_cb.user_name;
    // Audio output.  Only the 64-bit kernel has these slots (see the guarded
    // GuiCallbacks fields); on the 32-bit build mforms.h's MFormsHost audio
    // pointers stay NULL, and Host.AudioAvailable() honestly reports 0.
#if defined(__x86_64__)
    h.audio_available  = g_cb.audio_available;
    h.audio_play       = g_cb.audio_play;
    h.audio_info       = g_cb.audio_info;
#endif

    tim_mark("mforms: host filled");
    mforms_init(&h);
    diag_step(330, "mforms_init done");
    tim_mark("mforms: mforms_init");
    int msr = mforms_start();
    if (msr != 0) diag_step(331, "mforms_start FAILED");
    else          diag_step(332, "mforms_start OK");
    tim_mark("mforms: mforms_start (shell.mex + CLR)");
    serial_puts("[MFORMS] ");
    serial_puts(mforms_report());
    serial_puts("\n");
}
#else   // !NexOS_HAVE_MFORMS  (64-bit kernel: native drawers only)
static void mforms_boot(void) {}
#endif

// ---- Reinitialize VGA text mode (fix striped screen on GUI exit) ----
static void vga_set_text_mode(void) {
    // Miscellaneous Output
    outb(0x3C2, 0x67);

    // Sequencer (0x3C4/0x3C5): 5 regs
    outb(0x3C4, 0x00); outb(0x3C5, 0x03);
    outb(0x3C4, 0x01); outb(0x3C5, 0x01);
    outb(0x3C4, 0x02); outb(0x3C5, 0x03);
    outb(0x3C4, 0x03); outb(0x3C5, 0x00);
    outb(0x3C4, 0x04); outb(0x3C5, 0x02);

    // CRTC (0x3D4/0x3D5): unlock reg 0x11 first, then 25 regs
    outb(0x3D4, 0x11); outb(0x3D5, 0x0E);
    uint8_t crtc_regs[25] = {0x5F, 0x4F, 0x50, 0x82, 0x55, 0x81, 0xBF, 0x1F, 0x00, 0x4F, 0x0E, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x9C, 0x8E, 0x8F, 0x28, 0x1F, 0x96, 0xB9, 0xA3, 0xFF};
    for (int i = 0; i < 25; i++) {
        outb(0x3D4, (uint8_t)i); outb(0x3D5, crtc_regs[i]);
    }

    // Graphics (0x3CE/0x3CF): 9 regs
    uint8_t gfx_regs[9] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x0E, 0x00, 0xFF};
    for (int i = 0; i < 9; i++) {
        outb(0x3CE, (uint8_t)i); outb(0x3CF, gfx_regs[i]);
    }

    // Attribute (0x3C0): read 0x3DA first, then 21 regs, then finalize
    inb(0x3DA);
    uint8_t attr_regs[21] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x14, 0x07, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x0C, 0x00, 0x0F, 0x08, 0x00};
    for (int i = 0; i < 21; i++) {
        outb(0x3C0, attr_regs[i]);
    }
    outb(0x3C0, 0x20);
}

extern "C" {

// Forward declarations for framebuffer console functions (defined later)
void fb_console_render(void);
void fb_console_clear(void);
void fb_console_force_redraw(void);

void gui_set_callbacks(const GuiCallbacks* cb) {
    if (cb) g_cb = *cb;
}

int gui_init(void) {
    gui_build_marker();
    // Allocate the framebuffer backbuffer FIRST: it is the single largest GUI
    // allocation (width*height*4).  On a hi-res real machine it must win the
    // ~11 MiB heap over the optional bitmap/vector fonts, which degrade
    // gracefully when they do not fit (embedded 16x16 CJK, 1-bit Latin).
    g_wm.init();
    if (!g_wm.gfx.initialized) {
        serial_puts("[GUI] framebuffer init failed (no VBE/GOP, or backbuffer OOM)\n");
        return -1;
    }
    if (g_font_mode == 0) {
        // BIOS default font: 1-bit 8x16 bitmap, no anti-aliasing, no vector
        // rasterizer.  Skip loading the (large) AA Latin + TrueType sources to
        // save RAM on small VMs.  Metrics stay at the 8x16 BIOS defaults.
        g_font_px = 16;
        g_font_h = 16;
        g_font_w = 8;
        serial_puts("[GUI] font mode = BIOS 1-bit 8x16 (thin)\n");
    } else {
    // Mount the multi-resolution Latin font from SFS and set dynamic metrics.
    if (load_font_la()) {
        g_font_px = 16;
        g_font_h = 16;
        g_font_w = 9;               // average advance for width estimates
    }
    // Mount the baked 16px grayscale AA Latin source (font_la16.bin).
    if (load_font_la16())
        serial_puts("[GUI] font_la16 (AA Latin) loaded\n");
    else
        serial_puts("[GUI] font_la16 not present (ASCII falls back to bitmap)\n");
    // Full GB2312 CJK bitmap (24x24 8-bit alpha) from SFS.
    if (load_zfont())
        serial_puts("[GUI] zfont.bin (GB2312 24x24 alpha) loaded\n");
    else
        serial_puts("[GUI] zfont.bin missing (CJK falls back to embedded 16x16)\n");
    }

#ifdef FONT_BAKE_DUMP
    // One-shot build step: rasterize ASCII 0x20-0x7F at 16px using the
    // 64-bit stb rasterizer and emit the raw coverage bytes over serial so
    // the host can assemble sfs_files/font_la16.bin.  Gated by -DFONT_BAKE_DUMP.
    {
        serial_puts("BAKE_START\n");
        for (int i = 0; i < 96; i++) {
            int cp = 0x20 + i;
            int w = 0, h = 0, xo = 0, yo = 0;
            const uint8_t* g = vec_glyph(cp, 16, &w, &h, &xo, &yo);
            if (!g) { w = 16; h = 16; }
            serial_puthex32((uint32_t)cp); serial_puts(" ");
            serial_puthex32((uint32_t)w);  serial_puts(" ");
            serial_puthex32((uint32_t)h);  serial_puts(" ");
            serial_puthex32((uint32_t)xo); serial_puts(" ");
            serial_puthex32((uint32_t)yo); serial_puts("\n");
            if (g) {
                for (int r = 0; r < h; r++)
                    for (int c = 0; c < w; c++) {
                        uint8_t v = g[r * w + c];
                        serial_puthex32((uint32_t)v);   // 8 hex digits per byte, padded
                    }
                serial_puts("\n");
            } else {
                for (int k = 0; k < w * h; k++) serial_puthex32(0u);
                serial_puts("\n");
            }
        }
        serial_puts("BAKE_END\n");
    }
#endif
    // X-stage: load the real TrueType vector font (msyh.ttf) from SFS.
    // On success, draw_char/draw_cjk rasterize glyf outlines at any size.
    // Skipped in BIOS font mode (g_font_mode == 0) to save RAM and CPU.
    if (g_font_mode != 0 && g_cb.read_file) {
        int vr = vec_init(g_cb.read_file);
        if (vr == 0) { serial_puts("[GUI] vec_init OK: msyh.ttf vector font active\n"); diag_step(318, "vec_init ok (msyh.ttf)"); }
        else {
            serial_puts("[GUI] vec_init FAILED (text falls back to bitmap)\n");
            diag_step(319, "vec_init failed");
            // X-stage diagnostic: report WHY vec_init failed.  vec_last_err is
            // now defined for both 32-bit and 64-bit (both link font_vec.o).
            extern void vec_last_err(int* code, int* got, int* stb);
            int vc=0, vg=0, vs=0;
            vec_last_err(&vc, &vg, &vs);
            diag_step(0x32300000u | ((uint32_t)(uint8_t)vc & 0xFFu), "vec-code");
            diag_step(0x32400000u | ((uint32_t)(uint8_t)vs & 0xFFu), "vec-stb");
            diag_step(0x32500000u | ((uint32_t)vg & 0xFFFFFFu), "vec-got");
        }
    }
#if defined(__x86_64__)
    // Hardened TTF extension (ttf_render.c): validates the sfnt directory,
    // rasterises through a clamped bounding box and caches glyphs in a fixed
    // LRU pool.  Completely independent of the legacy vec_* path above.
    if (g_font_mode != 0 && g_cb.read_file) {
        int tr = ttf_render_init(g_cb.read_file);
        if (tr == 0) {
            int st = ttf_render_self_test();
            serial_puts("[TTF] init OK: sfnt validated, cache=");
            serial_putdec(ttf_render_stats(4));
            serial_puts("/");
            serial_putdec(192);
            serial_puts(" glyphs, selftest=");
            serial_putdec(st);
            serial_puts(st == 0 ? " PASS\n" : " FAIL\n");
        } else {
            serial_puts("[TTF] init FAILED rc=");
            serial_putdec(tr);
            serial_puts(" (TextTtf falls back to no-op)\n");
        }
    }
#endif
    // BUG-3: apply the requested device-pixel ratio to the rasteriser so
    // glyphs are supersampled (2x by default: a 16 px glyph then comes from a
    // 32 px raster box-filtered down, which is what removes the "pre-rendered
    // font is blurry" look).  Default 2 when the shell never pushed a value.
    vec_set_dpr(g_dpr > 1 ? g_dpr : 2);
    gui_set_text_aa(1);   // keep 8-bit AA even while the retro mode is on
    g_font_round = 0;   // 1px dilation fattens every glyph; plain AA is thinner
    return 0;
}

extern "C" void gui_set_startup_app(int id) { g_startup_app_id = id; }

// True iff an AI Agent window is currently on screen.  Lets the background
// agent run avoid forcing repaints when nobody is watching (e.g. a serial /
// recording session that drives the agent but never opens the panel).
extern "C" int gui_agent_window_open(void) {
    for (int i = 0; i < g_wm.window_count; i++) {
        if (g_wm.windows[i].visible && g_wm.windows[i].app == APP_AIAGENT)
            return 1;
    }
    return 0;
}

// One-shot prefill for the AI Agent input box (set by boot flag 0x5020 before
// the window exists, applied the moment launch_app() creates it).  Lets the
// auto-open desktop demo show a ready-to-run goal instead of an empty field.
// (g_agent_prefill itself is declared at the top of this file.)
extern "C" void gui_agent_prefill(const char* goal) { g_agent_prefill = goal; }

// Force a synchronous repaint of the whole desktop.  Used by the AI Agent
// panel's background agent run so its trace area streams live instead of
// freezing until the whole run finishes.  Safe to call from any context: it
// early-returns once gui_exit() has dropped gui_mode, and it is the exact
// render entry point the remote-control sink already calls per output line.
extern "C" void gui_agent_redraw(void) {
    if (g_wm.gui_mode && gui_agent_window_open()) g_wm.render_all();
}
extern "C" int  gui_app_browser_id(void) { return (int)APP_BROWSER; }

// Resolve a startup-app keyword to an AppType index, or -1 if unknown.
// Lets `gui <name>` open straight into an app (handy for the managed apps).
extern "C" int gui_app_id_by_name(const char* n) {
    if (!n || !n[0]) return -1;
    struct { const char* k; AppType a; } map[] = {
        { "control",  APP_CONTROL_PANEL }, { "cp",     APP_CONTROL_PANEL },
        { "files",    APP_FILE_EXPLORER }, { "explorer", APP_FILE_EXPLORER },
        { "tasks",    APP_TASK_MANAGER },  { "taskmgr", APP_TASK_MANAGER },
        { "terminal", APP_TERMINAL },      { "term",   APP_TERMINAL },
        { "calc",     APP_CALCULATOR },    { "calculator", APP_CALCULATOR },
        { "about",    APP_ABOUT },
        { "memory",   APP_MEM_OPTIMIZER }, { "mem",    APP_MEM_OPTIMIZER },
        { "browser",  APP_BROWSER },
        { "notepad",  APP_NOTEPAD },       { "text",   APP_NOTEPAD },
        { "editor",   APP_NOTEPAD },
        { "agent",    APP_AIAGENT },
        { "aichat",   APP_AICHAT },      { "ai",     APP_AICHAT },
        { "chat",     APP_AICHAT },
        { "bugreport", APP_BUGREPORT },  { "bug",   APP_BUGREPORT },
        { "apms",     APP_BUGREPORT },
    };
    for (unsigned i = 0; i < sizeof(map)/sizeof(map[0]); i++) {
        const char* a = n; const char* b = map[i].k;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*a && !*b) return (int)map[i].a;
    }
    return -1;
}

// ---- Lightweight VBE probe: only writes 0x5000 VBE info (no kmalloc) ----
// Called early at boot (after heap_init). gfx.init() runs the full init later
// when the user actually types `gui`.
extern "C" void gui_probe_vbe(void){
    volatile VbeInfo* info = (volatile VbeInfo*)0x5000;
    if (info->vbe_ok == 1) return;                 // BIOS/UEFI already filled it
    if (!bga_detect()) return;                       // no BGA fallback available
    info->vbe_ok           = 1;
    info->vbe_mode_set     = 1;                     // will be set via BGA later
    info->width            = 1024;
    info->height           = 768;
    info->bpp              = 32;
    info->pitch            = 1024 * 4;
    info->mode_number      = 0x117;
    info->pixel_format     = PXF_BGRX32;
    info->framebuffer_phys64 = 0xE0000000ULL;
    info->framebuffer_phys   = 0xFD000000;
    // Mark shadow_buffer non-zero so Graphics::init does NOT replace lfb with a
    // heap shadow. The VMM already identity-maps the BGA LFB (0xE0000000) into
    // the page directory, so the kernel can write it directly.
    info->shadow_buffer    = 1;
    serial_puts("[GUI] BGA fallback: synthesized VBE info (1024x768x32, BGRX32)\n");
}

// Remote-desktop accessor: publish the active framebuffer description so a
// guest Linux ELF32 can write pixels to it directly (it runs RING 0 with the
// kernel page tables, which identity-map the LFB region).
extern "C" void nexos_fb_query(struct NexosFBInfo* out) {
    volatile VbeInfo* info = (volatile VbeInfo*)0x5000;
    if (!out) return;
    out->phys    = info->framebuffer_phys;
    out->width   = info->width;
    out->height  = info->height;
    out->pitch   = info->pitch;
    out->bpp     = info->bpp;
    out->format  = info->pixel_format;
    out->_pad[0] = 0;
    out->_pad[1] = 0;
}

int gui_available(void) {
    return g_wm.gfx.initialized ? 1 : 0;
}

// C entry point for the bulk-blit service used by the VNC client plugin.
// Mirrors the nexos.gui.api vtable's put_pixel but copies a whole rectangle
// at once instead of one pixel per call.
extern "C" void gui_blit_pixels(int x, int y, int w, int h, const uint32_t* src) {
    if (!g_wm.gfx.initialized) return;
    g_wm.gfx.blit_rect(x, y, w, h, src);
}

// C entry point for the mforms Host.LinuxInput icall.
// Forwards mouse/key events from the managed shell's WebView host directly
// to the VNC backend via lg_send_input.  'buttons' is the RFB button bitmask
// (bit0=left, bit1=middle, bit2=right, 0=all-up); 'key' is an ASCII char
// (0 = no key event).  Negative keysym in the caller was already expanded to
// press+release by mforms.
extern "C" int gui_linux_input(int mx, int my, int buttons, int key) {
    if (buttons != 0 || buttons == 0) {
        /* mouse event */
        lg_send_input(mx, my, buttons, 0);
    }
    if (key != 0) {
        /* keyboard: convert ASCII to RFB keysym */
        int ks = 0;
        switch (key) {
            case 0x08: ks = 0xFF08; break;
            case 0x09: ks = 0xFF09; break;
            case 0x0D: ks = 0xFF0D; break;
            case 0x1B: ks = 0xFF1B; break;
            case 0x7F: ks = 0xFF08; break;
            default:
                if ((unsigned char)key >= 0x20 && (unsigned char)key < 0x7F) ks = (unsigned char)key;
        }
        if (ks != 0) {
            lg_send_input(mx, my, buttons, ks);   // press
            lg_send_input(mx, my, buttons, -ks);  // release
        }
    }
    return 1;
}

// C entry point reporting the current NexOS screen size.  The VNC client
// plugin uses this to boundary-check its framebuffer writes so a rectangle
// larger than (or off-screen vs) the NexOS desktop can never scribble past
// the backbuffer.  Either pointer may be NULL.
extern "C" void gui_get_screen_size(int* w, int* h) {
    if (w) *w = g_wm.gfx.initialized ? (int)g_wm.gfx.width  : 0;
    if (h) *h = g_wm.gfx.initialized ? (int)g_wm.gfx.height : 0;
}

#ifdef FB_DIAG
// =====================================================================
//  Framebuffer diagnostic (white-line hunter)
//  Bypasses the backbuffer/compositor and writes the LFB directly so we can
//  isolate framebuffer *addressing* (fb_base, pitch, pixel format) from the
//  GUI renderer.  Runs once at GUI entry, then halts so the screen can be
//  inspected / captured on real hardware.
//
//  Build variants (make uefi-diag FB_TEST=n):
//     (none)  vertical rainbow bars via REAL pitch  -> reveals fb_base/pitch/format at once
//     FB_TEST=1  red square top-left (test 1: is fb_base writable?)
//     FB_TEST=2  full-screen solid blue (test 3: range/pitch sanity)
//     FB_TEST=3  bars via width*4 pitch (test 2: does the white line vanish?)
// =====================================================================
static void fb_diag_setp(int x, int y, uint32_t rgb, uint32_t eff_pitch) {
    Graphics& g = g_wm.gfx;
    if (!g.lfb || x < 0 || y < 0 ||
        (uint32_t)x >= g.width || (uint32_t)y >= g.height) return;
    uint8_t* p = (uint8_t*)g.lfb + (uint32_t)y * eff_pitch;
    if (g.pixel_format == PXF_RGBX32) {
        p[x*4]   = (uint8_t)((rgb >> 16) & 0xFF);
        p[x*4+1] = (uint8_t)((rgb >> 8)  & 0xFF);
        p[x*4+2] = (uint8_t)( rgb        & 0xFF);
        p[x*4+3] = 0;
    } else if (g.pixel_format == PXF_RGB24 || g.bpp == 24) {
        p[x*3]   = (uint8_t)( rgb        & 0xFF);
        p[x*3+1] = (uint8_t)((rgb >> 8)  & 0xFF);
        p[x*3+2] = (uint8_t)((rgb >> 16) & 0xFF);
    } else if (g.pixel_format == PXF_RGB565 || g.bpp == 16) {
        uint16_t* q = (uint16_t*)p;
        uint32_t c = rgb;
        q[x] = (uint16_t)((((c >> 19) & 0x1F) << 11) |
                          (((c >> 10) & 0x3F) << 5) | ((c >> 3) & 0x1F));
    } else {
        ((uint32_t*)p)[x] = rgb;   /* BGRX32 (most common) */
    }
}

static void fb_hex8(uint8_t v) {
    static const char* hx = "0123456789ABCDEF";
    serial_puts((char*)&hx[(v >> 4) & 0xF]);
    serial_puts((char*)&hx[v & 0xF]);
}

// Format-agnostic LFB write-after-read coherence probe. Writes four known
// bytes at three probe pixels and reads them back.  If the bytes do NOT read
// back identical, the framebuffer mapping is NOT coherent/writable at that
// location -> category 鈶?(fb_base invalid / >4GB page-table mapping broken).
// This is decisive from the serial log alone; no photograph required.
static void fb_diag_probe(void) {
    Graphics& g = g_wm.gfx;
    struct P { int x, y; } pts[3] = { {0,0}, {0,(int)g.height-1}, {(int)g.width/2,(int)g.height/2} };
    serial_puts("[DIAG] === LFB write-after-read probe ===\n");
    for (int k = 0; k < 3; k++) {
        int x = pts[k].x, y = pts[k].y;
        if (x < 0 || y < 0) continue;
        uint8_t* p = (uint8_t*)g.lfb + (uint32_t)y * g.pitch + (uint32_t)x * 4u;
        uint8_t w0=0x12,w1=0x34,w2=0x56,w3=0x78;
        p[0]=w0; p[1]=w1; p[2]=w2; p[3]=w3;
        uint8_t r0=p[0],r1=p[1],r2=p[2],r3=p[3];
        int ok = (r0==w0 && r1==w1 && r2==w2 && r3==w3);
        serial_puts("[DIAG] probe(");
        serial_putdec(x); serial_puts(","); serial_putdec(y);
        serial_puts(") wr=12 34 56 78 rd=");
        fb_hex8(r0); fb_hex8(r1); fb_hex8(r2); fb_hex8(r3);
        serial_puts(ok ? " MATCH\n" : " MISMATCH(fb not writable/coherent)\n");
    }
}

static void gui_fb_diag(void) {
    Graphics& g = g_wm.gfx;
    if (!g.initialized || !g.lfb) {
        serial_puts("[DIAG] framebuffer not initialized - abort\n");
        return;
    }
    serial_puts("[DIAG] === framebuffer diagnostic ===\n");
    serial_puts("[DIAG] lfb=0x"); serial_puthex32((uint32_t)g.lfb);
    serial_puts(" w="); serial_putdec((int)g.width);
    serial_puts(" h="); serial_putdec((int)g.height);
    serial_puts(" pitch="); serial_putdec((int)g.pitch);
    serial_puts(" w*4="); serial_putdec((int)g.width * 4);
    serial_puts(" bpp="); serial_putdec((int)g.bpp);
    serial_puts(" fmt="); serial_putdec((int)g.pixel_format);
    serial_puts("\n");

    uint32_t eff_pitch = g.pitch;
    int variant = 0;
#ifdef FB_TEST
    variant = FB_TEST;
#endif
    if (variant == 3) {
        eff_pitch = (uint32_t)g.width * 4u;
        serial_puts("[DIAG] variant=3 (test2) override pitch=width*4\n");
    } else if (variant == 1) {
        serial_puts("[DIAG] variant=1 (test1) red square top-left\n");
    } else if (variant == 2) {
        serial_puts("[DIAG] variant=2 (test3) full-screen solid blue\n");
    } else {
        serial_puts("[DIAG] variant=0 (default) vertical rainbow bars\n");
    }

    fb_diag_probe();          // write-after-read coherence check (category 鈶?

    /* Clear to black first. */
    for (uint32_t y = 0; y < g.height; y++)
        for (uint32_t x = 0; x < g.width; x++)
            fb_diag_setp((int)x, (int)y, 0x000000, eff_pitch);

    if (variant == 1) {
        /* Test 1: red 80x80 square at top-left to confirm fb_base is writable. */
        uint32_t s = g.width < 80 ? g.width : 80;
        if (g.height < s) s = g.height;
        for (uint32_t y = 0; y < s; y++)
            for (uint32_t x = 0; x < s; x++)
                fb_diag_setp((int)x, (int)y, 0xFF0000, eff_pitch);
    } else if (variant == 2) {
        /* Test 3: full-screen solid blue to expose pitch/range artifacts. */
        for (uint32_t y = 0; y < g.height; y++)
            for (uint32_t x = 0; x < g.width; x++)
                fb_diag_setp((int)x, (int)y, 0x0000FF, eff_pitch);
    } else {
        /* Default + test 2: vertical rainbow bars. */
        static const uint32_t bars[8] = {
            0xFF0000, 0xFF8800, 0xFFFF00, 0x00FF00,
            0x00FFFF, 0x0000FF, 0x8800FF, 0xFF00FF
        };
        uint32_t bw = g.width / 8;
        if (bw < 1) bw = 1;
        for (uint32_t y = 0; y < g.height; y++) {
            for (uint32_t x = 0; x < g.width; x++) {
                uint32_t bi = x / bw;
                if (bi > 7) bi = 7;
                fb_diag_setp((int)x, (int)y, bars[bi], eff_pitch);
            }
        }
    }

    serial_puts("[DIAG] pattern drawn - halting for inspection\n");
    for (;;) asm volatile("hlt" ::: "memory");
}
#endif /* FB_DIAG */

// ---- Boot splash: project Logo (assets/Logo.png via logo.h) ----
// Painted by the 64-bit kernel before the GUI comes up.  We draw directly to
// the frontbuffer using the same g_wm.gfx descriptor that the desktop will
// use, so pitch, bpp and pixel format are guaranteed consistent.  The splash
// stays on screen while mforms_boot() loads the managed shell (the "local
// model") and is overwritten by the desktop when enter_gui() renders.
#if defined(__x86_64__)   // 32-bit kernel is size-limited (512 KiB) and never carries the logo
#include "logo.h"

// Splash frame delay.
//
// BUG (fixed here): this used to spin a volatile counter `ms * 800000` times,
// and the comment claimed the whole thing was "a few hundred milliseconds".
// The 32-bit splash animates 120 frames at 50 ms, i.e. 120 * 50 * 800000 =
// 4.8 BILLION iterations -- measured at roughly 5-13 s under QEMU TCG.  The
// comment was simply false, and because the loop was never tied to the clock
// it also meant different things on different machines.
//
// Now it spins on the real TSC once the PIT calibration has produced a rate,
// so `ms` means milliseconds.  Only if no rate is available (calibration
// failed) does it fall back to a counter spin -- and that fallback is capped,
// because an uncalibrated spin is exactly how this bug happened.
static void splash_busy_wait(uint32_t ms) {
    if (ms == 0) return;
    if (g_tim_tsc_per_ms > 0 && g_tim_tsc_per_ms < 100000000ULL) {
        uint64_t want = (uint64_t)ms * g_tim_tsc_per_ms;
        uint64_t t0 = boot_rdtsc();
        while ((boot_rdtsc() - t0) < want) { /* spin on the real clock */ }
        return;
    }
    // Uncalibrated fallback: bounded so it can never dominate boot time.
    volatile uint32_t n = ms * 2000u;
    while (n--) { }
}

// Pack an 8-bit RGB colour for the current framebuffer format.  The gfx
// descriptor (filled by gfx.init()) is authoritative: bpp==16 -> RGB565,
// bpp==32 -> BGRX32 (pixel_format==0) or RGBX32 (pixel_format==1).
static inline uint32_t splash_pack(uint8_t r, uint8_t g, uint8_t b) {
    const Graphics& gfx = g_wm.gfx;
    if (gfx.bpp == 16) {
        return (uint32_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    }
    if (gfx.pixel_format == PXF_RGBX32) {
        return ((uint32_t)b << 16) | ((uint32_t)g << 8) | r;
    }
    // Default / PXF_BGRX32 (most common UEFI/QEMU).
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

static inline void splash_set_pixel(int x, int y, uint32_t packed) {
    const Graphics& gfx = g_wm.gfx;
    if (x < 0 || y < 0 || x >= gfx.width || y >= gfx.height) return;
    if (gfx.bpp == 16) {
        int pstride = (gfx.pitch > 0) ? (gfx.pitch / 2) : gfx.width;
        ((volatile uint16_t*)gfx.lfb)[(uint32_t)y * pstride + x] = (uint16_t)packed;
    } else if (gfx.bpp == 32) {
        int pstride = (gfx.pitch > 0) ? (gfx.pitch / 4) : gfx.width;
        ((volatile uint32_t*)gfx.lfb)[(uint32_t)y * pstride + x] = packed;
    }
}

// Draw one boot-splash frame: deep-blue backdrop, Logo.png centred, and a
// small Windows-11-style spinner below the logo.  `frame` rotates the dots.
extern "C" void gui_show_splash_frame(int frame) {
    const Graphics& gfx = g_wm.gfx;
    if (!gfx.initialized || (gfx.bpp != 16 && gfx.bpp != 32)) {
        serial_puts("[SPLASH] gfx not ready or unsupported bpp, skipping\n");
        return;
    }
    int w = gfx.width;
    int h = gfx.height;
    int pitch = gfx.pitch;
    bool bpp16 = (gfx.bpp == 16);
    int pstride = bpp16 ? ((pitch > 0) ? (pitch / 2) : w)
                        : ((pitch > 0) ? (pitch / 4) : w);

    // Backdrop = logo base colour (1,20,53).
    uint32_t bg = splash_pack(1, 20, 53);
    if (bpp16) {
        volatile uint16_t* fb = (volatile uint16_t*)gfx.lfb;
        for (int y = 0; y < h; y++) {
            volatile uint16_t* row = fb + (uint32_t)y * pstride;
            for (int x = 0; x < w; x++) row[x] = (uint16_t)bg;
        }
    } else {
        volatile uint32_t* fb = (volatile uint32_t*)gfx.lfb;
        for (int y = 0; y < h; y++) {
            volatile uint32_t* row = fb + (uint32_t)y * pstride;
            for (int x = 0; x < w; x++) row[x] = bg;
        }
    }

    // Logo scale and layout: 2x upscaled so the glyph is clearly visible.
    // The spinner sits below the logo; the whole composition is centred.
    const int SCALE = 2;
    int lw = LOGO_W * SCALE;
    int lh = LOGO_H * SCALE;
    const int SPINNER_R = 16;             // orbit radius of the ring
    const int SPINNER_GAP = 44;          // gap between logo bottom and ring top
    int block_h = lh + SPINNER_GAP + 2 * SPINNER_R + 4;
    int ox = (w - lw) / 2;  if (ox < 0) ox = 0;
    // Centre the visible (glyph+spinner) composition, not the full 256px logo
    // block: the source logo carries transparent padding that sits the glyph in
    // the upper part of its canvas, so offsetting up by ~34 keeps the logo text
    // visually centred on screen with the spinner just below it.
    int oy = (h - block_h) / 2 - 34; if (oy < 0) oy = 0;

    // Windows-11-style spinner: 8 small dots on a circle.  The dot at index 0
    // is the bright head; trailing dots fade into a comet tail.  Positions are
    // precomputed integers for a circle of radius SPINNER_R (no libm/float).
    const int NDOTS = 8;
    static const int8_t orbit_x[NDOTS] = { 0, 11, 16, 11, 0, -11, -16, -11 };
    static const int8_t orbit_y[NDOTS] = { -16, -11, 0, 11, 16, 11, 0, -11 };
    int head = frame % NDOTS; if (head < 0) head = 0;
    const int dot_r = 3;
    int sp_cx = w / 2;
    int sp_cy = oy + lh + SPINNER_GAP + SPINNER_R;
    for (int i = 0; i < NDOTS; i++) {
        int trail = (i - head + NDOTS) % NDOTS;   // 0 = head, 1..7 = trail
        // Windows-11 comet: head brightest, trail fades but every dot stays
        // visible so the full ring reads as a circle.  Clipped to >=48 so the
        // dimmest trailing dot is still clearly above the deep-blue backdrop.
        static const uint8_t TRAIL_BR[NDOTS] = { 255, 238, 220, 200, 180, 158, 135, 112 };
        uint8_t br = TRAIL_BR[trail];
        int pos = (i + head) % NDOTS;
        int cx = sp_cx + orbit_x[pos];
        int cy = sp_cy + orbit_y[pos];
        uint32_t dot = splash_pack(br, br, br);
        for (int dy = -dot_r; dy <= dot_r; dy++) {
            int yy = cy + dy;
            if (yy < 0 || yy >= h) continue;
            for (int dx = -dot_r; dx <= dot_r; dx++) {
                int xx = cx + dx;
                if (xx < 0 || xx >= w) continue;
                // Tiny circular dot: skip corners of the 5x5 bounding box.
                if (dx*dx + dy*dy > dot_r*dot_r + 1) continue;
                splash_set_pixel(xx, yy, dot);
            }
        }
    }

    // Blit the logo, alpha-keyed and upscaled.
    for (int yy = 0; yy < LOGO_H; yy++) {
        for (int xx = 0; xx < LOGO_W; xx++) {
            uint8_t a = g_logo_a[yy * LOGO_W + xx];
            if (a == 0) continue;
            uint16_t v = g_logo_rgb[yy * LOGO_W + xx];
            uint32_t r5 = (v >> 11) & 0x1F, g6 = (v >> 5) & 0x3F, b5 = v & 0x1F;
            uint32_t r = (r5 << 3) | (r5 >> 2);
            uint32_t g = (g6 << 2) | (g6 >> 4);
            uint32_t b = (b5 << 3) | (b5 >> 2);
            if (a < 255) {
                // Blend antialiased edge against the backdrop (1,20,53).
                uint32_t inv = 255 - a;
                r = (r * a + 1u * inv) / 255;
                g = (g * a + 20u * inv) / 255;
                b = (b * a + 53u * inv) / 255;
            }
            uint32_t px = splash_pack((uint8_t)r, (uint8_t)g, (uint8_t)b);
            int sx0 = ox + xx * SCALE;
            int sy0 = oy + yy * SCALE;
            for (int sy = sy0; sy < sy0 + SCALE; sy++) {
                if (sy < 0 || sy >= h) continue;
                for (int sx = sx0; sx < sx0 + SCALE; sx++) {
                    if (sx < 0 || sx >= w) continue;
                    splash_set_pixel(sx, sy, px);
                }
            }
        }
    }

    serial_puts("[SPLASH] frame drawn\n");
}

// Compatibility wrapper: any older one-shot caller still gets the logo.
extern "C" void gui_show_logo(void) { gui_show_splash_frame(0); }

// Animate the spinner for a short visible interval, then return.  The caller
// continues by loading the local model; the splash remains on screen until
// the desktop is rendered.
extern "C" void gui_show_splash_animated(int frames, int ms_per_frame) {
    for (int i = 0; i < frames; i++) {
        gui_show_splash_frame(i);
        splash_busy_wait(ms_per_frame);
    }
}
#else
static inline void gui_show_splash_frame(int frame) { (void)frame; }
static inline void gui_show_splash_animated(int frames, int ms_per_frame) { (void)frames; (void)ms_per_frame; }
static inline void gui_show_logo(void) {}
#endif // __x86_64__ (boot splash)

// Off-screen rendering selftest.  Defined in gui_selftest.cpp, which is
// textually included by gui.cpp AFTER this file so that it shares this
// translation unit (and can therefore touch the internal-linkage Graphics).
// 32-bit builds get a no-op: the 32-bit kernel must stay below the EBDA at
// 0x9FC00 and has no room for a test harness.
#if defined(__x86_64__)
extern "C" void gui_run_selftest(void);
#else
static inline void gui_run_selftest(void) {}
#endif

void gui_enter(void) {
#ifdef FB_DIAG
    gui_fb_diag();          // draw raw test pattern and halt for inspection
#endif
    // Deep off-screen test of the base rendering pipeline.  Runs exactly once
    // (guarded inside gui_run_selftest), BEFORE force_clear_lfb()/splash/
    // render_all(), so it cannot race with the first desktop paint.  It draws
    // into a private 200x200 canvas and restores gfx.backbuffer afterwards.
    gui_run_selftest();
    *(volatile uint8_t*)0x5101 = 8;   // milestone: gui_enter reached
    diag_step(333, "gui_enter starting");
    // ---- [TIM] start the boot-phase clock ----
    // Calibrate BEFORE measuring: enter_gui() would otherwise calibrate only
    // after mforms_boot(), i.e. after the phase we most want to measure.
    // calibrate_tsc() is idempotent and cheap (one 10 ms PIT one-shot).
    if (g_wm.anim_tsc_per_ms == 0) g_wm.calibrate_tsc();
    g_tim_tsc_per_ms = (uint64_t)g_wm.anim_tsc_per_ms;   // 0 => cycles only
    g_tim_last_tsc = 0;
    tim_mark("gui_enter entry");
    // Tell the GPU driver which mode it has to scan out before it enables the
    // device -- an enabled SVGA device takes the surface size from its own
    // registers, so it must be told what the kernel is actually drawing.
    // Tell the device to scan the BACKBUFFER, not the VBE LFB.  The compositor
    // draws into the backbuffer, so if the device scans the LFB instead, every
    // frame still costs a full 3.7 MB CPU copy and the 2D engine cannot help.
    // Passing the backbuffer's physical address (identity-mapped RAM in both
    // kernels) makes present() a single C_UPDATE command.
    // SCANOUT STAYS ON THE VBE LFB.
    //
    // Taking the scanout over onto the compositor's backbuffer made the screen
    // go completely BLACK (measured: 0.0% non-black pixels, 1 distinct hue, via
    // tools/shot_check.py).  The device accepted the mode -- it programmed
    // 1024x768 bpp=32 pitch=4096 fb=0x01500000 and read that back unchanged --
    // yet nothing appeared, so on this VMM the scanout surface cannot simply be
    // an arbitrary guest-RAM block; it has to be the firmware-provided
    // framebuffer.
    //
    // So the driver keeps the firmware scanout (the proven path) and the 2D
    // acceleration stays available for RECT_FILL, which the compositor can still
    // use for large solid fills without changing where pixels are displayed.
    svga_mode_hint(g_wm.gfx.width, g_wm.gfx.height, g_wm.gfx.bpp, g_wm.gfx.pitch);
    // The SVGA-II driver now enables itself by DEFAULT, but FAIL-SAFE: in
    // sv_fifo_init() it writes the mode to the registers and reads them back,
    // and only raises svga_scanout_enabled() when the negotiated width/height/
    // bpp AND the framebuffer base match exactly what stage2/VBE set up.  If
    // the device tries any format the firmware did not (e.g. vmsvga's 32bpp
    // against a 16bpp VBE framebuffer) the enable is WITHHELD and the GUI
    // keeps its CPU path -- so an enabled device can never stripe/blank the
    // screen.  The painted-arrow cursor fallback always remains available.
    // The framebuffer is up by now: pick how the pointer will be presented
    // (GPU cursor plane / hypervisor cursor / painted arrow).
    select_cursor_backend();
#if defined(__x86_64__)
    // The GUI must draw to the address the Address Management Registry says is
    // the framebuffer virtual address (FB_VIRT).  In 64-bit that is the REAL
    // (identity-mapped) high framebuffer -- NOT the 0xF0000000 shadow window,
    // which only exists in the 32-bit compat page tables and would #PF here.
    // Fall back to the raw VbeInfo read only if the registry was never filled.
    {
        // Always prefer the GOP framebuffer base the UEFI loader stashed at
        // 0x5000 -- it is the address boot_beacon() already proved reachable on
        // real hardware (incl. >4GB LFBs).  addr_virt(ADDR_FB_VIRT) can be 0
        // (gfx init got a truncated 32-bit phys when framebuffer_phys64 was
        // unset) or point at the 0xF0000000 shadow window that only exists in
        // the 32-bit compat page tables; both #PF the instant gfx.* writes.
        volatile uint8_t* vb = (volatile uint8_t*)0x5000;
        uint64_t fb64 = *(volatile uint64_t*)(vb + 0x10);
        uint64_t fbv  = (fb64 != 0) ? fb64 : addr_virt(ADDR_FB_VIRT);
        if (fbv == 0) fbv = (uint64_t)(uintptr_t)g_wm.gfx.lfb;   // last resort
        g_wm.gfx.lfb = (volatile uint32_t*)(uintptr_t)fbv;
        addr_set(ADDR_FB_VIRT, fbv, fbv, 0, ADDR_FLAG_FB);
    }
#endif
    tim_mark("cursor+fb setup");

#if defined(__x86_64__)
    // Show the NexOS boot splash (centred logo + spinner) right before the
    // managed shell / local model is loaded.  The splash stays on screen
    // during mforms_boot(); enter_gui() paints the desktop over it once the
    // model finishes loading, so the logo disappears exactly when ready.
    // Splash BUDGET.  The splash exists to cover the managed-shell load
    // (mforms_boot, measured ~0.9 s) -- it must not itself become the delay.
    //
    // This used to be 120 frames x 50 ms = 6.0 s of animation BEFORE loading
    // even started, plus ~1.5 s of full-screen redraws: [TIM] measured the
    // block at 7.57 s of a 9.2 s path to the desktop (82%).  Note the splash
    // is compiled for x86_64 only (the 32-bit kernel is size-limited and does
    // not carry the logo), so this cost was specific to the 64-bit boot.
    const uint32_t SPLASH_FRAMES       = 24;
    const uint32_t SPLASH_MS_PER_FRAME = 40;   // ~0.96 s of animation
    serial_puts("[SPLASH] starting animation\n");
    gui_show_splash_animated((int)SPLASH_FRAMES, (int)SPLASH_MS_PER_FRAME);
    serial_puts("[SPLASH] model load begins\n");
    tim_mark("splash animation");
#endif
    // Time the managed-shell bring-up: the boot animation currently hands the
    // screen over BEFORE this, so whatever it costs is a period with a frozen
    // picture.  Measure it before deciding how much machinery to spend on it.
    {
        if (g_shell_desktop) {
            // P2c: the native ring-3 shell package replaces the managed
            // C# desktop entirely -- no CLR slot, no Demo.mex.  The shell
            // blob boots lazily on the first composited frame (see
            // render_all -> pkg_shell_tick).
            serial_puts("[BOOT] shell mode: managed desktop skipped\n");
        } else {
        uint64_t mt0 = boot_rdtsc();
        mforms_boot();      // bring the managed (C#) shell online before drawing
        uint64_t mt1 = boot_rdtsc();
        serial_puts("[BOOT] mforms_boot cycles=");
        serial_u64(mt1 - mt0);
        if (g_tim_tsc_per_ms) {
            serial_puts(" us=");
            serial_u64(((mt1 - mt0) * 1000ULL) / g_tim_tsc_per_ms);
        }
        serial_puts("\n");
        }
    }
    tim_mark("post-mforms report");   // [BOOT] above is the whole mforms_boot
    // Enter the GUI and paint the desktop unconditionally.  The old
    // g_skip_enter_gui guard (a temporary voice-test workaround for a
    // supposed enter_gui() return-hang) was skipping the ENTIRE native
    // desktop paint on real hardware, leaving the framebuffer at its
    // firmware-default light-gray (140,140,140) -- exactly the symptom
    // reported on the Iris Xe laptop.  The hang never reproduced
    // (enter_gui() returns cleanly to "Entered GUI mode"), so we no
    // longer skip it.  See 2026-08-18 root-cause notes.
    g_wm.enter_gui();
    tim_mark("enter_gui total (desktop painted)");
}

int gui_is_active(void) {
    return g_wm.gui_mode ? 1 : 0;
}

void gui_mouse_move(int dx, int dy) {
    g_wm.handle_mouse_move(dx, dy);
}

void gui_mouse_position(uint32_t raw_x, uint32_t raw_y) {
    if (!g_wm.gui_mode) return;
    int x = (int)((uint64_t)raw_x * g_wm.gfx.width  / 0xFFFF);
    int y = (int)((uint64_t)raw_y * g_wm.gfx.height / 0xFFFF);
    g_wm.set_mouse_position(x, y);
}

void gui_mouse_down(void) {
    g_wm.handle_mouse_down();
}

void gui_mouse_up(void) {
    g_wm.handle_mouse_up();
}

void gui_mouse_wheel(int dz) {
    g_wm.handle_mouse_wheel(dz);
}

void gui_mouse_down_right(void) {
    g_wm.handle_mouse_down_right();
}

// BUILD MARKER: if this appears in the serial log, the running image is the
// one built from this source tree.
extern "C" void gui_build_marker(void) {
    serial_puts("[MARK] gui_legacy standalone build");
    serial_puts(" ");
}

int gui_handle_key(char ch) {

    serial_puts("[HK] ");
    serial_putdec((int)ch);
    serial_puts(" ");
    return g_wm.handle_key(ch) ? 1 : 0;
}

// P2e: Ctrl+1..4 arrive as a dedicated KbdEvent (not a printable char),
// so the switch is done here, in the GUI layer that owns render_all().
// winsrv hides windows outside the active desktop; the forced full root
// damage in winsrv_desktop_set() makes the next composite clean.
extern "C" void gui_desktop_switch(int idx) {
    if (winsrv_desktop_set(idx) < 0) return;
    g_wm.render_all();
}

void gui_handle_ctrl(int code) {
    g_wm.handle_ctrl(code);
}

// ---- special-key forwarding to a managed (C#) window ---------------
//
// THE GAP THIS CLOSES: every shortcut an editor needs -- arrows, Home,
// End, PageUp/PageDown, Delete -- arrives as a distinct non-character
// key, but the desktop consumed all of them itself and only CHARACTER
// codepoints were ever handed to a managed app via mforms_key().  A C#
// TextBox therefore could never move its caret: the key never reached
// it.
//
// The rules, in order:
//   1. If a managed window has focus, the key belongs to that app.
//      Returns 1.
//   2. Otherwise the key falls through to desktop navigation.  Returns 0.
//
// Codes are the negative values TBox::Key() understands (Forms.cs):
//   -7 Left  -8 Right  -11 Up  -12 Down  -13 Home  -14 End
//   -15 PageUp  -16 PageDown
int gui_special_key_to_managed(int code) {
    if (!g_wm.gui_mode) return 0;
    // Demo-only has NO windows, so the full-screen managed UI owns the
    // entire keyboard.  Without this branch the arrows / Home / End /
    // PageUp / PageDown were swallowed by desktop navigation and a text
    // field could never move its caret.  Negative codes match TBox::Key
    // and Input.Key (UiApi.cs).
    if (mforms_demo_only()) {
        mforms_desktop_key(code);
        gui_invalidate_managed();
        g_wm.render_all();
        return 1;
    }
    int id = g_wm.focused_managed_window();
    if (id < 0) return 0;                 // no managed window: desktop keeps it
    mforms_key(id, code);
    g_wm.render_all();                    // the caret moved; repaint
    return 1;
}

// Keyboard-driven UI control: Win key toggles the Start menu; the arrow keys /
// Tab move the keyboard focus (or navigate an open Start menu).
void gui_toggle_start_menu(void) {
    // Reached only on a clean Win key-UP (the keyboard driver suppresses
    // Win+<key> chords), so this serial mark doubles as the key-up proof.
    serial_puts("[GUI] key: Win RELEASED -> toggle Start menu\n");
    g_wm.toggle_start_menu();
}
void gui_desktop_nav(int code) {
    // Tab (code 5) is the ONLY navigation key still routed here in
    // Demo-only (all arrows are handled by gui_special_key_to_managed).
    // Hand it to the managed UI as a literal '\t' so Input.Next() can
    // cycle the fields; desktop_nav() would just cycle zero windows.
    if (mforms_demo_only() && code == 5) {
        mforms_desktop_key(9);
        gui_invalidate_managed();
        g_wm.render_all();
        return;
    }
    const char* n = (code == 1) ? "up" : (code == 2) ? "down"
                  : (code == 3) ? "left" : (code == 4) ? "right" : "tab";
    serial_puts("[GUI] key: nav "); serial_puts(n); serial_puts("\n");
    g_wm.desktop_nav(code);
}

// Toggle Chinese/English input mode (bound to the Shift key).
void gui_toggle_ime(void) {
    g_wm.gui_toggle_ime();
}

int gui_get_width(void)  { return g_wm.gfx.width; }
int gui_get_height(void) { return g_wm.gfx.height; }

void gui_create_window(int x, int y, int w, int h, const char* title) {
    g_wm.create_window(x, y, w, h, title, APP_NONE);
    g_wm.render_all();
}

void gui_draw_text(int x, int y, const char* text) {
    if (!g_wm.gui_mode) return;
    g_wm.gfx.draw_text_transparent(x, y, text, C_WIN_TEXT);
}

void gui_fill_rect(int x, int y, int w, int h, uint32_t color) {
    if (!g_wm.gui_mode) return;
    g_wm.gfx.fill_rect(x, y, w, h, color);
}

// ---- Tick: update internal time but no longer draw the top-bar clock ----
// The clock was removed from the top-right corner by request; the language
// indicator (涓?/ EN) is drawn by draw_topbar() and refreshed on IME toggle.
void gui_tick(void) {
    if (!g_wm.gui_mode) return;
    g_wm.update_clock();

    // ---- P0: deferred drag/scrollbar composite -------------------------
    // Input handlers only move the window and set this flag; the actual
    // repaint happens here, after the input queue has been serviced.  It is
    // rate-limited so window motion cannot starve the pointer: the pointer is
    // redrawn in the input path (one present_rect of its 32x32 box), so it
    // stays smooth even when this composite is skipped for a tick.
    if (g_drag_repaint_pending) {
        static uint32_t last_drag_paint_ms = 0;
        uint32_t dpnow = g_wm.tick_ms_now();
        if ((uint32_t)(dpnow - last_drag_paint_ms) >= 15u) {
            last_drag_paint_ms = dpnow;
            g_drag_repaint_pending = false;
            g_wm.render_all();
        }
    }
    // ---- M-063: keep the frame pump alive while a drag ghost is up ------
    //  The repaint policy below is "an idle desktop costs ZERO repaints".
    //  That is right for a desktop, and wrong for a ghost that follows the
    //  pointer: without a frame the icon is drawn once and then FREEZES in
    //  place (and the frame after the release never presents the erased
    //  corner).  winsrv_drag_live() is true while the gesture has a ghost
    //  on screen and for the single erase frame after it ends.
    if (winsrv_drag_live()) {
        static uint32_t last_ghost_paint_ms = 0;
        uint32_t gnow = g_wm.tick_ms_now();
        if ((uint32_t)(gnow - last_ghost_paint_ms) >= 16u) {
            last_ghost_paint_ms = gnow;
            g_wm.render_all();
        }
    }
    // ---- M-064: keep the frame pump alive while a package plays media ----
    //  Same reasoning as the drag ghost above: the repaint policy is "an idle
    //  desktop costs ZERO repaints", and a resident package is only ticked
    //  from inside a frame -- so an idle desktop ticks it about twice a
    //  second.  Measured, that was the reason a 10 fps clip crawled and the
    //  audio ring ran dry.  A package asks for continuous frames through
    //  NEX_SYS_FRAME_HOLD; the request dies with the process.
    if (pkg_frame_hold()) {
        static uint32_t last_media_paint_ms = 0;
        uint32_t mno = g_wm.tick_ms_now();
        if ((uint32_t)(mno - last_media_paint_ms) >= 16u) {
            last_media_paint_ms = mno;
            g_wm.render_all();
        }
    }
    // Keep the frame pump alive while a background GGUF decode is running.
    // The overlay pass (mforms_paint_overlay) advances the job a few layers
    // per frame, and AiChat.cs re-arms SetAnim(1) on each paint.  This extra
    // re-arm is a safety net against the stale-animation watchdog clearing
    // the flag between two managed paints and stalling the decode.
#if defined(__x86_64__)
    if (ai_async_status() == 1) g_mforms_anim = 1;
#endif
    // Repaint ONLY when something actually needs a new frame:
    //  - the managed shell is running an animation (AI thinking dots /
    //    typewriter reveal) and asked for continuous frames via SetAnim(1)
    //    (g_mforms_anim != 0);
    //  - otherwise input events (mouse click / key / window operations)
    //    already call render_all() from their own handlers, and the cursor
    //    is redrawn locally via present_rect().  An idle desktop therefore
    //    costs ZERO repaints -- we never paint "just in case".
    if (g_mforms_anim) {
        // BUG-#0 (moire) DEADLOCK FIX: g_mforms_anim can be left at 1 with no
        // way back to 0.  The managed shell arms it (SetAnim(1)) during Init /
        // tween starts, and the ONLY thing that ever clears it is Anim.Tick(),
        // which runs inside mforms_paint_desktop().  But render_all() skips
        // that call whenever repaint_desk==0 (the desktop layer is cached), so
        // once the last tween settles the driver stays armed forever:
        //   anim=1 -> frames keep coming -> paint_desktop still skipped
        //          -> Tick never runs -> anim stays 1 ... (self-sustaining)
        // On an idle desktop that means the translucent overlay is
        // alpha-blended onto the RETAINED backbuffer ~10x/sec, accumulating
        // coverage -> the reported moire.
        //
        // Break the cycle: if the desktop layer is NOT being repainted there is
        // nothing that can advance a managed tween this frame, so an armed
        // driver that produced no desktop repaint for several consecutive
        // ticks is stale -- release it and let the shell fall back to
        // event-driven repaints.  A genuine animation always sets
        // g_desk_refresh_pending (which forces repaint_desk), so this cannot
        // cut a real animation short.
        static int s_anim_stale = 0;
        if (g_desk_refresh_pending != 0 || g_desk_needs_full)
            s_anim_stale = 0;
        else if (++s_anim_stale >= 8) {
            s_anim_stale = 0;
            g_mforms_anim = 0;   // release the stale frame driver
        }
        uint32_t now = g_wm.tick_ms_now();
        // ~60 fps cadence.  This used to be 33 ms, which hard-capped the whole
        // shell at 30 fps even after the compositor was optimised down to a
        // ~14 ms frame -- the cap, not the renderer, was the bottleneck.
        if ((uint32_t)(now - g_wm.last_ai_repaint_ms) >= 16) {
            g_wm.last_ai_repaint_ms = now;
            g_wm.render_all();
        }
    } else {
        // BUG-#0 (idle repaint accumulation): this branch used to call
        // render_all() unconditionally every 500 ms, for as long as the desktop
        // sat idle.  That was NOT free, contrary to the old comment: each pass
        // re-runs the whole compositor and alpha-blends the overlay (taskbar /
        // Start menu / HUD) over the RETAINED backbuffer.  Repeatedly blending a
        // translucent element over itself accumulates coverage, which is exactly
        // the moire / ghosting the bug reports.  Drive a frame ONLY while
        // something is genuinely settling:
        //   - g_desk_refresh_pending : a managed layer asked for a repaint
        //   - g_desk_needs_full      : the desktop layer is known stale
        //   - g_over_force_n > 0     : a forced overlay countdown is running
        // When all are clear the desktop is settled and idle costs ZERO frames.
        // Mouse hover refresh (BUG-MOUSE-1): removing the unconditional 500 ms
        // idle repaint (see the BUG-#0 note below) also removed the ONLY thing
        // that ever refreshed hover feedback -- handle_mouse_move() repaints
        // just the cursor sprite, so caption buttons, app buttons and desktop
        // icons never lit up until the next click.  Service the pending hover
        // refresh once the pointer has come to REST (>=120 ms since the last
        // move).  Repainting only after the pointer stops keeps the poll loop
        // free while the mouse is actually travelling (a full render_all()
        // blocks it long enough to drop i8042 bytes and make the pointer jump),
        // and it is exactly the moment the user expects a highlight to appear.
        if (g_wm.mouse_hover_pending) {
            uint32_t hnow = g_wm.tick_ms_now();
            if ((uint32_t)(hnow - g_wm.mouse_hover_ms) >= 120u) {
                g_wm.mouse_hover_pending = false;
                // Hovering a desktop icon / portal tile only changes the
                // managed ICON layer, and that layer is otherwise repainted
                // solely when the window set changes -- so without this the
                // icon highlight never appears (0/1408 px measured).  Only on
                // the rest-refresh (not while moving), so idle stays clean.
                if (g_wm.pointer_over_desktop_surface()) g_desk_needs_full = true;
                g_wm.last_ai_repaint_ms  = hnow;
                g_wm.render_all();
                // Trace the refresh: one line per second at most (a moving
                // pointer "rests" every time it pauses, so an unthrottled log
                // could flood COM1 at 115200 baud).
                perf_hover_n++;
                static uint32_t hov_log_t = 0;
                if ((uint32_t)(hnow - hov_log_t) >= 1000u) {
                    hov_log_t = hnow;
                    serial_puts("[HOVER] refresh n=");
                    serial_putdec((int)perf_hover_n);
                    serial_puts(" at ");
                    serial_putdec(g_wm.mouse_x);
                    serial_puts(",");
                    serial_putdec(g_wm.mouse_y);
                    serial_puts("\n");
                }
            }
        }
        if (g_desk_refresh_pending != 0 || g_desk_needs_full || g_over_force_n > 0) {
            uint32_t now = g_wm.tick_ms_now();
            if ((uint32_t)(now - g_wm.last_ai_repaint_ms) >= 500) {
                g_wm.last_ai_repaint_ms = now;
                g_wm.render_all();
            }
        }
    }
}

void gui_animate_frame(void) {
    if (!g_wm.gui_mode) return;
    /* A settled desktop does NOT call render_all(), so pumping the Linux
     * window from there starves the guest.  This runs on every event-loop
     * pass; the backend's slice is short and returns IF to the GUI. */
    if (lg_active()) {
        lg_ensure_init();
        lg_poll(g_wm.tick_ms_now());
    }
    g_wm.animate_frame();
}

// Push the backbuffer to the LFB right now.
//
// This is what makes "semi-blocking" work: the managed shell draws a
// placeholder ("姝ｅ湪鎵撳紑 鈥?) at the end of its paint, calls this, and only
// THEN makes the long blocking host call (PE load / big file read / app
// launch).  The frame that says what is going on is on screen for the whole
// stall, so the work blocks but the UI in front of it never looks dead.
//
// DELIBERATELY present-only -- it must NOT re-render.  Re-rendering here would
// call back into the managed paint while a managed call is still on the stack
// (this is invoked from inside an i-call), and nesting MiniCLR calls corrupts
// its context/heap.  Flipping the already-painted backbuffer is enough and is
// safe from any context.
extern "C" void gui_repaint_now(void) {
    if (!g_wm.gui_mode || !g_wm.gfx.initialized) return;
    g_wm.gfx.present();
}

// ---- Render VGA text buffer to framebuffer (for text mode overlay) ----
void gui_render_text_mode(void) {
    if (!g_wm.gfx.initialized || g_wm.gui_mode) return;
    static const uint32_t vga_pal[16] = {
        0x000000, 0x0000AA, 0x00AA00, 0x00AAAA,
        0xAA0000, 0xAA00AA, 0xAA5500, 0xAAAAAA,
        0x555555, 0x5555FF, 0x55FF55, 0x55FFFF,
        0xFF5555, 0xFF55FF, 0xFFFF55, 0xFFFFFF
    };
    g_wm.gfx.clear_screen(COLOR_BLACK);
    volatile uint16_t* vga = (volatile uint16_t*)0xB8000;
    int text_w = 80 * 8;
    int text_h = 25 * 16;
    int off_x = (g_wm.gfx.width - text_w) / 2;
    int off_y = (g_wm.gfx.height - text_h) / 2;
    if (off_x < 0) off_x = 0;
    if (off_y < 0) off_y = 0;
    for (int row = 0; row < 25; row++) {
        for (int col = 0; col < 80; col++) {
            uint16_t entry = vga[row * 80 + col];
            char ch = (char)(entry & 0xFF);
            uint8_t attr = (entry >> 8) & 0xFF;
            uint32_t fg = vga_pal[attr & 0x0F];
            uint32_t bg = vga_pal[(attr >> 4) & 0x0F];
            g_wm.gfx.draw_char(off_x + col * 8, off_y + row * 16, ch, fg, bg);
        }
    }
}

// ---- Session persistence ----------------------------------------------
// On exit, the list of running windows is written to durable storage (the
// MKFS data disk via the kernel callback); on the next GUI entry they are
// reopened at the same position.  This is the lightweight "hibernate" the
// shell offers: quit the GUI -> reboot -> the apps come back.
extern "C" int gui_session_save(void) {
    if (!g_cb.session_save) return -1;
    uint8_t buf[2 + MAX_WINDOWS * 9];
    int n = 0;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (g_wm.windows[i].visible && g_wm.windows[i].launch_kind != APP_NONE)
            n++;
    if (n == 0) return 0;              // nothing running: no session to keep
    buf[0] = 'S';
    buf[1] = (uint8_t)n;
    int p = 2;
    for (int i = 0; i < MAX_WINDOWS && p + 9 <= (int)sizeof(buf); i++) {
        Win11Window& w = g_wm.windows[i];
        if (!w.visible || w.launch_kind == APP_NONE) continue;
        buf[p++] = (uint8_t)w.launch_kind;
        buf[p++] = (uint8_t)(w.x & 0xFF); buf[p++] = (uint8_t)((w.x >> 8) & 0xFF);
        buf[p++] = (uint8_t)(w.y & 0xFF); buf[p++] = (uint8_t)((w.y >> 8) & 0xFF);
        buf[p++] = (uint8_t)(w.w & 0xFF); buf[p++] = (uint8_t)((w.w >> 8) & 0xFF);
        buf[p++] = (uint8_t)(w.h & 0xFF); buf[p++] = (uint8_t)((w.h >> 8) & 0xFF);
    }
    int r = g_cb.session_save("session", buf, p);
    serial_puts("[SESS] saved "); serial_putdec(n); serial_puts(" windows\n");
    return r;
}

extern "C" int gui_session_restore(void) {
    if (!g_cb.session_load) return -1;
    uint8_t buf[2 + MAX_WINDOWS * 9];
    int rd = g_cb.session_load("session", buf, sizeof(buf));
    if (rd < 3 || buf[0] != 'S') return -1;
    int n = buf[1], p = 2, restored = 0;
    for (int i = 0; i < n && p + 9 <= rd; i++) {
        int kind = buf[p++];
        int x = buf[p] | ((int)buf[p + 1] << 8); p += 2;
        int y = buf[p] | ((int)buf[p + 1] << 8); p += 2;
        int ww = buf[p] | ((int)buf[p + 1] << 8); p += 2;
        int hh = buf[p] | ((int)buf[p + 1] << 8); p += 2;
        // The Terminal shortcut exits the GUI by design -- never restore it.
        if (kind == (int)APP_TERMINAL) continue;
        int before = g_wm.window_count;
        g_wm.launch_app((AppType)kind);
        if (g_wm.window_count > before) {
            Win11Window& w = g_wm.windows[g_wm.window_count - 1];
            w.x = x; w.y = y; w.w = ww; w.h = hh;
            restored++;
        }
    }
    serial_puts("[SESS] restored "); serial_putdec(restored); serial_puts(" windows\n");
    return restored;
}

// ---- Exit GUI mode ----
void gui_exit(void) {
    if (!g_wm.gui_mode) return;
    g_wm.cursor.hide(g_wm.gfx);
    g_wm.gui_mode = false;
    g_wm.drag_window = -1;
    g_wm.start_menu_open = false;
    // Keep windows but they're not visible in text mode

    // Persist the running-app list so a reboot can reopen them.
    gui_session_save();

    // Keep the VBE graphics mode + framebuffer console active and render the
    // text terminal onto the LFB, exactly as during boot (VGA_MEMORY already
    // points at the shadow buffer).  Disabling Bochs VBE and switching to raw
    // VGA text mode leaves a black screen on QEMU, so we no longer do that.
    // The dirty-cell renderer must be told to repaint everything: the LFB
    // still holds the desktop while the text snapshot matches VGA_MEMORY,
    // so without a forced redraw the terminal would never appear until some
    // cell changed (e.g. the mouse flipped a character).
    fb_console_force_redraw();
    fb_console_render();
    serial_puts("[GUI] Exited GUI mode, fbcon text mode (VBE stays active)\n");
}

// ---- Remote-control security guard: implementation ----
// Full-screen "NexOS 安全模式" overlay.  Triggered by kernel.cpp's remote
// command entry points (COM1 bridge / SSH) via gui_remote_begin()/cmd().

static void remote_log_push(const char* cmd) {
    if (g_remote_log_n < 8) {
        int i = 0; while (cmd[i] && i < 255) g_remote_log[g_remote_log_n][i] = cmd[i], i++;
        g_remote_log[g_remote_log_n][i] = 0; g_remote_log_n++;
    } else {
        for (int k = 0; k < 7; k++) {
            int j = 0; while (g_remote_log[k+1][j] && j < 255) g_remote_log[k][j] = g_remote_log[k+1][j], j++;
            g_remote_log[k][j] = 0;
        }
        int i = 0; while (cmd[i] && i < 255) g_remote_log[7][i] = cmd[i], i++;
        g_remote_log[7][i] = 0;
    }
}

// Push one finished OUTPUT line into the overlay's output ring.
static void remote_out_push(const char* s) {
    if (g_remote_out_n < 14) {
        int i = 0; while (s[i] && i < 126) g_remote_out[g_remote_out_n][i] = s[i], i++;
        g_remote_out[g_remote_out_n][i] = 0; g_remote_out_n++;
    } else {
        for (int k = 0; k < 13; k++) {
            int j = 0; while (g_remote_out[k+1][j] && j < 126) g_remote_out[k][j] = g_remote_out[k+1][j], j++;
            g_remote_out[k][j] = 0;
        }
        int i = 0; while (s[i] && i < 126) g_remote_out[13][i] = s[i], i++;
        g_remote_out[13][i] = 0;
    }
}

// Append command OUTPUT (streamed through the terminal sink while a remote
// command executes) to the remote-control overlay, so an observer watching
// the machine sees not only the command but also what it actually did.
extern "C" void gui_remote_output(const char* s, int n) {
    if (!s || n <= 0) return;
    bool pushed = false;
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if (c == '\n') {
            if (g_remote_li == 0) {
                // Stream contained a blank line.  Rendering it as a real empty
                // line made the panel look like "one char, blank, one char...".
                // Push a visible newline symbol (↵, U+21B5) so an empty line is
                // still obvious instead of an invisible gap.
                remote_out_push("\xE2\x86\xB5");
            } else {
                g_remote_line[g_remote_li] = 0; remote_out_push(g_remote_line);
            }
            g_remote_li = 0; pushed = true;
        } else if (c == '\r') {
            // ignore carriage returns
        } else if (g_remote_li < 126) {
            g_remote_line[g_remote_li++] = c;
        } else {
            g_remote_line[g_remote_li] = 0; remote_out_push(g_remote_line); g_remote_li = 0; pushed = true;
            g_remote_line[g_remote_li++] = c;
        }
    }
    // NOTE: no flush here.  The sink is called once per character, so a flush
    // at the end of every call would push each character as its own row.
    // The pending partial line is flushed on '\n', when the buffer fills, or
    // by gui_remote_end() when the remote session finishes.
    if (pushed && g_wm.gui_mode) g_wm.render_all();
}

// Mask secrets before echoing a remote command on screen: any "key <token>"
// has its token replaced with '*' so API keys never appear in the overlay
// (or in a recording of it).
static void remote_mask_secrets(char* s) {
    for (int i = 0; s[i]; i++) {
        if (s[i]=='k' && s[i+1]=='e' && s[i+2]=='y' && (s[i+3]==' '||s[i+3]=='\t')) {
            int j = i + 4;
            while (s[j]==' '||s[j]=='\t') j++;
            while (s[j] && s[j]!=' ' && s[j]!='\t') { s[j] = '*'; j++; }
            i = j - 1;
        }
    }
}

extern "C" void gui_remote_begin(const char* who) {
    g_remote_active = true;
    int i = 0;
    if (who) while (who[i] && i < 63) g_remote_who[i] = who[i], i++;
    g_remote_who[i] = 0;
}

extern "C" void gui_remote_cmd(const char* cmd) {
    if (!cmd) return;
    g_remote_active = true;
    char masked[512];
    int mi = 0;
    while (cmd[mi] && mi < 510) { masked[mi] = cmd[mi]; mi++; }
    masked[mi] = 0;
    remote_mask_secrets(masked);
    int i = 0; while (masked[i] && i < 511) g_remote_cmd[i] = masked[i], i++;
    g_remote_cmd[i] = 0;
    remote_log_push(masked);
    if (g_wm.gui_mode) g_wm.render_all();   // pop the panel immediately
}

extern "C" void gui_remote_end(void) {
    // Flush any pending partial line so the last output row is not lost.
    if (g_remote_li > 0) {
        g_remote_line[g_remote_li] = 0;
        remote_out_push(g_remote_line);
        g_remote_li = 0;
    }
    g_remote_active = false;
    // The guard drew an opaque full-screen overlay into the backbuffer, so the
    // cached managed desktop layer behind it is now stale.  With perf_opt=1 the
    // compositor only repaints the desktop when its window-set signature
    // changes (or this flag is set); without it the wallpaper/icons would stay
    // covered by the dim backdrop until some unrelated full repaint.  Force one.
    g_desk_needs_full = true;
}

// ---------------------------------------------------------------------------
// GUI TEST HARNESS (serial-driven control API)
// ---------------------------------------------------------------------------
// Lets an automated test (or a human over the serial console) drive the exact
// same GUI code paths a real mouse would, by name instead of by pixel coord:
//
//   gt open <app>        launch an app window (filexplorer/terminal/calc/...)
//   gt fe_open           open the File Explorer window (no double-click needed)
//   gt fe_tab <0|1|2>    switch the FE window's FS tab (MKFS/SFS/FAT32)
//   gt click <x> <y>     set the pointer and run a left-button down
//   gt rclick <x> <y>    set the pointer and run a right-button down
//   gt status            dump window/mouse/fe-cache state to serial
//
// The kernel's serial line routes any line prefixed "gt " here (see
// kernel.cpp).  Everything just calls the real Win11Desktop handlers, so a
// passing test means the on-screen behaviour is identical to a live click.
extern "C" void gui_test_cmd(const char* cmd) {
    if (!cmd) return;
    // skip the "gt " prefix if present
    const char* p = cmd;
    if (p[0] == 'g' && p[1] == 't' && p[2] == ' ') p += 3;
    char tok[64]; int ti = 0;
    auto next_tok = [&]() -> const char* {
        ti = 0;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) return nullptr;
        while (*p && *p != ' ' && *p != '\t' && ti < 63) {
            char c = *p++;
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');  // lowercase for matching
            tok[ti++] = c;
        }
        tok[ti] = 0;
        return tok;
    };
    auto gt_atoi = [](const char* s) -> int {
        int v = 0, sign = 1;
        if (*s == '-') { sign = -1; s++; }
        while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
        return v * sign;
    };
    const char* verb = next_tok();
    if (!verb) { serial_puts("[GT] empty\n"); return; }

    if (strcmp_(verb, "status") == 0) {
        serial_puts("[GT] windows="); serial_putdec(g_wm.window_count);
        serial_puts(" active="); serial_putdec(g_wm.active_window);
        serial_puts(" mouse="); serial_putdec(g_wm.mouse_x);
        serial_puts(","); serial_putdec(g_wm.mouse_y);
        serial_puts(" fe_cache_fs="); serial_putdec(g_wm.fe_cache_fs);
        serial_puts(" fe_cache_valid="); serial_puts(g_wm.fe_cache_valid ? "1" : "0");
        serial_puts(" fe_file_count="); serial_putdec(g_wm.fe_file_count);
        for (int i = 0; i < g_wm.window_count; i++) {
            serial_puts(" win"); serial_putdec(i);
            serial_puts("=a"); serial_putdec((int)g_wm.windows[i].app);
            serial_puts(",x"); serial_putdec(g_wm.windows[i].x);
            serial_puts(",y"); serial_putdec(g_wm.windows[i].y);
            serial_puts(",w"); serial_putdec(g_wm.windows[i].w);
            serial_puts(",h"); serial_putdec(g_wm.windows[i].h);
            serial_puts(",v"); serial_puts(g_wm.windows[i].visible ? "1":"0");
        }
        serial_puts("\n");
        return;
    }
    if (strcmp_(verb, "open") == 0 || strcmp_(verb, "fe_open") == 0) {
        AppType app = APP_FILE_EXPLORER;
        if (strcmp_(verb, "open") == 0) {
            const char* name = next_tok();
            if (!name) { serial_puts("[GT] open: missing name\n"); return; }
            if (strcmp_(name, "filexplorer") == 0 || strcmp_(name, "fe") == 0) app = APP_FILE_EXPLORER;
            else if (strcmp_(name, "controlpanel") == 0 || strcmp_(name, "cp") == 0) app = APP_CONTROL_PANEL;
            else if (strcmp_(name, "terminal") == 0 || strcmp_(name, "term") == 0) app = APP_TERMINAL;
            else if (strcmp_(name, "taskmgr") == 0) app = APP_TASK_MANAGER;
            else if (strcmp_(name, "calc") == 0) app = APP_CALCULATOR;
            else if (strcmp_(name, "browser") == 0) app = APP_BROWSER;
            else if (strcmp_(name, "memopt") == 0) app = APP_MEM_OPTIMIZER;
            else if (strcmp_(name, "about") == 0) app = APP_ABOUT;
            else { serial_puts("[GT] open: unknown app "); serial_puts(name); serial_puts("\n"); return; }
        }
        serial_puts("[GT] open: before launch app="); serial_putdec((int)app); serial_puts("\n");
        g_wm.launch_app(app);
        serial_puts("[GT] open: after launch app="); serial_putdec((int)app); serial_puts("\n");
        return;
    }
    if (strcmp_(verb, "fe_tab") == 0) {
        const char* s = next_tok();
        int idx = s ? gt_atoi(s) : 0;
        if (idx < 0 || idx > 2) { serial_puts("[GT] fe_tab: idx 0..2\n"); return; }
        // The File Explorer may be a native (APP_FILE_EXPLORER) or a managed
        // (APP_MANAGED) window depending on the running shell.  Managed windows
        // can leave .visible unset while still on screen, so we prefer the
        // active window and only fall back to the first non-desktop window.
        int wid = (g_wm.active_window >= 0 && g_wm.active_window < g_wm.window_count)
                  ? g_wm.active_window : -1;
        if (wid < 0 || g_wm.windows[wid].app == APP_START_MENU) {
            for (int i = 0; i < g_wm.window_count; i++)
                if (g_wm.windows[i].app != APP_START_MENU) { wid = i; break; }
        }
        if (wid < 0) { serial_puts("[GT] fe_tab: no window open (count="); serial_putdec(g_wm.window_count); serial_puts(")\n"); return; }
        Win11Window& win = g_wm.windows[wid];
        // FS-tab geometry mirrors draw_file_explorer: x + i*(70+4), y+24, 22px tall
        int tab_w = 70, tab_x = win.x + idx * (tab_w + 4), tab_y = win.y + 24;
        g_wm.mouse_x = tab_x + tab_w / 2;
        g_wm.mouse_y = tab_y + 11;
        g_wm.handle_mouse_down();
        serial_puts("[GT] fe_tab wid="); serial_putdec(wid);
        serial_puts(" idx="); serial_putdec(idx);
        serial_puts(" sel="); serial_putdec(win.selected_item);
        serial_puts("\n");
        return;
    }
    if (strcmp_(verb, "click") == 0 || strcmp_(verb, "rclick") == 0) {
        const char* sx = next_tok(); const char* sy = next_tok();
        if (!sx || !sy) { serial_puts("[GT] click: need x y\n"); return; }
        g_wm.mouse_x = gt_atoi(sx); g_wm.mouse_y = gt_atoi(sy);
        if (strcmp_(verb, "rclick") == 0) g_wm.handle_mouse_down_right();
        else g_wm.handle_mouse_down();
        serial_puts("[GT] "); serial_puts(verb); serial_puts(" at ");
        serial_putdec(g_wm.mouse_x); serial_puts(","); serial_putdec(g_wm.mouse_y);
        serial_puts("\n");
        return;
    }
    // gt move <x> <y> -- drive the soft cursor to an absolute position through
    // the SAME path the PS/2 handler uses (handle_mouse_move by delta), so a
    // serial-only harness can exercise cursor erase/redraw without a real
    // mouse.  Used to verify the ghost-cursor fix (BUG-CURSOR1).
    if (strcmp_(verb, "move") == 0) {
        const char* sx = next_tok(); const char* sy = next_tok();
        if (!sx || !sy) { serial_puts("[GT] move: need x y\n"); return; }
        int tx = gt_atoi(sx), ty = gt_atoi(sy);
        int dx = tx - g_wm.mouse_x, dy = ty - g_wm.mouse_y;
        g_wm.handle_mouse_move(dx, dy);
        serial_puts("[GT] move -> "); serial_putdec(g_wm.mouse_x);
        serial_puts(","); serial_putdec(g_wm.mouse_y);
        serial_puts(" saved_valid="); serial_puts(g_wm.cursor.saved_valid ? "1" : "0");
        serial_puts("\n");
        return;
    }
    serial_puts("[GT] unknown verb "); serial_puts(verb); serial_puts("\n");
}

// Enable/disable demo mode: route remote (agent) output into the real terminal
// window instead of the full-screen remote-control overlay.  Set by the kernel
// when it auto-opens the Terminal for recording (boot flag 0x501F).
extern "C" void gui_set_remote_to_terminal(int v) {
    g_remote_to_terminal = (v != 0);
}

void draw_remote_guard(void) {
    if (!g_remote_active) return;
    // Demo/recording: when output is being streamed into the real terminal
    // window, suppress the full-screen overlay so the genuine desktop shows.
    if (g_remote_to_terminal) return;
    int W = g_wm.gfx.width, H = g_wm.gfx.height;

    // Opaque full-screen backdrop
    g_wm.gfx.fill_rect(0, 0, W, H, 0x0B0E14);

    // Top status bar: "NexOS 安全模式"
    const int BAR_H = 46;
    g_wm.gfx.fill_rect(0, 0, W, BAR_H, 0x123A6B);
    g_wm.gfx.draw_line(0, BAR_H, W, BAR_H, 0x2E6FB5);
    g_wm.gfx.draw_text_utf8(16, 14, "NexOS 安全模式", 0xFFFFFF, 0x123A6B);
    g_wm.gfx.draw_text_utf8(W - 64, 16, "安全中心", 0x9FC7EF, 0x123A6B);

    // Alert strip: "正在被远程控制 + controller identity
    const int ALERT_H = 70;
    int ay = BAR_H;
    g_wm.gfx.fill_rect(0, ay, W, ALERT_H, 0x7A1020);
    g_wm.gfx.draw_text_utf8(16, ay + 14, "正在被远程控制", 0xFFE6E6, 0x7A1020);
    char src[160];
    int sl = 0;
    const char* pre = "控制来源: ";
    for (int k = 0; pre[k] && sl < 150; ) src[sl++] = pre[k++];
    for (int k = 0; g_remote_who[k] && sl < 150; ) src[sl++] = g_remote_who[k++];
    src[sl] = 0;
    g_wm.gfx.draw_text_utf8(16, ay + 42, src, 0xFFB0B0, 0x7A1020);

    // Command panel (upper half): instructions sent by the controller
    int pan_x = 40, pan_y = ay + ALERT_H + 24, pan_w = W - 80;
    int pan_h = H - pan_y - 130;
    if (pan_h < 90) pan_h = 90;
    int cmd_h = pan_h * 4 / 10;
    if (cmd_h < 100) cmd_h = 100;
    g_wm.gfx.fill_rect(pan_x, pan_y, pan_w, cmd_h, 0x141A24);
    g_wm.gfx.draw_line(pan_x, pan_y, pan_x + pan_w, pan_y, 0x2E6FB5);
    g_wm.gfx.draw_text_utf8(pan_x + 12, pan_y + 10, "远程控制者发来的指令:", 0x8FD0FF, 0x141A24);

    int lh = 22;
    int max_lines = cmd_h / lh - 1;
    if (max_lines < 1) max_lines = 1;
    int start = (g_remote_log_n > max_lines) ? g_remote_log_n - max_lines : 0;
    int ly = pan_y + 40;
    int maxc = pan_w / 8 - 6;
    if (maxc < 8) maxc = 8;
    for (int k = start; k < g_remote_log_n && ly < pan_y + cmd_h - lh; k++) {
        char line[320];
        int li = 0;
        line[li++] = '>'; line[li++] = ' ';
        const char* c = g_remote_log[k];
        for (int q = 0; c[q] && li < maxc + 2 && li < 319; ) line[li++] = c[q++];
        line[li] = 0;
        g_wm.gfx.draw_text_utf8(pan_x + 16, ly, line, 0xE6F0FF, 0x141A24);
        ly += lh;
    }

    // Output panel (lower half): what the machine actually did, streamed
    // through the terminal sink while each remote command executed.
    int out_y = pan_y + cmd_h + 14;
    int out_h = pan_y + pan_h - out_y;
    if (out_h < 90) out_h = 90;
    g_wm.gfx.fill_rect(pan_x, out_y, pan_w, out_h, 0x101820);
    g_wm.gfx.draw_line(pan_x, out_y, pan_x + pan_w, out_y, 0x2FBF71);
    g_wm.gfx.draw_text_utf8(pan_x + 12, out_y + 10, "NexOS 执行输出:", 0x9FE8C0, 0x101820);
    int omax = out_h / lh - 1;
    if (omax < 1) omax = 1;
    int ostart = (g_remote_out_n > omax) ? g_remote_out_n - omax : 0;
    int oy = out_y + 40;
    for (int k = ostart; k < g_remote_out_n && oy < out_y + out_h - lh; k++) {
        char line[320];
        int li = 0;
        const char* c = g_remote_out[k];
        for (int q = 0; c[q] && li < maxc && li < 319; ) line[li++] = c[q++];
        line[li] = 0;
        g_wm.gfx.draw_text_utf8(pan_x + 16, oy, line, 0xC9E8D8, 0x101820);
        oy += lh;
    }

    // "缁撴潫鎺у埗" button (centered, bottom)
    g_remote_btn_w = 180; g_remote_btn_h = 46;
    g_remote_btn_x = (W - g_remote_btn_w) / 2;
    g_remote_btn_y = H - 90;
    g_wm.gfx.fill_rect(g_remote_btn_x, g_remote_btn_y, g_remote_btn_w, g_remote_btn_h, 0xC0392B);
    g_wm.gfx.draw_line(g_remote_btn_x, g_remote_btn_y, g_remote_btn_x + g_remote_btn_w, g_remote_btn_y, 0xE74C3C);
    g_wm.gfx.draw_line(g_remote_btn_x, g_remote_btn_y + g_remote_btn_h, g_remote_btn_x + g_remote_btn_w, g_remote_btn_y + g_remote_btn_h, 0x7B241C);
    g_wm.gfx.draw_text_utf8(g_remote_btn_x + (g_remote_btn_w - 64) / 2, g_remote_btn_y + 14, "结束控制", 0xFFFFFF, 0xC0392B);

    dirty_add(0, 0, W, H);   // ensure the overlay is presented
}

// ---- Open a Windows executable inside the GUI (on-demand startup) ----
// Called by the shell's `run <file>` when the file is .exe/.bat/.ps1/.com.
// Initializes the GUI if it is not already active, then shows a window
// for the file.  The kernel otherwise boots to a pure command line.
void gui_open_file(const char* filename, const char* args) {
    (void)args;
    if (!g_wm.gfx.initialized) {
        serial_puts("[GUI] Initializing on demand for: ");
        serial_puts(filename ? filename : "(null)");
        serial_puts("\n");
        if (gui_init() != 0) { serial_puts("[GUI] init failed\n"); return; }
    }
    if (!g_wm.gui_mode) {
        g_wm.enter_gui();
        g_wm.render_all();
    }
    // 鍦?GUI 妗岄潰涓墦寮€鏂囦欢: 鐢?winloader 妫€娴嬬被鍨嬪苟鍒涘缓淇℃伅绐楀彛
    g_wm.open_file_in_gui(filename, args);
}

// ---- Force full redraw ----
void gui_render(void) {
    g_wm.render_all();
}

// =====================================================================
//  Launch a native Win32 (PE32) application in the GUI.
//  Called by the shell command `winapp <file.exe>`.
//    1. Boots the GUI if it is not running yet
//    2. win32_run() must already have been called by the caller (so the
//       console report is available); this only surfaces the windows
//  Returns the number of desktop windows created.
// =====================================================================
int gui_launch_win32(const char* filename) {
    if (!g_wm.gfx.initialized) {
        serial_puts("[GUI] Initializing on demand for Win32 app\n");
        if (gui_init() != 0) { serial_puts("[GUI] init failed\n"); return -1; }
    }
    if (!g_wm.gui_mode) {
        // Same bring-up as gui_enter(): the managed (C#) Win11 shell must
        // own the desktop, otherwise clicks land on the legacy portal
        // icons and double-click detection never runs.
        mforms_boot();
        g_wm.enter_gui();
        g_wm.render_all();
    }
    return g_wm.launch_win32_windows(filename);
}

// =====================================================================
//  Launch the real WinPE-style Chrome browser as a genuine PE32+ binary.
//  Mimics WinPE: a real Windows-64 PE image with a reduced Win32 API
//  surface (only the calls win32.cpp actually implements) that draws a
//  Chrome-style window via the GDI display list.  We route the desktop
//  "Browser" icon (and `gui browser`) through the exact same winapp /
//  win64_run path a user would type at the prompt, so the program is
//  loaded and executed by the PE loader rather than the native engine.
//  Returns the number of desktop windows created (0 if the PE failed to
//  load, e.g. iexplore.exe is missing from SFS).
// =====================================================================
int Win11Desktop::launch_pe_exe(const char* filename) {
    if (!filename || !filename[0]) return -1;
    serial_puts("[GUI] executing PE image via the win32/win64 loader: ");
    serial_puts(filename);
    serial_puts("\n");
    int rc = win32_run(filename, "", 0);
    if (rc != 0) {
        serial_puts("[GUI] win32_run(");
        serial_puts(filename);
        serial_puts(") failed rc=");
        serial_putdec(rc);
        serial_puts("\n");
        return rc;               // negative: caller decides on a fallback
    }
    int made = gui_launch_win32(filename);
    serial_puts("[GUI] ");
    serial_puts(filename);
    serial_puts(" surfaced ");
    serial_putdec(made);
    serial_puts(" desktop window(s)\n");
    return made;
}

// =====================================================================
//  Framebuffer Console (for real hardware without BGA)
//  Renders VGA text buffer (0xB8000) to VBE linear framebuffer.
//  Used when stage2.asm sets VBE mode via INT 10h (no BGA ports).
// =====================================================================

static volatile uint32_t* fb_lfb = nullptr;
static uint16_t fb_width = 0;
static uint16_t fb_height = 0;
static uint16_t fb_pitch = 0;
static uint8_t  fb_bpp = 0;
static uint8_t  fb_pixel_format = 0;  // 0=BGRX32, 1=RGBX32, 2=RGB24, 3=RGB565
static bool     fb_console_active = false;

// ---- Early boot splash hand-off -------------------------------------
// The 32-bit kernel paints an animated boot screen (bootsplash.cpp) straight
// into the LFB from the first addressable moment until the desktop starts.
// While it owns the screen the 80x25 framebuffer console must stay quiet, or
// its text output would scribble over the animation.  The flag and the glyph
// accessor live here because gui.cpp is built into BOTH kernels: the shared
// gui.cpp must not reference a symbol the 64-bit kernel would have to supply
// (the 64-bit kernel simply never turns the splash on).
static bool g_boot_splash_owns = false;
extern "C" void nexos_boot_splash_own(int on) { g_boot_splash_owns = (on != 0); }

// One-line accessor for the CP437 8x16 glyph rows.  `font8x16` has internal
// linkage in C++, so bootsplash.cpp cannot reference the array directly.
extern "C" const unsigned char* nexos_glyph8x16(int ch) {
    return font8x16[(unsigned)ch & 0xFFu];
}

// VGA 16-color palette -> 32-bit RGB
static uint32_t vga_palette[16] = {
    0x000000, 0x0000AA, 0x00AA00, 0x00AAAA,
    0xAA0000, 0xAA00AA, 0xAA5500, 0xAAAAAA,
    0x555555, 0x5555FF, 0x55FF55, 0x55FFFF,
    0xFF5555, 0xFF55FF, 0xFFFF55, 0xFFFFFF
};

extern "C" void fb_console_init(void) {
    volatile VbeInfo* info = (volatile VbeInfo*)0x5000;
    if (info->vbe_ok != 1) {
        fb_console_active = false;
        return;
    }
    // Skip if BltOnly (no linear framebuffer)
    if (info->pixel_format == PXF_BLT_ONLY) {
        fb_console_active = false;
        serial_puts("[FBCON] BltOnly - no linear framebuffer\n");
        return;
    }
#if defined(__x86_64__)
    // Same >4 GiB framebuffer rule as Gfx::init: on real hardware the LFB can
    // be at 0x4000000000, where framebuffer_phys (32-bit) truncates to 0 and
    // the text console would scribble over the interrupt vector table.
    if (info->framebuffer_phys64 > 0xFFFFFFFFULL)
        fb_lfb = (volatile uint32_t*)(uintptr_t)info->framebuffer_phys64;
    else
        fb_lfb = (volatile uint32_t*)(uintptr_t)info->framebuffer_phys;
#else
    fb_lfb = (volatile uint32_t*)info->framebuffer_phys;
#endif
    fb_width = info->width;
    fb_height = info->height;
    fb_pitch = info->pitch;
    fb_bpp = info->bpp;
    fb_pixel_format = info->pixel_format;
    // ---- Address Management Registry: register known regions ----
    addr_set(ADDR_VBE_INFO, 0x5000, 0x5000, 0, ADDR_FLAG_RAM);
    addr_set(ADDR_STAGE_MARK, 0x5101, 0x5101, 1, ADDR_FLAG_RAM);
    addr_set(ADDR_FAULT_MARK, 0x5100, 0x5100, 1, ADDR_FLAG_RAM);
    addr_set(ADDR_VGA_TEXT, 0xB8000, 0xB8000, 80u * 25u * 2u, ADDR_FLAG_RAM);
    addr_set(ADDR_FB_WIN, 0xF0000000u, 0xF0000000u, 0, ADDR_FLAG_FB);
    addr_set(ADDR_FB_PHYS, info->framebuffer_phys64, info->framebuffer_phys64,
             (uint64_t)info->pitch * info->height, ADDR_FLAG_FB | ADDR_FLAG_MMIO);
    // FB_VIRT = the virtual address this console will actually draw to; for the
    // 32-bit high-FB case vmm_map_high_fb() later overrides it to the window.
    addr_set(ADDR_FB_VIRT, (uint64_t)(uintptr_t)fb_lfb, (uint64_t)(uintptr_t)fb_lfb, 0, ADDR_FLAG_FB);
    addr_set(ADDR_HEAP, 0x300000, 0x300000, 0x1000000, ADDR_FLAG_RAM);
    addr_set(ADDR_KERNEL64_LOAD, 0x100000, 0x100000, 0, ADDR_FLAG_RAM);
    fb_console_active = true;
    serial_puts("[FBCON] Framebuffer console initialized\n");
}

extern "C" int fb_console_available(void) {
    return fb_console_active ? 1 : 0;
}

// Offset of the centered terminal in framebuffer pixels.  Used by the
// Terminal mouse code in kernel.cpp so clicks land on the right character.
static int fb_off_x = 0;
static int fb_off_y = 0;

// Set while a full-screen guest owns the display even though gui_mode is on.
// The in-kernel Linux guest is the only such client: it blocks the kernel in
// the VMRUN loop, so nothing composites, and its mirrored console bytes are
// the only thing that should be visible.  Cleared when the guest returns.
static bool fb_console_guest_owns = false;

// ---- Linux terminal "window frame" ------------------------------------
// The guest still owns the whole display (VMRUN freezes the compositor, so a
// real winsrv window cannot stay live), but we dress its console as an
// application WINDOW: an acrylic desktop backdrop, a rounded glass frame,
// a title bar and a soft shadow.  The 80x25 text grid is laid out INSIDE the
// client rect, so typing and output all happen "in the window".  Interaction
// focus (input, close hint) is in the title bar.
struct FbTermWindow { int x, y, w, h, title_h, r; };
static FbTermWindow fb_term_win = { 0, 0, 0, 0, 40, 28 };

// Blend src over dst with 0..255 alpha, integer-only (0x00RRGGBB).
static uint32_t fb_mix(uint32_t dst, uint32_t src, int a) {
    if (a <= 0) return dst;
    if (a >= 255) return src;
    int dr = (int)((dst >> 16) & 0xFF), dg = (int)((dst >> 8) & 0xFF), db = (int)(dst & 0xFF);
    int sr = (int)((src >> 16) & 0xFF), sg = (int)((src >> 8) & 0xFF), sb = (int)(src & 0xFF);
    int r = dr + ((sr - dr) * a) / 255;
    int g = dg + ((sg - dg) * a) / 255;
    int b = db + ((sb - db) * a) / 255;
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

// Rounded rectangle fill on the LFB.  The interior rows go through the fast
// fb_fill_cell path; the two EDGE pixels of every row are blended with the
// already-painted pixels so the arc gets a one-pixel anti-aliased rim.
//
// The old version inset whole rows by an integer amount, which quantises the
// arc to a staircase: at r=18 on a 1049px-wide window that read as a filed
// rectangle, not a rounded corner.  Fixed-point inset (1/16 px) plus edge
// blending costs two extra pixel reads per row and removes the jaggies.
static void fb_fill_cell(int x0, int y0, int w, int h, uint32_t color); // fwd decl
static void fb_put_pixel(int x, int y, uint32_t color);                 // fwd decl
static uint32_t fb_get_pixel(int x, int y);                             // fwd decl
// Horizontal inset (1/16 px) for a corner row at vertical distance dy from
// the corner centre of a circle of radius r.  dy = r is the outer edge,
// dy = 0 the centre line.
static int fb_inset16(int r, int dy){
    if (dy <= 0) return 0;
    if (dy >= r) return r << 4;
    int radicand = (r * r - dy * dy) << 8;   // sqrt()*16
    int lo = 0, hi = r << 4;
    while (lo < hi){
        int mid = (lo + hi + 1) >> 1;
        if (mid * mid <= radicand) lo = mid; else hi = mid - 1;
    }
    return (r << 4) - lo;
}

// Rounded rectangle with a SELECTABLE corner set: bit 1 = top-left,
// 2 = top-right, 4 = bottom-right, 8 = bottom-left.  The title bar needs
// only its top corners rounded -- squaring the bottom ones is what makes it
// meet the client area flush instead of showing a crescent of body colour.
static void fb_round_fill_c(int x, int y, int w, int h, int r,
                            uint32_t color, int corners){
    if (w <= 0 || h <= 0) return;
    if (r > w / 2) r = w / 2;
    /* Top and bottom arcs only collide when BOTH are requested; a
     * top-only fill (the title bar) may use a radius up to the full height,
     * otherwise r gets clamped to h/2 and the bar's arc stops matching the
     * window's own. */
    int max_h = ((corners & 3) && (corners & 12)) ? h / 2 : h;
    if (r > max_h) r = max_h;
    int right = x + w - 1;
    for (int yy = 0; yy < h; yy++){
        int py = y + yy;
        int from_top = r - yy;                  // dy while inside the top arcs
        int from_bot = r - (h - 1 - yy);        // dy while inside the bottom arcs
        int iL = 0, iR = 0;
        if (yy < r){
            if (corners & 1) iL = fb_inset16(r, from_top);
            if (corners & 2) iR = fb_inset16(r, from_top);
        } else if (yy >= h - r){
            if (corners & 8) iL = fb_inset16(r, from_bot);
            if (corners & 4) iR = fb_inset16(r, from_bot);
        }
        int aL = 255 - (iL & 15) * 16;
        int aR = 255 - (iR & 15) * 16;
        if (aL < 0) aL = 0;
        if (aR < 0) aR = 0;
        int x0 = x + (iL >> 4);
        int x1 = right - (iR >> 4);
        if (x1 < x0) continue;
        if (x1 == x0){
            int a = aL < aR ? aL : aR;
            fb_put_pixel(x0, py, fb_mix(fb_get_pixel(x0, py), color, a));
        } else {
            if (x1 - x0 >= 2) fb_fill_cell(x0 + 1, py, x1 - x0 - 1, 1, color);
            fb_put_pixel(x0, py, fb_mix(fb_get_pixel(x0, py), color, aL));
            fb_put_pixel(x1, py, fb_mix(fb_get_pixel(x1, py), color, aR));
        }
    }
}

static void fb_round_fill(int x, int y, int w, int h, int r, uint32_t color){
    fb_round_fill_c(x, y, w, h, r, color, 15);
}


// ---- Cell geometry ---------------------------------------------------
// The console keeps the 80x25 character grid (VGA_MEMORY, the software
// cursor and the mouse selection are all keyed on it), but the PIXEL size of
// a cell is no longer fixed at 8x16.  It grows to fill the screen and every
// glyph is rasterised by the same FreeType/HarfBuzz engine the desktop uses
// (vec_glyph -> font_engine.cpp).  fb_term_px == 0 means "engine not ready
// yet" (early boot, before the fonts are loaded from the SFS), which selects
// the baked 8x16 BIOS font and the original 640x400 letterbox layout.
static int fb_cell_w  = 8;
static int fb_cell_h  = 16;
static int fb_term_px = 0;

// ---- Dirty-cell rendering state --------------------------------------
// The classic fbcon repainted the WHOLE screen (clear LFB + all 80x25 cells)
// on every term.render(), which made the terminal visibly flicker.  We now
// keep a snapshot of the last-drawn VGA text buffer and only repaint cells
// that changed, clearing the LFB once at startup.
static uint16_t fb_last_cells[80 * 25];
static bool     fb_first_render = true;
static int      fb_last_cursor = -1;   // last software-cursor cell, -1 = none

// Write one 32-bit RGB pixel into the LFB honouring the real pixel format.
static void fb_put_pixel(int x, int y, uint32_t color) {
    if (x < 0 || x >= (int)fb_width || y < 0 || y >= (int)fb_height) return;
    volatile uint8_t* pixel = (volatile uint8_t*)fb_lfb + (uint32_t)y * fb_pitch;
    if (fb_bpp == 32) {
        ((volatile uint32_t*)pixel)[x] = color;
    } else if (fb_bpp == 24) {
        pixel[x * 3]     = (uint8_t)(color & 0xFF);
        pixel[x * 3 + 1] = (uint8_t)((color >> 8) & 0xFF);
        pixel[x * 3 + 2] = (uint8_t)((color >> 16) & 0xFF);
    } else if (fb_bpp == 16) {
        uint16_t r5 = (color >> 19) & 0x1F;
        uint16_t g6 = (color >> 10) & 0x3F;
        uint16_t b5 = (color >> 3)  & 0x1F;
        ((volatile uint16_t*)pixel)[x] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
    }
}

// Read one pixel back as 0x00RRGGBB.  Only the rounded-corner edge pixels use
// this (two per row), so the branchy widening below is not on a hot path.
static uint32_t fb_get_pixel(int x, int y) {
    if (x < 0 || x >= (int)fb_width || y < 0 || y >= (int)fb_height) return 0;
    volatile uint8_t* pixel = (volatile uint8_t*)fb_lfb + (uint32_t)y * fb_pitch;
    if (fb_bpp == 32) {
        return ((volatile uint32_t*)pixel)[x] & 0x00FFFFFFu;
    } else if (fb_bpp == 24) {
        // fb_put_pixel writes B,G,R in that order.
        return (uint32_t)pixel[x * 3]
             | ((uint32_t)pixel[x * 3 + 1] << 8)
             | ((uint32_t)pixel[x * 3 + 2] << 16);
    } else if (fb_bpp == 16) {
        uint16_t v = ((volatile uint16_t*)pixel)[x];
        uint32_t r5 = (v >> 11) & 0x1F;
        uint32_t g6 = (v >> 5)  & 0x3F;
        uint32_t b5 = v & 0x1F;
        return (r5 << 19) | (g6 << 10) | (b5 << 3);
    }
    return 0;
}

// Fill one cell rectangle.  The 32bpp path is the one that matters (every VBE
// mode this kernel sets is 32bpp); 16/24bpp fall back to per-pixel stores.
static void fb_fill_cell(int x0, int y0, int w, int h, uint32_t color) {
    int x1 = x0 < 0 ? 0 : x0;
    int x2 = x0 + w;
    if (x2 > (int)fb_width) x2 = (int)fb_width;
    if (x1 >= x2) return;
    for (int y = 0; y < h; y++) {
        int py = y0 + y;
        if (py < 0 || py >= (int)fb_height) continue;
        if (fb_bpp == 32) {
            volatile uint32_t* d = (volatile uint32_t*)
                ((volatile uint8_t*)fb_lfb + (uint32_t)py * fb_pitch);
            for (int x = x1; x < x2; x++) d[x] = color;
        } else {
            for (int x = x1; x < x2; x++) fb_put_pixel(x, py, color);
        }
    }
}

// Draw one cell with a FreeType glyph.  The background is filled first and
// the glyph is blended over it as 8-bit coverage, so antialiased edges keep
// the terminal's own colours instead of the engine's white.
static void fb_draw_cell_vec(int row, int col, uint16_t entry, bool invert) {
    uint8_t ch   = entry & 0xFF;
    uint8_t attr = (entry >> 8) & 0xFF;
    uint8_t fg   = invert ? ((attr >> 4) & 0x0F) : (attr & 0x0F);
    uint8_t bg   = invert ? (attr & 0x0F)       : ((attr >> 4) & 0x0F);
    uint32_t fg_color = vga_palette[fg];
    uint32_t bg_color = vga_palette[bg];
    int x0 = fb_off_x + col * fb_cell_w;
    int y0 = fb_off_y + row * fb_cell_h;
    fb_fill_cell(x0, y0, fb_cell_w, fb_cell_h, bg_color);
    if (ch < 0x21 || ch == 0x7F) return;   // space and control chars: no ink

    int w = 0, h = 0, xo = 0, yo = 0;
    const uint8_t* g = vec_glyph(ch, fb_term_px, &w, &h, &xo, &yo);
    if (!g || w <= 0 || h <= 0) return;

    int adv = vec_advance(ch, fb_term_px);
    if (adv <= 0) adv = (fb_term_px * 3) / 5;
    // Baseline at 13/16 of the cell: the same ratio gfx_draw.inc uses when it
    // draws a line of GUI text, so console and windows share one baseline.
    int base = y0 + (fb_cell_h * 13) / 16;
    int gx = x0 + ((fb_cell_w - adv) >> 1) + xo;
    if (gx + w > x0 + fb_cell_w) gx = x0 + fb_cell_w - w;   // never overhang
    int gy = base + yo;

    int fr = (int)((fg_color >> 16) & 0xFF), fgc = (int)((fg_color >> 8) & 0xFF);
    int fbl = (int)(fg_color & 0xFF);
    int br = (int)((bg_color >> 16) & 0xFF), bgc = (int)((bg_color >> 8) & 0xFF);
    int bbl = (int)(bg_color & 0xFF);

    for (int ry = 0; ry < h; ry++) {
        int py = gy + ry;
        if (py < 0 || py >= (int)fb_height) continue;
        const uint8_t* src = g + ry * w;
        if (fb_bpp == 32) {
            volatile uint32_t* d = (volatile uint32_t*)
                ((volatile uint8_t*)fb_lfb + (uint32_t)py * fb_pitch);
            for (int rx = 0; rx < w; rx++) {
                int px = gx + rx;
                if (px < 0 || px >= (int)fb_width) continue;
                int a = src[rx];
                if (a == 0) continue;
                if (a >= 250) { d[px] = fg_color; continue; }
                int r = (fr * a + br * (255 - a)) / 255;
                int gg = (fgc * a + bgc * (255 - a)) / 255;
                int b = (fbl * a + bbl * (255 - a)) / 255;
                d[px] = (uint32_t)((r << 16) | (gg << 8) | b);
            }
        } else {
            for (int rx = 0; rx < w; rx++) {
                int a = src[rx];
                if (a == 0) continue;
                int r = (fr * a + br * (255 - a)) / 255;
                int gg = (fgc * a + bgc * (255 - a)) / 255;
                int b = (fbl * a + bbl * (255 - a)) / 255;
                fb_put_pixel(gx + rx, py, (uint32_t)((r << 16) | (gg << 8) | b));
            }
        }
    }
}

// Draw one 8x16 text cell (optionally inverted) into the LFB.
static void fb_draw_cell(int row, int col, uint16_t entry, bool invert) {
    if (fb_term_px > 0) { fb_draw_cell_vec(row, col, entry, invert); return; }
    uint8_t ch  = entry & 0xFF;
    uint8_t attr = (entry >> 8) & 0xFF;
    uint8_t fg  = invert ? ((attr >> 4) & 0x0F) : (attr & 0x0F);
    uint8_t bg  = invert ? (attr & 0x0F)       : ((attr >> 4) & 0x0F);
    uint32_t fg_color = vga_palette[fg];
    uint32_t bg_color = vga_palette[bg];
    const uint8_t* glyph = font8x16[ch];
    int base_x = fb_off_x + col * 8;
    int base_y = fb_off_y + row * 16;
    for (int gy = 0; gy < 16; gy++) {
        uint8_t bits = glyph[gy];
        for (int gx = 0; gx < 8; gx++) {
            uint32_t color = (bits & (0x80 >> gx)) ? fg_color : bg_color;
            fb_put_pixel(base_x + gx, base_y + gy, color);
        }
    }
}

// Pick the cell size / font pixel size for the current mode.  Returns 1 when
// the geometry changed, in which case the caller repaints from scratch (the
// old snapshot describes cells that no longer exist).
//
// The 80x25 grid is fixed by VGA_MEMORY, so "a bigger font" means a bigger
// cell: 1280x720 gives 16x28 cells, which is 2x the classic 8x16 cell in both
// directions and fills the screen instead of leaving a 640x400 island.
static int fb_console_layout(void) {
    // Compute the terminal's cell size from its AVAILABLE rect.  In guest
    // "window" mode the rect is the window client area; otherwise the full
    // screen (classic behaviour).
    int avail_w = (int)fb_width, avail_h = (int)fb_height;
    int avail_x = 0, avail_y = 0;
    if (fb_console_guest_owns && fb_width >= 800 && fb_height >= 480){
        int ww = (int)fb_width * 82 / 100;
        int wh = (int)fb_height * 86 / 100;
        int wx = ((int)fb_width - ww) / 2;
        int wy = ((int)fb_height - wh) / 2;
        fb_term_win.x = wx;
        fb_term_win.y = wy;
        fb_term_win.w = ww;
        fb_term_win.h = wh;
        fb_term_win.title_h = 40;
        fb_term_win.r = 28;
        // Client padding must be at least the corner radius: the 80x25 grid is
        // centred inside the client rect, and a pad smaller than r lets the
        // black text area bite into the rounded corners (it did at pad=14 with
        // r=18, and the rectangle's hard corners read as "not rounded").
        int pad = fb_term_win.r;
        avail_x = wx + pad;
        avail_y = wy + fb_term_win.title_h + pad;
        avail_w = ww - pad * 2;
        avail_h = wh - fb_term_win.title_h - pad * 2;
    }
    int cw = 8, ch = 16, px = 0;
    if (vec_ready() && avail_w >= 640 && avail_h >= 400) {
        cw = avail_w / 80;
        ch = avail_h / 25;
        if (cw < 8) cw = 8;
        if (ch < 16) ch = 16;
        px = (ch * 5) / 7;             // em box leaves room for the descender
        if (px < 10) px = 10;
        if (px > 40) px = 40;
    }
    int changed = (cw != fb_cell_w) || (ch != fb_cell_h) || (px != fb_term_px);
    fb_cell_w = cw;
    fb_cell_h = ch;
    fb_term_px = px;
    int tw = cw * 80, th = ch * 25;
    int ox = avail_x + (avail_w - tw) / 2;
    int oy = avail_y + (avail_h - th) / 2;
    fb_off_x = ox > 0 ? ox : 0;
    fb_off_y = oy > 0 ? oy : 0;
    return changed;
}

// Force the next fb_console_render() to repaint the whole terminal.  Needed
// when the GUI exits: the LFB holds the desktop, while the VGA text snapshot
// (fb_last_cells) still matches VGA_MEMORY, so the dirty-cell logic would
// repaint nothing and leave the GUI frame on screen.
extern "C" void fb_console_force_redraw(void) {
    fb_first_render = true;   // next render: clear LFB + repaint every cell
    fb_last_cursor = -1;
}

// Announce/withdraw a full-screen guest (see fb_console_guest_owns).  Both
// directions force a full repaint: entering, the LFB still holds a composited
// desktop frame; leaving, it holds the guest's text screen, and the desktop
// layer must be repainted from scratch -- the damage list only ever knew about
// rectangles the compositor itself changed, and it changed none while the
// guest owned the screen.
extern "C" void fb_console_set_guest_owns(int on) {
    fb_console_guest_owns = (on != 0);
    fb_first_render = true;
    fb_last_cursor = -1;
    if (!on) g_desk_needs_full = true;   // desktop layer must repaint from cold
}

extern "C" void fb_console_render(void) {
    // When the GUI owns the screen (gui_mode), the framebuffer console must
    // never paint: shell term.render() calls after `gui` would otherwise
    // clear the whole LFB to black and draw the text prompt over the fresh
    // desktop, leaving a black screen until the next GUI repaint.
    //
    // Exception: a full-screen guest (the "Linux" desktop app) really does
    // take the whole display while gui_mode stays on -- no compositor frame
    // runs during the VMRUN loop, so the text console IS the visible surface.
    // fb_console_set_guest_owns() marks exactly that window.
    if (g_wm.gui_mode && !fb_console_guest_owns) return;
    // The early boot splash owns the screen until the desktop starts.
    if (g_boot_splash_owns) return;
    if (!fb_console_active || !fb_lfb) return;

    // Terminal is an 80x25 character grid.  The cell is 8x16 pixels only
    // while the vector font engine is unavailable (early boot); afterwards
    // fb_console_layout() grows it to fill the screen.
    const int term_cols = 80;
    const int term_rows = 25;
    if (fb_console_layout()) {
        fb_first_render = true;        // geometry moved: repaint everything
        fb_last_cursor = -1;
    }

    // First render: clear the whole LFB so everything outside the terminal
    // stays black; afterwards only changed cells are repainted (no flicker).
    if (fb_first_render) {
        fb_console_clear();
        fb_first_render = false;
        for (int i = 0; i < term_cols * term_rows; i++) fb_last_cells[i] = 0xFFFF;
    }

    // Dirty-cell repaint: draw only the cells whose VGA text entry changed
    // since the last render.
    for (int row = 0; row < term_rows; row++) {
        for (int col = 0; col < term_cols; col++) {
            int idx = row * term_cols + col;
            uint16_t entry = VGA_MEMORY[idx];
            if (entry != fb_last_cells[idx]) {
                fb_last_cells[idx] = entry;
                fb_draw_cell(row, col, entry, false);
            }
        }
    }

    // Software cursor: term.render() writes the hardware cursor position
    // registers; repaint the previous cursor cell normally and the current
    // one inverted.  The hardware cursor itself stays hidden in fbcon mode
    // so QEMU does not render a blinking text-mode block.
    uint16_t cpos = 0;
    outb(0x3D4, 0x0F); cpos = inb(0x3D5);
    outb(0x3D4, 0x0E); cpos |= (uint16_t)((uint16_t)inb(0x3D5) << 8);
    if (fb_last_cursor >= 0 && fb_last_cursor != (int)cpos &&
        fb_last_cursor < term_cols * term_rows) {
        fb_draw_cell(fb_last_cursor / term_cols, fb_last_cursor % term_cols,
                     VGA_MEMORY[fb_last_cursor], false);
    }
    if (cpos < (uint16_t)(term_cols * term_rows)) {
        fb_draw_cell(cpos / term_cols, cpos % term_cols, VGA_MEMORY[cpos], true);
        fb_last_cursor = (int)cpos;
    } else {
        fb_last_cursor = -1;
    }
}

// Draw a glyph string onto the LFB with alpha, at an arbitrary pixel spot.
// Used for the guest window's title bar; reuses the same vector engine as the
// console cells so the two share one look.
static void fb_text_xy(int x, int y, const char* s, int px, uint32_t color){
    if (!vec_ready() || !s) return;
    int cx = x;
    for (const char* p = s; *p; p++){
        int w = 0, h = 0, xo = 0, yo = 0;
        const uint8_t* g = vec_glyph(*p, px, &w, &h, &xo, &yo);
        int adv = vec_advance(*p, px);
        if (adv <= 0) adv = (px * 3) / 5;
        if (g && w > 0 && h > 0){
            int fr = (int)((color >> 16) & 0xFF);
            int fg = (int)((color >> 8) & 0xFF);
            int fb = (int)(color & 0xFF);
            for (int ry = 0; ry < h; ry++){
                int py = y + yo + ry;
                if (py < 0 || py >= (int)fb_height) continue;
                const uint8_t* src = g + ry * w;
                if (fb_bpp == 32){
                    volatile uint32_t* d = (volatile uint32_t*)
                        ((volatile uint8_t*)fb_lfb + (uint32_t)py * fb_pitch);
                    for (int rx = 0; rx < w; rx++){
                        int px2 = cx + xo + rx;
                        if (px2 < 0 || px2 >= (int)fb_width) continue;
                        int a = src[rx];
                        if (a == 0) continue;
                        if (a >= 250){ d[px2] = color; continue; }
                        uint32_t dst = d[px2];
                        int br = (int)((dst >> 16) & 0xFF);
                        int bg = (int)((dst >> 8) & 0xFF);
                        int bb = (int)(dst & 0xFF);
                        int r = (fr * a + br * (255 - a)) / 255;
                        int gg = (fg * a + bg * (255 - a)) / 255;
                        int b = (fb * a + bb * (255 - a)) / 255;
                        d[px2] = (uint32_t)((r << 16) | (gg << 8) | b);
                    }
                } else {
                    for (int rx = 0; rx < w; rx++){
                        int a = src[rx];
                        if (a > 0) fb_put_pixel(cx + xo + rx, py, color);
                    }
                }
            }
        }
        cx += adv;
    }
}

// Paint the acrylic window frame that hosts the guest console.  Called once
// from fb_console_clear() on the first guest frame; dirty-cell repaints after
// that only touch character cells inside the client rect, so the chrome stays.
static void fb_paint_guest_window_frame(void){
    FbTermWindow& W = fb_term_win;
    if (W.w <= 0 || W.h <= 0) return;
    // Desktop backdrop: vertical gradient (mirrors the ring-3 desktop shell).
    for (int y = 0; y < (int)fb_height; y++){
        int t = y * 255 / (fb_height > 1 ? (int)fb_height - 1 : 1);
        int r = 0x1B - (0x1B - 0x0B) * t / 255;
        int g = 0x2A - (0x2A - 0x12) * t / 255;
        int b = 0x41 - (0x41 - 0x20) * t / 255;
        fb_fill_cell(0, y, (int)fb_width, 1,
                     (uint32_t)((r << 16) | (g << 8) | b));
    }
    // Soft drop shadow: outer rings use a larger radius so the shadow hugs the
    // window's own arc instead of sticking out at the corners.
    for (int s = 10; s >= 2; s -= 2){
        fb_round_fill(W.x + 4, W.y + s, W.w, W.h, W.r + 2, 0x04070Cu);
    }
    // Glass window body (frosted slate blue).
    fb_round_fill(W.x, W.y, W.w, W.h, W.r, 0x182234u);
    // 1px accent rim.
    fb_round_fill(W.x + 1, W.y + 1, W.w - 2, W.h - 2, W.r - 1, 0x21334Au);
    fb_round_fill(W.x + 2, W.y + 2, W.w - 4, W.h - 4, W.r - 2, 0x141C2Cu);
    // Title bar: top corners follow the window arc (r-2, i.e. inset 2px like
    // the body rim); its bottom edge stays square so it meets the client area
    // flush.
    fb_round_fill_c(W.x + 2, W.y + 2, W.w - 4, W.title_h, W.r - 2, 0x243958u, 3);
    // Accent separator, inset so it cannot run into the corner arcs.
    fb_fill_cell(W.x + W.r, W.y + W.title_h - 2, W.w - W.r * 2, 2, 0x3FA0FFu);
    // Traffic-light buttons (r = half of 14 => true circles).
    fb_round_fill(W.x + 22, W.y + 13, 14, 14, 7, 0xE05260u);
    fb_round_fill(W.x + 44, W.y + 13, 14, 14, 7, 0xE8B23Au);
    fb_round_fill(W.x + 66, W.y + 13, 14, 14, 7, 0x5BC98Cu);
    // Title text and a subtle "window app" hint on the right.
    int tpx = 18;
    fb_text_xy(W.x + 94, W.y + 10, "Linux Terminal", tpx, 0xF2F6FAu);
    int hint_x = W.x + W.w - 300;
    if (hint_x > W.x + 220)
        fb_text_xy(hint_x, W.y + 10, "NexOS  VM_GUEST", tpx - 2, 0x8FD0FFu);
}

extern "C" void fb_console_clear(void) {
    // Never wipe the framebuffer while the GUI is active (see render()).
    if (g_wm.gui_mode && !fb_console_guest_owns) return;
    // Nor while the early boot splash owns the screen.
    if (g_boot_splash_owns) return;
    if (!fb_console_active || !fb_lfb) return;
    // Clear entire framebuffer to black.
    //
    // 32-bit stores, not bytes.  The old byte loop issued one volatile store
    // per pixel byte: 768 * 4096 = 3,145,728 stores for a 1024x768x32 mode.
    // On real hardware that is merely slow; under an emulator that routes
    // every store through an address-translation helper it dominated the
    // whole boot.  Measured: 15.0M of the 24.1M boot instructions (62%) sat
    // in this loop, and the [K-VBE] -> [K3] gap was 91% of the boot.
    //
    // Clearing to zero is format-independent (0 means black in RGB565,
    // RGB24 and BGRX32 alike), so widening the store cannot change the
    // image.  Alignment is handled explicitly -- head bytes, aligned body,
    // tail bytes -- so a framebuffer that is not 4-byte aligned still
    // cannot fault.
    int total_bytes = fb_height * fb_pitch;
    volatile uint8_t* p = (volatile uint8_t*)fb_lfb;
    int i = 0;
    while (i < total_bytes && (((uint32_t)(p + i)) & 3u) != 0u) p[i++] = 0;
    int q = (total_bytes - i) >> 2;
    if (q > 0) {
        volatile uint32_t* w = (volatile uint32_t*)(p + i);
        for (int k = 0; k < q; k++) w[k] = 0;
        i += q << 2;
    }
    while (i < total_bytes) p[i++] = 0;
    // Guest terminal window chrome: paint the acrylic frame over the cleared
    // LFB so the 80x25 grid (drawn afterwards inside the client rect) reads
    // as a window application rather than a bare full-screen console.
    if (fb_console_guest_owns) fb_paint_guest_window_frame();
}

extern "C" int gui_bga_available(void) {
    return g_bga_available ? 1 : 0;
}

extern "C" int gui_vbe_mode_set_by_bios(void) {
    return g_vbe_mode_set_by_bios ? 1 : 0;
}

} // extern "C"

