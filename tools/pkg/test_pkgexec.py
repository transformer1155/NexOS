#!/usr/bin/env python3
"""P1a end-to-end test: package registry + synchronous ring-3 execution.

Boots a THROWAWAY COPY of the image, then verifies the pkgexec layer:

    boot    : [K64-PKEXEC] registry: 4 package(s): ...
    pkgs    : `pkgs list` shows nexos.app.hello (entry=hello_win) and how
              many windows are live
    run     : `pkgs run nexos.app.hello` executes the payload in ring 3
              through the Stage 22 probe path -- the entry line proves it
              ran at the user window base -- and the shell gets the
              payload's REAL exit code (67 / 0x43), not a placeholder.
    close   : `pkgs close nexos.app.hello` reclaims the window the payload
              left behind, without re-running it.

Scope note: the pixel-level assertions for the window live in
test_winsrv.py.  This suite is the registry + executor lifecycle one --
it must stay runnable even if the payload stops painting.

Own slots only: monitor port 4457, serial log /tmp/pkgexec_ser.log,
work image /tmp/pkgexec_run.img.  Never writes build/os_v2.img.
"""
import os
import re
import shutil
import socket
import subprocess
import sys
import time

IMG = sys.argv[1] if len(sys.argv) > 1 else "/tmp/pkgexec.img"
WORK = "/tmp/pkgexec_run.img"
LOG = "/tmp/pkgexec_ser.log"
ERR = "/tmp/pkgexec_qemu.err"
PORT = 4457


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


def wait_for_re(pattern, timeout=40.0):
    end = time.time() + timeout
    while time.time() < end:
        if re.search(pattern, log_data()):
            return True
        time.sleep(0.3)
    return False


def main():
    if not os.path.exists(IMG):
        print(f"ERROR: image {IMG} not found (copy build/os_v2.img first)")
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

        # registry must be parsed during boot (no typing needed)
        have_reg = wait_for_re(r"\[K64-PKEXEC\] registry: \d+ package\(s\)", 20)
        print(f"[*] registry line seen: {have_reg}")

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
        print("[*] logged in; exercising the pkgexec layer")
        time.sleep(1.0)

        print("[*] pkgs list")
        type_line(mon, "pkgs list")
        wait_for("usage: pkgs list", 15)
        time.sleep(1.0)

        print("[*] pkgs run nexos.app.hello")
        type_line(mon, "pkgs run nexos.app.hello")
        wait_for("[probe64] returned", 30)
        time.sleep(1.0)

        print("[*] pkgs close nexos.app.hello")
        type_line(mon, "pkgs close nexos.app.hello")
        wait_for("pkgs close:", 15)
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
    print("\n".join(data.splitlines()[-32:]))

    ok = True

    def need(cond, msg):
        nonlocal ok
        if not cond:
            print("FAIL:", msg)
            ok = False

    need("[K64-LOGIN] OK user=root" in data, "shell login never happened")
    need(re.search(r"\[K64-PKEXEC\] registry: \d+ package\(s\)", data) is not None,
         "pkgexec registry was not parsed at boot")
    need("nexos.app.hello" in data, "hello package missing from the registry")
    need("entry=hello_win" in data, "pkgs list did not show the entry blob")
    need("caps=0x00008001" in data,
         "pkgs list did not show the capability bits (GUI_WINDOW|EV_INPUT = 0x8001)")
    need("[K64-PKEXEC] run nexos.app.hello" in data,
         "pkgs run never reached pkgexec_run")
    need(re.search(r"\[probe64\] exec entry=0x0*8000000000", data) is not None,
         "payload did not run at the ring-3 user window base")
    need("HELLO2_RING3_WIN nexos.app.hello" in data,
         "package payload did not run in ring 3 (identity line missing)")
    need("HELLO2_PAINTED" in data, "package payload never finished its work")
    need("[usys64] exit code 67" in data, "payload did not exit cleanly")
    need(re.search(r"\[probe64\] returned rc=0x0*43\b", data) is not None,
         "probe64 did not report exit code 0x43")
    # The executor must forward the payload's rc instead of the old
    # placeholder -1: that is the difference between "it ran" and "it ran
    # and said 67".
    # Serial-side mirror of the rc (the shell's own line goes to the VGA
    # term, which a monitor-driven run cannot read).
    need(re.search(r"\[K64-PKEXEC\] run nexos\.app\.hello rc=67", data) is not None,
         "pkgs run did not report the payload's real exit code")
    need(re.search(r"\[K64-WINSRV\] close nexos\.app\.hello -> 1 window", data) is not None,
         "pkgs close did not reclaim the window")
    need("*** USER-MODE FAULT" not in data, "a user fault escaped")
    need("\nHALT" not in data, "kernel hard-halted")

    print()
    if ok:
        print("=== PKGEXEC TEST PASS ===")
        return 0
    print("=== PKGEXEC TEST FAIL ===")
    return 1


if __name__ == "__main__":
    sys.exit(main())
