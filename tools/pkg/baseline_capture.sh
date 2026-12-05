#!/bin/bash
# =====================================================================
#  baseline_capture.sh -- freeze the "before package refactor" facts
# ---------------------------------------------------------------------
#  Usage:  bash tools/pkg/baseline_capture.sh
#  Output: build/pkg_baseline_<YYYYmmdd_HHMMSS>.txt
#
#  Collects the P0 baseline defined in docs/PACKAGE_REFACTOR_PLAN.md
#  section 4 (P0): build artefact sizes, image-fit numbers, the managed
#  app inventory, desktop FPS from the most recent serial log, and the
#  packages/ tree inventory.  READ-ONLY: never writes build/os_v2.img,
#  never runs QEMU, never touches shared build/ artefacts, so it is
#  safe to run while another session owns the build slot (M-014).
# =====================================================================
set -u
cd "$(dirname "$0")/../.." || exit 1

OUT="build/pkg_baseline_$(date +%Y%m%d_%H%M%S).txt"
mkdir -p build

{
  echo "# NexOS package-refactor baseline"
  echo "captured: $(date '+%Y-%m-%d %H:%M:%S %z')"
  echo

  echo "## git"
  git rev-parse HEAD 2>/dev/null || echo "(no git)"
  git log --oneline -1 2>/dev/null
  echo "dirty tracked files: $(git status --porcelain | grep -c '^ *[MD]' || true)"
  echo

  echo "## build artefacts"
  for f in build/kernel64.bin build/gui64.o build/sfs.img build/os_v2.img; do
    if [ -f "$f" ]; then
      printf '%-22s %12s bytes  sha256=%s\n' "$f" "$(stat -c%s "$f")" \
        "$(sha256sum "$f" | cut -c1-16)"
    else
      printf '%-22s %s\n' "$f" "(absent)"
    fi
  done
  echo

  echo "## k64 fit (tools/verify/check_k64_fit.sh, read-only)"
  bash tools/verify/check_k64_fit.sh 2>&1 || echo "(fit check failed)"
  echo

  echo "## managed app inventory (sfs_files)"
  n=0
  for f in sfs_files/*.mex; do
    [ -f "$f" ] || continue
    printf '  %-18s %8s bytes\n' "$(basename "$f")" "$(stat -c%s "$f")"
    n=$((n + 1))
  done
  echo "  total .mex: $n"
  echo

  echo "## apps.man entries (kind|name|mex|colour|letter|desc)"
  grep -v -e '^#' -e '^[[:space:]]*$' sfs_files/apps.man 2>/dev/null | head -40
  echo

  echo "## desktop fps (latest build/qemu_serial*.log, if any)"
  latest_log=$(ls -1t build/qemu_serial*.log 2>/dev/null | head -1)
  if [ -n "${latest_log:-}" ] && [ -f "$latest_log" ]; then
    echo "source: $latest_log"
    grep -E '\[FPS\]|\[PERF' "$latest_log" | tail -8
  else
    echo "(no serial log found)"
  fi
  echo

  echo "## packages tree"
  if command -v python3 >/dev/null 2>&1; then
    python3 tools/pkg/lint_manifests.py 2>&1
  else
    echo "(python3 not available)"
  fi
} > "$OUT" 2>&1

echo "baseline written: $OUT"
