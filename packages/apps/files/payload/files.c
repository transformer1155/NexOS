// =====================================================================
//  files.c - ring-3 payload for nexos.app.files (M-062)
// ---------------------------------------------------------------------
//  A multi-volume file manager.  Three volumes are visible:
//
//    SFS    系统卷    the boot image's system volume    READ-ONLY
//    MKFS   数据盘    the secondary ATA data disk       read-write
//    FAT32  硬盘分区  a FAT partition on that disk      READ-ONLY
//
//  SFS and FAT32 are read-only IN THE KERNEL (the SFS volume is packed
//  full by the build, the FAT reader has no allocator), so the UI marks
//  them with a red lock and refuses to pretend otherwise: mutations are
//  only attempted on MKFS, and a refusal lands in the status line.
//
//  Operations: 新建文件 / 新建目录 / 重命名 / 删除 / 复制 / 粘贴 /
//  编辑保存, plus DRAG AND DROP -- drag a file row onto another volume
//  tile (or onto a folder row) to copy it there.
//
//  M-063: the drag GESTURE is a system service (NEX_SYS_DRAG_OP).  This
//  payload only arms it on the press and handles the NEX_EV_DROP it is
//  offered; the kernel owns the ghost (an icon, never the file name), the
//  6 px jitter threshold, the hit-test and the release -- including
//  releases where the pointer has left this window, which no payload can
//  observe.  See abi_v1.h for the contract.
//
//  All state is .bss: the payload is re-entered every scheduler tick and
//  paints + commits exactly one frame per entry.
// =====================================================================
#include "nexgfx.h"
#include "nexfont_cjk.h"
#include "nexui.h"

#define W_W 620
#define W_H 352

#define NX_MAX 3
#define MAX_ROWS 10

/* ---- geometry ------------------------------------------------------ */
#define RAIL_X   10
#define RAIL_W   132
#define TILE_Y0  36
#define TILE_H   56
#define TILE_BODY 50

#define LIST_X   152
#define LIST_W   (W_W - LIST_X - 10)
#define HEAD_Y   58
#define ROW_Y0   78
#define ROW_H    22

#define BAR_Y    300
#define BAR_H    22
#define BAR_W    72
#define BAR_GAP  4

#define STAT_Y   326

static unsigned frame[W_H][W_W];
static Gfx g = { (unsigned*)frame, W_W, W_H };
static UiInput ui;
static UiMenu  menu;
static int     ui_ready = 0;

/* ---- volume / directory state -------------------------------------- */
static NexFsVol vols[NX_MAX];
static int      nvols = 0;
static int      curvol = NEX_FSV_MKFS;
static char     vpath[NX_MAX][64];

static NexFileInfo rows[MAX_ROWS];
static int  nrows = 0, sel = 0;

/* ---- clipboard ----------------------------------------------------- */
static int  clip_set = 0;
static int  clip_vol = 0;
static char clip_path[64];
static char clip_name[24];

/* ---- window / drag state ------------------------------------------- */
static i64 fm_win = 0;            /* this instance's window handle */
/* M-063: the gesture itself lives in the kernel.  All this side keeps is
 * which row was pressed (for the click-to-open fallback) and whether the
 * gesture ended in a drop (a drop must not also open the row). */
static int drag_row = -1;
static int drag_dropped = 0;

/* ---- prompt line --------------------------------------------------- */
enum { P_NONE = 0, P_NEWFILE, P_NEWDIR, P_RENAME };
static int  prompt_kind = P_NONE;
static char prompt_buf[24];
static int  prompt_len = 0;

/* ---- editor -------------------------------------------------------- */
static int  edit_mode = 0;
static char edit_name[24];
static char edit_buf[8192];
static int  edit_len = 0, edit_caret = 0, edit_dirty = 0;

/* ---- status line --------------------------------------------------- */
static char status[96];
static int  status_err = 0;

/* ---- ids ----------------------------------------------------------- */
enum { FM_OPEN = 1, FM_EDIT, FM_NEWFILE, FM_NEWDIR, FM_RENAME,
       FM_DELETE, FM_COPY, FM_PASTE, FM_REFRESH, FM_QUIT };
enum { BTN_UP = 101, BTN_SAVE = 102, BTN_INS = 103, BTN_DIR = 104,
       BTN_REN = 105, BTN_DEL = 106, BTN_CPY = 107, BTN_PST = 108 };

/* =================================================================== */
/*  tiny string helpers (freestanding: no libc)                         */
/* =================================================================== */
static int s_eq(const char* a, const char* b){
    if (!a || !b) return 0;
    while (*a && *a == *b){ a++; b++; }
    return *a == *b;
}
static void s_cpy(char* d, const char* s, int cap){
    int i = 0;
    for (; s && s[i] && i < cap - 1; i++) d[i] = s[i];
    d[i] = 0;
}
static int s_len(const char* s){ int n = 0; while (s && s[n]) n++; return n; }

static void s_cat(char* d, const char* s, int cap){
    int n = s_len(d);
    s_cpy(d + n, s, cap - n);
}

