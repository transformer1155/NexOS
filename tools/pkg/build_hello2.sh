#!/usr/bin/env bash
# =====================================================================
#  build_hello2.sh - compile the hello package's C ring-3 payload
# ---------------------------------------------------------------------
#  Usage:  bash tools/pkg/build_hello2.sh [output-file]
#          (default: sfs_files/hello_win)
#
#  gcc (freestanding, no libc) + the crt0.S entry stub -> static ELF at
#  the user window base -> flat binary (same steps as the BADPTR64
#  pattern rule).  The gate/numbers are Stage 22 assets; this script
#  only builds OUR payload.  Fold into the Makefile when the Stage 22
#  session acks (M-021/M-023).
# =====================================================================
set -eu
cd "$(dirname "$0")/../.." || exit 1

SRC="packages/apps/hello/payload/hello2.c"
CRT="packages/apps/hello/payload/crt0.S"
OUT="${1:-sfs_files/hello_win}"
STAGE="$(mktemp -d /tmp/pkg_hello2XXXXXX)"
trap 'rm -rf "$STAGE"' EXIT

nasm -f elf64 "$CRT" -o "$STAGE/crt0.o"
gcc -m64 -ffreestanding -fno-pic -fno-pie -fno-stack-protector \
    -fno-asynchronous-unwind-tables -fno-builtin -mcmodel=large \
    -O2 -Wall -Wextra \
    -c "$SRC" -o "$STAGE/hello2.o"
ld -m elf_x86_64 -static -nostdlib -Ttext=0x8000000000 \
   -o "$STAGE/hello2.elf" "$STAGE/crt0.o" "$STAGE/hello2.o"
objcopy -O binary "$STAGE/hello2.elf" "$OUT"

bytes=$(stat -c%s "$OUT")
echo "built $OUT ($bytes bytes)"
# _start must be the first byte: c0 44 (call rel32).  A mis-link would
# make probe64 execute garbage.
if [ "$(od -An -tx1 -N2 "$OUT" | tr -d ' ')" != "e844" ] &&
   [ "$(od -An -tx1 -N1 "$OUT" | tr -d ' ')" != "e8" ]; then
    echo "ERROR: entry not at offset 0 (first bytes not 'call')" >&2
    exit 1
fi
