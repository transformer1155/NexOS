/* =====================================================================
 *  font_config.cpp - Minimal fontconfig-like XML parser for NexOS
 * ===================================================================== */

#include "font_config.h"

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* ---- Kernel allocators ---------------------------------------------- */
/* memcpy/memset come from <string.h> (size_t prototypes); re-declaring them
 * with `unsigned int` made every call ambiguous under gcc 16.
 * kmalloc/kfree are C symbols in kernel64.cpp. */
extern "C" void* kmalloc(unsigned int size);
extern "C" void  kfree(void* ptr);

/* SFS bridge defined in font_kernel_shim.cpp (C linkage; it wraps
 * kern_fs_read and folds "/fonts/x" onto the SFS root entry "x"). */
extern "C" int gui_cb_read_file(int fs_type, const char* name,
                                uint8_t* buf, int bufsize);

/* ---- Constants ------------------------------------------------------ */
#define MAX_FONT_DIRS       16
#define MAX_ALIASES         32
#define MAX_MATCH_RULES     32
#define MAX_FAMILY_LEN      64

/* ---- Internal types ------------------------------------------------- */

struct FontDir {
    char path[256];
};

struct FontAlias {
    char family[MAX_FAMILY_LEN];
    char prefer[MAX_FAMILY_LEN];
    int binding;  /* 0=weak, 1=strong, 2=same */
};

struct MatchRule {
    /* Simplified: just store family pattern and edit properties */
    char target_family[MAX_FAMILY_LEN];
    int has_target;
    int edit_hinting;      /* -1=unset, 0=none, 1=slight, 2=medium, 3=full */
    int edit_rgba;         /* -1=unset, 0=none, 1=rgb, 2=bgr, 3=vrgb, 4=vbgr */
    int edit_lcdfilter;    /* -1=unset, 0=none, 1=default, 2=light, 3=legacy */
    int min_pixelsize;     /* for conditional rules */
    int max_pixelsize;
};

/* ---- Module state --------------------------------------------------- */

static FontDir g_dirs[MAX_FONT_DIRS];
static int g_dir_count = 0;

static FontAlias g_aliases[MAX_ALIASES];
static int g_alias_count = 0;

static MatchRule g_rules[MAX_MATCH_RULES];
static int g_rule_count = 0;

static int g_config_loaded = 0;

/* ---- Simple XML parser ---------------------------------------------- */

