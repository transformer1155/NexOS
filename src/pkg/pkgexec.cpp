// =====================================================================
//  pkgexec.cpp -- package execution layer (P1a)
// ---------------------------------------------------------------------
//  See pkgexec.h for the contract.  Design rules honoured here:
//
//  * NO duplication of Stage 22 assets: the int 0x80 gate, Sys64Regs,
//    core syscall numbers (1/4/20), the probe path (cmd_probe64) and
//    the per-process spaces stay in user64.cpp/entry64.asm.  This file
//    only adds the PACKAGE layer on top (channel M-014..M-019).
//  * Freestanding: no libc.  Tiny local string helpers, serial via the
//    kernel's serial_puts.
//  * Every user-pointer is range-checked against the 2 MiB user window
//    before dereference (the page-walk equivalent of user_range_mapped
//    is pending its export by Stage 22, see M-020; until then the
//    synchronous model guarantees only ONE package CR3 is current and
//    the buffer length is capped at one page, mirroring SYS_WRITE).
//  * The registry is data, not code: packages.man is GENERATED from
//    packages/*/manifest.json, so the manifest tree stays the single
//    source of truth (docs/PACKAGE_REFACTOR_PLAN.md section 3).
// =====================================================================
#include "pkgexec.h"
#include "nexos/abi_v1.h"

extern "C" void serial_puts(const char* s);
extern "C" void serial_puts_dec(int v);
extern "C" int  kern_fs_read(const char* name, unsigned char* buf, int bufsize);
extern "C" void cmd_probe64(const char* name);   // Stage 22 probe path

// ---------------------------------------------------------------------
//  Local helpers (no libc in the kernel)
// ---------------------------------------------------------------------
namespace {

inline unsigned long px_strlen(const char* s){ unsigned long n = 0; while (s[n]) n++; return n; }
inline void   px_copy(char* d, const char* s, unsigned long cap){
    unsigned long i = 0;
    for (; i + 1 < cap && s[i]; i++) d[i] = s[i];
    d[i] = 0;
}
inline int px_eq(const char* a, const char* b){
    while (*a && *a == *b){ a++; b++; }
    return *a == *b;
}

void px_puts(const char* s){ serial_puts(s); }
void px_putdec(unsigned long v){ serial_puts_dec(v); }

// Capability NAME -> NEX_CAP_* bit (single table; manifest lists names).
struct CapName { const char* name; uint32_t bit; };
const CapName g_caps[] = {
    { "GUI_WINDOW",   NEX_CAP_GUI_WINDOW },
    { "FS_READ",      NEX_CAP_FS_READ },
    { "FS_WRITE",     NEX_CAP_FS_WRITE },
    { "FS_LIST",      NEX_CAP_FS_LIST },
    { "FS_MKDIR",     NEX_CAP_FS_MKDIR },
    { "FS_REMOVE",    NEX_CAP_FS_REMOVE },
    { "NET_HTTP",     NEX_CAP_NET_HTTP },
    { "NET_TCP",      NEX_CAP_NET_TCP },
    { "NET_UDP",      NEX_CAP_NET_UDP },
    { "AUDIO_PLAY",   NEX_CAP_AUDIO_PLAY },
    { "IPC_SHM",      NEX_CAP_IPC_SHM },
    { "PKG_LIST",     NEX_CAP_PKG_LIST },
    { "PKG_LAUNCH",   NEX_CAP_PKG_LAUNCH },
    { "PKG_INSTALL",  NEX_CAP_PKG_INSTALL },
    { "PKG_REMOVE",   NEX_CAP_PKG_REMOVE },
    { "EV_INPUT",     NEX_CAP_EV_INPUT },
};

uint32_t caps_from_names(const char* csv){
    uint32_t bits = 0;
    const char* p = csv;
    while (*p){
        char tok[32]; unsigned long n = 0;
        while (*p && *p != ',' && n + 1 < sizeof(tok)) tok[n++] = *p++;
        tok[n] = 0;
        for (const CapName& c : g_caps)
            if (px_eq(tok, c.name)) bits |= c.bit;
        if (*p == ',') p++;
    }
    return bits;
}

uint32_t runtime_bits(const char* r){
    if (px_eq(r, "managed")) return NEX_RUNTIME_MANAGED;
    if (px_eq(r, "native"))  return NEX_RUNTIME_NATIVE;
    if (px_eq(r, "service")) return NEX_RUNTIME_SERVICE;
    return 0;
}

// ---------------------------------------------------------------------
//  Registry (parsed from sfs_files/packages.man at boot)
// ---------------------------------------------------------------------
struct PkgRow {
    char     id[PKGEXEC_ID_MAX];
    char     name[PKGEXEC_NAME_MAX];
    char     entry[PKGEXEC_ENTRY_MAX];
    uint32_t caps;
    uint32_t runtime;
};
PkgRow  g_reg[PKGEXEC_MAX_PACKAGES];
int     g_reg_n     = 0;
int     g_reg_ready = 0;
PkgRow* g_current   = nullptr;   // synchronous model: at most one package runs

const uint64_t USER_BASE64 = 0x8000000000ull;
const uint64_t USER_LIMIT64 = 0x8000200000ull;

} // anonymous namespace

