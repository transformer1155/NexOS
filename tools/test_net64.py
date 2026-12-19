#!/usr/bin/env python3
"""net64: end-to-end smoke test for the net/ modular TCP/IP stack (bypass
observer, NEX_NET_MOD) on the 64-bit kernel with an RTL8139 NIC.

What it proves (serial log assertions, all on COM1 via -serial file:):
  1. NIC  : "[NET] Using RTL8139 PCI driver"     (-device rtl8139 detected)
  2. MOD  : "[NETM] modular TCP/IP stack initialized (observer mode)"
            (new stack up; feature byte 0x5030 = NEX_NET_MOD=1)
  3. DHCP : the NEW stack's own DHCP client runs DISCOVER/REQUEST through
            its own IP/UDP/NIC-send path and decodes the OFFER/ACK that
            QEMU SLIRP answers:
              "[NETM] dhcp offer ip=10.0.2.15 ..."
              "[NETM] dhcp bound ip=10.0.2.15 gw=10.0.2.2"
  4. ICMP : the OLD path still pings the SLIRP gateway (boot flag 0x5027
            auto-runs net_ping("10.0.2.2", 3)):
              "[VIO-TEST] ping gateway PASS" + "[ICMP] echo reply"
  5. PARITY: the same frames are observed+decoded by the NEW stack
            ("[NETM] observer: frames=N ip=.. arp=.. icmp=M .." with
            icmp>=1, frames>0) -- "same receive, same decode, same count"
            acceptance line for bypass mode.  A pcap filter-dump is parsed
            independently to confirm a DHCP DISCOVER (UDP 68->67) really
            left the NIC and ICMP echo request/reply were on the wire.
  6. OFF   : with 0x5030 unset the observer prints no [NETM] lines at all
            (default-off regression), run as a second, short boot.

Usage:
    python3 tools/test_net64.py [path/to/os_v2.img]
Exit 0 = PASS.
"""
import os, sys, socket, time, subprocess, struct

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)

IMG  = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
PORT = 4473                      # net64 slot (M-073)
LOG  = "build/net64_ser.log"
PCAP = "build/net64_net.pcap"
WORK = "build/net64_work.img"
ERRF = "build/qemu_net64.err"


