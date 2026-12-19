#!/usr/bin/env python3
"""Boot once, open each package, screendump it, close it -- one PNG per app.

Visual acceptance for the Chinese UI (M-061): a text-only assertion cannot
tell a correct glyph from a missing-glyph box, so this produces one image
per application for eyeballing.

Usage: python3 tools/capture/shot_apps.py [image] [outdir]
"""
import os
import socket
import subprocess
import sys
import time

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
OUTDIR = sys.argv[2] if len(sys.argv) > 2 else "build/apps"
PORT = int(os.environ.get("NEX_MON_PORT", "4492"))
SER = "/tmp/apps_serial.sock"
ERR = "/tmp/apps_qemu.err"

APPS = [
    ("about",    "nexos.app.about"),
    ("calc",     "nexos.app.calc"),
    ("files",    "nexos.app.files"),
    ("notepad",  "nexos.app.notepad"),
    ("monitor",  "nexos.app.monitor"),
    ("settings", "nexos.app.settings"),
    ("wifi",     "nexos.app.wifi"),
    ("hello",    "nexos.app.hello"),
]


def wait_tcp(port, timeout=25.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=1.0)
        except OSError:
            time.sleep(0.2)
    return None


def main():
    os.makedirs(OUTDIR, exist_ok=True)
    for f in (SER,):
        try:
            os.remove(f)
        except OSError:
            pass

    errf = open(ERR, "wb")
    qemu = subprocess.Popen([
        "qemu-system-x86_64", "-m", "512M", "-display", "none", "-no-reboot",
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

    def wait_for(needle, timeout=120.0):
        end = time.time() + timeout
        while time.time() < end:
            if needle in bytes(buf).decode("latin-1", "replace"):
                return True
            pump(0.4)
        return False

    def cmd(c, timeout=60.0):
        start = len(buf)
        ser.sendall((c + "\n").encode())
        end = time.time() + timeout
        while time.time() < end:
            pump(0.3)
            if "[sh] done" in bytes(buf[start:]).decode("latin-1", "replace"):
                return bytes(buf[start:]).decode("latin-1", "replace")
        return bytes(buf[start:]).decode("latin-1", "replace")

    def shot(path):
        try:
            os.remove(path)
        except OSError:
            pass
        mon.sendall(b"screendump %s\r\n" % path.encode())
        end = time.time() + 25
        while time.time() < end:
            pump(0.4)
            if os.path.exists(path) and os.path.getsize(path) > 1000:
                return True
        return False

    rc = 0
    try:
        if not wait_for("serial command console ready"):
            print("FAIL: console never came up")
            return 1
        if not wait_for("DESKTOP_SHELL_UP"):
            print("FAIL: desktop never came up")
            return 1
        print("[*] desktop up")

        for name, pid in APPS:
            cmd("pkgs launch %s new" % pid)
            pump(2.5)
            ppm = "/tmp/app_%s.ppm" % name
            png = os.path.join(OUTDIR, "%s.png" % name)
            if shot(ppm):
                subprocess.call(["python3", "tools/capture/ppm2png.py", ppm, png])
                print("[*] %-9s -> %s" % (name, png))
            else:
                print("FAIL: no screendump for %s" % name)
                rc = 1
            cmd("pkgs close %s" % pid)
            pump(1.0)
    finally:
        ser.close()
        mon.close()
        qemu.kill()
        qemu.wait()

    print("RESULT:", "OK" if rc == 0 else "FAIL")
    return rc


if __name__ == "__main__":
    sys.exit(main())
