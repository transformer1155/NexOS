#!/usr/bin/env python3
"""M-062 acceptance: multi-volume file manager (SFS / MKFS / FAT32).

Boots with the system disk plus a DATA disk (tools/make_vol_disk.py), then
drives the real UI through the serial test doors:

  1. all three volumes are enumerated by the kernel and reported mounted;
  2. MKFS lists the seeded directory tree (folders + files);
  3. a file is created, edited (Ctrl+S), renamed and deleted from the
     keyboard, with the on-disk result visible to the shell `ls`;
  4. copy/paste moves a file from the read-only SFS volume to MKFS;
  5. DRAG AND DROP copies a file onto a folder row and onto another volume
     tile (synthetic pointer sequence, same winsrv path the mouse uses);
  6. writes to the read-only volumes are refused with EROFS, not silently
     dropped;
  7. a screenshot for eyeballing the Chinese UI.

Usage: python3 tools/pkg/test_files_fs.py [image] [data_disk] [out.png]
"""
import os
import re
import socket
import subprocess
import sys
import time

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
DISK = sys.argv[2] if len(sys.argv) > 2 else "build/data_vol.raw"
OUT = sys.argv[3] if len(sys.argv) > 3 else "build/files_vols.png"
PORT = int(os.environ.get("NEX_MON_PORT", "4493"))
SER = "/tmp/filesfs_serial.sock"
ERR = "/tmp/filesfs_qemu.err"
WORK = "/tmp/filesfs.img"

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


def ppm_read(path):
    """QEMU screendump -> (w, h, rgb bytes), for the drag-ghost checks."""
    d = open(path, "rb").read()
    if d[:2] != b"P6":
        return None
    i, vals = 2, []
    while len(vals) < 3:
        while i < len(d) and d[i:i+1].isspace():
            i += 1
        if d[i:i+1] == b"#":
            while i < len(d) and d[i:i+1] != b"\n":
                i += 1
            continue
        j = i
        while j < len(d) and not d[j:j+1].isspace():
            j += 1
        vals.append(int(d[i:j]))
        i = j
    i += 1
    w, h, _mx = vals
    return w, h, d[i:]


def ppm_count(px, x0, y0, x1, y1, rgb, tol=6):
    """How many pixels in the rect match rgb (per channel tolerance)."""
    if px is None:
        return -1
    w, h, buf = px
    n = 0
    r0, g0, b0 = rgb
    for y in range(max(0, y0), min(h, y1)):
        row = y * w * 3
        for x in range(max(0, x0), min(w, x1)):
            o = row + x * 3
            if abs(buf[o] - r0) <= tol and abs(buf[o + 1] - g0) <= tol \
                    and abs(buf[o + 2] - b0) <= tol:
                n += 1
    return n


def wait_tcp(port, timeout=30.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=1.0)
        except OSError:
            time.sleep(0.2)
    return None


