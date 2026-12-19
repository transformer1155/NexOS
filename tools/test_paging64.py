#!/usr/bin/env python3
"""Demand paging 64-bit end-to-end test.

Boots build/os_v2.img headless (-vga none), logs in as root/admin,
then runs:
  probe64p demand64 5
    - maps only the first 5 pages of the 2 MiB user window
    - demand64 blob prints DEMAND_BEFORE
    - accesses page 5 (VA 0x8000005000) -> #PF -> demand fill zero page
    - reads 0, prints DEMAND_AFTER, exits 0

Serial-log assertions (all on COM1, via -serial file:):
    present : [K64-LOGIN] OK user=root              (shell reachable)
              [probe64p] loaded demand64 bytes=...
              [probe64p] window pages mapped=5 (demand-fill beyond this)
              DEMAND_BEFORE
              DEMAND_AFTER
              [probe64p] returned rc=0x0           (clean exit, no fault)
    absent  : *** USER-MODE FAULT (kernel survives) (demand paging handled it)
              HALT                                 (kernel must not hard-halt)

Regression: badptr64 suite must still PASS (run tools/_run_t64.sh separately).
"""
import os, sys, re, socket, time, subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
WORK = "build/paging.img"
LOG = "build/serial_paging64.log"
PORT = 4462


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
        time.sleep(0.12)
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
    subprocess.run(["cp", IMG, WORK], check=True)
    for f in (LOG,):
        if os.path.exists(f):
            os.remove(f)
    errf = open("build/qemu_paging64.err", "wb")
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

        # ---- wait for the 64-bit kernel, then log in (root/admin) ----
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
        print("[*] logged in; running demand paging test")
        time.sleep(2.0)
        mon.sendall(b"sendkey ret\n")
        time.sleep(1.5)

        # ---- demand paging test: probe64p demand64 5 ----
        print("[*] probe64p demand64 5")
        type_line(mon, "probe64p demand64 5")
        if not wait_for("[probe64p] returned", 30):
            print("[*] (no [probe64p] returned marker yet)")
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
            with open("build/qemu_paging64.err", "rb") as f:
                print(f.read().decode("latin-1", "ignore")[:2000])
        except Exception:
            pass
        return 1

    data = log_data()
    lines = data.splitlines()
    print("\n--- serial log tail ---")
    print("\n".join(lines[-40:]))

    ok = True

    def need(cond, msg):
        nonlocal ok
        if not cond:
            print("FAIL:", msg)
            ok = False

    print()

    # shell reachable
    need("[K64-LOGIN] OK user=root" in data, "64-bit shell login never happened")

    # probe64p ran and mapped only 5 pages
    need("[probe64p] loaded demand64" in data, "demand64 blob never loaded")
    need("[probe64p] window pages mapped=5" in data, "probe64p did not map exactly 5 pages")

    # DEMAND_BEFORE and DEMAND_AFTER both present (demand fill worked)
    need("DEMAND_BEFORE" in data, "DEMAND_BEFORE marker missing")
    need("DEMAND_AFTER" in data, "DEMAND_AFTER marker missing (demand fill failed)")

    # NO user-mode fault (demand paging handled the #PF silently)
    need("*** USER-MODE FAULT (kernel survives)" not in data,
         "USER-MODE FAULT appeared: demand paging did NOT handle the #PF")

    # clean exit rc=0
    need("rc=0x0" in data, "probe64p did not return clean rc=0")

    # kernel must not hard-halt
    need("\nHALT" not in data, "kernel hard-halted")

    print()
    if ok:
        print("=== PAGING64 TEST PASS ===")
        return 0
    print("=== PAGING64 TEST FAIL ===")
    return 1


if __name__ == "__main__":
    sys.exit(main())