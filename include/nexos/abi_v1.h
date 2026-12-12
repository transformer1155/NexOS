// =====================================================================
//  include/nexos/abi_v1.h -- NexOS package ABI v1 (aligned with Stage 22)
// ---------------------------------------------------------------------
//  Single point of truth for the ring-3 syscall surface that packages
//  use.  See docs/PACKAGE_REFACTOR_PLAN.md sections 2.5 / 8.
//
//  RELATION TO THE EXISTING GATE (Stage 22, .attic64/user64.cpp):
//    The int 0x80 gate, Sys64Regs layout and the CORE syscall numbers
//    below are OWNED BY STAGE 22 (sys64_dispatch).  This file does not
//    renumber them - it documents them and allocates the PACKAGE
//    extension range ABOVE everything the kernel dispatcher uses today,
//    so the two sides can never collide.  Any change to the core numbers
//    happens in user64.cpp first, then here.
//
//  Conventions (as implemented by sys64_entry/sys64_dispatch today):
//    * Gate:      int 0x80 -> sys64_entry (entry64.asm), DPL3 gate.
//    * Registers: rax = syscall number
//                 rdi, rsi, rdx = args 0..2   (the only ones the
//                 dispatcher reads today; r10/r8/r9 are already pushed
//                 into Sys64Regs and are RESERVED for 6-arg growth)
//    * Return:    rax >= 0 success, rax < 0 -errno (e.g. -EFAULT = -14).
//    * Pointers:  must point into the 2 MiB user window
//                 0x8000000000..0x8000200000 AND be backed by a
//                 present+PG_USER page (user_range_mapped walks the
//                 user PML4 subtree).  A range check alone is NOT
//                 enough - see badptr64_unmapped.
//    * Structs:   fixed layout, little-endian x86-64, no pointers
//                 INSIDE structs (buffers travel as (ptr, len) pairs
//                 in registers, never embedded).
// =====================================================================
#ifndef NEXOS_ABI_V1_H
#define NEXOS_ABI_V1_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NEX_ABI_VERSION 1

/* ---------------------------------------------------------------------
 *  Core syscalls -- CANONICAL NUMBERS LIVE IN .attic64/user64.cpp.
 *  Repeated here for user-side headers only; treat user64.cpp as the
 *  source of truth and keep this block in sync during review.
 * ------------------------------------------------------------------- */
#define NEX_SYS_EXIT    1    /* a0 = code (payload probe64 uses 7)      */
#define NEX_SYS_WRITE   4    /* a0 = fd (1|2), a1 = buf, a2 = len<=4096 */
#define NEX_SYS_GETPID  20   /* -> pid (marker 4242 in the current impl)*/

/* 0x21..0x00FF is RESERVED for Stage 22 core growth (read/time/kill/
 * exec-style calls).  Packages must not use it. */

/* ---------------------------------------------------------------------
 *  Package extension range -- base 0x0100, agreed in channel M-017
 *  ("0x0100 起的段留给包体系").  ADOPTED: sys64_dispatch forwards the
 *  whole 0x0100..0x01FF range to pkg_syscall() (user64.cpp), so these
 *  numbers are live and both sides may hardcode them.  Adding a number
 *  here still requires the handler in src/pkg/pkgexec.cpp in the same
 *  commit, or the call returns -ENOSYS.
 *
 *  Semantics note (M-018): NEX_SYS_PROCESS_SPAWN returns a SPACE
 *  HANDLE (index into the kernel's space table), never a CR3 - the
 *  CR3 is a kernel implementation detail and must not cross the ABI.
 * ------------------------------------------------------------------- */
#define NEX_SYS_PROCESS_SPAWN   0x0100  /* a0=bundle_id, a1=flags -> space handle */
#define NEX_SYS_PROCESS_EXIT    0x0101  /* a0=code; unwinds like SYS_EXIT, caller destroys the space */
#define NEX_SYS_PROCESS_ID      0x0102  /* -> space handle of self                */

#define NEX_SYS_SHM_ALLOC       0x0110  /* a0=size, a1=flags -> handle  */
#define NEX_SYS_SHM_MAP         0x0111  /* a0=handle, a1=vaddr, a2=flags*/
#define NEX_SYS_SHM_FREE        0x0112  /* a0=handle                    */

