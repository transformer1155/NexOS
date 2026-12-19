#!/usr/bin/env python3
"""M-039 winsrv table lock -- KVM 2-vCPU stress (PORT 4474).

The TCG twin (test_winsrv_lock.py) can only prove "lock present +
single-core equivalence" because TCG skips AP bring-up.  This variant is
the cross-core gate winsrv64 deferred until the KVM platform was proven
healthy (M-076: the "KVM early crash" was three test-harness artifacts;
TCG interrupt death was the host GIF gate, fixed by STGI after VMRUN):

  -smp 2 + KVM: the AP core ticks its own resident payloads (Stage 5),
  so instance B's WIN_CREATE/WIN_DESTROY executes on the AP WHILE the
  BSP frame loop composites/hit-tests the same table -- the exact race
  the table lock arbitrates.

Assertions:
  1. monitor `info cpus` sees TWO vCPUs (SMP bring-up actually happened).
  2. Two instances launched back-to-back; both windows live with
     distinct handles; focus on the topmost.
  3. Cross-core churn: one instance's window closed by handle via the
     `pkgs closewin <h>` door (fixed by lead in M-076; its match
     predicate used to spell "closwin"), the instance relaunched, twice
     -- closewin routes through winsrv_close_handle(), a different lock
     path than the package-wide winsrv_close_owned().  Handles stay
     distinct, the count tracks the live set exactly, and after the
     final package-wide close the table returns to 0 with no leak.
  4. No USER-MODE FAULT / hard HALT / triple fault anywhere in the log.

Platform facts this script relies on (M-076):
  - KVM boot is SLOW (per-PIO exits; console-ready measured T+235..541s)
    -> boot waits 700s, command timeouts 300s with one retry.
  - Run AFTER other QEMU workloads finish: a loaded host can exhaust the
    UART THRE spin budget and lose serial bytes.

Usage: python3 tools/pkg/test_winsrv_lock_kvm.py [image]
"""
import os
import re
import socket
import subprocess
import sys
import time

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
PORT = 4474
SER = "/tmp/winsrvlock_kvm.sock"
ERR = "/tmp/winsrvlock_kvm.err"

npass = 0
nfail = 0


def need(cond, what):
    global npass, nfail
    if cond:
        npass += 1
        print("PASS: %s" % what)
    else:
        nfail += 1
        print("FAIL: %s" % what)


def wait_tcp(port, timeout=60.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=1.0)
        except OSError:
            time.sleep(0.2)
    return None