def wait_sock(port, timeout=40.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            return socket.create_connection(("127.0.0.1", port), 0.5)
        except OSError:
            time.sleep(0.25)
    raise RuntimeError("monitor port %d not ready" % port)


def log_data():
    try:
        with open(LOG, "rb") as f:
            return f.read().decode("latin-1", "ignore")
    except Exception:
        return ""


def wait_for(needle, timeout):
    end = time.time() + timeout
    while time.time() < end:
        if needle in log_data():
            return True
        time.sleep(0.3)
    return False


def start_qemu(flags_extra, extra_env=None):
    for f in (LOG, PCAP):
        if os.path.exists(f):
            os.remove(f)
    subprocess.run(["cp", IMG, WORK], check=True)
    errf = open(ERRF, "wb")
    cmd = [
        "qemu-system-x86_64",
        "-drive", "format=raw,file=%s" % WORK,
        "-m", "128M",
        "-vga", "none",
        "-display", "none",
        "-no-reboot",
        "-monitor", "tcp:127.0.0.1:%d,server,nowait" % PORT,
        "-chardev", "file,id=ser,path=%s" % LOG,
        "-serial", "chardev:ser",
        "-netdev", "user,id=n0",
        "-device", "rtl8139,netdev=n0",
        "-object", "filter-dump,id=dump0,netdev=n0,file=%s" % PCAP,
    ] + flags_extra
    proc = subprocess.Popen(cmd, stdout=errf, stderr=errf)
    return proc, errf


def stop_qemu(proc, errf):
    try:
        s = wait_sock(PORT, 20)
        s.sendall(b"quit\n")
        time.sleep(0.8)
        s.close()
    except Exception:
        pass
    try:
        proc.wait(timeout=6)
    except subprocess.TimeoutExpired:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
    errf.close()


def parse_pcap(path):
    """Return (dhcp_discover, dhcp_offer, icmp_echo_req, icmp_echo_rep)."""
    d = o = r = q = 0
    try:
        with open(path, "rb") as f:
            blob = f.read()
        off = 24
        end = len(blob)
        while off + 16 <= end:
            il = struct.unpack_from("<I", blob, off + 12)[0]
            pkt = blob[off + 16: off + 16 + il]
            off += 16 + il
            if len(pkt) < 34 or pkt[12:14] != b"\x08\x00":
                continue
            proto = pkt[14 + 9]
            ihl = (pkt[14] & 0x0F) * 4
            if proto == 17 and len(pkt) >= 14 + ihl + 8:
                sp = struct.unpack_from(">H", pkt, 14 + ihl)[0]
                dp = struct.unpack_from(">H", pkt, 14 + ihl + 2)[0]
                if sp == 68 and dp == 67:
                    d += 1
                elif sp == 67 and dp == 68:
                    o += 1
            elif proto == 1 and len(pkt) >= 14 + ihl + 8:
                t = pkt[14 + ihl]
                if t == 8:
                    q += 1
                elif t == 0:
                    r += 1
    except Exception:
        pass
    return d, o, q, r


def run_on_phase(flags_extra, timeout=150):
    proc, errf = start_qemu(flags_extra)
    try:
        end = time.time() + timeout
        while time.time() < end:
            data = log_data()
            if "[NETM] dhcp bound" in data and "[VIO-TEST] ping gateway" in data:
                # let the periodic observer report land too
                time.sleep(4)
                break
            if "TRIPLE FAULT" in data or "kernel64 PANIC" in data:
                break
            time.sleep(0.5)
        time.sleep(1.0)
    finally:
        stop_qemu(proc, errf)
    return log_data()


def main():
    if not os.path.exists(IMG):
        print("ERROR: image not found: %s" % IMG)
        return 1
    print("[BOOT] phase A: rtl8139 + NEX_NET_MOD(0x5030=1) + VIO ping(0x5027=1)")
    data = run_on_phase([
        "-device", "loader,addr=0x5030,data=1,data-len=1",
        "-device", "loader,addr=0x5027,data=1,data-len=1",
    ])

    ok = True

    def need(cond, msg):
        nonlocal ok
        print("  %-52s : %s" % (msg, "PASS" if cond else "FAIL"))
        if not cond:
            ok = False

    print("\n--- assertions (phase A) ---")
    need("[NET] Using RTL8139 PCI driver" in data, "rtl8139 driver claimed NIC")
    need("[NETM] modular TCP/IP stack initialized" in data, "modular stack init (NEX_NET_MOD)")
    need("[NETM] dhcp discover sent" in data, "new stack DHCP DISCOVER sent")
    need("[NETM] dhcp offer" in data, "SLIRP OFFER decoded by new stack")
    need("[NETM] dhcp bound ip=10.0.2.15" in data, "DHCP lease bound (ip=10.0.2.15)")
    need("[VIO-TEST] ping gateway begin" in data, "old-path ping started (0x5027)")
    need("[ICMP] echo reply" in data, "old path got ICMP echo reply")
    need("[VIO-TEST] ping gateway PASS" in data, "old path ping PASS")

    # parity: observer saw the same frames the old path decoded
    frames = ip = icmp = arp = udp = 0
    import re
    for line in data.splitlines():
        m = re.search(r"frames=(\d+) ip=(\d+) arp=(\d+) icmp=(\d+) udp=(\d+)", line)
        if m:
            frames, ip, arp, icmp, udp = (int(g) for g in m.groups())
    need(frames > 0, "observer counted frames (frames=%d)" % frames)
    need(icmp >= 1, "observer decoded ICMP like old path (icmp=%d)" % icmp)
    need(ip >= icmp, "observer decoded IP packets (ip=%d)" % ip)

    # pcap: DISCOVER really left the NIC via the new stack; OFFER came back;
    # ICMP on the wire
    d, o, q, r = parse_pcap(PCAP)
    need(d >= 1, "pcap: DHCP DISCOVER on wire (count=%d)" % d)
    need(o >= 1, "pcap: DHCP OFFER from SLIRP (count=%d)" % o)
    need(q >= 1, "pcap: ICMP echo request on wire (count=%d)" % q)
    need(r >= 1, "pcap: ICMP echo reply on wire (count=%d)" % r)

    need("TRIPLE FAULT" not in data, "no triple fault")
    need("kernel PANIC" not in data, "no kernel panic")

    print("\n--- [NETM]/network serial lines (phase A) ---")
    for line in data.splitlines():
        if any(k in line for k in ("[NETM]", "[NET]", "[ICMP]", "[PING]", "[VIO-TEST]",
                                   "[RTL]", "[DNS]")):
            print("   ", line.strip())

    print("\n[BOOT] phase B: NEX_NET_MOD OFF (default) -- observer must be silent")
    data_b = run_on_phase([
        "-device", "loader,addr=0x5027,data=1,data-len=1",
    ], timeout=110)
    b_lines = [l for l in data_b.splitlines() if "[NETM]" in l]
    need(len(b_lines) == 0, "no [NETM] lines when NEX_NET_MOD off (found %d)" % len(b_lines))
    need("[NET] Using RTL8139 PCI driver" in data_b or "Using virtio-net" in data_b,
         "old path NIC init still fine with flag off")

    print()
    if ok:
        print("=== NET64 TEST PASS ===")
        return 0
    print("=== NET64 TEST FAIL ===")
    return 1


if __name__ == "__main__":
    try:
        rc = main()
    except Exception as ex:
        import traceback
        traceback.print_exc()
        rc = 1
    sys.exit(rc)
