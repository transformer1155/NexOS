#!/usr/bin/env bash
# =====================================================================
#  build_hello_ring3.sh - assemble the nexos.app.hello ring-3 payload
# ---------------------------------------------------------------------
#  Usage:  bash tools/pkg/build_hello_ring3.sh [output-file]
#          (default: sfs_files/hello_ring3)
#
#  Same toolchain steps as the Makefile's BADPTR64 pattern rule
#  (nasm -f elf64 -> ld -static -Ttext=0x8000000000 -> objcopy -O
#  binary).  It exists as a SCRIPT, not a Makefile rule, because the
#  Makefile is currently owned by the Stage 22 ring3 session
#  (channel M-014/M-016); once they ack, the rule can be folded in as
#      $(SFS_DIR)/hello_ring3: packages/apps/hello/ring3/hello.S | $(SFS_DIR)
#  with the same three commands.
# =====================================================================
set -eu
cd "$(dirname "$0")/../.." || exit 1

SRC="packages/apps/hello/ring3/hello.S"
OUT="${1:-sfs_files/hello_ring3}"
STAGE="$(mktemp -d /tmp/pkg_helloXXXXXX)"
trap 'rm -rf "$STAGE"' EXIT

nasm -f elf64 "$SRC" -o "$STAGE/hello.o"
ld -m elf_x86_64 -static -Ttext=0x8000000000 -o "$STAGE/hello.elf" "$STAGE/hello.o"
objcopy -O binary "$STAGE/hello.elf" "$OUT"

mkdir -p "$(dirname "$OUT")"
bytes=$(stat -c%s "$OUT")
echo "built $OUT ($bytes bytes)"
# Flat blob must start with the first instruction byte of _start; a
# mis-link (entry not at offset 0) would make probe64 execute garbage.
if [ "$bytes" -le 0 ] || [ "$bytes" -gt 65536 ]; then
    echo "ERROR: blob size $bytes out of range" >&2
    exit 1
fi
