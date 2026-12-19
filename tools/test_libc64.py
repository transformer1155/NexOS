#!/usr/bin/env python3
"""End-to-end test: a REAL C program (usr64/ runtime) runs in NexOS ring 3.

Boots build/os_v2.img headless (-vga none), logs in as root/admin on the
64-bit text shell, then drives cmd_probe64 with the C blob built from
usr64/{crt0.S,libc.c,hello64.c}:

    probe64 hello64
        puts("HELLO_C64")
        printf("DEC=%d HEX=0x%x CH=%c STR=%s\n", 4242, 4242, 'Z', "ok")
        ... libc self-checks (LIBC_OK), 256-byte stack pattern check ...
        return 42

Serial-log assertions (all on COM1, via -serial file:):
    present : [K64-LOGIN] OK user=root       (shell reachable)
              [probe64] loaded hello64       (blob came out of SFS)
              HELLO_C64, DEC=4242, HEX=0x1092, CH=Z, STR=ok
              LIBC_OK, STACK_OK
              [probe64] returned rc=0x...2A  (return 42 through SYS_EXIT)
    absent  : STACK_BAD                      (stack write/read check failed)
              LIBC_BAD                       (libc self-check failed)
              unknown syscall                (ABI mismatch)
              user fault                     (the C program must not fault)
    order   : HELLO_C64 after "[probe64] exec entry="
"""
import os, sys, re, socket, time, subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
WORK = "build/libc.img"
LOG = "build/serial_libc64.log"
PORT = 4464


def wait_sock(port, timeout=40.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=0.5)
        except OSError:
            time.sleep(0.2)
    raise RuntimeError("monitor not ready")


def wait_port_free(port, timeout=30.0):
    # harden64 coordination: several agents drive QEMU concurrently; if a
    # leftover QEMU still listens on OUR port (crashed earlier run), binding
    # a second monitor would fight it.  Wait until the port refuses
    # connections (best effort, proceeds after the timeout anyway).
    end = time.time() + timeout
    while time.time() < end:
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=0.3)
            s.close()
            time.sleep(0.5)
        except OSError:
            return True
    print("[*] (port %d still busy after %.0fs; continuing anyway)" % (port, timeout))
    return False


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
    wait_port_free(PORT)
    subprocess.run(["cp", IMG, WORK], check=True)
    for f in (LOG,):
        if os.path.exists(f):
            os.remove(f)
    errf = open("build/qemu_libc64.err", "wb")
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
        print("[*] logged in; running the C payload")
        # Login is acknowledged before the text shell has finished printing;
        # keys typed into that window are dropped by the PS/2 path.  Send a
        # bare newline and let the shell settle before the first real line.
        time.sleep(2.0)
        mon.sendall(b"sendkey ret\n")
        time.sleep(1.5)

        print("[*] probe64 hello64")
        type_line(mon, "probe64 hello64")
        if not wait_for("[probe64] returned", 30):
            print("[*] (no [probe64] returned marker yet for hello64)")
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
            with open("build/qemu_libc64.err", "rb") as f:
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

    # the blob actually came out of SFS and was mapped
    need("[probe64] loaded hello64" in data, "hello64 never loaded from SFS")
    need("exec entry=" in data, "probe64 never reached the ring-3 exec")

    # ---- the C program's required output (task assertions) ------------
    need("HELLO_C64" in data, "puts() output HELLO_C64 missing")
    need("DEC=4242" in data, "printf %d printed wrong decimal")
    need("HEX=0x1092" in data, "printf %x printed wrong hex (expected 1092)")
    need("CH=Z" in data, "printf %c printed wrong char")
    need("STR=ok" in data, "printf %s printed wrong string")

    # libc + stack self-checks
    need("LIBC_OK" in data, "libc self-checks did not pass")
    need("STACK_BAD" not in data, "stack write/read check FAILED")
    need("STACK_OK" in data, "stack write/read check never reported")

    # extra evidence lines from the same payload
    need("PID=4242" in data, "no-arg syscall (getpid) did not return 4242")

    # the payload must have exited CLEANLY with its own return value 42
    # (u64_hex prints 16 uppercase hex digits: rc=0x000000000000002A)
    need(re.search(r"\[probe64\] returned rc=0x0*2a\b", data, re.I) is not None,
         "probe64 did not report the clean exit code 0x2A")

    # required markers must come from THIS exec, not from anywhere earlier
    entry_at = data.find("exec entry=")
    for marker in ["HELLO_C64", "DEC=4242", "HEX=0x1092", "CH=Z", "STR=ok"]:
        pos = data.find(marker)
        need(pos >= 0 and (entry_at < 0 or pos > entry_at),
             f"marker {marker} did not appear after the ring-3 entry")

    # the C program must not have faulted or called an unknown syscall
    need("[usys64] user fault" not in data, "the C payload faulted in ring 3")
    need("unknown syscall" not in data, "an unknown syscall number was used")
    need("\nHALT" not in data, "kernel hard-halted")

    print()
    if ok:
        print("=== LIBC64 TEST PASS ===")
        return 0
    print("=== LIBC64 TEST FAIL ===")
    return 1


if __name__ == "__main__":
    sys.exit(main())