#define NEX_SYS_WIN_CREATE      0x0120  /* a0=title(user), a1=(h<<16)|w  */
#define NEX_SYS_WIN_DESTROY     0x0121  /* a0=win handle (1-based)       */
#define NEX_SYS_WIN_SET_TITLE   0x0122  /* a0=title(user), a1=win (0=focused) */
#define NEX_SYS_SURFACE_BLIT    0x0123  /* a0=win, a1=packed xywh, a2=src*/
#define NEX_SYS_SURFACE_ATTACH  0x0124  /* a0=win, a1=buf(user), a2=(h<<16)|w */
#define NEX_SYS_SURFACE_COMMIT  0x0125  /* a0=win, a1=packed xywh (same-rect flush) */
#define NEX_SYS_WIN_FOCUS       0x0126  /* a0=win (own windows only)     */
#define NEX_SYS_WIN_MOVE        0x0127  /* a0=win, a1=(y<<16)|x          */
#define NEX_SYS_SURFACE_ROOT    0x0128  /* SHELL: a0=user buf, a1=(h<<16)|w.
                                           Full-screen root surface: the
                                           kernel copies the WHOLE buffer
                                           into its private copy on every
                                           call and composites it as the
                                           desktop background (no frame,
                                           no title, z-bottom, receives
                                           input that falls through every
                                           window).                       */

#define NEX_SYS_EV_POLL         0x0130  /* a0=ev,a1=max (non-blocking)   */

#define NEX_SYS_FS_OPEN         0x0140  /* a0=path, a1=flags            */
#define NEX_SYS_FS_READ         0x0141  /* a0=fd, a1=buf, a2=len        */
#define NEX_SYS_FS_WRITE        0x0142  /* a0=fd, a1=buf, a2=len        */
#define NEX_SYS_FS_CLOSE        0x0143  /* a0=fd                        */
#define NEX_SYS_FS_STAT         0x0144  /* a0=path, a1=stat_out         */
#define NEX_SYS_FS_LIST         0x0145  /* a0=path, a1=buf, a2=len      */
#define NEX_SYS_FS_MKDIR        0x0146  /* a0=path                      */
#define NEX_SYS_FS_REMOVE       0x0147  /* a0=path                      */

#define NEX_SYS_NET_SOCKET      0x0150  /* a0=domain, a1=type           */
#define NEX_SYS_NET_CONNECT     0x0151  /* a0=fd, a1=addr, a2=len       */
#define NEX_SYS_NET_SEND        0x0152  /* a0=fd, a1=buf, a2=len        */
#define NEX_SYS_NET_RECV        0x0153  /* a0=fd, a1=buf, a2=len        */
#define NEX_SYS_NET_CLOSE       0x0154  /* a0=fd                        */

#define NEX_SYS_AUDIO_PLAY      0x0160  /* a0=buf, a1=frames, a2=fmt    */

#define NEX_SYS_PKG_LIST        0x0170  /* a0=out, a1=max -> count      */
#define NEX_SYS_PKG_LAUNCH      0x0171  /* a0=bundle_id -> space handle */
#define NEX_SYS_PKG_INSTALL     0x0172  /* a0=path, a1=fs_type          */

#define NEX_SYS_STAT            0x0180  /* a0=NexSysStat* (out)         */
#define NEX_SYS_PKG_RUN         0x0181  /* SHELL: a0=user ptr to package
                                           id string (NUL-terminated).
                                           Runs the package TO COMPLETION
                                           synchronously; the caller's
                                           address space and context are
                                           preserved across the nested
                                           run. Returns the package rc.  */
#define NEX_SYS_PROC_EXIT       0x0182  /* P2d scheduler: cooperative exit
                                           of the CALLING resident process
                                           (a0 = exit code).  Unwinds the
                                           ring-3 trip; the scheduler reaps
                                           the slot (address space + windows).
                                           Safe from a foreground run too --
                                           it is that run's own exit.      */
#define NEX_SYS_PROC_MODE       0x0183  /* P2d: -> 1 when the caller is a
                                           RESIDENT scheduler process (its
                                           SYS_EXIT is a yield), 0 for a
                                           foreground run (SYS_EXIT really
                                           exits).  a0 = optional out u32*
                                           for the scheduler tick count.   */