static const char* skip_ws(const char* p) {
    while (*p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

static const char* parse_tag(const char* p, char* tag, int maxlen) {
    p = skip_ws(p);
    if (*p != '<') return NULL;
    p++;
    if (*p == '/') return NULL;  /* closing tag */
    if (*p == '?' || *p == '!') return NULL;  /* XML decl / comment */

    int i = 0;
    while (*p && *p != '>' && *p != ' ' && *p != '/' && i < maxlen - 1) {
        tag[i++] = *p++;
    }
    tag[i] = 0;
    return p;
}

static const char* find_attr(const char* p, const char* name, char* out, int maxlen) {
    int nlen = strlen(name);
    while (*p && *p != '>') {
        p = skip_ws(p);
        if (strncmp(p, name, nlen) == 0 && p[nlen] == '=') {
            p += nlen + 1;
            if (*p == '"' || *p == '\'') {
                char quote = *p++;
                int i = 0;
                while (*p && *p != quote && i < maxlen - 1) out[i++] = *p++;
                out[i] = 0;
                return p;
            }
        }
        while (*p && *p != '>' && *p != ' ' && *p != '/') p++;
    }
    return NULL;
}

static int parse_int(const char* s, int def) {
    if (!s || !*s) return def;
    int v = 0, neg = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    return neg ? -v : v;
}

/* ---- Rule matching -------------------------------------------------- */

static int match_family(const char* rule_family, const char* font_family) {
    if (!rule_family[0]) return 1;  /* matches all */
    return strcasecmp(rule_family, font_family) == 0;
}

static int apply_rules(const char* family, int pixelsize,
                       int* hinting, int* rgba, int* lcdfilter) {
    for (int i = 0; i < g_rule_count; i++) {
        MatchRule* r = &g_rules[i];
        if (!match_family(r->target_family, family)) continue;
        if (r->min_pixelsize > 0 && pixelsize < r->min_pixelsize) continue;
        if (r->max_pixelsize > 0 && pixelsize > r->max_pixelsize) continue;

        if (r->edit_hinting >= 0 && hinting) *hinting = r->edit_hinting;
        if (r->edit_rgba >= 0 && rgba) *rgba = r->edit_rgba;
        if (r->edit_lcdfilter >= 0 && lcdfilter) *lcdfilter = r->edit_lcdfilter;
    }
    return 0;
}

/* ---- Public API ----------------------------------------------------- */

int font_config_load(const char* config_path) {
    if (!config_path) return -1;
    if (g_config_loaded) return 0;

    /* Read file via the kernel SFS bridge (declared at file scope). */
    int fs_type = 1;  /* SFS */
    if (strncmp(config_path, "/fonts/", 7) == 0) fs_type = 1;

    uint8_t* buf = (uint8_t*)kmalloc(65536);
    if (!buf) return -2;

    int len = gui_cb_read_file(fs_type, config_path, buf, 65535);
    if (len <= 0) { kfree(buf); return -3; }
    buf[len] = 0;

    const char* p = (const char*)buf;

    /* Simple state machine for XML parsing */
    while (*p) {
        p = skip_ws(p);
        if (*p != '<') { p++; continue; }

        char tag[64];
        const char* tag_start = p;
        p = parse_tag(p, tag, sizeof(tag));
        if (!p) { p = tag_start + 1; continue; }

        if (strcmp(tag, "dir") == 0) {
            /* <dir>/path</dir> */
            p = skip_ws(p);
            if (*p != '>') { while (*p && *p != '>') p++; }
            if (*p == '>') p++;
            const char* start = p;
            while (*p && *p != '<') p++;
            int n = p - start;
            if (n > 0 && g_dir_count < MAX_FONT_DIRS) {
                int copy = n < 255 ? n : 255;
                memcpy(g_dirs[g_dir_count].path, start, copy);
                g_dirs[g_dir_count].path[copy] = 0;
                g_dir_count++;
            }
        }
        else if (strcmp(tag, "alias") == 0) {
            /* <alias><family>x</family><prefer><family>y</family></prefer></alias> */
            char family[MAX_FAMILY_LEN] = {0};
            char prefer[MAX_FAMILY_LEN] = {0};
            int binding = 0;

            while (*p && strncmp(p, "</alias>", 8) != 0) {
                p = skip_ws(p);
                if (strncmp(p, "<family>", 8) == 0) {
                    p += 8;
                    const char* start = p;
                    while (*p && *p != '<') p++;
                    int n = p - start;
                    if (n > 0 && n < MAX_FAMILY_LEN) {
                        memcpy(family, start, n);
                        family[n] = 0;
                    }
                }
                else if (strncmp(p, "<prefer>", 8) == 0) {
                    p += 8;
                    /* nested family */
                    while (*p && strncmp(p, "</prefer>", 9) != 0) {
                        p = skip_ws(p);
                        if (strncmp(p, "<family>", 8) == 0) {
                            p += 8;
                            const char* start = p;
                            while (*p && *p != '<') p++;
                            int n = p - start;
                            if (n > 0 && n < MAX_FAMILY_LEN) {
                                memcpy(prefer, start, n);
                                prefer[n] = 0;
                            }
                        } else p++;
                    }
                }
                else if (strncmp(p, "<binding>", 9) == 0) {
                    p += 9;
                    const char* start = p;
                    while (*p && *p != '<') p++;
                    if (strncmp(start, "strong", 6) == 0) binding = 1;
                    else if (strncmp(start, "same", 4) == 0) binding = 2;
                }
                else p++;
            }
            if (family[0] && prefer[0] && g_alias_count < MAX_ALIASES) {
                strncpy(g_aliases[g_alias_count].family, family, MAX_FAMILY_LEN - 1);
                strncpy(g_aliases[g_alias_count].prefer, prefer, MAX_FAMILY_LEN - 1);
                g_aliases[g_alias_count].binding = binding;
                g_alias_count++;
            }
        }
        else if (strcmp(tag, "match") == 0) {
            /* <match target="font">...<edit name="hinting">...</edit></match> */
            char target[32] = {0};
            find_attr(p, "target", target, sizeof(target));

            MatchRule rule = {0};
            rule.edit_hinting = rule.edit_rgba = rule.edit_lcdfilter = -1;

            while (*p && strncmp(p, "</match>", 8) != 0) {
                p = skip_ws(p);
                if (strncmp(p, "<test", 5) == 0) {
                    char name[32], compare[16], qual[16];
                    find_attr(p, "name", name, sizeof(name));
                    find_attr(p, "compare", compare, sizeof(compare));
                    find_attr(p, "qual", qual, sizeof(qual));

                    /* find value */
                    const char* gt = strchr(p, '>');
                    if (gt) {
                        gt++;
                        const char* lt = strchr(gt, '<');
                        if (lt) {
                            int n = lt - gt;
                            char val[64] = {0};
                            if (n < 63) { memcpy(val, gt, n); val[n] = 0; }
                            if (strcmp(name, "pixelsize") == 0) {
                                int v = parse_int(val, 0);
                                if (strcmp(compare, "less_eq") == 0) rule.max_pixelsize = v;
                                else if (strcmp(compare, "more_eq") == 0) rule.min_pixelsize = v;
                            }
                        }
                    }
                }
                else if (strncmp(p, "<edit", 5) == 0) {
                    char name[32];
                    find_attr(p, "name", name, sizeof(name));

                    const char* gt = strchr(p, '>');
                    if (gt) {
                        gt++;
                        const char* lt = strchr(gt, '<');
                        if (lt) {
                            int n = lt - gt;
                            char val[64] = {0};
                            if (n < 63) { memcpy(val, gt, n); val[n] = 0; }

                            if (strcmp(name, "hintstyle") == 0) {
                                if (strcmp(val, "hintnone") == 0) rule.edit_hinting = 0;
                                else if (strcmp(val, "hintslight") == 0) rule.edit_hinting = 1;
                                else if (strcmp(val, "hintmedium") == 0) rule.edit_hinting = 2;
                                else if (strcmp(val, "hintfull") == 0) rule.edit_hinting = 3;
                            }
                            else if (strcmp(name, "rgba") == 0) {
                                if (strcmp(val, "rgb") == 0) rule.edit_rgba = 1;
                                else if (strcmp(val, "bgr") == 0) rule.edit_rgba = 2;
                                else if (strcmp(val, "vrgb") == 0) rule.edit_rgba = 3;
                                else if (strcmp(val, "vbgr") == 0) rule.edit_rgba = 4;
                            }
                            else if (strcmp(name, "lcdfilter") == 0) {
                                if (strcmp(val, "lcdnone") == 0) rule.edit_lcdfilter = 0;
                                else if (strcmp(val, "lcddefault") == 0) rule.edit_lcdfilter = 1;
                                else if (strcmp(val, "lcdlight") == 0) rule.edit_lcdfilter = 2;
                                else if (strcmp(val, "lcdlegacy") == 0) rule.edit_lcdfilter = 3;
                            }
                        }
                    }
                }
                else p++;
            }
            if (g_rule_count < MAX_MATCH_RULES) {
                g_rules[g_rule_count++] = rule;
            }
        }
        else p++;
    }

    kfree(buf);
    g_config_loaded = 1;
    return 0;
}

int font_config_get_dirs(char* buf, int bufsize) {
    if (!buf || bufsize <= 0) return -1;
    buf[0] = 0;
    int pos = 0;
    for (int i = 0; i < g_dir_count; i++) {
        int n = strlen(g_dirs[i].path);
        if (pos + n + 1 >= bufsize) break;
        memcpy(buf + pos, g_dirs[i].path, n);
        pos += n;
        buf[pos++] = '\n';
    }
    buf[pos] = 0;
    return pos;
}

int font_config_resolve_alias(const char* family, char* out, int maxlen) {
    if (!family || !out) return -1;
    for (int i = 0; i < g_alias_count; i++) {
        if (strcasecmp(g_aliases[i].family, family) == 0) {
            strncpy(out, g_aliases[i].prefer, maxlen - 1);
            out[maxlen - 1] = 0;
            return 0;
        }
    }
    return -1;
}

int font_config_get_render_params(const char* family, int pixelsize,
                                  int* hinting, int* rgba, int* lcdfilter) {
    /* Defaults */
    if (hinting) *hinting = 1;      /* slight */
    if (rgba) *rgba = 1;            /* rgb */
    if (lcdfilter) *lcdfilter = 1;  /* default */

    apply_rules(family, pixelsize, hinting, rgba, lcdfilter);
    return 0;
}

int font_config_ready(void) { return g_config_loaded; }