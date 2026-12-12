/* =====================================================================
 *  tools/lx/init.c  -  the guest's /init, built static
 * ---------------------------------------------------------------------
 *  Runs as PID 1 inside the Linux guest that NexOS boots.
 *
 *  Stage 6 used this only to prove that execution crossed from kernel
 *  space into a real user-mode process.  Stage 9 has a second job for it:
 *  `nanosleep()` cannot return before the kernel's own timer interrupt
 *  fires, and the monotonic clock cannot advance without a working
 *  clocksource.  So a loop of sleeps whose timestamps advance by the
 *  requested amount is end-to-end evidence that the virtual timer really
 *  drives the guest -- not merely that the VMM injected a vector.
 *
 *  Every line is assembled in a buffer and written once, because a printk
 *  record is split at newlines: writing field by field turns one readable
 *  line into five fragments with a kernel timestamp between each.
 *
 *  Deliberately no mount(): an earlier revision mounted procfs to dump
 *  /proc/interrupts, and every byte this program printed *after* that
 *  mount vanished, on both /dev/kmsg and stdout, while the sleeps kept
 *  working.  The evidence that matters (does the timer deliver?) is in the
 *  VMM's own counters and in these timestamps.
 * ===================================================================== */
#define _GNU_SOURCE   /* sched_setaffinity, CPU_ZERO */
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/io.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <poll.h>      /* watchdog around the busybox proxy pipe */
#include <signal.h>    /* SIGKILL, kill() for the watchdog */
#include <errno.h>     /* EINTR handling in the watchdog loop */

static int g_out = -1;
static int g_pf  = -1;   /* /dev/port (char 1:4): kernel-side inb, 0x620  */

static unsigned long long now_ms(void);   /* defined below run_sh() */
static void put_dec(unsigned long v);     /* defined below run_sh() */

/* ---- console mailbox (GPA 0xC0000000 via /dev/mem) -------------------
 * The VMM aliases the first 2 MiB page of the device hole to real memory.
 * STRICT_DEVMEM blocks System RAM but allows the hole, so init mmaps it
 * and writes console bytes straight into guest RAM -- the VMM polls the
 * write cursor on its own schedule: ZERO VMEXITs, no printk lock, no tty
 * discipline, no scheduler dependency.  Layout:
 *   +0 u32 magic 'NXM1'   +4 u32 write cursor (monotone)   +8.. ring */
#include <sys/mman.h>
static volatile unsigned char* g_mb;
static unsigned int            g_mb_wr;

static void vch(char c){
    if (g_mb){
        g_mb[8u + (g_mb_wr & (0x200000u - 8u - 1u))] = (unsigned char)c;
        g_mb_wr++;
        *(volatile unsigned int*)(g_mb + 4) = g_mb_wr;   /* publish cursor */
        return;
    }
    /* No /dev/mem on this kernel (CONFIG_DEVMEM off): fall back to one OUT
     * per byte through /dev/port.  Each byte costs one VMEXIT, which is
     * acceptable at console rates once the debug traces are gone. */
    if (g_pf < 0) return;
    char b = c;
    if (lseek(g_pf, 0x621, SEEK_SET) == (off_t)-1) return;
    (void)!write(g_pf, &b, 1);
}

static unsigned char port_in(unsigned short port){
    if (g_pf < 0) return 0;
    unsigned char c = 0;
    if (lseek(g_pf, (off_t)port, SEEK_SET) == (off_t)-1) return 0;
    if (read(g_pf, &c, 1) != 1) return 0;
    return c;
}

static void port_out(unsigned short port, unsigned char v){
    if (g_pf < 0) return;
    if (lseek(g_pf, (off_t)port, SEEK_SET) == (off_t)-1) return;
    (void)!write(g_pf, &v, 1);
}

static unsigned char vkbd_in(void){ return port_in(0x620); }

/* 0x622 answers "is a keyboard attached to this run?" (1 = yes).  Asking
 * is not the same as reading a key: with a live terminal the operator may
 * not type for minutes, and an empty 0x620 read must not be mistaken for
 * "no keyboard" -- that path would run the self-check and power the guest
 * off before anyone could type a single command. */
static int vkbd_present(void){ return port_in(0x622) == 1; }

/* ---- one-line-at-a-time output ------------------------------------- */
static char g_line[256];
static int  g_len;

