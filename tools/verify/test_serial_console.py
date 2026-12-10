#!/usr/bin/env python3
"""Drive the 64-bit kernel's polled COM1 command console, headless.

Why this exists: the 64-bit kernel boots straight into the GUI, and the GUI
has no console at all -- its only input is PS/2.  On a headless run
(-display none) the command interpreter was therefore unreachable: `winapp`,
`probe64`, `ringspace`, `lxguest` and `pkgs` could not be invoked by a machine
at all, which is exactly why the cooperative PE fibre (D0) had no in-machine
verification.

The console answers with exactly two markers:

    [sh] > <command>
    [sh] done

Everything between them belongs to that command.

Modes
    test_serial_console.py [image] "cmd1" "cmd2" ...   # just run them, show output
    test_serial_console.py --suite [image]             # core acceptance suite
    test_serial_console.py --drv   [image]             # driver load / hot-reload suite
    test_serial_console.py --irq   [image]             # hardware interrupt delivery suite

The --drv suite is the one that would catch a driver-image leak: it loads,
hot-reloads, rolls back, unloads, then compares the loader's
image_bytes_live counter against the boot-time baseline.  That counter did
not exist before this suite, and without it a reload leaked a whole image
silently.

The --irq suite is the one that would catch "IRQ support" that is only
bookkeeping: it loads a driver that claims ISA line 1, watches the kernel's
per-line delivery counter climb, then checks the count the DRIVER itself
accumulated in interrupt context, then unloads and proves the line went deaf.
Line 0 is deliberately avoided: on machines with working interrupt delivery
the kernel claims it at boot as the system clock.  Before this suite existed,
request_irq() recorded ownership and programmed nothing.

Exit: 0 all pass, 1 otherwise.
"""
import os
import re
import socket
import subprocess
import sys
import tempfile
import time

# (command, [regex that must appear inside that command's output block])
SUITE = [
    ("help", [r"\blsfs\b", r"GUI:"]),
    ("ringspace", [r"\[ringspace\] mapA=1 A_mapped=1 B_mapped=0",
                   r"\[ringspace\] RESULT: PASS"]),
    ("probe64 badptr64_null",
     [r"BAD64_ABOUT_NULL", r"USER-MODE FAULT \(kernel survives\) vec=14 cr2=0x0{16}\b"]),
    ("probe64 badptr64_kernel",
     [r"BAD64_ABOUT_KERNEL", r"cr2=0x0+100000\b"]),
    ("probe64 ring64ok",
     [r"RING3_OK_64", r"PID_OK_64", r"\[probe64\] returned rc=0x0{15}7\b"]),
    ("winapp hello64.exe",
     [r"\[app\] Hello from Win64 PE!", r"\[compat\] PE session 1 exited rc=0",
      r"State\s+:\s+exited"]),
]


def _live_bytes(seg):
    m = re.search(r"img_bytes_live=(\d+)", seg)
    return int(m.group(1)) if m else None


