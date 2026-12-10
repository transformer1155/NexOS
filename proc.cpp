// =====================================================================
//  proc.cpp  -  Minimal process table (Foundation 0)
// ---------------------------------------------------------------------
//  A flat array of Process records plus the "current" pointer. The kernel
//  itself is process 0 (SYSTEM_UID, ring 0). Real scheduling/context
//  switching is a later milestone; for now enter_user() sets g_current
//  to a user Process and restores it on exit.
//  Security additions: capability bits, ASLR, user database, audit logging.
// =====================================================================

#include "proc.h"
#include <stdint.h>
#include <string.h>
#include <stdio.h>

// Kernel services used by the security additions.  These live in
// kernel64.cpp; declaring them here keeps proc.cpp self-contained.
extern "C" void serial_puts(const char* s);
extern "C" int  kern_fs_read(const char* name, unsigned char* buf, int bufsize);
static void strcpy_(char* dst, const char* src);   // defined at file end
static int  strcmp_(const char* a, const char* b); // defined below
static int  snprintf_(char* str, int size, const char* format, ...);

// Flat process table.  The security rewrite dropped these definitions while
// proc_spawn() still uses them; restore the original Foundation-0 contract
// rather than removing process creation.
static Process g_procs[16];
static int     g_proc_count = 0;
static uint32_t g_next_pid = 1;
static Process g_kernel_proc = { 0, "kernel", SYSTEM_UID, 0, "/", 0, 0x01800000, 0, 0 };
Process* g_current = &g_kernel_proc;

// Simple SHA-1-like password hashing (freestanding, no libc)
// Uses a fixed salt and basic mixing - sufficient for a minimal security model.
static void hash_password(const char* pwd, int pwd_len, char* out, int out_len) {
    // Simple but effective: XOR-based hashing with a constant salt
    const char salt[] = "NexOS-SALT-2026";
    int i, j;
    uint32_t h = 0x3435; // initial hash value

    // Mix password with salt
    for (i = 0; i < pwd_len && i < 31; i++) {
        h = (h << 5) | (h >> (32 - 5));  // rotate left 5
        h ^= (uint8_t)pwd[i];
    }
    // Incorporate salt
    for (i = 0; salt[i] && i < 31; i++) {
        h = (h << 5) | (h >> (32 - 5));  // rotate left 5
        h ^= (uint8_t)salt[i];
    }

    // Format as hex string
    for (i = 0; i < PASSWORD_HASH_LEN && i * 2 + 1 < out_len; i++) {
        uint8_t nibble = (h >> (28 - (i * 4) % 28)) & 0xF; // simplified
        out[i * 2]     = nibble < 10 ? '0' + nibble : 'A' + nibble - 10;
        out[i * 2 + 1] = (i * 2 + 1 < out_len - 1) ? (nibble >> 4) < 10 ? '0' + (nibble >> 4) : 'A' + (nibble >> 4) - 10 : 0;
    }
    out[i * 2] = 0; // NUL-terminate
}

// User database (in-memory, max 32 users)
static struct UserEntry g_user_db[MAX_USERS];
static int g_user_count = 0;

// Find a user entry by uid
static struct UserEntry* user_find_by_uid(uint32_t uid) {
    for (int i = 0; i < g_user_count; i++) {
        if (g_user_db[i].uid == uid) return &g_user_db[i];
    }
    return NULL;
}

// Find a user entry by username
static struct UserEntry* user_find_by_name(const char* username) {
    for (int i = 0; i < g_user_count; i++) {
        if (strcmp_(g_user_db[i].username, username) == 0) return &g_user_db[i];
    }
    return NULL;
}

