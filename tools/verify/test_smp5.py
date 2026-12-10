#!/usr/bin/env python3
"""Stage 5 SMP acceptance: per-CPU runqueues + LAPIC IPI delivery.

Boots with KVM, -smp 2 and the opt-in loader value 0x5029=1 (AP bring-up is
off by default so the single-core image stays unchanged), then drives the
polled COM1 command console:

    smpstat        -> online CPUs, per-CPU tick progress, rq occupancy
    smpipi 1       -> BSP sends a fixed-delivery RESCHED IPI to CPU1's APIC
    smpstat        -> CPU1's ipi_resched counter must have advanced

The IPI gate is vector 0x50.  On the AP it runs on a private 4 KiB stack, is
dispatched by k64_ipi_dispatch_c(), sends the LAPIC EOI, and iretq's back to
the interrupted context.  A missing IDT on the AP, a wrong LAPIC destination
mode, or a gate that still funnels into fault_common() all show up here as an
unchanged counter or a hung guest -- not as a quiet "bookkeeping pass".

Exit 0 on success, 1 otherwise.
"""
import os
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
IMG = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.join(ROOT, "build/os_v2.img")
SOCK = "/tmp/smp5_%d.sock" % os.getpid()
TIMEOUT_BOOT = 180.0
TIMEOUT_CMD = 30.0


class Serial:
    def __init__(self, path):
        end = time.time() + 20.0
        last = None
        while time.time() < end:
            if os.path.exists(path):
                try:
                    self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    self.s.connect(path)
                    break
                except OSError as e:
                    last = e
                    time.sleep(0.2)
            time.sleep(0.1)
        else:
            raise RuntimeError("serial socket never appeared: %s" % last)
        self.s.settimeout(0.5)
        self.buf = bytearray()
        self.stop = False
        self.thread = threading.Thread(target=self._reader, daemon=True)
        self.thread.start()

    def _reader(self):
        while not self.stop:
            try:
                data = self.s.recv(65536)
            except socket.timeout:
                continue
            except OSError:
                break
            if not data:
                break
            self.buf.extend(data)

    def text(self, start=0):
        return bytes(self.buf[start:]).decode("latin-1", "ignore")

    def wait(self, pattern, timeout=TIMEOUT_CMD, start=0):
        rx = re.compile(pattern, re.M)
        end = time.time() + timeout
        while time.time() < end:
            if rx.search(self.text(start)):
                return True
            time.sleep(0.1)
        return False

    def command(self, cmd, timeout=TIMEOUT_CMD):
        start = len(self.buf)
        self.s.sendall((cmd + "\n").encode())
        if not self.wait(r"\[sh\] > " + re.escape(cmd) + r"\n", timeout, start):
            return None
        if not self.wait(r"\[sh\] done\n", timeout, start):
            return None
        return self.text(start)

    def close(self):
        self.stop = True
        try:
            self.s.close()
        except OSError:
            pass


def parse_gates(seg):
    m = re.search(r"ipi_gates=(\d+)", seg)
    return int(m.group(1)) if m else None


def parse_cpu(seg, idx):
    m = re.search(r"\[smp\] cpu%d .*?ticks=(\d+).*?rq=(-?\d+).*?cur=(-?\d+).*?"
                  r"push=(\d+).*?pop=(\d+).*?steal=(\d+).*?ipi_r=(\d+).*?ipi_t=(\d+)"
                  % idx, seg, re.M)
    return m.groups() if m else None


def parse_u64(seg, idx):
    """user64 per-CPU state latched by the IPI handler on that CPU."""
    m = re.search(r"\[smp\] cpu%d .*?u64cpu=(\d+).*?u64sp=(\d+).*?"
                  r"tr=0x([0-9A-Fa-f]+).*?rsp0=0x([0-9A-Fa-f]+).*?curid=(\S+)"
                  % idx, seg, re.M)
    return m.groups() if m else None


def parse_ap_exec(seg, idx):
    """Counters incremented on the CPU that really entered ring3 / SYS_EXIT."""
    m = re.search(r"\[smp\] cpu%d .*?u64run=(\d+).*?u64sys=(\d+)" % idx,
                  seg, re.M)
    return (int(m.group(1)), int(m.group(2))) if m else None


def parse_ps(seg, pid):
    """(ticks, slot) from `pkgs list`; one row per live scheduler process."""
    m = re.search(r"\b%s ticks=(\d+) slot=(\d+)" % re.escape(pid), seg)
    return (int(m.group(1)), int(m.group(2))) if m else None


