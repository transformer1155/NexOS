// =====================================================================
//  pkgexec.h -- package execution layer (P1a of the all-packages plan)
// ---------------------------------------------------------------------
//  Owns:
//    * the SFS-side package registry (sfs_files/packages.man, generated
//      by tools/pkg/gen_packages_man.py from packages/*/manifest.json)
//    * the package capability table (NEX_CAP_* bits, include/nexos/abi_v1.h)
//    * the 0x0100 package syscall segment handlers (pkg_syscall), wired
//      into sys64_dispatch by the Stage 22 owner (channel M-019/M-020)
//    * the synchronous package lifecycle (pkgexec_run) until a
//      scheduler exists
//
//  NOT owned here: the int 0x80 gate, Sys64Regs, the core syscall
//  numbers, the per-process address spaces (user64.cpp / entry64.asm,
//  Stage 22).  pkgexec consumes them and never re-implements them.
// =====================================================================
#ifndef NEXOS_PKGEXEC_H
#define NEXOS_PKGEXEC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PKGEXEC_MAX_PACKAGES 16
#define PKGEXEC_ID_MAX       64
#define PKGEXEC_NAME_MAX     64
#define PKGEXEC_ENTRY_MAX    32

typedef struct PkgExecInfo {
    char     id[PKGEXEC_ID_MAX];      // bundle id, e.g. nexos.app.hello
    char     name[PKGEXEC_NAME_MAX];  // display name
    char     entry[PKGEXEC_ENTRY_MAX];// flat SFS file name of the entry blob
    uint32_t caps;                    // NEX_CAP_* mask
    uint32_t runtime;                 // NEX_RUNTIME_*
    uint32_t boot;                    // 1 = part of the boot set
} PkgExecInfo;

/* Parse sfs_files/packages.man.  Safe to call once at boot; later calls
 * are no-ops.  Never throws - a missing or malformed registry leaves
 * the table empty and the system fully functional. */
void pkgexec_init(void);

/* Registry queries (kernel-side, e.g. for shell commands). */
int  pkgexec_count(void);
int  pkgexec_list(PkgExecInfo* out, int max);
int  pkgexec_find(const char* id, PkgExecInfo* out);   // 0 = ok

/* Synchronous run: load the entry blob through the Stage 22 probe path
 * and execute it in ring 3.  Returns the payload exit code when the
 * user64 export provides one, -1 otherwise (interim). */
long pkgexec_run(const char* id);

/* The 0x0100 package syscall segment.  Called from sys64_dispatch for
 * NEX_SYS base range requests; runs while the CALLING package's CR3 is
 * current (synchronous model), so user-window pointers may be
 * dereferenced after a range check - exactly like the core SYS_WRITE
 * handler does.  Returns the value for rax (negative = -NEX_E*). */
int64_t pkg_syscall(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2);

/* ---------------------------------------------------------------------
 *  winsrv -- package window service (P1b).  Windows are CONTENT-ONLY:
 *  decorations (title bar, buttons) belong to the shell package (P2).
 *  Surfaces are kernel-side 0x00RRGGBB buffers; the composite primitive
 *  is called by the legacy desktop's render_all() until the shell
 *  package replaces it, and the input hooks are fed from the same
 *  handlers.  A window SURVIVES its package exiting (no scheduler yet:
 *  a new run of the same package starts a fresh window set).
 * ------------------------------------------------------------------- */
/* Multi-instance desktop (M-061): every package may run several times, so
 * the window table has to hold more than the 8 it did when one package
 * could only ever own one window.  12 = 8 windows + the pinned/taskbar
 * headroom the shell itself opens (dialogs, About). */
#define WINSRV_MAX_WINDOWS 12
#define WINSRV_TITLE_MAX   64
#define WINSRV_EVQ         16

typedef struct WinsrvRect { int x, y, w, h; } WinsrvRect;

/* Composite every dirty package window into the legacy backbuffer.
 * Returns the number of windows painted and fills *out with the union
 * rect the caller must present.  Safe to call every frame; a frame with
 * no package windows costs one table walk. */
int  winsrv_composite(uint32_t* backbuffer, int fbw, int fbh,
                      WinsrvRect* out);

