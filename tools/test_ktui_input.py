#!/usr/bin/env python3
"""KTUI L8 输入路由端到端自测（M-070）。

在 QEMU headless 里启动 build/os_v2.img，登录 64 位 shell 后：
  1. `ktui input-selftest`  —— 直接验证路由语义（命中、焦点、捕获、取消）
  2. `ktui input-demo`      —— 把一棵控件树绑到 (100,100,240,260)
  3. `pkgs click 108 116`   —— 走真实 winsrv_mouse_button() 点 Button
  4. `pkgs click 108 244` + `pkgs key A` —— 点 TextBox 后键入
  5. `ktui input-status`    —— 读回控件状态与路由计数

断言串口日志；镜像先复制一份再跑（内核启动会写 LBA 1500，不能脏交付镜像）。

用法：python tools/test_ktui_input.py [镜像路径]   默认 build/os_v2.img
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
WORK = "build/ktuiinput.img"
LOG = "build/serial_ktuiinput.log"
PORT = 4486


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

    errf = open("build/qemu_ktuiinput.err", "wb")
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

        print("[*] ktui input-selftest")
        type_line(mon, "ktui input-selftest")
        wait_for("[KTUI-INPUT] selftest ", 45)
        time.sleep(1.5)

        print("[*] ktui input-demo (bind 100,100 240x260)")
        type_line(mon, "ktui input-demo")
        wait_for("[KTUI-INPUT] demo bound", 30)
        time.sleep(0.8)

        print("[*] winsrv path: pkgs click / pkgs key")
        for cmd in ("pkgs click 108 116",
                    "pkgs click 108 151",
                    "pkgs click 108 180",
                    "pkgs click 108 244",
                    "pkgs key A"):
            type_line(mon, cmd)
            time.sleep(0.3)

        time.sleep(1.0)
        print("[*] ktui input-status")
        type_line(mon, "ktui input-status")
        wait_for("[KTUI-INPUT] demo: clicks=", 20)
        time.sleep(1.0)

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

    print("\n================ KTUI-INPUT 日志片段 ================")
    for line in log.splitlines():
        if "[KTUI-INPUT]" in line or "[FAIL]" in line or "pkgs click:" in line \
           or "pkgs key:" in line:
            print("  " + line)
    print("=====================================================\n")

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
    need("[KTUI-INPUT] L8 routing selftest", "L8 自测入口跑到")
    need("[KTUI-INPUT] demo bound at 100,100 240x260", "demo 绑定成功")
    # pkgs 的回显走文本终端 term.write，不进 COM1 串口；用路由计数断言。
    need("routes=8", "4 次 pkgs click 的按下/抬起都经 winsrv 送达")
    need("keys=1", "字母键经 winsrv 送达并被焦点控件消费")
    need("[KTUI-INPUT] attached=1", "路由层已绑定")
    need("[KTUI-INPUT] demo: clicks=", "状态回读可达")

    forbid("HALT", "内核不得硬停")
    forbid("[FAIL]", "内核侧任何一条 check 都不得失败")

    m = re.search(r"\[KTUI-INPUT\] selftest (\d+) passed, (\d+) failed", log)
    if m:
        p, f = int(m.group(1)), int(m.group(2))
        print(f"  [ok] selftest summary: {p} passed, {f} failed")
        if f != 0 or p == 0:
            ok = False
    else:
        print("  [MISS] 无法解析 [KTUI-INPUT] selftest 汇总行")
        ok = False

    # winsrv 路径的状态断言：Button 点击 1 次，Checkbox/Toggle 翻转，TextBox 收到 A
    m = re.search(r"\[KTUI-INPUT\] demo: clicks=(\d+) checkbox=(\d+) "
                  r"toggle=(\d+) slider=(\d+) text=(\S*)", log)
    if m:
        clicks, cb, tog, text = int(m.group(1)), int(m.group(2)), \
                                int(m.group(3)), m.group(5)
        print(f"  [ok] winsrv state: clicks={clicks} checkbox={cb} "
              f"toggle={tog} text={text!r}")
        if clicks < 1 or cb != 1 or tog != 1 or text != "A":
            ok = False
            print("  [MISS] winsrv routing state mismatch")
    else:
        print("  [MISS] 无法解析 [KTUI-INPUT] demo 状态行")
        ok = False

    print("\nRESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
