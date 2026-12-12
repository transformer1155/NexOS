#!/usr/bin/env python3
# =====================================================================
#  lint_manifests.py - validate the packages/ source tree (P0 gate)
# ---------------------------------------------------------------------
#  Checks every packages/**/manifest.json against the rules frozen in
#  docs/PACKAGE_REFACTOR_PLAN.md and packages/README.md:
#    * required fields, id / version / entry patterns
#    * capability names against the fixed whitelist (= NEX_CAP_* set)
#    * runtime vs entry suffix consistency
#    * window constraints (max 0 only for services, service has no desktop)
#    * requires: referenced ids must exist in the tree or index
#    * packages/index.json paths must all exist, every dir must be listed
#    * dir name must match the id's last label
#    * warn (not fail): signature.json missing - the SOURCE TREE is not a
#      distribution artifact; the packed .nexbundle must be signed (D-09).
#
#  Exit 0 = clean (warnings allowed), exit 1 = errors.
#  Pure python3, no third-party deps, works on the WSL build host.
# =====================================================================
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PKG_ROOT = os.path.join(ROOT, "packages")
SCHEMA_PATH = os.path.join(PKG_ROOT, "schema", "package.v1.schema.json")
INDEX_PATH = os.path.join(PKG_ROOT, "index.json")

ID_RE = re.compile(r"^nexos\.(base|app|drv)\.[a-z0-9][a-z0-9_-]{1,47}$")
VER_RE = re.compile(r"^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$")
ENTRY_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9/._-]*$")
LABEL_RE = re.compile(r"^[a-z0-9][a-z0-9._-]{2,63}$")
RANGE_RE = re.compile(r"^>=?[0-9]+\.[0-9]+(\.[0-9]+)?$")

CAPS = {
    "GUI_WINDOW", "FS_READ", "FS_WRITE", "FS_LIST", "FS_MKDIR", "FS_REMOVE",
    "NET_HTTP", "NET_TCP", "NET_UDP", "AUDIO_PLAY", "IPC_SHM",
    "PKG_LIST", "PKG_LAUNCH", "PKG_INSTALL", "PKG_REMOVE", "EV_INPUT",
    "VM_GUEST",  # NEX_CAP_VM_GUEST: may boot the Linux guest (one-shot,
                 # blocks the machine and takes the screen)
    "SHELL",   # NEX_CAP_SHELL: the ring-3 desktop owns the root surface
}
RUNTIMES = {"managed", "native", "service"}
RUNTIME_SUFFIX = {
    "managed": (".mex",),
    "native": (".drv", ".elf", ".bin"),
    "service": (".mex", ".drv", ".elf", ".bin"),
}

errors = []
warnings = []
packages = {}   # rel dir -> manifest dict


def err(msg):
    errors.append(msg)


def warn(msg):
    warnings.append(msg)


def load_json(path, what):
    try:
        with open(path, "r", encoding="utf-8") as f:
            return json.load(f)
    except FileNotFoundError:
        err("%s: 不存在" % what)
    except json.JSONDecodeError as ex:
        err("%s: JSON 解析失败: %s" % (what, ex))
    return None


