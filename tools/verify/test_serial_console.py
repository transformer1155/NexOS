#!/usr/bin/env python3
"""Drive the 64-bit kernel's polled COM1 command console, headless.

Why this exists: the 64-bit kernel boots straight into the GUI, and the GUI
has no console at all -- its only input is PS/2.  On a headless run
(-display none) the command interpreter was therefore unreachable: `winapp`,
`probe64`, `ringspace`, `lxguest` and `pkgs` could not be invoked by a machine
at all, which is exactly why the cooperative PE fibre (D0) had no in-machine
verification.

The console answers with exactly two markers:

    [sh] > <command>
    [sh] done

Everything between them belongs to that command.

Modes
    test_serial_console.py [image] "cmd1" "cmd2" ...   # just run them, show output
    test_serial_console.py --suite [image]             # core acceptance suite
    test_serial_console.py --drv   [image]             # driver load / hot-reload suite

The --drv suite is the one that would catch a driver-image leak: it loads,
hot-reloads, rolls back, unloads, then compares the loader's
image_bytes_live counter against the boot-time baseline.  That counter did
not exist before this suite, and without it a reload leaked a whole image
silently.

Exit: 0 all pass, 1 otherwise.
"""
import os
import re
import socket
import subprocess
import sys
import tempfile
import time

# (command, [regex that must appear inside that command's output block])
SUITE = [
    ("help", [r"\blsfs\b", r"GUI:"]),
    ("ringspace", [r"\[ringspace\] mapA=1 A_mapped=1 B_mapped=0",
                   r"\[ringspace\] RESULT: PASS"]),
    ("probe64 badptr64_null",
     [r"BAD64_ABOUT_NULL", r"USER-MODE FAULT \(kernel survives\) vec=14 cr2=0x0{16}\b"]),
    ("probe64 badptr64_kernel",
     [r"BAD64_ABOUT_KERNEL", r"cr2=0x0+100000\b"]),
    ("probe64 ring64ok",
     [r"RING3_OK_64", r"PID_OK_64", r"\[probe64\] returned rc=0x0{15}7\b"]),
    ("winapp hello64.exe",
     [r"\[app\] Hello from Win64 PE!", r"\[compat\] PE session 1 exited rc=0",
      r"State\s+:\s+exited"]),
]


def _live_bytes(seg):
    m = re.search(r"img_bytes_live=(\d+)", seg)
    return int(m.group(1)) if m else None


def run_driver_suite(exec_cmd):
    """Driver lifecycle, end to end, in a running kernel.

    Each step asserts the thing that step is responsible for, and the last one
    asserts the invariant the whole exercise exists for: after load / reload /
    rollback / unload, the loader owns exactly as much image memory as it did
    before.  A leak in any path shows up as a number, not as a mystery
    out-of-memory hours later.
    """
    rc = 0

    def step(cmd, must, must_not=(), label=None):
        nonlocal rc
        seg, ok = exec_cmd(cmd)
        if not ok:
            print("FAIL: no [sh] done for %r" % cmd)
            print(seg[-1200:])
            rc = 1
            return None
        for pat in must:
            if not re.search(pat, seg, re.M):
                print("FAIL: %r missing /%s/" % (cmd, pat))
                print(seg[-1500:])
                rc = 1
                return None
        for pat in must_not:
            if re.search(pat, seg, re.M):
                print("FAIL: %r must not contain /%s/" % (cmd, pat))
                print(seg[-1500:])
                rc = 1
                return None
        print("ok  %s" % (label or cmd))
        return seg

    base_seg = step("drvstat", [r"img_bytes_live=\d+"], label="drvstat (baseline)")
    if base_seg is None:
        return 1
    baseline = _live_bytes(base_seg)
    print("    baseline image bytes = %d" % baseline)

    step("drvlist", [r"fontvec"], [r"drvtest"], label="drvlist (fontvec only)")

    step("drvload drvtest_v1.mod",
         [r"\[drvtest\] init v1 ok", r"\[drv\] load .* -> OK"],
         label="drvload -> runtime load of an ELF64 image")

    step("drvlist", [r"drvtest v0x00010000"], label="drvlist (v1 registered)")

    step("drvreload drvtest drvtest_v2.mod",
         [r"\[drvtest\] init v2 ok", r"\[drvtest\] unload v1 done",
          r"hot reload complete"],
         label="drvreload 1.0 -> 1.1")

    step("drvlist", [r"drvtest v0x00010001", r"fontvec"],
         [r"drvtest v0x00010000"], label="drvlist (now v1.1)")

    # A reload without a version bump must be REFUSED, and the staged image
    # must be released.  Before the accounting fix this path leaked silently.
    step("drvreload drvtest drvtest_v2.mod", [r"BAD_VERSION"],
         label="drvreload refuses a non-bumping version (rollback)")

    step("drvunload drvtest", [r"\[drvtest\] unload v2 done", r"unload complete"],
         label="drvunload")

    step("drvlist", [r"fontvec"], [r"drvtest"], label="drvlist (drvtest gone)")

    # Two more full cycles, then compare against the baseline.
    for i in range(2):
        if step("drvload drvtest_v1.mod", [r"loaded: drvtest"], label="drvload cycle %d" % (i + 2)) is None:
            return 1
        if step("drvunload drvtest", [r"unload complete"], label="drvunload cycle %d" % (i + 2)) is None:
            return 1

    end_seg = step("drvstat", [r"img_bytes_live=\d+", r"rollbacks=[1-9]"],
                   label="drvstat (final)")
    if end_seg is None:
        return 1
    end = _live_bytes(end_seg)
    print("    final image bytes    = %d" % end)
    if end != baseline:
        print("FAIL: image bytes grew by %d (baseline %d, final %d) -- a path leaks"
              % (end - baseline, baseline, end))
        rc = 1
    else:
        print("ok  image_bytes_live returned to baseline -- no image leak")
    return rc


