#!/usr/bin/env python3
"""KTUI L9 桌面主体渲染树端到端自测（M-071）。

在 QEMU headless 里启动镜像，登录 64 位 shell 后：
  1. `ktui desktop-selftest` —— 全屏桌面树脏瓦片、点击局部重绘、backbuffer 局部刷
  2. `ktui desktop-status`   —— 状态回读
  3. `ktui desktop-demo`     —— 绑定全屏桌面到帧泵（L8 输入自动跟随）

核心判据：frame2 dirty=0（图元不变零重绘）、frame3 dirty 远小于 3072、
backbuffer 脏区外哨兵色未被触碰（真局部重绘，不是整屏拷贝）。

用法：python tools/test_ktui_desktop.py [镜像路径]   默认 build/os_v2.img
"""
import os
import re
import sys
import time
import socket
import subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
WORK = "build/ktuidesk.img"
LOG = "build/serial_ktuidesk.log"
PORT = 4487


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


def main():
    if not os.path.exists(IMG):
        print(f"FAIL: {IMG} not found -- build it first")
        return 1
    subprocess.run(["cp", IMG, WORK], check=True)
    if os.path.exists(LOG):
        os.remove(LOG)

    errf = open("build/qemu_ktuidesk.err", "wb")
    qemu = subprocess.Popen([
        "qemu-system-x86_64",
        "-drive", f"format=raw,file={WORK}",
        "-m", "128M", "-vga", "none", "-display", "none", "-no-reboot",
        "-monitor", f"tcp:127.0.0.1:{PORT},server,nowait",
        "-chardev", f"file,id=ser,path={LOG}",
        "-serial", "chardev:ser",
    ], stdout=errf, stderr=errf)

    try:
        mon = wait_sock(PORT)
        mon.settimeout(3.0)
        try:
            mon.recv(65536)
        except Exception:
            pass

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

        mon.sendall(b"sendkey ret\n")
        time.sleep(1.0)

        print("[*] ktui desktop-selftest")
        type_line(mon, "ktui desktop-selftest")
        wait_for("[KTUI-DESKTOP] selftest ", 60)
        time.sleep(1.5)

        print("[*] ktui desktop-status / desktop-demo")
        type_line(mon, "ktui desktop-status")
        time.sleep(0.5)
        type_line(mon, "ktui desktop-demo")
        wait_for("[KTUI-DESKTOP] demo bound", 30)
        time.sleep(1.0)
        type_line(mon, "ktui desktop-status")
        time.sleep(0.8)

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
        print("FAIL: no serial log produced")
        return 1
    log = log_data()

    print("\n================ KTUI-DESKTOP 日志片段 ================")
    for line in log.splitlines():
        if "[KTUI-DESKTOP]" in line or "dirty =" in line or "blit tiles" in line \
           or "[FAIL]" in line or "[ok]" in line:
            print("  " + line)
    print("=======================================================\n")

    ok = True

    def need(sub, why):
        nonlocal ok
        hit = sub in log
        print(f"  [{'ok' if hit else 'MISS'}] present: {sub!r}  ({why})")
        if not hit:
            ok = False

    def forbid(sub, why):
        nonlocal ok
        hit = sub in log
        print(f"  [{'ok' if not hit else 'HIT '}] absent : {sub!r}  ({why})")
        if hit:
            ok = False

    need("kmain64 entered", "64 位内核启动")
    need("[K64-LOGIN] OK user=root", "shell 可达")
    need("[KTUI-DESKTOP] L9 selftest", "L9 自测入口跑到")
    need("[KTUI-DESKTOP] demo bound", "全屏桌面绑定成功")
    forbid("HALT", "内核不得硬停")
    forbid("[FAIL]", "内核侧任何一条 check 都不得失败")

    m = re.search(r"\[KTUI-DESKTOP\] selftest (\d+) passed, (\d+) failed", log)
    if m:
        p, f = int(m.group(1)), int(m.group(2))
        print(f"  [ok] selftest summary: {p} passed, {f} failed")
        if f != 0 or p == 0:
            ok = False
    else:
        print("  [MISS] 无法解析 [KTUI-DESKTOP] selftest 汇总行")
        ok = False

    m = re.search(r"frame2 dirty = (\d+)", log)
    if m and int(m.group(1)) == 0:
        print("  [ok] frame2 dirty=0: unchanged desktop -> zero repaint")
    else:
        print("  [MISS] frame2 不是零脏瓦片")
        ok = False

    m = re.search(r"frame3 dirty = (\d+) of 3072", log)
    if m and 0 < int(m.group(1)) < 3072:
        print(f"  [ok] frame3 dirty={m.group(1)}: local repaint after one toggle")
    else:
        print("  [MISS] frame3 脏瓦片不是局部值")
        ok = False

    m = re.search(r"blit tiles = (\d+) bbox=(\d+),(\d+) (\d+)x(\d+)", log)
    if m:
        n, bw = int(m.group(1)), int(m.group(4))
        print(f"  [ok] blit tiles={n} bbox={m.group(2)},{m.group(3)} {bw}x{m.group(5)}")
        if not (0 < n < 3072 and 0 < bw < 1024):
            ok = False
    else:
        print("  [MISS] 无法解析 blit tiles / bbox")
        ok = False

    # selftest 结束会 unbind，所以有两条 status；只断言最后一条（demo 后）。
    st = re.findall(r"\[KTUI-DESKTOP\] active=(\d+) last_dirty=(\d+) "
                    r"clicks=(\d+) view=(\d+) built=(\d+)", log)
    if st and int(st[-1][0]) == 1 and int(st[-1][3]) > 0:
        print(f"  [ok] desktop bound: view={st[-1][3]} last_dirty={st[-1][1]}")
    else:
        print("  [MISS] desktop-status 未显示已绑定")
        ok = False

    print("\nRESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