static void flush_line(void){
    if (!g_len) return;
    g_line[g_len++] = '\n';
    /* Mailbox first (zero VMEXITs, never loses bytes).  Without /dev/mem
     * (CONFIG_DEVMEM off in this kernel), vch falls back to one OUT per
     * byte on 0x621 -- still deterministic, the VMM echoes every byte. */
    for (int i = 0; i < g_len; i++){
        if (g_line[i] == '\n') vch('\r');
        vch(g_line[i]);
    }
    if (!g_mb && g_out >= 0){
        (void)!write(g_out, g_line, (unsigned long)g_len);
    }
    g_len = 0;
}

/* Batched variant: one lseek, one write -- the kernel's write_port loops
 * outb() per byte, so the VMEXIT count is identical to the per-char loop
 * but the syscall count halves.  used by the busybox proxy pipe reader. */
static void vput(const char* s, unsigned int n){
    for (unsigned int i = 0; i < n; i++){
        if (s[i] == '\n') vch('\r');
        vch(s[i]);
    }
}

static void put(const char* s);   /* defined below */

/* ---- watchdog bounds for the busybox proxy --------------------------
 * This kernel has CONFIG_DEVMEM off, so init's console mailbox is offline
 * and every output byte costs one OUT on 0x621 (measured ~0.25-0.3 guest
 * seconds/byte).  A command may legitimately emit nothing for a long
 * stretch, so the idle cap is deliberately generous; the total budget
 * bounds a wedged command (net.sh needs ~366 guest s for ~1500 B).
 * On timeout we kill the child's process group and return -2, so the
 * caller still prints [exit=127] instead of hanging silently. */
#define RUNSH_IDLE_MS     60000u    /* 60 s idle cap for normal commands   */
#define RUNSH_BOOT_IDLE_MS 300000u  /* /boot.sh loads ext4.ko (~190 s silent) */
#define RUNSH_TOTAL_MS   600000u    /* 10 min total wall-clock budget      */

/* Run one line through busybox sh and echo its output byte-for-byte.
 * Shared by the boot script and by every command nxsh does not implement
 * itself, so both paths print identically. */
