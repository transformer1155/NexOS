/* =====================================================================
   kernel64_threads.h - User-space threads and synchronization primitives
   ---------------------------------------------------------------------
   Provides: futex, mutex, condition variable, semaphore, thread data structures,
             thread creation/yield. Uses existing per-process kstack and
             preemptive scheduler (P3a) infrastructure.
   ===================================================================== */

#ifndef NexOS_KERNEL64_THREADS_H
#define NexOS_KERNEL64_THREADS_H

#include <stdint.h>
#include <stddef.h>

// ---------- Futex (fast user mutex) ----------
#define FUTEX_WAIT 0x1
#define FUTEX_WAKE 0x2

// Futex operation - minimal userspace futex
// Returns 0 on success, -1 on error
extern "C" int futex(volatile int32_t* uaddr, int32_t op, int32_t val,
                     const struct timespec* timeout, int32_t* uaddr2, int32_t val3);

// ---------- Mutex (userspace, futex-backed) ----------
typedef struct {
    volatile int32_t owner;   // thread id holding lock, 0 = free
} mutex_t;

extern "C" int mutex_init(mutex_t* m);
extern "C" int mutex_lock(mutex_t* m);
extern "C" int mutex_unlock(mutex_t* m);

// ---------- Condition Variable (futex-backed) ----------
typedef struct {
    volatile int32_t waiters;   // count of waiters
    mutex_t mtx;                // associated mutex
} condvar_t;

extern "C" int condvar_init(condvar_t* cv);
extern "C" int condvar_wait(condvar_t* cv);
extern "C" int condvar_signal(condvar_t* cv);
extern "C" int condvar_broadcast(condvar_t* cv);

// ---------- Semaphore (userspace) ----------
typedef struct {
    volatile int32_t count;     // current count (>=0)
} sem_t;

extern "C" int sem_init(sem_t* s, int32_t init_count);
extern "C" int sem_acquire(sem_t* s);
extern "C" int sem_release(sem_t* s);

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

extern "C" int thread_create(uint32_t entry, uint32_t arg, uint32_t* out_id);
extern "C" void thread_yield(void);
extern "C" void thread_start_stub(void);

// Thread state flags
#define THREAD_READY  0
#define THREAD_RUNNING 1
#define THREAD_WAITING 2
#define THREAD_EXITED 3

#endif // NexOS_KERNEL64_THREADS_H
