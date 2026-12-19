#!/usr/bin/env python3
"""64-bit ring-3 fork/wait/exec end-to-end test.

Boots build/os_v2.img headless (-vga none), logs in as root/admin on the
64-bit shell, then drives probe64 with the fork64 payload.

Serial-log assertions (all on COM1, via -serial file:):
    present : [K64-LOGIN] OK user=root          (shell reachable)
              PARENT_BEFORE
              CHILD_OK
              WAIT_OK_9
              [probe64] returned rc=0x0         (clean exit 0)
    absent  : HALT                              (kernel hard-halt)
    order   : CHILD_OK before WAIT_OK_9
"""
import os, sys, re, socket, time, subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
WORK = "build/procsys.img"
LOG = "build/serial_procsys64.log"
PORT = 4463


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
    errf = open("build/qemu_procsys64.err", "wb")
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
        print("[*] logged in; running probe64 fork64")
        # Login is acknowledged before the text shell has finished printing;
        # keys typed into that window are dropped by the PS/2 path and the
        # FIRST payload silently loses a character.  Send a bare newline and
        # let the shell settle so the first real line is typed into an idle prompt.
        time.sleep(2.0)
        mon.sendall(b"sendkey ret\n")
        time.sleep(1.5)

        type_line(mon, "probe64 fork64")
        if not wait_for("[probe64] returned", 30):
            print("[*] (no [probe64] returned marker yet for fork64)")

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
            with open("build/qemu_procsys64.err", "rb") as f:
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

    # fork64 markers
    need("PARENT_BEFORE" in data, "fork64: PARENT_BEFORE not printed")
    need("CHILD_OK" in data, "fork64: CHILD_OK not printed")
    need("WAIT_OK_9" in data, "fork64: WAIT_OK_9 not printed")

    # child before parent wait
    child_pos = data.find("CHILD_OK")
    wait_pos = data.find("WAIT_OK_9")
    need(child_pos != -1 and wait_pos != -1 and child_pos < wait_pos,
         "CHILD_OK must appear before WAIT_OK_9")

    # clean exit rc=0 (u64_hex prints 16 hex digits: 0x0000000000000000)
    need(re.search(r"\[probe64\] returned rc=0x0+\b", data) is not None,
         "probe64 did not report clean exit code 0")

    # kernel must not halt
    need("\nHALT" not in data, "kernel hard-halted")

    print()
    if ok:
        print("=== PROCSYS64 TEST PASS ===")
        return 0
    print("=== PROCSYS64 TEST FAIL ===")
    return 1


if __name__ == "__main__":
    sys.exit(main())