static int run_sh(const char* line){
    unsigned long long t0 = now_ms();

    int pfd[2];
    if (pipe(pfd) != 0){ put("nxsh: pipe failed"); flush_line(); return -1; }
    pid_t p = fork();
    if (p == 0){
        /* Own process group: on timeout kill(-p, SIGKILL) reaps the whole
         * tree, including a grandchild that inherited fd 1/2 and would
         * otherwise keep the pipe write end open forever. */
        (void)setpgid(0, 0);
        (void)close(pfd[0]);
        (void)!dup2(pfd[1], 1);
        (void)!dup2(pfd[1], 2);
        (void)close(pfd[1]);
        /* PID1's private /dev/port and /dev/kmsg fds must not leak into
         * the command process.  Never close 0/1/2. */
        if (g_out > 2) (void)close(g_out);
        if (g_pf  > 2) (void)close(g_pf);
        char* const av[] = { (char*)"/bin/busybox", (char*)"sh",
                             (char*)"-c", (char*)line, 0 };
        char* const ev[] = { (char*)"PATH=/bin", 0 };
        execve("/bin/busybox", av, ev);
        _exit(127);
    }
    (void)close(pfd[1]);

    /* /boot.sh's insmod ext4.ko runs ~190 s with no output (measured in
     * stor_con_1.log: "insmod ext4" -> "filesystem stack loaded" spans
     * t=124 -> t=318 guest seconds), so the generic 60 s idle cap would
     * kill a healthy data-disk boot.  Give that one script more room. */
    unsigned long long idle_cap = RUNSH_IDLE_MS;
    if (line[0]=='/' && line[1]=='b' && line[2]=='o' && line[3]=='o' &&
        line[4]=='t' && line[5]=='.' && line[6]=='s' && line[7]=='h' &&
        line[8]==0) idle_cap = RUNSH_BOOT_IDLE_MS;

    char rbuf[64];
    unsigned long long last_out = now_ms();
    int timed_out = 0;
    for (;;){
        unsigned long long now = now_ms();
        unsigned long long run = now - t0;
        if (run >= RUNSH_TOTAL_MS){ timed_out = 1; break; }
        unsigned long long idle = now - last_out;
        unsigned long long idle_left = idle < idle_cap ? idle_cap - idle : 0u;
        unsigned long long total_left = RUNSH_TOTAL_MS - run;
        int wait_ms = (int)(idle_left < total_left ? idle_left : total_left);
        if (wait_ms < 1) wait_ms = 1;
        struct pollfd pw = { .fd = pfd[0], .events = POLLIN, .revents = 0 };
        int pr = poll(&pw, 1, wait_ms);
        if (pr > 0){
            if (pw.revents & POLLIN){
                ssize_t n = read(pfd[0], rbuf, sizeof rbuf);
                if (n > 0){
                    vput(rbuf, (unsigned int)n);
                    last_out = now_ms();
                    continue;
                }
                if (n == 0) break;               /* EOF: all writers gone */
                if (errno == EINTR) continue;
                break;                           /* hard read error */
            }
            if (pw.revents & (POLLHUP | POLLERR)) break;
            continue;
        }
        if (pr == 0){
            now = now_ms();
            if (now - t0 >= RUNSH_TOTAL_MS || now - last_out >= idle_cap)
                timed_out = 1;
            if (timed_out) break;
            continue;
        }
        if (errno == EINTR) continue;
        break;                                   /* poll error */
    }
    if (timed_out){
        (void)kill(-p, SIGKILL);
        /* setpgid() runs in the child.  If the timeout fires before it does,
         * -p does not exist yet and kill(-p) returns ESRCH -- kill the leader
         * directly as well so that race cannot leave a live child behind. */
        (void)kill(p, SIGKILL);
        put("[RUNSH] timeout: kill(-"); put_dec((unsigned long)p);
        put(")"); flush_line();
    }
    (void)close(pfd[0]);
    int st = 0;
    /* Bounded reap: a child wedged in uninterruptible kernel sleep (D state)
     * ignores SIGKILL until the kernel call unwinds, and a plain blocking
     * waitpid() would wedge PID1 -- the very failure this watchdog exists to
     * stop.  WNOHANG + 20 ms poll with a hard 5 s ceiling.  Normal commands
     * have already exited at EOF and are reaped on the first call: zero
     * extra output bytes, at most one sleep interval of extra latency. */
    {
        unsigned long long wt0 = now_ms();
        for (;;){
            pid_t wr = waitpid(p, &st, WNOHANG);
            if (wr == p || wr == (pid_t)-1) break;
            if (now_ms() - wt0 >= 5000u){
                st = 0;
                if (!timed_out){
                    put("[RUNSH] wait timeout: kill("); put_dec((unsigned long)p);
                    put(")"); flush_line();
                    (void)kill(-p, SIGKILL);
                    (void)kill(p, SIGKILL);
                }
                timed_out = 1;
                break;
            }
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 20000000L };
            (void)nanosleep(&ts, NULL);
        }
    }
    if (timed_out){
        /* Diagnostic only: the normal path prints ZERO extra bytes (every
         * byte costs one OUT on 0x621 and burns VMM timer quota here). */
        put("[RUNSH] end rc=-2 t="); put_dec((unsigned long)(now_ms() - t0));
        put("ms"); flush_line();
        return -2;
    }
    return WEXITSTATUS(st);
}

static void put(const char* s){
    while (*s){
        if (*s == '\n'){ flush_line(); s++; continue; }
        if (g_len >= (int)sizeof(g_line) - 2) flush_line();
        g_line[g_len++] = *s++;
    }
}

/* Write a string straight to the console with no trailing newline -- the
 * shell prompt has to sit on the same line as the characters the operator
 * types next. */
static void put_raw(const char* s){
    while (*s) vch(*s++);
}

static void put_dec(unsigned long v){
    char b[24]; int i = 24;
    if (v == 0){ put("0"); return; }
    while (v && i > 0){ b[--i] = (char)('0' + (v % 10)); v /= 10; }
    for (int k = i; k < 24; k++){
        if (g_len >= (int)sizeof(g_line) - 2) flush_line();
        g_line[g_len++] = b[k];
    }
}

/* Milliseconds since boot, from the monotonic clock. */
static unsigned long long now_ms(void){
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) return 0;
    return (unsigned long long)t.tv_sec * 1000ull + (unsigned long long)(t.tv_nsec / 1000000);
}

