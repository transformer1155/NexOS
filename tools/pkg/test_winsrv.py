#!/usr/bin/env python3
"""P1b end-to-end test: a package opens a real window on the desktop.

Input channel: the kernel's polled COM1 command console (the same path
the headless verification runs use) - NOT the PS/2 keyboard, whose keys
belong to the desktop while the GUI is up.

    1. wait for "[sh] serial command console ready" and the desktop
    2. send "pkgs run nexos.app.hello" over the serial socket
       -> the ring-3 payload opens a window through the 0x0100 syscall
          segment (win_create + 280 surface blits + attach/commit + ev_poll),
          leaves it OPEN and exits
    3. the desktop's render loop composites the package window ABOVE the
       legacy layers (winsrv hook) - the loop never stopped
    4. monitor screendump -> assert the red gradient window is on screen

Own slots only: monitor port 4458, serial socket /tmp/pkgwin_serial.sock,
log /tmp/pkgwin_ser.log, work image /tmp/pkgwin_run.img, dump
/tmp/pkgwin.ppm.  Never writes build/os_v2.img.
"""
import os
import re
import shutil
import socket
import subprocess
import sys
import threading
import time

IMG = sys.argv[1] if len(sys.argv) > 1 else "/tmp/pkgexec.img"
WORK = "/tmp/pkgwin_run.img"
LOG = "/tmp/pkgwin_ser.log"
ERR = "/tmp/pkgwin_qemu.err"
SER = "/tmp/pkgwin_serial.sock"
PPM = "/tmp/pkgwin.ppm"
PNG = "build/qemu_screen_pkgwin.png"
PORT = 4458

_log_buf = ""


def wait_sock(port, timeout=40.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=0.5)
        except OSError:
            time.sleep(0.2)
    raise RuntimeError("monitor not ready")


def reader_loop(sock):
    """Append everything the guest writes to COM1 into the log file.

    ser has a 1.0s timeout: a quiet period on COM1 raises socket.timeout,
    which IS an OSError subclass.  Breaking out there used to kill the
    reader on the first >1s quiet gap -- harmless for the original
    single-command run, fatal for a multi-package run whose later echoes
    and output would never reach the log."""
    global _log_buf
    with open(LOG, "wb") as f:
        while True:
            try:
                chunk = sock.recv(4096)
            except socket.timeout:
                continue                    # quiet period: keep reading
            except OSError:
                break
            if not chunk:
                break
            f.write(chunk)
            f.flush()
            _log_buf += chunk.decode("latin-1", "ignore")


def log_data():
    return _log_buf


def wait_for(substr, timeout=40.0):
    end = time.time() + timeout
    while time.time() < end:
        if substr in _log_buf:
            return True
        time.sleep(0.3)
    return False


def send_cmd(sock, line):
    sock.sendall((line + "\n").encode())
    time.sleep(0.4)


def screendump(mon):
    try:
        os.remove(PPM)
    except OSError:
        pass
    mon.sendall(f"screendump {PPM}\n".encode())
    time.sleep(1.5)
    return os.path.exists(PPM)


def dark_or_red_fraction():
    """Share of pixels in the window rect that are dark gray or red-ish."""
    try:
        with open(PPM, "rb") as f:
            data = f.read()
    except OSError:
        return -1.0
    pos = 0

    def token():
        nonlocal pos
        while pos < len(data) and data[pos:pos + 1].isspace():
            pos += 1
        start = pos
        while pos < len(data) and not data[pos:pos + 1].isspace():
            pos += 1
        return data[start:pos]

    if token() != b"P6":
        return -1.0
    w, h, maxv = int(token()), int(token()), int(token())
    pos += 1
    pix = data[pos:]
    x0, y0, x1, y1 = 100, 90, 480, 320
    hit = total = 0
    for y in range(y0, min(y1, h)):
        base = (y * w) * 3
        for x in range(x0, min(x1, w)):
            o = base + x * 3
            r, g, b = pix[o], pix[o + 1], pix[o + 2]
            total += 1
            if (max(r, g, b) < 0x50) or (r > 0x50 and g < 0x40 and b < 0x40):
                hit += 1
    return hit / max(total, 1)