// ---------------------------------------------------------------------
//  Boot-time registry load
// ---------------------------------------------------------------------
extern "C" void pkgexec_init(void){
    if (g_reg_ready) return;
    g_reg_ready = 1;

    static unsigned char buf[4096];
    int n = kern_fs_read("packages.man", buf, (int)sizeof(buf) - 1);
    if (n <= 0){
        px_puts("[K64-PKEXEC] registry: packages.man not found in SFS"
                " (package layer idle)\n");
        return;
    }
    buf[n] = 0;

    char line[256];
    int  li = 0;
    for (int i = 0; i <= n && g_reg_n < PKGEXEC_MAX_PACKAGES; i++){
        char c = (i < n) ? (char)buf[i] : '\n';
        if (c == '\n' || c == '\r'){
            line[li] = 0;
            li = 0;
            if (!line[0] || line[0] == '#') continue;
            // id | runtime | entry | caps | name
            char f[5][80] = {{0}};
            int fi = 0, fj = 0;
            for (char* p = line; *p && fi < 5; p++){
                if (*p == '|'){
                    if (fi < 4){ f[fi][fj] = 0; fi++; fj = 0; }
                    else break;               //失控保护: 5 fields max
                }
                else if (fj < 79) f[fi][fj++] = *p;
            }
            f[fi][fj] = 0;
            if (fi < 4 || !f[0][0]) continue;
            PkgRow& r = g_reg[g_reg_n];
            px_copy(r.id,     f[0], sizeof(r.id));
            px_copy(r.entry,  f[2], sizeof(r.entry));
            px_copy(r.name,   f[4][0] ? f[4] : f[0], sizeof(r.name));
            r.caps    = caps_from_names(f[3]);
            r.runtime = runtime_bits(f[1]);
            g_reg_n++;
        } else if (li < (int)sizeof(line) - 1){
            line[li++] = c;
        }
    }

    px_puts("[K64-PKEXEC] registry: ");
    px_putdec((unsigned long)g_reg_n);
    px_puts(" package(s):");
    for (int i = 0; i < g_reg_n; i++){
        px_puts(" ");
        px_puts(g_reg[i].id);
    }
    px_puts("\n");
}

int pkgexec_count(void){ return g_reg_n; }

int pkgexec_list(PkgExecInfo* out, int max){
    if (!out || max <= 0) return 0;
    int k = 0;
    for (int i = 0; i < g_reg_n && k < max; i++){
        PkgExecInfo& o = out[k];
        px_copy(o.id,    g_reg[i].id,    sizeof(o.id));
        px_copy(o.name,  g_reg[i].name,  sizeof(o.name));
        px_copy(o.entry, g_reg[i].entry, sizeof(o.entry));
        o.caps    = g_reg[i].caps;
        o.runtime = g_reg[i].runtime;
        o.boot    = 0;   // boot flag lands with the boot-set wiring (P2)
        k++;
    }
    return k;
}

int pkgexec_find(const char* id, PkgExecInfo* out){
    for (int i = 0; i < g_reg_n; i++){
        if (px_eq(id, g_reg[i].id)){
            if (out){
                px_copy(out->id,    g_reg[i].id,    sizeof(out->id));
                px_copy(out->name,  g_reg[i].name,  sizeof(out->name));
                px_copy(out->entry, g_reg[i].entry, sizeof(out->entry));
                out->caps    = g_reg[i].caps;
                out->runtime = g_reg[i].runtime;
                out->boot    = 0;
            }
            return 0;
        }
    }
    return -1;
}

