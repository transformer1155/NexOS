#!/usr/bin/env python3
"""M-064/065 acceptance: the media player plays MP3 (streamed minimp3) and
NV2 (QOI + PCM) through HDA.

Boots headless WITH an Intel HDA codec and the DATA DISK (the media player
scans every mounted volume; MP3s live on the FAT32 partition, which is the
only volume with room for a real song).  Asserts:

  1. the HD Audio driver came up ([K64-A] HD Audio ready),
  2. the player scanned the volumes and opened SOMETHING (largest media file
     first -- song.mp3 when the local media dir has one, else demo.nv2),
  3. MP3: the decoder reported real stream parameters (44.1 kHz, stereo,
     128 kbps) and the codec kept being fed ([K64-AUDIO] play frames=),
  4. TAB switches entries; when demo.nv2 loads, its header decodes (320x180,
     10 fps, 25 frames) and its video rect paints real pixels,
  5. screenshot.

Usage: python3 tools/pkg/test_player.py [image] [out.png]
"""
import os
import re
import shutil
import socket
import subprocess
import sys
import time

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
OUT = sys.argv[2] if len(sys.argv) > 2 else "build/player.png"
DATA_SRC = "build/data_vol.raw"
DATA = "/tmp/player_data.raw"
PORT = int(os.environ.get("NEX_MON_PORT", "4495"))
SER = "/tmp/player_serial.sock"
ERR = "/tmp/player_qemu.err"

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

    # The data disk is a build artefact (`make data-vol`); run from a copy so
    # the player's reads never race another session's disk generation.
    if not os.path.exists(DATA_SRC):
        subprocess.run(["make", "data-vol"], check=False)
    if os.path.exists(DATA_SRC):
        shutil.copyfile(DATA_SRC, DATA)
        have_data = True
    else:
        have_data = False
        print("NOTE: no data disk (%s) -- MP3 assertions will be skipped"
              % DATA_SRC)

    qemu = [
        "qemu-system-x86_64", "-enable-kvm", "-cpu", "host",
        "-m", "512M", "-display", "none", "-no-reboot",
        "-audiodev", "driver=pa,id=snd0",
        "-device", "intel-hda", "-device", "hda-duplex,audiodev=snd0%s"
            % (",debug=" + os.environ["NEX_HDA_DEBUG"]
               if os.environ.get("NEX_HDA_DEBUG") else ""),
        "-chardev", "socket,id=ser,path=%s,server=on,wait=off" % SER,
        "-serial", "chardev:ser",
        "-monitor", "tcp:127.0.0.1:%d,server,nowait" % PORT,
        "-drive", "format=raw,file=%s" % IMG,
    ]
    if have_data:
        qemu.append("-drive")
        qemu.append("format=raw,file=%s,if=ide,index=2" % DATA)
    with open(ERR, "wb") as errf:
        proc = subprocess.Popen(qemu, stdout=errf, stderr=errf)
    mon = wait_tcp(PORT)
    if mon is None:
        print("FAIL: qemu monitor did not come up")
        proc.kill()
        return 1

    end = time.time() + 30
    ser = None
    while time.time() < end:
        try:
            ser = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            ser.connect(SER)
            break
        except OSError:
            ser = None
            time.sleep(0.2)
    if ser is None:
        print("FAIL: serial socket never appeared")
        proc.kill()
        return 1
    ser.settimeout(0.4)

    buf = bytearray()

    def pump(sec):
        end2 = time.time() + sec
        while time.time() < end2:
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
        end2 = time.time() + timeout
        while time.time() < end2:
            if needle in text():
                return True
            pump(0.4)
        return False

    def exec_cmd(cmd, timeout=120.0):
        start = len(buf)
        ser.sendall((cmd + "\n").encode())
        end2 = time.time() + timeout
        while time.time() < end2:
            pump(0.4)
            if "[sh] done" in bytes(buf[start:]).decode("latin-1", "replace"):
                return bytes(buf[start:]).decode("latin-1", "replace")
        return bytes(buf[start:]).decode("latin-1", "replace")

    try:
        need(wait_for("serial command console ready", 120),
             "serial command console came up")
        need(wait_for("[K64-A] HD Audio ready", 60),
             "HD Audio driver found the codec and came up")
        need(wait_for("DESKTOP_SHELL_UP", 120), "ring-3 desktop is running")

        # ---- launch the player -------------------------------------
        seg = exec_cmd("pkgs launch nexos.app.player")
        m = re.search(r"-> pid (\d+)", seg)
        need(m is not None, "the player package launched (pid %s)"
             % (m.group(1) if m else "?"))
        need(wait_for("PLAYER_READY", 40), "the player window is up")

        # ---- which entry did the scan open? -------------------------
        need(wait_for("[PLAYER] clip ", 20), "the player opened a media file")
        m = re.search(r"\[PLAYER\] clip (\S+)", text())
        first = m.group(1) if m else "?"
        need(first.endswith(".mp3") or first.endswith(".nv2")
             or first.lower().endswith(".mp3") or first.lower().endswith(".nv2"),
             "the opened file is a supported format (%s)" % first)

        # ---- MP3 path: real stream parameters, codec kept fed -------
        nplay = 0
        if first.lower().endswith(".mp3"):
            need(re.search(r"clip \S+ bytes=\d+ hz=44100\b.*\n\s*ch=2 ", text(),
                           re.S) is not None
                 or (re.search(r"hz=44100", text()) and re.search(r"ch=2 ", text())),
                 "the decoder reported 44.1 kHz stereo")
            seg = text()
            m = re.search(r"kbps=(\d+)[\s\n]+secs=(\d+)", seg)
            need(m is not None and int(m.group(1)) == 128 and int(m.group(2)) > 60,
                 "the stream carries a sane bitrate and duration (kbps=%s secs=%s)"
                 % ((m.group(1), m.group(2)) if m else ("?", "?")))
            # MP3 auto-plays; count chunks with a deadline.
            end3 = time.time() + 40
            while time.time() < end3:
                nplay = len(re.findall(r"\[K64-AUDIO\] play frames=", text()))
                if nplay >= 4:
                    break
                pump(0.5)
            need(nplay >= 4, "MP3 playback kept feeding the codec (%d chunks)"
                 % nplay)

        # ---- TAB until the NV2 clip is up (or we started on it) ------
        if first != "demo.nv2":
            for _ in range(9):
                seg = exec_cmd("pkgs key #9")
                mm = re.search(r"\[PLAYER\] clip (\S+)", seg)
                if mm and mm.group(1) == "demo.nv2":
                    break
                pump(0.5)
        need("clip demo.nv2" in text(), "TAB reached demo.nv2")

        # ---- NV2 header ----------------------------------------------
        seg = text()
        m = re.search(r"clip demo\.nv2 w=(\d+) h=(\d+)", seg)
        need(m is not None and int(m.group(1)) == 320 and int(m.group(2)) == 180,
             "header decoded: 320x180 (%s)"
             % ((m.group(1) + "x" + m.group(2)) if m else "?"))
        m = re.search(r"fps=(\d+) frames=(\d+)", seg)
        need(m is not None and int(m.group(1)) == 10 and int(m.group(2)) == 25,
             "header decoded: 10 fps, 25 frames (%s)"
             % ((m.group(1) + " fps/" + m.group(2) + " f") if m else "?"))
        m = re.search(r"pcm=(\d+) qoi=(\d+)", seg)
        need(m is not None and int(m.group(1)) > 400000 and int(m.group(2)) > 0,
             "the clip carries both a picture track and a PCM track"
             " (pcm=%s qoi=%s)"
             % ((m.group(1), m.group(2)) if m else ("?", "?")))

        # ---- window geometry, then play ----------------------------
        mp = re.search(r"handle (\d+)", text())
        handle = int(mp.group(1)) if mp else 0
        seg = exec_cmd("pkgs winpos %d" % handle) if handle else ""
        g = re.search(r"pkgs winpos: (-?\d+),(-?\d+) (\d+)x(\d+)", seg)
        need(g is not None, "window rect known (%s)"
             % (str(g.groups()) if g else "?"))

        # space = play/pause (the key gate takes a decimal code, because a
        # bare space is skipped by the argument parser)
        exec_cmd("pkgs key #32")
        pump(6.0)

        need(wait_for("[K64-AUDIO] play frames=", 25),
             "the kernel handed PCM to the codec")
        # Count with a DEADLINE, not with a single snapshot after a fixed
        # pump: each chunk blocks for its own 100 ms of playback, so how many
        # have arrived after a fixed wall-clock wait depends on how fast the
        # emulator is running (measured 2..5).  The clip has 25 frames, so
        # three chunks are guaranteed to arrive as long as playback runs.
        end3 = time.time() + 25
        while time.time() < end3:
            nplay = len(re.findall(r"\[K64-AUDIO\] play frames=", text()))
            if nplay >= 3:
                break
            pump(0.5)
        need(nplay >= 3, "playback kept feeding the codec (%d chunks)" % nplay)

        # ---- freeze and screenshot ---------------------------------
        exec_cmd("pkgs key #32")
        pump(1.0)
        mon.sendall(b"screendump %s\r\n" % OUT.replace(".png", ".ppm").encode())
        end2 = time.time() + 20
        ppm = OUT.replace(".png", ".ppm")
        while time.time() < end2:
            pump(0.5)
            if os.path.exists(ppm) and os.path.getsize(ppm) > 1000:
                break
        need(os.path.exists(ppm), "screenshot captured")

        # ---- the video rect must contain picture, not the plate -----
        if g and os.path.exists(ppm):
            gx, gy = int(g.group(1)), int(g.group(2))
            data = open(ppm, "rb").read()
            # P6 header: P6\n<w> <h>\n255\n
            parts = data.split(b"\n", 3)
            sw, sh = [int(v) for v in parts[1].split()]
            px = parts[3]
            vx, vy = gx + 100, gy + 46
            dark = bright = 0
            for y in range(vy + 10, vy + 150, 3):
                if y < 0 or y >= sh:
                    continue
                row = y * sw * 3
                for x in range(vx + 10, vx + 300, 3):
                    if x < 0 or x >= sw:
                        continue
                    i = row + x * 3
                    r, gg, b = px[i], px[i + 1], px[i + 2]
                    if r + gg + b > 260:
                        bright += 1
                    else:
                        dark += 1
            need(bright > 300, "the video rect shows a bright picture (%d px)"
                 % bright)
            need(dark > 100, "the video rect is not a flat fill (%d dark px)"
                 % dark)
            # convert PPM -> PNG for the reviewer
            try:
                from PIL import Image
                Image.open(ppm).save(OUT)
            except Exception:
                pass
    finally:
        # keep the full serial trace: when an assertion fails, the [PLAYER]
        # and [K64-A] lines are the only way to see WHY.
        try:
            with open("/tmp/player_serial.log", "wb") as fh:
                fh.write(bytes(buf))
        except Exception:
            pass
        try:
            ser.close()
        except Exception:
            pass
        try:
            mon.close()
        except Exception:
            pass
        proc.terminate()
        try:
            proc.wait(timeout=8)
        except Exception:
            proc.kill()

    print("RESULT: %s (%d pass, %d fail)"
          % ("OK" if nfail == 0 else "FAIL", npass, nfail))
    return 0 if nfail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
