/* =====================================================================
 *  pkgmgr.cpp - NexOS Package Manager Implementation
 * ===================================================================== */

#include "pkgmgr.h"

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>   /* snprintf() -- provided by font_kernel_shim.cpp */

/* ---- Kernel imports ------------------------------------------------- */
/* memcpy/memset come from <string.h> (size_t prototypes); re-declaring them
 * with `unsigned int` made every call ambiguous under gcc 16.
 * kmalloc/kfree are C symbols in kernel64.cpp. */
extern "C" void* kmalloc(unsigned int size);
extern "C" void  kfree(void* ptr);

/* ---- Constants ------------------------------------------------------ */
/* Size budget: this TU is linked into the 64-bit kernel, whose whole image
 * (code+rodata+data+bss) must stay below HEAP_START.  PkgManifest carries a
 * path[256] per file entry, so the original 64 packages x 256 files was a
 * 4.6 MiB .bss array on its own -- larger than the entire rest of the kernel.
 * 16 packages x 32 files keeps the feature and costs ~200 KiB. */
#define MAX_INSTALLED       16
#define MAX_REPO_PACKAGES   16
#define PKG_STAGING_MAX     (1024 * 1024)  /* 1MB staging buffer */

/* ---- Internal structures -------------------------------------------- */

struct PkgFileEntry {
    char name[256];
    uint32_t offset;
    uint32_t size;
    uint32_t crc32;
};

struct PkgHeader {
    char magic[8];           /* "NEXPKG\0" */
    uint32_t version;        /* 2 */
    uint32_t manifest_offset;
    uint32_t manifest_size;
    uint32_t file_table_offset;
    uint32_t file_table_count;
    uint32_t data_offset;
    uint32_t flags;
    char reserved[24];
};

static PkgInstalled g_installed[MAX_INSTALLED];
static int g_installed_count = 0;

static PkgRepoIndex g_repo;
static int g_repo_loaded = 0;

static pkg_read_fn g_read_file = NULL;
static pkg_write_fn g_write_file = NULL;

static char g_mkfs_root[256] = "/";  /* MKFS mount point */

/* ---- Helpers -------------------------------------------------------- */