def main():
    for f in (SER, ERR):
        try:
            os.remove(f)
        except OSError:
            pass

    errf = open(ERR, "wb")
    # KVM + 2 vCPUs: the whole point of this variant.  setsid not needed --
    # we own the process and kill it in the finally block.
    qemu = subprocess.Popen([
        "qemu-system-x86_64",
        "-enable-kvm",
        "-cpu", "host",
        "-smp", "2",
        "-m", "512M",
        "-display", "none",
        "-no-reboot",
        "-chardev", "socket,id=ser,path=%s,server=on,wait=off" % SER,
        "-serial", "chardev:ser",
        "-monitor", "tcp:127.0.0.1:%d,server,nowait" % PORT,
        "-drive", "format=raw,file=%s" % IMG,
    ], stdout=errf, stderr=errf)

    mon = wait_tcp(PORT)
    if not mon:
        qemu.kill()
        print("FAIL: monitor not ready")
        return 1
    mon.settimeout(5.0)
    try:
        mon.recv(65536)
    except (TimeoutError, socket.timeout):
        pass

    ser = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    ser.settimeout(0.5)
    for _ in range(60):
        try:
            ser.connect(SER)
            break
        except OSError:
            time.sleep(0.2)

    buf = bytearray()

    def pump(sec):
        end = time.time() + sec
        while time.time() < end:
            try:
                d = ser.recv(65536)
                if not d:
                    return
                buf.extend(d)
            except socket.timeout:
                pass
            except OSError:
                return

    def text():
        return bytes(buf).decode("latin-1", "replace")

    def wait_for(needle, timeout=700.0):
        end = time.time() + timeout
        while time.time() < end:
            if needle in text():
                return True
            pump(0.5)
        return False

    def exec_cmd(cmd, timeout=300.0):
        # M-076 platform fact: under KVM every PIO is a VM exit, so a
        # command's echo can lag for minutes under host load.  Send,
        # wait, and on timeout send ONCE more (the first send may have
        # been swallowed by the splash-era console).
        start = len(buf)
        ser.sendall((cmd + "\n").encode())
        end = time.time() + timeout
        while time.time() < end:
            pump(0.5)
            if "[sh] done" in bytes(buf[start:]).decode("latin-1", "replace"):
                return bytes(buf[start:]).decode("latin-1", "replace")
        start = len(buf)
        ser.sendall((cmd + "\n").encode())
        end = time.time() + timeout
        while time.time() < end:
            pump(0.5)
            if "[sh] done" in bytes(buf[start:]).decode("latin-1", "replace"):
                return bytes(buf[start:]).decode("latin-1", "replace")
        return bytes(buf[start:]).decode("latin-1", "replace")

    def vcpu_count():
        try:
            mon.sendall(b"info cpus\n")
            time.sleep(1.5)
            out = b""
            mon.settimeout(2.0)
            while True:
                try:
                    d = mon.recv(65536)
                    if not d:
                        break
                    out += d
                except (TimeoutError, socket.timeout):
                    break
            s = out.decode("latin-1", "replace")
            # NOTE: the monitor echoes the typed command with backspace
            # escapes and prefixes the CURRENT cpu's line with "* ", so the
            # rows look like "(qemu) ...info cpus\r\n* CPU #0: ...\n
            #  CPU #1: ..." -- match anywhere, not line-anchored.
            return len(set(re.findall(r"CPU #(\d+)", s))), s
        except OSError:
            return -1, ""

    def winenum():
        seg = exec_cmd("pkgs winenum")
        return re.findall(
            r"\[winenum\] (\d+) handle=(\d+) inst=(\d+)( FOCUSED| -)\s+"
            r"owner=(\S+)", seg)

    def windows_live():
        seg = exec_cmd("pkgs")
        m = re.search(r"windows: (\d+) live", seg)
        return int(m.group(1)) if m else -1

    def wait_windows(n, timeout=90.0):
        end = time.time() + timeout
        while time.time() < end:
            pump(0.5)
            if windows_live() == n:
                return True
        return windows_live() == n

    try:
        need(wait_for("serial command console ready", 700),
             "serial command console came up (KVM slow boot tolerated)")
        need(wait_for("DESKTOP_SHELL_UP", 300), "ring-3 desktop is running")

        # ---- 1. two vCPUs are actually online ---------------------------
        ncpu, cpus_txt = vcpu_count()
        need(ncpu == 2, "monitor reports 2 vCPUs (got %s)" % ncpu)
        if ncpu != 2:
            print("   | info cpus: %r" % cpus_txt[:400])

        # ---- 2. two instances back-to-back (closest to a simultaneous
        #         WIN_CREATE from two scheduling contexts) ------------------
        exec_cmd("pkgs launch nexos.app.files new")
        time.sleep(0.3)          # second launch lands before the first's
        exec_cmd("pkgs launch nexos.app.files new")   # first tick settles
        need(wait_windows(2, 90), "two windows are live")
        rows = winenum()
        need(len(rows) == 2, "two windows enumerated (%d)" % len(rows))
        need(rows and rows[-1][3] == " FOCUSED", "focus on the topmost")
        h1, h2 = (int(rows[0][1]), int(rows[1][1])) if len(rows) == 2 else (0, 0)
        need(h1 != h2 and h1 > 0 and h2 > 0,
             "distinct handles from the back-to-back launches (%d/%d)" % (h1, h2))

        # ---- 3. cross-core churn: close ONE instance's window by handle
        #         (the `pkgs closewin <h>` door -- package-wide `pkgs close`
        #         has no instance selector, it would drain BOTH), then
        #         relaunch.  Twice.  Every step must leave the table
        #         exactly consistent with the live set.  closewin routes
        #         through winsrv_close_handle(), a different lock path
        #         than the package-wide winsrv_close_owned() -- and the
        #         first consumer of the lead's closewin match fix. -------
        ok = True
        for i in range(2):
            rows_cur = winenum()
            if len(rows_cur) < 2:
                need(False, "churn %d: two rows before the close" % i)
                ok = False
                break
            vic = rows_cur[0][1]        # close the BOTTOM (oldest) window
            seg = exec_cmd("pkgs closewin %s" % vic)
            if "closed" not in seg:
                need(False, "churn %d: closewin %s accepted" % (i, vic))
                ok = False
                break
            if not wait_windows(1, 90):
                need(False, "churn %d: closed one of two, one window left" % i)
                ok = False
                break
            exec_cmd("pkgs launch nexos.app.files new")
            if not wait_windows(2, 90):
                need(False, "churn %d: relaunched, two windows live" % i)
                ok = False
                break
            rows2 = winenum()
            hs = [int(r[1]) for r in rows2]
            if len(set(hs)) != len(hs):
                need(False, "churn %d: handles distinct after relaunch" % i)
                ok = False
                break
            print("   | churn %d ok, handles %s" % (i, hs))
        need(ok, "two closewin/relaunch rounds left the table consistent")

        # ---- 4. drain; the table must return to exactly 0 ---------------
        exec_cmd("pkgs close nexos.app.files")   # package-wide: the rest
        need(wait_windows(0, 90), "all windows closed")
        seg = exec_cmd("pkgs")
        need("windows: 0 live" in seg, "window count conserved back to 0")
        need(re.search(r"0 resident", seg), "no leaked resident payloads")

        # ---- 5. no fault anywhere in the whole KVM stress ---------------
        data = text()
        need("*** USER-MODE FAULT" not in data, "no user-mode fault escaped")
        need("\nHALT" not in data, "kernel never hard-halted")
        need("triple fault" not in data.lower(), "no triple fault")
    finally:
        try:
            ser.close()
        except OSError:
            pass
        try:
            mon.close()
        except OSError:
            pass
        qemu.kill()
        qemu.wait()
        errf.close()

    print("RESULT: %s (%d passed, %d failed)"
          % ("PASS" if nfail == 0 else "FAIL", npass, nfail))
    return 0 if nfail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
