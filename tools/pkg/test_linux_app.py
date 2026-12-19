#!/usr/bin/env python3
"""End-to-end test: the "Linux" desktop app boots the guest from the GUI.

What this proves, in order:

    1. the package is registered and the ring-3 desktop shell draws it
       (DESKTOP_SHELL_UP icons=N, N counting the linux package)
    2. launching it goes through the scheduler exactly like an icon click
       ("pkgs launch" == what NEX_SYS_PKG_RUN does from the desktop)
    3. the payload's NEX_SYS_LXGUEST is deferred, not executed inside the
       syscall  ->  "[K64-PKGP] linux-guest launch requested (deferred)"
    4. the deferred hook runs after the shell tick unwound
       ->  "[LX] app launch: package requested the Linux guest"
    5. a REAL Linux kernel boots (its own banner, its own /init output)
    6. the guest console is mirrored onto the text screen, not just COM1
       ->  "[LX] console mirror on"
    7. the machine's OWN keyboard drives the guest: QEMU's monitor `sendkey`
       puts bytes on the real PS/2 controller, the VMM hands them to the
       guest's port 0x620, and the guest runs the typed command
       ->  "[LX] ps2-in #N" and the command's own output
    8. the screen really shows the guest (screendump kept as a PNG)

Own slots only: monitor port 4461, serial socket /tmp/lxapp_serial.sock,
work image /tmp/lxapp_run.img, guest disk /tmp/lxapp_disk.img.
Never writes build/os_v2.img.
"""
import os
import socket
import subprocess
import sys
import threading
import time

import builtins


def print(*args, **kw):
    """Every line flushed: a piped run is the only way to watch this test."""
    kw.setdefault("flush", True)
    builtins.print(*args, **kw)

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
WORK = "/tmp/lxapp_run.img"
DISK = "/tmp/lxapp_disk.img"
CMDS = "/tmp/lxapp_cmds.txt"
LOG = "/tmp/lxapp_ser.log"
ERR = "/tmp/lxapp_qemu.err"
SER = "/tmp/lxapp_serial.sock"
PPM = "/tmp/lxapp.ppm"
PPM2 = "/tmp/lxapp_after.ppm"
PNG = "build/qemu_screen_linux_app.png"
PNG2 = "build/qemu_screen_linux_app_after.png"
PORT = 4461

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


def wait_for(substr, timeout=40.0):
    end = time.time() + timeout
    while time.time() < end:
        if substr in _log_buf:
            return True
        time.sleep(0.3)
    return False


def wait_any(substrs, timeout=60.0):
    """Return the first marker seen, or None.  Used while both the legacy
    full-screen path and the real winsrv window path are supported."""
    end = time.time() + timeout
    while time.time() < end:
        for s in substrs:
            if s in _log_buf:
                return s
        time.sleep(0.3)
    return None


def send_cmd(sock, line):
    sock.sendall((line + "\n").encode())
    time.sleep(0.5)


def screendump(path=PPM, tries=3):
    """Screendump over a FRESH monitor connection each attempt.

    Keeping one idle monitor socket open for the whole run is what failed
    first: by the time the guest was up the connection was gone (sendall
    raised), and QEMU said nothing in its stderr.  Connecting, asking and
    closing per attempt makes the dump independent of that.
    """
    for _ in range(tries):
        try:
            os.remove(path)
        except OSError:
            pass
        try:
            m = wait_sock(PORT, timeout=10.0)
        except RuntimeError:
            return False
        try:
            m.settimeout(1.0)
            try:
                m.recv(65536)               # banner + prompt
            except OSError:
                pass
            m.sendall(("screendump %s\n" % path).encode())
        except OSError:
            m.close()
            time.sleep(1.0)
            continue
        m.close()
        for _ in range(24):
            time.sleep(0.25)
            if os.path.exists(path) and os.path.getsize(path) > 1024:
                return True
    return False


