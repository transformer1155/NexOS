#!/usr/bin/env python3
"""M-061 acceptance: several instances of one package, side by side.

Boots the image headless, drives the serial command console, and asserts:

  1. `pkgs launch <id> new` starts a SECOND and THIRD process for the same
     bundle id (distinct pids) -- the old code answered EEXIST.
  2. `pkgs` reports 3 live windows and 3 resident processes.
  3. Closing ONE window reaps only ITS instance: the other two file
     managers keep their windows and their processes (this is the bug the
     old `w_close_owned(owner)` had -- it closed every window of the id).
  4. A different package can also run twice (calc), so the behaviour is
     general and not special-cased for the file manager.
  5. Screenshot saved for eyeballing the Chinese UI.

Usage: python3 tools/pkg/test_multi_instance.py [image] [out.png]
"""
import os
import re
import socket
import subprocess
import sys
import time

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
OUT = sys.argv[2] if len(sys.argv) > 2 else "build/multi_instance.png"
PORT = int(os.environ.get("NEX_MON_PORT", "4491"))
SER = "/tmp/multi_serial.sock"
ERR = "/tmp/multi_qemu.err"

npass = 0
nfail = 0


def need(cond, what):
    global npass, nfail
    if cond:
        npass += 1
        print("PASS: %s" % what)
    else:
        nfail += 1
        print("FAIL: %s" % what)


def wait_tcp(port, timeout=25.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=1.0)
        except OSError:
            time.sleep(0.2)
    return None