/* ("/docs","a.txt") -> "/docs/a.txt" */
static void jpath(char* out, const char* dir, const char* base){
    int i = 0;
    for (; dir[i] && i < 56; i++) out[i] = dir[i];
    if (i == 0 || out[i - 1] != '/') out[i++] = '/';
    for (int k = 0; base[k] && i < 63; k++) out[i++] = base[k];
    out[i] = 0;
}

/* "/docs/sub" -> "/docs" ; "/x" -> "/" */
static void p_up(char* p){
    int n = s_len(p);
    while (n > 0 && p[n - 1] == '/') n--;
    while (n > 0 && p[n - 1] != '/') n--;
    while (n > 0 && p[n - 1] == '/') n--;
    if (n <= 0){ p[0] = '/'; p[1] = 0; return; }
    p[n] = 0;
}

static const char* vname(int v){
    if (v == NEX_FSV_SFS)   return "系统卷";
    if (v == NEX_FSV_MKFS)  return "数据盘";
    if (v == NEX_FSV_FAT32) return "硬盘分区";
    return "卷";
}
static const char* vtag(int v){
    if (v == NEX_FSV_SFS)   return "SFS";
    if (v == NEX_FSV_MKFS)  return "MKFS";
    if (v == NEX_FSV_FAT32) return "FAT32";
    return "?";
}

static void say(const char* s, int err){
    s_cpy(status, s, (int)sizeof(status));
    status_err = err;
}

static const char* err_txt(int rc){
    if (rc == -2)  return "名称不存在";
    if (rc == -3)  return "不是目录或目录非空";
    if (rc == -4)  return "目录表已满";
    if (rc == -5)  return "磁盘空间不足";
    if (rc == -16) return "文件系统忙";
    if (rc == -22) return "参数错误";
    if (rc == -27) return "文件太大";
    if (rc == -30) return "只读卷";
    if (rc == -39) return "目录非空";
    return "操作失败";
}

static void log_num(const char* tag, int v){
    char b[16];
    char* e = gfx_dec(b + sizeof(b), (unsigned)(v < 0 ? -v : v));
    put(tag);
    if (v < 0) put("-");
    put(e); put("\n");
}

/* two numbers on ONE line: the log is a text file people grep, and a split
 * "bytes=5" / "rc=5" pair reads like two unrelated operations. */
static void log_two(const char* t1, int a, const char* t2, int b){
    char b1[16], b2[16];
    char* e1 = gfx_dec(b1 + sizeof(b1), (unsigned)(a < 0 ? -a : a));
    char* e2 = gfx_dec(b2 + sizeof(b2), (unsigned)(b < 0 ? -b : b));
    put(t1);
    if (a < 0) put("-");
    put(e1);
    put(t2);
    if (b < 0) put("-");
    put(e2);
    put("\n");
}

/* =================================================================== */
/*  geometry hit tests                                                 */
/* =================================================================== */
static int tile_hit(int mx, int my){
    if (mx < RAIL_X || mx >= RAIL_X + RAIL_W) return -1;
    if (my < TILE_Y0) return -1;
    int i = (my - TILE_Y0) / TILE_H;
    if (i < 0 || i >= nvols) return -1;
    if ((my - TILE_Y0) % TILE_H >= TILE_BODY) return -1;
    return i;
}
static int row_hit(int mx, int my){
    if (mx < LIST_X || mx >= LIST_X + LIST_W) return -1;
    if (my < ROW_Y0) return -1;
    int i = (my - ROW_Y0) / ROW_H;
    if (i < 0 || i >= nrows || i >= MAX_ROWS) return -1;
    return i;
}

/* =================================================================== */
/*  scanning                                                           */
/* =================================================================== */
static void load_vols(void){
    nvols = fs_vols(vols, NX_MAX);
    if (nvols < 0) nvols = 0;
    if (nvols > NX_MAX) nvols = NX_MAX;
    for (int i = 0; i < nvols; i++){
        put("[FILES] vol ");
        put(vols[i].id);
        log_num(" mounted=", (int)vols[i].mounted);
        if (!vpath[i][0]) s_cpy(vpath[i], "/", 64);
    }
}

static void rescan(void){
    if (curvol < 0 || curvol >= NX_MAX) curvol = NEX_FSV_MKFS;
    if (!vols[curvol].mounted){ nrows = 0; sel = 0; return; }
    int n = fs_list_at(curvol, vpath[curvol], rows, MAX_ROWS);
    nrows = (n > 0) ? n : 0;
    if (sel >= nrows) sel = nrows ? nrows - 1 : 0;
    put("[FILES] list ");
    put(vtag(curvol));
    put(" ");
    put(vpath[curvol]);
    log_num(" n=", nrows);
}

static void enter_vol(int v){
    if (v < 0 || v >= nvols) return;
    curvol = v;
    if (!vpath[v][0]) s_cpy(vpath[v], "/", 64);
    sel = 0;
    edit_mode = 0;
    prompt_kind = P_NONE;
    rescan();
    char m[64];
    s_cpy(m, "已切换到 ", (int)sizeof(m));
    s_cat(m, vname(v), (int)sizeof(m));
    say(m, 0);
}

