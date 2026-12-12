#!/usr/bin/env python3
"""Acceptance: the `linux` command keeps ONE guest booted across commands.

What makes this different from test_linux_app.py (the desktop icon) is what
it is allowed to prove: `lxguest` boots a guest per invocation, so nothing in
that run can show a *second* command reaching the *same* kernel.  Here the
kernel image is fixed and the guest disk is fixed, so "booting" is a visible
line in the log -- and the assertion is that it appears exactly once for
three host commands.

  1. the headless COM1 console is up
  2. `linux start` boots the guest and stops at the nxsh prompt
  3. `linux run uname -a` returns the guest's own uname
  4. `linux run cat /proc/uptime` returns an uptime that is already nonzero,
     i.e. it ran in the kernel the first command booted
  5. a slow command's output is painted WHILE it runs, not dumped at the end
  6. the guest was booted ONCE (one banner, one "booting a real Linux")
  7. `linux stop` powers the guest off and releases the VM
  8. the machine never reset (no CPU Reset in QEMU's log)
"""
import os
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time

IMG   = os.environ.get("NEX_IMG", "build/os_v2.img")
WORK  = "/tmp/lxres_work.img"
DISK  = "/tmp/lxres_disk.img"
CMDS  = "/tmp/lxres_cmds.txt"
QLOG  = "/tmp/lxres_qemu_d.log"
ESOCK = "/tmp/lxres_%d.sock" % os.getpid()
MPORT = 4519
PPM   = "/tmp/lxres_screen.ppm"
PNG   = "build/qemu_screen_linux_run.png"


def screendump():
    """One screendump, one fresh monitor connection.

    QEMU's monitor serves a single client, so holding the socket open is what
    makes the next command hang on a connection nobody services.
    """
    try:
        m = socket.create_connection(("127.0.0.1", MPORT), timeout=5)
    except OSError:
        return False
    try:
        try:
            m.recv(65536)
        except OSError:
            pass
        m.sendall(("screendump %s\n" % PPM).encode())
        time.sleep(0.8)
        try:
            m.recv(65536)
        except OSError:
            pass
        return os.path.exists(PPM)
    finally:
        m.close()


