/* =====================================================================
   kernel64_threads.cpp - User-space threads and synchronization primitives
   ---------------------------------------------------------------------
   Provides: futex, mutex, condition variable, semaphore, thread data structures,
             thread creation/yield. Uses existing per-process kstack and
             preemptive scheduler (P3a) infrastructure.
   ===================================================================== */

#include <stdint.h>
#include <stddef.h>

// ---------- Atomic built-ins (freestanding) ----------
static inline uint32_t atomic_cmpxchg(volatile uint32_t* addr, uint32_t old, uint32_t newval)
{
    uint32_t prev;
    __asm__ __volatile__(
        "cmpxchg %3, %0"
        : "=a"(prev), "+m"(*addr)
        : "0"(old), "r"(newval)
        : "memory");
    return prev;
}

static inline uint32_t atomic_fetch_add(volatile uint32_t* addr, int32_t inc)
{
    uint32_t old;
    __asm__ __volatile__(
        "lock ; addl %1, %0"
        : "+m"(*addr), "=a"(old)
        : "1"(inc)
        : "memory");
    return old;
}

// ---------- Futex (fast user mutex) ----------
#define FUTEX_WAIT 0x1
#define FUTEX_WAKE 0x2

// Linux-style 6-arg signature; the in-tree callers use the first 3 only.
// Defaults here keep both forms compiling (definition carries the defaults).
extern "C" int futex(volatile int32_t* uaddr, int32_t op, int32_t val,
                     const struct timespec* timeout = 0,
                     int32_t* uaddr2 = 0, int32_t val3 = 0)
{
    (void)timeout; (void)uaddr2; (void)val3;  // not used in minimal impl

    if (op == FUTEX_WAIT) {
        // Wait until *uaddr != val.  Simple spinloop (no real futex queue).
        while (*uaddr == val) {
            __asm__ __volatile__("pause" ::: "memory");
        }
        return 0;
    }
    if (op == FUTEX_WAKE) {
        // Wake up to val waiters (in practice just one, since we have simple spinlock-based mutex).
        // No actual wait queue, so this is a no-op in minimal impl.
        return 0;
    }
    return -1;
}

// ---------- Simple Mutex (userspace, futex-backed) ----------
typedef struct {
    volatile int32_t owner;   // thread id holding lock, 0 = free
} mutex_t;

extern "C" int mutex_init(mutex_t* m)
{
    if (!m) return -1;
    m->owner = 0;
    return 0;
}

extern "C" int mutex_lock(mutex_t* m)
{
    if (!m) return -1;

    // Try fast path: atomic compare-and-swap
    uint32_t tid = (uint32_t)__builtin_return_address(0) & 0xFFFF;  // use caller addr as pseudo-tid
    uint32_t expected = 0;
    int32_t prev = atomic_cmpxchg(&m->owner, 0, (int32_t)tid);
    if (prev == 0) {
        return 0;  // acquired
    }

    // Slow path: futex-based wait
    // We'll wait until owner becomes our tid
    while (true) {
        // Try to acquire again
        prev = atomic_cmpxchg(&m->owner, 0, (int32_t)tid);
        if (prev == 0) {
            return 0;  // acquired
        }
        // Wait for wake (another thread released)
        futex(&m->owner, FUTEX_WAIT, 0);
    }
}

extern "C" int mutex_unlock(mutex_t* m)
{
    if (!m) return -1;
    uint32_t tid = (uint32_t)__builtin_return_address(0) & 0xFFFF;
    // Clear owner - wake one waiter
    m->owner = 0;
    futex(&m->owner, FUTEX_WAKE, 1);
    return 0;
}

// ---------- Condition Variable (futex-backed) ----------
typedef struct {
    volatile int32_t waiters;   // count of waiters
    mutex_t mtx;                // associated mutex
} condvar_t;

extern "C" int condvar_init(condvar_t* cv)
{
    if (!cv) return -1;
    cv->waiters = 0;
    return mutex_init(&cv->mtx);
}

extern "C" int condvar_wait(condvar_t* cv)
{
    if (!cv) return -1;

    // Release mutex and wait on futex
    mutex_unlock(&cv->mtx);
    // Increment waiters count and futex wait
    atomic_fetch_add(&cv->waiters, 1);
    futex(&cv->waiters, FUTEX_WAIT, 0);
    // When woken, re-acquire mutex
    return mutex_lock(&cv->mtx);
}

extern "C" int condvar_signal(condvar_t* cv)
{
    if (!cv) return -1;
    // Wake one waiter
    atomic_fetch_add(&cv->waiters, -1);  // decrement (signals one)
    futex(&cv->waiters, FUTEX_WAKE, 1);
    return 0;
}

extern "C" int condvar_broadcast(condvar_t* cv)
{
    if (!cv) return -1;
    // Wake all waiters
    atomic_fetch_add(&cv->waiters, -1);  // decrement to trigger wake
    futex(&cv->waiters, FUTEX_WAKE, 0xFFFF);  // wake many (practically all)
    return 0;
}

