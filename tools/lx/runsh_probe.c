/* =====================================================================
 *  tools/lx/runsh_probe.c - host-side isolation harness for run_sh()
 * ---------------------------------------------------------------------
 *  NOT guest code.  Built and run on a normal Linux host (or WSL) with
 *  the same busybox binary the guest uses.  It copies init.c's
 *  run_sh() pipe/fork/setpgid/dup2/execve/poll/waitpid sequence line by
 *  line, but sends diagnostics to stderr so the host can see them.
 *
 *  Purpose: decide, without QEMU, whether
 *    (a) a command leaves a background process holding the pipe write
 *        end (so the read loop never sees EOF), or
 *    (b) waitpid() blocks after the read loop has already ended.
 *
 *  Usage:
 *    runsh_probe <mode> <idle-ms> <total-ms> <busybox> <cmd> [args...]
 *      mode = poll  : stage-19 watchdog loop (poll + idle/total caps)
 *             block : stage-18 plain blocking read() loop
 *      idle-ms/total-ms = 0 disables that cap (observe raw behaviour)
 *    stderr format is one line per event:
 *      EV fork p=<pid>
 *      EV read n=<n> total=<bytes> t=<ms>
 *      EV eof t=<ms>          (plain loop: read returned 0)
 *      EV hup t=<ms>          (poll loop: POLLHUP/POLLERR)
 *      EV timeout kind=idle|total t=<ms> kill=<rc>
 *      EV wait st=<st> t=<ms>  (waitpid returned)
 *      END rc=<rc> bytes=<n> t=<ms>
 * ===================================================================== */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long long now_ms(void){
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) return 0;
    return (long long)t.tv_sec * 1000LL + t.tv_nsec / 1000000LL;
}

static void ev(const char* fmt, ...){
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}
int main(int argc, char** argv){
    if (argc < 6){
        fprintf(stderr, "usage: %s <poll|block> <idle-ms> <total-ms> <busybox> <cmd> [args...]\n", argv[0]);
        return 2;
    }
    const char* mode = argv[1];
    long long idle_cap = strtoll(argv[2], 0, 10);
    long long total_cap = strtoll(argv[3], 0, 10);
    const char* bb = argv[4];
    int ai = 5;
    /* Build: busybox sh -c "<argv[5] ...>"  (join with spaces) */
    char cmd[4096];
    cmd[0] = 0;
    for (int i = ai; i < argc; i++){
        if (i > ai) strcat(cmd, " ");
        strcat(cmd, argv[i]);
    }
    long long t0 = now_ms();
    int pfd[2];
    if (pipe(pfd) != 0){ perror("pipe"); return 3; }
    pid_t p = fork();
    if (p == 0){
        (void)setpgid(0, 0);            /* exactly like init.c:149 */
        (void)close(pfd[0]);
        (void)!dup2(pfd[1], 1);
        (void)!dup2(pfd[1], 2);
        (void)close(pfd[1]);
        /* NOTE: the real init.c also closes g_out/g_pf here; this harness
         * has none, so there is nothing to close. */
        char* const av[] = { (char*)bb, (char*)"sh", (char*)"-c", cmd, 0 };
        char* const evp[] = { (char*)"PATH=/bin", 0 };
        execve(bb, av, evp);
        _exit(127);
    }
    (void)close(pfd[1]);
    ev("EV fork p=%d cmd=%s", (int)p, cmd);

    char rbuf[64];
    unsigned long long bytes = 0;
    long long last_out = now_ms();
    int timed_out = 0, eof = 0;

    if (strcmp(mode, "poll") == 0){
        for (;;){
            long long now = now_ms();
            long long run = now - t0;
            if (total_cap > 0 && run >= total_cap){ timed_out = 1; break; }
            long long idle = now - last_out;
            long long idle_left = idle_cap > 0 ? (idle < idle_cap ? idle_cap - idle : 0) : 60000;
            long long total_left = total_cap > 0 ? total_cap - run : 60000;
            if (total_left < 1) total_left = 1;
            long long wait_ms = idle_left < total_left ? idle_left : total_left;
            if (wait_ms < 1) wait_ms = 1;
            struct pollfd pw = { .fd = pfd[0], .events = POLLIN, .revents = 0 };
            int pr = poll(&pw, 1, (int)wait_ms);
            if (pr > 0){
                if (pw.revents & POLLIN){
                    ssize_t n = read(pfd[0], rbuf, sizeof rbuf);
                    if (n > 0){
                        bytes += (unsigned long long)n;
                        last_out = now_ms();
                        ev("EV read n=%zd total=%llu t=%lld", n, bytes, now_ms() - t0);
                        /* Do NOT echo: host harness has no 0x621 port. */
                        continue;
                    }
                    if (n == 0){ eof = 1; break; }
                    if (errno == EINTR) continue;
                    eof = 1; break;
                }
                if (pw.revents & (POLLHUP | POLLERR)){ eof = 1; break; }
                continue;
            }
            if (pr == 0){
                now = now_ms();
                int why = 0;
                if (total_cap > 0 && now - t0 >= total_cap) why = 2;
                else if (idle_cap > 0 && now - last_out >= idle_cap) why = 1;
                if (why){ timed_out = why; break; }
                continue;
            }
            if (errno == EINTR) continue;
            eof = 1; break;
        }
        if (timed_out){
            int kr = kill(-p, SIGKILL);
            ev("EV timeout kind=%s t=%lld kill=%d errno=%d",
               timed_out == 1 ? "idle" : "total", now_ms() - t0, kr, errno);
        } else {
            ev("EV %s t=%lld", eof ? "eof" : "end", now_ms() - t0);
        }
    } else {
        /* stage-18: plain blocking read, no timeout, no process-group kill */
        for (;;){
            ssize_t n = read(pfd[0], rbuf, sizeof rbuf);
            if (n > 0){ bytes += (unsigned long long)n; ev("EV read n=%zd total=%llu t=%lld", n, bytes, now_ms()-t0); continue; }
            if (n == 0){ eof = 1; break; }
            if (errno == EINTR) continue;
            break;
        }
        ev("EV %s t=%lld", eof ? "eof" : "end", now_ms() - t0);
    }

    (void)close(pfd[0]);
    int st = 0;
    pid_t wr = waitpid(p, &st, 0);
    ev("EV wait wr=%d st=0x%x t=%lld", (int)wr, st, now_ms() - t0);
    int rc = (wr == p && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
    if (timed_out) rc = -2;
    ev("END rc=%d bytes=%llu t=%lld", rc, bytes, now_ms() - t0);
    return 0;
}
