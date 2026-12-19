#!/usr/bin/env python3
"""64-bit PIT preemptive scheduling end-to-end test.

Boots build/preempt.img headless (-vga none), logs in as root/admin,
spawns two resident spin64a/spin64b processes, enables preemption,
verifies both markers interleave for at least 3 rounds, disables
preemption, confirms shell still responsive.

Serial-log assertions (all on COM1, via -serial file:):
    present : [K64-LOGIN] OK user=root
              spawn64 spin64a -> pid=1
              spawn64 spin64b -> pid=2
              preempt on -> preempt: ON
              SPIN_A_TICK, SPIN_B_TICK alternating >= 3 times
              preempt off -> preempt: OFF
              help -> shell responsive
    absent  : HALT
              kernel hard-halt
    order   : SPIN_A_TICK/SPIN_B_TICK both present after preempt on
              help works after preempt off
"""
import os, sys, re, socket, time, subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/preempt.img"
WORK = "build/preempt_work.img"
LOG = "build/serial_preempt64.log"
PORT = 4461


def wait_sock(port, timeout=60.0):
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


def count_occurrences(data, substr):
    return data.count(substr)


def find_interleaving(data):
    """Check if SPIN_A_TICK and SPIN_B_TICK alternate at least 3 rounds."""
    # A "round" means both A and B appear in alternating fashion
    # We look for sequence: A B A B A B (or B A B A B A) = 6 markers = 3 rounds
    lines = data.splitlines()
    markers = []
    for line in lines:
        if "SPIN_A_TICK" in line:
            markers.append('A')
        elif "SPIN_B_TICK" in line:
            markers.append('B')
    # Count alternating transitions
    if len(markers) < 6:
        return 0, markers
    rounds = 0
    for i in range(len(markers) - 1):
        if markers[i] != markers[i + 1]:
            rounds += 0.5  # each transition is half a round
    return int(rounds), markers


def main():
    subprocess.run(["cp", IMG, WORK], check=True)
    for f in (LOG,):
        if os.path.exists(f):
            os.remove(f)
    errf = open("build/qemu_preempt64.err", "wb")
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
        print("[*] logged in; running preempt test")
        # Login is acknowledged before the text shell has finished printing;
        # keys typed into that window are dropped by the PS/2 path and the
        # FIRST payload silently loses a character. Send a bare newline and
        # let the shell settle so the first real line is typed into an idle
        # prompt.
        time.sleep(2.0)
        mon.sendall(b"sendkey ret\n")
        time.sleep(1.5)

        # ---- spawn64 spin64a ----
        print("[*] spawn64 spin64a")
        type_line(mon, "spawn64 spin64a")
        if not wait_for("[spawn64] spin64a -> pid=1 (resident)", 25):
            if not wait_for("resident", 25):
                print("[*] (no spawn64 marker yet for spin64a)")
        time.sleep(1.0)

        # ---- spawn64 spin64b ----
        print("[*] spawn64 spin64b")
        type_line(mon, "spawn64 spin64b")
        if not wait_for("[spawn64] spin64b -> pid=2 (resident)", 25):
            if not wait_for("resident", 25):
                print("[*] (no spawn64 marker yet for spin64b)")
        time.sleep(1.0)

        # ---- preempt on ----
        print("[*] preempt on")
        type_line(mon, "preempt on")
        if not wait_for("[preempt] ON", 15):
            print("[*] (no preempt ON marker yet)")
        time.sleep(1.0)

        # ---- Wait for interleaved markers (at least 3 rounds) ----
        print("[*] waiting for interleaved markers (>=3 rounds)...")
        rounds = 0
        for wait_sec in range(30):
            data = log_data()
            rounds, markers = find_interleaving(data)
            if rounds >= 3:
                print(f"[*] Found {rounds} alternating rounds: {markers}")
                break
            time.sleep(1.0)
            if wait_sec % 5 == 0:
                print(f"[*] waiting... current rounds={rounds}, markers={markers[-10:] if markers else 'none'}")
        else:
            print(f"[*] timeout waiting for interleaving; final rounds={rounds}, markers={markers[-20:] if markers else 'none'}")

        # ---- preempt off ----
        print("[*] preempt off")
        type_line(mon, "preempt off")
        if not wait_for("[preempt] OFF", 15):
            print("[*] (no preempt OFF marker yet)")
        time.sleep(1.0)

        # ---- Verify shell still responsive ----
        print("[*] help (verify shell responsive)")
        type_line(mon, "help")
        if not wait_for("[sh] done", 15):
            print("[*] (no [sh] done marker yet)")

        # Give the shell a moment to print the help output
        time.sleep(1.0)

        # ---- exit ----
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
            with open("build/qemu_preempt64.err", "rb") as f:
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

    # spawn64 commands executed (output goes to COM1 as [spawn64] ...)
    need("[spawn64] spin64a -> pid=" in data, "spawn64 spin64a command not seen")
    need("[spawn64] spin64b -> pid=" in data, "spawn64 spin64b command not seen")

    # preempt on/off (output goes to COM1 as [preempt] ON/OFF)
    need("[preempt] ON" in data, "preempt on did not print ON status")
    need("[preempt] OFF" in data, "preempt off did not print OFF status")

    # Both markers present after preempt on
    need("SPIN_A_TICK" in data, "SPIN_A_TICK never appeared")
    need("SPIN_B_TICK" in data, "SPIN_B_TICK never appeared")

    # At least 3 alternating rounds
    rounds, markers = find_interleaving(data)
    need(rounds >= 3, f"markers interleaved only {rounds} rounds (need >=3); markers: {markers}")

    # Shell responsive after preempt off (wait_for already verified [sh] done)
    need("[sh] done" in data, "shell did not respond to help")

    # No HALT
    need("\nHALT" not in data, "kernel hard-halted")

    print()
    if ok:
        print("=== PREEMPT64 TEST PASS ===")
        return 0
    print("=== PREEMPT64 TEST FAIL ===")
    return 1


if __name__ == "__main__":
    sys.exit(main())