def main():
    if os.path.exists(SOCK):
        os.unlink(SOCK)
    errlog = tempfile.NamedTemporaryFile(prefix="smp5_qemu_", suffix=".log",
                                         delete=False)
    proc = subprocess.Popen([
        "qemu-system-x86_64", "-m", "512M", "-display", "none", "-no-reboot",
        "-enable-kvm", "-cpu", "host", "-smp", "2",
        "-device", "loader,addr=0x5029,data=1,data-len=1",
        "-chardev", "socket,id=ser,path=%s,server=on,wait=off" % SOCK,
        "-serial", "chardev:ser",
        "-drive", "format=raw,file=%s" % IMG,
    ], stdout=errlog, stderr=errlog)
    ser = None
    rc = 1
    try:
        ser = Serial(SOCK)
        if not ser.wait(r"\[SMP\] online cpus=2\n", TIMEOUT_BOOT):
            print("FAIL: AP bring-up never reported online cpus=2")
            print("\n".join(ser.text().splitlines()[-40:]))
            return 1
        boot = ser.text()
        for pat, label in [
            (r"1234ZMD[\s\S]*IAB",
             "AP trampoline markers (real -> protected -> long -> C, IF set)"),
            (r"\[K64-IDT\] vectors 0x50/0x51 -> SMP IPI gates \(iretq\)", "IPI IDT gates"),
            (r"\[SMP\] online cpus=2", "two CPUs online"),
        ]:
            if not re.search(pat, boot):
                print("FAIL: boot log missing %s /%s/" % (label, pat))
                print("\n".join(boot.splitlines()[-60:]))
                return 1
            print("ok  boot: %s" % label)

        if not ser.wait(r"\[sh\] serial command console ready on COM1", 30.0):
            print("FAIL: serial command console never became ready")
            return 1

        first = ser.command("smpstat")
        if first is None:
            print("FAIL: no [sh] done for first smpstat")
            print("\n".join(ser.text().splitlines()[-40:]))
            return 1
        gates0 = parse_gates(first)
        c0 = parse_cpu(first, 0)
        c1 = parse_cpu(first, 1)
        if not c0 or not c1:
            print("FAIL: smpstat did not report both CPUs")
            print(first)
            return 1
        if int(c1[0]) <= 0:
            print("FAIL: AP tick counter is not advancing: %s" % (c1,))
            return 1
        print("ok  smpstat: ipi_gates=%s cpu0=%s cpu1=%s" % (gates0, c0, c1))

        # Software int 0x50 proves gate + stub + C dispatch + EOI without
        # involving the LAPIC at all.
        sw = ser.command("smpipi 255")
        sw_seg = ser.command("smpstat")
        gates_sw = parse_gates(sw_seg) if sw_seg else None
        if sw and gates_sw is not None and gates_sw > (gates0 or 0):
            print("ok  software IPI gate: %d -> %d" % (gates0 or 0, gates_sw))
        else:
            print("FAIL: software int 0x50 never reached the gate (%s -> %s)"
                  % (gates0, gates_sw))
            print(sw or "")
            print(sw_seg or "")
            print("\n".join(ser.text().splitlines()[-40:]))
            return 1

        # Self-IPI proves the gate/stack/EOI path on the CPU that runs the
        # console; only then does a missing AP counter isolate an AP issue.
        ser.command("smpipi 0")
        self_seg = ser.command("smpstat")
        if self_seg is None:
            print("FAIL: no [sh] done for smpstat after self-IPI")
            return 1
        gates_self = parse_gates(self_seg)
        if gates_self is not None and gates_self > (gates0 or 0):
            print("ok  self-IPI gate entered: %d -> %d" % (gates0 or 0, gates_self))
        else:
            print("NOTE: self-IPI gate did not enter (%s -> %s); checking AP next"
                  % (gates0, gates_self))

        ipi = ser.command("smpipi 1")
        if ipi is None or not re.search(r"sent=1\b", ipi):
            print("FAIL: smpipi 1 did not send an IPI")
            print(ipi or ser.text())
            return 1
        print("ok  smpipi: target cpu1, sent=1")

        second = ser.command("smpstat")
        if second is None:
            print("FAIL: no [sh] done for second smpstat")
            return 1
        gates1 = parse_gates(second)
        c1b = parse_cpu(second, 1)
        base_gates = gates_self if gates_self is not None else gates0
        if base_gates is not None and gates1 is not None and gates1 > base_gates:
            print("ok  IPI gate entered: k64_ipi_dbg_entry %d -> %d" % (base_gates, gates1))
        else:
            print("FAIL: IPI gate never entered (%s -> %s)" % (base_gates, gates1))
            print(second)
            return 1
        if not c1b:
            print("FAIL: second smpstat lost cpu1")
            print(second)
            return 1
        before, after = int(c1[6]), int(c1b[6])   # group 6 = ipi_r
        if after <= before:
            print("FAIL: cpu1 ipi_resched did not advance (%d -> %d); c1=%s c1b=%s"
                  % (before, after, c1, c1b))
            print(second)
            return 1
        print("ok  IPI delivered: cpu1 ipi_resched %d -> %d" % (before, after))

        # user64 per-CPU proof.  CPU0's latch came from `smpipi 0`, CPU1's
        # from `smpipi 1`; both were recorded on their own CPU.  Distinct TR
        # selectors and RSP0 values prove the TSS is not shared, and the
        # u64cpu fields prove user64 computes the CPU from local APIC id.
        u0, u1 = parse_u64(second, 0), parse_u64(second, 1)
        if not u0 or not u1:
            print("FAIL: smpstat missing user64 per-CPU state")
            print(second)
            return 1
        if u0[0] != "0" or u1[0] != "1":
            print("FAIL: user64 sees the wrong CPU (cpu0=%s cpu1=%s)" % (u0, u1))
            return 1
        if u0[2].upper() != "28" or u1[2].upper() != "48":
            print("FAIL: expected TR 0x28/0x48, got %s/%s" % (u0[2], u1[2]))
            print(second)
            return 1
        if u0[3].lower() == u1[3].lower():
            print("FAIL: both CPUs share one TSS.RSP0 (%s)" % u0[3])
            return 1
        print("ok  user64 per-CPU state: cpu0 u64cpu=%s tr=0x%s rsp0=0x%s; "
              "cpu1 u64cpu=%s tr=0x%s rsp0=0x%s"
              % (u0[0], u0[2], u0[3], u1[0], u1[2], u1[3]))

        # g_current is also per CPU.  The console setter is diagnostic-only;
        # it makes the isolation observable without running two payloads at
        # the same instant (the cooperative scheduler still ticks them in
        # one thread).
        snap = None
        for cpu, pid in ((1, "nexos.app.notepad"), (0, "nexos.app.calc")):
            seg = ser.command("pkgcur %d %s" % (cpu, pid))
            if seg is None or not re.search(r"rc=0\b", seg):
                print("FAIL: pkgcur %d %s refused" % (cpu, pid))
                print(seg or "")
                return 1
            snap = seg
        m = re.search(r"\[pkgcur\] snapshot cpu0=(\S+) cpu1=(\S+)", snap or "")
        if not m or m.group(1) != "nexos.app.calc" or m.group(2) != "nexos.app.notepad":
            print("FAIL: per-CPU g_current did not stay isolated: %s" % (snap or ""))
            return 1
        print("ok  per-CPU g_current: cpu0=%s cpu1=%s" % (m.group(1), m.group(2)))
        ser.command("pkgcur 0 -")
        ser.command("pkgcur 1 -")

        # Per-CPU placement: two resident packages must land on different
        # runqueues (least-loaded first).  CPU1's slot is popped by the RESCHED
        # IPI sent at launch; CPU0 has no self-IPI, so its slot stays queued.
        for pid in ("nexos.app.calc", "nexos.app.notepad"):
            seg = ser.command("pkgs run " + pid)
            if seg is None or not re.search(r"pid=\d+", seg):
                print("FAIL: could not launch %s" % pid)
                print(seg or "")
                return 1
            print("ok  launched %s" % pid)
        place = ser.command("smpstat")
        if place is None:
            print("FAIL: no smpstat after launching package processes")
            return 1
        p0, p1 = parse_cpu(place, 0), parse_cpu(place, 1)
        if not p0 or not p1:
            print("FAIL: smpstat lost a CPU after launch")
            print(place)
            return 1
        if int(p0[3]) < 1 or int(p1[3]) < 1:
            print("FAIL: processes were not spread over both runqueues")
            print("cpu0=%s cpu1=%s" % (p0, p1))
            print(place)
            return 1
        print("ok  runqueue placement: cpu0.push=%s cpu1.push=%s cpu1.pop=%s"
              % (p0[3], p1[3], p1[4]))

        # The decisive AP-executes-userspace proof.  These counters are
        # incremented INSIDE user64_exec (immediately before iretq) and
        # SYS64_EXIT, on whichever CPU executes them.  A BSP-only frame
        # loop cannot make cpu1's counters move.
        run1, sys1 = 0, 0
        exec_seg = ""
        for _ in range(20):
            exec_seg = ser.command("smpstat") or ""
            ex = parse_ap_exec(exec_seg, 1)
            if ex and ex[0] > 0 and ex[1] > 0:
                run1, sys1 = ex
                break
            time.sleep(0.2)
        if run1 <= 0 or sys1 <= 0:
            print("FAIL: AP never entered ring3 / never took a payload SYS_EXIT "
                  "(u64run=%d u64sys=%d)" % (run1, sys1))
            print(exec_seg or "")
            print("\n".join(ser.text().splitlines()[-60:]))
            return 1
        print("ok  AP executed ring3 payload: cpu1 u64run=%d u64sys=%d"
              % (run1, sys1))

        ps = ser.command("pkgs list")
        c0ps = parse_ps(ps or "", "nexos.app.calc")
        c1ps = parse_ps(ps or "", "nexos.app.notepad")
        if not c0ps or not c1ps or c0ps[0] <= 0 or c1ps[0] <= 0:
            print("FAIL: both resident payloads must have been ticked: %s / %s"
                  % (c0ps, c1ps))
            print(ps or "")
            return 1
        print("ok  both resident payloads ticked: calc=%d notepad=%d"
              % (c0ps[0], c1ps[0]))
        rc = 0
    finally:
        if ser:
            ser.close()
        try:
            proc.kill()
            proc.wait(timeout=5)
        except Exception:
            pass
        errlog.close()
        print("\n--- qemu stderr tail ---")
        try:
            with open(errlog.name, "rb") as f:
                print(f.read().decode("latin-1", "ignore")[-1200:])
        except OSError:
            pass
    return rc


if __name__ == "__main__":
    sys.exit(main())