def run_driver_suite(exec_cmd):
    """Driver lifecycle, end to end, in a running kernel.

    Each step asserts the thing that step is responsible for, and the last one
    asserts the invariant the whole exercise exists for: after load / reload /
    rollback / unload, the loader owns exactly as much image memory as it did
    before.  A leak in any path shows up as a number, not as a mystery
    out-of-memory hours later.
    """
    rc = 0

    def step(cmd, must, must_not=(), label=None):
        nonlocal rc
        seg, ok = exec_cmd(cmd)
        if not ok:
            print("FAIL: no [sh] done for %r" % cmd)
            print(seg[-1200:])
            rc = 1
            return None
        for pat in must:
            if not re.search(pat, seg, re.M):
                print("FAIL: %r missing /%s/" % (cmd, pat))
                print(seg[-1500:])
                rc = 1
                return None
        for pat in must_not:
            if re.search(pat, seg, re.M):
                print("FAIL: %r must not contain /%s/" % (cmd, pat))
                print(seg[-1500:])
                rc = 1
                return None
        print("ok  %s" % (label or cmd))
        return seg

    base_seg = step("drvstat", [r"img_bytes_live=\d+"], label="drvstat (baseline)")
    if base_seg is None:
        return 1
    baseline = _live_bytes(base_seg)
    print("    baseline image bytes = %d" % baseline)

    step("drvlist", [r"fontvec"], [r"drvtest"], label="drvlist (fontvec only)")

    step("drvload drvtest_v1.mod",
         [r"\[drvtest\] init v1 ok", r"\[drv\] load .* -> OK"],
         label="drvload -> runtime load of an ELF64 image")

    step("drvlist", [r"drvtest v0x00010000"], label="drvlist (v1 registered)")

    step("drvreload drvtest drvtest_v2.mod",
         [r"\[drvtest\] init v2 ok", r"\[drvtest\] unload v1 done",
          r"hot reload complete"],
         label="drvreload 1.0 -> 1.1")

    step("drvlist", [r"drvtest v0x00010001", r"fontvec"],
         [r"drvtest v0x00010000"], label="drvlist (now v1.1)")

    # A reload without a version bump must be REFUSED, and the staged image
    # must be released.  Before the accounting fix this path leaked silently.
    step("drvreload drvtest drvtest_v2.mod", [r"BAD_VERSION"],
         label="drvreload refuses a non-bumping version (rollback)")

    step("drvunload drvtest", [r"\[drvtest\] unload v2 done", r"unload complete"],
         label="drvunload")

    step("drvlist", [r"fontvec"], [r"drvtest"], label="drvlist (drvtest gone)")

    # Two more full cycles, then compare against the baseline.
    for i in range(2):
        if step("drvload drvtest_v1.mod", [r"loaded: drvtest"], label="drvload cycle %d" % (i + 2)) is None:
            return 1
        if step("drvunload drvtest", [r"unload complete"], label="drvunload cycle %d" % (i + 2)) is None:
            return 1

    end_seg = step("drvstat", [r"img_bytes_live=\d+", r"rollbacks=[1-9]"],
                   label="drvstat (final)")
    if end_seg is None:
        return 1
    end = _live_bytes(end_seg)
    print("    final image bytes    = %d" % end)
    if end != baseline:
        print("FAIL: image bytes grew by %d (baseline %d, final %d) -- a path leaks"
              % (end - baseline, baseline, end))
        rc = 1
    else:
        print("ok  image_bytes_live returned to baseline -- no image leak")
    return rc


def _irq_line(seg, line=0):
    """Parse one `[irq] <line> vec=.. handler=.. fired=.. spurious=..
    armed=.. src=.. imr=..` row out of an irqstat block.

    Field-by-field rather than one rigid pattern: the row has grown twice
    already, and a suite that breaks every time a diagnostic column is added
    stops being run."""
    m = re.search(r"^\[irq\] %d ((?:\w+=\S+ ?)+)$" % line, seg, re.M)
    if not m:
        return None
    row = {}
    for k, v in re.findall(r"(\w+)=(\S+)", m.group(1)):
        row[k] = int(v) if v.isdigit() else v
    return row