def region_stats(x0, y0, x1, y1):
    """(blue-ish share, red-ish share, light share) inside a PPM region.
    Fuzzy classes, not exact colors: the CRT post-process alters pixels
    before the flip, so exact RGB equality would be flaky."""
    with open(PPM, "rb") as f:
        data = f.read()
    pos = 0

    def token():
        nonlocal pos
        while pos < len(data) and data[pos:pos + 1].isspace():
            pos += 1
        st = pos
        while pos < len(data) and not data[pos:pos + 1].isspace():
            pos += 1
        return data[st:pos]

    assert token() == b"P6"
    w, h, _ = int(token()), int(token()), int(token())
    pos += 1
    pix = data[pos:]
    blue = red = light = total = 0
    for y in range(max(0, y0), min(y1, h)):
        base = y * w * 3
        for x in range(max(0, x0), min(x1, w)):
            o = base + x * 3
            r, g, b = pix[o], pix[o + 1], pix[o + 2]
            total += 1
            if b > r + 20 and b > g + 20:
                blue += 1
            if r > 0x50 and g < 0x40 and b < 0x40:
                red += 1
            if r > 0xA0 and g > 0xA0 and b > 0xA0:
                light += 1
    return (blue / max(total, 1), red / max(total, 1), light / max(total, 1))


def decor_checks():
    """The about window is created last, so it is topmost; its frame is
    content(128,108,420x280) -> title bar y=87..107, close btn x=533..547.
    Returns list of (ok, label)."""
    res = []
    b, r, l = region_stats(160, 89, 500, 106)   # title bar strip
    res.append((b > 0.5, f"title bar blue share {b:.2%}"))
    b2, r2, l2 = region_stats(534, 91, 546, 103)  # close button
    res.append((r2 > 0.5, f"close button red share {r2:.2%}"))
    b3, r3, l3 = region_stats(133, 90, 200, 104)  # title text "ABOUT"
    res.append((l3 > 0.02, f"title text light share {l3:.2%}"))
    return res


