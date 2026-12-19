#ifndef NEXOS_SECURITY64_H
#define NEXOS_SECURITY64_H

// =====================================================================
//  security64.h  -  minimal user / group / credential / access-control
//                    skeleton for the freestanding x86_64 kernel.
// ---------------------------------------------------------------------
//  This module is intentionally SELF-CONTAINED:
//   - no STL, no libc, no new/delete, only static tables;
//   - its own serial writer (outb 0x3F8), no kernel static helpers;
//   - capability bits use a distinct SEC64_* namespace so this skeleton
//     does not silently depend on the kernel's NEX_CAP_* mask (abi_v1.h).
//
//  See security64.cpp / sec64_selftest() for the check matrix.
// =====================================================================

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- well-known ids --------------------------------------------------
#define SEC64_UID_ROOT      0u
#define SEC64_GID_ROOT      0u
#define SEC64_UID_USER      1000u
#define SEC64_GID_USER      1000u

// ---- capability bits (uint64_t) -------------------------------------
// Deliberately a separate layout from NEX_CAP_* (32-bit, abi_v1.h).
// Convergence requires an explicit mapping -- see delivery report.
#define SEC64_CAP_NET_RAW     (0x0000000000000001ULL)  // raw sockets / network control
#define SEC64_CAP_FS_READ     (0x0000000000000002ULL)  // read files
#define SEC64_CAP_FS_WRITE    (0x0000000000000004ULL)  // write files
#define SEC64_CAP_SYS_ADMIN   (0x0000000000000008ULL)  // privileged administration
#define SEC64_CAP_AUDIO       (0x0000000000000010ULL)  // audio playback
#define SEC64_CAP_IPC         (0x0000000000000020ULL)  // cross-process IPC
#define SEC64_CAP_GUI         (0x0000000000000040ULL)  // create windows / surfaces
#define SEC64_CAP_PROC        (0x0000000000000080ULL)  // create / signal processes

// All bits currently defined (bits 0..7).
#define SEC64_CAP_ALL         (0x00000000000000FFULL)

// ---- syscall numbers guarded by the rule table ----------------------
// Numeric mirrors of the kernel's NEX_SYS_* values so the table can be
// wired into syscall dispatch without including abi_v1.h here.
#define SEC64_SYS_WRITE       4u
#define SEC64_SYS_GETPID      20u
#define SEC64_SYS_WIN_CREATE  0x120u
#define SEC64_SYS_WIFI        0x134u
#define SEC64_SYS_FS_READ     0x141u
#define SEC64_SYS_FS_LIST     0x145u
#define SEC64_SYS_FS_OP       0x148u
#define SEC64_SYS_AUDIO_PLAY  0x160u

// ---- fixed-layout records -------------------------------------------
struct SecUser {
    uint32_t    uid;    // unique user id
    uint32_t    gid;    // primary group id
    const char* name;   // static, NUL-terminated
};

struct SecGroup {
    uint32_t    gid;
    const char* name;
};

struct SecCred {
    uint32_t uid;       // real uid
    uint32_t gid;       // real gid
    uint32_t euid;      // effective uid (drives privilege checks)
    uint32_t egid;      // effective gid
    uint64_t caps;      // capability mask
};

// ---- lifecycle -------------------------------------------------------
void sec64_init(void);
void sec64_selftest(void);

// ---- user / group lookup --------------------------------------------
int                sec64_user_count(void);
int                sec64_group_count(void);
const SecUser*     sec64_find_user(uint32_t uid);
const SecGroup*    sec64_find_group(uint32_t gid);

// ---- credential helpers ---------------------------------------------
// Set real + effective uid/gid to (uid,gid) and install `caps`.
void sec64_cred_set(SecCred* c, uint32_t uid, uint32_t gid, uint64_t caps);
void sec64_cred_copy(SecCred* dst, const SecCred* src);

// setuid skeleton: a privileged (euid==0) cred may switch to any uid;
// an unprivileged cred may only assume its own real uid. 0 = ok, -1 = deny.
int  sec64_cred_setuid(SecCred* c, uint32_t uid);
int  sec64_cred_seteuid(SecCred* c, uint32_t euid);

// ---- capability checks ----------------------------------------------
// 1 = the cred owns the capability (root/euid==0 owns all), 0 = missing.
int  sec64_has_cap(const SecCred* c, uint64_t cap);
// 0 = every requested bit present (allowed), -1 = at least one missing.
int  sec64_check(const SecCred* c, uint64_t req_caps);

// ---- syscall access control -----------------------------------------
// 0 = allowed, -1 = denied. Syscalls absent from the rule table are
// denied (fail-safe). Root (euid==0) passes every rule.
int  sec64_syscall_allowed(const SecCred* c, uint32_t syscall_nr);

#ifdef __cplusplus
}
#endif

#endif // NEXOS_SECURITY64_H