static int sel_path(char* out){
    if (nrows <= 0 || sel >= nrows) return 0;
    jpath(out, vpath[curvol], rows[sel].name);
    return 1;
}

static void go_up(void){
    if (s_eq(vpath[curvol], "/")) return;
    p_up(vpath[curvol]);
    sel = 0;
    rescan();
}

/* =================================================================== */
/*  operations                                                         */
/* =================================================================== */
static void open_row(void);

/* After a create/rename the user expects the NEW entry to be selected:
 * it is the one they are about to edit or delete.  Scanning the refreshed
 * rows for the name is exact and costs a strcmp per row. */
static void select_name(const char* name){
    for (int i = 0; i < nrows; i++)
        if (s_eq(rows[i].name, name)){ sel = i; return; }
}

static void prompt_begin(int kind, const char* seed){
    prompt_kind = kind;
    prompt_len = 0;
    prompt_buf[0] = 0;
    if (seed)
        for (; seed[prompt_len] && prompt_len < 22; prompt_len++)
            prompt_buf[prompt_len] = seed[prompt_len];
    prompt_buf[prompt_len] = 0;
}

static int want_write(void){
    if (!vols[curvol].mounted){ say("该卷未挂载，无法写入", 1); return 0; }
    if (vols[curvol].readonly){
        char m[64];
        s_cpy(m, vname(curvol), (int)sizeof(m));
        s_cat(m, " 是只读卷", (int)sizeof(m));
        say(m, 1);
        return 0;
    }
    return 1;
}

static void do_newfile(void){
    if (!want_write()) return;
    prompt_begin(P_NEWFILE, "");   /* empty: the user types the whole name */
}
static void do_newdir(void){
    if (!want_write()) return;
    prompt_begin(P_NEWDIR, "");
}
static void do_rename(void){
    if (nrows <= 0) { say("没有选中项", 1); return; }
    if (!want_write()) return;
    prompt_begin(P_RENAME, rows[sel].name);
}
static void do_delete(void){
    char path[64];
    if (!sel_path(path) || !want_write()) return;
    int rc = fs_delete_at(curvol, path);
    put("[FILES] delete ");
    put(path);
    log_num(" rc=", rc);
    if (rc < 0){ say(err_txt(rc), 1); return; }
    say("已删除", 0);
    rescan();
}
static void do_copy(void){
    char path[64];
    if (!sel_path(path)) { say("没有选中项", 1); return; }
    if (rows[sel].flags & NEX_FILEF_DIR) { say("目录不能复制", 1); return; }
    s_cpy(clip_path, path, 64);
    s_cpy(clip_name, rows[sel].name, 24);
    clip_vol = curvol;
    clip_set = 1;
    char m[64];
    s_cpy(m, "已复制 ", (int)sizeof(m));
    s_cat(m, clip_name, (int)sizeof(m));
    say(m, 0);
}
static void do_paste(void){
    if (!clip_set){ say("剪贴板为空", 1); return; }
    if (!want_write()) return;
    char dst[64];
    jpath(dst, vpath[curvol], clip_name);
    int rc = fs_copy(clip_vol, clip_path, curvol, dst);
    put("[FILES] paste ");
    put(dst);
    log_num(" rc=", rc);
    if (rc < 0){ say(err_txt(rc), 1); return; }
    say("已粘贴", 0);
    rescan();
}

static void open_row(void){
    if (nrows <= 0) return;
    if (rows[sel].flags & NEX_FILEF_DIR){
        char np[64];
        jpath(np, vpath[curvol], rows[sel].name);
        s_cpy(vpath[curvol], np, 64);
        sel = 0;
        rescan();
        return;
    }
    char path[64];
    if (!sel_path(path)) return;
    s_cpy(edit_name, rows[sel].name, 24);
    int r = fs_read_at(curvol, path, edit_buf, 8191);
    if (r < 0){ say(err_txt(r), 1); return; }
    edit_len = r;
    edit_buf[edit_len] = 0;
    edit_caret = edit_len;
    edit_dirty = 0;
    edit_mode = 1;
    put("[FILES] edit ");
    put(path);
    log_num(" bytes=", edit_len);
}

static void editor_save(void){
    char path[64];
    jpath(path, vpath[curvol], edit_name);
    int rc = fs_write_at(curvol, path, edit_buf, edit_len);
    put("[FILES] save ");
    put(path);
    log_two(" bytes=", edit_len, " rc=", rc);
    if (rc < 0){ say(err_txt(rc), 1); return; }
    edit_dirty = 0;
    say("已保存", 0);
    rescan();
    edit_mode = 1;          /* stay in the editor so the caret survives */
}