def main():
    if not os.path.exists(IMG):
        print(f"ERROR: image {IMG} not found (copy build/os_v2.img first)")
        return 2
    shutil.copyfile(IMG, WORK)
    for f in (LOG, SER):
        try:
            os.remove(f)
        except OSError:
            pass

    errf = open(ERR, "wb")
    # Same shape as tools/verify/test_serial_console.py (the config proven
    # to boot this image to the desktop with a bidirectional COM1), plus a
    # monitor so the run can screendump.  GTK display and 128M both stall
    # this image's gui_init() path; 512M + -display none does not.
    qemu = subprocess.Popen([
        "qemu-system-x86_64",
        "-m", "512M",
        "-display", "none",
        "-no-reboot",
        "-chardev", f"socket,id=ser,path={SER},server=on,wait=off",
        "-serial", "chardev:ser",
        "-monitor", f"tcp:127.0.0.1:{PORT},server,nowait",
        "-drive", f"format=raw,file={WORK}",
    ], stdout=errf, stderr=errf)

    ok = True

    def need(cond, msg):
        nonlocal ok
        if not cond:
            print("FAIL:", msg)
            ok = False

    ser = None
    try:
        mon = wait_sock(PORT)
        mon.settimeout(3.0)
        try:
            mon.recv(65536)
        except (TimeoutError, socket.timeout):
            pass

        # connect to the guest's serial console (a TCP socket on 4459 is
        # NOT how the chardev is exposed - it is a UNIX socket at SER)
        end = time.time() + 30
        while ser is None and time.time() < end:
            try:
                ser = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                ser.connect(SER)
            except OSError:
                ser = None
                time.sleep(0.3)
        if ser is None:
            print("FAIL: serial console socket never came up")
            return 1
        ser.settimeout(1.0)
        threading.Thread(target=reader_loop, args=(ser,), daemon=True).start()

        need(wait_for("[sh] serial command console ready", 240),
             "kernel serial command console never announced itself")
        need(wait_for("[GUI] Entered GUI mode", 240), "desktop never came up")

        # ---- P2c: the ring-3 desktop shell must be resident -------------
        need(wait_for("[DESKTOP] DESKTOP_SHELL_UP", 120),
             "ring3 desktop shell never announced itself")

        # ---- P2c: hotkey launch through the root queue ------------------
        #  Keyboard '1' -> shell root queue -> NEX_SYS_PKG_RUN: proves the
        #  ring-3 launch path (SHELL cap) end to end, from an input event.
        #  Sent BEFORE the pkgs-run loop so no package window holds focus
        #  (a focused window would consume the key instead of the shell).
        print("[*] sendkey 1 (hotkey launch via the shell root queue)")
        mon.sendall(b"sendkey 1\n")
        time.sleep(2.0)

        # run the packages over the serial console
        for pkg in ("nexos.app.hello", "nexos.app.monitor",
                    "nexos.app.about"):
            print(f"[*] pkgs run {pkg} (over COM1)")
            send_cmd(ser, f"pkgs run {pkg}")
            need(wait_for("[probe64] returned", 120),
                 f"{pkg}: payload never returned (pkgs run did not complete)")
            time.sleep(1.0)

        # give the compositor a few frames with the window open
        time.sleep(4.0)
        need(screendump(mon), "screendump failed")

        ser.close()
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

    data = log_data()
    print("\n--- serial log tail ---")
    print("\n".join(data.splitlines()[-30:]))

    # P2c: the shell hotkey may have launched another package first, so
    # hello's window is no longer guaranteed handle 1 / the first cascade
    # slot -- match the record, not the placement.
    need(re.search(r"\[K64-WINSRV\] win_create hello2 420x280", data) is not None,
         "win_create did not produce the expected handle line")
    need("HELLO2_RING3_WIN nexos.app.hello" in data, "payload identity missing")
    need("HELLO2_WIN_CREATED" in data, "win_create syscall path broken")
    need("HELLO2_BLIT_FAIL" not in data, "surface blit failed in the payload")
    need("HELLO2_PAINTED" in data, "payload never finished painting")
    need("HELLO2_ATTACH_COMMIT_OK" in data,
         "SURFACE_ATTACH/COMMIT path failed in the payload")
    need("HELLO2_ATTACH_FAIL" not in data, "SURFACE_ATTACH was refused")
    need("HELLO2_COMMIT_FAIL" not in data, "SURFACE_COMMIT was refused")
    need("HELLO2_EV_POLL_OK" in data, "ev_poll syscall path broken")
    need("HELLO2_DONE" in data, "payload never finished")
    need(re.search(r"\[probe64\] returned rc=0x0*43\b", data) is not None,
         "payload exit code 0x43 missing")
    need("*** USER-MODE FAULT" not in data, "a user fault escaped")
    need("\nHALT" not in data, "kernel hard-halted")

    # ---- P2: window server (decorations, focus, native app rewrites) ----
    need("[K64-WINSRV] win_create Monitor 420x280" in data,
         "monitor payload did not create its window")
    need("MONITOR_RING3_WIN nexos.app.monitor" in data, "monitor identity missing")
    need("MONITOR_STAT_OK" in data, "NEX_SYS_STAT failed in the monitor payload")
    need("MONITOR_STAT_FAIL" not in data, "NEX_SYS_STAT was refused")
    need("MONITOR_PAINTED" in data, "monitor payload never finished painting")
    need("MONITOR_EV_POLL_OK" in data, "monitor ev_poll failed")
    need(re.search(r"\[K64-PKEXEC\] run nexos\.app\.monitor rc=68", data) is not None,
         "monitor payload did not exit 0x44 (rc not forwarded?)")
    need("ABOUT_RING3_WIN nexos.app.about" in data, "about identity missing")
    need("ABOUT_PKG_OK" in data,
         "NEX_SYS_PKG_LIST failed in the about payload (PKG_LIST cap?)")
    need("ABOUT_PAINTED" in data, "about payload never finished painting")
    need(re.search(r"\[K64-PKEXEC\] run nexos\.app\.about rc=69", data) is not None,
         "about payload did not exit 0x45")
    need("*** USER-MODE FAULT" not in data, "a user fault escaped (P2 payloads)")

    # ---- P2c: ring-3 desktop shell assertions --------------------------
    need(re.search(r"\[DESKTOP\] DESKTOP_SHELL_UP screen=12\d+x\d+ icons=\d+",
                   data) is not None,
         "desktop shell did not report a real screen size")
    need("[DESKTOP] DESKTOP_RUN " in data,
         "shell hotkey did not launch a package (PKG_RUN path broken)")
    need("[K64-PKEXEC] run " in data and
         re.search(r"\[K64-PKEXEC\] run nexos\.app\.\w+ rc=\d+", data) is not None,
         "PKG_RUN did not reach the package executor")

    frac = dark_or_red_fraction()
    print(f"\n[*] window-rect dark/red pixel share: {frac:.2%}")
    need(frac > 0.55,
         "package window not visible on the desktop screenshot")
    for good, label in decor_checks():
        need(good, "decor: " + label)
        print(f"[*] decor {label}: {'ok' if good else 'FAIL'}")
    if os.path.exists(PPM):
        subprocess.run(["python3", "build/ppm2png.py", PPM, PNG],
                       check=False)
        print(f"[*] screenshot: {PNG}")

    print()
    if ok:
        print("=== WINSRV TEST PASS ===")
        return 0
    print("=== WINSRV TEST FAIL ===")
    return 1


if __name__ == "__main__":
    sys.exit(main())
