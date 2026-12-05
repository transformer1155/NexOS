// =====================================================================
//  include/nexos/abi_v1.h -- NexOS package ABI v1 (DRAFT, awaiting review)
// ---------------------------------------------------------------------
//  Single point of truth for the ring-3 syscall surface that packages
//  use.  See docs/PACKAGE_REFACTOR_PLAN.md sections 2.5 / 8.
//
//  STATUS (2026-12-05): PROPOSAL.  Per M-014, NEITHER side may hardcode
//  these numbers until the Stage 22 ring3 owner (orchestrator) has
//  reviewed them: the kernel already has a sys64_dispatch table with
//  its own numbering (see .attic64/user64.cpp), and this file must be
//  reconciled with it, not silently diverge.
//
//  Conventions proposed (to be confirmed):
//    * Gate:        int 0x80 -> sys64_entry (existing Stage 22 gate).
//    * Registers:   rax = syscall number
//                   rdi, rsi, rdx, r10, r8, r9 = args 0..5
//                   (SysV order; r10 instead of rcx because the gate
//                   itself needs rcx for the return address)
//    * Return:      rax >= 0 success, rax < 0 -NEX_E* error code.
//    * Pointers:    user pointers are validated page-by-page by the
//                   kernel (user_range_mapped: present + PG_USER).
//    * Structs:     fixed layout, little-endian x86-64, no pointers
//                   INSIDE structs (buffers travel by (ptr, len) pair
//                   in registers, never embedded).
// =====================================================================
#ifndef NEXOS_ABI_V1_H
#define NEXOS_ABI_V1_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NEX_ABI_VERSION 1

/* ---------------------------------------------------------------------
 *  Error codes (negative on rax).  Values must not collide with the
 *  kernel's existing errno space; to be confirmed in the ABI review.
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
#define NEX_ENOSYS      38   /* syscall not implemented in this build */
#define NEX_ERANGE      34   /* value out of range for this ABI       */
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

/* ---------------------------------------------------------------------
 *  Syscall number allocation.  PROPOSED ranges; the kernel's existing
 *  sys64_dispatch numbers must be migrated INTO this layout during the
 *  ABI review, not merged around it.
 *
 *    0x0000-0x00FF  process + shared memory
 *    0x0100-0x01FF  window / surface / events
 *    0x0200-0x02FF  file system (capability gated)
 *    0x0300-0x03FF  network (capability gated)
 *    0x0400-0x04FF  audio
 *    0x0500-0x05FF  package manager
 * ------------------------------------------------------------------- */
/* -- process + memory ------------------------------------------------ */
#define NEX_SYS_PROCESS_SPAWN   0x0000  /* a0=bundle_id, a1=flags -> pid  */
#define NEX_SYS_PROCESS_EXIT    0x0001  /* a0=code, noreturn              */
#define NEX_SYS_PROCESS_ID      0x0002  /* -> pid                         */
#define NEX_SYS_SHM_ALLOC       0x0010  /* a0=size, a1=flags -> handle    */
#define NEX_SYS_SHM_MAP         0x0011  /* a0=handle, a1=vaddr, a2=flags  */
#define NEX_SYS_SHM_FREE        0x0012  /* a0=handle                      */

/* -- window / surface / events --------------------------------------- */
#define NEX_SYS_WIN_CREATE      0x0100  /* a0=flags,a1=title,a2=w,a3=h    */
#define NEX_SYS_WIN_DESTROY     0x0101  /* a0=win                         */
#define NEX_SYS_WIN_SET_TITLE   0x0102  /* a0=win, a1=title               */
#define NEX_SYS_SURFACE_ATTACH  0x0110  /* a0=win,a1=shm,a2=stride,a3=fmt */
#define NEX_SYS_SURFACE_COMMIT  0x0111  /* a0=win,a1=rects,a2=n           */
#define NEX_SYS_EV_POLL         0x0120  /* a0=ev,a1=max,a2=timeout_ms     */

/* -- file system ------------------------------------------------------ */
#define NEX_SYS_FS_OPEN         0x0200  /* a0=path, a1=flags              */
#define NEX_SYS_FS_READ         0x0201  /* a0=fd, a1=buf, a2=len          */
#define NEX_SYS_FS_WRITE        0x0202  /* a0=fd, a1=buf, a2=len          */
#define NEX_SYS_FS_CLOSE        0x0203  /* a0=fd                          */
#define NEX_SYS_FS_STAT         0x0204  /* a0=path, a1=stat_out           */
#define NEX_SYS_FS_LIST         0x0205  /* a0=path, a1=buf, a2=len        */
#define NEX_SYS_FS_MKDIR        0x0206  /* a0=path                        */
#define NEX_SYS_FS_REMOVE       0x0207  /* a0=path                        */

/* -- network ----------------------------------------------------------- */
#define NEX_SYS_NET_SOCKET      0x0300  /* a0=domain, a1=type             */
#define NEX_SYS_NET_CONNECT     0x0301  /* a0=fd, a1=addr, a2=len         */
#define NEX_SYS_NET_SEND        0x0302  /* a0=fd, a1=buf, a2=len          */
#define NEX_SYS_NET_RECV        0x0303  /* a0=fd, a1=buf, a2=len          */
#define NEX_SYS_NET_CLOSE       0x0304  /* a0=fd                          */

/* -- audio -------------------------------------------------------------- */
#define NEX_SYS_AUDIO_PLAY      0x0400  /* a0=buf, a1=frames, a2=fmt      */

/* -- package manager ----------------------------------------------------- */
#define NEX_SYS_PKG_LIST        0x0500  /* a0=out, a1=max -> count        */
#define NEX_SYS_PKG_LAUNCH      0x0501  /* a0=bundle_id -> pid            */
#define NEX_SYS_PKG_INSTALL     0x0502  /* a0=path, a1=fs_type            */
#define NEX_SYS_PKG_REMOVE      0x0503  /* a0=bundle_id                   */
#define NEX_SYS_PKG_EVENTS      0x0504  /* a0=out, a1=max -> count        */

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
 *  NEX_ABI_USER; the kernel must NEVER include these (it owns the gate).
 *  Inline asm is gcc/clang syntax, x86-64 only, and intentionally uses
 *  r10 as arg3 (see convention block at the top).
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
#define nex_syscall4(n,a,b,c,d)               nex_syscall6((n),(int64_t)(a),(int64_t)(b),(int64_t)(c),(int64_t)(d),0,0)
#endif /* NEX_ABI_USER */

#ifdef __cplusplus
}
#endif

#endif /* NEXOS_ABI_V1_H */
