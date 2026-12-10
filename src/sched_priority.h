#ifndef SCHED_PRIORITY_H
#define SCHED_PRIORITY_H

/* Priority scheduler support interface */

/* Scheduling policies */
#define SCHED_OTHER  0
#define SCHED_FIFO   1
#define SCHED_RR     2

/* Initialize priority scheduler */
void prio_init(void);

/* Set scheduling policy and parameters for a process */
int prio_setscheduler(int proc_idx, int policy, void* param);

/* Get current scheduling policy and parameters */
int prio_getscheduler(int proc_idx, void* param);

/* Get/set scheduling parameters (including nice value) */
int prio_setparam(int proc_idx, void* param);
/* Get scheduling parameters */
int prio_getparam(int proc_idx, void* param);

/* Get nice value for a process */
int prio_get_nice(int proc_idx);

/* Set nice value for a process */
int prio_set_nice(int proc_idx, int nice);

/* Print priority statistics */
void prio_print_stats(void);

#endif /* SCHED_PRIORITY_H */