/* =====================================================================
 *  font_kernel_shim.cpp - freestanding libc/libm glue for the font stack
 * =====================================================================
 *
 *  FreeType and HarfBuzz are ordinary user-space C/C++ libraries: they call
 *  malloc/free, str*, snprintf, the stdio stream API, setjmp/longjmp and a
 *  handful of <math.h> functions.  The 64-bit kernel exports only kmalloc,
 *  kfree, memcpy/memset/memmove and the serial primitives, so a real link
 *  (check-k64) fails without this file.
 *
 *  Rules honoured here:
 *    - no libc is linked: every symbol below is a definition, not a wrapper
 *      around one (which would just move the undefined reference);
 *    - malloc/free sit on top of kmalloc/kfree, so the font stack shares the
 *      kernel heap and its accounting;
 *    - stdio is a read-only, whole-file abstraction over kern_fs_read();
 *      FreeType only opens a font, asks for its size and reads sequentially.
 *
 *  getenv() deliberately returns NULL and qsort() is a shell sort, not a
 *  libc import.
 * ===================================================================== */

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>

/* ---- Kernel services (C linkage in kernel64.cpp) -------------------- */
/* Deliberately NOT including <string.h>: glibc declares strcasestr() as a
 * C++-linkage overload with a const char* return, which collides with the C
 * symbol FreeType's archive actually calls.  The two memory primitives come
 * from the kernel; every other routine is defined below. */
extern "C" void* kmalloc(uint32_t size);
extern "C" void  kfree(void* ptr);
extern "C" void  serial_puts(const char* s);
extern "C" int   kern_fs_read(const char* name, unsigned char* buf, int bufsize);
extern "C" int   kern_fs_size(const char* name);
extern "C" void* memcpy(void* dst, const void* src, size_t n);
extern "C" void* memset(void* dst, int v, size_t n);

/* =====================================================================
 *  Memory: 16-byte aligned blocks with a size header so realloc() works
 * ===================================================================== */
namespace {

struct AllocHdr {
    uintptr_t raw;    /* the kmalloc() pointer to hand back to kfree()       */
    size_t    size;   /* requested size, for realloc()                       */
};

} // namespace

extern "C" void* malloc(size_t n) {
    unsigned char* raw = (unsigned char*)kmalloc((uint32_t)(n + 64));
    if (!raw) return 0;
    uintptr_t user = ((uintptr_t)raw + sizeof(AllocHdr) + 15u) & ~(uintptr_t)15u;
    AllocHdr* h = (AllocHdr*)(user - sizeof(AllocHdr));
    h->raw  = (uintptr_t)raw;
    h->size = n;
    return (void*)user;
}

extern "C" void free(void* p) {
    if (!p) return;
    AllocHdr* h = (AllocHdr*)((unsigned char*)p - sizeof(AllocHdr));
    kfree((void*)h->raw);
}