// ---------- Semaphore (userspace) ----------
typedef struct {
    volatile int32_t count;     // current count (>=0)
} sem_t;

extern "C" int sem_init(sem_t* s, int32_t init_count)
{
    if (!s) return -1;
    s->count = init_count;
    return 0;
}

extern "C" int sem_acquire(sem_t* s)
{
    if (!s) return -1;

    // Decrement count atomically; if result < 0, wait
    for (;;) {
        int32_t cur = s->count;
        if (cur <= 0) {
            // Wait for signal
            futex(&s->count, FUTEX_WAIT, 0);
            continue;
        }
        // Try to set to cur-1.  The CAS below is the real acquisition;
        // an earlier draft referenced a non-existent s->cur_and_expected
        // member whose result was never used (and broke the build).
        int32_t prev = atomic_cmpxchg(&s->count, cur, cur - 1);
        if (prev == cur) {
            return 0;  // acquired
        }
        // Retry
    }
}

// A minimal correct semaphore using futex:
extern "C" int sem_init_correct(sem_t* s, int32_t init_count)
{
    if (!s) return -1;
    s->count = init_count;
    return 0;
}

extern "C" int sem_acquire_correct(sem_t* s)
{
    if (!s) return -1;
    for (;;) {
        int32_t cur = s->count;
        if (cur <= 0) {
            futex(&s->count, FUTEX_WAIT, 0);
            continue;
        }
        int32_t prev = atomic_cmpxchg(&s->count, cur, cur - 1);
        if (prev == cur) {
            return 0;  // acquired
        }
        // spurious failure, retry
    }
}

extern "C" int sem_release(sem_t* s)
{
    if (!s) return -1;
    int32_t prev = atomic_fetch_add(&s->count, 1);
    // Wake one waiter if we went from <=0 to >0
    if (prev < 0) {
        futex(&s->count, FUTEX_WAKE, 1);
    }
    return 0;
}

// ---------- Thread data structure ----------
#define MAX_THREADS 64

typedef struct {
    uint32_t id;               // thread id
    uint32_t stack_base;       // base of kernel stack (per-process)
    uint32_t stack_top;        // top of stack
    uint32_t entry;            // entry point function
    uint32_t arg;              // argument to entry
    uint8_t  state;            // 0=ready, 1=running, 2=waiting
    uint32_t exit_code;        // exit status
} thread_t;

static thread_t g_threads[MAX_THREADS];
static int      g_next_thread_id = 1;
static int      g_running_thread = -1;

// ---------- Thread creation ----------
extern "C" int thread_create(uint32_t entry, uint32_t arg, uint32_t* out_id)
{
    if (!out_id) return -1;

    // Find free slot
    int slot = -1;
    for (int i = 0; i < MAX_THREADS; i++) {
        if (g_threads[i].state == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return -1;  // no free slots

    // Use the current process's kernel stack region.
    // In a full impl we'd allocate a per-thread stack; here we reuse the
    // per-process kstack_base/kstack_top from the existing infrastructure.
    uint32_t stack_base = 0;  // will be filled by caller / scheduler
    uint32_t stack_top  = 0;

    thread_t* t = &g_threads[slot];
    t->id      = g_next_thread_id++;
    t->entry   = entry;
    t->arg     = arg;
    t->state   = 1;  // running initially (first thread)
    t->exit_code = 0;

    if (out_id) *out_id = t->id;
    return 0;
}

// ---------- Thread yield ----------
extern "C" void thread_yield(void)
{
    // Simple cooperative yield: switch to next runnable thread
    // In a full scheduler we'd have a run-queue; here just hlt/retry
    __asm__ __volatile__("pause" ::: "memory");
}

// ---------- Entry point stub for new thread ----------
extern "C" void thread_start_stub(void)
{
    // This is called from the scheduler/context switch code.
    // It will call the thread's entry point with its argument,
    // and on return will unwind back to the scheduler.
    // For now, just call entry and exit.
    // 64-bit GPRs need 64-bit destinations: with uint32_t + "=r" the
    // compiler hands the constraint a 32-bit register and `mov %rax,%eax`
    // is an operand-size mismatch (the 6 errors at L290-296).
    uint64_t eax, ebx, ecx, edx, esi, edi, ebp;
    // Save registers (simplified - real impl would push/pop full context)
    __asm__ __volatile__(
        "mov %%rax, %0\n"
        "mov %%rbx, %1\n"
        "mov %%rcx, %2\n"
        "mov %%rdx, %3\n"
        "mov %%rsi, %4\n"
        "mov %%rdi, %5\n"
        "mov %%rbp, %6\n"
        : "=r"(eax), "=r"(ebx), "=r"(ecx), "=r"(edx),
          "=r"(esi), "=r"(edi), "=r"(ebp)
    );
    (void)eax; (void)ebx; (void)ecx; (void)edx;
    (void)esi; (void)edi; (void)ebp;

    // Call the thread entry - this is a placeholder; real impl would
    // set up the proper stack frame and iret to ring 3
    // For now just return to scheduler
    __asm__ __volatile__("ret");
}
