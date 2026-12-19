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

/* ---- P2e: desktop integration (clock / virtual desktops / WiFi) ---- */
#define NEX_SYS_TIME            0x0131  /* a0=NexTime* (CMOS RTC, local)  */
#define NEX_SYS_DESKTOP_GET     0x0132  /* -> active desktop index       */
#define NEX_SYS_DESKTOP_SET     0x0133  /* a0=index -> index (SHELL cap)  */
#define NEX_SYS_WIFI            0x0134  /* a0=cmd, a1=arg, a2=len        */
/* M-064: ask the compositor to keep producing frames.
 *
 * The desktop is idle-throttled by design ("an idle desktop costs ZERO
 * repaints"), and resident packages are only ticked from inside a frame.  An
 * idle desktop therefore ticks a package roughly twice a second, which is
 * fine for a file manager and impossible for media: 10 fps video needs ten
 * ticks a second, and an audio ring needs to be refilled at least as often as
 * a chunk drains.
 *
 * a0 = 1 arms the request, a0 = 0 releases it.  The request belongs to the
 * calling process and is dropped automatically when that process is reaped.
 * Any package may use it; the cost is that the compositor stops idling. */
#define NEX_SYS_FRAME_HOLD      0x013B
#define NEX_SYS_WIN_SET_DESKTOP 0x0135  /* a0=win, a1=desktop (owner)    */
#define NEX_SYS_WIN_LIST        0x0136  /* SHELL: a0=NexWinInfo*, a1=max
                                           -> count of live windows      */
#define NEX_SYS_WIN_ACTIVATE    0x0137  /* SHELL: a0=handle; switch to that
                                           window's desktop, raise, focus */
#define NEX_SYS_WIN_MINIMIZE    0x0138  /* SHELL: a0=handle; hide, keep alive */
#define NEX_SYS_WIN_RESTORE     0x0139  /* SHELL: a0=handle; unhide, raise    */
#define NEX_SYS_WIN_CLOSE       0x013A  /* SHELL: a0=handle; destroy ANY window.
                                           WIN_DESTROY (0x0121) stays owner-only;
                                           the taskbar's CLOSE item must be able
                                           to close another package's window, so
                                           this is the SHELL-cap twin.          */

#define NEX_SYS_FS_OPEN         0x0140  /* a0=path, a1=flags            */
#define NEX_SYS_FS_READ         0x0141  /* P2h: a0=name, a1=buf, a2=len
                                           -> bytes read (SFS flat names,
                                           not fd-based yet)            */
#define NEX_SYS_FS_WRITE        0x0142  /* a0=fd, a1=buf, a2=len        */
#define NEX_SYS_FS_CLOSE        0x0143  /* a0=fd                        */
#define NEX_SYS_FS_STAT         0x0144  /* a0=path, a1=stat_out         */
#define NEX_SYS_FS_LIST         0x0145  /* P2h: a0=NexFileInfo*, a1=max
                                           -> entry count; a1=0 is a
                                           count-only probe (copies
                                           nothing).  SFS is one flat
                                           directory, so there is no
                                           path argument.               */
#define NEX_SYS_FS_MKDIR        0x0146  /* a0=path                      */
#define NEX_SYS_FS_REMOVE       0x0147  /* a0=path                      */

/* M-062: multi-volume file operations.  One pointer, one request struct.
 * The 0x0100 segment passes three argument slots, and a volume id plus two
 * path strings plus a buffer plus a length does not fit in three, so the
 * request is a fixed-layout struct in user memory.  a0 = NexFsReq*.
 * Returns the op's result (bytes moved / 0 / negative NEX_E*). */
#define NEX_SYS_FS_OP           0x0148