int main(void){
    /* /dev/kmsg (1,11) gives the output a kernel timestamp and cannot sit in
     * a tty flip buffer; fd 1 is written as well so the text is visible even
     * if the devnode is missing.  The mailbox (below) is the only path that
     * never loses lines on this kernel. */
    g_out = open("/dev/kmsg", O_WRONLY);
    if (g_out < 0){
        (void)mknod("/dev/kmsg", S_IFCHR | 0600, makedev(1, 11));
        g_out = open("/dev/kmsg", O_WRONLY);
    }

    /* Console mailbox: map the device-hole page the VMM aliased for us. */
    {
        int fm = open("/dev/mem", O_RDWR | O_SYNC);
        if (fm < 0)
            put("[GUEST-INIT] /dev/mem open failed (mailbox offline)");
        else {
            void* m = mmap(0, 0x200000u, PROT_READ | PROT_WRITE,
                           MAP_SHARED, fm, (off_t)0xC0000000ull);
            if (m == MAP_FAILED)
                put("[GUEST-INIT] mailbox mmap(0xC0000000) failed (mailbox offline)");
            else {
                g_mb = (volatile unsigned char*)m;
                *(volatile unsigned int*)(g_mb + 0) = 0x314D584Eu; /* 'NXM1' */
                *(volatile unsigned int*)(g_mb + 4) = 0u;
            }
            (void)close(fm);
        }
        flush_line();
    }

    /* /dev/port: the node the keyboard reads and the console writes go
     * through (see the comment above vch()). */
    g_pf = open("/dev/port", O_RDWR);
    if (g_pf < 0){
        (void)mknod("/dev/port", S_IFCHR | 0600, makedev(1, 4));
        g_pf = open("/dev/port", O_RDWR);
    }

    put("[GUEST-INIT] ===== NexOS Linux guest: user space is alive =====");
    put("[GUEST-INIT] pid=1 running /init from the initramfs");
    put("[GUEST-INIT] monotonic clock at start: ");
    put_dec((unsigned long)now_ms()); put(" ms");
    flush_line();

    /* ---- interactive shell, behind the virtual keyboard ---------------
     * Port 0x620 (IOPM-intercepted by the VMM) serves host-written command
     * bytes one at a time; 0 means "no key".  A first read that comes back
     * 0 means no keyboard was attached (unattended single-core run): run
     * the 5x-sleep timer self-check (each sleep returns only after a real
     * timer interrupt) and power off, exactly like the legacy flow.
     * With a keyboard attached the shell starts immediately -- the sleeps
     * are skipped because guest wall time stretches badly under nested
     * VMEXIT load, and a live operator wants the prompt now. */
    /* One host command line.  Sized to the host's SER_LINE_MAX (256) so a
     * long `linux run sh -c '...'` reaches the shell whole; the previous
     * 160 silently cut the tail and `sh` answered "unterminated quoted
     * string" with no hint that the line had been shortened. */
    static char line[256];
    unsigned int llen = 0;
    if (!vkbd_present()){
        put("[GUEST-INIT] no keyboard attached; running the timer self-check");
        flush_line();

        /* Five sleeps.  Each one can only return once a timer interrupt has
         * fired, so the deltas are the guest's own proof that the virtual
         * timer is delivering -- not that we injected. */
        struct timespec req;
        req.tv_sec = 0; req.tv_nsec = 20000000L;   /* 20 ms per sleep */

        unsigned long long t0 = now_ms(), prev = t0;
        int ok = 0;
        for (int i = 0; i < 5; i++){
            struct timespec rem;
            rem.tv_sec = 0; rem.tv_nsec = 0;
            int rc = nanosleep(&req, &rem);
            unsigned long long now = now_ms();
            put("[GUEST-INIT] sleep #"); put_dec((unsigned long)i);
            put(" rc="); put_dec((unsigned long)(rc < 0 ? 1 : 0));
            put(" at "); put_dec((unsigned long)now);
            put(" ms (+"); put_dec((unsigned long)(now - prev)); put(" ms)");
            flush_line();
            prev = now;
            if (rc == 0) ok++;
        }
        unsigned long long t1 = now_ms();

        put("[GUEST-INIT] completed "); put_dec((unsigned long)ok);
        put("/5 sleeps in "); put_dec((unsigned long)(t1 - t0)); put(" ms of wall time");
        flush_line();
        put("[GUEST-INIT] timer interrupts reached user space");
        put("[GUEST-INIT] done; halting the guest CPU");
        flush_line();
        if (g_out >= 0) (void)fsync(g_out);
        /* reboot(2) -> kernel_power_off() does NOT touch dirty pages: the
         * sync-before-shutdown that systemd and busybox init perform is the
         * init's own job.  Without this the last page-cache writes -- the
         * ones that make /mnt/data "persistent" -- are simply lost. */
        sync();
        (void)reboot(RB_POWER_OFF);
        for (;;) { __asm__ __volatile__("pause"); }
    }
    put("[GUEST-INIT] keyboard attached; entering nxsh");
    flush_line();
    /* Run one parsed command line.  Built-ins only: echo / uname / uptime /
     * spawn / poweroff.  `spawn` fork+execve's /bin/hello -- that is the
     * proof that processes, not just PID 1, run in this guest. */
    static char argv0[64];

    /* Boot bring-up before the first prompt: /boot.sh mounts proc/sys/dev,
     * loads virtio_mmio + virtio_blk + ext4 from the initramfs modules and
     * mounts the persistent disk on /mnt/data.  Its output is echoed like
     * any other command, so the operator can see what came up. */
    put("[boot] running /boot.sh"); flush_line();
    (void)run_sh("/boot.sh");
    put_raw("nxsh> ");          /* the prompt the operator types after */
    for (;;){
        struct timespec tick;
        tick.tv_sec = 0; tick.tv_nsec = 20000000L;   /* 20 ms poll period */
        int got_nl = 0;
        /* Host-injected line (the NexOS side's `linux run <cmd>`): the VMM
         * puts a 0x01 in front of it.  Such a line is not typed by a human,
         * so it is never echoed -- echoing it would put the command line into
         * the output the host is about to print -- and its answer ends with
         * __NXRC=<status>__, which is how the host frames the reply without
         * guessing where the command's own output stops. */
        int host_mode = 0;
        while (!got_nl){
            nanosleep(&tick, 0);
            while (g_pf >= 0){
                unsigned char kc = vkbd_in();
                if (kc == 0) break;
                if (kc == 1 && llen == 0){ host_mode = 1; continue; }
                if (kc == '\n' || kc == '\r'){ got_nl = 1; break; }
                if (kc == 8 || kc == 127){          /* backspace */
                    if (host_mode){ if (llen) llen--; continue; }
                    if (llen){ llen--; vch('\b'); vch(' '); vch('\b'); }
                    continue;
                }
                if (kc < 32 && kc != '\t') continue;   /* drop control keys */
                /* Echo as it is typed: this is a terminal, not a batch
                 * submission -- the operator must see the line form. */
                if (llen < sizeof(line) - 1){
                    line[llen++] = (char)kc;
                    if (!host_mode) vch((char)kc);
                }
            }
        }
        line[llen] = 0;
        if (!host_mode){ vch('\r'); vch('\n'); }  /* echo the Enter */

        const char* a = line;
        while (*a == ' ') a++;
        int host_rc = 0;
        if (*a == 0){
            llen = 0;
            if (!host_mode){ put_raw("nxsh> "); continue; }
            put("__NXRC=0__"); flush_line();      /* never leave the host waiting */
            continue;
        }

        /* Complex lines (redirects, pipes, &&, expansion, quoting) belong to
         * the busybox sh proxy, not to the built-in echo.  '$' matters as
         * much as '>': `echo $((2+2))` must print 4, and the built-in echo
         * has no variable or arithmetic expansion at all. */
        int complex_line = 0;
        for (const char* q = a; *q; q++)
            if (*q == '>' || *q == '<' || *q == '|' || *q == ';' || *q == '&' ||
                *q == '$' || *q == '`' || *q == '"' || *q == 0x27 ||
                *q == '*')
                { complex_line = 1; break; }

        if (a[0]=='e' && a[1]=='c' && a[2]=='h' && a[3]=='o' &&
            (a[4]==' ' || a[4]==0) && !complex_line){
            put(a[4] ? a + 5 : ""); flush_line();
        } else if (a[0]=='u' && a[1]=='n' && a[2]=='a' && a[3]=='m' && a[4]=='e' &&
                   (a[5]==' ' || a[5]==0)){
            struct utsname u;
            if (uname(&u) == 0){
                put(u.sysname); put(" "); put(u.release); put(" ");
                put(u.machine); flush_line();
            } else {
                put("uname failed"); flush_line();
            }
        } else if (a[0]=='u' && a[1]=='p' && a[2]=='t' && a[3]=='i' &&
                   a[4]=='m' && a[5]=='e'){
            put("up "); put_dec((unsigned long)now_ms()); put(" ms"); flush_line();
        } else if (a[0]=='s' && a[1]=='p' && a[2]=='a' && a[3]=='w' && a[4]=='n'){
            pid_t p = fork();
            if (p == 0){
                char* const av[] = { (char*)"/bin/hello", 0 };
                char* const ev[] = { 0 };
                execve("/bin/hello", av, ev);
                _exit(127);
            }
            int st = 0;
            waitpid(p, &st, 0);
            put("child pid="); put_dec((unsigned long)p);
            put(" exit="); put_dec((unsigned long)(WEXITSTATUS(st)));
            flush_line();
        } else if (a[0]=='n' && a[1]=='m' && a[2]=='i' &&
                   (a[3]==' ' || a[3]==0)){
            /* NMI end-to-end proof, entirely inside the guest so the host
             * and guest agree on the injection instant.  Print the baseline
             * /proc/interrupts NMI line, ask the VMM to latch an NMI through
             * port 0x624, wait briefly, then print it again.  The OUT itself
             * is an IOIO #VMEXIT: the VMM arms VMCB EVENTINJ(type=NMI)
             * before the very next VMRUN, so no host-side sleep race exists.
             * An increment on the NMI row is the guest-side deliverable. */
            unsigned int v = 0u;
            const char* q = a + 3;
            while (*q == ' ') q++;
            while (*q >= '0' && *q <= '9'){
                v = v * 10u + (unsigned int)(*q - '0'); q++;
            }
            put("[nmi] before: "); flush_line();
            (void)run_sh("cat /proc/interrupts | grep -i NMI");
            port_out(0x624, (unsigned char)(v & 0xFFu));
            {
                struct timespec nap;
                nap.tv_sec = 0; nap.tv_nsec = 200000000L;   /* 200 ms */
                nanosleep(&nap, 0);
            }
            put("[nmi] after: "); flush_line();
            (void)run_sh("cat /proc/interrupts | grep -i NMI");
        } else if (a[0]=='p' && a[1]=='o' && a[2]=='w' && a[3]=='e' &&
                   a[4]=='r' && a[5]=='o' && a[6]=='f' && a[7]=='f'){
            put("nxsh: powering off"); flush_line();
            if (g_out >= 0) (void)fsync(g_out);
            /* Flush every mounted filesystem before the halt.  reboot(2)
             * alone drops the dirty page cache on the floor (see the same
             * call in the diagnostic path above), which would make a
             * "persistent" disk lose exactly the last thing written. */
            sync();
            put("nxsh: filesystems synced"); flush_line();
            /* Tell the VMM first: after the halt the CPU may stop producing
             * interceptable events entirely, so "I am halting" has to be
             * said *before* the halt, not discovered afterwards. */
            port_out(0x623, 1);
            (void)reboot(RB_POWER_OFF);
            for (;;) { __asm__ __volatile__("pause"); }
        } else {
            /* ---- busybox proxy: any other line runs as `sh -c <line>` ----
             * The child's stdout+stderr go through a pipe back to us and
             * every byte we read is echoed over the virtual console, so the
             * host sees exactly what the command printed.  This turns nxsh
             * from five built-ins into a full userland: whatever static
             * busybox ships (ls, cat, dd, head, ...) is one line away. */
            int rc = run_sh(line);
            host_rc = rc;
            /* The framed host path prints the status itself, one line later;
             * this "[exit=N]" is the interactive shell's own marker. */
            if (!host_mode){
                put("[exit="); put_dec((unsigned long)(rc < 0 ? 127 : rc));
                put("]"); flush_line();
            }
        }
        if (host_mode){
            put("__NXRC=");
            put_dec((unsigned long)(host_rc < 0 ? 127 : host_rc));
            put("__"); flush_line();
        } else {
            put_raw("nxsh> ");
        }
        llen = 0;
    }
}
