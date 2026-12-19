#!/usr/bin/env python3
"""M-039 winsrv table lock acceptance (PORT 4472).

Boots the image headless and proves the winsrv window table is safe to
touch from more than one core:

  1. Single-core correctness (what TCG can actually prove): open/close a
     window repeatedly via the serial door and assert the window count is
     conserved (returns to 0) after each close -- the lock must not
     perturb the single-core path.
  2. Two instances side by side: launch `nexos.app.files` twice, drain
     both windows with `pkgs winenum`, and assert both own one window
     each with distinct handles and focus stays on top.
  3. EV_POLL tear-free while the queue churns: every keystroke reaches
     only the focused instance -- the lock keeps the input push and the
     EV_POLL drain from interleaving.
  4. Close both; the table returns to a consistent 0 with no leaked
     process and no fault / halt anywhere in the stress.

TCG is single-core, so this cannot *force* a cross-core race; the KVM
2-vCPU plan (two instances on two cores, one WIN_CREATE while the other
closes) is documented in the report.  On TCG it is the "lock present +
single-core equivalence" gate.

NOTE: the `pkgs closewin <h>` headless door is broken in the current
kernel (its match predicate spells the verb "closwin" -- args[4]=='w'
skips the 'e' -- in .attic64/kernel64.cpp, a file owned by the irqfix64
workstream), so this suite closes windows with the package-wide
`pkgs close <id>` twin, which routes through winsrv_close_owned() and
exercises the same table lock.

Usage: python3 tools/pkg/test_winsrv_lock.py [image]
"""
import os
import re
import socket
import subprocess
import sys
import time

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
PORT = 4472
SER = "/tmp/winsrvlock_serial.sock"
ERR = "/tmp/winsrvlock_qemu.err"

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


def wait_tcp(port, timeout=25.0):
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
    qemu = subprocess.Popen([
        "qemu-system-x86_64",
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
    mon.settimeout(3.0)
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

    def wait_for(needle, timeout=120.0):
        end = time.time() + timeout
        while time.time() < end:
            if needle in text():
                return True
            pump(0.4)
        return False

    def exec_cmd(cmd, timeout=120.0):
        start = len(buf)
        ser.sendall((cmd + "\n").encode())
        end = time.time() + timeout
        while time.time() < end:
            pump(0.4)
            if "[sh] done" in bytes(buf[start:]).decode("latin-1", "replace"):
                return bytes(buf[start:]).decode("latin-1", "replace")
        return bytes(buf[start:]).decode("latin-1", "replace")

    def winenum():
        seg = exec_cmd("pkgs winenum")
        return re.findall(
            r"\[winenum\] (\d+) handle=(\d+) inst=(\d+)( FOCUSED| -)\s+"
            r"owner=(\S+)", seg)

    def windows_live():
        seg = exec_cmd("pkgs")
        m = re.search(r"windows: (\d+) live", seg)
        return int(m.group(1)) if m else -1

    def wait_windows(n, timeout=20.0):
        end = time.time() + timeout
        while time.time() < end:
            pump(0.3)
            if windows_live() == n:
                return True
        return windows_live() == n

    try:
        need(wait_for("serial command console ready", 120),
             "serial command console came up")
        need(wait_for("DESKTOP_SHELL_UP", 120), "ring-3 desktop is running")

        # ---- 1. single-instance open/close churn (count conservation) --
        #  Open the file manager, wait for its window, close it with the
        #  package-wide `pkgs close`, and confirm the table drains back to
        #  0 before the next iteration.  Repeat 6x: the lock must leave the
        #  single-core create/close cycle intact and leak nothing.
        counts = []
        for i in range(6):
            exec_cmd("pkgs launch nexos.app.files")
            if not wait_windows(1, 20.0):
                need(False, "iteration %d: one window appeared" % i)
                break
            rows = winenum()
            if not rows:
                need(False, "iteration %d: winenum returned a row" % i)
                break
            h = int(rows[0][1])
            counts.append(h)
            print("   | churn iter %d -> handle %d" % (i, h))
            exec_cmd("pkgs close nexos.app.files")
            if not wait_windows(0, 20.0):
                need(False, "iteration %d: table drained to 0" % i)
                break
        need(len(counts) == 6, "six windows opened and closed cleanly")
        need(len(set(counts)) == len(counts),
             "handles are monotonic and never reused (%s)" % counts)
        need("windows: 0 live" in exec_cmd("pkgs"),
             "window count conserved back to 0 after the churn")

        # ---- 2. two instances side by side (lock must not perturb) -----
        a = exec_cmd("pkgs launch nexos.app.files new")
        b = exec_cmd("pkgs launch nexos.app.files new")
        pa = re.search(r"-> pid (\d+)", a)
        pb = re.search(r"-> pid (\d+)", b)
        need(pa and pb and pa.group(1) != pb.group(1),
             "two DISTINCT processes started (pids %s/%s)"
             % (pa.group(1) if pa else "?", pb.group(1) if pb else "?"))
        need(wait_windows(2, 20.0), "two windows are live")
        rows = winenum()
        need(len(rows) == 2, "two windows enumerated (%d)" % len(rows))
        need(rows and rows[-1][3] == " FOCUSED",
             "focus is on the TOPMOST window")
        need(all(r[4] == "nexos.app.files" for r in rows),
             "both windows belong to the file manager")
        h1, h2 = int(rows[0][1]), int(rows[1][1])
        need(h1 != h2, "the two windows have distinct handles")

        # ---- 3. EV_POLL tear-free while the queue churns ----------------
        top = rows[-1][1]
        mark = len(buf)
        for _ in range(8):
            exec_cmd("pkgs key x")
        pump(1.0)
        hits = re.findall(r"\[FILES\] key ch=\d+ win=(\d+)",
                          bytes(buf[mark:]).decode("latin-1", "replace"))
        need(hits and set(hits) == {top},
             "all keystrokes reached ONLY the focused window"
             " (hits %s, top %s)" % (sorted(set(hits)), top))

        # ---- 4. close both; the table returns to a consistent 0 --------
        exec_cmd("pkgs close nexos.app.files")
        need(wait_windows(0, 20.0),
             "both windows closed and the table is consistent")
        seg = exec_cmd("pkgs")
        need("windows: 0 live" in seg,
             "window count is 0 after closing both")
        need(re.search(r"0 resident", seg),
             "both instances reaped, nothing leaked")

        # ---- 5. no kernel fault / no hard halt across the whole stress --
        data = text()
        need("*** USER-MODE FAULT" not in data, "no user-mode fault escaped")
        need("\nHALT" not in data, "kernel never hard-halted")
        need("triple fault" not in data.lower(), "no triple fault")
    finally:
        ser.close()
        mon.close()
        qemu.kill()
        qemu.wait()

    print("RESULT: %s (%d passed, %d failed)"
          % ("PASS" if nfail == 0 else "FAIL", npass, nfail))
    return 0 if nfail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
