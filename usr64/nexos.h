// =====================================================================
//  usr64/nexos.h - ring-3 syscall ABI for NexOS 64-bit user programs
// ---------------------------------------------------------------------
//  Freestanding header: no system headers, no libc.  The authority for
//  every number here is .attic64/user64.cpp (sys64_dispatch):
//
//      SYS64_EXIT   1   rdi = exit code (never returns)
//      SYS64_WRITE  4   rdi = fd (1 or 2), rsi = buf, rdx = count
//                       count > 4096 or unmapped/out-of-window buf
//                       is refused with rax = -1
//      SYS64_GETPID 20   (kernel answers the marker value 4242)
//
//  Gate ABI (int 0x80, DPL3 gate -> entry64.asm::sys64_entry):
//      rax = syscall number, rdi/rsi/rdx = args, result in rax.
//  sys64_entry saves and restores rdi/rsi/rdx around sys64_dispatch,
//  but the wrappers below do NOT rely on that: every register that is
//  not an input is declared clobbered, so the compiler preserves what
//  it needs regardless of future kernel-side changes.
// =====================================================================
#ifndef NEXOS_USR64_H
#define NEXOS_USR64_H

// ---- syscall numbers (user64.cpp authority) -------------------------
#define SYS_EXIT    1
#define SYS_WRITE   4
#define SYS_GETPID  20

// SYS64_WRITE refuses count > 4096; keep every write() well below it.
#define NEX_WRITE_MAX 1024

typedef long          nx_ssize_t;
typedef unsigned long nx_size_t;

// ---------------------------------------------------------------------
//  Raw syscall wrappers.  int 0x80 is an interrupt (not the `syscall`
//  instruction), so the CPU itself clobbers nothing beyond RFLAGS,
//  but the kernel-side dispatch may touch registers; the clobber lists
//  cover rdi/rsi/rdx (per the documented ABI) plus rcx/r11 for good
//  measure.  "memory" is always clobbered: the kernel reads and writes
//  user memory behind the compiler's back (e.g. write() copies the
//  buffer out).
// ---------------------------------------------------------------------
static inline long nx_syscall0(long nr){
    long ret;
    __asm__ __volatile__("int $0x80"
                         : "=a"(ret)
                         : "a"(nr)
                         : "rdi", "rsi", "rdx", "rcx", "r11", "memory");
    return ret;
}

static inline long nx_syscall1(long nr, long a0){
    long ret;
    __asm__ __volatile__("int $0x80"
                         : "=a"(ret)
                         : "a"(nr), "D"(a0)
                         : "rsi", "rdx", "rcx", "r11", "memory");
    return ret;
}

static inline long nx_syscall2(long nr, long a0, long a1){
    long ret;
    __asm__ __volatile__("int $0x80"
                         : "=a"(ret)
                         : "a"(nr), "D"(a0), "S"(a1)
                         : "rdx", "rcx", "r11", "memory");
    return ret;
}

// rdx is an INPUT here, so it cannot also be listed as a clobber
// (GCC rejects a register that is both input and clobber); the kernel
// restores it across the dispatch.
static inline long nx_syscall3(long nr, long a0, long a1, long a2){
    long ret;
    __asm__ __volatile__("int $0x80"
                         : "=a"(ret)
                         : "a"(nr), "D"(a0), "S"(a1), "d"(a2)
                         : "rcx", "r11", "memory");
    return ret;
}

// ---- typed conveniences ---------------------------------------------
static inline nx_ssize_t nx_write(int fd, const void* buf, nx_size_t len){
    return nx_syscall3(SYS_WRITE, (long)fd, (long)buf, (long)len);
}

static inline long nx_getpid(void){
    return nx_syscall0(SYS_GETPID);
}

__attribute__((noreturn))
static inline void nx_exit(long code){
    nx_syscall1(SYS_EXIT, code);
    // SYS_EXIT longjmps into the shell; it never returns.  Trap anyway
    // so a future kernel change cannot fall through into garbage.
    for (;;) __asm__ __volatile__("hlt");
}

// ---------------------------------------------------------------------
//  Minimal libc prototypes (implemented in usr64/libc.c, linked into
//  every program that pulls that object in).  Freestanding: no system
//  headers -- these are THE declarations.
// ---------------------------------------------------------------------
void*     memcpy(void* dst, const void* src, nx_size_t n);
void*     memset(void* dst, int c, nx_size_t n);
void*     memmove(void* dst, const void* src, nx_size_t n);
nx_size_t strlen(const char* s);
int       strcmp(const char* a, const char* b);
int       strncmp(const char* a, const char* b, nx_size_t n);
nx_ssize_t write(int fd, const void* buf, nx_size_t len);
int       puts(const char* s);
int       printf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

#endif // NEXOS_USR64_H