extern "C" void* calloc(size_t count, size_t size) {
    size_t total = count * size;
    void* p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

extern "C" void* realloc(void* p, size_t n) {
    if (!p) return malloc(n);
    AllocHdr* h = (AllocHdr*)((unsigned char*)p - sizeof(AllocHdr));
    size_t old = h->size;
    void* q = malloc(n);
    if (!q) return 0;
    memcpy(q, p, old < n ? old : n);
    free(p);
    return q;
}

/* =====================================================================
 *  String routines
 * ===================================================================== */
extern "C" size_t strlen(const char* s) {
    const char* p = s;
    while (*p) p++;
    return (size_t)(p - s);
}

extern "C" int strcmp(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

extern "C" int strncmp(const char* a, const char* b, size_t n) {
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (!n) return 0;
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

extern "C" char* strcpy(char* d, const char* s) {
    char* d0 = d;
    while ((*d++ = *s++)) {}
    return d0;
}

extern "C" char* strncpy(char* d, const char* s, size_t n) {
    char* d0 = d;
    while (n && *s) { *d++ = *s++; n--; }
    while (n--) *d++ = 0;
    return d0;
}

extern "C" char* strcat(char* d, const char* s) {
    char* p = d + strlen(d);
    while ((*p++ = *s++)) {}
    return d;
}

extern "C" char* strchr(const char* s, int c) {
    char ch = (char)c;
    while (*s) {
        if (*s == ch) return (char*)s;
        s++;
    }
    return ch ? 0 : (char*)s;
}

extern "C" char* strrchr(const char* s, int c) {
    char ch = (char)c;
    const char* last = 0;
    do {
        if (*s == ch) last = s;
    } while (*s++);
    return (char*)last;
}

extern "C" char* strstr(const char* hay, const char* needle) {
    if (!*needle) return (char*)hay;
    for (; *hay; hay++) {
        const char* h = hay;
        const char* n = needle;
        while (*h && *n && *h == *n) { h++; n++; }
        if (!*n) return (char*)hay;
    }
    return 0;
}

extern "C" int memcmp(const void* a, const void* b, size_t n) {
    const unsigned char* x = (const unsigned char*)a;
    const unsigned char* y = (const unsigned char*)b;
    while (n--) {
        if (*x != *y) return (int)*x - (int)*y;
        x++; y++;
    }
    return 0;
}

extern "C" void* memchr(const void* s, int c, size_t n) {
    const unsigned char* p = (const unsigned char*)s;
    while (n--) {
        if (*p == (unsigned char)c) return (void*)p;
        p++;
    }
    return 0;
}

/* Case-insensitive compare (POSIX strings.h). */
extern "C" int strcasecmp(const char* a, const char* b) {
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a;
        unsigned char cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return (int)ca - (int)cb;
        a++; b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

extern "C" char* strcasestr(const char* hay, const char* needle) {
    if (!*needle) return (char*)hay;
    for (; *hay; hay++) {
        const char* h = hay;
        const char* n = needle;
        while (*h && *n) {
            unsigned char ch = (unsigned char)*h;
            unsigned char cn = (unsigned char)*n;
            if (ch >= 'A' && ch <= 'Z') ch = (unsigned char)(ch - 'A' + 'a');
            if (cn >= 'A' && cn <= 'Z') cn = (unsigned char)(cn - 'A' + 'a');
            if (ch != cn) break;
            h++; n++;
        }
        if (!*n) return (char*)hay;
    }
    return 0;
}

/* =====================================================================
 *  Numeric parsing (glibc 2.38 redirects strtol/strtoul to __isoc23_*)
 * ===================================================================== */
extern "C" long strtol(const char* s, char** end, int base) {
    if (!s) { if (end) *end = (char*)s; return 0; }
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    int neg = 0;
    if (*s == '+' || *s == '-') { neg = (*s == '-'); s++; }
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2; base = 16;
    } else if (base == 0) {
        base = (s[0] == '0') ? 8 : 10;
    }
    unsigned long v = 0;
    const char* start = s;
    for (;;) {
        char c = *s;
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'Z') d = c - 'A' + 10;
        else break;
        if (d >= base) break;
        v = v * (unsigned long)base + (unsigned long)d;
        s++;
    }
    if (end) *end = (char*)(s == start ? start : s);
    return neg ? -(long)v : (long)v;
}

extern "C" unsigned long strtoul(const char* s, char** end, int base) {
    long v = strtol(s, end, base);
    return (unsigned long)v;
}

extern "C" long __isoc23_strtol(const char* s, char** end, int base) {
    return strtol(s, end, base);
}

extern "C" unsigned long __isoc23_strtoul(const char* s, char** end, int base) {
    return strtoul(s, end, base);
}

/* =====================================================================
 *  Minimal vsnprintf / snprintf
 * ===================================================================== */
namespace {

void put_char(char* out, size_t cap, size_t* pos, int* count, char c) {
    if (*pos + 1 < cap) out[*pos] = c;
    (*pos)++;
    (*count)++;
}

void put_pad(char* out, size_t cap, size_t* pos, int* count, char c, int n) {
    while (n-- > 0) put_char(out, cap, pos, count, c);
}

/* Convert an unsigned value and return its digit count. */
int utoa_base(unsigned long long v, unsigned base, char* buf) {
    char tmp[32];
    int n = 0;
    if (!v) tmp[n++] = '0';
    while (v) {
        unsigned d = (unsigned)(v % base);
        tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + (d - 10));
        v /= base;
    }
    for (int i = 0; i < n; i++) buf[i] = tmp[n - 1 - i];
    buf[n] = 0;
    return n;
}

} // namespace

extern "C" int vsnprintf(char* out, size_t cap, const char* fmt, va_list ap) {
    size_t pos = 0;
    int count = 0;

    for (const char* p = fmt; p && *p; p++) {
        if (*p != '%') { put_char(out, cap, &pos, &count, *p); continue; }
        p++;
        if (*p == '%') { put_char(out, cap, &pos, &count, '%'); continue; }

        int left = 0, zero = 0, plus = 0, space = 0, alt = 0;
        for (;; p++) {
            if (*p == '-') left = 1;
            else if (*p == '0') zero = 1;
            else if (*p == '+') plus = 1;
            else if (*p == ' ') space = 1;
            else if (*p == '#') alt = 1;
            else break;
        }
        int width = 0;
        if (*p == '*') { width = va_arg(ap, int); p++; }
        else while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); p++; }
        if (left) zero = 0;

        int prec = -1;
        if (*p == '.') {
            p++;
            prec = 0;
            if (*p == '*') { prec = va_arg(ap, int); p++; }
            else while (*p >= '0' && *p <= '9') { prec = prec * 10 + (*p - '0'); p++; }
        }

        int longs = 0;
        while (*p == 'l' || *p == 'h' || *p == 'z' || *p == 'j' || *p == 't') {
            if (*p == 'l') longs++;
            p++;
        }

        char spec = *p;
        char num[40];
        int nlen = 0;
        int neg = 0;
        const char* str = 0;

        switch (spec) {
        case 'c': {
            char cb[2] = { (char)va_arg(ap, int), 0 };
            str = cb;
            nlen = 1;
            if (prec >= 0 && nlen > prec) nlen = prec;
            break;
        }
        case 's': {
            str = va_arg(ap, const char*);
            if (!str) str = "(null)";
            nlen = (int)strlen(str);
            if (prec >= 0 && nlen > prec) nlen = prec;
            break;
        }
        case 'd': case 'i': {
            long long v;
            if (longs >= 2) v = va_arg(ap, long long);
            else if (longs == 1) v = va_arg(ap, long);
            else v = va_arg(ap, int);
            unsigned long long uv = (v < 0) ? (unsigned long long)(-v) : (unsigned long long)v;
            neg = (v < 0);
            nlen = utoa_base(uv, 10, num);
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            unsigned long long v;
            if (longs >= 2) v = va_arg(ap, unsigned long long);
            else if (longs == 1) v = va_arg(ap, unsigned long);
            else v = va_arg(ap, unsigned int);
            unsigned base = (spec == 'o') ? 8u : ((spec == 'u') ? 10u : 16u);
            nlen = utoa_base(v, base, num);
            if (spec == 'X') for (int i = 0; i < nlen; i++) if (num[i] >= 'a') num[i] = (char)(num[i] - 'a' + 'A');
            (void)alt;   /* "#" prefixes are not used by any caller here */
            break;
        }
        case 'p': {
            unsigned long long v = (unsigned long long)(uintptr_t)va_arg(ap, void*);
            num[0] = '0'; num[1] = 'x';
            nlen = 2 + utoa_base(v, 16, num + 2);
            break;
        }
        default:
            put_char(out, cap, &pos, &count, '%');
            if (spec) put_char(out, cap, &pos, &count, spec);
            continue;
        }

        /* Strings may be arbitrarily long, so stream them directly instead of
         * staging in a fixed field buffer. */
        if (spec == 's' || spec == 'c') {
            int pad = (width > nlen) ? width - nlen : 0;
            if (!left) put_pad(out, cap, &pos, &count, ' ', pad);
            for (int i = 0; i < nlen; i++) put_char(out, cap, &pos, &count, str[i]);
            if (left) put_pad(out, cap, &pos, &count, ' ', pad);
            continue;
        }

        char field[80];
        int flen = 0;
        if (neg) field[flen++] = '-';
        else if (plus) field[flen++] = '+';
        else if (space) field[flen++] = ' ';
        if (prec >= 0)
            while (flen < prec && flen < (int)sizeof(field) - nlen) field[flen++] = '0';
        for (int i = 0; i < nlen && flen < (int)sizeof(field); i++) field[flen++] = num[i];

        int pad = (width > flen) ? width - flen : 0;
        if (!left) put_pad(out, cap, &pos, &count, zero ? '0' : ' ', pad);
        for (int i = 0; i < flen; i++) put_char(out, cap, &pos, &count, field[i]);
        if (left) put_pad(out, cap, &pos, &count, ' ', pad);
    }

    if (cap) out[pos < cap ? pos : cap - 1] = 0;
    return count;
}

