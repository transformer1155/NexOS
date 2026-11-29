// =====================================================================
//  clr.cpp  -  MiniCLR: a CIL (.NET IL) interpreter for NexOS
// ---------------------------------------------------------------------
//  Managed apps are authored in real C#, compiled by real Roslyn, and
//  flattened by tools/mex_pack.py into a .mex image.  The packer has
//  already resolved every ECMA-335 metadata token into a direct index:
//
//      ldstr  <string index>      call   <method index>
//      ldfld  <byte offset>       ldsfld <static slot>
//      newarr <type index>
//
//  so this file needs no metadata engine at all -- just a loader for a
//  few flat arrays plus an evaluation-stack interpreter.
//
//  Object layout (all references are raw 32-bit pointers, null == 0):
//      normal   [0]=type index  [4..]=fields
//      string   [0]=0xFFFFFFFE  [4]=byte length  [8..]=UTF-8 + NUL
//      array    [0]=0xFFFFFFFD  [4]=count  [8]=elem size  [12..]=data
// =====================================================================
#include "clr.h"
#include "nexos_ai.h"
#include "systemalgo.h"

extern "C" void* kmalloc(uint32_t size);
// Paired release, needed now that a slot can be reused or closed: without it
// every reload leaked one 256 KiB image and one 512 KiB managed heap out of the
// kernel's 16 MiB pool, which only 4 slots can afford a few times.
extern "C" void  kfree(void* ptr);

// ---------------------------------------------------------------------
//  freestanding helpers (this translation unit has no libc)
// ---------------------------------------------------------------------
static inline void outb_(uint16_t p, uint8_t v) {
    __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(p));
}
static void ser(const char* s) { while (*s) outb_(0x3F8, (uint8_t)*s++); }
static void ser_ch(char c)     { outb_(0x3F8, (uint8_t)c); }