/* Input hooks (called from the desktop's input handlers).  hit() returns
 * the topmost package window id under the point or -1.  key() enqueues
 * to the focused window and returns 1 if a package window consumed it.
 * motion() (P2d) drives the kernel-owned title-bar drag and delivers
 * NEX_EV_MOUSE_MOVE; returns 1 when the drag consumed the motion and the
 * caller must composite. */
int  winsrv_hit(int x, int y);
void winsrv_mouse(int x, int y, int down);
/* P2f: right-button down (right=1) is queued as NEX_EV_MOUSE_DOWN with
 * c=NEX_MOUSE_RIGHT and never starts a title-bar drag. */
void winsrv_mouse_button(int x, int y, int down, int right);
int  winsrv_motion(int x, int y, int left);
int  winsrv_key(char ch);
int  winsrv_focused(void);
int  winsrv_drag_active(void);
int  winsrv_desktop_get(void);                     // P2e: active desktop
int  winsrv_desktop_set(int d);                    // P2e: switch desktop
int  winsrv_set_window_desktop(int handle, int d); // P2e: move window
int  winsrv_minimize(int handle);                  // P2g: taskbar min key
int  winsrv_restore(int handle);                   // P2g: unhide + raise
int  winsrv_close_handle(int handle);              // P2g: taskbar CLOSE item

/* Close every window a package owns; returns how many went away.
 * `pkgs close <id>` is the shell side of this -- with no scheduler it is
 * the only way to reclaim a window without re-running the package. */
int  winsrv_close_owned(const char* id);
int  winsrv_window_count(void);
int  winsrv_owner_window_count(const char* id);   // P2d: scheduler reap

/* ---- P2d: resident-process scheduler ------------------------------- */
/* pkg_sched_launch starts a package as a resident ring-3 process (one
 * user64_exec round trip per frame, SYS_EXIT == yield).  Returns the
 * 1-based pid or a negative NEX_E*.  pkg_shell_tick() runs one
 * round-robin pass per frame; PROC_EXIT (or a real exit / fault / last
 * window closed) reaps the process. */
long pkg_sched_launch(const char* id);
/* M-061: same, but `allow_multi` lets a package run a SECOND and further
 * concurrent instance (separate address space, kernel stack and windows).
 * The desktop shell sets it so every icon tap opens a new window. */
long pkg_sched_launch_ex(const char* id, int allow_multi);
int  pkg_sched_count(void);
unsigned pkg_sched_ticks(void);
int  pkg_sched_ps(void* out, int max);   /* 72 bytes per row: id+ticks+slot */

/* ---- scheduler diagnostics (shared with sched_mlfq/sched_priority) --- */
#define PKG_SCHED_MAX 3
/* 1 when g_sched[idx] owns a live resident process, 0 otherwise. */
int  pkgexec_sched_used(int idx);

/* Stage 5: the "current package" is per logical CPU (0..7).  These two
 * helpers are diagnostics -- real syscalls set the CPU-local row from the
 * CPU that executes user64_exec; pkgcur only makes the isolation visible
 * on the headless serial console. */
const char* pkgexec_current_id(int cpu);
int         pkgexec_set_current(int cpu, const char* id); /* "-" clears */

/* ---- P3a: preemptive scheduler support ----------------------------- */
/* Called from kernel64.cpp when IRQ0 (vector 32) fires and the scheduler
 * has selected the next process.  frame_ptr points to the saved r15 of the
 * target process's PreemptCtx on its kernel stack. */
void k64_set_preempt_target(uint64_t frame_ptr);

/* Preemptive context: the full register state saved by the IRQ entry stub
 * (entry64.asm k64_irq_common).  15 GPRs (r15..r8, rdi, rsi, rbp, rbx, rdx,
 * rcx, rax) + vector + error_code + iret frame (rip, cs, rflags, rsp, ss). */
typedef struct PreemptCtx {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rdi, rsi, rbp, rbx, rdx, rcx, rax;
    uint64_t vector, error_code;
    uint64_t rip, cs, rflags, rsp, ss;
} PreemptCtx;

#ifdef __cplusplus
}
#endif

#endif /* NEXOS_PKGEXEC_H */
