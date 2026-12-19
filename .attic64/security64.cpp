// =====================================================================
//  security64.cpp - minimal user/group/credential access-control skeleton
// ----------------------------------------------------------------------
//  Freestanding, self-contained: static tables only, no STL, no libc,
//  no new/delete.  Serial output goes straight to COM1 (0x3F8).
// =====================================================================

#include "security64.h"
#include <stdint.h>

// ---------------------------------------------------------------------
//  Self-contained serial output (COM1, 115200 8N1 assumed pre-initialised)
// ---------------------------------------------------------------------
static inline void s_outb(uint16_t port, uint8_t val)
{
    __asm__ __volatile__("outb %0,%1" :: "a"(val), "Nd"(port));
}

static void s_puts(const char* s)
{
    while (*s) s_outb(0x3F8, (uint8_t)*s++);
}

static void s_putdec(uint64_t v)
{
    char b[21];
    int  i = 0;
    if (v == 0) {
        b[i++] = '0';
    } else {
        while (v) { b[i++] = (char)('0' + (v % 10)); v /= 10; }
    }
    while (i) s_outb(0x3F8, (uint8_t)b[--i]);
}

static void s_puthex(uint64_t v)
{
    static const char hex[] = "0123456789abcdef";
    char b[18];
    int  i = 0;
    b[i++] = '0'; b[i++] = 'x';
    for (int shift = 60; shift >= 0; shift -= 4)
        b[i++] = hex[(v >> shift) & 0xFULL];
    for (int j = 0; j < i; j++) s_outb(0x3F8, (uint8_t)b[j]);
}

// ---------------------------------------------------------------------
//  Static user / group tables
// ---------------------------------------------------------------------
static const SecUser g_users[] = {
    { SEC64_UID_ROOT, SEC64_GID_ROOT, "root" },
    { SEC64_UID_USER, SEC64_GID_USER, "user" },
};
static const int g_user_count = (int)(sizeof(g_users) / sizeof(g_users[0]));

static const SecGroup g_groups[] = {
    { SEC64_GID_ROOT, "root"  },
    { SEC64_GID_USER, "users" },
};
static const int g_group_count = (int)(sizeof(g_groups) / sizeof(g_groups[0]));

// ---------------------------------------------------------------------
//  Syscall rule table: syscall number -> required capability mask.
//  A zero mask means "no capability needed" (still requires a valid cred).
// ---------------------------------------------------------------------
struct SecSysRule {
    uint32_t nr;
    uint64_t req_caps;
};

static const SecSysRule g_sys_rules[] = {
    { SEC64_SYS_WRITE,      0                    }, /* console write: unrestricted */
    { SEC64_SYS_GETPID,     0                    },
    { SEC64_SYS_WIN_CREATE, SEC64_CAP_GUI        },
    { SEC64_SYS_WIFI,       SEC64_CAP_NET_RAW    },
    { SEC64_SYS_FS_READ,    SEC64_CAP_FS_READ    },
    { SEC64_SYS_FS_LIST,    SEC64_CAP_FS_READ    },
    { SEC64_SYS_FS_OP,      SEC64_CAP_FS_WRITE   }, /* conservative: op may write */
    { SEC64_SYS_AUDIO_PLAY, SEC64_CAP_AUDIO      },
};
static const int g_sys_rule_count = (int)(sizeof(g_sys_rules) / sizeof(g_sys_rules[0]));

static int g_initialized;

// ---------------------------------------------------------------------
//  Lifecycle
// ---------------------------------------------------------------------
void sec64_init(void)
{
    // Tables are compile-time constants; init only establishes the flag.
    g_initialized = 1;
}

// ---------------------------------------------------------------------
//  Lookup
// ---------------------------------------------------------------------
int sec64_user_count(void)  { return g_user_count; }
int sec64_group_count(void) { return g_group_count; }

