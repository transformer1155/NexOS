#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Boot the experimental image, wait for the desktop, and screendump it.

Exploration helper for the D0 (cooperative PE) work: the 64-bit kernel has
no serial console command input, so a PE can only be launched from the
GUI terminal.  This script parks a QEMU instance with a monitor socket and
saves the framebuffer so the terminal icon can be located.

Usage:  python3 tools/verify/pe_coop_probe.py [image] [out.ppm]
"""
import os
import socket
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
os.chdir(ROOT)

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/coop.img"
OUT = sys.argv[2] if len(sys.argv) > 2 else "build/coop_shot.ppm"
LOG = "/tmp/coop_probe_ser.log"
PORT = 4491


def wait_port(timeout=40.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            return socket.create_connection(("127.0.0.1", PORT), timeout=0.5)
        except OSError:
            time.sleep(0.2)
    raise RuntimeError("monitor did not come up")


def read_log():
    try:
        with open(LOG, "rb") as f:
            return f.read().decode("latin-1", "ignore")
    except OSError:
        return ""


def main():
    open(LOG, "w").close()
    errf = open("/tmp/coop_probe_qemu.err", "wb")
    q = subprocess.Popen([
        "qemu-system-x86_64", "-m", "256M", "-display", "none", "-no-reboot",
        "-monitor", "tcp:127.0.0.1:%d,server,nowait" % PORT,
        "-chardev", "file,id=ser,path=%s" % LOG,
        "-serial", "chardev:ser",
        "-drive", "format=raw,file=%s" % IMG,
    ], stdout=errf, stderr=errf)
    mon = wait_port()
    mon.settimeout(5.0)
    try:
        mon.recv(65536)
    except (socket.timeout, TimeoutError):
        pass

    end = time.time() + 60
    while time.time() < end:
        if "[FPS]" in read_log():
            break
        time.sleep(0.5)
    time.sleep(3.0)

    mon.sendall(b"screendump %s\n" % OUT.encode())
    time.sleep(2.0)
    mon.sendall(b"quit\n")
    time.sleep(0.5)
    try:
        q.wait(timeout=5.0)
    except subprocess.TimeoutExpired:
        q.kill()
    errf.close()
    print("saved:", OUT, "exists:", os.path.exists(OUT))
    print("serial tail:")
    print("\n".join(read_log().splitlines()[-6:]))


if __name__ == "__main__":
    main()
