#!/usr/bin/env python3
"""64-bit ring-3 bad-pointer / user-fault survival end-to-end test.

Boots build/os_v2.img headless (-vga none: the kernel falls back to the
text shell; the no-framebuffer boot_halt in diag_mark was fixed for this),
logs in as root/admin on the 64-bit shell, then drives cmd_probe64:

  [1..4] badptr64_null / _low / _high / _kernel
         Each prints BAD64_ABOUT_<KIND> then dereferences a bad address
         (0x0 / 0x1000 / 0xC0000000 / 0x100000).  The deref MUST fault
         (#PF) in ring 3; kernel64.cpp::fault_common detects RPL==3,
         prints "*** USER-MODE FAULT (kernel survives)" and unwinds back
         into user64_exec, so the shell lives on.  A BAD64_AFTER_<KIND>
         marker would mean the deref SUCCEEDED = the address was mapped
         = an isolation bug (kernel memory leaked to user mode).
  [5]    ring64ok  (LAST, after the faults): a positive control that does
         valid syscalls and exits cleanly (RING3_OK_64, PID_OK_64, exit 7)
         proving ring-3 is fully functional after the four kills.

Serial-log assertions (all on COM1, via -serial file:):
    present : [K64-LOGIN] OK user=root          (shell reachable)
              [usys64] write: bad user pointer  (syscall args validated)
              BAD64_ABOUT_NULL/_LOW/_HIGH/_KERNEL
              *** USER-MODE FAULT (kernel survives)   (x4)
              [DIAG-FAULT]                       (fault_common saw them)
              [probe64] returned                 (x5)
              RING3_OK_64, PID_OK_64, exit code 7, rc=0x7
    absent  : BAD64_AFTER_*                     (any deref that did NOT fault)
              HALT                              (the old halt-the-world path)
    order   : RING3_OK_64 after the 4th fault   (kernel survived the kills)
"""
import os, sys, re, socket, time, subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
WORK = "build/badptr64.img"
LOG = "build/serial_badptr64.log"
PORT = 4455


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
    errf = open("build/qemu_badptr64.err", "wb")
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
        print("[*] logged in; running probe64 payloads")
        # Login is acknowledged before the text shell has finished printing;
        # keys typed into that window are dropped by the PS/2 path and the
        # FIRST payload silently loses a character (observed: "badptr64_null"
        # arriving as "adptr64_null", which reads as a payload failure).  Send
        # a bare newline and let the shell settle so the first real line is
        # typed into an idle prompt.
        time.sleep(2.0)
        mon.sendall(b"sendkey ret\n")
        time.sleep(1.5)

        payloads = ["badptr64_null", "badptr64_low",
                    "badptr64_high", "badptr64_kernel",
                    "badptr64_unmapped", "ring64ok"]
        for p in payloads:
            print(f"[*] probe64 {p}")
            type_line(mon, f"probe64 {p}")
            if not wait_for("[probe64] returned", 25):
                print(f"[*] (no [probe64] returned marker yet for {p})")
            time.sleep(1.0)

        # per-process address spaces: two spaces, a page in one of them,
        # the other must not see it.
        print("[*] ringspace")
        type_line(mon, "ringspace")
        if not wait_for("[ringspace] RESULT", 25):
            print("[*] (no ringspace result yet)")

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
            with open("build/qemu_badptr64.err", "rb") as f:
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

    # payloads actually ran
    for kind in ["NULL", "LOW", "HIGH", "KERNEL", "UNMAPPED"]:
        need(f"BAD64_ABOUT_{kind}" in data,
             f"badptr64_{kind.lower()}: deref was never reached")

    # ...and actually FAULTED (an AFTER marker = the deref succeeded =
    # the address was user-accessible = isolation bug)
    for kind in ["NULL", "LOW", "HIGH", "KERNEL"]:
        need(f"BAD64_AFTER_{kind}" not in data,
             f"badptr64_{kind.lower()}: deref did NOT fault (address was mapped!)")

    # in-window but UNMAPPED syscall pointer: must be refused with -EFAULT
    # by the page-table walk, NOT accepted and NOT faulted inside the kernel
    need("BAD64_UNMAPPED_ACCEPTED" not in data,
         "badptr64_unmapped: write() accepted an unmapped in-window buffer")
    need("BAD64_UNMAPPED_REFUSED" in data,
         "badptr64_unmapped: write() did not return -EFAULT")
    # P2: the whole user window is mapped now, so the refusal comes from
    # the RANGE gate ("bad user pointer refused") -- the page-table walk
    # stays as defence in depth.
    need("bad user pointer refused" in data,
         "sys64_dispatch never ran the user-pointer range gate")

    # kernel recovered every fault
    faults = data.count("*** USER-MODE FAULT (kernel survives)")
    need(faults >= 4, f"kernel logged only {faults} user-mode faults (need 4)")
    need("[DIAG-FAULT]" in data, "fault_common never logged the faults")
    need(data.count("[probe64] returned") >= 6,
         f"probe64 returned {data.count('[probe64] returned')} times (need 6)")

    # syscall argument validation (bad pointer into write())
    need("bad user pointer refused" in data,
         "bad syscall pointer was not refused by sys64_dispatch")

    # ring-3 fully functional AFTER the faults (positive control ran last)
    need("RING3_OK_64" in data, "ring64ok: ring-3 entry broken after the faults")
    need("PID_OK_64" in data, "ring64ok: getpid result wrong (dispatch return path)")
    need("exit code 7" in data, "ring64ok: clean SYS_EXIT(7) did not arrive")
    # u64_hex prints a zero-padded 16-digit value: rc=0x0000000000000007.
    need(re.search(r"\[probe64\] returned rc=0x0*7\b", data) is not None,
         "probe64 did not report the clean exit code")

    # the positive control must come AFTER the last fault (survival proof)
    last_fault = data.rfind("*** USER-MODE FAULT")
    ring_ok = data.find("RING3_OK_64")
    need(ring_ok > last_fault,
         "RING3_OK_64 did not appear after the last fault (kernel died?)")

    # the old whole-kernel halt path must never fire
    need("\nHALT" not in data, "kernel hard-halted")
    need("[DIAG-FAULT]" in data and faults >= 4,
         "fault accounting inconsistent")

    # ---- per-process address space (ringspace) ------------------------
    need("[ringspace] RESULT: PASS" in data,
         "ringspace: per-process address space selftest did not pass")
    for field, why in [
        ("mapA=1",            "space A could not map its page"),
        ("A_mapped=1",        "space A does not see its own mapping"),
        ("B_mapped=0",        "space B sees space A's page -- NOT isolated"),
        ("kernel_shared=1",   "PML4[0] is not shared with the kernel"),
        ("tables_distinct=1", "the two spaces share their user subtree"),
        ("writeback=1",       "the magic written through A did not read back"),
    ]:
        need(field in data, f"ringspace: {why}")

    print()
    if ok:
        print("=== BADPTR64 TEST PASS ===")
        return 0
    print("=== BADPTR64 TEST FAIL ===")
    return 1


if __name__ == "__main__":
    sys.exit(main())