def check_manifest(rel, m):
    where = "packages/%s/manifest.json" % rel
    if not isinstance(m, dict):
        err("%s: 顶层必须是 JSON 对象" % where)
        return

    # --- required scalars ---------------------------------------------
    pid = m.get("id")
    if not isinstance(pid, str) or not ID_RE.match(pid):
        err("%s: id %r 不合法（要求 nexos.<base|app|drv>.<label>）" % (where, pid))
    label_ok = isinstance(pid, str) and pid.split(".")[-1] == rel.split("/")[-1]
    if not label_ok:
        err("%s: id 最后一段必须等于目录名 %r" % (where, rel.split("/")[-1]))

    for key in ("name", "version"):
        v = m.get(key)
        if not isinstance(v, str) or not v:
            err("%s: %s 缺失或为空" % (where, key))
    ver = m.get("version")
    if isinstance(ver, str) and not VER_RE.match(ver):
        err("%s: version %r 必须是 MAJOR.MINOR.PATCH" % (where, ver))

    if m.get("abi") != 1:
        err("%s: abi 必须是 1（当前只有 v1）" % where)

    runtime = m.get("runtime")
    if runtime not in RUNTIMES:
        err("%s: runtime %r 必须是 %s" % (where, runtime, sorted(RUNTIMES)))
        runtime = "managed"

    # --- entry ---------------------------------------------------------
    entry = m.get("entry")
    if not isinstance(entry, str) or not ENTRY_RE.match(entry) or ".." in entry:
        err("%s: entry %r 路径不合法" % (where, entry))
    else:
        suf = RUNTIME_SUFFIX[runtime]
        if not entry.endswith(suf):
            err("%s: runtime=%s 的 entry 必须以 %s 结尾（实际 %r）"
                % (where, runtime, "/".join(suf), entry))
        src = os.path.join(PKG_ROOT, rel, entry)
        if not os.path.exists(src):
            warn("%s: entry 指向的 %s 还不存在（P0 骨架允许，P3 起为错误）" % (where, entry))

    # --- provides / requires --------------------------------------------
    provides = m.get("provides")
    if not isinstance(provides, list) or not provides:
        err("%s: provides 必须是非空数组" % where)
    else:
        for p in provides:
            if not isinstance(p, str) or not LABEL_RE.fullmatch(p):
                err("%s: provides 项 %r 不合法" % (where, p))

    reqs = m.get("requires")
    if not isinstance(reqs, list):
        err("%s: requires 必须是数组（可为空）" % where)
    else:
        for r in reqs:
            if not isinstance(r, dict) or "id" not in r or "range" not in r:
                err("%s: requires 项必须是 {id, range}" % where)
                continue
            if not isinstance(r["id"], str) or not ID_RE.match(r["id"]):
                err("%s: requires.id %r 不合法" % (where, r["id"]))
            if not isinstance(r["range"], str) or not RANGE_RE.match(r["range"]):
                err("%s: requires.range %r 必须是 >=X.Y[.Z]" % (where, r.get("range")))

    # --- capabilities ----------------------------------------------------
    caps = m.get("capabilities")
    if not isinstance(caps, list) or not caps:
        # 空能力数组必须显式写出来（显式声明优于默认放行），但不允许缺字段
        err("%s: capabilities 缺失（空数组也要显式声明）" % where)
        caps = []
    for c in caps:
        if c not in CAPS:
            err("%s: 未知能力 %r（白名单见 schema）" % (where, c))
    if "GUI_WINDOW" in caps and (m.get("window") or {}).get("max", 0) == 0:
        err("%s: 申请了 GUI_WINDOW 但 window.max=0" % where)
    if "GUI_WINDOW" not in caps and "EV_INPUT" in caps:
        warn("%s: 申请了 EV_INPUT 但没有 GUI_WINDOW（输入事件跟窗口走）" % where)

    # --- window / desktop / sandbox ---------------------------------------
    win = m.get("window")
    if win is not None:
        if not isinstance(win, dict):
            err("%s: window 必须是对象" % where)
        else:
            mx = win.get("max")
            if not isinstance(mx, int) or not (0 <= mx <= 16):
                err("%s: window.max 必须是 0..16" % where)
            dflt = win.get("default")
            zero_ok = (mx == 0)
            if not isinstance(dflt, list) or len(dflt) != 2 or \
                    not all(isinstance(v, int) and
                            ((zero_ok and v == 0) or (1 <= v <= 4096))
                            for v in dflt):
                err("%s: window.default 必须是 [w, h]（service 关窗时允许 [0, 0]）" % where)
            if runtime == "service" and mx not in (0, None):
                err("%s: service 不应有窗口（window.max=%r）" % (where, mx))

    desk = m.get("desktop") or {}
    if runtime == "service" and not desk.get("no_display"):
        warn("%s: service 建议显式 desktop.no_display=true" % where)

    sb = m.get("sandbox")
    if not isinstance(sb, dict):
        err("%s: sandbox 缺失" % where)
    else:
        if sb.get("address_space") != "process":
            err("%s: sandbox.address_space 必须是 \"process\"（D-07）" % where)
        hb = sb.get("heap_mb")
        if not isinstance(hb, int) or not (1 <= hb <= 256):
            err("%s: sandbox.heap_mb 必须是 1..256" % where)
        if not isinstance(sb.get("network"), bool):
            err("%s: sandbox.network 必须是 bool" % where)
        if "NET_HTTP" in caps or "NET_TCP" in caps or "NET_UDP" in caps:
            if not sb.get("network"):
                err("%s: 申请了网络能力但 sandbox.network=false" % where)

    # --- signature (source tree: warn only; packed bundle: fatal) ----------
    sig = os.path.join(PKG_ROOT, rel, "signature.json")
    if not os.path.exists(sig):
        warn("%s: 未签名（源树允许；打成 .nexbundle 时必须用开发私钥签，D-09）" % where)


