#!/usr/bin/env python3
"""P1a end-to-end test: package registry + scheduler-based execution.

Boots a THROWAWAY COPY of the image, then verifies the pkgexec layer:

    boot    : [K64-PKEXEC] registry: N package(s): ...
    pkgs    : `pkgs list` shows nexos.app.hello (entry=hello_win) and
              the scheduler process summary (resident count + ticks)
    run     : `pkgs run nexos.app.hello` launches the payload through the
              P2d scheduler. The one-shot hello payload finishes on its
              first tick and the scheduler reaps it with its real exit
              code (67 = 0x43) on the serial console.
    close   : `pkgs close nexos.app.hello` reclaims the window the payload
              left behind, without re-running it.

Scope note: the pixel-level assertions for the window live in
test_winsrv.py.  This suite is the registry + executor lifecycle one --
it must stay runnable even if the payload stops painting.

Own slots only: monitor port 4457, serial socket /tmp/pkgexec_serial.sock,
log /tmp/pkgexec_ser.log, work image /tmp/pkgexec_run.img.
Never writes build/os_v2.img.
"""
import os
import re
import shutil
import socket
import subprocess
import sys
import threading
import time

IMG = sys.argv[1] if len(sys.argv) > 1 else "/tmp/pkgexec.img"
WORK = "/tmp/pkgexec_run.img"
LOG = "/tmp/pkgexec_ser.log"
ERR = "/tmp/pkgexec_qemu.err"
SER = "/tmp/pkgexec_serial.sock"
PORT = 4457

_log_buf = ""


def wait_sock(port, timeout=40.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=0.5)
        except OSError:
            time.sleep(0.2)
    raise RuntimeError("monitor not ready")


def reader_loop(sock):
    """Append everything the guest writes to COM1 into the log file.

    ser has a 1.0s timeout: a quiet period on COM1 raises socket.timeout,
    which IS an OSError subclass. Breaking out there used to kill the
    reader on the first >1s quiet gap -- harmless for the original
    single-command run, fatal for a multi-package run whose later echoes
    and output would never reach the log."""
    global _log_buf
    with open(LOG, "wb") as f:
        while True:
            try:
                chunk = sock.recv(4096)
            except socket.timeout:
                continue                    # quiet period: keep reading
            except OSError:
                break
            if not chunk:
                break
            f.write(chunk)
            f.flush()
            _log_buf += chunk.decode("latin-1", "ignore")


def log_data():
    return _log_buf


def wait_for(substr, timeout=40.0):
    end = time.time() + timeout
    while time.time() < end:
        if substr in _log_buf:
            return True
        time.sleep(0.3)
    return False


def wait_for_re(pattern, timeout=40.0):
    end = time.time() + timeout
    while time.time() < end:
        if re.search(pattern, _log_buf):
            return True
        time.sleep(0.3)
    return False


def send_cmd(sock, line):
    sock.sendall((line + "\n").encode())
    time.sleep(0.4)