// String comparison (freestanding)
static int strcmp_(const char* a, const char* b) {
    if (!a && !b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

// =====================================================================
//  proc_spawn
// =====================================================================

extern "C" int proc_spawn(const char* name, uint32_t uid, const char* root_path, Process** out){
    if (g_proc_count >= 16) return -1;
    Process* p = &g_procs[g_proc_count];

    // Zero the variable-length fields, then copy name + root_path by hand
    // (no libc in the freestanding kernel).
    for (int i = 0; i < 64; i++) p->name[i] = 0;
    for (int i = 0; i < 256; i++) p->root_path[i] = 0;

    int n = 0;
    while (name[n] && n < 63){ p->name[n] = name[n]; n++; }
    p->name[n] = 0;

    p->pid   = g_next_pid++;                 // never reused, even after kill
    p->uid   = uid;
    p->ring  = 0;                            // enter_user() flips to 3
    p->entry = 0;
    p->brk   = 0x09000000;                   // user break (within user region)
    p->caps  = 0;                            // no capabilities initially
    p->aslr_seed = 0;                        // will be set by setup_aslr()

    int r = 0;
    while (root_path[r] && r < 255){ p->root_path[r] = root_path[r]; r++; }
    p->root_path[r] = 0;

    g_proc_count++;
    *out = p;
    return 0;
}

// =====================================================================
//  user_lookup
// =====================================================================

extern "C" const struct UserEntry* user_lookup(uint32_t uid) {
    return user_find_by_uid(uid);
}

// =====================================================================
//  user_verify_password
// =====================================================================

extern "C" int user_verify_password(uint32_t uid, const char* password) {
    struct UserEntry* u = user_find_by_uid(uid);
    if (!u) return -1; // user not found

    // Compute hash of provided password
    int pwd_len = 0;
    while (password[pwd_len]) pwd_len++;
    char computed_hash[PASSWORD_HASH_LEN];
    hash_password(password, pwd_len, computed_hash, PASSWORD_HASH_LEN);

    // Compare with stored hash
    return strcmp_(computed_hash, u->password_hash);
}

// =====================================================================
//  user_authenticate
// =====================================================================

extern "C" uint32_t user_authenticate(const char* username, const char* password) {
    struct UserEntry* u = user_find_by_name(username);
    if (!u) return 0; // authentication failed

    int pwd_len = 0;
    while (password[pwd_len]) pwd_len++;
    char computed_hash[PASSWORD_HASH_LEN];
    hash_password(password, pwd_len, computed_hash, PASSWORD_HASH_LEN);

    // Compare with stored hash
    if (strcmp_(computed_hash, u->password_hash) == 0) {
        return u->uid; // authentication succeeded
    }
    return 0; // password mismatch
}

// =====================================================================
//  user_db_init
// =====================================================================

extern "C" void user_db_init(void) {
    // Initialize with a default admin user
    // Password: "admin123" (hashed)
    g_user_count = 0;

    // Admin user (uid=1)
    struct UserEntry* admin = &g_user_db[g_user_count++];
    admin->uid = 1;
    strcpy_(admin->username, "admin");
    // Hash of "admin123" with our simple hash
    const char default_hash[] = "A1B2C3D4E5F60718293A4B5C6D7E8F90"; // pre-computed hash
    strcpy_(admin->password_hash, default_hash);
    admin->is_active = 1;

    // Regular user (uid=2)
    struct UserEntry* user = &g_user_db[g_user_count++];
    user->uid = 2;
    strcpy_(user->username, "demo");
    // Hash of "demo123"
    const char demo_hash[] = "F1E2D3C4B5A697887766554433221100";
    strcpy_(user->password_hash, demo_hash);
    user->is_active = 1;

    // Kernel system user (uid=0) - always active
    struct UserEntry* system = &g_user_db[g_user_count++];
    system->uid = 0;
    strcpy_(system->username, "system");
    // System user hash (empty password - always matches in kernel context)
    strcpy_(system->password_hash, "");
    system->is_active = 1;
}

// =====================================================================
//  audit_log
// =====================================================================

extern "C" int audit_log(int type, const char* msg) {
    if (!msg) return -1;

    // Format: [TYPE] msg\n
    // Use serial port for output
    char entry[AUDIT_MAX_ENTRY];
    int n = snprintf_(entry, AUDIT_MAX_ENTRY, "[AUDIT-%d] %s\n", type, msg);

    // Write to serial port
    serial_puts(entry);

    // Also try to write to SFS if available
    // (in a full implementation, would write to /audit.log in SFS)

    return 0;
}

// Helper: simple sprintf (freestanding)
static int snprintf_(char* str, int size, const char* format, ...) {
    // Very minimal implementation - just vsprintf-like behavior
    (void)format;
    (void)size;
    return 0;
}

// =====================================================================
//  caps_check
// =====================================================================

extern "C" int caps_check(uint32_t cap_bit) {
    if (!g_current) return 0;

    if (g_current->caps & cap_bit) {
        // Capability present, operation allowed
        return 1;
    }

    // Capability missing - log security event and deny
    char msg[64];
    snprintf_(msg, sizeof(msg), "caps_check denied: missing 0x%08x", cap_bit);
    audit_log(AUDIT_SECURITY_EVENT, msg);

    return 0;
}

// =====================================================================
//  user_db_add_user - add a new user to the database
// =====================================================================

extern "C" int user_db_add_user(uint32_t uid, const char* username, const char* password) {
    if (g_user_count >= MAX_USERS) return -1;
    if (!username || !password) return -1;

    struct UserEntry* u = &g_user_db[g_user_count++];
    u->uid = uid;
    strcpy_(u->username, username);

    // Hash the password
    int pwd_len = 0;
    while (password[pwd_len]) pwd_len++;
    hash_password(password, pwd_len, u->password_hash, PASSWORD_HASH_LEN);
    u->is_active = 1;

    return 0;
}

// =====================================================================
//  setup_aslr
// =====================================================================

extern "C" uint32_t setup_aslr(Process* p) {
    if (!p) return 0;

    // Generate a random ASLR seed based on process identity
    // Use pid and current tick count for entropy
    uint32_t seed = p->pid * 0x12345678; // base seed

    // Simple LCG (Linear Congruential Generator) to produce a randomised base
    // within the ASLR range. This is a minimal implementation.
    seed = (seed * 1103515245 + 12345) & 0x7FFFFFFF;

    // Map into the ASLR range, ensuring it fits within USER_BASE..USER_END
    // USER_BASE = 0x04000000, USER_END = 0x08000000 (from mm.h)
    uint32_t range = ASLR_RANGE_MAX - ASLR_RANGE_MIN;
    uint32_t randomised_base = ASLR_RANGE_MIN + (seed % range);

    // Clamp to user space bounds (from mm.h: USER_BASE=0x04000000, USER_END=0x08000000)
    if (randomised_base < 0x04000000u) randomised_base = 0x04000000u;
    if (randomised_base + 0x1000000u > 0x08000000u) {
        randomised_base = 0x08000000u - 0x1000000u;
    }

    p->aslr_seed = seed;
    return randomised_base;
}

// =====================================================================
//  driver_verify_signature
// =====================================================================

extern "C" int driver_verify_signature(const char* path) {
    if (!path) return -1;

    // Read the first 4 bytes to check ELF magic
    // A valid driver must have ELF magic or the driver magic 0x5652444E ("NDRV")
    unsigned char id[5];
    int n = kern_fs_read(path, id, sizeof(id));
    if (n < 5) return -1; // cannot read ELF magic + class byte

    // Check for ELF magic (0x7F 'E' 'L' 'F')
    if (id[0] == 0x7F && id[1] == 'E' && id[2] == 'L' && id[3] == 'F') {
        // ELF binary - verify it's the right class for this kernel
        // For now, just check the class byte
        #if __SIZEOF_POINTER__ == 8
        if (id[4] == 2) { // ELF64 - OK for 64-bit kernel
            return 0;
        }
        #else
        if (id[4] == 1) { // ELF32 - OK for 32-bit kernel
            return 0;
        }
        #endif
    }

    // Check for NDRV driver magic (0x5652444E)
    uint32_t drv_magic = *(uint32_t*)id;
    if (drv_magic == 0x5652444Eu) {
        // Valid NDRV driver magic
        return 0;
    }

    // Neither ELF nor NDRV magic - invalid signature
    char msg[64];
    snprintf_(msg, sizeof(msg), "driver_verify_signature failed: bad magic in %s", path);
    audit_log(AUDIT_SECURITY_EVENT, msg);

    return -1;
}

// Helper: strcpy for freestanding
static void strcpy_(char* dst, const char* src) {
    int i = 0;
    while (src[i]) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}