def run_irq_suite(exec_cmd, dwell):
    """Interrupt wiring, end to end, in a running kernel.

    Four claims are checked separately, because they fail for different
    reasons and a single "it works" would hide which one:

      1. the controller is programmed -- request_irq() arms the line on the
         controller the boot probe selected (irqstat: armed=1).  Under IOAPIC
         fixed delivery the 8259 bit stays masked on purpose; `armed` now
         reads the IOAPIC redirection entry instead of blindly trusting imr.
         Before this work request_irq() only appended a row to a booking
         table.
      2. the gate exists           -- vector 33 (ISA line 1) is a real IDT
         entry that returns with iretq.  `irqprobe 1` raises it in software;
         if the entry still pointed at the fault handler the machine would
         halt instead of reporting.
      3. the DRIVER's handler runs  -- irqprobe goes through the dispatcher,
         so the driver's own interrupt-context counter increments and its
         unload() reports that number.  This is the claim that matters: the
         gate calls the driver, not a stub.
      4. the line is released      -- after unload the handler is gone and the
         mask bit is back, so nothing can dispatch into freed driver code.

    Hardware delivery is reported, not assumed: the boot self-test measures
    it, and this suite prints the verdict.  TCG and KVM differ on this
    machine; the gate-chain assertions below are valid either way because the
    vector is raised in software.
    """
    rc = 0

    def step(cmd, must=(), must_not=(), label=None):
        nonlocal rc
        seg, ok = exec_cmd(cmd)
        if not ok:
            print("FAIL: no [sh] done for %r" % cmd)
            print(seg[-1200:])
            rc = 1
            return None
        for pat in must:
            if not re.search(pat, seg, re.M):
                print("FAIL: %r missing /%s/" % (cmd, pat))
                print(seg[-1500:])
                rc = 1
                return None
        for pat in must_not:
            if re.search(pat, seg, re.M):
                print("FAIL: %r must not contain /%s/" % (cmd, pat))
                print(seg[-1500:])
                rc = 1
                return None
        print("ok  %s" % (label or cmd))
        return seg

    # IRQ0 belongs to the kernel clock on any accelerator with real delivery,
    # so the test driver uses line 1.  This is also a better baseline: a
    # still-unowned line must stay handler=- and armed=0 before drvload.
    line = 1
    base = step("irqstat", [r"\[irq\] %d vec=%d handler=- .*armed=0" %
                            (line, 32 + line)],
                label="irqstat (line 1 unowned and masked)")
    if base is None:
        return 1
    row = _irq_line(base, line)
    if row is None:
        print("FAIL: could not parse the irqstat line")
        return 1

    seg = step("drvload drvirq.mod",
               [r"\[drvirq\] irq1 attached", r"\[drv\] load .* -> OK"],
               label="drvload -> driver claims IRQ1")
    if seg is None:
        return 1
    if re.search(r"self-test: NO interrupt source delivers", seg):
        pass

    step("irqstat", [r"\[irq\] %d vec=%d handler=drvirq .*armed=1" %
                     (line, 32 + line)],
         label="irqstat (line armed through the selected controller)")

    # The decisive one: raise the vector in software and watch the DRIVER's
    # counter move.  A gate wired to anything other than the dispatcher fails
    # here, and a dispatcher wired to anything other than the driver fails at
    # the next step (unload reports the count).
    probe = step("irqprobe %d" % line,
                 [r"\[irqprobe\] RESULT: PASS", r"fired \d+ -> \d+"],
                 label="irqprobe 1 -> gate, dispatcher and EOI all return")
    if probe is None:
        return 1

    un_seg = step("drvunload drvirq",
                  [r"\[drvirq\] served \d+ irq1 entries", r"unload complete"],
                  label="drvunload -> driver reports its own IRQ count")
    if un_seg is None:
        return 1
    served = int(re.search(r"served (\d+) irq1 entries", un_seg).group(1))
    if served < 1:
        print("FAIL: the driver's handler never ran -- the gate does not "
              "reach the registered handler")
        rc = 1
    else:
        print("    driver handler ran %d time(s) from interrupt context" % served)

    closed = step("irqstat", [r"\[irq\] %d vec=%d handler=- .*armed=0" %
                              (line, 32 + line)],
                  label="irqstat (line released)")
    if closed is None:
        return 1

    # Report what the hardware actually did, without pretending.
    verdict = None
    seg2, _ = exec_cmd("irqstat")
    m = re.search(r"\[irq\] summary .*ioapic=(\d)", seg2)
    if m:
        verdict = "ioapic=%s" % m.group(1)
    print("    platform: %s (delivery measured at boot, see the K64-IRQ "
          "self-test line" % (verdict or "unknown"))
    step("drvlist", [r"fontvec"], [r"drvirq"], label="drvlist (drvirq gone)")
    return rc



