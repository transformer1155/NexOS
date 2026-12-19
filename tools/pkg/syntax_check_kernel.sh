#!/bin/sh
# =====================================================================
#  syntax_check_kernel.sh - fast -fsyntax-only gate for the TU's this
#  workstream touches (pkgexec / gui_legacy / kernel64).
# ---------------------------------------------------------------------
#  Why: a full `make build/os_v2.img` costs minutes and needs the WSL
#  toolchain; a signature slip in winsrv (e.g. calling a helper the
#  header never declares, or a name that is extern "C" at one end and
#  anonymous-namespace at the other) is worth catching in seconds.
#
#  Flags are COPIED from the Makefile so "clean here" means "compiles in
#  the real build":
#    pkgexec   -> CXX64FLAGS -I src/pkg -I include -I .
#    gui_legacy-> CXX64FLAGS -Isrc/gui
#    kernel64  -> CXX64FLAGS -Isrc/gui -Idrivers -DSFS_LBA_FROM_MAKEFILE
#
#  From Windows through the build WSL (host Git Bash has no gcc):
#    MSYS_NO_PATHCONV=1 wsl -d kali-restored -- \
#        bash /mnt/e/NexOS/NexOS/tools/pkg/syntax_check_kernel.sh
#  This does NOT replace `make check-k64` (undefined-symbol gate) or the
#  QEMU acceptance suites -- it only rejects compile errors early.
# =====================================================================
set -e
cd "$(dirname "$0")/../.." || exit 1

CXX64="-m64 -mno-red-zone -mcmodel=kernel -ffreestanding -fno-exceptions \
       -fno-rtti -fno-stack-protector -fno-pic -fno-pie -fcf-protection=none \
       -fno-asynchronous-unwind-tables -nostdlib -O2 -fno-strict-aliasing \
       -Wall -Wextra -fpermissive -DMINIOS_HAVE_MFORMS=1 -DNexOS_HAVE_MFORMS=1"

fail=0
run(){
    name=$1; shift
    if g++ $CXX64 -fsyntax-only "$@" 2>/tmp/k64_syntax.err; then
        echo "OK    $name"
    else
        fail=1
        echo "FAIL  $name"
        sed 's/^/      /' /tmp/k64_syntax.err | head -40
    fi
}

run pkgexec    -I src/pkg -I include -I . src/pkg/pkgexec.cpp
# gui_legacy.cpp is #include'd by gui.cpp (see gui.cpp:29) -- it is never
# compiled on its own, so the gate must go through gui.cpp.
run gui64      -Isrc/gui -I plugins -I src/pkg -I include -I . gui.cpp
run kernel64   -Isrc/gui -I.attic64 -Idrivers -I src/pkg -I include -I . \
               -DSFS_LBA_FROM_MAKEFILE=6144 -DNEX_HEADLESS_STAGE=0 \
               -DNEX_MODEL_LAZY=1 .attic64/kernel64.cpp

if [ "$fail" = 0 ]; then
    echo "KERNEL SYNTAX PASS"
else
    echo "KERNEL SYNTAX FAIL"
fi
exit $fail
