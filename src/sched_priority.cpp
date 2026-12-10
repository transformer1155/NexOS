/* =========================================================================
 * Priority Scheduler Support
 * =========================================================================
 * nice value support: -20 (highest) to +19 (lowest)
 * sys_sched_setscheduler, sys_sched_getscheduler, sys_sched_setparam, sys_sched_getparam
 * Real-time FIFO/RR policy support (SCHED_FIFO, SCHED_RR) alongside SCHED_OTHER
 * ========================================================================= */

#include "sched_priority.h"
#include "sched_mlfq.h"
#include "pkgexec.h"
#include <string.h>

// Freestanding diagnostics: the hosted printf from dcn/rt is not linked into
// kernel64.elf, so route the short statistics lines through the kernel serial
// sink instead.
extern "C" void serial_puts(const char*);
extern "C" void serial_dec(uint32_t);
static void sched_puts(const char* s){ serial_puts(s); }
static void sched_dec(long v){
    if (v < 0){ serial_puts("-"); v = -v; }
    serial_dec((uint32_t)v);
}

/* Scheduling policies */
#define SCHED_OTHER  0
#define SCHED_FIFO   1
#define SCHED_RR     2

/* Minimal POSIX-shaped parameter block.  kernel64 does not ship <sched.h>,
 * so define the one field this scheduler actually uses. */
struct sched_param { int sched_priority; };

/* Nice value: -20 (high priority) to +19 (low priority) */
static int proc_nice[PKG_SCHED_MAX]; /* nice value per process */

/* Default nice value (0) for new processes */
#define NICE_DEFAULT 0

/* Convert nice value to priority adjustment */
static int nice_to_prio_adj(int nice) {
    /* -20 to 0 -> +20 to 0 adjustment (higher effective priority)
     * 0 to +19 -> 0 to -19 adjustment (lower effective priority) */
    if (nice <= -20) return 20;
    if (nice >= 19) return -19;
    return 20 - nice; /* linear mapping */
}

/* Initialize priority scheduler */
void prio_init(void) {
    memset(proc_nice, 0, sizeof(proc_nice));
    /* Initialize MLFQ */
    mlfq_init();
    /* All new processes start at nice 0, priority level 2 (normal) */
    for (int i = 0; i < PKG_SCHED_MAX; i++) {
        proc_nice[i] = NICE_DEFAULT;
        mlfq_enqueue(i, 2); /* start at normal priority */
    }
}

/* Set scheduling policy and parameters for a process */
int prio_setscheduler(int proc_idx, int policy, void* param) {
    if (proc_idx < 0 || proc_idx >= PKG_SCHED_MAX) return -1;
    if (!pkgexec_sched_used(proc_idx)) return -1;

    switch (policy) {
        case SCHED_OTHER: {
            /* time-sharing policy with nice value support */
            int nice = NICE_DEFAULT;
            if (param) {
                struct sched_param* p = (struct sched_param*)param;
                nice = p->sched_priority; /* sched_priority field used for nice */
            }
            /* Clamp nice to valid range */
            if (nice < -20) nice = -20;
            if (nice > 19) nice = 19;
            proc_nice[proc_idx] = nice;
            int adj = nice_to_prio_adj(nice);
            /* Adjust MLFQ priority: nice -> priority level */
            /* nice=-20 -> level 0 (system), nice=0 -> level 2 (normal), nice=+19 -> level 3 (batch) */
            int prio = 2 - adj / 5; /* map adj [-20,20] to prio [0,4], clamped */
            if (prio < 0) prio = 0;
            if (prio > 3) prio = 3;
            mlfq_dequeue(proc_idx);
            mlfq_enqueue(proc_idx, prio);
            break;
        }
        case SCHED_FIFO: {
            /* Real-time FIFO policy */
            int nice = NICE_DEFAULT;
            if (param) {
                struct sched_param* p = (struct sched_param*)param;
                nice = p->sched_priority;
            }
            if (nice < 1) nice = 1; /* FIFO requires priority >= 1 */
            if (nice > 99) nice = 99;
            proc_nice[proc_idx] = nice;
            /* FIFO runs at system level (priority 0) */
            mlfq_dequeue(proc_idx);
            mlfq_enqueue(proc_idx, 0);
            break;
        }
        case SCHED_RR: {
            /* Round-robin policy with time slice */
            int quantum = 4; /* default time quantum */
            if (param) {
                struct sched_param* p = (struct sched_param*)param;
                quantum = p->sched_priority;
            }
            if (quantum < 1) quantum = 1;
            if (quantum > 64) quantum = 64;
            proc_nice[proc_idx] = NICE_DEFAULT;
            /* RR runs at interactive level (priority 1) with custom time slice */
            mlfq_dequeue(proc_idx);
            mlfq_enqueue(proc_idx, 1);
            /* Store quantum info - would need extended param struct */
            (void)quantum;
            break;
        }
        default:
            return -1; /* unknown policy */
    }
    return 0;
}

