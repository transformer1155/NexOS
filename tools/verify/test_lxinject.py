#!/usr/bin/env python3
"""Headless proof of the VMM's `lxinject nmi <vcpu>` host command.

The NexOS shell is blocked inside svm_lx_bringup() for the entire VMRUN loop,
so a COM1 line typed while the guest runs is NOT seen by kernel_exec_line().
This test proves the dedicated in-loop poller: it boots the guest with the
0x5023 magic flag, waits until the guest is at its prompt, sends
`lxinject nmi 0` on COM1, and requires the VMM to log the latch plus an
EVENTINJ arm.  The guest's own nxsh script samples /proc/interrupts before
and after a 10-second sleep so the host-injected NMI is visible in the
guest's counter.

No login is involved: the headless shell's password reader is PS/2-only,
while this test deliberately exercises the channel that IS available
mid-guest -- COM1.

Exit 0 only when the injection line, the guest count increase, and the VMM
counter are all present.
"""
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
KERNEL = os.path.join(ROOT, "build/lx/vmlinuz")
INITRD = os.path.join(ROOT, "build/lx/initramfs.cpio")
IMAGE = os.path.join(ROOT, "build/os_v2.img")

if not all(os.path.exists(p) for p in (KERNEL, INITRD, IMAGE)):
    print("FAIL: kernel/initramfs/image missing")
    sys.exit(2)

tmp = tempfile.mkdtemp(prefix="lxinject_")
sock_path = os.path.join(tmp, "ser.sock")
disk_path = os.path.join(tmp, "kernel_disk.img")
con_path = os.path.join(tmp, "guest_con.log")
err_path = os.path.join(tmp, "qemu_err.log")

# kernel | LXR1 | initramfs | LXC1(host-injected nxsh commands).
# The `sleep 10` opens a deterministic window for the host COM1 command;
# the guest console samples NMI counts on both sides of it.
img = bytearray(open(KERNEL, "rb").read())
size = os.path.getsize(INITRD)
off = 32768 * 512
img += b"\0" * (off - len(img))
cmds = (b"[lxinject-host-cmd] before\n"
        b"cat /proc/interrupts | grep NMI\n"
        b"sleep 10\n"
        b"cat /proc/interrupts | grep NMI\n"
        b"[lxinject-host-cmd] after\n"
        b"poweroff\n")
hdr = b"LXR1" + struct.pack("<I", size) + b"\0" * 504
pad = (-size) % 512
kb = b"LXC1" + struct.pack("<I", len(cmds)) + cmds
kb += b"\0" * (512 - len(kb))
open(disk_path, "wb").write(bytes(img) + hdr + open(INITRD, "rb").read() +
                            b"\0" * pad + kb + b"\0" * 512)

proc = subprocess.Popen(
    ["qemu-system-x86_64", "-m", "2048", "-display", "none", "-no-reboot",
     "-enable-kvm", "-cpu", "host",
     "-chardev", "socket,id=ser,path=%s,server=on,wait=off" % sock_path,
     "-serial", "chardev:ser",
     "-serial", "file:%s" % con_path,
     "-drive", "format=raw,file=%s,if=ide,index=0" % IMAGE,
     "-drive", "format=raw,file=%s,if=ide,index=2" % disk_path,
     "-device", "loader,addr=0x5023,data=1,data-len=1",
     "-device", "isa-debug-exit,iobase=0x501,iosize=0x04"],
    stdout=open(err_path, "wb"), stderr=subprocess.STDOUT)


def finish(code):
    try:
        proc.kill()
        proc.wait(timeout=5)
    except Exception:
        pass
    return code


conn = None
deadline = time.time() + 120
while time.time() < deadline and proc.poll() is None:
    if os.path.exists(sock_path):
        try:
            c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            c.settimeout(0.5)
            c.connect(sock_path)
            conn = c
            break
        except OSError:
            pass
    time.sleep(0.2)
if conn is None:
    print("FAIL: no COM1 socket")
    print(open(err_path, errors="replace").read()[-1500:])
    sys.exit(finish(1))

conn.settimeout(0.2)
log = bytearray()


def pump(seconds):
    end = time.time() + seconds
    while time.time() < end:
        try:
            data = conn.recv(65536)
            if data:
                log.extend(data)
        except socket.timeout:
            pass
        except OSError:
            return


def wait_for(pat, seconds, what):
    end = time.time() + seconds
    while time.time() < end:
        pump(0.2)
        if re.search(pat, log.decode("utf-8", "replace")):
            print("ok  %s" % what)
            return True
        if proc.poll() is not None:
            break
    print("FAIL: timeout waiting for %s" % what)
    return False


def guest_text():
    try:
        return open(con_path, errors="replace").read()
    except FileNotFoundError:
        return ""


def wait_guest_file(pat, seconds, what):
    end = time.time() + seconds
    while time.time() < end:
        if re.search(pat, guest_text()):
            print("ok  %s" % what)
            return True
        if proc.poll() is not None:
            break
        pump(0.2)
    print("FAIL: timeout waiting for %s" % what)
    return False


rc = 0
if not wait_for(r"VMRUN -> the kernel", 180, "guest VMRUN started"):
    rc = 1
elif not wait_guest_file(r"\[lxinject-host-cmd\] before", 240,
                         "guest printed the pre-injection marker"):
    rc = 1
else:
    # The guest is now inside its 10-second sleep.  The shell is still
    # inside svm_lx_bringup(); only lx_host_cmd_poll() can consume this line.
    try:
        conn.sendall(b"lxinject nmi 0\n")
    except OSError as e:
        print("FAIL: COM1 write failed: %s" % e)
        rc = 1
    print("-> lxinject nmi 0 (COM1, mid-guest)")
    if not wait_for(r"\[LX\] lxinject nmi -> vcpu0 cmd=\d+", 120,
                    "COM1 lxinject latched an NMI mid-run"):
        rc = 1
    if not wait_for(r"nmi_inj=[1-9]", 180, "VMM armed NMI EVENTINJ"):
        rc = 1

text = log.decode("utf-8", "replace")
print("\n=== host-commentary checks ===")
host_lines = [x for x in text.splitlines() if "lxinject" in x or "nmi_inj=" in x]
print("\n".join(host_lines[-8:]))
try:
    guest = open(con_path, errors="replace").read()
except FileNotFoundError:
    guest = ""
markers = re.findall(r"NMI:\s+(\d+)", guest)
if len(markers) >= 2 and int(markers[-1]) > int(markers[0]):
    print("ok  guest NMI count %s -> %s (host-injected)" %
          (markers[0], markers[-1]))
else:
    print("FAIL: guest NMI count did not increase (%r)" % markers)
    rc = 1

print("ACCEPTANCE_RC=%d" % rc)
sys.exit(finish(rc))