static void editor_key(char c){
    if (c == 19){ editor_save(); return; }     /* Ctrl+S */
    if (c == 27){ edit_mode = 0; return; }     /* ESC    */
    if (c == '\b'){
        if (edit_caret > 0){
            for (int i = edit_caret - 1; i < edit_len; i++) edit_buf[i] = edit_buf[i + 1];
            edit_caret--; edit_len--; edit_dirty = 1;
        }
        return;
    }
    if (c == '\n' || c == '\r'){
        if (edit_len + 1 < 8191){
            for (int i = edit_len; i >= edit_caret; i--) edit_buf[i + 1] = edit_buf[i];
            edit_buf[edit_caret] = '\n';
            edit_caret++; edit_len++; edit_dirty = 1;
        }
        return;
    }
    if (c >= 32 && c < 127 && edit_len + 1 < 8191){
        for (int i = edit_len; i >= edit_caret; i--) edit_buf[i + 1] = edit_buf[i];
        edit_buf[edit_caret] = c;
        edit_caret++; edit_len++; edit_dirty = 1;
    }
}

static void prompt_key(char c){
    if (c == 27){ prompt_kind = P_NONE; return; }
    if (c == '\n' || c == '\r'){
        int kind = prompt_kind;
        if (!prompt_len){ prompt_kind = P_NONE; return; }
        char oldp[64], path[64], dir[64];
        s_cpy(dir, vpath[curvol], 64);
        jpath(path, dir, prompt_buf);
        if (!sel_path(oldp) && kind == P_RENAME) { prompt_kind = P_NONE; return; }
        int rc = 0;
        if (kind == P_NEWFILE)      rc = fs_write_at(curvol, path, "", 0);
        else if (kind == P_NEWDIR)  rc = fs_mkdir_at(curvol, path);
        else if (kind == P_RENAME)  rc = fs_rename_at(curvol, oldp, prompt_buf);
        prompt_kind = P_NONE;
        put("[FILES] op ");
        put(path);
        log_num(" rc=", rc);
        if (rc < 0){ say(err_txt(rc), 1); return; }
        say("完成", 0);
        rescan();
        select_name(prompt_buf);
        return;
    }
    if (c == '\b'){
        if (prompt_len > 0){ prompt_len--; prompt_buf[prompt_len] = 0; }
        return;
    }
    if (c >= 32 && c < 127 && prompt_len < 22){
        prompt_buf[prompt_len++] = c;
        prompt_buf[prompt_len] = 0;
    }
}

/* drag released over a volume tile or a folder row -> copy */
static const char* base_name(const char* p){
    const char* b = p;
    for (const char* q = p; *q; q++) if (*q == '/') b = q + 1;
    return b;
}

/* M-063: the drop arrives from the KERNEL, with the payload the source
 * armed (vol + absolute path) and a window-local drop point.  The target
 * shape is still this application's business -- the kernel has no idea that
 * row 0 is a folder -- so the hit-test happens here, against the same
 * geometry the painting uses. */
static void drop_copy(NexDragReq* d, int mx, int my){
    const char* name = base_name(d->path);
    if (!name[0]){ say("拖放数据为空", 1); return; }
    if (d->flags & NEX_DRAGF_DIR){ say("目录不能拖动复制", 1); return; }

    int dvol = -1;
    char dp[64];
    int t = tile_hit(mx, my);
    if (t >= 0){
        dvol = t;
        jpath(dp, vpath[t], name);
    } else {
        int tr = row_hit(mx, my);
        if (tr >= 0 && (rows[tr].flags & NEX_FILEF_DIR)){
            dvol = curvol;
            char sub[64];
            jpath(sub, vpath[curvol], rows[tr].name);
            jpath(dp, sub, name);
        }
    }
    if (dvol < 0){ say("拖到卷或目录上才能复制", 1); return; }
    if (dvol != NEX_FSV_MKFS || vols[dvol].readonly){
        say("目标卷是只读的", 1);
        return;
    }
    int rc = fs_copy(d->vol, d->path, dvol, dp);
    put("[FILES] drag ");
    put(vtag(d->vol));
    put(":");
    put(d->path);
    put(" -> ");
    put(vtag(dvol));
    put(":");
    put(dp);
    log_num(" rc=", rc);
    if (rc < 0){ say(err_txt(rc), 1); return; }
    say("拖放复制完成", 0);
    if (dvol == curvol) rescan();
}

static void menu_cmd(int id){
    if (id == FM_OPEN)    { open_row(); return; }
    if (id == FM_EDIT)    { open_row(); return; }
    if (id == FM_NEWFILE) { do_newfile(); return; }
    if (id == FM_NEWDIR)  { do_newdir(); return; }
    if (id == FM_RENAME)  { do_rename(); return; }
    if (id == FM_DELETE)  { do_delete(); return; }
    if (id == FM_COPY)    { do_copy(); return; }
    if (id == FM_PASTE)   { do_paste(); return; }
    if (id == FM_REFRESH) { load_vols(); rescan(); say("已刷新", 0); return; }
    if (id == FM_QUIT)    { proc_exit(0); }
}

/* =================================================================== */
/*  painting                                                           */
/* =================================================================== */
static void folder_glyph(int x, int y, unsigned c){
    gfx_fill(&g, x, y, 6, 3, c);
    gfx_fill(&g, x, y + 2, 12, 9, c);
}

