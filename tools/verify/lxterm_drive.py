#!/usr/bin/env python3
"""Drive the LX guest through a LIVE keyboard (isa-serial at 0x640).

There is no scripted command block on disk in this run: every byte the
guest's nxsh sees is typed here, after the guest is already at its prompt.
That is the difference between "a pre-recorded demo" and "a terminal".

  argv: <image> <kbd-socket> <serial-log> <console-log> <kernel-disk>

Exit 0 only when every expected line was seen.
"""
import os
import random
import re
import socket
import subprocess
import sys
import time

img, sock_path, ser_path, con_path, disk_path = sys.argv[1:6]
qerr_path = "/tmp/lxterm_qerr.log"
timeout_total = float(os.environ.get("LXTERM_TIMEOUT", "600"))

for p in (sock_path, ser_path, con_path, qerr_path):
    try:
        os.unlink(p)
    except FileNotFoundError:
        pass


def read(p):
    try:
        with open(p, "rb") as f:
            return f.read().decode("utf-8", "replace")
    except FileNotFoundError:
        return ""


qemu = subprocess.Popen(
    [
        "qemu-system-x86_64", "-enable-kvm", "-cpu", "host",
        "-drive", "format=raw,file=%s,cache=writeback,if=ide,index=0" % img,
        "-drive", "format=raw,file=%s,cache=writeback,if=ide,index=2" % disk_path,
        "-device", "loader,addr=0x5023,data=1,data-len=1",   # real Linux guest
        "-device", "loader,addr=0x5025,data=1,data-len=1",   # nxsh + vkbd ports
        # The keyboard: a 16550 at 0x640 (nothing the guest probes) whose
        # chardev is a unix socket this script connects to.  The VMM polls
        # it and feeds bytes to the guest's 0x620.
        "-chardev", "socket,id=lkbd,path=%s,server=on,wait=off" % sock_path,
        "-device", "isa-serial,iobase=0x640,irq=10,chardev=lkbd",
        "-device", "isa-debug-exit,iobase=0x501,iosize=0x04",
        "-m", "2048", "-display", "none", "-no-reboot",
        "-serial", "file:%s" % ser_path,
        "-serial", "file:%s" % con_path,
    ],
    stdout=open(qerr_path, "wb"),
    stderr=subprocess.STDOUT,
)

t0 = time.time()
failures = []


def elapsed():
    return time.time() - t0


def wait_re(pat, path, limit, what):
    """Wait until `pat` appears in `path`; returns the whole text or None."""
    deadline = time.time() + limit
    while time.time() < deadline:
        txt = read(path)
        if re.search(pat, txt):
            return txt
        if qemu.poll() is not None:
            print("FAIL: qemu exited (%s) while waiting for %s" %
                  (qemu.returncode, what))
            return None
        if elapsed() > timeout_total:
            print("FAIL: overall time budget exhausted waiting for %s" % what)
            return None
        time.sleep(0.4)
    print("FAIL: timeout waiting for %s" % what)
    return None


# ---- 1. the guest must reach an interactive prompt with nothing pre-typed --
# Wait for "[boot] ready", not for "entering nxsh": /boot.sh runs *after* that
# message and its module loads cost minutes of guest time, so a prompt-only
# wait would time out on a healthy boot.
if not wait_re(r"\[boot\] ready", con_path, 900, "boot bring-up"):
    failures.append("guest bring-up never finished")
if not wait_re(r"nxsh> ", con_path, 120, "first prompt"):
    failures.append("no nxsh prompt on the guest console")

sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
deadline = time.time() + 30
while True:
    try:
        sock.connect(sock_path)
        break
    except (FileNotFoundError, ConnectionRefusedError):
        if time.time() > deadline:
            print("FAIL: could not connect to the keyboard socket")
            sys.exit(1)
        time.sleep(0.3)
print("== keyboard socket connected at %.1fs ==" % elapsed())


def type_line(line, per_char=0.02):
    """Type like a human: byte at a time, so the 16550 receive FIFO never
    overruns (QEMU drops a byte if a second one lands while DR is set)."""
    data = (line + "\n").encode()
    for i in range(len(data)):
        sock.sendall(data[i:i + 1])
        time.sleep(per_char)
    print("-> %s" % line)


def expect(marker, limit, what, since=0):
    """Wait until `marker` appears in the console log *after* offset since."""
    deadline = time.time() + limit
    while time.time() < deadline:
        txt = read(con_path)[since:]
        if marker in txt:
            print("PASS: %s" % what)
            return True
        if qemu.poll() is not None:
            break
        if elapsed() > timeout_total:
            break
        time.sleep(0.4)
    print("FAIL: %s (never saw %r)" % (what, marker))
    failures.append(what)
    return False


# ---- 2. live commands: nothing here exists on the disk image --------------
base = len(read(con_path))
type_line("echo LIVE-TERMINAL-OK")
expect("LIVE-TERMINAL-OK", 60, "typed echo executed", base)

base = len(read(con_path))
type_line("uname")
if expect("Linux ", 60, "uname answered a live request", base):
    pass

a, b = random.randint(100, 999), random.randint(100, 999)
base = len(read(con_path))
type_line("echo CALC-$((%d+%d))" % (a, b))
expect("CALC-%d" % (a + b), 120,
       "busybox evaluated an expression chosen at run time", base)

base = len(read(con_path))
type_line("ls /bin")
expect("busybox", 120, "ls /bin listed the live rootfs", base)

base = len(read(con_path))
type_line("poweroff")
expect("nxsh: powering off", 90, "guest powered off on a typed command", base)

# ---- 3. the VMM must have noticed the live keyboard ----------------------
txt = read(ser_path)
if "live keyboard: isa-serial at 0x640 attached" in txt:
    print("PASS: VMM attached the live keyboard")
else:
    print("FAIL: VMM never reported the live keyboard")
    failures.append("VMM live keyboard attach")

# ---- 4. clean exit -------------------------------------------------------
try:
    qemu.wait(timeout=45)
except subprocess.TimeoutExpired:
    qemu.kill()
    qemu.wait()
print("== qemu exit %s after %.1fs ==" % (qemu.returncode, elapsed()))

print()
print("== guest console tail ==")
print("\n".join(read(con_path).splitlines()[-25:]))
print()
if failures:
    print("RESULT: FAIL (%d)" % len(failures))
    for f in failures:
        print("  - %s" % f)
    sys.exit(1)
print("RESULT: PASS (live keyboard terminal)")