def main():
    for f in (SER, OUT):
        try:
            os.remove(f)
        except OSError:
            pass

    errf = open(ERR, "wb")
    qemu = subprocess.Popen([
        "qemu-system-x86_64",
        "-m", "512M",
        "-display", "none",
        "-no-reboot",
        "-chardev", "socket,id=ser,path=%s,server=on,wait=off" % SER,
        "-serial", "chardev:ser",
        "-monitor", "tcp:127.0.0.1:%d,server,nowait" % PORT,
        "-drive", "format=raw,file=%s" % IMG,
    ], stdout=errf, stderr=errf)

    mon = wait_tcp(PORT)
    if not mon:
        qemu.kill()
        print("FAIL: monitor not ready")
        return 1
    mon.settimeout(3.0)
    try:
        mon.recv(65536)
    except (TimeoutError, socket.timeout):
        pass

    ser = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    ser.settimeout(0.5)
    for _ in range(60):
        try:
            ser.connect(SER)
            break
        except OSError:
            time.sleep(0.2)

    buf = bytearray()

    def pump(sec):
        end = time.time() + sec
        while time.time() < end:
            try:
                d = ser.recv(65536)
                if not d:
                    return
                buf.extend(d)
            except socket.timeout:
                pass
            except OSError:
                return

    def text():
        return bytes(buf).decode("latin-1", "replace")

    def wait_for(needle, timeout=90.0):
        end = time.time() + timeout
        while time.time() < end:
            if needle in text():
                return True
            pump(0.4)
        return False

    def exec_cmd(cmd, timeout=120.0):
        start = len(buf)
        ser.sendall((cmd + "\n").encode())
        end = time.time() + timeout
        while time.time() < end:
            pump(0.4)
            if "[sh] done" in bytes(buf[start:]).decode("latin-1", "replace"):
                return bytes(buf[start:]).decode("latin-1", "replace")
        return bytes(buf[start:]).decode("latin-1", "replace")

    try:
        need(wait_for("serial command console ready", 120),
             "serial command console came up")
        need(wait_for("DESKTOP_SHELL_UP", 120), "ring-3 desktop is running")

        # ---- 1. three instances of the file manager --------------------
        pids = []
        for label, cmd in (("first", "pkgs launch nexos.app.files"),
                           ("second", "pkgs launch nexos.app.files new"),
                           ("third", "pkgs launch nexos.app.files new")):
            seg = exec_cmd(cmd)
            m = re.search(r"-> pid (\d+)", seg)
            need(m is not None, "%s file manager instance started" % label)
            if m:
                pids.append(int(m.group(1)))
        need(len(pids) == 3 and len(set(pids)) == 3,
             "three DISTINCT processes for one package (pids %s)" % pids)
        need("(new instance)" in text(), "the launch reported a new instance")

        pump(2.0)
        seg = exec_cmd("pkgs")
        for line in text().splitlines():
            if "SCHED" in line or "reap" in line or "WINSRV" in line:
                print("   | %s" % line[:160])
        mw = re.search(r"windows: (\d+) live", seg)
        mp = re.search(r"processes: (\d+) resident", seg)
        need(mw and int(mw.group(1)) >= 3,
             "three windows are live (windows=%s)"
             % (mw.group(1) if mw else "?"))
        need(mp and int(mp.group(1)) >= 3,
             "three file managers are resident (processes=%s)"
             % (mp.group(1) if mp else "?"))
        need(len(re.findall(r"nexos\.app\.files", seg)) >= 3,
             "`pkgs` lists the same id three times")

        # ---- 1b. focus belongs to the FRONT-MOST instance --------------
        #  Windows cascade in creation order, so winenum index 0 is the
        #  FIRST launch and the last row is the front window.  All three
        #  share one owner id, and before the EV_POLL instance fix the
        #  oldest instance drained the FOCUSED instance's queue: a
        #  keystroke aimed at the front window arrived in instance 1.
        seg = exec_cmd("pkgs winenum")
        rows = re.findall(
            r"\[winenum\] (\d+) handle=(\d+) inst=(\d+)( FOCUSED| -)\s+"
            r"owner=(\S+)", seg)
        need(len(rows) == 3, "winenum lists three windows (%d)" % len(rows))
        need(rows and rows[-1][3] == " FOCUSED",
             "focus sits on the TOPMOST window (handle %s)"
             % (rows[-1][1] if rows else "?"))
        need(all(r[4] == "nexos.app.files" for r in rows),
             "all three windows declare the same package id")
        insts = [int(r[2]) for r in rows]
        need(len(set(insts)) == 3,
             "the three windows belong to three distinct instances (%s)"
             % insts)

        top = rows[-1][1] if rows else "0"
        mark = len(buf)
        exec_cmd("pkgs key n")
        pump(0.8)
        hits = re.findall(r"\[FILES\] key ch=110 win=(\d+)",
                          bytes(buf[mark:]).decode("latin-1", "replace"))
        need(hits and set(hits) == {top},
             "the keystroke reached ONLY the focused instance"
             " (hits %s, top %s)" % (hits, top))

        # ---- 2. closing one window must not touch the others -----------
        handles = [int(h) for h in re.findall(r"handle (\d+)", text())]
        need(len(handles) >= 3, "three window handles were created")
        if handles:
            exec_cmd("pkgs closewin %d" % handles[0])
            pump(3.0)
            seg = exec_cmd("pkgs")
            mw = re.search(r"windows: (\d+) live", seg)
            mp = re.search(r"processes: (\d+) resident", seg)
            need(mw and int(mw.group(1)) >= 2,
                 "closing one window left the other instances' windows"
                 " (windows=%s)" % (mw.group(1) if mw else "?"))
            need(mp and int(mp.group(1)) >= 2,
                 "closing one window left the other instances running"
                 " (processes=%s)" % (mp.group(1) if mp else "?"))

        # ---- 3. a second package also runs twice ----------------------
        a = exec_cmd("pkgs launch nexos.app.calc new")
        b = exec_cmd("pkgs launch nexos.app.calc new")
        pa = re.search(r"-> pid (\d+)", a)
        pb = re.search(r"-> pid (\d+)", b)
        need(pa and pb and pa.group(1) != pb.group(1),
             "calculator also runs two instances (pids %s / %s)"
             % (pa.group(1) if pa else "?", pb.group(1) if pb else "?"))

        # ---- 4. screenshot -------------------------------------------
        pump(1.5)
        mon.sendall(b"screendump %s\r\n" % b"/tmp/multi.ppm")
        end = time.time() + 20
        ok = False
        while time.time() < end:
            pump(0.5)
            if os.path.exists("/tmp/multi.ppm") and os.path.getsize("/tmp/multi.ppm") > 1000:
                ok = True
                break
        need(ok, "screenshot captured")
        if ok:
            subprocess.call(["python3", "tools/capture/ppm2png.py",
                             "/tmp/multi.ppm", OUT])
            print("[*] screenshot: %s" % OUT)
    finally:
        ser.close()
        mon.close()
        qemu.kill()
        qemu.wait()

    print("RESULT: %s (%d passed, %d failed)"
          % ("PASS" if nfail == 0 else "FAIL", npass, nfail))
    return 0 if nfail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
