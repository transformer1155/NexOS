#!/usr/bin/env python3
"""KerneTile CPU 瓦片光栅器端到端自测（M-067）。

在 QEMU headless 里启动 build/os_v2.img，登录 64 位 shell，跑 `kt selftest`，
然后断言串口日志。

内核侧自测（.attic64/kt_glue.cpp::kt64_selftest）做的是：
  帧1  全屏不透明红底 + 居中圆角蓝块  -> 全部瓦片标脏
  帧2  图元完全不变                    -> 脏瓦片必须为 0   <- 移植的核心收益
  帧3  蓝块右移 1px                   -> 只有子集瓦片变脏
  帧4  半透明白压黑底                  -> 验证预乘 alpha 混合

断言（COM1 串口日志）：
  present : kmain64 entered
            [K64-LOGIN] OK user=root
            [KT] selftest:
            frame2 dirty tiles = 0
            [KT] selftest N passed, 0 failed
  absent  : HALT
            [KT-OOM]          (分配器炸了)
            [KT-ABI]          (纯虚调用)
            [FAIL]            (任何一条内核侧 check 失败)

用法：python tools/test_kernetile.py [镜像路径]   默认 build/os_v2.img
"""
import os
import sys
import socket
import time
import subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)

IMG = sys.argv[1] if len(sys.argv) > 1 else "build/os_v2.img"
WORK = "build/ktuicomp.img"
LOG = "build/serial_ktuicomp.log"
PORT = 4482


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
    # 复制一份再跑：内核每次启动会往 LBA 1500 写引导标记，直接跑交付镜像会改 sha
    subprocess.run(["cp", IMG, WORK], check=True)
    for f in (LOG,):
        if os.path.exists(f):
            os.remove(f)

    errf = open("build/qemu_ktuicomp.err", "wb")
    qemu = subprocess.Popen([
        "qemu-system-x86_64",
        "-drive", f"format=raw,file={WORK}",
        "-m", "128M",
        "-vga", "none",
        "-display", "none",
        "-no-reboot",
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

        print("[*] logged in; running ktui comp-status")
        time.sleep(2.0)
        mon.sendall(b"sendkey ret\n")
        time.sleep(1.5)
        type_line(mon, "ktui comp-status")
        wait_for("[KTUI-COMP] views=", 20)
        time.sleep(1.0)

        print("[*] ktui comp-selftest")
        type_line(mon, "ktui comp-selftest")
        if not wait_for("[KTUI-COMP] selftest ", 45):
            print("[*] (no [KTUI-COMP] selftest summary yet)")
        time.sleep(2.0)

        print("[*] ktui comp-demo (attach overlay view)")
        type_line(mon, "ktui comp-demo")
        wait_for("[KTUI-COMP] demo attached", 30)
        time.sleep(1.0)
        type_line(mon, "ktui comp-status")
        wait_for("[KTUI-COMP] views=2", 20)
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

    print("\n================ KT 日志片段 ================")
    for line in log.splitlines():
        if "[KTUI-COMP]" in line or "[FAIL]" in line or "dirty tiles" in line or \
           "non-background" in line or "[ok]" in line:
            print("  " + line)
    print("=============================================\n")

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
    need("[KTUI-COMP] L7 compositor selftest", "L7 合成器自测入口跑到")
    need("frame2 dirty tiles = 0", "图元不变时零脏瓦片（核心收益）")
    need("[KTUI-COMP] selftest ", "自测跑完并打印汇总")
    need("[KTUI-COMP] demo attached", "overlay demo view 建立成功")
    need("[KTUI-COMP] views=2", "demo view 出现在状态里")

    forbid("HALT", "内核不得硬停")
    forbid("[KT-OOM]", "分配器不得 OOM")
    forbid("[KT-ABI]", "不得触发纯虚调用")
    forbid("[FAIL]", "内核侧任何一条 check 都不得失败")

    # 汇总行必须是 "N passed, 0 failed"
    import re
    m = re.search(r"\[KTUI-COMP\] selftest (\d+) passed, (\d+) failed", log)
    if m:
        p, f = int(m.group(1)), int(m.group(2))
        print(f"  [ok] summary: {p} passed, {f} failed")
        if f != 0 or p == 0:
            ok = False
    else:
        print("  [MISS] 无法解析 [KTUI-COMP] selftest 汇总行")
        ok = False

    print("\nRESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