/* M-063: system-level drag and drop.  One pointer, one request struct (the
 * 0x0100 segment still has three slots).
 *
 * The GESTURE lives in the kernel, not in the payload:
 *   - the payload arms it on the press with the source volume/path and then
 *     forgets about the gesture;
 *   - the kernel owns the ghost (drawn by the compositor every frame, so it
 *     cannot outlive the gesture), the 6 px jitter threshold, ESC
 *     cancellation, and the drop hit-test across ALL windows -- including
 *     releases where the pointer has left the source window, which no
 *     payload can see;
 *   - on release the target window gets NEX_EV_DROP with window-local
 *     coordinates and the source gets NEX_EV_DRAG_END; the payload bytes
 *     (vol/path/flags) wait in a mailbox the target reads with
 *     NEX_DRAGOP_DATA.
 *
 * vol/path/flags are OPAQUE to the kernel: it carries them, it does not
 * interpret them.  That is what makes this usable by any package (the file
 * manager sends a file, a mail window could send an address) without the
 * kernel learning every application's data model. */
#define NEX_SYS_DRAG_OP         0x0149

#define NEX_DRAGOP_BEGIN   1  /* arm a gesture at the press point
                                 (x,y = window-local); vol/flags/path are
                                 the payload.  -> 0, or -EBUSY when another
                                 window already owns a live gesture.       */
#define NEX_DRAGOP_CANCEL  2  /* the source aborts its own gesture -> 0     */
#define NEX_DRAGOP_DATA    3  /* after NEX_EV_DROP: fill this struct with
                                 the dropped payload (vol/flags/path, win =
                                 source handle, x/y = drop point on screen).
                                 -> 1 when the mailbox holds a drop, else 0 */
#define NEX_DRAGOP_STATE   4  /* -> 1 while a gesture is LIVE (passed the
                                 jitter threshold), else 0 -- the test door
                                 uses this to prove a gesture really ended. */

/* NEX_DRAGF_*: payload hint about the ghost shape.  The kernel draws an icon
 * only -- never the file name (M-063: names in the ghost are unreadable at
 * 12 px and they follow the pointer into whatever window they overlap). */
#define NEX_DRAGF_FILE     1
#define NEX_DRAGF_DIR      2
#define NEX_DRAGF_TEXT     4

typedef struct NexDragReq {
    int32_t op;        /* NEX_DRAGOP_*                                  */
    int32_t win;       /* BEGIN: source window (the caller must own it)
                          DATA:  source handle, filled by the kernel       */
    int32_t vol;       /* opaque payload                                */
    int32_t flags;     /* NEX_DRAGF_*                                   */
    int32_t x, y;      /* BEGIN: press point, window-local
                          DATA:  drop point, SCREEN coordinates           */
    int32_t result;    /* out                                           */
    int32_t pad;
    char    path[64];  /* opaque payload: absolute path, NUL-terminated  */
} NexDragReq;          /* 96 bytes */

#define NEX_SYS_NET_SOCKET      0x0150  /* a0=domain, a1=type           */
#define NEX_SYS_NET_CONNECT     0x0151  /* a0=fd, a1=addr, a2=len       */
#define NEX_SYS_NET_SEND        0x0152  /* a0=fd, a1=buf, a2=len        */
#define NEX_SYS_NET_RECV        0x0153  /* a0=fd, a1=buf, a2=len        */
#define NEX_SYS_NET_CLOSE       0x0154  /* a0=fd                        */

/* Audio output.  The codec is fixed at 16-bit stereo 44.1 kHz (that is what
 * hda64.cpp programs at bring-up), so a2 is reserved and must be 0.
 *
 * The call BLOCKS until the DMA ring has drained the chunk: there is no
 * interrupt path in this kernel, so hda_play_pcm() poll-waits on LPIB.  Feed
 * ~1/16 s per call (2756 frames) from a video loop and the wait is the frame
 * period itself -- which is exactly the pacing a player wants.  Returns the
 * number of frames consumed, or -ENODEV when no codec came up (the same
 * answer that decides whether a player shows a speaker icon or a mute one).
 */
