#ifndef PKGMGR_H
#define PKGMGR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =====================================================================
 *  pkgmgr.h - NexOS Package Manager (kernel-side)
 * ===================================================================== */

#define PKG_ID_MAX          64
#define PKG_NAME_MAX        64
#define PKG_VERSION_MAX     32
#define PKG_DESC_MAX        256
#define PKG_AUTHOR_MAX      64
#define PKG_LICENSE_MAX     32
#define PKG_URL_MAX         128
#define PKG_DEPS_MAX        16
#define PKG_CAPS_MAX        32
/* 256 was a 65 KiB per-manifest array (path[256] each) and, multiplied by the
 * installed table, a multi-megabyte .bss item in the 64-bit kernel.  See
 * pkgmgr.cpp MAX_INSTALLED for the size budget. */
#define PKG_FILES_MAX       32
#define PKG_MANIFEST_MAX    8192

/* ---- Capability flags ----------------------------------------------- */
#define PKG_CAP_FS_READ         0x00000001
#define PKG_CAP_FS_WRITE        0x00000002
#define PKG_CAP_FS_MKDIR        0x00000004
#define PKG_CAP_FS_REMOVE       0x00000008
#define PKG_CAP_NET_HTTP        0x00000010
#define PKG_CAP_NET_TCP         0x00000020
#define PKG_CAP_NET_UDP         0x00000040
#define PKG_CAP_GUI_WINDOW      0x00000100
#define PKG_CAP_GUI_NOTIF       0x00000200
#define PKG_CAP_CLIPBOARD_READ  0x00001000
#define PKG_CAP_CLIPBOARD_WRITE 0x00002000
#define PKG_CAP_AUDIO_PLAY      0x00010000
#define PKG_CAP_AUDIO_REC       0x00020000
#define PKG_CAP_HW_USB          0x00100000
#define PKG_CAP_HW_GPIO         0x00200000
#define PKG_CAP_SYS_EXEC        0x01000000
#define PKG_CAP_SYS_REBOOT      0x02000000
#define PKG_CAP_SYS_SHUTDOWN    0x04000000

/* ---- Permission levels ---------------------------------------------- */
typedef enum {
    PKG_PERM_DENY    = 0,
    PKG_PERM_PROMPT  = 1,   /* ask user at runtime */
    PKG_PERM_ALLOW   = 2,   /* granted in manifest */
} PkgPermission;

/* ---- Manifest structures (mirror manifest.json) --------------------- */

typedef struct {
    char id[PKG_ID_MAX];
    char name[PKG_NAME_MAX];
    char version[PKG_VERSION_MAX];
    char description[PKG_DESC_MAX];
    char author[PKG_AUTHOR_MAX];
    char license[PKG_LICENSE_MAX];
    char url[PKG_URL_MAX];
    int format_version;
    char runtime[32];          /* "miniCLR", "native" */
    char arch[16];             /* "x86_64", "i386" */
    char min_os_version[16];

    uint32_t capabilities;

    /* permissions: key=path, value=PkgPermission */
    struct {
        char key[64];
        PkgPermission value;
    } permissions[16];
    int perm_count;

    /* dependencies */
    struct {
        char id[PKG_ID_MAX];
        char version[PKG_VERSION_MAX];  /* semver range */
        int optional;
    } deps[PKG_DEPS_MAX];
    int dep_count;

    /* desktop entry */
    struct {
        char categories[128];
        char mime_types[128];
        char icon[64];
        int startup_notify;
    } desktop;

    /* sandbox */
    struct {
        char type[32];         /* "clr_slot", "native" */
        int max_heap_mb;
        int max_windows;
        int network_isolated;
    } sandbox;

    /* file list (from package) */
    struct {
        char path[256];
        uint32_t size;
        uint32_t offset;       /* in package file */
    } files[PKG_FILES_MAX];
    int file_count;

    /* signature */
    char signature[128];       /* base64 Ed25519 */
} PkgManifest;

/* ---- Installed package info ----------------------------------------- */

typedef struct {
    PkgManifest manifest;
    char install_path[256];    /* where package was extracted */
    uint32_t install_time;
    int active;                /* 1 if currently loaded */
    int clr_slot;              /* for managed apps */
} PkgInstalled;

/* ---- Repository index ----------------------------------------------- */

typedef struct {
    char repo_url[256];
    uint32_t last_sync;
    struct {
        char id[PKG_ID_MAX];
        struct {
            char version[PKG_VERSION_MAX];
            char url[256];
            char sha256[64];
            uint32_t size;
        } versions[16];
        int version_count;
    } packages[64];
    int package_count;
} PkgRepoIndex;

/* ---- Public API ----------------------------------------------------- */

/* Initialize package manager (scans MKFS for installed packages) */
int pkgmgr_init(void);

/* Install package from .nxpkg file on disk (fs_type: 0=MKFS, 1=SFS, 2=FAT) */
int pkgmgr_install(const char* pkg_path, int fs_type);

/* Uninstall package by ID */
int pkgmgr_uninstall(const char* pkg_id);

/* List installed packages (fills buffer with JSON array) */
int pkgmgr_list(char* buf, int bufsize);

/* Get installed package info (fills buffer with JSON) */
int pkgmgr_info(const char* pkg_id, char* buf, int bufsize);

/* Get package manifest (for running apps) */
int pkgmgr_get_manifest(const char* pkg_id, PkgManifest* out);

/* Verify package signature (returns 0 if valid) */
int pkgmgr_verify(const char* pkg_path);

/* Check for updates (requires network) */
int pkgmgr_check_updates(char* buf, int bufsize);

/* Apply update for package */
int pkgmgr_update(const char* pkg_id);

/* Resolve dependencies for package (returns ordered list of IDs) */
int pkgmgr_resolve_deps(const char* pkg_id, char* out_ids[], int max);

/* Load package into memory (for execution) - returns CLR slot or native handle */
int pkgmgr_load(const char* pkg_id);

/* Unload package */
int pkgmgr_unload(const char* pkg_id);

/* Get repository index */
int pkgmgr_get_repo(PkgRepoIndex* out);

/* Sync repository from remote */
int pkgmgr_sync_repo(void);

/* Search packages (name/description) */
int pkgmgr_search(const char* query, char* buf, int bufsize);

/* Permission check for running package */
int pkgmgr_check_perm(const char* pkg_id, uint32_t capability);

/* Grant/revoke runtime permission */
int pkgmgr_set_perm(const char* pkg_id, const char* perm_key, PkgPermission value);

/* ---- Callback for file I/O (set by kernel) -------------------------- */

typedef int (*pkg_read_fn)(int fs_type, const char* name, uint8_t* buf, int bufsize);
typedef int (*pkg_write_fn)(int fs_type, const char* name, const uint8_t* buf, int size);

void pkgmgr_set_io(pkg_read_fn read, pkg_write_fn write);

#ifdef __cplusplus
}
#endif

#endif /* PKGMGR_H */