static void draw_size(int xright, int y, unsigned sz){
    char b[16];
    char* e = b + sizeof(b);
    *--e = 0;
    if (sz < 1024){
        char* s = gfx_dec(e, sz);
        int w = nx_text_w(s, NX_CJK_SMALL);
        gfx_text_u12(&g, xright - w, y, s, 0x8FA8C0);
        return;
    }
    unsigned kb = sz / 1024;
    char* s = gfx_dec(e, kb);
    /* append " KB" by drawing separately (gfx_dec has no room for a suffix) */
    int w = nx_text_w(s, NX_CJK_SMALL);
    gfx_text_u12(&g, xright - w - 18, y, s, 0x8FA8C0);
    gfx_text_u12(&g, xright - 16, y, "KB", 0x6F88A0);
}

static void paint_title(void){
    gfx_fill(&g, 0, 0, W_W, 28, 0x243244);
    gfx_fill(&g, 0, 28, W_W, 1, 0x3A4C62);
    if (edit_mode){
        char t[48];
        s_cpy(t, "编辑：", (int)sizeof(t));
        s_cat(t, edit_name, (int)sizeof(t));
        if (edit_dirty) s_cat(t, " *", (int)sizeof(t));
        gfx_text_u(&g, 10, 5, t, 0x8FD0FF);
        return;
    }
    gfx_text_u(&g, 10, 5, "文件管理器", 0x8FD0FF);
    /* volume chip on the right */
    int ro = vols[curvol].readonly;
    char chip[48];
    s_cpy(chip, vtag(curvol), (int)sizeof(chip));
    s_cat(chip, " · ", (int)sizeof(chip));
    s_cat(chip, ro ? "只读" : "可写", (int)sizeof(chip));
    int w = nx_text_w(chip, NX_CJK_SMALL);
    gfx_fill(&g, W_W - w - 22, 6, w + 12, 16, ro ? 0x5A2630 : 0x1E4A38);
    gfx_text_u12(&g, W_W - w - 16, 8, chip, ro ? 0xFFB0B0 : 0x9FE8C0);
}

static void paint_rail(void){
    gfx_fill(&g, 0, 29, RAIL_W + 18, W_H - 29, 0x121A24);
    for (int i = 0; i < nvols; i++){
        int y = TILE_Y0 + i * TILE_H;
        int act = (i == curvol);
        int ok  = vols[i].mounted;
        unsigned bg = act ? 0x1E5FA8 : (ok ? 0x1A2530 : 0x161C24);
        gfx_fill(&g, RAIL_X, y, RAIL_W, TILE_BODY, bg);
        if (act) gfx_fill(&g, RAIL_X, y, 3, TILE_BODY, 0x5FC0FF);

        gfx_text_u12(&g, RAIL_X + 9, y + 5, vtag(i),
                     act ? 0xFFFFFF : (ok ? 0xDCE6F2 : 0x5A6674));
        /* little status light: red = read-only, green = writable */
        unsigned dot = !ok ? 0x404850 : (vols[i].readonly ? 0xE06A6A : 0x62C08A);
        gfx_fill(&g, RAIL_X + RAIL_W - 16, y + 7, 7, 7, dot);

        char l2[40];
        if (!ok){
            s_cpy(l2, "未挂载", (int)sizeof(l2));
        } else {
            char n[12];
            char* e = gfx_dec(n + sizeof(n), (unsigned)vols[i].files);
            s_cpy(l2, vols[i].readonly ? "只读 · " : "可写 · ", (int)sizeof(l2));
            s_cat(l2, e, (int)sizeof(l2));
            s_cat(l2, " 项", (int)sizeof(l2));
        }
        gfx_text_u12(&g, RAIL_X + 9, y + 21, vname(i),
                     act ? 0xF2F6FA : 0x93A0B0);
        gfx_text_u12(&g, RAIL_X + 9, y + 35, l2,
                     ok ? 0x86A8C8 : 0x6A7684);
    }
    /* capacity readout + drag hint for the current volume */
    int cy = TILE_Y0 + nvols * TILE_H + 6;
    if (cy + 30 < W_H){
        char cap[32];
        char n[12];
        char* e = gfx_dec(n + sizeof(n), (unsigned)vols[curvol].kb_total);
        s_cpy(cap, "容量 ", (int)sizeof(cap));
        s_cat(cap, e, (int)sizeof(cap));
        s_cat(cap, " KB", (int)sizeof(cap));
        gfx_text_u12(&g, RAIL_X + 2, cy, cap, 0x6F88A0);
        gfx_text_u12(&g, RAIL_X + 2, cy + 16, "拖文件到此卷", 0x5F7890);
        gfx_text_u12(&g, RAIL_X + 2, cy + 30, "即可复制", 0x5F7890);
    }
}

static void paint_pathbar(void){
    char p[80];
    s_cpy(p, vtag(curvol), (int)sizeof(p));
    s_cat(p, ":", (int)sizeof(p));
    s_cat(p, vpath[curvol], (int)sizeof(p));
    gfx_fill(&g, LIST_X, 34, LIST_W, 18, 0x10161E);
    gfx_text_u12(&g, LIST_X + 6, 36, p, 0xC8D4E2);

    int upx = LIST_X + LIST_W - 44;
    if (!s_eq(vpath[curvol], "/")){
        int clicked = ui_button(&g, &ui, BTN_UP, upx, 34, 44, 18, "上级");
        if (clicked) go_up();
    }
}

