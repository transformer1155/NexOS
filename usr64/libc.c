// =====================================================================
//  usr64/libc.c - minimal freestanding libc for NexOS 64-bit ring 3
// ---------------------------------------------------------------------
//  Compiled with -nostdlib -ffreestanding -fno-builtin: NOTHING from
//  the host libc is linked; the functions below are the entire world.
//  memcpy/memset/memmove/strlen exist both as real symbols AND because
//  freestanding GCC is allowed to emit calls to them (struct copies,
//  array clears) -- providing them here closes that loop.
//
//  Output path: write(1, ...) -> int 0x80 SYS_WRITE.  The kernel
//  refuses counts > 4096 and any buffer outside the mapped user
//  window, so everything here emits in <= NEX_WRITE_MAX chunks.
//
//  printf: %s %d %i %u %x %c %% only (plus optional width/zero-pad
//  and the 'l' length modifier).  %n is deliberately NOT implemented
//  (arbitrary in-memory write via a format string -- exactly the class
//  of bug a from-scratch libc should not ship).  Unknown conversions
//  are printed literally instead of being interpreted.  All number
//  formatting is done digit-by-digit with native 64-bit / and %
//  (a single div instruction on x86-64 -- no libgcc helpers are ever
//  linked; the link is -nostdlib and would fail on any such call).
// =====================================================================
#include "nexos.h"

// ---------------------------------------------------------------------
//  Memory
// ---------------------------------------------------------------------
void* memcpy(void* dst, const void* src, nx_size_t n){
    unsigned char* d = (unsigned char*)dst;
    const unsigned char* s = (const unsigned char*)src;
    while (n--) *d++ = *s++;
    return dst;
}

void* memset(void* dst, int c, nx_size_t n){
    unsigned char* d = (unsigned char*)dst;
    while (n--) *d++ = (unsigned char)c;
    return dst;
}