extern "C" int snprintf(char* out, size_t cap, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, cap, fmt, ap);
    va_end(ap);
    return n;
}

/* =====================================================================
 *  stdio: read-only whole-file streams backed by the SFS bridge
 * ===================================================================== */
namespace {

struct KFile {
    unsigned char* data;
    long size;
    long pos;
};

/* SFS stores root files as bare names ("msyh.ttf"), while the font code asks
 * for "/fonts/msyh.ttf".  Fold both spellings onto the same SFS entry. */
void normalize_path(const char* in, char* out, int cap) {
    while (*in == '/' || *in == '\\') in++;
    if ((in[0] == 'f' || in[0] == 'F') &&
        (in[1] == 'o' || in[1] == 'O') &&
        (in[2] == 'n' || in[2] == 'N') &&
        (in[3] == 't' || in[3] == 'T') &&
        (in[4] == 's' || in[4] == 'S') &&
        (in[5] == '/' || in[5] == '\\')) {
        in += 6;
    }
    int i = 0;
    while (*in && i < cap - 1) out[i++] = *in++;
    out[i] = 0;
}

} // namespace

extern "C" FILE* fopen64(const char* path, const char* mode) {
    (void)mode;
    if (!path) return 0;
    char name[128];
    normalize_path(path, name, sizeof(name));
    int sz = kern_fs_size(name);
    if (sz <= 0) return 0;
    unsigned char* buf = (unsigned char*)kmalloc((uint32_t)sz);
    if (!buf) return 0;
    int got = kern_fs_read(name, buf, sz);
    if (got <= 0) { kfree(buf); return 0; }
    KFile* f = (KFile*)kmalloc((uint32_t)sizeof(KFile));
    if (!f) { kfree(buf); return 0; }
    f->data = buf;
    f->size = got;
    f->pos  = 0;
    return (FILE*)f;
}