#define NEX_SYS_PKG_REMOVE      0x0173  /* a0=bundle_id                 */
#define NEX_SYS_PKG_EVENTS      0x0174  /* a0=out, a1=max -> count      */
#define NEX_SYS_LXGUEST         0x0184  /* Boot the Linux guest (the
                                           "linux" desktop app).  DEFERRED
                                           like PKG_RUN: the request is
                                           recorded here and pkg_shell_tick
                                           starts the guest after the shell
                                           tick has unwound.  The guest
                                           blocks the machine and takes over
                                           the screen, so it must never
                                           begin inside a ring-3 syscall
                                           frame.  One shot per session;
                                           a second call is refused, not
                                           queued.                          */

/* 0x0180..0x0FFF reserved for future package ABI growth. */

/* ---------------------------------------------------------------------
 *  Error codes (negative on rax).  Values follow the kernel's current
 *  errno space; EFAULT=14 is already exercised by badptr64_unmapped.
 * ------------------------------------------------------------------- */
#define NEX_EPERM       1    /* capability missing                    */
#define NEX_ENOENT      2    /* object / path does not exist          */
#define NEX_EBADF       9    /* bad handle (stale after hot-unplug)   */
#define NEX_EAGAIN      11   /* would block; retry                    */
#define NEX_ENOMEM      12   /* quota or address space exhausted      */
#define NEX_EACCES      13   /* permission denied by policy           */
#define NEX_EFAULT      14   /* bad user pointer (unmapped window)    */
#define NEX_EEXIST      17   /* already installed / registered        */
#define NEX_EINVAL      22   /* bad argument                          */
#define NEX_ERANGE      34   /* value out of range for this ABI       */
#define NEX_ENOSYS      38   /* syscall not implemented in this build */
#define NEX_ESTALE      116  /* handle from a previous generation     */

/* ---------------------------------------------------------------------
 *  Capability bits.  Mirrors plugin_core PC_CAP_* semantics; the
 *  manifest lists capability NAMES, the loader maps them to these bits
 *  at install time.  A process without the bit gets -NEX_EPERM.
 * ------------------------------------------------------------------- */
#define NEX_CAP_GUI_WINDOW   0x00000001u
#define NEX_CAP_FS_READ      0x00000002u
#define NEX_CAP_FS_WRITE     0x00000004u
#define NEX_CAP_FS_LIST      0x00000008u
#define NEX_CAP_FS_MKDIR     0x00000010u
#define NEX_CAP_FS_REMOVE    0x00000020u
#define NEX_CAP_NET_HTTP     0x00000040u
#define NEX_CAP_NET_TCP      0x00000080u
#define NEX_CAP_NET_UDP      0x00000100u
#define NEX_CAP_AUDIO_PLAY   0x00000200u
#define NEX_CAP_IPC_SHM      0x00000400u  /* pair with another process   */
#define NEX_CAP_PKG_LIST     0x00000800u
#define NEX_CAP_PKG_LAUNCH   0x00001000u
#define NEX_CAP_PKG_INSTALL  0x00002000u
#define NEX_CAP_PKG_REMOVE   0x00004000u
#define NEX_CAP_EV_INPUT     0x00008000u  /* keyboard / pointer events   */
#define NEX_CAP_VM_GUEST     0x00020000u  /* may take the whole machine
                                             and boot the Linux guest
                                             (NEX_SYS_LXGUEST).  Blocking
                                             and one-shot: only launchers
                                             that the user starts by hand
                                             should carry it.             */
#define NEX_CAP_SHELL        0x00010000u  /* desktop shell: full-screen
                                           root surface + ring-3 launch */

/* ---------------------------------------------------------------------
 *  Fixed-layout structs.  Sizes are part of the ABI; do not reorder.
 * ------------------------------------------------------------------- */
typedef struct NexRect {
    int32_t x, y, w, h;
} NexRect;

/* Window identity: opaque, never dereferenced by packages. */
typedef int64_t NexWin;

typedef struct NexEv {
    uint32_t type;      /* NEX_EV_*                                       */
    int32_t  win;       /* window the event belongs to (0 = none)         */
    int32_t  a, b, c;   /* key code / mouse x,y / buttons, per type       */
    uint32_t seq;       /* monotonic, gaps mean the queue overflowed      */
    uint32_t pad;
    uint64_t ts_ms;
} NexEv;                /* 32 bytes */

