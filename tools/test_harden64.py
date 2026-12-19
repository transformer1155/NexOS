#!/usr/bin/env python3
"""64-bit kernel hardening end-to-end test (agent: harden64).

Covers the W^X (write-xor-execute) split of the ring-3 user window and the
syscall-surface hardening of sys64_dispatch:

  [1] probe64 wx64
      wx64.S first pokes an UNKNOWN syscall (0x7F) and asserts it comes
      back -ENOSYS (-38), then prints WX_BEFORE, reads its own code page
      (must succeed: RX allows reads), and finally STORES into the first
      byte of its own code page.  That page is mapped P|U with RW=0 by
      user64.cpp (code = RX), so the store must #PF; fault_common() sees
      CS.RPL==3, prints "*** USER-MODE FAULT (kernel survives)" and
      unwinds into the shell with exit code 0xF000+14 = 0xF00E.  The
      WX_AFTER marker sits after the store and must NEVER appear.

      Serial-log assertions:
        present : WX_ENOSYS_OK, "unknown syscall 127", WX_BEFORE, WX_READ_OK,
                  "*** USER-MODE FAULT (kernel survives)",
                  "[usys64] user fault vec=14", rc=0xF00E
        absent  : WX_AFTER                      (the store must not succeed)
        order   : USER-MODE FAULT after WX_BEFORE

  [2] probe64 ring64ok  (AFTER the kill)
      The positive control must still run to a clean SYS_EXIT(7):
      RING3_OK_64, PID_OK_64, "exit code 7", rc=0x7 -- proving W^X did not
      break normal ring-3 execution AND that the shell survived the fault.

  [3] tools/_run_t64.sh regression (badptr64 suite + ringspace)
      The pre-existing suite must still print "=== BADPTR64 TEST PASS ==="
      in build/test_badptr64_out.log.  (Skippable: --skip-regression.)
"""
import os, sys, re, socket, time, subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)

IMG = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("--") \
      else "build/os_v2.img"
WORK = "build/harden.img"
LOG = "build/serial_harden64.log"
PORT = 4466
SKIP_REGRESSION = "--skip-regression" in sys.argv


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


def wait_image_stable(path, quiet_s=6.0, timeout=120.0):
    """Other agents rebuild build/os_v2.img concurrently; copying it mid-dd
    produces a torn image that never boots.  Wait until the mtime has been
    quiet for quiet_s seconds (and the size is stable across a 1s re-stat)."""
    end = time.time() + timeout
    while time.time() < end:
        try:
            st1 = os.stat(path)
        except OSError:
            time.sleep(0.5)
            continue
        age = time.time() - st1.st_mtime
        if age >= quiet_s:
            time.sleep(1.0)
            st2 = os.stat(path)
            if st2.st_mtime == st1.st_mtime and st2.st_size == st1.st_size:
                return True
        time.sleep(0.5)
    return False


def wait_port_free(port, timeout=180.0):
    """The shared badptr suite (port 4455) may be running in another agent's
    session right now; QEMU would fail to bind ('Address already in use')
    and the suite would never boot.  Wait for the port to be connectable-
    refused before starting our QEMU."""
    end = time.time() + timeout
    while time.time() < end:
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=0.5)
            s.close()
            time.sleep(2.0)
        except OSError:
            return True
    return False


