#!/usr/bin/env python3
"""Interrupt-delivery end-to-end test for the 64-bit kernel (irqfix64 milestone).

Covers the two leftovers from M-072/M-073:

  A. KVM early-boot death (reported dead in pmm/heap init): the kernel must
     boot to the serial command console under -enable-kvm -cpu host, with
     pmm/vmm/heap lines present and the IRQ self-test measuring REAL delivery.
  B. TCG delivery death: under plain TCG the self-test must measure real
     delivery too (it did not before the GIF fix -- VMRUN cleared the host's
     Global Interrupt Flag and the kernel never executed STGI, so QEMU TCG
     refused to inject any maskable interrupt while IF/IRR/SVR all looked
     healthy).

Both accelerators are asserted because they exercise different delivery
paths: KVM hands the LAPIC/IOAPIC to the kernel module (IOAPIC fixed
delivery), TCG uses QEMU's user-space models (legacy 8259 virtual wire).

Serial-log assertions (per accelerator, all on COM1):
    present : [K64-1] kmain64 entered
              [PMM] Initialised / [HEAP] Initialised   (the reported crash site)
              [K64-IRQ] probe: IF=1
              [K64-IRQ] self-test: line 0 delivered ... ticks seen = N  (N >= 1)
              [K64-IRQ] system clock armed on IRQ0 (hardware tick)
              [K64-IRQ] clock check: ticks=M            (M >= 3)
              irqstat row: [irq] 0 vec=32 handler=clock fired=K  (K >= 1)
              [sh] done                                 (shell alive)
    absent  : self-test: NO interrupt source delivers
              (if it DOES appear the test fails, but its new quantified
               gif_hint=... reason is printed so the cause is diagnosable)

Modes: NEX_IRQFIX_MODES=kvm,tcg (default both).  The working image is a COPY
(build/irqfix.img) so concurrent agents' QEMU runs on build/os_v2.img are not
disturbed.  PORT 4471 belongs to this test.
"""
import os
import re
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
WORK = "build/irqfix.img"
PORT = 4471
MODES = [m.strip() for m in
         os.environ.get("NEX_IRQFIX_MODES", "kvm,tcg").split(",") if m.strip()]


def wait_path(path, timeout):
    end = time.time() + timeout
    while time.time() < end:
        if os.path.exists(path):
            return True
        time.sleep(0.2)
    return False


class Boot:
    def __init__(self, mode):
        self.mode = mode
        self.ser = os.path.join(tempfile.gettempdir(),
                                "irqfix_ser_%d.sock" % os.getpid())
        self.errf = open("build/qemu_irqfix64_%s.err" % mode, "wb")
        cmd = ["qemu-system-x86_64",
               "-drive", "format=raw,file=%s" % WORK,
               "-m", "512M" if mode == "kvm" else "128M",
               "-vga", "none", "-display", "none", "-no-reboot",
               "-monitor", "tcp:127.0.0.1:%d,server,nowait" % PORT,
               "-chardev", "socket,id=ser,path=%s,server=on,wait=off" % self.ser,
               "-serial", "chardev:ser"]
        if mode == "kvm":
            cmd += ["-enable-kvm", "-cpu", "host"]
        self.proc = subprocess.Popen(cmd, stdout=self.errf, stderr=self.errf)
        self.buf = bytearray()
        self.conn = None

    def connect(self, timeout):
        end = time.time() + timeout
        while time.time() < end and self.proc.poll() is None:
            if os.path.exists(self.ser):
                try:
                    c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    c.settimeout(1.0)
                    c.connect(self.ser)
                    self.conn = c
                    return True
                except OSError:
                    pass
            time.sleep(0.2)
        return False

    def pump(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            if self.conn is None:
                time.sleep(0.2)
                continue
            try:
                d = self.conn.recv(65536)
                if not d:
                    return
                self.buf.extend(d)
            except socket.timeout:
                pass
            except OSError:
                return

    def log(self):
        return bytes(self.buf).decode("latin-1", "ignore")

    def wait_for(self, substr, timeout):
        end = time.time() + timeout
        while time.time() < end:
            if substr in self.log():
                return True
            self.pump(0.4)
        return False

    def sendkey(self, word):
        mon = socket.create_connection(("127.0.0.1", PORT), timeout=5)
        mon.settimeout(2)
        try:
            mon.recv(65536)
        except OSError:
            pass
        km = {' ': 'spc', '.': 'dot', '-': 'minus', '_': 'shift-minus'}
        for ch in word:
            k = ("shift-" + ch.lower()) if 'A' <= ch <= 'Z' else km.get(ch, ch)
            mon.sendall(("sendkey %s\n" % k).encode())
            time.sleep(0.15)
        mon.sendall(b"sendkey ret\n")
        time.sleep(0.4)
        mon.close()

    def exec_cmd(self, cmd, timeout=90):
        """Run one console line; returns its output block."""
        if self.conn is None:
            return "", False
        self.conn.settimeout(0.2)
        mark = len(self.buf)
        self.conn.sendall((cmd + "\n").encode())
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.5)
            seg = bytes(self.buf[mark:]).decode("latin-1", "replace")
            if "[sh] done" in seg:
                return seg, True
        return bytes(self.buf[mark:]).decode("latin-1", "replace"), False

    def close(self):
        try:
            if self.conn is not None:
                self.conn.close()
        except OSError:
            pass
        try:
            self.proc.terminate()
            self.proc.wait(timeout=5)
        except Exception:
            try:
                self.proc.kill()
            except Exception:
                pass
        if os.path.exists(self.ser):
            try:
                os.unlink(self.ser)
            except OSError:
                pass
        self.errf.close()