#define NEX_SYS_AUDIO_PLAY      0x0160  /* a0=buf, a1=frames, a2=fmt(0)  */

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
#define NEX_ENODEV      19   /* no such device (e.g. no HD Audio codec) */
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
/* M-063: drag and drop, delivered by the kernel (NEX_SYS_DRAG_OP).
 * NEX_EV_DROP goes to the window under the release: a,b = drop point in
 * THAT window's coordinates, c = the source window handle.  The payload
 * hangs off NEX_DRAGOP_DATA.
 * NEX_EV_DRAG_END goes to the source: a = 1 when the drop was delivered
 * (0 = released without a drag / nothing under the pointer), b = target
 * handle or 0, c = 1 when the gesture was cancelled (ESC or the source
 * itself), 0 when it ended on a button release. */
#define NEX_EV_DROP        10
#define NEX_EV_DRAG_END    11

/* Mouse button code in NexEv.c for MOUSE_DOWN / MOUSE_UP.  Left stays 0
 * so every payload written before the context-menu ABI keeps working. */
#define NEX_MOUSE_LEFT     0
#define NEX_MOUSE_RIGHT    1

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

/* NEX_SYS_WIN_LIST (0x0136) output, one row per window on the ACTIVE
 * desktop, INCLUDING minimized ones (the taskbar needs a button to
 * restore them).  The kernel pointer is never handed out.  Fixed 160B. */
typedef struct NexWinInfo {
    int32_t  handle;            /* stable 1-based window id               */
    uint32_t desktop;           /* virtual desktop this window belongs to */
    int32_t  x, y, w, h;        /* content rect on screen                 */
    char     owner[64];         /* bundle id                              */
    char     title[64];         /* kernel-drawn title bar text            */
    uint32_t flags;             /* bit0 = focused, bit1 = minimized       */
    uint32_t pad;
} NexWinInfo;               /* 160 bytes */
#define NEX_WINF_FOCUSED   0x00000001u
#define NEX_WINF_MINIMIZED 0x00000002u

/* NEX_SYS_TIME (0x0131) output: CMOS RTC, BCD-decoded by the kernel.
 * weekday: 0=Sunday .. 6=Saturday (RTC register 0x07 already uses this). */
typedef struct NexTime {
    uint32_t year;              /* full year, e.g. 2026                   */
    uint32_t month;             /* 1..12                                  */
    uint32_t day;               /* 1..31                                  */
    uint32_t hour;              /* 0..23                                  */
    uint32_t minute;            /* 0..59                                  */
    uint32_t second;            /* 0..59                                  */
    uint32_t weekday;           /* 0..6                                   */
    uint32_t pad;
} NexTime;                  /* 32 bytes */

/* NEX_SYS_FS_LIST (0x0145) output row.  The SFS volume is ONE flat
 * directory of <= 8.3-style names, so a row is just a name + size.
 * Fixed 32-byte stride, name NUL-terminated. */
typedef struct NexFileInfo {
    char     name[24];          /* SFS entry name ("desktop", "app.man")  */
    uint32_t size;              /* byte size from the directory entry     */
    uint32_t flags;             /* M-062: bit0 = directory                */
} NexFileInfo;              /* 32 bytes */

#define NEX_FILEF_DIR 0x00000001u

/* ---- M-062: volume-aware file layer (NEX_SYS_FS_OP 0x0148) ----------
 *
 * Three volumes exist on a normal NexOS machine:
 *   0 NEX_FSV_SFS    the system volume carved out of the boot image,
 *                    read-only by construction (packed full by the
 *                    build, so a write could only corrupt payloads)
 *   1 NEX_FSV_MKFS   the user data disk on the secondary ATA channel;
 *                    the only writable volume
 *   2 NEX_FSV_FAT32  a FAT partition found on that same data disk,
 *                    read-only (no FAT allocator in this kernel)
 *
 * Paths are absolute inside the volume ("/" = root, "/docs/note.txt"),
 * because a payload may run several instances that each sit in their own
 * folder -- the kernel deliberately keeps no per-process cwd.
 */