const SecUser* sec64_find_user(uint32_t uid)
{
    for (int i = 0; i < g_user_count; ++i)
        if (g_users[i].uid == uid) return &g_users[i];
    return (const SecUser*)0;
}

const SecGroup* sec64_find_group(uint32_t gid)
{
    for (int i = 0; i < g_group_count; ++i)
        if (g_groups[i].gid == gid) return &g_groups[i];
    return (const SecGroup*)0;
}

// ---------------------------------------------------------------------
//  Credential helpers
// ---------------------------------------------------------------------
void sec64_cred_set(SecCred* c, uint32_t uid, uint32_t gid, uint64_t caps)
{
    if (!c) return;
    c->uid = uid;  c->gid  = gid;
    c->euid = uid; c->egid = gid;
    c->caps = caps;
}

void sec64_cred_copy(SecCred* dst, const SecCred* src)
{
    if (!dst || !src) return;
    *dst = *src;
}

int sec64_cred_setuid(SecCred* c, uint32_t uid)
{
    if (!c) return -1;
    if (c->euid == SEC64_UID_ROOT) {
        // Privileged: may switch to any uid. The drop is permanent: from
        // here on euid != 0, so this cred cannot regain root.
        c->uid = uid;
        c->euid = uid;
        return 0;
    }
    // Unprivileged: only the caller's own real uid is attainable.
    if (uid == c->uid) { c->euid = uid; return 0; }
    return -1;
}

int sec64_cred_seteuid(SecCred* c, uint32_t euid)
{
    if (!c) return -1;
    if (c->euid == SEC64_UID_ROOT) { c->euid = euid; return 0; }
    if (euid == c->uid || euid == c->euid) { c->euid = euid; return 0; }
    return -1;
}

// ---------------------------------------------------------------------
//  Capability checks
// ---------------------------------------------------------------------
int sec64_has_cap(const SecCred* c, uint64_t cap)
{
    if (!c) return 0;
    // Root owns every bit implicitly (classic capability-dumb root).
    if (c->euid == SEC64_UID_ROOT) return 1;
    return (c->caps & cap) == cap;
}

int sec64_check(const SecCred* c, uint64_t req_caps)
{
    return sec64_has_cap(c, req_caps) ? 0 : -1;
}

// ---------------------------------------------------------------------
//  Syscall access control
// ---------------------------------------------------------------------
int sec64_syscall_allowed(const SecCred* c, uint32_t syscall_nr)
{
    if (!c) return -1;
    for (int i = 0; i < g_sys_rule_count; ++i)
        if (g_sys_rules[i].nr == syscall_nr)
            return sec64_check(c, g_sys_rules[i].req_caps);
    return -1; // fail-safe: unlisted syscall is denied
}

// ---------------------------------------------------------------------
//  Self-test helpers
// ---------------------------------------------------------------------
static int g_failures;

#define SEC64_TCHECK(cond, msg) do {                       \
    if (!(cond)) {                                         \
        s_puts("[SEC64] FAIL: ");                          \
        s_puts(msg);                                       \
        s_puts(" (line "); s_putdec((uint64_t)__LINE__);   \
        s_puts(")\n");                                     \
        ++g_failures;                                      \
    }                                                      \
} while (0)

static const char* cap_name(uint64_t bit)
{
    switch (bit) {
    case SEC64_CAP_NET_RAW:   return "NET_RAW";
    case SEC64_CAP_FS_READ:   return "FS_READ";
    case SEC64_CAP_FS_WRITE:  return "FS_WRITE";
    case SEC64_CAP_SYS_ADMIN: return "SYS_ADMIN";
    case SEC64_CAP_AUDIO:     return "AUDIO";
    case SEC64_CAP_IPC:       return "IPC";
    case SEC64_CAP_GUI:       return "GUI";
    case SEC64_CAP_PROC:      return "PROC";
    default:                  return "?";
    }
}

