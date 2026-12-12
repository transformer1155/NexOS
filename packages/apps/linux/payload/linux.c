/* =====================================================================
 *  linux.c - ring-3 payload for the nexos.app.linux package
 * ---------------------------------------------------------------------
 *  This is the desktop icon, nothing more.  It draws no window on
 *  purpose: the next thing on screen is the Linux guest's own console.
 *
 *    NEX_SYS_LXGUEST (0x0184) -> the kernel records the request and
 *    returns 0 AT ONCE.  The guest starts at the end of this compositor
 *    frame, once the shell tick has unwound; from then on the kernel
 *    owns the machine and no payload code runs until the guest is gone.
 *
 *  So this payload is a FIRE-AND-EXIT launcher, not a session holder:
 *  it exits as soon as the request is accepted (a resident process
 *  would ask for another boot on every tick -- the kernel also refuses
 *  a second request in the same session).  The end of the session is
 *  reported by the KERNEL, on COM1: "[LX] guest session finished rc=N".
 *
 *  Serial markers:
 *      LINUX_APP_LAUNCH              icon payload ran
 *      LINUX_APP_RC n                kernel accepted the request
 *                                    (0 = queued; says nothing about the
 *                                    guest, which has not booted yet)
 * =====================================================================
 */
#include <nexgfx.h>

int linux_main(void){
    put("LINUX_APP_LAUNCH\n");

    i64 rc = sys3(NEX_SYS_LXGUEST, 0, 0, 0);

    char buf[8];
    char* e = buf + sizeof(buf);
    char* s = gfx_dec(e, (unsigned)(rc < 0 ? -rc : rc));
    put("LINUX_APP_RC ");
    put(rc < 0 ? "-" : "");
    put(s);
    put("\n");
    return rc < 0 ? (int)(-rc) : 0;
}
