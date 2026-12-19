#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
给 vendored KerneTile 源码打 NexOS 移植补丁。

补丁内容（全部可逆，记录在 third_party/kernetile/PATCHES.md）：
  P1  cpu_rasterizer.cpp 的 3 处线程池条件编译 guard 增加 NEXOS_KT_NO_THREADS 分支，
      使其在 NexOS 上走已存在的串行回退循环（源码原本为 __EMSCRIPTEN__ 准备的路径）。
  P2  同一文件的 <condition_variable>/<mutex>/<thread> 三个 include 跟随 P1 关闭，
      否则 freestanding 下无法编译。
  P3  全部 thread_local 换成 KT_THREAD_LOCAL 宏（NexOS 下展开为 static）。
      理由：内核未建立 TLS（%fs 基址未设），thread_local 会访问未初始化段寄存器。
      串行执行下 static 与 thread_local 语义等价。

用法： python tools/patch_kernetile.py [--check]
"""
import io
import os
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
KT = os.path.join(ROOT, "third_party", "kernetile")

TARGETS = [
    os.path.join(KT, "src", "cpu", "cpu_rasterizer.cpp"),
    os.path.join(KT, "src", "fx", "dual_kawase_blur.cpp"),
]

# P1: 线程池 guard
GUARD_OLD = "#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)"
GUARD_NEW = ("#if (!defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)) \\\n"
             "    && !defined(NEXOS_KT_NO_THREADS)")

GUARD2_OLD = "#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)"
GUARD2_NEW = ("#if (defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)) \\\n"
              "    || defined(NEXOS_KT_NO_THREADS)")

# P2: 线程相关 include
INC_OLD = "#include <condition_variable>\n#include <mutex>\n#include <thread>\n"
INC_NEW = ("#if !defined(NEXOS_KT_NO_THREADS)\n"
           "#include <condition_variable>\n"
           "#include <mutex>\n"
           "#include <thread>\n"
           "#endif\n")

# P3: thread_local
TL_OLD = "thread_local "
TL_NEW = "KT_THREAD_LOCAL "


def patch_file(path, check_only=False):
    with io.open(path, "r", encoding="utf-8", errors="surrogateescape") as f:
        src = f.read()

    counts = {"P1_guard": 0, "P1b_guard": 0, "P2_inc": 0, "P3_tl": 0}
    already = 0

    if GUARD_NEW.split("\n")[0] in src or "NEXOS_KT_NO_THREADS" in src:
        already += 1

    # P1
    if GUARD_OLD in src:
        counts["P1_guard"] = src.count(GUARD_OLD)
        if not check_only:
            src = src.replace(GUARD_OLD, GUARD_NEW)
    # P1b (render 内部两处)
    if GUARD2_OLD in src:
        counts["P1b_guard"] = src.count(GUARD2_OLD)
        if not check_only:
            src = src.replace(GUARD2_OLD, GUARD2_NEW)
    # P2
    if INC_OLD in src:
        counts["P2_inc"] = 1
        if not check_only:
            src = src.replace(INC_OLD, INC_NEW)
    # P3
    n_tl = src.count(TL_OLD)
    if n_tl:
        counts["P3_tl"] = n_tl
        if not check_only:
            src = src.replace(TL_OLD, TL_NEW)

    if not check_only and any(counts.values()):
        with io.open(path, "w", encoding="utf-8", errors="surrogateescape") as f:
            f.write(src)

    return counts, already


def main():
    check_only = "--check" in sys.argv
    total = {}
    for t in TARGETS:
        if not os.path.exists(t):
            print("MISSING", t)
            return 2
        c, already = patch_file(t, check_only)
        rel = os.path.relpath(t, ROOT).replace("\\", "/")
        print("%-58s %s%s" % (rel, c, "  (已打过补丁)" if already else ""))
        for k, v in c.items():
            total[k] = total.get(k, 0) + v

    print("---- 合计 ----")
    for k in ("P1_guard", "P1b_guard", "P2_inc", "P3_tl"):
        print("  %-12s %d" % (k, total.get(k, 0)))
    if check_only:
        print("（--check 模式，未写入）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