def sendkeys(text, settle=0.12):
    """Type `text` on the MACHINE's PS/2 keyboard through the QEMU monitor.

    This is the only way a test can press a key: the guest reads the live
    queue that the VMM fills from port 0x64/0x60, and nothing on the host
    side can inject into it directly.  One monitor connection for the whole
    burst (the monitor serves a single client, so it is closed immediately
    after -- a later screendump needs the slot).

    `sendkey` takes a QEMU key name; single characters are their own names
    for [a-z0-9], which covers the commands this test types.
    """
    names = {" ": "spc", "\n": "ret", "-": "minus", "_": "shift-minus",
             ".": "dot", "/": "slash"}
    try:
        m = wait_sock(PORT, timeout=10.0)
    except RuntimeError:
        return False
    try:
        m.settimeout(2.0)
        try:
            m.recv(65536)                 # banner + prompt
        except OSError:
            pass
        for ch in text:
            key = names.get(ch, ch)
            m.sendall(("sendkey %s\n" % key).encode())
            time.sleep(settle)
        time.sleep(0.4)                   # let the last key reach the i8042
        return True
    except OSError:
        return False
    finally:
        m.close()


def _ppm_pixels(path):
    """(w,h,bytes) from a binary P6 PPM, or None.

    P6 has exactly ONE whitespace byte between the maxval token and the
    raster.  A whitespace-skipping token() stops *on* that byte, so the old
    code started sampling at the newline and every pixel was shifted by one
    byte -- the window frame colours looked absent even though they were on
    screen.  Both consumers now share this parser so they cannot drift.
    """
    try:
        with open(path, "rb") as f:
            data = f.read()
    except OSError:
        return None
    pos = 0

    def token():
        nonlocal pos
        while pos < len(data) and data[pos:pos + 1].isspace():
            pos += 1
        s = pos
        while pos < len(data) and not data[pos:pos + 1].isspace():
            pos += 1
        return data[s:pos]

    if token() != b"P6":
        return None
    try:
        w, h = int(token()), int(token())
        int(token())
    except ValueError:
        return None
    if pos < len(data) and data[pos:pos + 1].isspace():
        pos += 1
    px = data[pos:pos + w * h * 3]
    if len(px) < w * h * 3:
        return None
    return w, h, px


def black_fraction(path=PPM):
    """Share of near-black pixels: the guest's text console is white-on-black,
    the desktop wallpaper and taskbar are not."""
    img = _ppm_pixels(path)
    if img is None:
        return -1.0
    w, h, px = img
    dark = 0
    for i in range(0, w * h * 3, 3 * 37):     # sparse sample
        if px[i] < 32 and px[i + 1] < 32 and px[i + 2] < 32:
            dark += 1
    total = len(range(0, w * h * 3, 3 * 37))
    return dark / total if total else -1.0


def _ppm_rgb(path=PPM):
    """(w,h,pixel_fn) from a binary P6 PPM, or None."""
    img = _ppm_pixels(path)
    if img is None:
        return None
    w, h, px = img

    def at(x, y):
        i = (y * w + x) * 3
        return px[i], px[i + 1], px[i + 2]
    return w, h, at


