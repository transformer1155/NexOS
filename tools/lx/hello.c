/* tools/lx/hello.c - the guest's first non-PID-1 process.
 * Packed into the initramfs as /bin/hello; nxsh's `spawn` fork+execve's it.
 * The harness asserts on "HELLO-FROM-CHILD", which therefore proves the
 * whole chain: fork, execve of a second ELF, write, waitpid, WEXITSTATUS.
 * Output goes through the same 0x621 virtual console as nxsh itself --
 * /dev/kmsg loses late lines on this kernel (printk kthread), and fd 1 is
 * not wired to anything in this initramfs. */
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

static int pf = -1;

static void vput(const char* s){
    while (*s){
        char c = *s++;
        if (c == '\n'){
            if (lseek(pf, 0x621, SEEK_SET) != (off_t)-1)
                (void)!write(pf, "\r", 1);
        }
        if (lseek(pf, 0x621, SEEK_SET) != (off_t)-1)
            (void)!write(pf, &c, 1);
    }
}

int main(void){
    pf = open("/dev/port", O_WRONLY);
    if (pf < 0){
        (void)mknod("/dev/port", S_IFCHR | 0600, makedev(1, 4));
        pf = open("/dev/port", O_WRONLY);
    }
    char buf[96];
    char* s = buf;
    const char* p1 = "[GUEST-INIT] HELLO-FROM-CHILD pid=";
    while (*p1) *s++ = *p1++;
    unsigned long pid = (unsigned long)getpid();
    char num[24]; int i = 24;
    if (pid == 0) num[--i] = '0';
    while (pid && i > 0){ num[--i] = (char)('0' + pid % 10); pid /= 10; }
    for (int j = i; j < 24; j++) *s++ = num[j];
    *s = '\0';
    vput(buf);
    _exit(42);
}
