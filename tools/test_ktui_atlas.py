#!/usr/bin/env python3
"""KTUI M-072 字形 IsGlyph atlas 端到端验收（tools/test_ktui_atlas.py）。

在 QEMU headless 里启动 build/os_v2.img，登录 64 位 shell 后跑
`ktui comp-selftest`（其尾部含 M-072 atlas section，见 .attic64/ktui_compositor.cpp），
然后按串口日志断言：

  (a) R8 atlas 打包 12 个字形串无重叠，UV 可回读且复请求稳定
      （DirtyTracker 对 80B 图元整哈希，UV 逐帧稳定是零脏瓦片的前提）。
  (b) 文字帧脏瓦片与纯图形帧同模型：
      frame1 = 图元矩形覆盖的瓦片数（文字帧 == 等几何矩形帧）、
      frame2 = 0（静态文字零重绘）、
      frame3（换单个字形）= 新旧矩形并集的瓦片数（== 矩形帧同步换矩形的值）。
  (c) 渲染像素与旧直写路径等价：atlas 里的 mask 与同一 ttf_raster_mask 源逐像素
      对比（白墨水，blit 语义参考）。实测 worst_delta=0 —— 逐位一致。
      阈值：>=98% 字形像素 |Δ|<=8；全覆盖像素 |Δ|<=2。
  (d) 清帧补丁删除后无残影：文字 "AAAA" -> "I" 后，旧字形区域必须回到背景色。

用法：python tools/test_ktui_atlas.py [镜像路径]   默认 build/os_v2.img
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
WORK = "build/ktuiatlas.img"
LOG = "build/serial_ktuiatlas.log"
PORT = 4481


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
    if os.path.exists(LOG):
        os.remove(LOG)

    errf = open("build/qemu_ktuiatlas.err", "wb")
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

        print("[*] logged in; running ktui comp-selftest (atlas section)")
        time.sleep(2.0)
        mon.sendall(b"sendkey ret\n")
        time.sleep(1.5)
        type_line(mon, "ktui comp-selftest")
        if not wait_for("[KTUI-COMP] selftest ", 60):
            print("[*] (no [KTUI-COMP] selftest summary yet)")
        time.sleep(2.0)

        print("[*] ktui comp-status (atlas font state)")
        type_line(mon, "ktui comp-status")
        wait_for("[KTUI-COMP] views=", 20)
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

    print("\n================ KTUI-COMP atlas 日志片段 ================")
    for line in log.splitlines():
        if "[KTUI-COMP]" in line or "atlas" in line or "[FAIL]" in line \
           or "[ok]" in line:
            print("  " + line)
    print("==========================================================\n")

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

    # ---- 启动与入口 -----------------------------------------------------------
    need("kmain64 entered", "64 位内核启动")
    need("[K64-LOGIN] OK user=root", "shell 可达")
    need("[KTUI-COMP] atlas selftest (M-072)", "atlas 验收 section 跑到")
    need("atlas font=READY", "ttf_render 经 kern_fs_read 自举成功（真字形路径）")

    # ---- (a) 打包 / UV ---------------------------------------------------------
    need("atlas packed 12 distinct strings", "(a) 12 个字形串打包成功")
    need("atlas slot content rects do not overlap", "(a) 槽内容矩形两两无重叠")
    need("atlas UV identical across re-request", "(a) UV 复请求稳定（DirtyTracker 前提）")

    # ---- (b) 脏瓦片模型 --------------------------------------------------------
    m = re.search(r"atlas frame1 dirty: text=(\d+) rect=(\d+)", log)
    if m and m.group(1) == m.group(2) and int(m.group(1)) > 0:
        print(f"  [ok] frame1 text==rect=={m.group(1)}: 文字帧与纯图形帧同模型")
    else:
        print("  [MISS] frame1 文字帧/矩形帧脏瓦片数不一致或为 0")
        ok = False

    m = re.search(r"atlas frame2 dirty: text=(\d+) rect=(\d+)", log)
    if m and int(m.group(1)) == 0 and int(m.group(2)) == 0:
        print("  [ok] frame2 == 0/0: 静态文字零重绘（UV 稳定端到端）")
    else:
        print("  [MISS] frame2 不是双 0（UV 稳定性被破坏）")
        ok = False

    m = re.search(r"atlas frame3 dirty: text=(\d+) rect=(\d+) expected=(\d+)", log)
    if m and m.group(1) == m.group(2) == m.group(3) and 0 < int(m.group(1)) < 48:
        print(f"  [ok] frame3 text==rect==expected=={m.group(1)}: "
              "单字形变化只标脏新旧矩形并集瓦片")
    else:
        print("  [MISS] frame3 脏瓦片不等于并集期望值")
        ok = False

    # ---- (c) 像素等价 ----------------------------------------------------------
    m = re.search(r"atlas glyph pixels=(\d+) worst_delta=(\d+) over8=(\d+) "
                  r"mean_x100=(\d+)", log)
    if m:
        px, worst, over8, mean = (int(m.group(i)) for i in range(1, 5))
        print(f"  [ok] glyph pixels={px} worst_delta={worst} over8={over8} "
              f"mean_x100={mean}")
        if px < 100:
            ok = False
        if over8 * 50 > px:          # >=98% 的字形像素 |Δ|<=8
            ok = False
    else:
        print("  [MISS] 无法解析 atlas glyph pixels 统计行")
        ok = False
    need("glyph pixels match direct-write reference", "(c) 采样对比通过")
    need("fully-covered glyph pixels match ttf_blit color", "(c) 全覆盖像素 |Δ|<=2")

    # ---- (d) 残影 --------------------------------------------------------------
    need("text swap leaves no ghost pixels", "(d) 换文字后旧字形区域回到背景色")

    # ---- 内核侧汇总 / 红线 -----------------------------------------------------
    need("[KTUI-COMP] selftest ", "自测跑完并打印汇总")
    forbid("HALT", "内核不得硬停")
    forbid("[KT-OOM]", "分配器不得 OOM")
    forbid("[KT-ABI]", "不得触发纯虚调用")
    forbid("[FAIL]", "内核侧任何一条 check 都不得失败")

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