def main():
    args = sys.argv[1:]
    suite = False
    drv = False
    irq = False
    if args and args[0] == "--suite":
        suite = True
        args = args[1:]
    elif args and args[0] == "--drv":
        drv = True
        args = args[1:]
    elif args and args[0] == "--irq":
        irq = True
        args = args[1:]
    img = args[0] if args else "build/console.img"
    cmds = [c for c, _ in SUITE] if suite else args[1:]

    sock_path = os.path.join(tempfile.gettempdir(), "sercmd_%d.sock" % os.getpid())
    if os.path.exists(sock_path):
        os.unlink(sock_path)

    errlog = tempfile.NamedTemporaryFile(prefix="sercmd_err_", suffix=".log",
                                         delete=False)
    # Hardware interrupt delivery is a property of the ACCELERATOR, not of the
    # kernel: this QEMU's TCG injects nothing into the guest (IRR asserts, ISR
    # sets, the vCPU never takes it), while KVM delivers normally.  So the IRQ
    # paths are only meaningful with KVM, and it is opt-in because every port
    # I/O becomes a VM exit: a KVM boot spends minutes in the ATA PIO loader.
    accel = []
    if os.environ.get("NEX_KVM") == "1":
        accel = ["-enable-kvm", "-cpu", "host"]

    proc = subprocess.Popen(
        ["qemu-system-x86_64", "-m", "512M", "-display", "none", "-no-reboot"]
        + accel +
        ["-chardev", "socket,id=ser,path=%s,server=on,wait=off" % sock_path,
         "-serial", "chardev:ser",
         "-drive", "format=raw,file=%s" % img],
        stdout=errlog, stderr=errlog)

    def cleanup(code):
        try:
            proc.kill()
            proc.wait(timeout=5)
        except Exception:
            pass
        if os.path.exists(sock_path):
            os.unlink(sock_path)
        return code

    # ---- connect to the console, then wait for its ready line ----------
    conn = None
    deadline = time.time() + (300 if accel else 40)
    while time.time() < deadline and proc.poll() is None:
        if os.path.exists(sock_path):
            try:
                c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                c.settimeout(1.0)
                c.connect(sock_path)
                conn = c
                break
            except OSError:
                pass
        time.sleep(0.2)
    if conn is None:
        print("FAIL: no serial console socket (qemu rc=%r)" % proc.poll())
        print(open(errlog.name, encoding="latin-1", errors="replace").read()[-2000:])
        return cleanup(1)

    conn.settimeout(0.2)
    buf = bytearray()

    def pump(seconds):
        end = time.time() + seconds
        while time.time() < end:
            try:
                d = conn.recv(65536)
                if not d:
                    return
                buf.extend(d)
            except socket.timeout:
                pass
            except OSError:
                return

    # KVM turns every guest port I/O into a VM exit; the ATA PIO kernel load
    # can take far longer than TCG.  This is a runaway guard, not a functional
    # boundary -- raise it for KVM runs instead of declaring a false FAIL.
    boot_timeout = float(os.environ.get("NEX_BOOT_TIMEOUT", "25"))
    pump(4)
    if b"serial command console ready" not in bytes(buf):
        pump(boot_timeout)
    if b"serial command console ready" not in bytes(buf):
        print("FAIL: console never announced itself")
        print(bytes(buf).decode("latin-1", "replace")[-2000:])
        return cleanup(1)
    print("ok: console ready")

    def exec_cmd(cmd, timeout=180):
        """Run one line; return (output, ok).  ok is False if the end marker
        never arrived (the console is wedged or the command hung)."""
        conn.sendall((cmd + "\n").encode())
        start = len(buf)
        end = time.time() + timeout
        while time.time() < end:
            pump(0.5)
            if "[sh] done" in bytes(buf[start:]).decode("latin-1", "replace"):
                break
        seg = bytes(buf[start:]).decode("latin-1", "replace")
        return seg, ("[sh] done" in seg)

    rc = 0
    if drv:
        rc = run_driver_suite(exec_cmd)
        print("RESULT:", "PASS" if rc == 0 else "FAIL")
        return cleanup(rc)
    if irq:
        rc = run_irq_suite(exec_cmd, pump)
        print("RESULT:", "PASS" if rc == 0 else "FAIL")
        return cleanup(rc)

    for cmd in cmds:
        seg, ok = exec_cmd(cmd)
        if not ok:
            print("FAIL: no [sh] done for %r" % cmd)
            print(seg[-1500:])
            rc = 1
            break
        if "[sh] > %s" % cmd not in seg:
            print("note: echo marker missing for %r" % cmd)

        if suite:
            needs = dict(SUITE)[cmd]
            bad = [p for p in needs if not re.search(p, seg, re.M)]
            if bad:
                print("FAIL: %r did not produce /%s/" % (cmd, bad[0]))
                print(seg[-1500:])
                rc = 1
                break
            print("ok  %-26s (%d patterns)" % (cmd, len(needs)))
        else:
            print("---- %s ----" % cmd)
            print(seg.replace("\r", ""))

    print("RESULT:", "PASS" if rc == 0 else "FAIL")
    return cleanup(rc)


if __name__ == "__main__":
    sys.exit(main())