#define NEX_FSV_SFS     0
#define NEX_FSV_MKFS    1
#define NEX_FSV_FAT32   2

#define NEX_FSOP_VOLS   1   /* buf=NexFsVol[max]        -> volume count  */
#define NEX_FSOP_LIST   2   /* vol,path,buf,max         -> rows filled   */
#define NEX_FSOP_READ   3   /* vol,path,buf,len         -> bytes         */
#define NEX_FSOP_WRITE  4   /* vol,path,buf,len         -> bytes written */
#define NEX_FSOP_DELETE 5   /* vol,path                 -> 0             */
#define NEX_FSOP_MKDIR  6   /* vol,path                 -> 0             */
#define NEX_FSOP_RENAME 7   /* vol,path=old, dst=new base name -> 0      */
#define NEX_FSOP_COPY   8   /* vol=src,path, dvol, dst=dest path-name    */

typedef struct NexFsVol {
    char     id[8];             /* "SFS" / "MKFS" / "FAT32"               */
    char     label[8];          /* reserved (zero)                        */
    uint32_t mounted;           /* 1 = present and readable               */
    uint32_t readonly;          /* 1 = writes are refused with EROFS      */
    uint32_t files;             /* entry count in the root                */
    uint32_t kb_total;          /* capacity in KiB                        */
} NexFsVol;                 /* 32 bytes */

typedef struct NexFsReq {
    int32_t  op;                /* NEX_FSOP_*                             */
    int32_t  vol;               /* source / target volume                 */
    int32_t  dvol;              /* COPY: destination volume               */
    int32_t  max;               /* LIST/VOLS: capacity of `buf` in rows   */
    uint64_t buf;               /* user pointer: rows / bytes            */
    int32_t  len;               /* READ/WRITE: byte count                 */
    int32_t  result;            /* out: same value the call returns       */
    char     path[64];          /* NUL-terminated, volume-absolute        */
    char     dst[64];           /* COPY/RENAME destination name           */
} NexFsReq;                 /* 160 bytes */

#define NEX_DESKTOP_COUNT 4     /* virtual desktops 0..3                  */

/* NEX_SYS_WIFI (0x0134) subcommands:
 *   0 GET    a1 = NexWifiInfo*            -> 0
 *   1 SCAN   a1 = NexWifiAp*, a2 = max     -> number of APs
 *   2 CONNECT a1 = user ssid, a2 = length  -> 0 / -NEX_ENOENT
 *   3 DISCONNECT                            -> 0
 *
 * HONESTY NOTE: QEMU/VBox expose no 802.11 adapter.  This is a KERNEL-
 * OWNED VIRTUAL WiFi link (see pkgexec.cpp): the AP list and the connect
 * handshake are emulated, while `ip` is the real net.cpp guest address.
 * The UI labels it "WIFI EMU" so it is never mistaken for hardware. */
#define NEX_WIFI_CMD_GET        0
#define NEX_WIFI_CMD_SCAN       1
#define NEX_WIFI_CMD_CONNECT    2
#define NEX_WIFI_CMD_DISCONNECT 3

#define NEX_WIFI_OFF            0
#define NEX_WIFI_CONNECTING     1
#define NEX_WIFI_CONNECTED      2
#define NEX_WIFI_AP_EMULATED    0x00000001u

typedef struct NexWifiInfo {
    uint32_t state;             /* NEX_WIFI_*                             */
    int32_t  rssi;              /* dBm, negative                          */
    char     ssid[32];          /* NUL-terminated                         */
    char     ip[16];            /* net.cpp guest IP                       */
    uint32_t channel;
    uint32_t flags;
} NexWifiInfo;              /* 64 bytes */

typedef struct NexWifiAp {
    char     ssid[32];
    int32_t  rssi;
    uint32_t flags;
    uint32_t pad;
} NexWifiAp;                /* 44 bytes */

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