def main():
    schema = load_json(SCHEMA_PATH, "packages/schema/package.v1.schema.json")
    if schema is not None:
        if schema.get("$id") is None:
            err("schema: 缺少 $id")
        if schema.get("type") != "object":
            err("schema: 顶层 type 必须是 object")

    index = load_json(INDEX_PATH, "packages/index.json")
    listed = []
    if isinstance(index, dict):
        if index.get("schema_version") != 1:
            err("index: schema_version 必须是 1")
        for item in index.get("packages", []):
            if isinstance(item, str):
                listed.append(item)
            elif isinstance(item, dict) and isinstance(item.get("path"), str):
                listed.append(item["path"])
            else:
                err("index: packages 项必须是字符串或 {path, boot}")
    else:
        err("index: 无法读取，跳过一致性检查")

    # walk the tree
    for dirpath, dirnames, filenames in os.walk(PKG_ROOT):
        dirnames[:] = [d for d in sorted(dirnames)
                       if d not in ("schema", ".git", "__pycache__")]
        if "manifest.json" not in filenames:
            continue
        rel = os.path.relpath(dirpath, PKG_ROOT).replace(os.sep, "/")
        m = load_json(os.path.join(dirpath, "manifest.json"),
                      "packages/%s/manifest.json" % rel)
        if m is not None:
            packages[rel] = m
            check_manifest(rel, m)

    if not packages:
        err("packages/ 下没有找到任何 manifest.json")

    # tree <-> index consistency
    for rel in listed:
        if rel not in packages:
            err("index: 列出了 packages/%s 但该目录没有 manifest.json" % rel)
    for rel in sorted(packages):
        if rel not in listed:
            err("index: packages/%s 存在但未列入 index.json" % rel)

    # requires must resolve inside the tree (P0: no remote repos yet)
    all_ids = {m.get("id") for m in packages.values()}
    for rel, m in packages.items():
        for r in (m.get("requires") or []):
            if isinstance(r, dict) and r.get("id") and r["id"] not in all_ids:
                err("packages/%s: requires %r 在包树中不存在（P0 只允许树内依赖）"
                    % (rel, r["id"]))

    # ---- report -------------------------------------------------------
    print("== packages lint ==")
    print("包数量: %d（boot 集 %d）" % (
        len(packages),
        sum(1 for item in (index or {}).get("packages", [])
            if isinstance(item, dict) and item.get("boot"))))
    for rel in sorted(packages):
        m = packages[rel]
        print("  %-22s %-20s %-8s caps=%d" % (
            rel, m.get("id", "?"), m.get("version", "?"),
            len(m.get("capabilities", []))))
    for w in warnings:
        print("WARN  %s" % w)
    for e in errors:
        print("ERROR %s" % e)
    print("结果: %d error, %d warning" % (len(errors), len(warnings)))
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
