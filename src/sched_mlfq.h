#ifndef SCHED_MLFQ_H
#define SCHED_MLFQ_H

/* Multi-Level Feedback Queue (MLFQ) Scheduler interface */

/* Initialize MLFQ scheduler */
void mlfq_init(void);

/* Add process to MLFQ queue at given priority */
void mlfq_enqueue(int proc_idx, int prio);

/* Remove process from MLFQ queue (returns priority level) */
int mlfq_dequeue(int proc_idx);

/* Get current priority of process */
int mlfq_get_prio(int proc_idx);

/* Priority boost: promote aging processes to prevent starvation */
void mlfq_priority_boost(void);

/* Adjust priority based on process behavior (used ticks) */
void mlfq_adjust_prio(int proc_idx, int used_cpu);

/* Select next process to run using MLFQ */
int mlfq_pick_next(void);

/* Get priority level name */
const char* mlfq_prio_name(int prio);

/* Called from scheduler tick - track CPU time and adjust priorities */
void mlfq_on_tick(int proc_idx);

/* Get global tick counter */
int mlfq_get_global_tick(void);

/* Print MLFQ statistics */
void mlfq_print_stats(void);

#endif /* SCHED_MLFQ_H */