def main():
    wait_image_stable(IMG)
    wait_port_free(PORT)
    subprocess.run(["cp", IMG, WORK], check=True)
    for f in (LOG,):
        if os.path.exists(f):
            os.remove(f)
    errf = open("build/qemu_harden64.err", "wb")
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
        print("[*] logged in; running the hardening payloads")
        # Same first-line droput guard as test_badptr64.py: keys typed while
        # the text shell is still settling are lost by the PS/2 path.
        time.sleep(2.0)
        mon.sendall(b"sendkey ret\n")
        time.sleep(1.5)

        print("[*] probe64 wx64")
        type_line(mon, "probe64 wx64")
        if not wait_for("[probe64] returned", 25):
            print("[*] (no [probe64] returned marker yet for wx64)")
        time.sleep(1.0)

        print("[*] probe64 ring64ok")
        type_line(mon, "probe64 ring64ok")
        if not wait_for("[probe64] returned", 25):
            print("[*] (no [probe64] returned marker yet for ring64ok)")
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
            with open("build/qemu_harden64.err", "rb") as f:
                print(f.read().decode("latin-1", "ignore")[:2000])
        except Exception:
            pass
        return 1

    data = log_data()
    lines = data.splitlines()
    print("\n--- serial log tail (last 15 lines) ---")
    print("\n".join(lines[-15:]))

    ok = True

    def need(cond, msg):
        nonlocal ok
        if not cond:
            print("FAIL:", msg)
            ok = False

    print()

    # shell reachable + NXE armed
    need("[K64-LOGIN] OK user=root" in data, "64-bit shell login never happened")
    need("[K64-NXE] IA32_EFER.NXE=1" in data,
         "kmain64 never armed IA32_EFER.NXE (NX would be unenforced)")

    # ---- [1] wx64: unknown syscall must be refused with -ENOSYS --------
    need("WX_ENOSYS_OK" in data,
         "wx64: unknown syscall 0x7F did not return -ENOSYS(-38)")
    need("WX_ENOSYS_BAD" not in data,
         "wx64: unknown syscall returned something other than -ENOSYS")
    need("unknown syscall 127" in data,
         "sys64_dispatch never logged the unknown syscall 0x7F")

    # ---- [1] wx64: W^X negative test -----------------------------------
    need("WX_BEFORE" in data, "wx64: WX_BEFORE never printed")
    need("WX_READ_OK" in data,
         "wx64: ring-3 could not READ its own code page (RX must allow reads)")
    need("WX_AFTER" not in data,
         "wx64: WX_AFTER printed -- the code-page WRITE SUCCEEDED (W^X broken!)")
    need("*** USER-MODE FAULT (kernel survives)" in data,
         "wx64: the code-page store did not raise a user-mode #PF")
    need("[usys64] user fault vec=14" in data,
         "wx64: fault was not vector 14 (#PF)")
    # u64_hex prints a zero-padded 16-digit value: rc=0x000000000000F00E.
    need(re.search(r"\[probe64\] returned rc=0x0*F00E\b", data) is not None,
         "wx64: probe64 did not report the #PF exit code 0xF00E")
    # the fault must come after the BEFORE marker (we tested the right store)
    if "WX_BEFORE" in data:
        need(data.find("WX_BEFORE") < data.find("*** USER-MODE FAULT"),
             "wx64: USER-MODE FAULT appeared before WX_BEFORE (wrong fault)")

    # ---- [2] ring64ok still works AFTER the W^X kill --------------------
    need("RING3_OK_64" in data,
         "ring64ok: ring-3 execution broken by the W^X split")
    need("PID_OK_64" in data, "ring64ok: getpid result wrong")
    need("exit code 7" in data, "ring64ok: clean SYS_EXIT(7) did not arrive")
    need(re.search(r"\[probe64\] returned rc=0x0*7\b", data) is not None,
         "ring64ok: probe64 did not report the clean exit code 7")
    # positive control must come AFTER the wx64 kill (survival proof)
    wx_fault = data.find("*** USER-MODE FAULT")
    ring_ok = data.find("RING3_OK_64")
    need(ring_ok > wx_fault,
         "RING3_OK_64 did not appear after the wx64 fault (shell died?)")

    # no hard halt anywhere
    need("\nHALT" not in data, "kernel hard-halted")

    print()

    regression_rc = None
    if not SKIP_REGRESSION:
        # ---- [3] pre-existing badptr64 + ringspace suite ----------------
        # The suite copies build/os_v2.img itself; wait out any concurrent
        # rebuild of that image so the copy cannot land mid-dd (a torn copy
        # never boots and would fail the suite spuriously).  It also uses
        # the SHARED monitor port 4455 -- wait for that to be free too.
        wait_image_stable("build/os_v2.img")
        wait_port_free(4455)
        print("[*] running tools/_run_t64.sh (badptr64 suite + ringspace)")
        regout = open("build/harden_regression_out.log", "wb")
        try:
            regression_rc = subprocess.run(
                ["bash", "tools/_run_t64.sh"],
                stdout=regout, stderr=regout,
                timeout=360).returncode
        except subprocess.TimeoutExpired:
            print("FAIL: _run_t64.sh timed out")
            regression_rc = -1
        finally:
            regout.close()
        reglog = "build/test_badptr64_out.log"
        if os.path.exists(reglog):
            rdata = open(reglog, "rb").read().decode("latin-1", "ignore")
            rlines = rdata.splitlines()
            print("\n--- badptr64 regression tail (last 15 lines) ---")
            print("\n".join(rlines[-15:]))
            need("=== BADPTR64 TEST PASS ===" in rdata,
                 "badptr64+ringspace regression did not PASS")
            need("test rc=0" in rdata, "regression runner exit code not 0")
        else:
            need(False, "regression log build/test_badptr64_out.log missing")

    print()
    if ok:
        print("=== HARDEN64 TEST PASS ===")
        return 0
    print("=== HARDEN64 TEST FAIL ===")
    return 1


if __name__ == "__main__":
    sys.exit(main())