static uint32_t crc32(const uint8_t* data, int len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (int i = 0; i < len; i++) {
        crc ^= data[i];
        for (int k = 0; k < 8; k++) {
            crc = (crc & 1) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static int read_pkg_file(int fs_type, const char* path, uint8_t* buf, int bufsize) {
    if (g_read_file) return g_read_file(fs_type, path, buf, bufsize);
    return -1;
}

static int write_pkg_file(int fs_type, const char* path, const uint8_t* buf, int size) {
    if (g_write_file) return g_write_file(fs_type, path, buf, size);
    return -1;
}

static int json_get_string(const char* json, const char* key, char* out, int maxlen) {
    /* Simple JSON string extraction: "key":"value" */
    char search[128];
    int n = snprintf(search, sizeof(search), "\"%s\":\"", key);
    const char* p = strstr(json, search);
    if (!p) return -1;
    p += n;
    const char* end = strchr(p, '"');
    if (!end) return -1;
    int len = end - p;
    if (len >= maxlen) len = maxlen - 1;
    memcpy(out, p, len);
    out[len] = 0;
    return 0;
}

static int json_get_int(const char* json, const char* key, int* out) {
    char search[128];
    int n = snprintf(search, sizeof(search), "\"%s\":", key);
    const char* p = strstr(json, search);
    if (!p) return -1;
    p += n;
    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
    int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    int val = 0;
    while (*p >= '0' && *p <= '9') { val = val * 10 + (*p - '0'); p++; }
    *out = neg ? -val : val;
    return 0;
}

static int parse_manifest(const char* json, PkgManifest* m) {
    if (!json || !m) return -1;
    memset(m, 0, sizeof(*m));

    json_get_string(json, "id", m->id, sizeof(m->id));
    json_get_string(json, "name", m->name, sizeof(m->name));
    json_get_string(json, "version", m->version, sizeof(m->version));
    json_get_string(json, "description", m->description, sizeof(m->description));
    json_get_string(json, "author", m->author, sizeof(m->author));
    json_get_string(json, "license", m->license, sizeof(m->license));
    json_get_string(json, "url", m->url, sizeof(m->url));
    json_get_string(json, "runtime", m->runtime, sizeof(m->runtime));
    json_get_string(json, "arch", m->arch, sizeof(m->arch));
    json_get_string(json, "min_os_version", m->min_os_version, sizeof(m->min_os_version));

    int caps = 0;
    json_get_int(json, "capabilities", &caps);
    m->capabilities = (uint32_t)caps;

    /* Parse dependencies array - simplified */
    const char* deps_start = strstr(json, "\"deps\":");
    if (deps_start) {
        deps_start = strchr(deps_start, '[');
        if (deps_start) {
            deps_start++;
            m->dep_count = 0;
            while (*deps_start && *deps_start != ']' && m->dep_count < PKG_DEPS_MAX) {
                deps_start = strchr(deps_start, '{');
                if (!deps_start) break;
                char dep_json[512];
                const char* dep_end = strchr(deps_start, '}');
                if (!dep_end) break;
                int len = dep_end - deps_start + 1;
                if (len < 512) {
                    memcpy(dep_json, deps_start, len);
                    dep_json[len] = 0;
                    json_get_string(dep_json, "id", m->deps[m->dep_count].id, sizeof(m->deps[0].id));
                    json_get_string(dep_json, "version", m->deps[m->dep_count].version, sizeof(m->deps[0].version));
                    int opt = 0;
                    json_get_int(dep_json, "optional", &opt);
                    m->deps[m->dep_count].optional = opt;
                    m->dep_count++;
                }
                deps_start = dep_end + 1;
            }
        }
    }

    /* Desktop entry */
    json_get_string(json, "categories", m->desktop.categories, sizeof(m->desktop.categories));
    json_get_string(json, "mime_types", m->desktop.mime_types, sizeof(m->desktop.mime_types));
    json_get_string(json, "icon", m->desktop.icon, sizeof(m->desktop.icon));
    json_get_int(json, "startup_notify", &m->desktop.startup_notify);

    /* Sandbox */
    json_get_string(json, "type", m->sandbox.type, sizeof(m->sandbox.type));
    json_get_int(json, "max_heap_mb", &m->sandbox.max_heap_mb);
    json_get_int(json, "max_windows", &m->sandbox.max_windows);
    json_get_int(json, "network_isolated", &m->sandbox.network_isolated);

    /* Signature */
    json_get_string(json, "signature", m->signature, sizeof(m->signature));

    return 0;
}

/* ---- Installed package DB ------------------------------------------- */

static int save_installed_db(void) {
    /* Serialize installed packages to MKFS file */
    if (!g_write_file) return -1;

    /* Build JSON array */
    uint8_t* buf = (uint8_t*)kmalloc(65536);
    if (!buf) return -2;

    int pos = 0;
    buf[pos++] = '[';
    for (int i = 0; i < g_installed_count; i++) {
        if (i > 0) buf[pos++] = ',';
        PkgManifest* m = &g_installed[i].manifest;
        pos += snprintf((char*)buf + pos, 65536 - pos,
            "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"%s\",\"install_time\":%u,\"clr_slot\":%d}",
            m->id, m->name, m->version, g_installed[i].install_time, g_installed[i].clr_slot);
    }
    buf[pos++] = ']';
    buf[pos] = 0;

    int res = write_pkg_file(0, "pkgdb.json", buf, pos);
    kfree(buf);
    return res >= 0 ? 0 : -3;
}

static int load_installed_db(void) {
    if (!g_read_file) return -1;

    uint8_t* buf = (uint8_t*)kmalloc(65536);
    if (!buf) return -2;

    int len = read_pkg_file(0, "pkgdb.json", buf, 65535);
    if (len <= 0) { kfree(buf); return 0; }  /* No DB yet */
    buf[len] = 0;

    /* Very simple JSON parsing for our format */
    const char* p = (const char*)buf;
    g_installed_count = 0;

    while (*p && g_installed_count < MAX_INSTALLED) {
        p = strchr(p, '{');
        if (!p) break;
        const char* end = strchr(p, '}');
        if (!end) break;
        int obj_len = end - p + 1;
        char obj[2048];
        if (obj_len >= 2048) { p = end + 1; continue; }
        memcpy(obj, p, obj_len);
        obj[obj_len] = 0;

        char id[PKG_ID_MAX], name[PKG_NAME_MAX], version[PKG_VERSION_MAX];
        uint32_t install_time = 0;
        int clr_slot = -1;
        json_get_string(obj, "id", id, sizeof(id));
        json_get_string(obj, "name", name, sizeof(name));
        json_get_string(obj, "version", version, sizeof(version));
        json_get_int(obj, "install_time", (int*)&install_time);
        json_get_int(obj, "clr_slot", &clr_slot);

        if (id[0]) {
            PkgInstalled* pi = &g_installed[g_installed_count++];
            pi->install_time = install_time;
            pi->clr_slot = clr_slot;
            pi->active = 0;
            /* Manifest will be loaded on demand from package */
            strncpy(pi->manifest.id, id, sizeof(pi->manifest.id));
            strncpy(pi->manifest.name, name, sizeof(pi->manifest.name));
            strncpy(pi->manifest.version, version, sizeof(pi->manifest.version));
        }
        p = end + 1;
    }

    kfree(buf);
    return 0;
}

/* ---- Public API ----------------------------------------------------- */

int pkgmgr_init(void) {
    if (g_installed_count > 0) return 0;
    load_installed_db();
    return 0;
}

void pkgmgr_set_io(pkg_read_fn read, pkg_write_fn write) {
    g_read_file = read;
    g_write_file = write;
}

int pkgmgr_install(const char* pkg_path, int fs_type) {
    if (!pkg_path || !g_read_file || !g_write_file) return -1;

    /* Read package header */
    uint8_t hdr_buf[sizeof(PkgHeader)];
    int r = read_pkg_file(fs_type, pkg_path, hdr_buf, sizeof(hdr_buf));
    if (r != sizeof(hdr_buf)) return -2;

    PkgHeader* hdr = (PkgHeader*)hdr_buf;
    if (memcmp(hdr->magic, "NEXPKG\0", 7) != 0) return -3;
    if (hdr->version != 2) return -4;

    /* Read manifest */
    uint8_t* manifest_buf = (uint8_t*)kmalloc(hdr->manifest_size + 1);
    if (!manifest_buf) return -5;

    r = read_pkg_file(fs_type, pkg_path, manifest_buf, hdr->manifest_size);
    /* Need to seek to manifest_offset - simplified, assume at start for now */
    if (r != (int)hdr->manifest_size) { kfree(manifest_buf); return -6; }
    manifest_buf[hdr->manifest_size] = 0;

    /* Parse manifest */
    PkgManifest manifest;
    if (parse_manifest((char*)manifest_buf, &manifest) != 0) { kfree(manifest_buf); return -7; }
    kfree(manifest_buf);

    /* Check if already installed */
    for (int i = 0; i < g_installed_count; i++) {
        if (strcmp(g_installed[i].manifest.id, manifest.id) == 0) {
            /* Update existing */
            g_installed[i].manifest = manifest;
            g_installed[i].install_time = 0;  /* would use RTC */
            return save_installed_db();
        }
    }

    /* Add new */
    if (g_installed_count >= MAX_INSTALLED) return -8;

    PkgInstalled* pi = &g_installed[g_installed_count++];
    pi->manifest = manifest;
    pi->install_time = 0;
    pi->active = 0;
    pi->clr_slot = -1;
    snprintf(pi->install_path, sizeof(pi->install_path), "%s", pkg_path);

    return save_installed_db();
}

int pkgmgr_uninstall(const char* pkg_id) {
    if (!pkg_id) return -1;

    for (int i = 0; i < g_installed_count; i++) {
        if (strcmp(g_installed[i].manifest.id, pkg_id) == 0) {
            /* Remove from array */
            for (int j = i; j < g_installed_count - 1; j++) {
                g_installed[j] = g_installed[j + 1];
            }
            g_installed_count--;
            return save_installed_db();
        }
    }
    return -2;  /* not found */
}

int pkgmgr_list(char* buf, int bufsize) {
    if (!buf || bufsize <= 0) return -1;

    int pos = 0;
    buf[pos++] = '[';
    for (int i = 0; i < g_installed_count; i++) {
        if (i > 0 && pos + 1 < bufsize) buf[pos++] = ',';
        PkgManifest* m = &g_installed[i].manifest;
        int n = snprintf(buf + pos, bufsize - pos,
            "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"%s\",\"active\":%d}",
            m->id, m->name, m->version, g_installed[i].active);
        if (n >= bufsize - pos) break;
        pos += n;
    }
    if (pos + 1 < bufsize) buf[pos++] = ']';
    buf[pos] = 0;
    return pos;
}

int pkgmgr_info(const char* pkg_id, char* buf, int bufsize) {
    if (!pkg_id || !buf || bufsize <= 0) return -1;

    for (int i = 0; i < g_installed_count; i++) {
        if (strcmp(g_installed[i].manifest.id, pkg_id) == 0) {
            PkgManifest* m = &g_installed[i].manifest;
            int n = snprintf(buf, bufsize,
                "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"%s\",\"description\":\"%s\","
                "\"author\":\"%s\",\"license\":\"%s\",\"capabilities\":%u,"
                "\"install_time\":%u,\"active\":%d,\"clr_slot\":%d}",
                m->id, m->name, m->version, m->description,
                m->author, m->license, m->capabilities,
                g_installed[i].install_time, g_installed[i].active, g_installed[i].clr_slot);
            return n;
        }
    }
    return -2;
}

int pkgmgr_get_manifest(const char* pkg_id, PkgManifest* out) {
    if (!pkg_id || !out) return -1;

    for (int i = 0; i < g_installed_count; i++) {
        if (strcmp(g_installed[i].manifest.id, pkg_id) == 0) {
            *out = g_installed[i].manifest;
            return 0;
        }
    }
    return -2;
}

int pkgmgr_verify(const char* pkg_path) {
    /* TODO: Ed25519 signature verification */
    return 0;
}

int pkgmgr_check_updates(char* buf, int bufsize) {
    /* Would query repo index via HTTP */
    if (!buf || bufsize <= 0) return -1;
    buf[0] = '['; buf[1] = ']'; buf[2] = 0;
    return 2;
}

int pkgmgr_update(const char* pkg_id) {
    return -1;  /* not implemented */
}

int pkgmgr_resolve_deps(const char* pkg_id, char* out_ids[], int max) {
    if (!pkg_id || !out_ids || max <= 0) return -1;

    PkgManifest m;
    if (pkgmgr_get_manifest(pkg_id, &m) != 0) return -2;

    int count = 0;
    for (int i = 0; i < m.dep_count && count < max; i++) {
        if (!m.deps[i].optional) {
            out_ids[count++] = (char*)m.deps[i].id;
        }
    }
    return count;
}

int pkgmgr_load(const char* pkg_id) {
    if (!pkg_id) return -1;

    for (int i = 0; i < g_installed_count; i++) {
        if (strcmp(g_installed[i].manifest.id, pkg_id) == 0) {
            if (g_installed[i].active) return g_installed[i].clr_slot;

            /* For managed apps, allocate CLR slot */
            if (strcmp(g_installed[i].manifest.runtime, "miniCLR") == 0) {
                /* This would call CLR host to load the .mex */
                /* extern int clr_load_app(int slot, const char* mex_name); */
                int slot = 1;  /* placeholder */
                g_installed[i].clr_slot = slot;
                g_installed[i].active = 1;
                return slot;
            }
            return 0;
        }
    }
    return -2;
}

int pkgmgr_unload(const char* pkg_id) {
    if (!pkg_id) return -1;

    for (int i = 0; i < g_installed_count; i++) {
        if (strcmp(g_installed[i].manifest.id, pkg_id) == 0) {
            if (g_installed[i].clr_slot >= 0) {
                /* extern void clr_unload_app(int slot); */
            }
            g_installed[i].active = 0;
            g_installed[i].clr_slot = -1;
            return 0;
        }
    }
    return -2;
}

int pkgmgr_get_repo(PkgRepoIndex* out) {
    if (!out) return -1;
    if (!g_repo_loaded) {
        /* Load from MKFS */
        uint8_t* buf = (uint8_t*)kmalloc(65536);
        if (buf && g_read_file) {
            int len = read_pkg_file(0, "repo.idx", buf, 65535);
            if (len > 0) {
                buf[len] = 0;
                /* parse repo index */
            }
            kfree(buf);
        }
    }
    *out = g_repo;
    return 0;
}

int pkgmgr_sync_repo(void) {
    return -1;  /* needs HTTP */
}

int pkgmgr_search(const char* query, char* buf, int bufsize) {
    if (!query || !buf || bufsize <= 0) return -1;

    int pos = 0;
    buf[pos++] = '[';
    for (int i = 0; i < g_installed_count; i++) {
        PkgManifest* m = &g_installed[i].manifest;
        if (strstr(m->name, query) || strstr(m->description, query) || strstr(m->id, query)) {
            if (pos > 1) buf[pos++] = ',';
            pos += snprintf(buf + pos, bufsize - pos,
                "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"%s\"}",
                m->id, m->name, m->version);
        }
    }
    buf[pos++] = ']';
    buf[pos] = 0;
    return pos;
}

int pkgmgr_check_perm(const char* pkg_id, uint32_t capability) {
    if (!pkg_id) return 0;
    PkgManifest m;
    if (pkgmgr_get_manifest(pkg_id, &m) != 0) return 0;
    return (m.capabilities & capability) ? 1 : 0;
}

int pkgmgr_set_perm(const char* pkg_id, const char* perm_key, PkgPermission value) {
    /* Update permission in manifest and save */
    return -1;  /* not implemented */
}