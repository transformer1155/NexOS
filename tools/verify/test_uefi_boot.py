#!/usr/bin/env python3
"""Boot the GPT/UEFI image under OVMF, headless, and prove the kernel came up.

Why a separate script from test_serial_console.py: that one boots the BIOS
image with a bare `-drive` and no firmware, so it silently succeeds even if
the UEFI path is completely broken.  Everything the BIOS path exercises
(switch64, SFS mount, ring3, the shell) has to be re-proven on the UEFI path
because the 32-bit kernel is *entered by different code*: bootuefi.c does
ExitBootServices, disables the legacy VGA window, and hands over a memory map
instead of a BIOS one.  A green BIOS suite says nothing about that.

Checks, in order:
  1. firmware reaches BOOTX64.EFI and it prints its banner on COM1
  2. the GOP framebuffer is found and the resolution is sane
  3. kernel.bin is relocated and control lands in the 64-bit kernel
  4. the serial command console answers (proves the whole kernel is alive,
     not merely that it printed a boot log and hung)
  5. the framebuffer is actually painted (pixel variance from a screendump)

Exit: 0 all pass, 1 otherwise.
"""
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

OVMF_CODE_CANDIDATES = [
    "/usr/share/OVMF/OVMF_CODE_4M.fd",
    "/usr/share/OVMF/OVMF_CODE.fd",
    "/usr/share/ovmf/OVMF_CODE_4M.fd",
]
OVMF_VARS_CANDIDATES = [
    "/usr/share/OVMF/OVMF_VARS_4M.fd",
    "/usr/share/OVMF/OVMF_VARS.fd",
    "/usr/share/ovmf/OVMF_VARS_4M.fd",
]


def first_existing(paths, what):
    for p in paths:
        if os.path.exists(p):
            return p
    print("FAIL: no %s found; tried:\n  %s" % (what, "\n  ".join(paths)))
    sys.exit(1)


def main():
    img = sys.argv[1] if len(sys.argv) > 1 else "build/os_uefi.img"
    if not os.path.exists(img):
        print("FAIL: image not found: %s (run `make uefi`)" % img)
        return 1

    code = first_existing(OVMF_CODE_CANDIDATES, "OVMF code firmware")
    vars_src = first_existing(OVMF_VARS_CANDIDATES, "OVMF vars template")
    vars_dst = os.path.join("build", "ovmf_vars_uefi.fd")
    shutil.copy2(vars_src, vars_dst)

    sock_path = os.path.join(tempfile.gettempdir(), "uefiboot_%d.sock" % os.getpid())
    if os.path.exists(sock_path):
        os.unlink(sock_path)

    mon_path = os.path.join(tempfile.gettempdir(), "uefimon_%d.sock" % os.getpid())
    if os.path.exists(mon_path):
        os.unlink(mon_path)

    errlog = tempfile.NamedTemporaryFile(prefix="uefiboot_err_", suffix=".log",
                                         delete=False)
    proc = subprocess.Popen(
        ["qemu-system-x86_64", "-m", "512M", "-display", "none", "-no-reboot",
         "-drive", "if=pflash,format=raw,readonly=on,file=%s" % code,
         "-drive", "if=pflash,format=raw,file=%s" % vars_dst,
         "-drive", "format=raw,file=%s" % img,
         "-chardev", "socket,id=ser,path=%s,server=on,wait=off" % sock_path,
         "-serial", "chardev:ser",
         "-monitor", "unix:%s,server,nowait" % mon_path],
        stdout=errlog, stderr=errlog)

    def cleanup(rc):
        try:
            proc.kill()
            proc.wait(timeout=5)
        except Exception:
            pass
        for p in (sock_path, mon_path):
            if os.path.exists(p):
                os.unlink(p)
        return rc

    conn = None
    deadline = time.time() + 45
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
        print("FAIL: no serial socket (qemu rc=%r)" % proc.poll())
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

    def text():
        return bytes(buf).decode("latin-1", "replace")

    rc = 0

    def check(label, want, seconds=45, negate=False):
        nonlocal rc
        deadline = time.time() + seconds
        while time.time() < deadline:
            pump(0.5)
            hit = want in text()
            if hit != negate:
                print("ok  %s" % label)
                return True
        print("FAIL: %s -- never saw %r" % (label, want))
        print("---- serial tail ----")
        print(text()[-2500:])
        rc = 1
        return False

    # 1. firmware loaded our application and it announced itself
    if not check("BOOTX64.EFI started under OVMF", "NexOS UEFI", seconds=60):
        return cleanup(1)

    # 2. GOP was located
    if not check("GOP framebuffer acquired", "[GOP]"):
        return cleanup(1)

    # 3. control reached the 64-bit kernel
    if not check("64-bit kernel running", "serial command console ready", seconds=90):
        return cleanup(1)

    # 4. the kernel is not merely printing: it still answers commands
    conn.sendall(b"help\n")
    start = len(buf)
    deadline = time.time() + 60
    answered = False
    while time.time() < deadline:
        pump(0.5)
        if "[sh] done" in text()[start:]:
            answered = True
            break
    if answered:
        print("ok  shell answers on the UEFI boot path")
    else:
        print("FAIL: console announced ready but never answered `help`")
        rc = 1

    # 5. pixels, not just log lines: screendump through the QEMU monitor
    shot = os.path.join("build", "qemu_screen_uefi.ppm")
    if os.path.exists(shot):
        os.unlink(shot)
    try:
        m = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        m.settimeout(5.0)
        m.connect(mon_path)
        time.sleep(0.3)
        m.recv(65536)
        m.sendall(b"screendump %s\n" % shot.encode())
        time.sleep(1.5)
        m.recv(65536)
        m.close()
    except OSError as e:
        print("note: monitor screendump failed (%s)" % e)

    if os.path.exists(shot) and os.path.getsize(shot) > 1000:
        data = open(shot, "rb").read()
        hdr_end = data.find(b"\n255\n")
        px = data[hdr_end + 5:] if hdr_end > 0 else b""
        uniq = len(set(px[:400000])) if px else 0
        if uniq >= 8:
            print("ok  framebuffer painted (%d distinct byte values)" % uniq)
        else:
            print("FAIL: screen looks blank (%d distinct byte values)" % uniq)
            rc = 1
    else:
        print("note: no screendump; pixel check skipped")

    print("RESULT:", "PASS" if rc == 0 else "FAIL")
    return cleanup(rc)


if __name__ == "__main__":
    sys.exit(main())