def main():
    args = sys.argv[1:]
    suite = False
    drv = False
    if args and args[0] == "--suite":
        suite = True
        args = args[1:]
    elif args and args[0] == "--drv":
        drv = True
        args = args[1:]
    img = args[0] if args else "build/console.img"
    cmds = [c for c, _ in SUITE] if suite else args[1:]

    sock_path = os.path.join(tempfile.gettempdir(), "sercmd_%d.sock" % os.getpid())
    if os.path.exists(sock_path):
        os.unlink(sock_path)

    errlog = tempfile.NamedTemporaryFile(prefix="sercmd_err_", suffix=".log",
                                         delete=False)
    proc = subprocess.Popen(
        ["qemu-system-x86_64", "-m", "512M", "-display", "none", "-no-reboot",
         "-chardev", "socket,id=ser,path=%s,server=on,wait=off" % sock_path,
         "-serial", "chardev:ser",
         "-drive", "format=raw,file=%s" % img],
        stdout=errlog, stderr=errlog)

    def cleanup(code):
        try:
            proc.kill()
            proc.wait(timeout=5)
        except Exception:
            pass
        if os.path.exists(sock_path):
            os.unlink(sock_path)
        return code

    # ---- connect to the console, then wait for its ready line ----------
    conn = None
    deadline = time.time() + 40
    while time.time() < deadline and proc.poll() is None:
        if os.path.exists(sock_path):
            try:
                c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                c.settimeout(1.0)
                c.connect(sock_path)
                conn = c
                break
            except OSError:
                pass
        time.sleep(0.2)
    if conn is None:
        print("FAIL: no serial console socket (qemu rc=%r)" % proc.poll())
        print(open(errlog.name, encoding="latin-1", errors="replace").read()[-2000:])
        return cleanup(1)

    conn.settimeout(0.2)
    buf = bytearray()

    def pump(seconds):
        end = time.time() + seconds
        while time.time() < end:
            try:
                d = conn.recv(65536)
                if not d:
                    return
                buf.extend(d)
            except socket.timeout:
                pass
            except OSError:
                return

    pump(4)
    if b"serial command console ready" not in bytes(buf):
        pump(25)
    if b"serial command console ready" not in bytes(buf):
        print("FAIL: console never announced itself")
        print(bytes(buf).decode("latin-1", "replace")[-2000:])
        return cleanup(1)
    print("ok: console ready")

    def exec_cmd(cmd, timeout=180):
        """Run one line; return (output, ok).  ok is False if the end marker
        never arrived (the console is wedged or the command hung)."""
        conn.sendall((cmd + "\n").encode())
        start = len(buf)
        end = time.time() + timeout
        while time.time() < end:
            pump(0.5)
            if "[sh] done" in bytes(buf[start:]).decode("latin-1", "replace"):
                break
        seg = bytes(buf[start:]).decode("latin-1", "replace")
        return seg, ("[sh] done" in seg)

    rc = 0
    if drv:
        rc = run_driver_suite(exec_cmd)
        print("RESULT:", "PASS" if rc == 0 else "FAIL")
        return cleanup(rc)

    for cmd in cmds:
        seg, ok = exec_cmd(cmd)
        if not ok:
            print("FAIL: no [sh] done for %r" % cmd)
            print(seg[-1500:])
            rc = 1
            break
        if "[sh] > %s" % cmd not in seg:
            print("note: echo marker missing for %r" % cmd)

        if suite:
            needs = dict(SUITE)[cmd]
            bad = [p for p in needs if not re.search(p, seg, re.M)]
            if bad:
                print("FAIL: %r did not produce /%s/" % (cmd, bad[0]))
                print(seg[-1500:])
                rc = 1
                break
            print("ok  %-26s (%d patterns)" % (cmd, len(needs)))
        else:
            print("---- %s ----" % cmd)
            print(seg.replace("\r", ""))

    print("RESULT:", "PASS" if rc == 0 else "FAIL")
    return cleanup(rc)


if __name__ == "__main__":
    sys.exit(main())