static void paint_list(void){
    gfx_text_u12(&g, LIST_X + 2, HEAD_Y, "名称", 0x7090A8);
    gfx_text_u12(&g, LIST_X + LIST_W - 104, HEAD_Y, "类型", 0x7090A8);
    gfx_text_u12(&g, LIST_X + LIST_W - 42, HEAD_Y, "大小", 0x7090A8);
    gfx_fill(&g, LIST_X, HEAD_Y + 16, LIST_W, 1, 0x2C3C4E);

    gfx_fill(&g, LIST_X, ROW_Y0 - 2, LIST_W, MAX_ROWS * ROW_H + 4, 0x10161E);
    if (nrows == 0){
        gfx_text_u12(&g, LIST_X + 12, ROW_Y0 + 4,
                     vols[curvol].mounted ? "（空目录）" : "（该卷未挂载）",
                     0x8FA8C0);
        return;
    }
    for (int i = 0; i < nrows && i < MAX_ROWS; i++){
        int y = ROW_Y0 + i * ROW_H;
        if (i == sel) gfx_fill(&g, LIST_X + 2, y - 3, LIST_W - 4, ROW_H - 2, 0x1E5FA8);
        int isdir = (rows[i].flags & NEX_FILEF_DIR) != 0;
        if (isdir) folder_glyph(LIST_X + 8, y + 2, 0xE8C46A);
        gfx_text_u12(&g, LIST_X + 26, y, rows[i].name,
                     (i == sel) ? 0xF2F6FA : (isdir ? 0xEAD9A8 : 0xC8D4E2));
        gfx_text_u12(&g, LIST_X + LIST_W - 104, y, isdir ? "目录" : "文件",
                     (i == sel) ? 0xC8E0FF : 0x6F88A0);
        if (!isdir) draw_size(LIST_X + LIST_W - 12, y, rows[i].size);
    }
}

static void paint_editor(void){
    gfx_fill(&g, 10, 34, W_W - 20, W_H - 44, 0x080C12);
    gfx_text_u12(&g, 16, 38, vpath[curvol], 0x5F7890);

    /* map caret -> line/column, then scroll so the caret stays visible */
    int care_line = 0, care_col = 0, line = 0, col = 0;
    for (int i = 0; i < edit_caret; i++){
        if (edit_buf[i] == '\n'){ line++; col = 0; }
        else col++;
    }
    care_line = line; care_col = col;
    int top_line = (care_line > 10) ? care_line - 10 : 0;

    int shown = 0, y = 52, cur_line = 0;
    for (int i = 0; i <= edit_len && shown < 12; i++){
        if (cur_line < top_line){
            if (edit_buf[i] == '\n') cur_line++;
            continue;
        }
        char linebuf[58];
        int n = 0, j = i;
        while (j < edit_len && edit_buf[j] != '\n' && n < 56){
            unsigned char c = (unsigned char)edit_buf[j];
            linebuf[n++] = (c >= 32 && c < 127) ? (char)c : '.';
            j++;
        }
        linebuf[n] = 0;
        gfx_text_u12(&g, 20, y, linebuf, 0xDCE6F2);
        if (cur_line == care_line){
            int cx = 20 + care_col * 6;
            if (cx > W_W - 30) cx = W_W - 30;
            gfx_fill(&g, cx, y - 1, 2, 13, 0x5FC0FF);
        }
        shown++;
        cur_line++;
        y += 18;
        /* skip to the end of this line */
        while (i < edit_len && edit_buf[i] != '\n') i++;
    }
    gfx_text_u12(&g, 16, W_H - 16, "输入 / 退格 / Ctrl+S 保存 / ESC 返回", 0x7090A8);
    if (edit_dirty) gfx_text_u12(&g, W_W - 96, W_H - 16, "未保存", 0xE8B060);
}

static void paint_toolbar(void){
    if (edit_mode){
        int c = ui_button(&g, &ui, BTN_SAVE, W_W - 84, BAR_Y, 72, BAR_H, "保存");
        if (c) editor_save();
        return;
    }
    struct { int id; const char* t; } b[6] = {
        { BTN_INS, "新建文件" }, { BTN_DIR, "新建目录" },
        { BTN_REN, "重命名" },   { BTN_DEL, "删除" },
        { BTN_CPY, "复制" },     { BTN_PST, "粘贴" }
    };
    for (int i = 0; i < 6; i++){
        int x = LIST_X + i * (BAR_W + BAR_GAP);
        int c = ui_button(&g, &ui, b[i].id, x, BAR_Y, BAR_W, BAR_H, b[i].t);
        if (!c) continue;
        if (b[i].id == BTN_INS) do_newfile();
        else if (b[i].id == BTN_DIR) do_newdir();
        else if (b[i].id == BTN_REN) do_rename();
        else if (b[i].id == BTN_DEL) do_delete();
        else if (b[i].id == BTN_CPY) do_copy();
        else if (b[i].id == BTN_PST) do_paste();
    }
}

