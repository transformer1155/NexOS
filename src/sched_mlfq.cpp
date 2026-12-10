/* =========================================================================
 * Multi-Level Feedback Queue (MLFQ) Scheduler
 * =========================================================================
 * 4 priority levels: 0=system, 1=interactive, 2=normal, 3=batch
 * Each level has its own round-robin queue with configurable time slice
 * Priority boost: periodically promote aging processes to prevent starvation
 * Dynamic priority adjustment: I/O-bound processes get priority boost,
 * CPU-bound get demoted
 * Time slices: level 0=1ms, level 1=4ms, level 2=16ms, level 3=64ms
 * ========================================================================= */

#include "sched_mlfq.h"
#include "sched_priority.h"
#include "pkgexec.h"
#include <string.h>

// Freestanding serial diagnostics (see sched_priority.cpp).
extern "C" void serial_puts(const char*);
extern "C" void serial_dec(uint32_t);
static void sched_puts(const char* s){ serial_puts(s); }
static void sched_dec(int v){ serial_dec((uint32_t)v); }

/* MLFQ global state */
typedef struct {
    int q_head[4];    /* head index of each priority queue */
    int q_tail[4];    /* tail index of each priority queue */
    int q_proc[4][PKG_SCHED_MAX]; /* process indices in each queue */
    int q_size[4];    /* current number of processes in each queue */
    int proc_prio[PKG_SCHED_MAX]; /* current priority of each process */
    int proc_ticks[PKG_SCHED_MAX]; /* CPU ticks consumed at current priority */
    int proc_last_boost[PKG_SCHED_MAX]; /* last boost time tick */
    int global_tick; /* global tick counter for aging */
} MlfqState;

static MlfqState mlfq;

/* Time slices per priority level (in ticks) */
static const int time_slice[4] = { 1, 4, 16, 64 };

/* Initialize MLFQ scheduler */
void mlfq_init(void) {
    memset(&mlfq, 0, sizeof(mlfq));
    mlfq.global_tick = 0;
    /* Initialize all queues as empty */
    for (int i = 0; i < 4; i++) {
        mlfq.q_head[i] = -1;
        mlfq.q_tail[i] = -1;
        mlfq.q_size[i] = 0;
    }
    /* Default priority: new processes start at level 2 (normal) */
    for (int i = 0; i < PKG_SCHED_MAX; i++) {
        mlfq.proc_prio[i] = 2;
        mlfq.proc_ticks[i] = 0;
        mlfq.proc_last_boost[i] = 0;
    }
}

/* Add process to MLFQ queue at given priority */
void mlfq_enqueue(int proc_idx, int prio) {
    if (prio < 0) prio = 0;
    if (prio > 3) prio = 3;
    if (mlfq.q_size[prio] == 0) {
        mlfq.q_head[prio] = proc_idx;
        mlfq.q_tail[prio] = proc_idx;
    } else {
        mlfq.q_proc[prio][mlfq.q_tail[prio] + 1 % PKG_SCHED_MAX] = proc_idx;
        mlfq.q_tail[prio] = (mlfq.q_tail[prio] + 1) % PKG_SCHED_MAX;
    }
    mlfq.q_size[prio]++;
    mlfq.proc_prio[proc_idx] = prio;
}

/* Remove process from MLFQ queue */
int mlfq_dequeue(int proc_idx) {
    for (int prio = 0; prio < 4; prio++) {
        if (mlfq.q_size[prio] > 0) {
            /* Find proc_idx in this queue */
            int head = mlfq.q_head[prio];
            if (head == proc_idx) {
                /* Remove head */
                mlfq.q_head[prio] = (mlfq.q_head[prio] + 1) % PKG_SCHED_MAX;
                mlfq.q_size[prio]--;
                if (mlfq.q_size[prio] == 0) {
                    mlfq.q_tail[prio] = -1;
                }
                return prio;
            }
            /* Search through queue */
            int cur = (head + 1) % PKG_SCHED_MAX;
            int prev = head;
            while (cur != (head + mlfq.q_size[prio] + 1) % PKG_SCHED_MAX) {
                if (mlfq.q_proc[prio][cur] == proc_idx) {
                    /* Remove from middle */
                    mlfq.q_proc[prio][prev] = mlfq.q_proc[prio][cur];
                    mlfq.q_size[prio]--;
                    return prio;
                }
                prev = cur;
                cur = (cur + 1) % PKG_SCHED_MAX;
            }
        }
    }
    return -1;
}