/* Get current scheduling policy and parameters */
int prio_getscheduler(int proc_idx, void* param) {
    if (proc_idx < 0 || proc_idx >= PKG_SCHED_MAX) return -1;
    if (!pkgexec_sched_used(proc_idx)) return -1;

    int policy = SCHED_OTHER;
    /* Determine policy based on MLFQ priority level */
    int prio = mlfq_get_prio(proc_idx);
    if (prio == 0) policy = SCHED_FIFO;
    else if (prio == 1) policy = SCHED_RR;
    else policy = SCHED_OTHER;

    if (param) {
        struct sched_param* p = (struct sched_param*)param;
        p->sched_priority = prio; /* return priority level */
    }
    return policy;
}

/* Get/set scheduling parameters (including nice value) */
int prio_setparam(int proc_idx, void* param) {
    if (proc_idx < 0 || proc_idx >= PKG_SCHED_MAX) return -1;
    if (!pkgexec_sched_used(proc_idx)) return -1;

    /* param is struct sched_param with sched_priority = nice value */
    if (param) {
        struct sched_param* p = (struct sched_param*)param;
        return prio_setscheduler(proc_idx, SCHED_OTHER, p);
    }
    return -1;
}

/* Get scheduling parameters */
int prio_getparam(int proc_idx, void* param) {
    if (proc_idx < 0 || proc_idx >= PKG_SCHED_MAX) return -1;
    if (!pkgexec_sched_used(proc_idx)) return -1;

    if (param) {
        struct sched_param* p = (struct sched_param*)param;
        int prio = mlfq_get_prio(proc_idx);
        p->sched_priority = prio;
    }
    return 0;
}

/* Get nice value for a process */
int prio_get_nice(int proc_idx) {
    if (proc_idx < 0 || proc_idx >= PKG_SCHED_MAX) return -1;
    if (!pkgexec_sched_used(proc_idx)) return -1;
    return proc_nice[proc_idx];
}

/* Set nice value for a process */
int prio_set_nice(int proc_idx, int nice) {
    if (proc_idx < 0 || proc_idx >= PKG_SCHED_MAX) return -1;
    if (!pkgexec_sched_used(proc_idx)) return -1;

    /* Clamp nice to valid range */
    if (nice < -20) nice = -20;
    if (nice > 19) nice = 19;
    proc_nice[proc_idx] = nice;
    int adj = nice_to_prio_adj(nice);
    int prio = 2 - adj / 5;
    if (prio < 0) prio = 0;
    if (prio > 3) prio = 3;
    mlfq_dequeue(proc_idx);
    mlfq_enqueue(proc_idx, prio);
    return 0;
}

/* Print priority statistics */
void prio_print_stats(void) {
    sched_puts("[PRIO] Nice distribution:\n");
    for (int i = -20; i <= 19; i++) {
        int count = 0;
        for (int j = 0; j < PKG_SCHED_MAX; j++) {
            if (pkgexec_sched_used(j) && proc_nice[j] == i) count++;
        }
        if (count > 0) {
            sched_puts("  nice="); sched_dec(i);
            sched_puts(": "); sched_dec(count); sched_puts(" processes\n");
        }
    }
    sched_puts("[PRIO] MLFQ priority distribution:\n");
    for (int prio = 0; prio < 4; prio++) {
        int count = 0;
        for (int j = 0; j < PKG_SCHED_MAX; j++) {
            if (pkgexec_sched_used(j) && mlfq_get_prio(j) == prio) count++;
        }
        sched_puts("  ["); sched_puts(mlfq_prio_name(prio)); sched_puts("]: ");
        sched_dec(count); sched_puts(" processes\n");
    }
}