void* memmove(void* dst, const void* src, nx_size_t n){
    unsigned char* d = (unsigned char*)dst;
    const unsigned char* s = (const unsigned char*)src;
    if (d == s || !n) return dst;
    if (d < s){
        while (n--) *d++ = *s++;
    } else {
        d += n; s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

// ---------------------------------------------------------------------
//  Strings
// ---------------------------------------------------------------------
nx_size_t strlen(const char* s){
    const char* p = s;
    while (*p) p++;
    return (nx_size_t)(p - s);
}

int strcmp(const char* a, const char* b){
    while (*a && *a == *b){ a++; b++; }
    return (int)((unsigned char)*a - (unsigned char)*b);
}

int strncmp(const char* a, const char* b, nx_size_t n){
    if (!n) return 0;
    while (n > 1 && *a && *a == *b){ a++; b++; n--; }
    return (int)((unsigned char)*a - (unsigned char)*b);
}

// ---------------------------------------------------------------------
//  Output plumbing
// ---------------------------------------------------------------------
// write(): chunked wrapper over the raw syscall so no single call can
// trip the kernel's count > 4096 refusal.  Returns bytes written or -1.
nx_ssize_t write(int fd, const void* buf, nx_size_t len){
    const char* p = (const char*)buf;
    nx_size_t left = len;
    while (left){
        nx_size_t chunk = left < NEX_WRITE_MAX ? left : NEX_WRITE_MAX;
        long r = nx_syscall3(SYS_WRITE, (long)fd, (long)p, (long)chunk);
        if (r < 0) return -1;
        if ((nx_size_t)r == 0) break;
        p    += (nx_size_t)r;
        left -= (nx_size_t)r;
    }
    return (nx_ssize_t)len;
}

int puts(const char* s){
    if (write(1, s, strlen(s)) < 0) return -1;
    if (write(1, "\n", 1) < 0) return -1;
    return 0;                   // nonnegative on success
}

// ---------------------------------------------------------------------
//  printf
// ---------------------------------------------------------------------
// Small accumulator flushed through write() so the stack never holds a
// full formatted line: pieces longer than the buffer flush in slices.
struct pbuf {
    char  b[96];
    unsigned len;
    long    total;
};

static void pb_flush(struct pbuf* pb){
    if (pb->len){
        write(1, pb->b, pb->len);
        pb->total += (long)pb->len;
        pb->len = 0;
    }
}

static void pb_putc(struct pbuf* pb, char c){
    if (pb->len == sizeof(pb->b)) pb_flush(pb);
    pb->b[pb->len++] = c;
}

static void pb_puts(struct pbuf* pb, const char* s){
    while (*s) pb_putc(pb, *s++);
}

// Emit `s` (an ASCII digit string, most significant first) with
// zero-padding to at least `width` chars.
static void pb_pad(struct pbuf* pb, const char* s, int width, char pad){
    int n = 0;
    while (s[n]) n++;
    while (width > n){ pb_putc(pb, pad); width--; }
    pb_puts(pb, s);
}

// Unsigned decimal / hex into a stack buffer, most significant digit
// first.  64-bit / and % compile to one div instruction on x86-64.
static char* fmt_unsigned(unsigned long v, unsigned base, char* out, nx_size_t cap){
    char tmp[24];               // 2^64-1 = 18446744073709551615: 20 digits
    int i = 0;
    if (!v) tmp[i++] = '0';
    while (v){
        tmp[i++] = (char)("0123456789abcdef"[v % base]);
        v /= base;
    }
    nx_size_t n = (nx_size_t)i;
    if (n >= cap) n = cap - 1;  // cannot happen for cap >= 21
    for (nx_size_t k = 0; k < n; k++) out[k] = tmp[i - 1 - (int)k];
    out[n] = 0;
    return out;
}

int printf(const char* fmt, ...){
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);

    struct pbuf pb;
    pb.len = 0; pb.total = 0;

    for (; *fmt; fmt++){
        if (*fmt != '%'){ pb_putc(&pb, *fmt); continue; }
        fmt++;                                  // past '%'
        if (!*fmt) break;

        // ---- modifiers: '0' flag, width digits, 'l' length ----
        char pad = ' ';
        if (*fmt == '0'){ pad = '0'; fmt++; if (!*fmt) break; }
        int width = 0;
        while (*fmt >= '0' && *fmt <= '9'){
            width = width * 10 + (*fmt - '0');
            fmt++;
            if (!*fmt){ fmt--; break; }
        }
        int lmod = 0;
        while (*fmt == 'l'){ lmod = 1; fmt++; if (!*fmt) break; }

        char num[24];
        switch (*fmt){
        case '%':
            pb_putc(&pb, '%');
            break;
        case 'c': {
            int c = __builtin_va_arg(ap, int);
            if (width > 1){                     // %Nc: pad BEFORE the char
                int w = width - 1;
                while (w-- > 0) pb_putc(&pb, pad);
            }
            pb_putc(&pb, (char)(c & 0xFF));
            break;
        }
        case 's': {
            const char* s = __builtin_va_arg(ap, const char*);
            if (!s) s = "(null)";
            pb_puts(&pb, s);                    // width not supported for %s
            break;
        }
        case 'd':
        case 'i': {
            long v = lmod ? __builtin_va_arg(ap, long)
                          : __builtin_va_arg(ap, int);
            unsigned long m;
            if (v < 0){
                pb_putc(&pb, '-');
                m = (unsigned long)(-(v + 1)) + 1;  // safe for LONG_MIN
            } else {
                m = (unsigned long)v;
            }
            pb_pad(&pb, fmt_unsigned(m, 10, num, sizeof(num)), width, pad);
            break;
        }
        case 'u': {
            // %u defaults to unsigned int; 'l' promotes to unsigned long.
            unsigned long v = lmod
                ? __builtin_va_arg(ap, unsigned long)
                : (unsigned long)__builtin_va_arg(ap, unsigned int);
            pb_pad(&pb, fmt_unsigned(v, 10, num, sizeof(num)), width, pad);
            break;
        }
        case 'x': {
            unsigned long v = lmod
                ? __builtin_va_arg(ap, unsigned long)
                : (unsigned long)__builtin_va_arg(ap, unsigned int);
            pb_pad(&pb, fmt_unsigned(v, 16, num, sizeof(num)), width, pad);
            break;
        }
        case 'p': {
            void* v = __builtin_va_arg(ap, void*);
            pb_puts(&pb, "0x");
            pb_pad(&pb, fmt_unsigned((unsigned long)v, 16, num, sizeof(num)),
                   16, '0');
            break;
        }
        default:
            // Unknown conversion: print it verbatim, never interpret it.
            pb_putc(&pb, '%');
            pb_putc(&pb, *fmt);
            break;
        }
    }
    pb_flush(&pb);
    __builtin_va_end(ap);
    return (int)pb.total;
}