static void paint_status(void){
    if (prompt_kind != P_NONE){
        gfx_fill(&g, 10, BAR_Y, W_W - 20, BAR_H, 0x0C1218);
        const char* lbl = (prompt_kind == P_NEWFILE) ? "新文件名：" :
                          (prompt_kind == P_NEWDIR)  ? "新目录名：" : "新名称：";
        gfx_text_u12(&g, 16, BAR_Y + 5, lbl, 0x8FD0FF);
        int lw = nx_text_w(lbl, NX_CJK_SMALL);
        gfx_text_u12(&g, 16 + lw, BAR_Y + 5, prompt_buf, 0xF2F6FA);
        int cw = nx_text_w(prompt_buf, NX_CJK_SMALL);
        gfx_fill(&g, 16 + lw + cw + 1, BAR_Y + 5, 2, 12, 0x5FC0FF);
        return;
    }
    if (status[0] && !edit_mode){
        gfx_text_u12(&g, LIST_X, STAT_Y, status, status_err ? 0xFFA0A0 : 0x8FD8B0);
        return;
    }
    if (edit_mode) return;
    gfx_text_u12(&g, LIST_X, STAT_Y, "拖动文件到卷/目录可复制 · 右键菜单", 0x5F7890);
}

static void paint(void){
    gfx_fill(&g, 0, 0, W_W, W_H, 0x141A22);
    paint_title();
    paint_rail();
    if (!edit_mode){
        paint_pathbar();
        paint_list();
    } else {
        paint_editor();
    }
    paint_toolbar();
    paint_status();

    /* M-063: no ghost here -- the kernel paints it (an icon, no file
     * name) above every window, and erases it on the frame the gesture
     * ends.  Drawing a second one would leave it behind on release. */

    int selid = ui_menu_draw(&g, &ui, &menu);
    if (selid >= 0) menu_cmd(selid);
}

/* =================================================================== */
/*  input + frame plumbing                                             */
/* =================================================================== */
static int commit(i64 win){
    i64 r = sys3(NEX_SYS_SURFACE_ATTACH, win, (i64)frame,
                 (i64)((unsigned)W_H << 16 | (unsigned)W_W));
    if (r != 0) return (int)r;
    for (int y = 0; y < W_H; y += 40){
        int h = (W_H - y < 40) ? (W_H - y) : 40;
        r = sys3(NEX_SYS_SURFACE_COMMIT, win,
                 packed_xywh(0, y, W_W, h), 0);
        if (r != 0) return (int)r;
    }
    return 0;
}

static void init_ui(void){
    if (ui_ready) return;
    ui_ready = 1;
    ui_input_init(&ui);
    ui_menu_clear(&menu);
    ui_menu_add(&menu, FM_OPEN,    "打开 / 进入目录");
    ui_menu_add(&menu, FM_EDIT,    "编辑文本");
    ui_menu_add(&menu, FM_NEWFILE, "新建文件");
    ui_menu_add(&menu, FM_NEWDIR,  "新建目录");
    ui_menu_add(&menu, FM_RENAME,  "重命名");
    ui_menu_add(&menu, FM_DELETE,  "删除");
    ui_menu_add(&menu, FM_COPY,    "复制");
    ui_menu_add(&menu, FM_PASTE,   "粘贴");
    ui_menu_add(&menu, FM_REFRESH, "刷新");
    ui_menu_add(&menu, FM_QUIT,    "退出应用");
}

static void key(char c){
    /* M-064: record WHICH instance consumed the keystroke.  Instances share
     * the package id, so the window handle is the only thing that names one;
     * before the EV_POLL instance fix this line proved that the oldest
     * instance was eating every keystroke meant for the front-most one. */
    log_two("[FILES] key ch=", (int)c, " win=", (int)fm_win);
    if (prompt_kind != P_NONE){ prompt_key(c); return; }
    if (edit_mode){ editor_key(c); return; }
    if (c == 'n' || c == 'N'){
        if (nrows > 0) sel = (sel + 1) % nrows;
        return;
    }
    if (c == 'o' || c == 'O' || c == '\n' || c == '\r'){ open_row(); return; }
    if (c == 'r' || c == 'R'){ load_vols(); rescan(); return; }
    if (c == 'b' || c == 'B'){ go_up(); return; }
    /* file operations -- keyboard parity with the toolbar, which is also
     * what lets the headless test drive them (there is no mouse there). */
    if (c == 'a' || c == 'A'){ do_newfile(); return; }
    if (c == 'g' || c == 'G'){ do_newdir(); return; }
    if (c == 'm' || c == 'M'){ do_rename(); return; }
    if (c == 'x' || c == 'X'){ do_delete(); return; }
    if (c == 'c' || c == 'C'){ do_copy(); return; }
    if (c == 'v' || c == 'V'){ do_paste(); return; }
    if (c == 'q' || c == 'Q'){ proc_exit(0); }
}

