#!/bin/sh
# =====================================================================
#  syntax_check_payloads.sh - host-side compile gate for ring-3 payloads
# ---------------------------------------------------------------------
#  Fast (-fsyntax-only, no link, no image): catches the mistakes that
#  otherwise only show up as a broken `make` several minutes later, e.g.
#  a payload calling a helper nexgfx.h never declared (wifi_set did
#  exactly that) or a C90 implicit declaration under GCC 14.
#
#  Uses the SAME flags as $(MON_CFLAGS64) in the Makefile so a clean run
#  here means the payload compiles in the real build.
#
#  Run from the repo root on any gcc host:
#      sh tools/pkg/syntax_check_payloads.sh
#  From Windows through the build WSL (host Git Bash has no gcc):
#      MSYS_NO_PATHCONV=1 wsl -d kali-restored -- \
#          bash /mnt/e/NexOS/NexOS/tools/pkg/syntax_check_payloads.sh
# =====================================================================
set -e
cd "$(dirname "$0")/../.." || exit 1

CFLAGS="-x c -m64 -ffreestanding -fno-pic -fno-pie \
        -fno-stack-protector -fno-asynchronous-unwind-tables \
        -fno-builtin -mcmodel=large -O2 -Wall -Wextra \
        -I packages/payload_common"

APPS="settings desktop wifi calc notepad files monitor about hello2"

fail=0
for a in $APPS; do
    src=packages/apps/$a/payload/$a.c
    [ -f "$src" ] || src=$(echo packages/apps/*/payload/$a.c | tr ' ' '\n' | head -1)
    if [ ! -f "$src" ]; then
        echo "SKIP  $a (no payload source)"
        continue
    fi
    if gcc $CFLAGS -fsyntax-only "$src" 2>/tmp/payload_syntax.err; then
        echo "OK    $a"
    else
        fail=1
        echo "FAIL  $a"
        sed 's/^/      /' /tmp/payload_syntax.err
    fi
done

if [ "$fail" = 0 ]; then
    echo "PAYLOAD SYNTAX PASS ($(echo $APPS | wc -w) sources)"
else
    echo "PAYLOAD SYNTAX FAIL"
fi
exit $fail