/* Get current priority of process */
int mlfq_get_prio(int proc_idx) {
    return mlfq.proc_prio[proc_idx];
}

/* Priority boost: promote aging processes */
void mlfq_priority_boost(void) {
    mlfq.global_tick++;
    /* Boost processes that have waited too long (age > 8 ticks) */
    if (mlfq.global_tick - mlfq.proc_last_boost[0] > 8) {
        /* Move all batch (level 3) processes to normal (level 2) */
        for (int i = mlfq.q_head[3]; mlfq.q_size[3] > 0; ) {
            int proc = mlfq.q_proc[3][i % PKG_SCHED_MAX];
            mlfq_dequeue(proc);
            mlfq_enqueue(proc, 2); /* promote to normal */
            i++;
        }
        mlfq.proc_last_boost[0] = mlfq.global_tick;
    }
    /* Also check interactive processes */
    if (mlfq.global_tick - mlfq.proc_last_boost[1] > 16) {
        /* Move some interactive processes down if they've used too many ticks */
        for (int i = mlfq.q_head[1]; mlfq.q_size[1] > 0 && mlfq.proc_ticks[i % PKG_SCHED_MAX] > 64; ) {
            int proc = mlfq.q_proc[1][i % PKG_SCHED_MAX];
            mlfq_dequeue(proc);
            mlfq_enqueue(proc, 2); /* demote to normal */
            i++;
        }
        mlfq.proc_last_boost[1] = mlfq.global_tick;
    }
}

/* Adjust priority based on process behavior */
void mlfq_adjust_prio(int proc_idx, int used_cpu) {
    int prio = mlfq.proc_prio[proc_idx];
    /* If process used full time slice at current level, consider demotion */
    if (used_cpu >= time_slice[prio]) {
        /* CPU-bound: demote one level (unless at lowest) */
        if (prio < 3) {
            mlfq_dequeue(proc_idx);
            mlfq_enqueue(proc_idx, prio + 1);
        }
    } else {
        /* I/O-bound or partial use: promote one level (unless at highest) */
        if (prio > 0) {
            mlfq_dequeue(proc_idx);
            mlfq_enqueue(proc_idx, prio - 1);
        }
    }
}

/* Select next process to run using MLFQ */
int mlfq_pick_next(void) {
    /* Run through queues from highest priority (lowest number) to lowest */
    for (int prio = 0; prio < 4; prio++) {
        if (mlfq.q_size[prio] > 0) {
            int proc = mlfq.q_proc[prio][mlfq.q_head[prio]];
            /* Advance head */
            mlfq.q_head[prio] = (mlfq.q_head[prio] + 1) % PKG_SCHED_MAX;
            mlfq.q_size[prio]--;
            if (mlfq.q_size[prio] == 0) {
                mlfq.q_tail[prio] = -1;
                mlfq.q_head[prio] = -1;
            }
            /* Apply time slice and adjust priority */
            mlfq.proc_ticks[proc] = 0;
            mlfq_adjust_prio(proc, time_slice[prio]);
            return proc;
        }
    }
    return -1;
}

/* Get priority level name */
const char* mlfq_prio_name(int prio) {
    static const char* names[] = { "system", "interactive", "normal", "batch" };
    if (prio >= 0 && prio < 4) return names[prio];
    return "unknown";
}

/* =========================================================================
 * Scheduler tick integration - called from pkg_sched_tick_impl
 * ========================================================================= */

void mlfq_on_tick(int proc_idx) {
    /* Track CPU time */
    mlfq.proc_ticks[proc_idx]++;

    /* Periodic priority boost every 16 ticks to prevent starvation */
    if (mlfq.global_tick % 16 == 0) {
        mlfq_priority_boost();
    }

    /* Adjust priority based on CPU usage */
    mlfq_adjust_prio(proc_idx, mlfq.proc_ticks[proc_idx]);
}

/* =========================================================================
 * Exported interface
 * ========================================================================= */

int mlfq_get_global_tick(void) {
    return mlfq.global_tick;
}

void mlfq_print_stats(void) {
    sched_puts("[MLFQ] Priority distribution:\n");
    for (int prio = 0; prio < 4; prio++) {
        sched_puts("  ["); sched_puts(mlfq_prio_name(prio)); sched_puts("]: ");
        sched_dec(mlfq.q_size[prio]); sched_puts(" processes\n");
    }
}