extern "C" FILE* fopen(const char* path, const char* mode) {
    return fopen64(path, mode);
}

extern "C" size_t fread(void* ptr, size_t size, size_t nmemb, FILE* stream) {
    KFile* f = (KFile*)stream;
    if (!f || !ptr || size == 0 || nmemb == 0) return 0;
    size_t want = size * nmemb;
    long remain = f->size - f->pos;
    if (remain <= 0) return 0;
    if ((long)want > remain) want = (size_t)remain;
    memcpy(ptr, f->data + f->pos, want);
    f->pos += (long)want;
    return want / size;
}

extern "C" int fseek(FILE* stream, long off, int whence) {
    KFile* f = (KFile*)stream;
    if (!f) return -1;
    long base = (whence == 1) ? f->pos : (whence == 2) ? f->size : 0;
    long np = base + off;
    if (np < 0) np = 0;
    if (np > f->size) np = f->size;
    f->pos = np;
    return 0;
}

extern "C" long ftell(FILE* stream) {
    KFile* f = (KFile*)stream;
    return f ? f->pos : -1;
}

extern "C" int fclose(FILE* stream) {
    KFile* f = (KFile*)stream;
    if (!f) return -1;
    if (f->data) kfree(f->data);
    kfree(f);
    return 0;
}