// ---------------------------------------------------------------------
//  Synchronous run (no scheduler yet - shell command path only)
// ---------------------------------------------------------------------
extern "C" long pkgexec_run(const char* id){
    if (!id || !id[0]) return -(long)NEX_EINVAL;
    PkgRow* p = nullptr;
    for (int i = 0; i < g_reg_n; i++)
        if (px_eq(id, g_reg[i].id)){ p = &g_reg[i]; break; }
    if (!p) return -(long)NEX_ENOENT;

    if (p->runtime != NEX_RUNTIME_NATIVE){
        px_puts("[K64-PKEXEC] ");
        px_puts(p->id);
        px_puts(" runtime not executable in P1a"
                " (managed/service land with the CLR bridge)\n");
        return -(long)NEX_ENOSYS;
    }

    px_puts("[K64-PKEXEC] run ");
    px_puts(p->id);
    px_puts(" entry=");
    px_puts(p->entry);
    px_puts(" caps=0x");
    // tiny hex printer (avoids pulling in the kernel's hex helpers)
    char hx[9];
    for (int i = 0; i < 8; i++){
        unsigned nib = (unsigned)((p->caps >> ((7 - i) * 4)) & 0xF);
        hx[i] = (char)(nib < 10 ? '0' + nib : 'A' + nib - 10);
    }
    hx[8] = 0;
    px_puts(hx);
    px_puts("\n");

    // Interim: reuse the Stage 22 probe path verbatim (gate, mapping,
    // unwind).  A clean user64_run_blob() export with an exit code is
    // requested in channel M-020; until then rc stays unavailable and
    // the payload's own serial markers are the assertion surface.
    g_current = p;
    cmd_probe64(p->entry);
    g_current = nullptr;
    return -1;                                // rc unknown (interim)
}

// ---------------------------------------------------------------------
//  0x0100 package syscall segment (called from sys64_dispatch)
// ---------------------------------------------------------------------
extern "C" int64_t pkg_syscall(uint64_t nr, uint64_t a0, uint64_t a1,
                               uint64_t /*a2*/){
    // No package context -> the request cannot be attributed to a
    // manifest, so nothing in this segment may run.
    if (!g_current) return -(int64_t)NEX_EPERM;

    switch (nr){

    case NEX_SYS_PKG_LIST: {                  // 0x0170
        // a0 = user array of NexPkgInfo, a1 = max entries.
        if (!(g_current->caps & NEX_CAP_PKG_LIST)) return -(int64_t)NEX_EPERM;
        int max = (int)a1;
        if (max <= 0) return 0;
        if (max > 8) max = 8;                 //失控保护: one page of structs
        uint64_t lo = a0;
        uint64_t span = (uint64_t)max * sizeof(NexPkgInfo);
        if (lo < USER_BASE64 || span > 4096 || lo + span > USER_LIMIT64){
            px_puts("[K64-PKEXEC] pkg_list: bad user pointer refused\n");
            return -(int64_t)NEX_EFAULT;
        }
        NexPkgInfo* out = (NexPkgInfo*)(uintptr_t)lo;   // safe: current CR3 maps it
        int k = 0;
        for (int i = 0; i < g_reg_n && k < max; i++){
            NexPkgInfo& o = out[k];
            px_copy(o.id,      g_reg[i].id,    sizeof(o.id));
            px_copy(o.name,    g_reg[i].name,  sizeof(o.name));
            px_copy(o.version, "0.0.0",        sizeof(o.version));
            o.caps    = g_reg[i].caps;
            o.runtime = g_reg[i].runtime;
            o.flags   = 0;
            o.pad     = 0;
            k++;
        }
        return k;
    }

    case NEX_SYS_PKG_LAUNCH:                  // 0x0171
        // Launching a package FROM a package needs a scheduler (a second
        // space must stay resident while the launcher keeps running).
        // Shell-side launch (`pkg run`) exists now; ring-3 launch is P2.
        return -(int64_t)NEX_EAGAIN;

    // Window / surface / event calls: capability gate first, then the
    // display service lands here in P1b (gui_legacy extraction).
    case NEX_SYS_WIN_CREATE: case NEX_SYS_WIN_DESTROY:
    case NEX_SYS_WIN_SET_TITLE:
    case NEX_SYS_SURFACE_ATTACH: case NEX_SYS_SURFACE_COMMIT:
    case NEX_SYS_EV_POLL:
        if (!(g_current->caps & NEX_CAP_GUI_WINDOW) &&
            !(g_current->caps & NEX_CAP_EV_INPUT))
            return -(int64_t)NEX_EPERM;
        return -(int64_t)NEX_ENOSYS;          // P1b: display service

    default:
        return -(int64_t)NEX_ENOSYS;
    }
}