static void mouse(void){
    int mx = ui.mx, my = ui.my;

    if (ui.rdown){
        ui_menu_open_at(&menu, mx, my);
        ui.rdown = 0;
        return;
    }

    if (ui.down){
        /* Use the PRESS coordinates (ui.dx0/dy0), not the live pointer:
         * a frame can carry press + motion, and then mx/my already point
         * somewhere else -- the hit would be attributed to the row the
         * pointer reached instead of the row that was grabbed. */
        int px = ui.dx0, py = ui.dy0;
        int t = tile_hit(px, py);
        if (t >= 0){
            /* A tile is never a drag source: clear any stale row so the
             * switch cannot be swallowed by an earlier gesture. */
            drag_row = -1;
            drag_dropped = 0;
            enter_vol(t);
            return;
        }
        int r = row_hit(px, py);
        if (r >= 0){
            drag_row = r;
            drag_dropped = 0;
            /* M-063: hand the gesture to the system.  From here on the
             * kernel draws the ghost, decides when 6 px of travel makes it
             * a drag, tracks the pointer outside this window, and ends the
             * gesture on release (or ESC).  A folder is not armed: it is
             * not something this application copies. */
            if (!(rows[r].flags & NEX_FILEF_DIR)){
                char sp[64];
                jpath(sp, vpath[curvol], rows[r].name);
                drag_begin((int)fm_win, curvol, NEX_DRAGF_FILE, sp, px, py);
            }
        }
    }

    if (ui.up && drag_row >= 0){
        int r = drag_row;
        drag_row = -1;
        /* NEX_EV_DRAG_END arrives BEFORE this MOUSE_UP when it was a real
         * drop, so drag_dropped already tells us not to open the row. */
        if (!drag_dropped){
            int was = (sel == r);
            sel = r;
            if (was) open_row();
        } else {
            sel = r;
        }
        drag_dropped = 0;
    }
}

/* M-063: the kernel offers us the drop it decided on. */
static void on_drop(int lx, int ly, int src){
    NexDragReq d;
    if (drag_data(&d) <= 0){ say("拖放数据已失效", 1); return; }
    if (src > 0 && src != (int)fm_win){ /* dropping from another window */ }
    drop_copy(&d, lx, ly);
}

/* The gesture ended.  a=1 -> a drop was delivered, c=1 -> cancelled.
 * A drop or a cancel CONSUMES the press: clear drag_row here, or the next
 * press on a volume tile would be ignored ("drag_row < 0" is the guard that
 * stops a tile click from being read as a row drag) and the volume would
 * never switch again.  a=0/c=0 is a plain click -- leave drag_row alone so
 * the MOUSE_UP that follows can still resolve "same row twice -> open". */
static void on_drag_end(int a, int b, int c){
    (void)b;
    drag_dropped = (a == 1);
    if (a || c){
        if (drag_row >= 0 && drag_row < nrows) sel = drag_row;
        drag_row = -1;
    }
    if (c) say("已取消拖放", 0);
}

static void drain(void){
    NexEv ev[8];
    int n = (int)sys3(NEX_SYS_EV_POLL, (i64)ev, 8, 0);
    for (int i = 0; i < n && i < 8; i++){
        ui_feed(&ui, &ev[i]);
        unsigned t = ev[i].type;
        if (t == NEX_EV_KEY_DOWN) key((char)ev[i].a);
        else if (t == NEX_EV_DROP) on_drop(ev[i].a, ev[i].b, ev[i].c);
        else if (t == NEX_EV_DRAG_END) on_drag_end(ev[i].a, ev[i].b, ev[i].c);
    }
    mouse();
}

static void first_run(void){
    for (int i = 0; i < NX_MAX; i++) s_cpy(vpath[i], "/", 64);
    load_vols();
    if (!vols[curvol].mounted){
        for (int i = 0; i < nvols; i++)
            if (vols[i].mounted){ curvol = i; break; }
    }
    say("", 0);
    rescan();
}

int files_main(void){
    unsigned ticks = 0;
    int sched = proc_scheduled(&ticks);
    init_ui();
    ui_begin(&ui);

    if (!sched){
        put("FILES_RING3_WIN nexos.app.files\n");
        fm_win = sys3(NEX_SYS_WIN_CREATE, (i64)"文件管理器",
                   (i64)((W_H << 16) | W_W), 0);
        if (fm_win <= 0){ put("FILES_WIN_FAIL\n"); return 88; }
        log_num("[FILES] win ", (int)fm_win);
        first_run();
        drain();
        paint();
        if (commit(fm_win) != 0){ put("FILES_COMMIT_FAIL\n"); return 89; }
        put("FILES_READY\n");
        return 87;
    }

    if (ticks == 0){
        put("FILES_RING3_WIN nexos.app.files\n");
        fm_win = sys3(NEX_SYS_WIN_CREATE, (i64)"文件管理器",
                   (i64)((W_H << 16) | W_W), 0);
        if (fm_win <= 0){ put("FILES_WIN_FAIL\n"); proc_exit(88); }
        log_num("[FILES] win ", (int)fm_win);
        first_run();
        put("FILES_READY\n");
    }
    drain();
    paint();
    commit(fm_win);
    return 0;                       /* SYS_EXIT == yield */
}