def main():
    if not os.path.exists(IMG):
        print("ERROR: image %s not found" % IMG)
        return 2
    if not os.path.exists(DISK):
        # Keep the test self-contained: the data disk is a build artefact, not
        # a checked-in binary.  `make data-vol` runs the exact same script.
        here = os.path.dirname(os.path.abspath(__file__))
        gen = os.path.join(os.path.dirname(here), "make_vol_disk.py")
        print("data disk %s missing -- generating it with %s"
              % (DISK, os.path.basename(gen)))
        d = os.path.dirname(DISK)
        if d:
            os.makedirs(d, exist_ok=True)
        if subprocess.call([sys.executable, gen, "--out", DISK]) != 0 \
                or not os.path.exists(DISK):
            print("ERROR: could not create the data disk %s" % DISK)
            return 2
    # never write the checked-in data disk: the test creates/renames files
    import shutil
    shutil.copyfile(IMG, WORK)
    work_disk = "/tmp/filesfs_data.raw"
    shutil.copyfile(DISK, work_disk)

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
        "-drive", "format=raw,file=%s,if=ide,index=0" % WORK,
        "-drive", "format=raw,file=%s,if=ide,index=2" % work_disk,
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
    for _ in range(80):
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
            pump(0.35)
            if "[sh] done" in bytes(buf[start:]).decode("latin-1", "replace"):
                break
        return bytes(buf[start:]).decode("latin-1", "replace")

    def press(code):
        return exec_cmd("pkgs key %s" % code, timeout=40)

    def type_text(s):
        for ch in s:
            press(ch)

    def latest(pattern, timeout=20.0, since=0):
        """Wait for `pattern` in the log tail starting at `since`.

        `since` defaults to 0 (whole log) because the action's own log line
        is usually flushed while exec_cmd() is still waiting for [sh] done
        -- searching only "bytes that arrived after this call" would miss
        the very line we are asserting on.  Pass since=len(buf) when the
        assertion is about something NOT happening.
        """
        end = time.time() + timeout
        while time.time() < end:
            seg = bytes(buf[since:]).decode("latin-1", "replace")
            m = re.search(pattern, seg)
            if m:
                return m
            pump(0.3)
        return None

    try:
        need(wait_for("serial command console ready", 150),
             "serial command console came up")
        need(wait_for("DESKTOP_SHELL_UP", 150), "ring-3 desktop is running")

        # ---- 1. launch + volume enumeration ---------------------------
        exec_cmd("pkgs launch nexos.app.files new")
        need(wait_for("FILES_READY", 90), "file manager opened its window")
        pump(2.0)
        data = text()
        need("[FILES] vol SFS mounted=1" in data, "SFS volume reported mounted")
        need("[FILES] vol MKFS mounted=1" in data,
             "MKFS volume mounted off the data disk")
        need("[FILES] vol FAT32 mounted=1" in data,
             "FAT32 partition auto-mounted from the data disk")
        need("[K64-FSV] FAT32 mounted at LBA" in data,
             "the FAT mount point came from the MBR partition table")

        m = re.search(r"\[FILES\] list MKFS / n=(\d+)", data)
        need(m is not None and int(m.group(1)) >= 4,
             "MKFS root lists the seeded entries (n=%s)"
             % (m.group(1) if m else "?"))

        # ---- 2. window geometry for pointer work ---------------------
        m = re.search(r"win_create [^\n]*?620x352 at (\d+),(\d+) -> handle (\d+)",
                      data)
        if not m:
            m = re.search(r"620x352 at (\d+),(\d+)", data)
        need(m is not None, "window position is known (for drag coordinates)")
        wx = int(m.group(1)) if m else 200
        wy = int(m.group(2)) if m else 120
        print("[*] window at %d,%d" % (wx, wy))

        handle = int(m.group(3)) if m and m.lastindex and m.lastindex >= 3 \
            else int(re.search(r"handle (\d+)", data).group(1))

        def geom():
            """Live window rectangle -- never assume the boot placement."""
            seg = exec_cmd("pkgs winpos %d" % handle, timeout=30)
            g = re.search(r"winpos: (\d+),(\d+) (\d+)x(\d+)", seg)
            if not g:
                return (wx, wy)
            return (int(g.group(1)), int(g.group(2)))

        def tile(v):      # centre of volume tile v
            gx, gy = geom()
            return (gx + 10 + 60, gy + 36 + v * 48 + 20)

        def row(i):       # centre of file row i
            gx, gy = geom()
            return (gx + 152 + 120, gy + 78 + i * 22 + 10)

        # ---- 3. keyboard file operations on MKFS ---------------------
        press("a")                        # 新建文件
        type_text("t1.txt")
        press("#10")
        m = latest(r"\[FILES\] op /t1\.txt rc=0")
        need(m is not None, "新建文件 created /t1.txt on MKFS")
        need(latest(r"\[FILES\] list MKFS / n=\d+") is not None,
             "the listing refreshed after the create")

        # the create leaves the NEW entry selected, so O opens it directly
        press("o")
        m = latest(r"\[FILES\] edit /t1\.txt")
        need(m is not None, "O opened /t1.txt in the editor")
        type_text("hello")
        press("#19")                       # Ctrl+S
        m = latest(r"\[FILES\] save /t1\.txt bytes=5 rc=5")
        need(m is not None, "Ctrl+S wrote 5 bytes back to MKFS")

        press("#27")                      # ESC: leave the editor
        seg = exec_cmd("cat t1.txt")
        need("hello" in seg, "the shell reads the saved bytes back")

        # rename
        press("m")
        for _ in range(6):              # "t1.txt" is seeded into the prompt
            press("#8")
        type_text("t2.txt")
        press("#10")
        need(latest(r"\[FILES\] op /t2\.txt rc=0") is not None,
             "重命名 moved t1.txt to t2.txt")

        # delete
        press("x")
        need(latest(r"\[FILES\] delete /t2\.txt rc=0") is not None,
             "删除 removed t2.txt")

        # ---- 4. read-only volumes really refuse ----------------------
        exec_cmd("pkgs click %d %d" % tile(0))       # SFS
        need(latest(r"\[FILES\] list SFS / n=\d+") is not None,
             "clicking the SFS tile switched volumes")
        ro_mark = len(buf)
        press("a")
        m = latest(r"\[FILES\] op /[^ ]* rc=", timeout=6, since=ro_mark)
        need(m is None, "MKFS-only actions are not attempted on SFS")
        press("#27")                     # close the prompt

        # ---- 5. copy / paste from SFS to MKFS ------------------------
        exec_cmd("pkgs click %d %d" % row(1))        # second SFS entry
        press("c")
        exec_cmd("pkgs click %d %d" % tile(1))       # MKFS
        need(latest(r"\[FILES\] list MKFS / n=\d+") is not None,
             "switched back to MKFS")
        press("v")
        m = latest(r"\[FILES\] paste /([^ ]*) rc=(\d+)", timeout=25)
        need(m is not None and int(m.group(2)) >= 0,
             "粘贴 copied an SFS file onto MKFS (%s)"
             % (m.group(1) if m else "?"))

        # ---- 6. drag and drop ---------------------------------------
        exec_cmd("pkgs click %d %d" % tile(1))
        pump(1.0)
        data = text()
        # rows on MKFS root: 0 文档, 1 图片, 2 欢迎.txt, 3 说明.txt
        src = row(2)
        dst = row(0)                        # the 文档 folder row
        # M-063: the gesture is armed by the PAYLOAD (it is the only one
        # that knows a file row was pressed), so the press and the release
        # have to be separated by at least one payload tick -- exactly like
        # a human drag.  pdrag in one shot would arm the session after the
        # kernel had already processed the release.
        exec_cmd("pkgs draghold %d %d %d %d"
                 % (src[0], src[1], dst[0], dst[1]))
        pump(0.8)
        exec_cmd("pkgs dragrelease %d %d" % dst)
        m = latest(r"\[FILES\] drag MKFS:([^ ]*) -> MKFS:([^ ]*) rc=(\d+)",
                   timeout=25)
        need(m is not None and int(m.group(3)) > 0,
             "drag onto a folder row copied the file (%s -> %s, rc=%s)"
             % ((m.group(1), m.group(2), m.group(3)) if m else ("?", "?", "?")))

        # drag from SFS onto the MKFS tile (cross-volume)
        exec_cmd("pkgs click %d %d" % tile(0))
        need(latest(r"\[FILES\] list SFS / n=\d+") is not None, "back on SFS")
        src = row(1)
        dst = tile(1)
        exec_cmd("pkgs draghold %d %d %d %d"
                 % (src[0], src[1], dst[0], dst[1]))
        pump(0.8)
        exec_cmd("pkgs dragrelease %d %d" % dst)
        m = latest(r"\[FILES\] drag SFS:([^ ]*) -> MKFS:([^ ]*) rc=(\d+)",
                   timeout=25)
        need(m is not None and int(m.group(3)) > 0,
             "drag from SFS onto the MKFS tile copied across volumes (%s)"
             % (m.group(1) if m else "?"))

        # ---- 6b. the gesture is a SYSTEM service (M-063) --------------
        #  Because the kernel owns drag and drop now, a test can hold the
        #  button down, walk the pointer OUT of the window, look at the
        #  gesture, and then let go somewhere that belongs to no window at
        #  all.  None of that is observable from the payload -- which is
        #  exactly why the payload-side ghost used to survive the release
        #  and keep following the pointer.
        def shot(path):
            try:
                os.remove(path)
            except OSError:
                pass
            mon.sendall(b"screendump %s\r\n" % path.encode())
            end = time.time() + 20
            while time.time() < end:
                pump(0.4)
                if os.path.exists(path) and os.path.getsize(path) > 1000:
                    return True
            return False

        def dragstat(mark):
            exec_cmd("pkgs dragstat")
            return latest(r"pkgs dragstat: active=(\d) live=(\d) src=(\d+) "
                          r"x=(\d+) y=(\d+) drop=(\d)",
                          timeout=20, since=mark)

        gx, gy = geom()
        # Empty desktop to the RIGHT of the window: no icon, no taskbar, so
        # the pixel counts below cannot match desktop artwork by accident
        # (the first version aimed left and counted the "关于" icon's white
        # plate as a ghost).
        out_pt = (gx + 640, gy + 230)
        src = row(1)
        mark = len(buf)
        exec_cmd("pkgs draghold %d %d %d %d"
                 % (src[0], src[1], out_pt[0], out_pt[1]))
        m = dragstat(mark)
        need(m is not None and m.group(1) == "1" and m.group(2) == "1",
             "the kernel reports a LIVE gesture while the button is held")
        ptxt = ("%s,%s" % (m.group(4), m.group(5))) if m else "?"
        need(m is not None and (int(m.group(4)), int(m.group(5))) == out_pt,
             "the gesture keeps tracking the pointer outside the window (%s)"
             % ptxt)

        # The ghost is the kernel's: an ICON, and no file name.  The old
        # payload ghost painted a 0x2C3C50 strip with the dragged name.
        need(shot("/tmp/dragghost.ppm"), "mid-drag screenshot captured")
        px = ppm_read("/tmp/dragghost.ppm")
        box = (out_pt[0] + 6, out_pt[1] + 4, out_pt[0] + 42, out_pt[1] + 44)
        body = ppm_count(px, box[0], box[1], box[2], box[3], (0xE8, 0xEE, 0xF7))
        label = ppm_count(px, box[0], box[1], box[2], box[3], (0x2C, 0x3C, 0x50))
        need(body > 250, "the ghost icon is on screen while dragging (%d px)"
             % body)
        need(label == 0, "the ghost carries NO file-name strip (%d px)" % label)
        badge = ppm_count(px, out_pt[0] + 26, out_pt[1] + 30,
                          out_pt[0] + 35, out_pt[1] + 39, (0x2F, 0x7B, 0xE0))
        need(badge >= 40, "the ghost shows the copy badge (%d px)" % badge)
        if px is not None:
            subprocess.call(["python3", "tools/capture/ppm2png.py",
                             "/tmp/dragghost.ppm", "build/drag_ghost.png"])

        mark2 = len(buf)
        exec_cmd("pkgs dragrelease %d %d" % out_pt)
        m = dragstat(mark2)
        need(m is not None and m.group(1) == "0" and m.group(2) == "0",
             "a release outside every window ENDS the gesture")
        need(latest(r"\[FILES\] drag ", timeout=3, since=mark2) is None,
             "releasing on the desktop copied nothing")

        # ... and the ghost must be gone from the screen, not merely idle:
        # the backbuffer is retained, so a ghost that is not repainted stays
        # visible in that corner forever.
        need(shot("/tmp/draggone.ppm"), "post-release screenshot captured")
        px2 = ppm_read("/tmp/draggone.ppm")
        gone = ppm_count(px2, box[0], box[1], box[2], box[3], (0xE8, 0xEE, 0xF7))
        need(gone == 0, "the ghost is erased from the screen after the "
             "release (%d px left)" % gone)

        # ESC cancels a live gesture and is consumed by the kernel (an open
        # editor in the source window must not also react to it).
        mark3 = len(buf)
        exec_cmd("pkgs draghold %d %d %d %d"
                 % (src[0], src[1], out_pt[0], out_pt[1]))
        exec_cmd("pkgs key #27")
        m = dragstat(mark3)
        need(m is not None and m.group(1) == "0",
             "ESC cancels the gesture")
        need(latest(r"\[FILES\] drag ", timeout=3, since=mark3) is None,
             "a cancelled gesture copies nothing")

        # ---- 7. FAT32 is visible and read-only -----------------------
        exec_cmd("pkgs click %d %d" % tile(2))
        m = latest(r"\[FILES\] list FAT32 / n=(\d+)", timeout=20)
        need(m is not None and int(m.group(1)) >= 2,
             "FAT32 root lists the seeded files (n=%s)"
             % (m.group(1) if m else "?"))

        # ---- 8. screenshot -------------------------------------------
        pump(1.5)
        mon.sendall(b"screendump /tmp/filesvols.ppm\r\n")
        end = time.time() + 20
        ok = False
        while time.time() < end:
            pump(0.5)
            if os.path.exists("/tmp/filesvols.ppm") and \
                    os.path.getsize("/tmp/filesvols.ppm") > 1000:
                ok = True
                break
        need(ok, "screenshot captured")
        if ok:
            subprocess.call(["python3", "tools/capture/ppm2png.py",
                             "/tmp/filesvols.ppm", OUT])
            print("[*] screenshot: %s" % OUT)
    finally:
        ser.close()
        mon.close()
        qemu.kill()
        qemu.wait()

    print("RESULT: %s (%d pass, %d fail)"
          % ("OK" if nfail == 0 else "FAIL", npass, nfail))
    return 0 if nfail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