/* =====================================================================
 *  Misc libc / compiler-runtime
 * ===================================================================== */
extern "C" char* getenv(const char* name) { (void)name; return 0; }

extern "C" int __popcountdi2(unsigned long long v) {
    return __builtin_popcountll(v);
}

extern "C" void qsort(void* base, size_t nmemb, size_t size,
                      int (*cmp)(const void*, const void*)) {
    if (!base || !cmp || nmemb < 2 || size == 0) return;
    unsigned char* a = (unsigned char*)base;
    /* Shell sort: O(n log^2 n), no recursion, no scratch allocation. */
    for (size_t gap = nmemb / 2; gap > 0; gap /= 2) {
        for (size_t i = gap; i < nmemb; i++) {
            size_t j = i;
            while (j >= gap && cmp(a + (j - gap) * size, a + j * size) > 0) {
                for (size_t k = 0; k < size; k++) {
                    unsigned char t = a[(j - gap) * size + k];
                    a[(j - gap) * size + k] = a[j * size + k];
                    a[j * size + k] = t;
                }
                j -= gap;
            }
        }
    }
}

extern "C" __attribute__((noreturn)) void __assert_fail(
    const char* assertion, const char* file, unsigned int line, const char* func) {
    serial_puts("\n[K64-FONT] assertion failed: ");
    serial_puts(assertion ? assertion : "?");
    serial_puts(" (");
    serial_puts(file ? file : "?");
    serial_puts(":");
    /* serial_puts_dec is not exported; print the line crudely. */
    (void)line;
    serial_puts(") ");
    serial_puts(func ? func : "?");
    serial_puts("\n");
    for (;;) __asm__ __volatile__("cli; hlt");
}

/* =====================================================================
 *  Minimal <math.h> (the font stack pulls ceil/floor/tan/hypot/sincos)
 * ===================================================================== */
namespace {

float k_sin(float x) {
    const float TWO_PI = 6.28318530717958647692f;
    const float PI     = 3.14159265358979323846f;
    int k = (int)(x / TWO_PI);
    x -= (float)k * TWO_PI;
    if (x > PI)  x -= TWO_PI;
    if (x < -PI) x += TWO_PI;
    float x2 = x * x;
    float term = x, sum = x;
    term *= -x2 / 6.0f;    sum += term;
    term *= -x2 / 20.0f;   sum += term;
    term *= -x2 / 42.0f;   sum += term;
    term *= -x2 / 72.0f;   sum += term;
    term *= -x2 / 110.0f;  sum += term;
    term *= -x2 / 156.0f;  sum += term;
    return sum;
}

float k_cos(float x) {
    const float TWO_PI = 6.28318530717958647692f;
    const float PI     = 3.14159265358979323846f;
    int k = (int)(x / TWO_PI);
    x -= (float)k * TWO_PI;
    if (x > PI)  x -= TWO_PI;
    if (x < -PI) x += TWO_PI;
    float x2 = x * x;
    float term = 1.0f, sum = 1.0f;
    term *= -x2 / 2.0f;    sum += term;
    term *= -x2 / 12.0f;   sum += term;
    term *= -x2 / 30.0f;   sum += term;
    term *= -x2 / 56.0f;   sum += term;
    term *= -x2 / 90.0f;   sum += term;
    term *= -x2 / 132.0f;  sum += term;
    return sum;
}

} // namespace

extern "C" float sqrtf(float x) { return __builtin_sqrtf(x); }
extern "C" float fabsf(float x) { return __builtin_fabsf(x); }

extern "C" float floorf(float x) {
    long long i = (long long)x;
    if ((float)i > x) i--;
    return (float)i;
}