def main():
    if not os.path.exists(IMG):
        print(f"ERROR: image {IMG} not found (copy build/os_v2.img first)")
        return 2
    shutil.copyfile(IMG, WORK)
    for f in (LOG, SER):
        try:
            os.remove(f)
        except OSError:
            pass

    errf = open(ERR, "wb")
    # Socket-based serial so shell commands (pkgs list/run/close) echo
    # their output onto COM1 where we can assert on it.  128M + -display
    # none works for the headless registry+executor test.
    qemu = subprocess.Popen([
        "qemu-system-x86_64",
        "-m", "128M",
        "-display", "none",
        "-no-reboot",
        "-chardev", f"socket,id=ser,path={SER},server=on,wait=off",
        "-serial", "chardev:ser",
        "-monitor", f"tcp:127.0.0.1:{PORT},server,nowait",
        "-drive", f"format=raw,file={WORK}",
    ], stdout=errf, stderr=errf)

    ok = True

    def need(cond, msg):
        nonlocal ok
        if not cond:
            print("FAIL:", msg)
            ok = False

    ser = None
    try:
        mon = wait_sock(PORT)
        mon.settimeout(3.0)
        try:
            mon.recv(65536)
        except (TimeoutError, socket.timeout):
            pass

        # connect to the guest's serial console (UNIX socket at SER)
        end = time.time() + 30
        while ser is None and time.time() < end:
            try:
                ser = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                ser.connect(SER)
            except OSError:
                ser = None
                time.sleep(0.3)
        if ser is None:
            print("FAIL: serial console socket never came up")
            return 1
        ser.settimeout(1.0)
        threading.Thread(target=reader_loop, args=(ser,), daemon=True).start()

        need(wait_for("kmain64 entered", 60), "64-bit kernel never booted")
        need(wait_for("[sh] serial command console ready", 120),
             "kernel serial command console never announced itself")

        # registry must be parsed during boot (no typing needed)
        have_reg = wait_for_re(r"\[K64-PKEXEC\] registry: \d+ package\(s\)", 20)
        print(f"[*] registry line seen: {have_reg}")

        print("[*] logged in; exercising the pkgexec layer")
        time.sleep(1.0)

        print("[*] pkgs list")
        send_cmd(ser, "pkgs list")
        need(wait_for_re(r"processes: \d+ resident \(round-robin ticks=\d+\)", 15),
             "pkgs list did not report the scheduler process summary")
        time.sleep(1.0)

        print("[*] pkgs run nexos.app.hello")
        send_cmd(ser, "pkgs run nexos.app.hello")
        # P2d: `pkgs run` goes through the scheduler -- the one-shot hello
        # payload finishes on its first tick and the scheduler reaps it.
        need(wait_for_re(r"\[K64-SCHED\] launch nexos\.app\.hello pid=\d+ slot=\d+", 30),
             "pkgs run never launched hello through the scheduler (P2d)")
        need(wait_for_re(r"\[K64-SCHED\] reap pid=\d+ nexos\.app\.hello rc=\d+", 30),
             "scheduler did not reap hello")
        time.sleep(1.0)

        print("[*] pkgs close nexos.app.hello")
        send_cmd(ser, "pkgs close nexos.app.hello")
        need(wait_for("pkgs close:", 15), "pkgs close did not report reclaim")
        time.sleep(1.0)

        ser.close()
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

    need(re.search(r"\[K64-PKEXEC\] registry: \d+ package\(s\)", data) is not None,
         "pkgexec registry was not parsed at boot")
    need("nexos.app.hello" in data, "hello package missing from the registry")
    need("entry=hello_win" in data, "pkgs list did not show the entry blob")
    need("caps=0x00008001" in data,
         "pkgs list did not show the capability bits (GUI_WINDOW|EV_INPUT = 0x8001)")
    need("[K64-PKEXEC] run nexos.app.hello" in data,
         "pkgs run never reached pkgexec_run")
    need(re.search(r"\[K64-SCHED\] launch nexos\.app\.hello pid=\d+ slot=\d+", data) is not None,
         "pkgs run never launched hello through the scheduler (P2d)")
    # P2d: the scheduler path logs "[res64] blob ..." instead of the old
    # "[probe64] exec entry=..." line.  The payload identity marker proves
    # it ran in ring 3 at USER_BASE64.
    need("HELLO2_RING3_WIN nexos.app.hello" in data,
         "package payload did not run in ring 3 (identity line missing)")
    need("HELLO2_PAINTED" in data, "package payload never finished its work")
    need("[usys64] exit code 67" in data, "payload did not exit cleanly")
    # P2d: the scheduler reaps the one-shot payload and forwards its real
    # exit code (67 = 0x43).  pid is a reused slot index (free_idx+1), so
    # never match a hardcoded pid.
    need(re.search(r"\[K64-SCHED\] reap pid=\d+ nexos\.app\.hello rc=67\b", data) is not None,
         "scheduler did not reap hello with its real exit code 0x43")
    need(re.search(r"processes: \d+ resident \(round-robin ticks=\d+\)", data) is not None,
         "pkgs list did not report the scheduler process summary")
    need(re.search(r"\[K64-WINSRV\] close nexos\.app\.hello -> (0|1) window", data) is not None,
         "pkgs close did not report window reclaim")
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