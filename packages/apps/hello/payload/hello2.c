// =====================================================================
//  hello2.c - ring-3 window payload for the nexos.app.hello package
// ---------------------------------------------------------------------
//  First package that exercises the P1b display service end to end:
//
//    WIN_CREATE (0x0120)  -> a 420x280 content-only window appears in
//                            the kernel window service (winsrv)
//    SURFACE_BLIT (0x0123)-> a red gradient + white border rows painted
//                            into the kernel-side surface, chunk by chunk
//    SURFACE_ATTACH/COMMIT -> a two-row strip kept in the payload's own
//    (0x0124/0x0125)        memory is attached once and flushed over the
//                            gradient: the buffer stays user-side, the
//                            kernel copies a rect out of it per COMMIT
//    EV_POLL (0x0130)     -> non-blocking drain (returns 0, proves the
//                            segment is reachable and the queue empty)
//    WIN_DESTROY (0x0121) -> skipped on purpose: the window is LEFT OPEN
//                            so the compositor shows it on the desktop
//                            (no scheduler yet - see pkgexec.cpp P1b note;
//                            the next `pkgs run` of this package starts a
//                            fresh window set)
//
//  Syscall convention (Stage 22 gate, include/nexos/abi_v1.h):
//      rax = nr, rdi/rsi/rdx = args, result in rax
//  Marker lines on COM1 are asserted by tools/pkg/test_winsrv.py.
//
//  Build: tools/pkg/build_hello2.sh -> sfs_files/hello_win
//  NOTE: static buffers must be INITIALIZED ({1}) or gcc puts them in
//  .bss, which a flat binary does not contain.  Stack space is ONE page,
//  so all buffers are static .data, never locals.
// =====================================================================

typedef long          i64;
typedef unsigned long u64;

#define SYS_WRITE         4     /* core number, user64.cpp authority    */
#define NEX_SYS_EXIT      1
#define NEX_SYS_WIN_CREATE  0x120
#define NEX_SYS_SURFACE_BLIT 0x123
#define NEX_SYS_SURFACE_ATTACH 0x124
#define NEX_SYS_SURFACE_COMMIT 0x125
#define NEX_SYS_EV_POLL     0x130

struct NexEv {                  /* 32 bytes, fixed layout (abi_v1.h) */
    unsigned type; int win, a, b, c; unsigned seq, pad; u64 ts;
};

static inline i64 sys3(i64 n, i64 a, i64 b, i64 c){
    i64 r;
    __asm__ volatile ("int $0x80"
                      : "=a"(r)
                      : "a"(n), "D"(a), "S"(b), "d"(c)
                      : "rcx", "r11", "memory");
    return r;
}

static void put(const char* s){
    i64 n = 0; while (s[n]) n++;
    sys3(SYS_WRITE, 1, (i64)s, n);
}

/* One row of 420 pixels, INITIALIZED so it lands in .data (not .bss). */
static unsigned int row[420] = {1};

/* Two-row backing store for the ATTACH/COMMIT path.  Deliberately small:
 * the point is that the kernel copies out of USER memory, not that the
 * buffer is a full frame (the blob cap is 64 KiB). */
static unsigned int strip[2 * 420] = {1};

static void blit_row(i64 win, int y){
    for (int x = 0; x < 420; x++){
        unsigned int r = 0, g = 0x18, b = 0x18;
        if (y == 0 || y == 279 || x == 0 || x == 419){
            r = 0xF0; g = 0xF0; b = 0xF0;              /* border      */
        } else {
            r = (unsigned)(16 + (x * 224) / 419);      /* red gradient */
        }
        row[x] = (r << 16) | (g << 8) | b;
    }
    /* packed xywh: x | y<<12 | w<<24 | h<<36  (12 bits each) */
    u64 packed = (u64)0 | ((u64)y << 12) | ((u64)420 << 24) | ((u64)1 << 36);
    i64 rc = sys3(NEX_SYS_SURFACE_BLIT, win, (i64)packed, (i64)row);
    if (rc != 0){
        put("HELLO2_BLIT_FAIL\n");
    }
}

long hello_main(void){
    put("HELLO2_RING3_WIN nexos.app.hello\n");

    static const char title[] = "你好";
    /* packed wh: w | h<<16 */
    i64 win = sys3(NEX_SYS_WIN_CREATE, (i64)title,
                   (i64)((280u << 16) | 420u), 0);
    if (win < 0){
        put("HELLO2_WIN_FAIL rc=");
        // Print the error code
        char buf[32];
        int n = 0;
        i64 v = win;
        if (v < 0) { buf[n++] = '-'; v = -v; }
        char tmp[32]; int tn = 0;
        if (v == 0) tmp[tn++] = '0';
        while (v > 0){ tmp[tn++] = '0' + (v % 10); v /= 10; }
        while (tn--) buf[n++] = tmp[tn];
        buf[n++] = '\n'; buf[n] = 0;
        put(buf);
        return (long)win;
    }
    put("HELLO2_WIN_CREATED\n");

    for (int y = 0; y < 280; y++) blit_row(win, y);
    put("HELLO2_PAINTED\n");

    /* ---- attached-surface path: attach once, commit a rect ---- */
    for (int x = 0; x < 420; x++){
        unsigned int g = (x == 0 || x == 419) ? 0xFF : (unsigned)((x * 255) / 419);
        strip[x]           = (0x00u << 16) | (g << 8) | 0x40u;   /* top row    */
        strip[420 + x]     = (0x40u << 16) | (g << 8) | 0x00u;   /* bottom row */
    }
    i64 ar = sys3(NEX_SYS_SURFACE_ATTACH, win, (i64)strip,
                  (i64)(420u | (2u << 16)));
    if (ar != 0){
        put("HELLO2_ATTACH_FAIL\n");
    } else {
        /* COMMIT names the same rect in source and dest: paste the
         * strip over the gradient's top rows (y=0..1). */
        u64 cr = (u64)0 | ((u64)0 << 12) | ((u64)420 << 24) | ((u64)2 << 36);
        i64 cr_rc = sys3(NEX_SYS_SURFACE_COMMIT, win, (i64)cr, 0);
        if (cr_rc != 0) put("HELLO2_COMMIT_FAIL\n");
        else            put("HELLO2_ATTACH_COMMIT_OK\n");
    }

    struct NexEv ev = {1, 0, 0, 0, 0, 0, 0, 0};
    i64 n = sys3(NEX_SYS_EV_POLL, (i64)&ev, 1, 0);
    if (n == 0) put("HELLO2_EV_POLL_OK\n");
    else        put("HELLO2_EV_POLL_EVENTS\n");

    /* Window intentionally left open (see file header). */
    put("HELLO2_DONE\n");
    return 0x43;                 /* 67 - distinct from the asm payload's 66 */
}