extern "C" float ceilf(float x) {
    long long i = (long long)x;
    if ((float)i < x) i++;
    return (float)i;
}

extern "C" float sinf(float x) { return k_sin(x); }
extern "C" float cosf(float x) { return k_cos(x); }
extern "C" float tanf(float x) { return k_sin(x) / k_cos(x); }

extern "C" void sincosf(float x, float* s, float* c) {
    if (s) *s = k_sin(x);
    if (c) *c = k_cos(x);
}

extern "C" float hypotf(float x, float y) {
    return __builtin_sqrtf(x * x + y * y);
}

extern "C" float atanf(float x) {
    /* atan on [-1,1] by its Taylor series, reflected outside. */
    int inv = 0;
    if (x < 0) { inv = 1; x = -x; }
    int rec = 0;
    if (x > 1.0f) { x = 1.0f / x; rec = 1; }
    float x2 = x * x;
    float term = x, sum = x;
    term *= -x2; sum += term / 3.0f;
    term *= -x2; sum += term / 5.0f;
    term *= -x2; sum += term / 7.0f;
    term *= -x2; sum += term / 9.0f;
    term *= -x2; sum += term / 11.0f;
    const float HALF_PI = 1.57079632679489661923f;
    if (rec) sum = HALF_PI - sum;
    if (inv) sum = -sum;
    return sum;
}

/* =====================================================================
 *  setjmp / longjmp
 * =====================================================================
 *  FreeType uses setjmp/longjmp as its error unwinder (src/base/ftobjs.c,
 *  src/smooth/ftgrays.c, src/sfnt).  glibc's <setjmp.h> compiles `setjmp`
 *  into `_setjmp`, so that is the symbol the archive asks for.
 *
 *  Minimal System V implementation: save the six callee-saved registers,
 *  the caller's %rsp and the return address; on longjmp restore them and
 *  jump back.  Signal masks are irrelevant in ring 0.
 * ===================================================================== */
__asm__(
    ".text\n"
    ".globl _setjmp\n"
    ".type _setjmp,@function\n"
    "_setjmp:\n"
    "  movq %rbx, 0(%rdi)\n"
    "  movq %rbp, 8(%rdi)\n"
    "  movq %r12, 16(%rdi)\n"
    "  movq %r13, 24(%rdi)\n"
    "  movq %r14, 32(%rdi)\n"
    "  movq %r15, 40(%rdi)\n"
    "  leaq 8(%rsp), %rax\n"
    "  movq %rax, 48(%rdi)\n"
    "  movq (%rsp), %rax\n"
    "  movq %rax, 56(%rdi)\n"
    "  xorl %eax, %eax\n"
    "  ret\n"
    ".size _setjmp, .-_setjmp\n"
    "\n"
    ".globl longjmp\n"
    ".type longjmp,@function\n"
    "longjmp:\n"
    "  movq 0(%rdi), %rbx\n"
    "  movq 8(%rdi), %rbp\n"
    "  movq 16(%rdi), %r12\n"
    "  movq 24(%rdi), %r13\n"
    "  movq 32(%rdi), %r14\n"
    "  movq 40(%rdi), %r15\n"
    "  movq 48(%rdi), %rsp\n"
    "  movl %esi, %eax\n"
    "  testl %eax, %eax\n"
    "  jne 1f\n"
    "  movl $1, %eax\n"
    "1:\n"
    "  jmp *56(%rdi)\n"
    ".size longjmp, .-longjmp\n"
);

/* =====================================================================
 *  SFS read bridge used by font_config.cpp (C linkage, was unresolved
 *  because the kernel's gui_cb_read_file is `static` and this TU asks for
 *  the external symbol).
 * ===================================================================== */
extern "C" int gui_cb_read_file(int fs_type, const char* name,
                                uint8_t* buf, int bufsize) {
    (void)fs_type;
    if (!name || !buf || bufsize <= 0) return -1;
    char norm[128];
    normalize_path(name, norm, sizeof(norm));
    return kern_fs_read(norm, buf, bufsize);
}