def main():
    import faulthandler
    faulthandler.dump_traceback_later(300, repeat=True)

    for f in ("build/lx/vmlinuz", "build/lx/initramfs.cpio"):
        if not os.path.exists(f):
            print("FATAL: %s missing" % f)
            return 2

    # No host-written command block: this is a resident session, the shell
    # types every line.  (The file still has to exist for mkdisk.)
    with open(CMDS, "w") as f:
        f.write("poweroff\n")
    if subprocess.call(["python3", "tools/lx/mkdisk.py",
                        "build/lx/vmlinuz", "build/lx/initramfs.cpio",
                        DISK, CMDS]) != 0:
        print("FATAL: mkdisk failed")
        return 2
    subprocess.call(["cp", "-f", IMG, WORK])
    for p in (ESOCK, QLOG):
        try:
            os.remove(p)
        except OSError:
            pass

    errf = open("/tmp/lxres_qemu.log", "wb")
    # 1024M: the VMM wants a 256 MiB contiguous guest window.  No 0x5023:
    # the guest must be started by the command, not by the boot path.
    qemu = subprocess.Popen([
        "qemu-system-x86_64", "-enable-kvm", "-cpu", "host",
        "-m", "1024M", "-display", "none", "-no-reboot",
        "-d", os.environ.get("NEX_DLOG", "cpu_reset,guest_errors"), "-D", QLOG,
        "-chardev", "socket,id=ser,path=%s,server=on,wait=off" % ESOCK,
        "-serial", "chardev:ser",
        "-monitor", "tcp:127.0.0.1:%d,server,nowait" % MPORT,
        "-drive", "format=raw,file=%s,cache=writeback,if=ide,index=0" % WORK,
        "-drive", "format=raw,file=%s,cache=writeback,if=ide,index=2" % DISK,
    ], stdout=errf, stderr=errf)

    ok = True
    buf = bytearray()
    conn_alive = threading.Event()
    conn_alive.set()

    def need(cond, msg):
        nonlocal ok
        if cond:
            print("PASS:", msg)
        else:
            print("FAIL:", msg)
            ok = False

    conn = None
    try:
        end = time.time() + 60
        while conn is None and time.time() < end:
            if os.path.exists(ESOCK):
                try:
                    c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    c.settimeout(1.0)
                    c.connect(ESOCK)
                    conn = c
                    break
                except OSError:
                    pass
            time.sleep(0.2)
        if conn is None:
            print("FAIL: no serial console socket")
            return 1
        conn.settimeout(0.2)

        def pump(seconds):
            e = time.time() + seconds
            while time.time() < e:
                try:
                    d = conn.recv(65536)
                    if not d:
                        conn_alive.clear()      # QEMU closed its end
                        return
                    buf.extend(d)
                except socket.timeout:
                    pass
                except OSError:
                    return

        def wait_for(pat, timeout):
            e = time.time() + timeout
            while time.time() < e:
                if re.search(pat, bytes(buf).decode("latin-1", "replace")):
                    return True
                pump(0.4)
                if qemu.poll() is not None:
                    return False
            return False

        def sh(cmd, timeout):
            """Send one console line; return its output segment, or None."""
            try:
                conn.sendall((cmd + "\n").encode())
            except OSError:
                print("NOTE: serial socket is gone before %r was sent" % cmd)
                return None
            start = len(buf)
            e = time.time() + timeout
            while time.time() < e:
                pump(0.5)
                if "[sh] done" in bytes(buf[start:]).decode("latin-1", "replace"):
                    return bytes(buf[start:]).decode("latin-1", "replace")
                if qemu.poll() is not None:
                    return None
            return None

        def log():
            return bytes(buf).decode("latin-1", "replace")

        def resets():
            try:
                return open(QLOG, encoding="latin-1",
                            errors="replace").read().count("CPU Reset")
            except OSError:
                return -1

        need(wait_for(r"\[sh\] serial command console ready", 300),
             "headless COM1 command console is up")

        # QEMU logs one "CPU Reset" per cpu_reset(), and this image's own boot
        # produces two before any guest exists (measured on a bare boot with
        # no guest at all).  The assertion is therefore "no NEW reset", which
        # is what a triple fault would add.
        base_resets = resets()
        print("[*] baseline CPU Reset count: %d" % base_resets)

        # ---- 1. boot the resident guest ------------------------------
        seg = sh("linux start", 1500)
        need(seg is not None, "'linux start' returned to the shell")
        seg = seg or ""
        need("[LX] resident: setup done" in seg,
             "the VMM built the VM (VMCB/NPT/guest RAM)")
        need("[LX] resident: guest ready" in seg,
             "the guest reached its nxsh prompt and was parked")
        need("linux: guest ready" in seg,
             "the shell reports the guest as ready")

        # The pause itself is the interesting state: the CPU goes back to the
        # host with a booted VM sitting in memory.  If the machine dies here it
        # is the pause/resume path, not the command channel.
        pump(4)
        alive = qemu.poll() is None and conn_alive.is_set()
        need(alive, "the machine survived the first pause")
        if not alive:
            time.sleep(2)
            print("---- serial tail ----")
            print(log()[-2500:])
            print("---- last QEMU -d lines ----")
            try:
                print(open(QLOG, encoding="latin-1",
                           errors="replace").read()[-4000:])
            except OSError:
                pass
            print("RESULT: FAIL")
            return 1

        # `linux status` reads the per-vCPU counters while the VM is parked:
        # it must not disturb the guest (it is the one command that touches
        # g_lx_vc without going through VMRUN).
        seg = sh("linux status", 120)
        need(seg is not None and "linux: running (paused between commands)" in seg,
             "'linux status' reports the parked session")

        print("[*] CPU Reset count after start: %d" % resets())
        need(resets() == base_resets,
             "the guest boot added no machine reset")

        # ---- 2. first command ---------------------------------------
        seg = sh("linux run uname -a", 600)
        if seg is None:
            print(log()[-4000:])
        need(seg is not None, "'linux run uname -a' returned")
        seg = seg or ""
        need("Linux 7.2.15+kali-amd64 x86_64" in seg,
             "the guest's uname came back through the host shell")
        need("linux: exit 0" in seg, "the guest reported status 0")

        # ---- 3. second command in the SAME kernel --------------------
        seg = sh("linux run cat /proc/uptime", 600)
        need(seg is not None, "'linux run cat /proc/uptime' returned")
        seg = seg or ""
        m = re.search(r"(\d+\.\d+)", seg)
        need(bool(m) and float(m.group(1)) > 0.0,
             "the guest's uptime is nonzero: it did not reboot for this command")
        need("[LX] resident rc=0" in log(),
             "the second command answered with a framed status")

        # ---- 3b. the console is live, not a dump at the end ---------
        # 60 lines, then an 8 s sleep, then a marker.  While the command is
        # still sleeping the screen must already be full of its output.
        # The previous implementation buffered the console and dumped the
        # last 8 KiB on return: nothing appeared until the command was over,
        # which a user reads as a hang.  The kernel reports one line --
        # "paints=N first=Xms end=Yms" -- after the run, so the timing is
        # checkable without interleaving bytes into the guest's own lines.
        slow = ("linux run sh -c 'i=0; while [ $i -lt 60 ]; do echo"
                " STREAMING-LINE-$i; i=$((i+1)); done; sleep 8;"
                " echo TAIL-MARK'")
        start = len(buf)
        try:
            conn.sendall((slow + "\n").encode())
        except OSError:
            print("NOTE: serial socket died before the streaming run")
        # Wait for the last of the 60 lines to reach COM1; the 8 s sleep
        # starts after it, so a screendump here is taken mid-command.
        mid_deadline = time.time() + 120
        while time.time() < mid_deadline:
            pump(0.3)
            if "STREAMING-LINE-59" in bytes(buf[start:]).decode("latin-1",
                                                              "replace"):
                break
        need("STREAMING-LINE-59" in bytes(buf[start:]).decode("latin-1",
                                                              "replace"),
             "the command produced all 60 lines")
        if screendump():
            subprocess.call(["python3", "tools/capture/ppm2png.py", PPM,
                             "build/qemu_screen_linux_stream.png"])
            print("[*] screenshot: build/qemu_screen_linux_stream.png")
        e = time.time() + 180
        while time.time() < e:
            pump(0.5)
            if "[sh] done" in bytes(buf[start:]).decode("latin-1", "replace"):
                break
        stream = bytes(buf[start:]).decode("latin-1", "replace")
        need("TAIL-MARK" in stream, "the command's last line arrived")
        m = re.search(r"\[LX\] stream paints=(\d+) first=(\d+)ms end=(\d+)ms",
                      stream)
        need(m is not None, "the run reported its repaint timing")
        if m:
            paints, first_ms, end_ms = (int(g) for g in m.groups())
            need(paints >= 2,
                 "the output was painted in %d chunks, not all at once" % paints)
            need(first_ms + 3000 < end_ms,
                 "the first repaint (%d ms in) came long before the command"
                 " ended (%d ms): the console was live" % (first_ms, end_ms))
        need("linux: exit 0" in stream, "the slow command exited 0")

        # ---- 4. the whole point: ONE boot ---------------------------
        n_boot = len(re.findall(r"booting a real Linux bzImage", log()))
        need(n_boot == 1,
             "the guest was booted exactly once for three host commands"
             " (saw %d)" % n_boot)

        # VISUAL proof: the host shell printed the guest's answer, and the
        # text console behind it is the one the session handed to the guest.
        if screendump():
            subprocess.call(["python3", "tools/capture/ppm2png.py", PPM, PNG])
            print("[*] screenshot: %s" % PNG)

        print("[*] CPU Reset count before stop: %d" % resets())

        # ---- 5. shut it down ---------------------------------------
        seg = sh("linux stop", 400)
        need(seg is not None, "'linux stop' returned")
        seg = seg or ""
        need("linux: guest stopped" in seg,
             "the resident session released the guest RAM window")
        need("[LX] guest stopped without a triple fault" in seg,
             "the guest powered off cleanly")

        print("[*] CPU Reset count after stop: %d" % resets())
        try:
            open("/tmp/lxres_serial.txt", "w", encoding="latin-1",
                 errors="replace").write(log())
        except OSError:
            pass

        # ---- 6. nothing crashed ------------------------------------
        qlog = ""
        try:
            qlog = open(QLOG, encoding="latin-1", errors="replace").read()
        except OSError:
            pass
        need(qlog.count("CPU Reset") == base_resets,
             "the resident session added no machine reset (a new CPU Reset"
             " would mean a triple fault inside the vCPU)")
        need(qemu.poll() is None, "QEMU is still running")
    finally:
        try:
            qemu.kill()
            qemu.wait(timeout=5)
        except Exception:
            pass
        try:
            os.remove(ESOCK)
        except OSError:
            pass

    print("RESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