static const char* sys_name(uint32_t nr)
{
    switch (nr) {
    case SEC64_SYS_WRITE:      return "WRITE";
    case SEC64_SYS_GETPID:     return "GETPID";
    case SEC64_SYS_WIN_CREATE: return "WIN_CREATE";
    case SEC64_SYS_WIFI:       return "WIFI";
    case SEC64_SYS_FS_READ:    return "FS_READ";
    case SEC64_SYS_FS_LIST:    return "FS_LIST";
    case SEC64_SYS_FS_OP:      return "FS_OP";
    case SEC64_SYS_AUDIO_PLAY: return "AUDIO_PLAY";
    default:                   return "UNKNOWN";
    }
}

static void print_allow_deny(int rc)
{
    s_puts(rc == 0 ? "ALLOW" : "DENY");
}

// ---------------------------------------------------------------------
//  Self-test
// ---------------------------------------------------------------------
void sec64_selftest(void)
{
    sec64_init();
    g_failures = 0;
    s_puts("\n[SEC64] === user security selftest ===\n");

    // user table
    s_puts("[SEC64] users:\n");
    for (int i = 0; i < sec64_user_count(); ++i) {
        const SecUser* u = &g_users[i];
        s_puts("  uid="); s_putdec(u->uid);
        s_puts(" gid="); s_putdec(u->gid);
        s_puts(" name="); s_puts(u->name); s_puts("\n");
    }
    // group table
    s_puts("[SEC64] groups:\n");
    for (int i = 0; i < sec64_group_count(); ++i) {
        const SecGroup* g = &g_groups[i];
        s_puts("  gid="); s_putdec(g->gid);
        s_puts(" name="); s_puts(g->name); s_puts("\n");
    }

    SEC64_TCHECK(sec64_find_user(SEC64_UID_ROOT) != 0, "find root user");
    SEC64_TCHECK(sec64_find_user(SEC64_UID_USER) != 0, "find normal user");
    SEC64_TCHECK(sec64_find_group(SEC64_GID_USER) != 0, "find users group");
    SEC64_TCHECK(sec64_find_user(9999u) == 0, "unknown user not found");

    // credentials: root owns every capability; normal user only FS_READ
    SecCred root, user;
    sec64_cred_set(&root, SEC64_UID_ROOT, SEC64_GID_ROOT, SEC64_CAP_ALL);
    sec64_cred_set(&user, SEC64_UID_USER, SEC64_GID_USER, SEC64_CAP_FS_READ);

    // capability matrix
    static const uint64_t kCaps[] = {
        SEC64_CAP_NET_RAW, SEC64_CAP_FS_READ, SEC64_CAP_FS_WRITE,
        SEC64_CAP_SYS_ADMIN, SEC64_CAP_AUDIO, SEC64_CAP_IPC,
        SEC64_CAP_GUI, SEC64_CAP_PROC,
    };
    const int ncap = (int)(sizeof(kCaps) / sizeof(kCaps[0]));
    s_puts("[SEC64] capability matrix (cap root/user):\n");
    for (int i = 0; i < ncap; ++i) {
        int r = sec64_has_cap(&root, kCaps[i]);
        int u = sec64_has_cap(&user, kCaps[i]);
        s_puts("  "); s_puts(cap_name(kCaps[i]));
        s_puts(" root=");  print_allow_deny(r ? 0 : -1);
        s_puts(" user=");  print_allow_deny(u ? 0 : -1);
        s_puts("\n");
        SEC64_TCHECK(r == 1, "root must own every capability");
    }
    SEC64_TCHECK(sec64_has_cap(&user, SEC64_CAP_FS_READ) == 1,  "user FS_READ present");
    SEC64_TCHECK(sec64_has_cap(&user, SEC64_CAP_FS_WRITE) == 0, "user FS_WRITE absent");
    SEC64_TCHECK(sec64_has_cap(&user, SEC64_CAP_AUDIO) == 0,    "user AUDIO absent");
    SEC64_TCHECK(sec64_has_cap(&user, SEC64_CAP_NET_RAW) == 0,  "user NET_RAW absent");
    SEC64_TCHECK(sec64_has_cap(&user, SEC64_CAP_SYS_ADMIN) == 0,"user SYS_ADMIN absent");
    SEC64_TCHECK(sec64_check(&root, SEC64_CAP_FS_READ | SEC64_CAP_AUDIO) == 0,
                 "root compound allowed");
    SEC64_TCHECK(sec64_check(&user, SEC64_CAP_FS_READ | SEC64_CAP_AUDIO) == -1,
                 "user compound denied");

    // syscall matrix
    static const uint32_t kSys[] = {
        SEC64_SYS_WRITE, SEC64_SYS_FS_READ, SEC64_SYS_FS_OP,
        SEC64_SYS_AUDIO_PLAY, SEC64_SYS_WIFI, SEC64_SYS_WIN_CREATE,
    };
    const int nsys = (int)(sizeof(kSys) / sizeof(kSys[0]));
    s_puts("[SEC64] syscall matrix (syscall root/user):\n");
    for (int i = 0; i < nsys; ++i) {
        int r = sec64_syscall_allowed(&root, kSys[i]);
        int u = sec64_syscall_allowed(&user, kSys[i]);
        s_puts("  "); s_puts(sys_name(kSys[i]));
        s_puts(" root="); print_allow_deny(r);
        s_puts(" user="); print_allow_deny(u);
        s_puts("\n");
        SEC64_TCHECK(r == 0, "root must pass every syscall rule");
    }
    SEC64_TCHECK(sec64_syscall_allowed(&root, SEC64_SYS_FS_OP) == 0,
                 "root FS_OP allowed");
    SEC64_TCHECK(sec64_syscall_allowed(&root, SEC64_SYS_AUDIO_PLAY) == 0,
                 "root AUDIO allowed");
    SEC64_TCHECK(sec64_syscall_allowed(&root, SEC64_SYS_WIFI) == 0,
                 "root NET allowed");
    SEC64_TCHECK(sec64_syscall_allowed(&user, SEC64_SYS_FS_OP) == -1,
                 "user FS write denied");
    SEC64_TCHECK(sec64_syscall_allowed(&user, SEC64_SYS_AUDIO_PLAY) == -1,
                 "user AUDIO denied");
    SEC64_TCHECK(sec64_syscall_allowed(&user, SEC64_SYS_WIFI) == -1,
                 "user NET denied");
    SEC64_TCHECK(sec64_syscall_allowed(&user, SEC64_SYS_FS_READ) == 0,
                 "user FS read allowed");
    SEC64_TCHECK(sec64_syscall_allowed(&user, 0xDEADu) == -1,
                 "unknown syscall denied");

    // setuid / seteuid semantics
    SecCred t;
    sec64_cred_copy(&t, &root);
    SEC64_TCHECK(sec64_cred_setuid(&t, SEC64_UID_USER) == 0, "root setuid(user)");
    SEC64_TCHECK(t.euid == SEC64_UID_USER, "euid dropped to user");
    SEC64_TCHECK(sec64_cred_setuid(&t, SEC64_UID_ROOT) == -1, "cannot regain root via setuid");
    SEC64_TCHECK(sec64_cred_seteuid(&t, SEC64_UID_ROOT) == -1, "cannot regain root via seteuid");
    SEC64_TCHECK(sec64_cred_setuid(&t, SEC64_UID_USER) == 0, "user setuid(self) ok");
    SEC64_TCHECK(t.caps == SEC64_CAP_ALL, "cred_copy preserved caps");

    // summary
    s_puts("[SEC64] selftest: ");
    if (g_failures == 0) {
        s_puts("ALL PASS\n");
    } else {
        s_puts("FAIL ("); s_putdec((uint64_t)g_failures); s_puts(")\n");
    }
    (void)g_initialized;
}
