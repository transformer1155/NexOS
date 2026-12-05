#!/usr/bin/env python3
"""Ring-3 bring-up test for the nexos.app.hello package payload.

Drives the EXISTING Stage 22 ring-3 path (`probe64`, int 0x80 gate,
user64_exec) - it does NOT reimplement any ring3 infrastructure:

    boots a THROWAWAY COPY of the image (default /tmp/pkg_hello.img,
    override with argv[1]), logs into the 64-bit shell (root/admin),
    runs `probe64 hello_ring3`, then asserts on the COM1 log:

        present : [K64-LOGIN] OK user=root
                  PKG_RING3_HELLO nexos.app.hello   (write #1)
                  PKG_RING3_ABI_V1                  (write #2, repeat ok)
                  PKG_RING3_PID_OK                  (getpid == 4242)
                  [usys64] exit code 66             (clean SYS_EXIT)
                  [probe64] returned rc=0x42
        absent  : PKG_RING3_PID_BAD, \nHALT, *** USER-MODE FAULT

Image/log/port choices keep this test off the badptr64 session's
slots: monitor port 4456 (theirs 4455), log /tmp/pkg_hello_ser.log,
work copy /tmp/pkg_hello_run.img.  Never writes build/os_v2.img.

Build the payload first:  bash tools/pkg/build_hello_ring3.sh
Patch it into the throwaway image (see M-016 in docs/AGENT_CHANNEL.md).
"""
import os
import re
import shutil
import socket
import subprocess
import sys
import time

IMG = sys.argv[1] if len(sys.argv) > 1 else "/tmp/pkg_hello.img"
WORK = "/tmp/pkg_hello_run.img"
LOG = "/tmp/pkg_hello_ser.log"
ERR = "/tmp/pkg_hello_qemu.err"
PORT = 4456


def wait_sock(port, timeout=40.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=0.5)
        except OSError:
            time.sleep(0.2)
    raise RuntimeError("monitor not ready")


def type_line(mon, s):
    km = {' ': 'spc', '.': 'dot', '/': 'slash', '\\': 'backslash',
          '-': 'minus', '_': 'shift-minus'}
    for ch in s:
        k = f"shift-{ch.lower()}" if 'A' <= ch <= 'Z' else km.get(ch, ch)
        mon.sendall(f"sendkey {k}\n".encode())
        time.sleep(0.07)
    mon.sendall(b"sendkey ret\n")
    time.sleep(0.35)


def log_data():
    try:
        with open(LOG, "rb") as f:
            return f.read().decode("latin-1", "ignore")
    except Exception:
        return ""


def wait_for(substr, timeout=40.0):
    end = time.time() + timeout
    while time.time() < end:
        if substr in log_data():
            return True
        time.sleep(0.3)
    return False


def main():
    if not os.path.exists(IMG):
        print(f"ERROR: image {IMG} not found (build it first)")
        return 2
    shutil.copyfile(IMG, WORK)
    if os.path.exists(LOG):
        os.remove(LOG)

    errf = open(ERR, "wb")
    qemu = subprocess.Popen([
        "qemu-system-x86_64",
        "-drive", f"format=raw,file={WORK}",
        "-m", "128M",
        "-vga", "none",
        "-display", "none",
        "-no-reboot",
        "-monitor", f"tcp:127.0.0.1:{PORT},server,nowait",
        "-chardev", f"file,id=ser,path={LOG}",
        "-serial", "chardev:ser",
    ], stdout=errf, stderr=errf)

    try:
        mon = wait_sock(PORT)
        mon.settimeout(3.0)
        try:
            mon.recv(65536)
        except (TimeoutError, socket.timeout):
            pass

        if not wait_for("kmain64 entered", 60):
            print("FAIL: 64-bit kernel never booted")
            return 1
        logged = False
        for attempt in range(4):
            time.sleep(1.5)
            type_line(mon, "root")
            type_line(mon, "admin")
            if wait_for("[K64-LOGIN] OK user=root", 15):
                logged = True
                break
            print(f"[*] login retry {attempt}")
        if not logged:
            print("FAIL: never logged into the 64-bit shell")
            return 1
        print("[*] logged in; running the package payload in ring 3")
        time.sleep(1.0)

        print("[*] probe64 hello_ring3")
        type_line(mon, "probe64 hello_ring3")
        wait_for("[probe64] returned", 25)
        time.sleep(1.0)

        mon.sendall(b"quit\n")
        time.sleep(1.0)
    finally:
        try:
            qemu.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            qemu.terminate()
            try:
                qemu.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                qemu.kill()
    errf.close()

    if not os.path.exists(LOG):
        print("ERROR: serial log was never created. QEMU stderr:")
        try:
            with open(ERR, "rb") as f:
                print(f.read().decode("latin-1", "ignore")[:2000])
        except Exception:
            pass
        return 1

    data = log_data()
    print("\n--- serial log tail ---")
    print("\n".join(data.splitlines()[-30:]))

    ok = True

    def need(cond, msg):
        nonlocal ok
        if not cond:
            print("FAIL:", msg)
            ok = False

    need("[K64-LOGIN] OK user=root" in data, "shell login never happened")
    need("PKG_RING3_HELLO nexos.app.hello" in data,
         "write() #1 (package identity marker) missing")
    need("PKG_RING3_ABI_V1" in data, "write() #2 (repeat syscall) missing")
    need("PKG_RING3_PID_OK" in data, "getpid() marker missing")
    need("PKG_RING3_PID_BAD" not in data, "getpid() returned the wrong value")
    need("[usys64] exit code 66" in data, "clean SYS_EXIT(66) did not arrive")
    need(re.search(r"\[probe64\] returned rc=0x0*42\b", data) is not None,
         "probe64 did not report exit code 0x42")
    need("*** USER-MODE FAULT" not in data, "the payload faulted in ring 3")
    need("\nHALT" not in data, "kernel hard-halted")

    print()
    if ok:
        print("=== HELLO_RING3 TEST PASS ===")
        return 0
    print("=== HELLO_RING3 TEST FAIL ===")
    return 1


if __name__ == "__main__":
    sys.exit(main())