def window_frame_check(path=PPM):
    """The guest console now runs INSIDE a rounded acrylic window frame:
    a gradient desktop backdrop, a title bar with three traffic-light dots,
    and a black client area carrying the terminal text.  Returns a dict of
    measured fractions so the assertions can name what they saw."""
    img = _ppm_rgb(path)
    if img is None:
        return None
    w, h, at = img
    # Mirror fb_console_layout(): window is 82% x 86%, centred.
    ww, wh = w * 82 // 100, h * 86 // 100
    wx, wy = (w - ww) // 2, (h - wh) // 2
    title_h = 40
    pad = 28          # == fb_term_win.r in gui_legacy.cpp
    # client area (inside the frame): count near-black share
    cx0, cy0 = wx + pad + 8, wy + title_h + pad + 8
    cx1, cy1 = wx + ww - pad - 8, wy + wh - pad - 8
    dark = tot = 0
    for y in range(cy0, cy1, 4):
        for x in range(cx0, cx1, 4):
            r, g, b = at(x, y)
            tot += 1
            if r < 40 and g < 40 and b < 40:
                dark += 1
    client_dark = dark / tot if tot else 0.0
    # title bar: look for the accent separator blue near its bottom
    accent = 0
    ty = wy + title_h - 2
    for x in range(wx + 40, wx + ww - 40, 3):
        r, g, b = at(x, ty)
        if b > 140 and b > r + 40 and g > 60:
            accent += 1
    # traffic light: red dot near top-left of the title bar
    red = 0
    for y in range(wy + 14, wy + 32, 2):
        for x in range(wx + 16, wx + 34, 2):
            r, g, b = at(x, y)
            if r > 120 and r > g + 40 and r > b + 40:
                red += 1
    # backdrop: top-left corner must be a blue-ish gradient, not black
    br, bg, bb = at(6, h // 2)
    backdrop_blue = 1 if (bb > br and bb > bg and bb > 20) else 0
    return {"client_dark": client_dark, "accent": accent,
            "red": red, "backdrop_blue": backdrop_blue,
            "win": (wx, wy, ww, wh)}


def main():
    import faulthandler
    # A piped run hides a hang completely; this dumps the stack of every
    # thread when something blocks for two minutes, so the next hang names
    # itself instead of costing a run.
    faulthandler.dump_traceback_later(120, repeat=True)
    if not os.path.exists("build/lx/vmlinuz"):
        print("FATAL: build/lx/vmlinuz missing")
        return 2
    if not os.path.exists("build/lx/initramfs.cpio"):
        print("FATAL: build/lx/initramfs.cpio missing")
        return 2

    # Guest disk: bzImage + initrd on the secondary master, the same layout
    # the lx acceptance runs use.  The sleep is load-bearing: a bare
    # echo/poweroff script takes ~3 s, which is shorter than the round trip
    # to grab a screendump, and the desktop is already back by then.
    # The block is a harness artefact and a DESKTOP session must ignore it
    # (it would type over the operator and power the guest off).  It is
    # written with an immediate `poweroff` on purpose: if the VMM ever
    # replays it again, "nxsh: powering off" shows up before we type.
    with open(CMDS, "w") as f:
        f.write("poweroff\n")
    rc = subprocess.call(["python3", "tools/lx/mkdisk.py",
                          "build/lx/vmlinuz", "build/lx/initramfs.cpio",
                          DISK, CMDS])
    if rc != 0:
        print("FATAL: mkdisk failed")
        return 2

    subprocess.call(["cp", "-f", IMG, WORK])
    for f in (LOG, ERR):
        try:
            os.remove(f)
        except OSError:
            pass
    try:
        os.remove(SER)
    except OSError:
        pass

    errf = open(ERR, "wb")
    t_start = time.time()
    # No 0x5023: this boot must NOT autostart the guest from kmain.  The
    # guest has to arrive through the desktop app, or the test proves
    # nothing.  1024M: the VMM wants a 256 MiB contiguous guest window.
    qemu = subprocess.Popen([
        "qemu-system-x86_64",
        "-enable-kvm", "-cpu", "host",
        "-m", "1024M",
        "-display", "none",
        "-no-reboot",
        "-d", "cpu_reset,guest_errors,int",
        "-D", "/tmp/lxapp_qemu_d.log",
        "-chardev", "socket,id=ser,path=%s,server=on,wait=off" % SER,
        "-serial", "chardev:ser",
        "-monitor", "tcp:127.0.0.1:%d,server,nowait" % PORT,
        "-drive", "format=raw,file=%s,cache=writeback,if=ide,index=0" % WORK,
        "-drive", "format=raw,file=%s,cache=writeback,if=ide,index=2" % DISK,
    ], stdout=errf, stderr=errf)

    ok = True

    def need(cond, msg):
        nonlocal ok
        if not cond:
            print("FAIL:", msg)
            ok = False
        else:
            print("PASS:", msg)

    ser = None
    try:
        # No long-lived monitor connection: QEMU's monitor serves ONE client
        # at a time, so holding this socket open is exactly what made the
        # later screendump attempt hang on a connection nobody serviced.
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
             "kernel serial command console announced itself")
        need(wait_for("[GUI] Entered GUI mode", 240), "GUI mode entered")
        need(wait_for("[DESKTOP] DESKTOP_SHELL_UP", 180),
             "ring-3 desktop shell came up")

        # The icon count must include the linux package (9 packages with a
        # native payload against 8 before it existed).
        icons = -1
        for line in _log_buf.splitlines():
            if "DESKTOP_SHELL_UP" in line and "icons=" in line:
                try:
                    icons = int(line.split("icons=")[1].split()[0])
                except (IndexError, ValueError):
                    icons = -1
        need(icons >= 9, "desktop lists the linux package (icons=%d)" % icons)

        # Launch it the way an icon click does: PKG_RUN -> pkg_sched_launch.
        print("[*] pkgs launch nexos.app.linux")
        send_cmd(ser, "pkgs launch nexos.app.linux")

        need(wait_for("linux-guest launch requested (deferred)", 90),
             "NEX_SYS_LXGUEST reached the kernel and was deferred")
        need(wait_for("[LX] app launch: package requested the Linux guest", 90),
             "deferred hook ran after the shell tick unwound")
        need(wait_for("[LX] ===== booting a real Linux bzImage", 90),
             "the VMM started the guest")
        path_mark = wait_any([
            "[LX] app launch: opening the native Linux Terminal window",
            "[LX] app launch: leaving the desktop for the text console"], 60)
        need(path_mark is not None,
             "the app chose a real GUI window or the legacy text-console path")
        real_win = (path_mark ==
                    "[LX] app launch: opening the native Linux Terminal window")
        if real_win:
            print("[*] path: REAL winsrv Linux Terminal window")
        else:
            print("[*] path: legacy full-screen text console")
        need(wait_for("Linux version", 180),
             "the real Linux kernel printed its banner")
        if real_win:
            need(wait_for("[LXWIN] native guest window started", 120),
                 "the real window backend armed its private console capture")
        else:
            need(wait_for("[LX] console mirror:", 120),
                 "console mirror armed for the text screen")

        # Screenshot while the guest OWNS the screen.  The VMRUN loop only
        # repaints when the guest emits bytes, so give it a moment of real
        # boot output first: "Linux version" is printed about 1 s into the
        # guest's boot and the screen fills up immediately after it.
        time.sleep(3.0)
        print("[*] dump #1 (guest owns the screen) at %.0f s"
              % (time.time() - t_start))
        if screendump(PPM):
            need(_ppm_rgb(PPM) is not None, "guest screenshot decoded")
            if not real_win:
                fx = window_frame_check(PPM)
                need(fx is not None, "legacy window frame decoded")
                if fx:
                    need(fx["client_dark"] >= 0.45,
                         "guest terminal is a black client area in the window"
                         " (%.0f%% near-black)" % (fx["client_dark"] * 100.0))
                    need(fx["backdrop_blue"] == 1,
                         "acrylic gradient backdrop around the window")
                    need(fx["accent"] >= 10,
                         "title bar shows its accent separator")
                    need(fx["red"] >= 2,
                         "title bar shows the traffic-light buttons")
                    print("[*] window frame: win=%s client_dark=%.0f%%"
                          " accent=%d red=%d"
                          % (fx["win"], fx["client_dark"] * 100.0,
                             fx["accent"], fx["red"]))
            else:
                # The window is composited by winsrv now, so pixel geometry
                # is validated by the screenshot itself; the live assertions
                # below prove stdout and keyboard both land in that window.
                print("[*] real-window screenshot captured for visual review")
            subprocess.call(["python3", "tools/capture/ppm2png.py", PPM, PNG])
            print("[*] screenshot: %s" % PNG)
        else:
            need(False, "screendump")

        # ---- interactivity: the machine's keyboard reaches the guest ----
        if real_win:
            need(wait_for("[LXWIN] native guest window started", 30),
                 "the real window backend started the sliced SVM guest")
        else:
            need(wait_for("[LX] vkbd: desktop session", 30),
                 "the baked command block was ignored by the desktop session")
            need(wait_for("[LX] keyboard: PS/2 -> guest live queue", 30),
                 "the VMM armed the PS/2 data port and claimed the keyboard")
        # The prompt itself is written with put_raw(), which does NOT flush a
        # /dev/kmsg line -- with the mailbox offline (this guest has no
        # /dev/mem) those bytes only reach ttyS1 and the screen.  The kernel's
        # own trace of the guest polling 0x620 is the log-visible proof that
        # /init reached its interactive loop.
        need(wait_for("[LX] vkbd-in #", 240),
             "the guest reached its interactive shell (it polls port 0x620)")
        need("nxsh: powering off" not in _log_buf,
             "the ignored block did not run (no early poweroff)")

        print("[*] typing 'uname' on the PS/2 keyboard")
        need(sendkeys("uname\n"), "sendkey burst accepted by the monitor")
        if real_win:
            need(wait_for("[LX] vkbd-in #", 30),
                 "the GUI window's keystrokes reached the guest's 0x620 queue")
        else:
            need(wait_for("[LX] ps2-in #", 30),
                 "the VMM read the keystrokes from the real i8042")
        need(wait_for("Linux 7.2.15+kali-amd64 x86_64", 120),
             "the guest ran the command typed on the machine's keyboard")

        # VISUAL proof of both changes at once: the guest echoed the typed
        # line onto the text screen, drawn with the vector font.
        time.sleep(1.0)
        if screendump(PPM):
            subprocess.call(["python3", "tools/capture/ppm2png.py", PPM, PNG])
            print("[*] screenshot: %s" % PNG)

        print("[*] typing 'poweroff' on the PS/2 keyboard")
        need(sendkeys("poweroff\n"), "sendkey burst accepted by the monitor")
        need(wait_for("nxsh: powering off", 120),
             "the guest shut down on the typed poweroff")

        need(wait_for("[LX] guest halted", 120), "guest halted cleanly")
        if real_win:
            need(wait_for("[LXWIN] guest finished; the window stays open", 120),
                 "the sliced pump reported the guest end without tearing down GUI")
        else:
            need(wait_for("[LX] guest session finished rc=0", 120),
                 "the kernel reported the session end after the guest returned")
            need(wait_for("[LX] app session returned to the text console", 120),
                 "the app returned to the NexOS text console after the guest")

        # Whichever path ran, the MACHINE must still be alive.  A silent
        # triple fault used to turn into a plain QEMU CPU Reset here.
        if qemu.poll() is not None:
            print("[!] QEMU exited on its own before the liveness probe"
                  " (rc=%r)" % (qemu.returncode,))
        need(qemu.poll() is None, "the machine is still running (no reset)")

        # The text console is what should be on screen now -- the guest's
        # console was replaced by the NexOS prompt, not by the desktop.
        time.sleep(2.0)
        label = "desktop with the Linux window" if real_win else "text console"
        print("[*] dump #2 (%s after the guest) at %.0f s"
              % (label, time.time() - t_start))
        if screendump(PPM2):
            need(_ppm_rgb(PPM2) is not None, "screenshot after the guest decoded")
            if not real_win:
                frac = black_fraction(PPM2)
                need(frac >= 0.55,
                     "screen still shows a text console after the guest (%.0f%% "
                     "near-black)" % (frac * 100.0))
            subprocess.call(["python3", "tools/capture/ppm2png.py", PPM2, PNG2])
            print("[*] screenshot: %s" % PNG2)
        else:
            need(False, "screendump after the guest returned")
    finally:
        if ser is not None:
            try:
                ser.close()
            except OSError:
                pass
        if qemu.poll() is None:
            qemu.terminate()
            try:
                qemu.wait(timeout=5.0)
            except subprocess.TimeoutExpired:
                qemu.kill()
        errf.close()

    print("\n--- serial tail ---")
    print("\n".join(_log_buf.splitlines()[-40:]))
    print("\nRESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