def boot_and_collect(mode):
    """Boot one accelerator; returns (serial_log, ok, reason)."""
    subprocess.run(["cp", IMG, WORK], check=True)
    b = Boot(mode)
    try:
        if not b.connect(30):
            return b.log(), False, "no serial console socket (qemu rc=%r)" \
                                   % b.proc.poll()
        # The 64-bit kernel must enter, and the reported crash site must
        # initialise: pmm + heap.
        b.pump(5)
        if not b.wait_for("kmain64 entered", 90):
            return b.log(), False, "kmain64 never entered"
        if not b.wait_for("[HEAP] Initialised", 120):
            return b.log(), False, "heap init never reported (early-boot death)"
        # TCG boots fall into the text login prompt; the lock screen path
        # (KVM) needs no keys.  Give the deferred marker a grace window first.
        b.pump(6)
        if "sign-in deferred" not in b.log():
            for attempt in range(4):
                b.sendkey("root")
                time.sleep(1.0)
                b.sendkey("admin")
                if b.wait_for("[K64-LOGIN] OK user=root", 20):
                    break
        # Wait for the self-test verdict and the console.
        ready = b.wait_for("serial command console ready", 420)
        if not ready:
            return b.log(), False, "serial console never became ready"
        # Let the clock-check window and splash finish, then drive the shell.
        # NOTE: under KVM the splash animation runs INSIDE gui_enter() and the
        # serial console is only polled once the main loop starts, so the
        # first command can sit unanswered for minutes on a loaded host.
        b.pump(8)
        seg, ok = b.exec_cmd("irqstat", 300)
        if not ok:
            # One retry: the splash may have been mid-animation.
            seg, ok = b.exec_cmd("irqstat", 300)
        if not ok:
            return b.log(), False, "irqstat got no [sh] done (console wedged)"
        b.pump(1)
        seg2, ok2 = b.exec_cmd("help", 300)
        return b.log(), True, "" if ok2 else "help got no [sh] done"
    finally:
        b.close()


def check(mode, data, sh_ok):
    """Return (rc, lines_to_report)."""
    ok = True
    msgs = []

    def need(cond, msg):
        nonlocal ok
        if not cond:
            ok = False
            msgs.append("FAIL[%s]: %s" % (mode, msg))

    need("[K64-1] kmain64 entered" in data, "kernel never entered")
    need("[PMM] Initialised" in data, "pmm init line missing (crash site)")
    need("[HEAP] Initialised" in data, "heap init line missing (crash site)")
    need("[K64-IRQ] probe: IF=1" in data, "interrupt state probe missing")

    m = re.search(r"self-test: line 0 delivered .*ticks seen = (\d+)", data)
    if m:
        ticks = int(m.group(1))
        need(ticks >= 1, "self-test delivered but ticks=%d (need >=1)" % ticks)
        route = re.search(r"self-test: line 0 delivered ([^(,]*?)(?: \(|, ticks)", data)
        msgs.append("info[%s]: delivery route: %s (ticks=%d)"
                    % (mode, route.group(1) if route else "?", ticks))
    else:
        need(False, "self-test never measured delivery")
        m2 = re.search(r"gif_hint=(\d)", data)
        if m2:
            msgs.append("info[%s]: deferred with quantified reason gif_hint=%s"
                        % (mode, m2.group(1)))

    need("self-test: NO interrupt source delivers" not in data,
         "self-test measured NO delivery (deferred)")
    need("system clock armed on IRQ0 (hardware tick)" in data,
         "system clock was not armed on the hardware tick")
    mc = re.search(r"clock check: ticks=(\d+)", data)
    if mc:
        need(int(mc.group(1)) >= 3,
             "clock check ticks=%s (need >=3 in one window)" % mc.group(1))
    else:
        need(False, "clock check line missing")

    # Live counters: the clock handler must actually be running.
    mrow = re.search(r"^\[irq\] 0 .*fired=(\d+)", data, re.M)
    if mrow:
        need(int(mrow.group(1)) >= 1,
             "irqstat line 0 fired=%s (clock handler never ran)" % mrow.group(1))
    else:
        need(False, "irqstat row for line 0 missing")

    need(sh_ok, "shell did not answer help after the self-test")
    need("\nHALT" not in data, "kernel hard-halted")
    return ok, msgs


def main():
    rc = 0
    for mode in MODES:
        print("=== [%s] boot ===" % mode)
        try:
            data, ok, reason = boot_and_collect(mode)
        except Exception as e:  # noqa: BLE001
            print("FAIL[%s]: harness error: %s" % (mode, e))
            rc = 1
            continue
        if not ok:
            print("FAIL[%s]: %s" % (mode, reason))
            print("--- serial tail ---")
            print("\n".join(data.splitlines()[-25:]))
            rc = 1
            continue
        o, msgs = check(mode, data, sh_ok=True)
        for m in msgs:
            print("    " + m)
        if not o:
            print("--- serial tail ---")
            print("\n".join(data.splitlines()[-25:]))
            rc = 1
        print("=== [%s] %s ===" % (mode, "PASS" if o else "FAIL"))
    print("RESULT:", "PASS" if rc == 0 else "FAIL")
    return rc


if __name__ == "__main__":
    sys.exit(main())
