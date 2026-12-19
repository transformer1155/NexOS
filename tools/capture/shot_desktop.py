#!/usr/bin/env python3
"""One-off: boot the image headless, wait for the ring-3 desktop, screendump.

Usage: python3 tools/capture/shot_desktop.py <image> <out.ppm> [port]

Kept separate from the assertions in tools/pkg/test_winsrv.py so a visual
regression (corner radius, AA rim) can be eyeballed without running the
whole window-service suite.
"""
import os
import socket
import subprocess
import sys
import time

PORT = 4471
SER = "/tmp/shot_serial.sock"
ERR = "/tmp/shot_qemu.err"


def wait_sock(port, timeout=20.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=1.0)
            return s
        except OSError:
            time.sleep(0.2)
    return None


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    img, out = sys.argv[1], sys.argv[2]
    port = int(sys.argv[3]) if len(sys.argv) > 3 else PORT
    for f in (SER, out):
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
        "-chardev", f"socket,id=ser,path={SER},server=on,wait=off",
        "-serial", "chardev:ser",
        "-monitor", f"tcp:127.0.0.1:{port},server,nowait",
        "-drive", f"format=raw,file={img}",
    ], stdout=errf, stderr=errf)

    mon = wait_sock(port)
    if not mon:
        qemu.kill()
        print("FAIL: monitor not ready")
        return 1
    mon.settimeout(3.0)
    try:
        mon.recv(65536)
    except (TimeoutError, socket.timeout):
        pass

    # Wait for the desktop, then let a few animation frames settle so the
    # screenshot is not taken mid-hover/mid-pop.
    ser = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    ser.settimeout(0.5)
    for _ in range(40):
        try:
            ser.connect(SER)
            break
        except OSError:
            time.sleep(0.2)
    buf = b""
    end = time.time() + 75
    while time.time() < end:
        if b"DESKTOP_SHELL_UP" in buf:
            break
        try:
            d = ser.recv(65536)
            if not d:
                break
            buf += d
        except (TimeoutError, socket.timeout):
            pass
    print("[*] desktop up: %s" % (b"DESKTOP_SHELL_UP" in buf))
    time.sleep(3.0)

    if os.path.exists(out):
        os.remove(out)
    mon.sendall(f"screendump {out}\n".encode())
    for _ in range(40):
        if os.path.exists(out) and os.path.getsize(out) > 1024:
            break
        time.sleep(0.25)
    ok = os.path.exists(out)
    if ok:
        print("[*] wrote %s (%d bytes)" % (out, os.path.getsize(out)))
    else:
        print("FAIL: no screendump")
    mon.close()
    ser.close()
    qemu.terminate()
    try:
        qemu.wait(timeout=10)
    except subprocess.TimeoutExpired:
        qemu.kill()
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
