#ifndef NexOS_PROC_H
#define NexOS_PROC_H

#include <stdint.h>

// UID of the system/kernel itself. Anything running as SYSTEM_UID bypasses
// the sandbox/VFS access checks (see security model v1.0, 3.2).
#define SYSTEM_UID 0

// Capability bits. Mirrors NEX_CAP_* in abi_v1.h. A process must have the
// corresponding bit set in g_current->caps to perform privileged operations.
#define NEX_CAP_SYS_EXIT      0x00000001u
#define NEX_CAP_SYS_READ      0x00000002u
#define NEX_CAP_SYS_WRITE     0x00000004u
#define NEX_CAP_SYS_BRK       0x00000008u
#define NEX_CAP_FS_READ       0x00000010u
#define NEX_CAP_FS_WRITE      0x00000020u
#define NEX_CAP_FS_MKDIR      0x00000040u
#define NEX_CAP_FS_REMOVE     0x00000080u
#define NEX_CAP_NET_HTTP      0x00000100u
#define NEX_CAP_NET_TCP       0x00000200u
#define NEX_CAP_NET_UDP       0x00000400u
#define NEX_CAP_AUDIO_PLAY    0x00000800u
#define NEX_CAP_SHELL         0x00010000u

// ASLR randomisation range: user space base is randomised within this window
// on process launch (must fit within USER_BASE..USER_END defined in mm.h).
#define ASLR_RANGE_MIN         0x03000000u
#define ASLR_RANGE_MAX         0x05000000u

// Audit log entry types
#define AUDIT_LOGIN           1
#define AUDIT_FILE_READ       2
#define AUDIT_FILE_WRITE      3
#define AUDIT_SYSCALL         4
#define AUDIT_DRIVER_LOAD     5
#define AUDIT_SECURITY_EVENT  6

// Maximum length for audit log entries (bytes)
#define AUDIT_MAX_ENTRY        128

// A process (real user-mode task once ring-3 isolation lands).
// Foundation 0 uses a single flat table; a real scheduler is later.
struct Process {
    uint32_t pid;            // 0 = kernel, 1..N = user
    char     name[64];
    uint32_t uid;            // 0 = system, else app uid
    uint32_t ring;           // 0 = kernel/ring-0, 3 = user
    char     root_path[256]; // per-process VFS root (sandbox, 3.2)
    uint32_t entry;          // entry point (info)
    uint32_t brk;            // current break (heap top) for sys_brk
    uint32_t caps;           // capability bitmask (NEX_CAP_*)
    uint32_t aslr_seed;      // ASLR seed for this process
};

extern Process* g_current;

// User database entry (in-memory representation).
// Stored in a simple table indexed by uid; passwords are salted hashes.
#define MAX_USERS      32
#define USERNAME_MAX     32
#define PASSWORD_HASH_LEN  32
struct UserEntry {
    uint32_t uid;
    char     username[USERNAME_MAX];
    char     password_hash[PASSWORD_HASH_LEN]; // salted hash
    int      is_active;
};

// Allocate/register a process. Sets pid, copies name + root_path, initialises
// caps to 0 and ASLR seed to a random value.
// Returns 0 on success, -1 if the table is full.
// extern "C": also called from C-compiled translation units (e.g. linux_compat).
extern "C" int proc_spawn(const char* name, uint32_t uid, const char* root_path, Process** out);

// Look up a user by uid. Returns pointer to UserEntry or NULL if not found.
extern "C" const struct UserEntry* user_lookup(uint32_t uid);

// Verify a password against a user's stored hash.
// Returns 0 on match, -1 on mismatch.
extern "C" int user_verify_password(uint32_t uid, const char* password);

// Authenticate a user given username/password. Returns the uid on success,
// or 0 if authentication fails.
extern "C" uint32_t user_authenticate(const char* username, const char* password);

// Initialize the user database (called once at boot).
extern "C" void user_db_init(void);

// ---------- Audit logging ----------
// Write an audit entry to the serial port / SFS log.
// type: AUDIT_LOGIN, AUDIT_FILE_READ, AUDIT_FILE_WRITE, AUDIT_SYSCALL,
//       AUDIT_DRIVER_LOAD, AUDIT_SECURITY_EVENT
// msg: NUL-terminated human-readable description.
// Returns 0 on success, -1 on failure.
extern "C" int audit_log(int type, const char* msg);

// ---------- Capability checking ----------
// Check that g_current has the given capability bit set.
// Returns 1 if allowed, 0 if denied (and logs a security event).
extern "C" int caps_check(uint32_t cap_bit);

// ---------- ASLR ----------
// Set up ASLR for a newly spawned process. Returns the randomised stack/top
// address within the allowed user region.
// Updates g_current->aslr_seed.
extern "C" uint32_t setup_aslr(Process* p);

// ---------- Driver signing enforcement ----------
// Verify a driver image's signature/magic before loading.
// path: driver .drv file path
// Returns 0 on valid signature, -1 on invalid.
extern "C" int driver_verify_signature(const char* path);

#endif // NexOS_PROC_H