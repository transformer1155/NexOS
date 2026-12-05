#!/usr/bin/env bash
# Host-side gate for the D0 cooperative PE fiber (compat_pe_start/_tick/
# _resume/_finish).  Runs in ~1 s, no QEMU, no image build.
#
# Why it exists: the fiber is setjmp/longjmp over a hand-built stack.  That
# code compiles and links whether or not it works, and the only other way to
# exercise it is through the GUI, which is slow and mouse-dependent.  This
# test pins the semantics: suspension count, resume point, exit code across
# the naked trampoline, the fault path, and the no-suspension case.
#
#   ./tools/verify/test_pe_fiber_host.sh
set -e
cd "$(dirname "$0")/../.."

OUT="${TMPDIR:-/tmp}/pe_fiber_test"
g++ -std=c++17 -O1 -g -fpermissive \
    -fno-optimize-sibling-calls -fno-stack-protector -no-pie \
    -o "$OUT" \
    tools/verify/host_pe_fiber_test.cpp nexos_compat.cpp nexos_compat_asm.cpp \
    -I.
"$OUT"
