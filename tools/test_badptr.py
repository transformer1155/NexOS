#!/usr/bin/env python3
"""Bad-pointer / user-fault survival end-to-end test.

Boots an image, logs in as root, then probes FOUR fault payloads in a row,
one per bad address class, each via `probe badptr*`:

  [1] badptr       : NULL            (0x00000000)    + bad syscall pointer
  [2] badptr_low   : 0x00001000      low unmapped
  [3] badptr_high  : 0xC0000000      high unmapped
  [4] badptr_kernel: 0x00100000      kernel image area (must NOT be
                                     user-mapped: would be a security hole)

Each payload prints BADPTR_ABOUT_<KIND> right before its dereference, then
dereferences.  The deref MUST fault (#PF) in ring 3; the kernel's
isr_common_c -> sys_user_fault_exit path kills the process and returns
control to cmd_probe, which prints "probe: returned".  The kernel and the
still-running shell must survive ALL FOUR faults.

After the faults we run `probe userdemo` once more: ring-3 must be fully
enterable again and exit cleanly (RING3_OK + "returned from ring-3").

Serial-log assertions:
    present:  BADPTR_START, BADPTR_EFAULT      (payload ran, syscall ptr refused)
              BADPTR_ABOUT_NULL / _LOW / _HIGH / _KERNEL
              *** USER-MODE FAULT               (kernel saw + recovered a fault)
              probe: returned                   (cmd_probe got control back)
              RING3_OK, returned from ring-3    (kernel survived, ring-3 works)
    absent:   BADPTR_AFTER_*                    (a deref that did NOT fault!)
              HALT / *** EXCEPTION              (the old gray-halt path)
"""
import os, sys, socket, time, subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
WORK = "build/badptr.img"
LOG = "build/serial_badptr.log"
PORT = 4454


def wait_sock(port, timeout=30.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=0.5)
        except OSError:
            time.sleep(0.2)
    raise RuntimeError("monitor not ready")


def type_line(mon, s):
    keymap = {' ': 'spc', '.': 'dot', '/': 'slash', '\\': 'backslash',
              '-': 'minus', '_': 'shift-minus'}
    for ch in s:
        key = f"shift-{ch.lower()}" if 'A' <= ch <= 'Z' else keymap.get(ch, ch)
        mon.sendall(f"sendkey {key}\n".encode())
        time.sleep(0.08)
    mon.sendall(b"sendkey ret\n")
    time.sleep(0.4)


def main():
    subprocess.run(["cp", IMG, WORK], check=True)
    if os.path.exists(LOG):
        os.remove(LOG)
    errf = open("build/qemu_badptr.err", "wb")
    qemu = subprocess.Popen([
        "qemu-system-x86_64",
        "-drive", f"format=raw,file={WORK}",
        "-m", "128M",
        "-vga", "none",          # text shell (see foundation0)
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
        time.sleep(8.0)
        type_line(mon, "root")
        type_line(mon, "admin")
        time.sleep(1.0)

        payloads = ["badptr", "badptr_low", "badptr_high", "badptr_kernel"]
        for p in payloads:
            print(f"[*] probe {p}")
            type_line(mon, f"probe {p}")
            time.sleep(3.0)

        print("[*] probe userdemo (ring-3 must still work after the faults)")
        type_line(mon, "probe userdemo")
        time.sleep(4.0)

        mon.sendall(b"quit\n")
        time.sleep(1.0)
    finally:
        try:
            qemu.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            qemu.terminate()
            qemu.wait(timeout=3.0)

    errf.close()
    if not os.path.exists(LOG):
        print("ERROR: serial log was never created. QEMU stderr:")
        with open("build/qemu_badptr.err", "rb") as f:
            print(f.read().decode("latin-1", "ignore")[:2000])
        return 1

    with open(LOG, "rb") as f:
        data = f.read().decode("latin-1", "ignore")
    lines = data.splitlines()
    print("\n--- serial log tail ---")
    print("\n".join(lines[-50:]))

    ok = True

    def need(cond, msg):
        nonlocal ok
        if not cond:
            print("FAIL:", msg)
            ok = False

    print()

    # payload preamble
    need("BADPTR_START" in data, "badptr payload never started")
    need("BADPTR_EFAULT" in data, "bad syscall pointer was NOT refused")

    # every fault class must have REACHED its deref...
    for kind in ["NULL", "LOW", "HIGH", "KERNEL"]:
        need(f"BADPTR_ABOUT_{kind}" in data,
             f"badptr_{kind.lower()}: deref was never reached")

    # ...and must have actually FAULTED (killed the process, no AFTER marker
    # printed - which would mean the deref silently succeeded = the address
    # was mapped, a page-table / isolation bug)
    for kind in ["NULL", "LOW", "HIGH", "KERNEL"]:
        need(f"BADPTR_AFTER_{kind}" not in data,
             f"badptr_{kind.lower()}: deref did NOT fault (address was mapped!)")

    # kernel recovered each fault
    need(data.count("*** USER-MODE FAULT") >= 4,
         "kernel did not log a user-mode fault for every payload "
         f"(saw {data.count('*** USER-MODE FAULT')})")
    need(data.count("probe: returned") >= 4,
         "cmd_probe did not return after every fault "
         f"(saw {data.count('probe: returned')})")

    # kernel + ring-3 fully functional afterwards
    need("RING3_OK" in data, "ring-3 cannot be entered after the faults")
    need("returned from ring-3" in data, "follow-up ring-3 run did not exit cleanly")

    # the old whole-kernel halt path must never fire
    need("HALT" not in data, "kernel hard-halted (GRAY beacon path)")
    need("EXCEPTION" not in data, "kernel printed the gray-halt EXCEPTION banner")

    print()
    if ok:
        print("=== BADPTR TEST PASS ===")
        return 0
    print("=== BADPTR TEST FAIL ===")
    return 1


if __name__ == "__main__":
    sys.exit(main())