static void ser_int(int32_t v) {
    char b[16]; int i = 0;
    if (v < 0) { ser_ch('-'); v = -v; }
    if (v == 0) { ser_ch('0'); return; }
    while (v > 0 && i < 15) { b[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i > 0) ser_ch(b[--i]);
}
static void ser_hex(uint32_t v) {
    const char* h = "0123456789ABCDEF";
    ser("0x");
    for (int i = 28; i >= 0; i -= 4) ser_ch(h[(v >> i) & 0xF]);
}

static int  streq_(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static int  slen_(const char* s) { int n = 0; while (s[n]) n++; return n; }
static void scpy_(char* d, const char* s, int cap) {
    int i = 0; while (s[i] && i < cap - 1) { d[i] = s[i]; i++; } d[i] = 0;
}
static void scat_(char* d, const char* s, int cap) {
    int i = slen_(d); int j = 0;
    while (s[j] && i < cap - 1) d[i++] = s[j++];
    d[i] = 0;
}
static void mcpy_(void* d, const void* s, int n) {
    uint8_t* a = (uint8_t*)d; const uint8_t* b = (const uint8_t*)s;
    for (int i = 0; i < n; i++) a[i] = b[i];
}
static void mset_(void* d, int v, int n) {
    uint8_t* a = (uint8_t*)d; for (int i = 0; i < n; i++) a[i] = (uint8_t)v;
}

// ---------------------------------------------------------------------
//  .mex image format (must match tools/mex_pack.py)
// ---------------------------------------------------------------------
struct MexHeader {
    char     magic[4];       // "MEX1"
    uint32_t version;
    uint32_t entry;
    uint32_t n_methods;
    uint32_t off_methods;
    uint32_t n_types;
    uint32_t off_types;
    uint32_t n_statics;
    uint32_t n_strings;
    uint32_t off_strings;
    uint32_t off_litdata;
    uint32_t litdata_size;
    uint32_t off_code;
    uint32_t code_size;
    uint32_t n_icalls;
    uint32_t off_icalls;
    uint32_t off_names;
    uint32_t pad;
};

struct MexMethod {
    uint32_t code_off;
    uint32_t code_size;
    uint16_t max_stack;
    uint16_t n_locals;
    uint16_t n_args;
    uint16_t flags;          // 1=static 2=icall 4=ctor 8=has return value
    uint32_t icall_id;
    uint32_t decl_type;
    uint32_t name_off;       // "Namespace.Type::Method"
    uint32_t short_off;      // "Method" -- the key for virtual dispatch
};

struct MexType {
    uint32_t inst_size;
    uint32_t name_off;
    uint32_t base_type;
    uint32_t flags;
};

struct MexStr { uint32_t off, len; };

#define MF_STATIC   1
#define MF_ICALL    2
#define MF_CTOR     4
#define MF_HASRET   8
#define MF_ABSTRACT 16   // interface/abstract slot: no IL, no native handler
#define MF_VIRTUAL  32   // participates in callvirt dispatch

#define OBJ_STRING 0xFFFFFFFEu
#define OBJ_ARRAY  0xFFFFFFFDu

// ---------------------------------------------------------------------
//  runtime state
// ---------------------------------------------------------------------
// Maximum .mex image size the CLR will load.
//
// This was 192 KiB (196,608 bytes) and shell.mex grew to 201,237 bytes once the
// media players and the audio status line were added -- 4,629 bytes over.
// clr_load() then reported "truncated image" (clr.cpp:1069) and the managed
// DESKTOP WOULD NOT START AT ALL: a black screen with "Fatal Boot Error -
// Managed shell (shell.mex) failed to load".  Nothing was wrong with the .mex
// or the SFS; the limit was simply below the file.
//
// 256 KiB leaves ~55 KiB of headroom for the next few features.  It is
// kmalloc'd (clr.cpp:1051), not .bss, so the 64-bit kernel's bss ceiling is
// not affected -- which is exactly why raising it is safe here.
// Maximum .mex image size the CLR will load.
//
// shell.mex grew to 201,237 bytes once the media players and the audio status
// line were added, which is 4,629 bytes past the old 192 KiB (196,608) limit.
// clr_load() then reported "truncated image" (clr.cpp:1069) and the managed
// DESKTOP WOULD NOT START: a black screen reading "Fatal Boot Error - Managed
// shell (shell.mex) failed to load".  Nothing was wrong with the .mex or the
// SFS; the cap was simply below the file.
//
// Sized on the 32 BIT build only where there is room.  The 32-bit kernel sits
// 36 bytes below the EBDA at 0x9FC00, so the extra constant must not enlarge
// its image; the 64-bit kernel is the one that runs the Win11 desktop and has
// thousands of bytes spare.
#if defined(__x86_64__)
#define CLR_IMAGE_MAX   (256 * 1024)
#else
// The 32-bit kernel sits ~36 bytes below the EBDA at 0x9FC00, so it must not
// grow AT ALL: keep its original 192 KiB cap.  It never runs shell.mex (the
// Win11 desktop is a 64-bit feature), and clr_load() on that kernel only ever
// loads the small example images, so the cap is not a practical limit there.
#define CLR_IMAGE_MAX   (192 * 1024)
#endif
#define CLR_HEAP_SIZE   (512 * 1024)
#define CLR_STACK_SLOTS 32768
#define CLR_MAX_DEPTH   48
#define CLR_MAX_STRINGS 1024
// Maximum number of internal calls a mex image may reference.  This used to
// be a bare 128 in three places, and the managed shell finally outgrew it:
// adding Host::WallInvalid/PanX/PanY pushed it to 130 and every boot failed
// with "[CLR] fault: too many internal calls" (fatal boot error screen).
// Keep the array, the dispatch bound and the load check in sync via this one
// constant.
#define CLR_MAX_ICALLS 384   // OS API L0-L3 added ~45 InternalCall methods
#define CLR_MAX_STATICS 1024
#define CLR_STEP_LIMIT  20000000

// =====================================================================
//  CLR INSTANCE POOL
// ---------------------------------------------------------------------
//  The CLR used to have exactly one set of these variables, so clr_load()
//  could only ever hold ONE .mex: loading a second image reset g_resident and
//  overwrote g_image, which is why every "app" had to be a stub that asked
//  shell.mex to open its window.
//
//  Each of these is genuinely per-assembly state -- the loaded image, its
//  section pointers, its managed heap, its evaluation stack, its static fields
//  and its icall bindings.  Grouping them into a slot structure lets several
//  assemblies be resident at once (one slot each) while the ~1400 lines of
//  interpreter code below keep using the original names: the accessors
//  immediately after this block redirect every g_* identifier to the CURRENT
//  slot, so no call site had to change.
//
//  What stays GLOBAL on purpose:
//    g_reader        one file reader for the whole CLR
//    g_report        a single human-readable status line
//    g_ext_icalls    host-registered icalls belong to the host, not an image
//    g_vcache / g_clr_trace / g_current_app_id   diagnostics and identity
// =====================================================================
typedef struct ClrVm {
    uint8_t*    image;
    MexHeader*  hdr;
    MexMethod*  methods;
    MexType*    types;
    MexStr*     strtab;
    uint8_t*    code;
    const char* names;
    uint8_t*    litdata;
    uint8_t*    heap;
    uint32_t    heap_used;
    int32_t     stack[CLR_STACK_SLOTS];
    int         sp;
    int32_t     statics[CLR_MAX_STATICS];
    int32_t     strobj[CLR_MAX_STRINGS];
    int16_t     icall_bind[CLR_MAX_ICALLS];
    int         fault;
    uint32_t    steps;
    int         fail_streak;
    int         resident;
    char        name[64];        // .mex basename this slot holds
} ClrVm;

// Slot capacity is defined in clr.h so mforms.cpp, the GUI window table and
// app_registry.h all share one number.  It used to be 4 (shell + 3 apps);
// raising it to 8 gives 7 concurrently resident application images.
//
// Budget (32-bit kernel HEAP_SIZE 128 MiB): ~840 KiB per loaded slot, so 8
// fully loaded slots are ~6.7 MiB.  The 64-bit kernel has a 16 MiB heap, so
// this value must not be raised further without re-checking that budget.
// The old comment claimed ~25 KiB of tables per slot; CLR_STACK_SLOTS is
// 32768 int32 slots (128 KiB), so ClrVm is in fact ~136 KiB.

// The pool MUST NOT live in .bss.
//
// Each ClrVm is ~25 KiB of tables (16 KiB stack + 4 KiB statics + 4 KiB string
// objects + 384 B bindings), so four of them is ~100 KiB of .bss -- and the
// 64-bit kernel's .bss has to end below HEAP_START (0x500000).  Declaring the
// pool as an array pushed the image over: the linker refused with
// "kernel64 .bss overruns HEAP_START".
//
// Allocated on first use instead.  The cost is one kmalloc of ~100 KiB at
// startup, which the 16 MiB kernel heap can trivially afford, and every slot's
// own image/heap was already kmalloc'd anyway.
static ClrVm* g_vm_pool = 0;           // kmalloc'd CLR_MAX_VMS slots
static ClrVm* g_cur     = 0;           // slot 0 once the pool exists
static int    g_vm_count = 0;

// Returns the pool, allocating it on first use.  0 means "out of memory", which
// every caller must treat as a hard CLR failure rather than dereferencing NULL.
static ClrVm* vm_pool_ensure(void) {
    if (g_vm_pool) return g_vm_pool;
    ClrVm* p = (ClrVm*)kmalloc((uint32_t)(sizeof(ClrVm) * CLR_MAX_VMS));
    if (!p) return 0;
    for (int i = 0; i < CLR_MAX_VMS; i++) {
        ClrVm* v = &p[i];
        v->image = 0; v->hdr = 0; v->methods = 0; v->types = 0; v->strtab = 0;
        v->code = 0; v->names = 0; v->litdata = 0; v->heap = 0;
        v->heap_used = 0; v->sp = 0; v->fault = 0; v->steps = 0;
        v->fail_streak = 0; v->resident = 0; v->name[0] = 0;
    }
    g_vm_pool = p;
    g_cur = &p[0];
    return p;
}

static clr_read_fn  g_reader = 0;
static char         g_report[512];

// ---- per-slot state, redirected ------------------------------------
// Every existing reference to these names now resolves through g_cur, so the
// interpreter stays byte-for-byte the same code.
#define g_image      (g_cur->image)
#define g_hdr        (g_cur->hdr)
#define g_methods    (g_cur->methods)
#define g_types      (g_cur->types)
#define g_strtab     (g_cur->strtab)
#define g_code       (g_cur->code)
#define g_names      (g_cur->names)
#define g_litdata    (g_cur->litdata)
#define g_heap       (g_cur->heap)
#define g_heap_used  (g_cur->heap_used)
#define g_stack      (g_cur->stack)
#define g_sp         (g_cur->sp)
#define g_statics    (g_cur->statics)
#define g_strobj     (g_cur->strobj)
#define g_icall_bind (g_cur->icall_bind)
#define g_fault      (g_cur->fault)
#define g_steps      (g_cur->steps)
#define g_fail_streak (g_cur->fail_streak)
#define g_resident   (g_cur->resident)

// DIAG-ONLY: when non-zero, every clr_call / native icall prints its name to
// the serial log.  Used to pinpoint a triple-fault inside the managed desktop
// paint (mforms_paint_desktop sets this around its PaintDesktop call).
int g_clr_trace = 0;

// DIAG: last method index + IL offset at the moment of a fault, for pinning
// down "array index out of range" style crashes inside the managed shell.
static uint32_t g_dbg_mi = 0;
static uint32_t g_dbg_pc = 0;

// g_fault / g_steps / g_fail_streak live in the slot struct (see the pool
// above); only g_report stays global because it is the CLR-wide status line.

// Consecutive clr_call failures before the image is declared dead.  A single
// fault is treated as recoverable (see clr_call): the managed shell is a
// long-lived resident image and one bad frame must not retire it.
#define CLR_FAIL_STREAK_MAX 12
// (g_fail_streak is per-slot; see the pool)

static const char* mex_name(uint32_t off) { return g_names + off; }

// APMS lives in the 64-bit kernel (kernel64.cpp / .attic64/apms.inc).  The
// 32-bit kernel has no APMS, so the hook is compiled in only for the 64-bit
// CLR object; the linker resolves it against kernel64.o.
#if defined(__x86_64__)
extern "C" void apms_on_clr_fault(const char* msg);
#endif

static void fault(const char* msg) {
    if (g_fault) return;
    g_fault = 1;
    scpy_(g_report, "CLR fault: ", sizeof(g_report));
    scat_(g_report, msg, sizeof(g_report));
    ser("[CLR] fault: "); ser(msg); ser("\n");
#if defined(__x86_64__)
    // clr.cpp writes straight to the UART (ser()), so hooking serial_puts()
    // alone would miss every managed-layer exception.  Record it explicitly.
    apms_on_clr_fault(msg);
#endif
}

// ---------------------------------------------------------------------
//  managed heap - bump allocator (no GC; apps are short lived)
// ---------------------------------------------------------------------
static uint8_t* heap_alloc(uint32_t size) {
    size = (size + 3) & ~3u;
    if (g_heap_used + size > CLR_HEAP_SIZE) {
        fault("managed heap exhausted");
        return 0;
    }
    uint8_t* p = g_heap + g_heap_used;
    g_heap_used += size;
    mset_(p, 0, (int)size);
    return p;
}

static int32_t make_string(const char* utf8, int len) {
    uint8_t* o = heap_alloc(8 + (uint32_t)len + 1);
    if (!o) return 0;
    *(uint32_t*)o = OBJ_STRING;
    *(uint32_t*)(o + 4) = (uint32_t)len;
    mcpy_(o + 8, utf8, len);
    o[8 + len] = 0;
    return (int32_t)(uint32_t)o;
}

static const char* str_data(int32_t s) { return (const char*)(uint32_t)s + 8; }
static int32_t     str_len(int32_t s)  { return (int32_t)*(uint32_t*)((uint32_t)s + 4); }

// =====================================================================
//  internal calls -- the managed <-> native boundary
//  Names must match the [MethodImpl(InternalCall)] declarations in
//  csharp/NexOS.Core/Sys.cs
// =====================================================================
typedef int32_t (*IcallFn)(int32_t* a);

static int32_t ic_print(int32_t* a) {
    if (a[0]) ser(str_data(a[0]));
    return 0;
}
static int32_t ic_print_int(int32_t* a) { ser_int(a[0]); return 0; }
static int32_t ic_print_char(int32_t* a) { ser_ch((char)a[0]); return 0; }

static int32_t ic_str_len(int32_t* a) { return a[0] ? str_len(a[0]) : 0; }

static int32_t ic_str_char_at(int32_t* a) {
    if (!a[0]) return 0;
    int32_t n = str_len(a[0]);
    if (a[1] < 0 || a[1] >= n) return 0;
    return (int32_t)(uint8_t)str_data(a[0])[a[1]];
}

static int32_t ic_str_concat(int32_t* a) {
    int la = a[0] ? str_len(a[0]) : 0;
    int lb = a[1] ? str_len(a[1]) : 0;
    uint8_t* o = heap_alloc(8 + (uint32_t)(la + lb) + 1);
    if (!o) return 0;
    *(uint32_t*)o = OBJ_STRING;
    *(uint32_t*)(o + 4) = (uint32_t)(la + lb);
    if (la) mcpy_(o + 8, str_data(a[0]), la);
    if (lb) mcpy_(o + 8 + la, str_data(a[1]), lb);
    o[8 + la + lb] = 0;
    return (int32_t)(uint32_t)o;
}

// Substring in a single allocation.
//
// The managed side used to build substrings with a per-character StrConcat
// loop.  On a bump allocator with no GC that costs O(n^2) BYTES: flattening
// a 2 KB `agent run` transcript allocated ~2 MB and blew the 512 KB managed
// heap, which faulted the whole shell (see clr_call's failure streak).
static int32_t ic_str_sub(int32_t* a) {
    if (!a[0]) return 0;
    int n = str_len(a[0]);
    int s = a[1], l = a[2];
    if (s < 0) s = 0;
    if (s > n) s = n;
    if (l < 0) l = 0;
    if (s + l > n) l = n - s;
    return make_string(str_data(a[0]) + s, l);
}

// Collapse every control byte (CR/LF/TAB/...) to a space, one allocation.
// Same motivation as ic_str_sub: the managed flatten loop was quadratic.
static int32_t ic_str_flat(int32_t* a) {
    if (!a[0]) return 0;
    int n = str_len(a[0]);
    uint8_t* o = heap_alloc(8 + (uint32_t)n + 1);
    if (!o) return 0;
    *(uint32_t*)o = OBJ_STRING;
    *(uint32_t*)(o + 4) = (uint32_t)n;
    const char* p = str_data(a[0]);
    for (int i = 0; i < n; i++) {
        uint8_t c = (uint8_t)p[i];
        o[8 + i] = (c < 0x20 || c == 0x7F) ? (uint8_t)' ' : c;
    }
    o[8 + n] = 0;
    return (int32_t)(uint32_t)o;
}

static int32_t ic_str_eq(int32_t* a) {
    // null-safe UTF-8 byte compare; both null => equal, one null => not.
    if (a[0] == a[1]) return 1;            // same ref (covers both null)
    if (!a[0] || !a[1]) return 0;
    int la = str_len(a[0]);
    int lb = str_len(a[1]);
    if (la != lb) return 0;
    const char* pa = str_data(a[0]);
    const char* pb = str_data(a[1]);
    for (int i = 0; i < la; i++) if (pa[i] != pb[i]) return 0;
    return 1;
}

static int32_t ic_int_to_str(int32_t* a) {
    char b[16]; int i = 0; int32_t v = a[0]; int neg = 0;
    if (v < 0) { neg = 1; v = -v; }
    if (v == 0) b[i++] = '0';
    while (v > 0 && i < 15) { b[i++] = (char)('0' + (v % 10)); v /= 10; }
    char out[18]; int j = 0;
    if (neg) out[j++] = '-';
    while (i > 0) out[j++] = b[--i];
    out[j] = 0;
    return make_string(out, j);
}

static int32_t ic_tick_count(int32_t* a) {
    (void)a;
    uint32_t t;
    __asm__ volatile("rdtsc" : "=a"(t) :: "edx");
    return (int32_t)(t >> 10);
}

struct IcallEntry { const char* name; IcallFn fn; };

// Slots for subsystems that layer on top of the CLR (the managed GUI
// shell registers ~40 of these).  Kept separate from the built-in table
// so clr.cpp never has to know what they are.
// The host registers one entry per row of mforms.cpp's g_regs[] table
// (~110 rows today).  At 96 the LAST rows silently failed to register
// (clr_register_icall returns -1) and any call to them -- Host::SetPixel from
// Theme.ApplyPixel at startup, SetWindowTransparent, the Linux WebView set --
// faulted the whole managed shell ("mforms NOT ready").  256 leaves headroom
// for a while; the table itself is the real limit.
#define CLR_MAX_EXT_ICALLS 320   // UI API + OS API L0-L3 + arch hot-swap + text render sizing
struct ExtIcall { const char* name; IcallFn fn; };
static ExtIcall g_ext_icalls[CLR_MAX_EXT_ICALLS];
static int      g_ext_icall_count = 0;

extern "C" int clr_register_icall(const char* fqname, clr_icall_fn fn) {
    if (g_ext_icall_count >= CLR_MAX_EXT_ICALLS) return -1;
    // Re-registering the same name replaces the handler; the GUI may be
    // torn down and rebuilt without leaking slots.
    for (int i = 0; i < g_ext_icall_count; i++) {
        if (streq_(g_ext_icalls[i].name, fqname)) {
            g_ext_icalls[i].fn = (IcallFn)fn;
            return 0;
        }
    }
    g_ext_icalls[g_ext_icall_count].name = fqname;
    g_ext_icalls[g_ext_icall_count].fn   = (IcallFn)fn;
    g_ext_icall_count++;
    return 0;
}

// ---- NexOS.AI / NexOS.MCP icalls (kernel side) ----
// Trusted resident identity: the basename of the .mex booted by
// clr_run_resident.  mcp_dispatch_request uses THIS as the caller id,
// never the managed-side hint, so an app cannot spoof who it is.
static char g_current_app_id[64] = {0};

static int32_t ai_mk_cstr(const char* src) {
    int n = 0; while (src && src[n]) n++;
    uint8_t* o = heap_alloc(8 + (uint32_t)n + 1);
    if (!o) return 0;
    *(uint32_t*)o = OBJ_STRING;
    *(uint32_t*)(o + 4) = (uint32_t)n;
    if (n) mcpy_(o + 8, src, n);
    o[8 + n] = 0;
    return (int32_t)(uint32_t)o;
}

static int32_t ic_ai_get_mode(int32_t* a) { (void)a; return (int32_t)get_mode(); }

static int32_t ic_ai_set_mode(int32_t* a) { set_mode(a[0]); return 0; }

static int32_t ic_ai_quota(int32_t* a) { (void)a; return (int32_t)quota_remaining(); }

static int32_t ic_ai_request(int32_t* a) {
    const char* prompt = a[0] ? str_data(a[0]) : "";
    int mode = a[1];
    static char out[2048];   /* remote answers are longer than the Markov stub */
    ai_request(prompt, mode, out, (int)sizeof(out));
    return ai_mk_cstr(out);
}

/* ---- OpenAI-compatible protocol: raw JSON in, raw JSON out ----
 * Keys, provider routing and quota all live in the host gateway.  These
 * icalls are pure transport so the MiniCLR interpreter needs no JSON,
 * socket or crypto support of its own.  Buffers are static because the
 * freestanding kernel has no per-call heap for managed strings. */
static int32_t ic_ai_openai_chat(int32_t* a) {
    const char* req = a[0] ? str_data(a[0]) : "";
    static char out[4096];
    ai_openai_chat(req, out, (int)sizeof(out));
    return ai_mk_cstr(out);
}

static int32_t ic_ai_list_models(int32_t* a) {
    (void)a;
    static char out[4096];
    ai_list_models(out, (int)sizeof(out));
    return ai_mk_cstr(out);
}

static int32_t ic_ai_get_quota(int32_t* a) {
    const char* p = a[0] ? str_data(a[0]) : "";
    static char out[2048];
    ai_platform_quota(p, out, (int)sizeof(out));
    return ai_mk_cstr(out);
}

static int32_t ic_ai_add_model(int32_t* a) {
    const char* spec = a[0] ? str_data(a[0]) : "";
    static char out[1024];
    ai_add_model(spec, out, (int)sizeof(out));
    return ai_mk_cstr(out);
}

static int32_t ic_mcp_myid(int32_t* a) { (void)a; return ai_mk_cstr(g_current_app_id); }

static int32_t ic_mcp_call(int32_t* a) {
    const char* tgt  = a[0] ? str_data(a[0]) : "";
    const char* tool = a[1] ? str_data(a[1]) : "";
    const char* args = a[2] ? str_data(a[2]) : "";
    const char* r = mcp_dispatch_request(g_current_app_id, tgt, tool, args);
    return ai_mk_cstr(r);
}


// ---------------------------------------------------------------------
//  NexOS.SystemAlgo  --  system-level algorithm service
// ---------------------------------------------------------------------
//  Managed int[] arguments arrive as a raw pointer to the object header:
//    [0]=OBJ_ARRAY  [4]=count  [8]=elemSize  [12..]=int32 data
//  Caller-supplied output arrays are written in place (the managed heap
//  is reset every GUI frame, so icalls never return a fresh array).
static inline int32_t arr_len(int32_t obj) {
    return obj ? (int32_t)*(uint32_t*)((uint32_t)obj + 4) : 0;
}
static inline int32_t* arr_data(int32_t obj) {
    return (int32_t*)((uint32_t)obj + 12);
}

// ---- exported for osapi.cpp (L3 file layer) --------------------------
int clr_arr_len(int32_t obj)      { return arr_len(obj); }
int32_t* clr_arr_data(int32_t obj){ return arr_data(obj); }

static int32_t ic_sa_spatial_create(int32_t* a) {
    return sa_spatial_create(a[0], a[1]);
}
static int32_t ic_sa_spatial_insert(int32_t* a) {
    return sa_spatial_insert(a[0], a[1], a[2], a[3], a[4]);
}
static int32_t ic_sa_spatial_query(int32_t* a) {
    return sa_spatial_query(a[0], a[1], a[2], a[3], a[4],
                            a[5] ? arr_data(a[5]) : 0, a[6]);
}
static int32_t ic_sa_spatial_destroy(int32_t* a) {
    sa_spatial_destroy(a[0]); return 0;
}
static int32_t ic_sa_astar(int32_t* a) {
    return sa_astar(a[0], a[1], a[2] ? arr_data(a[2]) : 0,
                    a[3], a[4], a[5], a[6],
                    a[7] ? arr_data(a[7]) : 0, arr_len(a[7]));
}
static int32_t ic_sa_dot(int32_t* a) {
    return sa_dot(a[0] ? arr_data(a[0]) : 0, arr_len(a[0]),
                  a[1] ? arr_data(a[1]) : 0, arr_len(a[1]));
}
static int32_t ic_sa_cosine(int32_t* a) {
    return sa_cosine(a[0] ? arr_data(a[0]) : 0, arr_len(a[0]),
                     a[1] ? arr_data(a[1]) : 0, arr_len(a[1]));
}
static int32_t ic_sa_levenshtein(int32_t* a) {
    return sa_levenshtein(a[0] ? str_data(a[0]) : 0, a[0] ? str_len(a[0]) : 0,
                          a[1] ? str_data(a[1]) : 0, a[1] ? str_len(a[1]) : 0);
}
static int32_t ic_sa_bloom_create(int32_t* a) { return sa_bloom_create(a[0]); }
static int32_t ic_sa_bloom_add(int32_t* a) {
    sa_bloom_add(a[0], a[1] ? str_data(a[1]) : 0, a[1] ? str_len(a[1]) : 0);
    return 0;
}
static int32_t ic_sa_bloom_contains(int32_t* a) {
    return sa_bloom_contains(a[0], a[1] ? str_data(a[1]) : 0, a[1] ? str_len(a[1]) : 0);
}
static int32_t ic_sa_bloom_destroy(int32_t* a) { sa_bloom_destroy(a[0]); return 0; }
static int32_t ic_sa_lru_create(int32_t* a) { return sa_lru_create(a[0]); }
static int32_t ic_sa_lru_put(int32_t* a) { sa_lru_put(a[0], a[1], a[2]); return 0; }
static int32_t ic_sa_lru_get(int32_t* a) { return sa_lru_get(a[0], a[1]); }
static int32_t ic_sa_lru_contains(int32_t* a) { return sa_lru_contains(a[0], a[1]); }
static int32_t ic_sa_lru_destroy(int32_t* a) { sa_lru_destroy(a[0]); return 0; }
static int32_t ic_sa_sort(int32_t* a) {
    if (a[0]) sa_sort(arr_data(a[0]), arr_len(a[0]));
    return 0;
}
static int32_t ic_sa_topk(int32_t* a) {
    return sa_topk(a[0] ? arr_data(a[0]) : 0, arr_len(a[0]), a[1],
                   a[2] ? arr_data(a[2]) : 0, arr_len(a[2]));
}
static const IcallEntry g_icalls[] = {
    { "NexOS.Sys::Print",      ic_print       },
    { "NexOS.Sys::PrintInt",   ic_print_int   },
    { "NexOS.Sys::PrintChar",  ic_print_char  },
    { "NexOS.Sys::StrConcat",  ic_str_concat  },
    { "NexOS.Sys::StrCharAt",  ic_str_char_at },
    { "NexOS.Sys::StrLen",     ic_str_len     },
    { "NexOS.Sys::StrSub",     ic_str_sub     },
    { "NexOS.Sys::StrFlat",    ic_str_flat    },
    { "NexOS.Sys::StrEq",      ic_str_eq      },
    { "NexOS.Sys::IntToStr",   ic_int_to_str  },
    { "NexOS.Sys::TickCount",  ic_tick_count  },
    { "NexOS.AI::GetMode",           ic_ai_get_mode      },
    { "NexOS.AI::SetMode",           ic_ai_set_mode      },
    { "NexOS.AI::Request",           ic_ai_request       },
    { "NexOS.AI::GetRemainingQuota", ic_ai_quota         },
    { "NexOS.AI::OpenAIChat",        ic_ai_openai_chat   },
    { "NexOS.AI::ListModels",        ic_ai_list_models   },
    { "NexOS.AI::GetQuota",          ic_ai_get_quota     },
    { "NexOS.AI::AddModel",          ic_ai_add_model     },
    { "NexOS.MCP::MyAppId",          ic_mcp_myid         },
    { "NexOS.MCP::CallTool",         ic_mcp_call         },
    { "NexOS.SystemAlgo::SpatialCreate",   ic_sa_spatial_create },
    { "NexOS.SystemAlgo::SpatialInsert",   ic_sa_spatial_insert },
    { "NexOS.SystemAlgo::SpatialQueryRadius", ic_sa_spatial_query },
    { "NexOS.SystemAlgo::SpatialDestroy",  ic_sa_spatial_destroy },
    { "NexOS.SystemAlgo::AStar",           ic_sa_astar },
    { "NexOS.SystemAlgo::DotProduct",      ic_sa_dot },
    { "NexOS.SystemAlgo::CosineSimilarity", ic_sa_cosine },
    { "NexOS.SystemAlgo::Levenshtein",     ic_sa_levenshtein },
    { "NexOS.SystemAlgo::BloomCreate",     ic_sa_bloom_create },
    { "NexOS.SystemAlgo::BloomAdd",        ic_sa_bloom_add },
    { "NexOS.SystemAlgo::BloomContains",   ic_sa_bloom_contains },
    { "NexOS.SystemAlgo::BloomDestroy",    ic_sa_bloom_destroy },
    { "NexOS.SystemAlgo::LruCreate",       ic_sa_lru_create },
    { "NexOS.SystemAlgo::LruPut",          ic_sa_lru_put },
    { "NexOS.SystemAlgo::LruGet",          ic_sa_lru_get },
    { "NexOS.SystemAlgo::LruContains",     ic_sa_lru_contains },
    { "NexOS.SystemAlgo::LruDestroy",      ic_sa_lru_destroy },
    { "NexOS.SystemAlgo::Sort",            ic_sa_sort },
    { "NexOS.SystemAlgo::TopK",            ic_sa_topk },
};
static const int G_ICALL_COUNT = (int)(sizeof(g_icalls) / sizeof(g_icalls[0]));

// =====================================================================
//  interpreter
// =====================================================================
static inline uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint16_t rd16(const uint8_t* p) {
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

static int exec_method(uint32_t midx, int depth);

// ---------------------------------------------------------------------
//  virtual dispatch
// ---------------------------------------------------------------------
//  The packer does not build vtables, so `callvirt` resolves by walking
//  the receiver's type chain looking for a method with the same short
//  name and arity as the statically referenced one.  That is exactly the
//  C# override rule for the subset we compile (no overloaded virtuals,
//  no explicit interface implementations).
//
//  A repaint issues thousands of callvirts per frame, so a walk over the
//  whole method table each time would be far too slow.  A direct-mapped
//  cache keyed on (token, receiver type) makes the steady state O(1).
// ---------------------------------------------------------------------
#define VCACHE_SIZE 512
struct VCacheEntry { uint32_t token, type, target; };
static VCacheEntry g_vcache[VCACHE_SIZE];
static int         g_vcache_init = 0;

static void vcache_clear(void) {
    for (int i = 0; i < VCACHE_SIZE; i++) {
        g_vcache[i].token = 0xFFFFFFFFu;
        g_vcache[i].type  = 0xFFFFFFFFu;
        g_vcache[i].target = 0;
    }
    g_vcache_init = 1;
}

static uint32_t resolve_virtual(uint32_t token, uint32_t rtype) {
    if (!g_vcache_init) vcache_clear();

    uint32_t h = (token * 31u + rtype * 131u) & (VCACHE_SIZE - 1);
    VCacheEntry* e = &g_vcache[h];
    if (e->token == token && e->type == rtype) return e->target;

    const MexMethod* base = &g_methods[token];
    const char* want = mex_name(base->short_off);
    const uint16_t arity = base->n_args;

    // Walk from the most-derived type up towards the root; the first
    // matching declaration wins, which is the override closest to the
    // dynamic type.
    uint32_t found = token;
    uint32_t t = rtype;
    int guard = 0;
    while (t < g_hdr->n_types && guard++ < 32) {
        for (uint32_t i = 0; i < g_hdr->n_methods; i++) {
            const MexMethod* c = &g_methods[i];
            if (c->decl_type != t) continue;
            if (c->n_args != arity) continue;
            if (c->flags & MF_STATIC) continue;
            if (!streq_(mex_name(c->short_off), want)) continue;
            found = i;
            goto done;
        }
        t = g_types[t].base_type;
    }
done:
    e->token = token; e->type = rtype; e->target = found;
    return found;
}

static int call_icall(const MexMethod* m, int32_t* args, int32_t* out) {
    if (g_clr_trace) { ser("[icall] "); ser(mex_name(m->name_off)); ser("\n"); }
    uint32_t id = m->icall_id;
    if (id >= CLR_MAX_ICALLS || g_icall_bind[id] == -1) {
        char buf[128];
        scpy_(buf, "unbound internal call ", sizeof(buf));
        scat_(buf, mex_name(m->name_off), sizeof(buf));
        fault(buf);
        return -1;
    }
    int b = g_icall_bind[id];
    *out = (b >= 0) ? g_icalls[b].fn(args)
                    : g_ext_icalls[-b - 2].fn(args);
    return 0;
}

static int exec_method(uint32_t midx, int depth) {
    if (depth > CLR_MAX_DEPTH) { fault("call stack too deep"); return -1; }
    if (midx >= g_hdr->n_methods) { fault("bad method index"); return -1; }

    const MexMethod* m = &g_methods[midx];
    g_dbg_mi = midx;
    const int nargs = m->n_args;
    // n_args comes from metadata, and call/callvirt/newobj never verified the
    // caller actually pushed that many values.  Without this, g_sp - nargs can
    // point before the stack and every args[i] access is out of bounds.
    if (nargs < 0 || nargs > g_sp) { fault("bad argument count"); return -1; }
    int32_t* args = &g_stack[g_sp - nargs];
    const int frame_base = g_sp - nargs;

    // ---- internal call: no IL body -----------------------------
    if (m->flags & MF_ICALL) {
        int32_t r = 0;
        if (call_icall(m, args, &r) < 0) return -1;
        g_sp = frame_base;
        if (m->flags & MF_HASRET) g_stack[g_sp++] = r;
        return 0;
    }

    if (m->code_size == 0) {
        // Abstract/interface slot, or an empty body.  An abstract slot
        // reached through a direct `call` means the packer could not
        // devirtualise it; that is a real bug, so say so loudly instead
        // of silently returning a bogus zero.
        if (m->flags & MF_ABSTRACT) {
            fault("call to abstract method");
            ser("       "); ser(mex_name(m->name_off)); ser("\n");
            return -1;
        }
        g_sp = frame_base;
        if (m->flags & MF_HASRET) g_stack[g_sp++] = 0;
        return 0;
    }

    // ---- frame layout: [args][locals][eval stack] ---------------
    // Bound the WHOLE frame before touching it.  n_locals is a uint16 taken
    // straight from the file (up to 65535) while g_stack has CLR_STACK_SLOTS
    // entries, so the zeroing loop below used to run off the end of the stack
    // before any check executed.
    if ((uint32_t)g_sp + (uint32_t)m->n_locals + (uint32_t)m->max_stack + 8u
        >= (uint32_t)CLR_STACK_SLOTS) {
        fault("stack frame overflow");
        return -1;
    }
    int32_t* locals = &g_stack[g_sp];
    for (int i = 0; i < m->n_locals; i++) g_stack[g_sp + i] = 0;
    g_sp += m->n_locals;
    const int eval_base = g_sp;

    const uint8_t* il = g_code + m->code_off;
    const uint32_t n  = m->code_size;
    uint32_t pc = 0;

    // Bounded push/pop.  PUSH used to be a bare `g_stack[g_sp++] = v`, so a
    // loop of `ldc.i4; br` could walk g_sp past the end of g_stack and keep
    // writing; POP could underflow below the frame (e.g. `dup` at g_sp==0
    // read g_stack[-1]).
    #define PUSH(v)                                                        \
        do {                                                               \
            if ((uint32_t)g_sp >= (uint32_t)CLR_STACK_SLOTS) {             \
                fault("evaluation stack overflow"); return -1;             \
            }                                                              \
            g_stack[g_sp++] = (int32_t)(v);                                \
        } while (0)
    #define POP()                                                          \
        (g_sp > eval_base ? g_stack[--g_sp]                                \
                          : (fault("evaluation stack underflow"), (int32_t)0))

    while (pc < n) {
        g_dbg_pc = pc;
        if (g_fault) return -1;
        if (++g_steps > CLR_STEP_LIMIT) { fault("step limit exceeded"); return -1; }

        uint8_t op = il[pc++];
        switch (op) {

        case 0x00: break;                                   // nop
        case 0x01: break;                                   // break

        // ---- load argument ------------------------------------
        case 0x02: case 0x03: case 0x04: case 0x05:
            PUSH(args[op - 0x02]); break;
        case 0x0E: PUSH(args[il[pc++]]); break;             // ldarg.s
        case 0x10: { uint8_t i = il[pc++]; args[i] = POP(); } break;  // starg.s

        // ---- load / store local -------------------------------
        case 0x06: case 0x07: case 0x08: case 0x09:
            PUSH(locals[op - 0x06]); break;
        case 0x0A: case 0x0B: case 0x0C: case 0x0D:
            locals[op - 0x0A] = POP(); break;
        case 0x11: PUSH(locals[il[pc++]]); break;           // ldloc.s
        case 0x13: { uint8_t i = il[pc++]; locals[i] = POP(); } break; // stloc.s

        // ---- constants ----------------------------------------
        case 0x14: PUSH(0); break;                          // ldnull
        case 0x15: PUSH(-1); break;                         // ldc.i4.m1
        case 0x16: case 0x17: case 0x18: case 0x19:
        case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E:
            PUSH((int32_t)op - 0x16); break;                // ldc.i4.0..8
        case 0x1F: PUSH((int32_t)(int8_t)il[pc++]); break;  // ldc.i4.s
        case 0x20: PUSH((int32_t)rd32(il + pc)); pc += 4; break;  // ldc.i4

        case 0x25: { int32_t v = g_stack[g_sp - 1]; PUSH(v); } break;  // dup
        case 0x26: g_sp--; break;                           // pop

        // ---- calls --------------------------------------------
        case 0x28: {                                        // call
            uint32_t t = rd32(il + pc); pc += 4;
            if (t >= g_hdr->n_methods) {
                ser("[CLR] call: bad token "); ser_int(t);
                ser(" >= "); ser_int(g_hdr->n_methods);
                ser(" in "); ser(mex_name(m->name_off)); ser("\n");
                fault("call: bad token"); return -1;
            }
            if (exec_method(t, depth + 1) < 0) return -1;
        } break;

        case 0x6F: {                                        // callvirt
            uint32_t t = rd32(il + pc); pc += 4;
            if (t >= g_hdr->n_methods) { fault("callvirt: bad token"); return -1; }
            const MexMethod* cm = &g_methods[t];
            uint32_t target = t;
            if (cm->flags & MF_VIRTUAL) {
                int na = cm->n_args;
                if (na > 0 && g_sp >= na) {
                    uint32_t self = (uint32_t)g_stack[g_sp - na];
                    if (!self) { fault("callvirt on null reference"); return -1; }
                    uint32_t rt = *(uint32_t*)self;
                    // strings and arrays carry sentinel headers, not type ids
                    if (rt < g_hdr->n_types) target = resolve_virtual(t, rt);
                }
            }
            if (exec_method(target, depth + 1) < 0) return -1;
        } break;

        case 0x73: {                                        // newobj
            uint32_t t = rd32(il + pc); pc += 4;
            if (t >= g_hdr->n_methods) { fault("newobj: bad ctor"); return -1; }
            const MexMethod* ctor = &g_methods[t];
            uint32_t ti = ctor->decl_type;
            uint32_t sz = (ti < g_hdr->n_types) ? g_types[ti].inst_size : 4;
            if (sz < 4) sz = 4;
            uint8_t* obj = heap_alloc(sz);
            if (!obj) return -1;
            *(uint32_t*)obj = ti;
            // stack holds the ctor parameters; splice 'this' in below them
            int nparam = ctor->n_args - 1;
            if (nparam < 0) nparam = 0;
            for (int i = 0; i < nparam; i++)
                g_stack[g_sp - i] = g_stack[g_sp - i - 1];
            g_stack[g_sp - nparam] = (int32_t)(uint32_t)obj;
            g_sp++;
            if (exec_method(t, depth + 1) < 0) return -1;
            PUSH((uint32_t)obj);
        } break;

        case 0x2A: {                                        // ret
            int32_t rv = 0;
            if (m->flags & MF_HASRET) rv = POP();
            g_sp = frame_base;
            if (m->flags & MF_HASRET) g_stack[g_sp++] = rv;
            return 0;
        }

        // ---- branches -----------------------------------------
        case 0x2B: { int8_t d = (int8_t)il[pc++]; pc += d; } break;   // br.s
        case 0x2C: { int8_t d = (int8_t)il[pc++]; if (POP() == 0) pc += d; } break;
        case 0x2D: { int8_t d = (int8_t)il[pc++]; if (POP() != 0) pc += d; } break;
        case 0x2E: { int8_t d = (int8_t)il[pc++]; int32_t b=POP(),a=POP(); if (a==b) pc+=d; } break;
        case 0x2F: { int8_t d = (int8_t)il[pc++]; int32_t b=POP(),a=POP(); if (a>=b) pc+=d; } break;
        case 0x30: { int8_t d = (int8_t)il[pc++]; int32_t b=POP(),a=POP(); if (a>b)  pc+=d; } break;
        case 0x31: { int8_t d = (int8_t)il[pc++]; int32_t b=POP(),a=POP(); if (a<=b) pc+=d; } break;
        case 0x32: { int8_t d = (int8_t)il[pc++]; int32_t b=POP(),a=POP(); if (a<b)  pc+=d; } break;
        case 0x33: { int8_t d = (int8_t)il[pc++]; int32_t b=POP(),a=POP(); if (a!=b) pc+=d; } break;
        case 0x34: { int8_t d = (int8_t)il[pc++]; uint32_t b=POP(),a=POP(); if (a>=b) pc+=d; } break;
        case 0x35: { int8_t d = (int8_t)il[pc++]; uint32_t b=POP(),a=POP(); if (a>b)  pc+=d; } break;
        case 0x36: { int8_t d = (int8_t)il[pc++]; uint32_t b=POP(),a=POP(); if (a<=b) pc+=d; } break;
        case 0x37: { int8_t d = (int8_t)il[pc++]; uint32_t b=POP(),a=POP(); if (a<b)  pc+=d; } break;

        case 0x38: { int32_t d = (int32_t)rd32(il+pc); pc += 4; pc += d; } break;
        case 0x39: { int32_t d = (int32_t)rd32(il+pc); pc += 4; if (POP()==0) pc+=d; } break;
        case 0x3A: { int32_t d = (int32_t)rd32(il+pc); pc += 4; if (POP()!=0) pc+=d; } break;
        case 0x3B: { int32_t d = (int32_t)rd32(il+pc); pc += 4; int32_t b=POP(),a=POP(); if (a==b) pc+=d; } break;
        case 0x3C: { int32_t d = (int32_t)rd32(il+pc); pc += 4; int32_t b=POP(),a=POP(); if (a>=b) pc+=d; } break;
        case 0x3D: { int32_t d = (int32_t)rd32(il+pc); pc += 4; int32_t b=POP(),a=POP(); if (a>b)  pc+=d; } break;
        case 0x3E: { int32_t d = (int32_t)rd32(il+pc); pc += 4; int32_t b=POP(),a=POP(); if (a<=b) pc+=d; } break;
        case 0x3F: { int32_t d = (int32_t)rd32(il+pc); pc += 4; int32_t b=POP(),a=POP(); if (a<b)  pc+=d; } break;
        case 0x40: { int32_t d = (int32_t)rd32(il+pc); pc += 4; int32_t b=POP(),a=POP(); if (a!=b) pc+=d; } break;
        case 0x41: { int32_t d = (int32_t)rd32(il+pc); pc += 4; uint32_t b=POP(),a=POP(); if (a>=b) pc+=d; } break;
        case 0x42: { int32_t d = (int32_t)rd32(il+pc); pc += 4; uint32_t b=POP(),a=POP(); if (a>b)  pc+=d; } break;
        case 0x43: { int32_t d = (int32_t)rd32(il+pc); pc += 4; uint32_t b=POP(),a=POP(); if (a<=b) pc+=d; } break;
        case 0x44: { int32_t d = (int32_t)rd32(il+pc); pc += 4; uint32_t b=POP(),a=POP(); if (a<b)  pc+=d; } break;

        case 0x45: {                                        // switch
            uint32_t cnt = rd32(il + pc); pc += 4;
            uint32_t tblbase = pc;
            // cnt comes from the image: `pc += 4*cnt` can wrap, and the jump
            // table itself may lie past the end of this method's IL, so the
            // rd32() below would read outside the code.
            if (cnt > (0xFFFFFFFFu / 4u) ||
                (uint64_t)tblbase + (uint64_t)cnt * 4u > (uint64_t)n) {
                fault("bad switch table"); return -1;
            }
            pc += 4 * cnt;
            int32_t v = POP();
            if (v >= 0 && (uint32_t)v < cnt)
                pc += (int32_t)rd32(il + tblbase + 4 * (uint32_t)v);
        } break;

        // ---- arithmetic ---------------------------------------
        case 0x58: { int32_t b=POP(),a=POP(); PUSH(a+b); } break;
        case 0x59: { int32_t b=POP(),a=POP(); PUSH(a-b); } break;
        case 0x5A: { int32_t b=POP(),a=POP(); PUSH(a*b); } break;
        case 0x5B: { int32_t b=POP(),a=POP();
                     if (!b) { fault("divide by zero"); return -1; } PUSH(a/b); } break;
        case 0x5C: { uint32_t b=POP(),a=POP();
                     if (!b) { fault("divide by zero"); return -1; } PUSH((int32_t)(a/b)); } break;
        case 0x5D: { int32_t b=POP(),a=POP();
                     if (!b) { fault("divide by zero"); return -1; } PUSH(a%b); } break;
        case 0x5E: { uint32_t b=POP(),a=POP();
                     if (!b) { fault("divide by zero"); return -1; } PUSH((int32_t)(a%b)); } break;
        case 0x5F: { int32_t b=POP(),a=POP(); PUSH(a&b); } break;
        case 0x60: { int32_t b=POP(),a=POP(); PUSH(a|b); } break;
        case 0x61: { int32_t b=POP(),a=POP(); PUSH(a^b); } break;
        case 0x62: { int32_t b=POP(),a=POP(); PUSH(a<<(b&31)); } break;
        case 0x63: { int32_t b=POP(),a=POP(); PUSH(a>>(b&31)); } break;
        case 0x64: { int32_t b=POP(); uint32_t a=POP(); PUSH((int32_t)(a>>(b&31))); } break;
        case 0x65: { int32_t a=POP(); PUSH(-a); } break;
        case 0x66: { int32_t a=POP(); PUSH(~a); } break;

        // ---- conversions (32-bit host: mostly truncation) ------
        case 0x67: { int32_t a=POP(); PUSH((int32_t)(int8_t)a); } break;   // conv.i1
        case 0x68: { int32_t a=POP(); PUSH((int32_t)(int16_t)a); } break;  // conv.i2
        case 0x69: break;                                                  // conv.i4
        case 0x6D: break;                                                  // conv.u4 (int->uint, no-op on 32-bit)
        case 0x6C: break;                                                  // conv.r8 (int->float64, no-op on 32-bit host)
        case 0x6E: break;                                                  // conv.u8 (int->uint64, no-op on 32-bit host)
        case 0x6A: break;                                                  // conv.i8 (truncated)
        case 0xD1: { int32_t a=POP(); PUSH((int32_t)(uint16_t)a); } break; // conv.u2
        case 0xD2: { int32_t a=POP(); PUSH((int32_t)(uint8_t)a); } break;  // conv.u1
        case 0xD3: break;                                                  // conv.i
        case 0x82: break;                                                  // conv.u2 alias
        case 0xE0: break;                                                  // conv.u

        // ---- strings / objects --------------------------------
        case 0x72: {                                        // ldstr
            uint32_t si = rd32(il + pc); pc += 4;
            if (si >= g_hdr->n_strings || si >= CLR_MAX_STRINGS) {
                fault("ldstr: bad string index"); return -1;
            }
            PUSH(g_strobj[si]);
        } break;

        case 0x7B: {                                        // ldfld
            uint32_t off = rd32(il + pc); pc += 4;
            uint32_t o = (uint32_t)POP();
            if (!o) { fault("null reference in ldfld"); return -1; }
            // `o` may be an object reference (4-byte type-id header at offset 0)
            // OR a managed pointer -- e.g. one produced by ldelema / ldflda --
            // that points straight at a value with no header.  We therefore
            // cannot trust a type-id-derived instance size to bound the access
            // (the header would be value data, giving a garbage size).  The only
            // reliable bound is the managed heap itself: the whole accessed word
            // must stay inside [base, base+used).  That still blocks the
            // out-of-heap read the original unvalidated code permitted.
            uint32_t hb = (uint32_t)(uintptr_t)g_heap;
            if (!g_heap || g_heap_used < 4 || o < hb ||
                (uint64_t)o + (uint64_t)off + 4 > (uint64_t)hb + (uint64_t)g_heap_used) {
                fault("bad object reference in ldfld"); return -1;
            }
            PUSH(*(int32_t*)(o + off));
        } break;
        case 0x7D: {                                        // stfld
            uint32_t off = rd32(il + pc); pc += 4;
            int32_t v = POP();
            uint32_t o = (uint32_t)POP();
            if (!o) { fault("null reference in stfld"); return -1; }
            // Same as ldfld: `o` can be a managed pointer, so bound against the
            // heap high-water mark rather than a type-id-derived size.  This
            // still blocks the out-of-heap arbitrary WRITE.
            uint32_t hb = (uint32_t)(uintptr_t)g_heap;
            if (!g_heap || g_heap_used < 4 || o < hb ||
                (uint64_t)o + (uint64_t)off + 4 > (uint64_t)hb + (uint64_t)g_heap_used) {
                ser("[CLR] stfld OOB slot="); ser_int((int)(g_cur - g_vm_pool));
                ser(" m="); ser(mex_name(m->name_off));
                ser(" o="); ser_int((int32_t)o); ser(" off="); ser_int((int32_t)off);
                ser(" hb="); ser_int((int32_t)hb); ser(" used="); ser_int((int32_t)g_heap_used);
                ser("\n");
                fault("bad object reference in stfld"); return -1;
            }
            *(int32_t*)(o + off) = v;
        } break;
        case 0x7E: {                                        // ldsfld
            uint32_t s = rd32(il + pc); pc += 4;
            PUSH(s < CLR_MAX_STATICS ? g_statics[s] : 0);
        } break;
        case 0x80: {                                        // stsfld
            uint32_t s = rd32(il + pc); pc += 4;
            int32_t v = POP();
            if (s < CLR_MAX_STATICS) g_statics[s] = v;
        } break;

        case 0x8C: {                                        // box
            uint32_t ti = rd32(il + pc); pc += 4;
            int32_t v = POP();
            uint8_t* o = heap_alloc(8);
            if (!o) return -1;
            *(uint32_t*)o = ti;
            *(int32_t*)(o + 4) = v;
            PUSH((uint32_t)o);
        } break;
        case 0xA5: case 0x79: {                             // unbox.any / unbox
            pc += 4;
            uint32_t o = (uint32_t)POP();
            if (!o) { fault("null reference in unbox"); return -1; }
            PUSH(*(int32_t*)(o + 4));
        } break;
        case 0x74: pc += 4; break;                          // castclass (unchecked)
        case 0x75: pc += 4; break;                          // isinst    (unchecked)

        // ---- arrays -------------------------------------------
        case 0x8D: {                                        // newarr
            pc += 4;
            int32_t cnt = POP();
            if (cnt < 0) { fault("negative array size"); return -1; }
            // `12 + (uint32_t)cnt * 4` can wrap: cnt = 0x40000000 wraps to 0,
            // so heap_alloc() would reserve only 12 bytes while the header
            // records 0x40000000 elements -- every later "in range" index then
            // reads/writes outside the heap.  A genuinely large (non-wrapping)
            // size is already rejected by heap_alloc() returning null below.
            if ((uint32_t)cnt > (0xFFFFFFFFu - 12u) / 4u) {
                fault("array too large"); return -1;
            }
            uint8_t* a = heap_alloc(12 + (uint32_t)cnt * 4);
            if (!a) return -1;
            *(uint32_t*)a = OBJ_ARRAY;
            *(uint32_t*)(a + 4) = (uint32_t)cnt;
            *(uint32_t*)(a + 8) = 4;
            PUSH((uint32_t)a);
        } break;
        case 0x8E: {                                        // ldlen
            uint32_t a = (uint32_t)POP();
            if (!a) { fault("null reference in ldlen"); return -1; }
            PUSH(*(uint32_t*)(a + 4));
        } break;
        case 0x91: case 0x92: case 0x93: case 0x94:
        case 0x95: case 0x96: case 0x9A: {                  // ldelem.*
            int32_t i = POP(); uint32_t a = (uint32_t)POP();
            if (!a) { fault("null reference in ldelem"); return -1; }
            if (i < 0 || (uint32_t)i >= *(uint32_t*)(a + 4)) {
                fault("array index out of range"); return -1;
            }
            PUSH(*(int32_t*)(a + 12 + (uint32_t)i * 4));
        } break;
        case 0x9C: case 0x9D: case 0x9E: case 0xA2: {       // stelem.*
            int32_t v = POP(); int32_t i = POP(); uint32_t a = (uint32_t)POP();
            if (!a) {
                char buf[160];
                scpy_(buf, "null reference in stelem (", sizeof(buf));
                scat_(buf, mex_name(m->name_off), sizeof(buf));
                scat_(buf, ")", sizeof(buf));
                fault(buf);
                return -1;
            }
            if (i < 0 || (uint32_t)i >= *(uint32_t*)(a + 4)) {
                fault("array index out of range"); return -1;
            }
            *(int32_t*)(a + 12 + (uint32_t)i * 4) = v;
        } break;
        case 0xA3: {                                        // ldelem <type>
            pc += 4;
            int32_t i = POP(); uint32_t a = (uint32_t)POP();
            if (!a) { fault("null reference in ldelem"); return -1; }
            // The typed forms had no bounds check at all -- unlike the
            // 0x91..0x9A / 0x9C..0xA2 forms above.  A negative i also turns
            // into a huge unsigned offset.
            if (i < 0 || (uint32_t)i >= *(uint32_t*)(a + 4)) {
                fault("array index out of range"); return -1;
            }
            PUSH(*(int32_t*)(a + 12 + (uint32_t)i * 4));
        } break;
        case 0xA4: {                                        // stelem <type>
            pc += 4;
            int32_t v = POP(); int32_t i = POP(); uint32_t a = (uint32_t)POP();
            if (!a) { fault("null reference in stelem"); return -1; }
            if (i < 0 || (uint32_t)i >= *(uint32_t*)(a + 4)) {
                fault("array index out of range"); return -1;
            }
            *(int32_t*)(a + 12 + (uint32_t)i * 4) = v;
        } break;

        case 0x7A: fault("managed exception thrown"); return -1;   // throw

        // ---- two byte opcodes ---------------------------------
        case 0xFE: {
            uint8_t op2 = il[pc++];
            switch (op2) {
            case 0x01: { int32_t b=POP(),a=POP(); PUSH(a==b?1:0); } break;  // ceq
            case 0x02: { int32_t b=POP(),a=POP(); PUSH(a>b?1:0); } break;   // cgt
            case 0x03: { uint32_t b=POP(),a=POP(); PUSH(a>b?1:0); } break;  // cgt.un
            case 0x04: { int32_t b=POP(),a=POP(); PUSH(a<b?1:0); } break;   // clt
            case 0x05: { uint32_t b=POP(),a=POP(); PUSH(a<b?1:0); } break;  // clt.un
            // Slot indices come straight from the IL stream and were never
            // compared against n_args / n_locals.
            case 0x09: { uint16_t i = rd16(il + pc); pc += 2;              // ldarg
                         if (i >= (uint32_t)nargs) { fault("bad ldarg index"); return -1; }
                         PUSH(args[i]); } break;
            case 0x0B: { uint16_t i = rd16(il + pc); pc += 2;
                         if (i >= (uint32_t)nargs) { fault("bad starg index"); return -1; }
                         args[i] = POP(); } break;
            case 0x0C: { uint16_t i = rd16(il + pc); pc += 2;              // ldloc
                         if (i >= m->n_locals) { fault("bad ldloc index"); return -1; }
                         PUSH(locals[i]); } break;
            case 0x0E: { uint16_t i = rd16(il + pc); pc += 2;
                         if (i >= m->n_locals) { fault("bad stloc index"); return -1; }
                         locals[i] = POP(); } break;
            case 0x15: {                                                    // initobj
                pc += 4;
                uint32_t o = (uint32_t)POP();
                if (o) *(int32_t*)o = 0;
            } break;
            case 0x16: pc += 4; break;                                      // constrained.
            case 0x13: break;                                               // volatile.
            case 0x14: break;                                               // tail.
            case 0x1C: { pc += 4; PUSH(4); } break;                         // sizeof
            default: {
                char b[64];
                scpy_(b, "unsupported IL opcode 0xFE ", sizeof(b));
                const char* hx = "0123456789ABCDEF";
                char h[3] = { hx[(op2 >> 4) & 0xF], hx[op2 & 0xF], 0 };
                scat_(b, h, sizeof(b));
                fault(b);
                return -1;
            }
            }
        } break;

        default: {
            char b[64];
            scpy_(b, "unsupported IL opcode 0x", sizeof(b));
            const char* hx = "0123456789ABCDEF";
            char h[3] = { hx[(op >> 4) & 0xF], hx[op & 0xF], 0 };
            scat_(b, h, sizeof(b));
            fault(b);
            return -1;
        }
        }
    }

    // fell off the end without ret
    (void)eval_base;
    g_sp = frame_base;
    if (m->flags & MF_HASRET) g_stack[g_sp++] = 0;
    return 0;

    #undef PUSH
    #undef POP
}

// =====================================================================
//  image loading
// =====================================================================
static int load_image(const char* filename) {
    if (!g_reader) { fault("no file reader bound"); return -1; }
    if (!g_image) {
        g_image = (uint8_t*)kmalloc(CLR_IMAGE_MAX);
        if (!g_image) { fault("cannot allocate image buffer"); return -3; }
    }
    int got = g_reader(filename, g_image, CLR_IMAGE_MAX);
    if (got <= 0) {
        scpy_(g_report, "CLR: file not found: ", sizeof(g_report));
        scat_(g_report, filename, sizeof(g_report));
        return -1;
    }
    if (got < (int)sizeof(MexHeader)) { fault("image too small"); return -2; }

    MexHeader* h = (MexHeader*)g_image;
    if (h->magic[0] != 'M' || h->magic[1] != 'E' ||
        h->magic[2] != 'X' || h->magic[3] != '1') {
        fault("not a MEX1 image"); return -2;
    }
    if (h->version != 1) { fault("unsupported .mex version"); return -2; }
    if (h->off_code + h->code_size > (uint32_t)got) {
        fault("truncated image"); return -2;
    }

    // ---- validate every section before we point at it ---------------------
    // Offsets and counts come from the file and used to be trusted blindly.
    // g_methods / g_types / g_strtab / g_litdata / g_names are all derived
    // from them, so one bad value makes every later table access (and every
    // mex_name(name_off) string fetch) read out of bounds.  64-bit arithmetic
    // so `off + count*sizeof(row)` cannot wrap past the check.
    {
        const uint64_t gsz = (uint64_t)got;
        struct { const char* what; uint64_t off; uint64_t len; } seg[7] = {
            { "methods", h->off_methods, (uint64_t)h->n_methods * sizeof(MexMethod) },
            { "types",   h->off_types,   (uint64_t)h->n_types   * sizeof(MexType)   },
            { "strings", h->off_strings, (uint64_t)h->n_strings * sizeof(MexStr)    },
            { "litdata", h->off_litdata, (uint64_t)h->litdata_size                  },
            { "code",    h->off_code,    (uint64_t)h->code_size                     },
            { "icalls",  h->off_icalls,  (uint64_t)h->n_icalls  * 4u                },
            { "names",   h->off_names,   0                                          },
        };
        for (int i = 0; i < 7; i++) {
            if (seg[i].off > gsz || seg[i].off + seg[i].len > gsz) {
                fault("bad mex section");
                ser("       section "); ser(seg[i].what); ser(" out of range\n");
                return -2;
            }
        }
    }

    g_hdr     = h;
    g_methods = (MexMethod*)(g_image + h->off_methods);
    g_types   = (MexType*)(g_image + h->off_types);
    g_strtab  = (MexStr*)(g_image + h->off_strings);
    g_code    = g_image + h->off_code;
    g_names   = (const char*)(g_image + h->off_names);
    g_litdata = g_image + h->off_litdata;
    vcache_clear();          // stale entries would point into the old image

    if (h->n_statics > CLR_MAX_STATICS) { fault("too many static fields"); return -2; }
    if (h->n_strings > CLR_MAX_STRINGS) { fault("too many string literals"); return -2; }
    if (h->n_icalls  > CLR_MAX_ICALLS)             { fault("too many internal calls"); return -2; }

    // ---- bind internal calls by name ---------------------------
    const uint32_t* icoffs = (const uint32_t*)(g_image + h->off_icalls);
    int unbound = 0;
    for (uint32_t i = 0; i < h->n_icalls; i++) {
        const char* want = mex_name(icoffs[i]);
        g_icall_bind[i] = -1;
        for (int j = 0; j < G_ICALL_COUNT; j++) {
            if (streq_(g_icalls[j].name, want)) { g_icall_bind[i] = (int16_t)j; break; }
        }
        if (g_icall_bind[i] < 0) {
            // Not a built-in: look through the subsystem registrations.
            // Encoded as -(2+index) so 0.. stays the built-in range and
            // -1 keeps meaning "unbound".
            for (int j = 0; j < g_ext_icall_count; j++) {
                if (streq_(g_ext_icalls[j].name, want)) {
                    g_icall_bind[i] = (int16_t)(-(2 + j));
                    break;
                }
            }
        }
        if (g_icall_bind[i] == -1) {
            unbound++;
            ser("[CLR] unbound icall: "); ser(want); ser("\n");
        }
    }

    // ---- managed heap ------------------------------------------
    if (!g_heap) {
        g_heap = (uint8_t*)kmalloc(CLR_HEAP_SIZE);
        if (!g_heap) { fault("cannot allocate managed heap"); return -3; }
    }
    g_heap_used = 0;

    // ---- materialise string literals ---------------------------
    for (uint32_t i = 0; i < h->n_strings; i++) {
        // off/len are raw uint32s from the file and were never checked against
        // the literal-data section, so a bad pair copied arbitrary bytes from
        // the image (or read straight past it) into a managed string.
        uint32_t off = g_strtab[i].off, len = g_strtab[i].len;
        if ((uint64_t)off + (uint64_t)len > (uint64_t)h->litdata_size) {
            if (off > h->litdata_size) { off = h->litdata_size; len = 0; }
            else len = h->litdata_size - off;
        }
        g_strobj[i] = make_string((const char*)(g_litdata + off), (int)len);
    }
    for (uint32_t i = 0; i < h->n_statics; i++) g_statics[i] = 0;

    ser("[CLR] loaded "); ser(filename);
    ser("  methods="); ser_int((int32_t)h->n_methods);
    ser(" types=");    ser_int((int32_t)h->n_types);
    ser(" strings=");  ser_int((int32_t)h->n_strings);
    ser(" code=");     ser_int((int32_t)h->code_size);
    if (unbound) { ser(" unbound_icalls="); ser_int(unbound); }
    ser("\n");
    return 0;
}

// =====================================================================
//  public API
// =====================================================================
extern "C" void clr_init(clr_read_fn reader) {
    g_reader = reader;

    // THE POOL MUST EXIST BEFORE ANY g_* ACCESSOR IS TOUCHED.
    //
    // g_image / g_heap / g_sp and the rest are macros that dereference g_cur
    // (see the pool section above).  If the pool were still NULL the next
    // statement would fault -- and clr_init runs early enough that this would
    // present as a boot crash rather than a CLR failure.  Allocating here makes
    // g_cur valid for every later caller.
    if (!vm_pool_ensure()) {
        scpy_(g_report, "MiniCLR: cannot allocate the instance pool", sizeof(g_report));
        ser("[CLR] FATAL: no memory for the instance pool\n");
        return;                     // clr_ready() stays false; callers refuse
    }

    g_image = 0;
    g_heap = 0;
    g_heap_used = 0;
    g_sp = 0;
    g_fault = 0;
    scpy_(g_report, "MiniCLR ready", sizeof(g_report));
    ser("[CLR] MiniCLR initialised (");
    ser_int(G_ICALL_COUNT);
    ser(" internal calls)\n");
}

extern "C" int clr_ready(void) { return g_reader != 0; }

extern "C" const char* clr_str(int32_t obj) {
    if (!obj) return "";
    return str_data(obj);
}

extern "C" int32_t clr_new_str(const char* s) {
    if (!s) s = "";
    return make_string(s, slen_(s));
}

extern "C" const char* clr_last_report(void) { return g_report; }

// Records the .mex basename as the trusted MCP identity and endorses it with
// the bus.  Defined below (near the resident hosting API) and used by both
// clr_run() and clr_load().
static void note_resident_identity(const char* filename);

extern "C" int clr_run(const char* filename) {
    g_fault = 0;
    g_steps = 0;
    g_sp = 0;
    scpy_(g_report, "", sizeof(g_report));

    int rc = load_image(filename);
    if (rc != 0) {
        if (!g_report[0]) scpy_(g_report, "CLR: load failed", sizeof(g_report));
        return rc;
    }

    // record trusted resident identity (basename of the .mex, no extension)
    // and endorse it with the MCP bus so its ACL checks can pass.
    note_resident_identity(filename);

    uint32_t entry = g_hdr->entry;
    if (entry >= g_hdr->n_methods) { fault("bad entry point"); return -2; }

    ser("[CLR] entry "); ser(mex_name(g_methods[entry].name_off)); ser("\n");

    const MexMethod* em = &g_methods[entry];
    // n_args is metadata.  Pushing that many slots without a capacity check can
    // run past g_stack, and a huge value would leave exec_method() computing a
    // negative args base from it.
    if ((int)em->n_args < 0 ||
        (uint32_t)g_sp + (uint32_t)em->n_args > (uint32_t)CLR_STACK_SLOTS) {
        fault("entry arguments exceed stack"); return -2;
    }
    for (int i = 0; i < em->n_args; i++) g_stack[g_sp++] = 0;

    if (exec_method(entry, 0) < 0) return -5;

    if (g_fault) return -5;

    scpy_(g_report, "CLR: ", sizeof(g_report));
    scat_(g_report, filename, sizeof(g_report));
    scat_(g_report, " exited normally", sizeof(g_report));
    ser("[CLR] "); ser(filename); ser(" exited normally, heap used ");
    ser_int((int32_t)g_heap_used); ser(" bytes\n");
    return 0;
}

// =====================================================================
//  Resident hosting API  -- the managed GUI shell lives here
// =====================================================================
// (g_resident is per-slot; see the pool above)

// Record the trusted resident identity for an image path: the basename of the
// .mex with its extension stripped.  Both loaders (clr_run and clr_load) go
// through this, so the ACL principal is correct no matter which path an app
// arrived by.  The managed side never gets to influence this value.
static void note_resident_identity(const char* filename) {
    if (!filename) return;
    const char* p = filename; const char* base = p;
    while (*p) { if (*p=='/'||*p=='\\') base = p+1; p++; }
    int i = 0;
    while (base[i] && base[i]!='.' && i < 63) { g_current_app_id[i] = base[i]; i++; }
    g_current_app_id[i] = 0;
    // Endorse the identity with the MCP bus.  Until this runs the app is not
    // in the trusted resident set and mcp_dispatch_request() will refuse it.
    app_registry_note_resident(g_current_app_id);
}

// ---- slot management -------------------------------------------------
// Load an image into a SPECIFIC slot and switch the interpreter to it.  Returns
// the slot index (>= 0), or the same negative codes clr_load always produced.
//
// Slot 0 is the desktop shell; the others are free for independently resident
// applications.  Loading INTO an occupied slot replaces its image, which is
// what "the app restarted" should mean.
//
// g_cur is switched BEFORE load_image runs, because every accessor in this file
// (g_image, g_hdr, g_heap, ...) resolves through it.  Switching back is the
// caller's job via clr_use().
extern "C" int clr_load_slot(int slot, const char* filename) {
    if (!vm_pool_ensure()) {
        scpy_(g_report, "CLR: no memory for the instance pool", sizeof(g_report));
        return -3;
    }
    if (slot < 0 || slot >= CLR_MAX_VMS) {
        scpy_(g_report, "CLR: slot out of range", sizeof(g_report));
        return -4;
    }
    ClrVm* v = &g_vm_pool[slot];
    g_cur = v;

    // A slot reuse must release the previous image, otherwise every reload
    // leaks one CLR_IMAGE_MAX block (~256 KiB) from the kernel heap.
    if (v->image) { kfree(v->image); v->image = 0; }
    v->hdr = 0; v->methods = 0; v->types = 0; v->strtab = 0;
    v->code = 0; v->names = 0; v->litdata = 0;
    v->heap_used = 0;
    v->sp = 0;
    v->fault = 0;
    v->steps = 0;
    v->resident = 0;
    v->fail_streak = 0;
    int i = 0; while (filename[i] && i < 63) { v->name[i] = filename[i]; i++; }
    v->name[i] = 0;
    if (slot + 1 > g_vm_count) g_vm_count = slot + 1;
    scpy_(g_report, "", sizeof(g_report));

    int rc = load_image(filename);
    if (rc != 0) {
        if (!g_report[0]) scpy_(g_report, "CLR: load failed", sizeof(g_report));
        return rc;
    }
    v->resident = 1;
    note_resident_identity(filename);
    scpy_(g_report, "CLR: ", sizeof(g_report));
    scat_(g_report, filename, sizeof(g_report));
    scat_(g_report, " -> slot ", sizeof(g_report));
    return slot;
}

// Switch the interpreter to another already-loaded slot.  Returns the previous
// slot so a caller can restore it, or -1 when the slot is empty.
extern "C" int clr_use(int slot) {
    if (!vm_pool_ensure()) return -1;
    int prev = (int)(g_cur - g_vm_pool);
    if (slot < 0 || slot >= CLR_MAX_VMS) return -1;
    if (!g_vm_pool[slot].resident) return -1;
    g_cur = &g_vm_pool[slot];
    return prev;
}

// Slot index the interpreter is currently pointed at.
extern "C" int clr_current_slot(void) {
    if (!vm_pool_ensure()) return 0;
    return (int)(g_cur - g_vm_pool);
}

// Read-only probe for the slot allocator in mforms.cpp.  Unlike clr_use()
// this does not change the active slot, so it is safe to call while walking
// the pool looking for a free slot.
extern "C" int clr_slot_loaded(int slot) {
    if (!vm_pool_ensure()) return 0;
    if (slot < 0 || slot >= CLR_MAX_VMS) return 0;
    return g_vm_pool[slot].resident ? 1 : 0;
}

// A slot can be closed independently; the desktop shell in slot 0 is not
// affected and must be stopped with clr_unload().
extern "C" int clr_close_slot(int slot) {
    if (!vm_pool_ensure()) return -1;
    if (slot <= 0 || slot >= CLR_MAX_VMS) return -1;    // never close the shell
    ClrVm* v = &g_vm_pool[slot];
    if (v->heap) { kfree(v->heap); v->heap = 0; }
    if (v->image) { kfree(v->image); v->image = 0; }
    v->hdr = 0; v->methods = 0; v->types = 0; v->strtab = 0;
    v->code = 0; v->names = 0; v->litdata = 0;
    v->resident = 0; v->heap_used = 0; v->sp = 0; v->name[0] = 0;
    if (g_cur == v) g_cur = &g_vm_pool[0];
    return 0;
}

// ---- the original single-image entry points, now slot-0 by convention ----
// Keeping their signatures means every existing caller (mforms_start, the
// .mex stub entry point, the tests) keeps working unchanged.
extern "C" int clr_load(const char* filename) {
    int rc = clr_load_slot(0, filename);
    return rc < 0 ? rc : 0;
}

extern "C" int clr_loaded(void) { return g_resident && !g_fault; }

extern "C" void clr_unload(void) {
    if (!vm_pool_ensure()) return;
    g_vm_pool[0].resident = 0;
}

// Load a .mex as the RESIDENT image and run its entry point (Program::Main).
// Unlike clr_run() (which loads a throwaway image and returns), this makes the
// assembly the persistent managed context, so the native GUI loop (render_all)
// keeps painting and forwarding input to any windows it opens.  This is how a
// standalone per-application .mex (e.g. Calc.mex) becomes a live app: its
// Main calls Shell.Init() then Host.OpenApp(kind), and the kernel drives it.
extern "C" int clr_run_resident(const char* filename) {
    g_fault = 0; g_steps = 0; g_sp = 0;
    scpy_(g_report, "", sizeof(g_report));

    int rc = clr_load(filename);
    if (rc != 0) return rc;

    uint32_t entry = g_hdr->entry;
    if (entry >= g_hdr->n_methods) {
        // No entry point (e.g. shell.mex, which boots via mforms_start): just
        // leave it resident so the desktop is restored.
        scpy_(g_report, "CLR: resident (no entry), desktop restored",
              sizeof(g_report));
        return 0;
    }

    ser("[CLR] resident entry "); ser(mex_name(g_methods[entry].name_off)); ser("\n");
    const MexMethod* em = &g_methods[entry];
    // n_args is metadata.  Pushing that many slots without a capacity check can
    // run past g_stack, and a huge value would leave exec_method() computing a
    // negative args base from it.
    if ((int)em->n_args < 0 ||
        (uint32_t)g_sp + (uint32_t)em->n_args > (uint32_t)CLR_STACK_SLOTS) {
        fault("entry arguments exceed stack"); return -2;
    }
    for (int i = 0; i < em->n_args; i++) g_stack[g_sp++] = 0;
    if (exec_method(entry, 0) < 0) return -5;
    if (g_fault) return -5;
    return 0;
}


extern "C" uint32_t clr_heap_mark(void) { return g_heap_used; }

extern "C" void clr_heap_reset(uint32_t mark) {
    if (mark <= g_heap_used) g_heap_used = mark;
}

extern "C" uint32_t clr_heap_used(void) { return g_heap_used; }

// Locate a static method by "Type::Method".  Linear scan is fine: the
// shell resolves each entry point once and caches the index.
static int find_method(const char* fq) {
    if (!g_resident) return -1;
    for (uint32_t i = 0; i < g_hdr->n_methods; i++) {
        if (streq_(mex_name(g_methods[i].name_off), fq)) return (int)i;
    }
    return -1;
}

extern "C" int clr_call(const char* fqname, const int32_t* args,
                        int nargs, int32_t* ret) {
    if (ret) *ret = 0;
    if (!g_resident) { scpy_(g_report, "CLR: no image loaded", sizeof(g_report)); return -1; }

    int mi = find_method(fqname);
    if (mi < 0) {
        scpy_(g_report, "CLR: method not found: ", sizeof(g_report));
        scat_(g_report, fqname, sizeof(g_report));
        return -1;
    }

    const MexMethod* m = &g_methods[mi];
    if (g_clr_trace) { ser("[clr] "); ser(fqname); ser("\n"); }
    if (nargs != m->n_args) {
        scpy_(g_report, "CLR: argument count mismatch on ", sizeof(g_report));
        scat_(g_report, fqname, sizeof(g_report));
        return -1;
    }

    // A fault inside one callback must not poison every later frame, so
    // the fault flag is cleared per call.  g_report keeps the message.
    g_fault = 0;
    g_steps = 0;
    g_sp = 0;
    for (int i = 0; i < nargs; i++) g_stack[g_sp++] = args[i];

    if (exec_method((uint32_t)mi, 0) < 0 || g_fault) {
        // Do NOT unload on a single fault.  A transient managed-heap
        // exhaustion in one frame used to set g_resident = 0 permanently,
        // which made clr_loaded()/mforms_ready() false forever: the Win11
        // shell silently degraded to the native fallback desktop, the
        // managed taskbar vanished and desktop key routing (Ctrl+Left /
        // Ctrl+Right virtual-desktop switching) died with no way back.
        // The caller rewinds the heap and retries next frame instead; only
        // a sustained streak means the image is genuinely broken.
        if (++g_fail_streak >= CLR_FAIL_STREAK_MAX) {
            g_resident = 0;
            ser("[CLR] image unloaded after repeated faults: ");
            ser(g_report); ser("\n");
        } else {
            ser("[CLR] recoverable fault ("); ser_int(g_fail_streak);
            ser("/"); ser_int(CLR_FAIL_STREAK_MAX); ser("): ");
            ser(g_report); ser("\n");
            ser("       method="); ser_int(g_dbg_mi); ser(" pc="); ser_int(g_dbg_pc);
            ser(" "); ser(mex_name(g_methods[g_dbg_mi].name_off)); ser("\n");
            // clr_loaded() also gates on g_fault, and every mforms entry
            // point checks it *before* calling in.  Leaving it latched would
            // deadlock the shell exactly the way g_resident = 0 did: no
            // further clr_call would ever run to clear it.
            g_fault = 0;
        }
        return -5;
    }
    g_fail_streak = 0;
    if (ret && (m->flags & MF_HASRET) && g_sp > 0) *ret = g_stack[g_sp - 1];
    return 0;
}