#define NEX_EV_QUIT        1
#define NEX_EV_KEY_DOWN    2
#define NEX_EV_KEY_UP      3
#define NEX_EV_MOUSE_MOVE  4
#define NEX_EV_MOUSE_DOWN  5
#define NEX_EV_MOUSE_UP    6
#define NEX_EV_WIN_CLOSE   7
#define NEX_EV_WIN_FOCUS   8
#define NEX_EV_PKG_CHANGED 9

/* Surface pixel formats. */
#define NEX_SFMT_XRGB8888  1   /* 32bpp, matches the kernel framebuffer  */

typedef struct NexPkgInfo {
    char     id[64];        /* bundle id, NUL-terminated                  */
    char     name[64];      /* display name                               */
    char     version[32];   /* MAJOR.MINOR.PATCH                          */
    uint32_t caps;          /* NEX_CAP_* mask                             */
    uint32_t runtime;       /* NEX_RUNTIME_*                              */
    uint32_t flags;         /* NEX_PKG_F_*                                */
    uint32_t pad;
} NexPkgInfo;               /* 176 bytes */

/* NEX_SYS_STAT (0x0180) output: only what the package layer genuinely
 * measures.  Every field is a live counter, not a placeholder -- a future
 * uptime/free-memory field gets added when a timer / PMM walk exists. */
typedef struct NexSysStat {
    uint32_t windows_live;  /* windows composited right now              */
    uint32_t focus_handle;  /* focused window's handle, 0 = none         */
    uint32_t packages;      /* registered packages                       */
    uint32_t buf_spans;     /* live bigbuf allocations                   */
    uint32_t buf_pages;     /* pages held by those allocations           */
    uint32_t screen_w;      /* framebuffer width (0 = GUI not up)        */
    uint32_t screen_h;      /* framebuffer height                        */
    uint32_t procs;         /* P2d: resident scheduler processes         */
    uint32_t sched_ticks;   /* P2d: round-robin passes completed         */
} NexSysStat;               /* 40 bytes */

#define NEX_RUNTIME_MANAGED 1  /* .mex on MiniCLR                         */
#define NEX_RUNTIME_NATIVE  2  /* ELF64 REL driver/plugin                 */
#define NEX_RUNTIME_SERVICE 3  /* resident, no window                     */

#define NEX_PKG_F_RUNNING   0x00000001u
#define NEX_PKG_F_SYSTEM    0x00000002u  /* part of the boot set        */

/* Spawn flags. */
#define NEX_SPAWF_NONE      0u
#define NEX_SPAWF_WAIT      1u   /* block until child exits (services)   */

/* ---------------------------------------------------------------------
 *  User-side stubs.  Only compiled when a ring-3 payload defines
 *  NEX_ABI_USER; the kernel must NEVER include this header (it owns
 *  the gate).  Inline asm is gcc/clang syntax, x86-64 only.
 *  NOTE: args 3..5 travel in r10/r8/r9 today but the dispatcher ignores
 *  them; they exist so 6-arg growth does not break the call sites.
 * ------------------------------------------------------------------- */
#if defined(NEX_ABI_USER) && defined(__x86_64__)
static inline int64_t nex_syscall6(int64_t n, int64_t a0, int64_t a1,
                                   int64_t a2, int64_t a3, int64_t a4,
                                   int64_t a5) {
    int64_t ret;
    __asm__ volatile ("int $0x80"
                      : "=a"(ret)
                      : "a"(n), "D"(a0), "S"(a1), "d"(a2),
                        "r10"(a3), "r8"(a4), "r9"(a5)
                      : "rcx", "r11", "memory");
    return ret;
}
#define nex_syscall0(n)                       nex_syscall6((n),0,0,0,0,0,0)
#define nex_syscall1(n,a)                     nex_syscall6((n),(int64_t)(a),0,0,0,0,0)
#define nex_syscall2(n,a,b)                   nex_syscall6((n),(int64_t)(a),(int64_t)(b),0,0,0,0)
#define nex_syscall3(n,a,b,c)                 nex_syscall6((n),(int64_t)(a),(int64_t)(b),(int64_t)(c),0,0,0)
#endif /* NEX_ABI_USER */

#ifdef __cplusplus
}
#endif

#endif /* NEXOS_ABI_V1_H */
