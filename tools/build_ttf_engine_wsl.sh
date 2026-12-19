#!/bin/bash
# =====================================================================
#  build_ttf_engine_wsl.sh - build FreeType + HarfBuzz static libs
#  for the NexOS 64-bit kernel, inside WSL (Kali/Debian).
# ---------------------------------------------------------------------
#  Output:
#      build/libfreetype.a
#      build/libharfbuzz.a
#      build/hb-ft.o          (HarfBuzz <-> FreeType bridge)
#
#  Both libraries are built with the same size discipline the kernel uses:
#  -Os, -mcmodel=kernel, no PIC, function/data sections, and a deliberately
#  tiny FreeType module set (TrueType + sfnt + smooth only).  FreeType uses
#  its ANSI stdio stream backend (-Dmmap=disabled) because ring 0 has no
#  mmap; HarfBuzz is compiled *hosted* (gcc 16 rejects <cmath> under
#  -ffreestanding) with HB_NO_MT/OPEN/MMAP/... so no pthread/stdio setup is
#  linked.
#
#  The Makefile invokes this script when a library is missing, so a clean
#  checkout produces exactly the archives the kernel was linked against.
# =====================================================================
set -e

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

VENDOR_DIR="vendor"
BUILD_DIR="build"
FREETYPE_VER="2.13.2"
HARFBUZZ_VER="8.5.0"
FT="$VENDOR_DIR/freetype-$FREETYPE_VER"
HB="$VENDOR_DIR/harfbuzz-$HARFBUZZ_VER"

mkdir -p "$VENDOR_DIR" "$BUILD_DIR"

# The two archive rules may be invoked concurrently by `make -j`; the build is
# expensive and writes the same paths, so serialise on a lock.
if command -v flock >/dev/null 2>&1; then
    exec 9>"$BUILD_DIR/.font-build.lock"
    flock 9
fi

# Kernel-targeted codegen.  -mcmodel=kernel and -mno-red-zone matter at run
# time; the rest only affects size and the assumption that no hosted runtime
# will be linked.
KFLAGS="-Os -m64 -mno-red-zone -mcmodel=kernel -fno-stack-protector -fno-asynchronous-unwind-tables -fno-pic -fno-pie -fno-strict-aliasing -ffunction-sections -fdata-sections -w"

# =====================================================================
#  FreeType
# =====================================================================
if [ -f "$BUILD_DIR/libfreetype.a" ]; then
    echo "[FT] build/libfreetype.a already exists -- skipping"
else
    echo "[FT] building FreeType $FREETYPE_VER ..."
    if [ ! -d "$FT" ]; then
        if [ ! -f "$VENDOR_DIR/freetype-$FREETYPE_VER.tar.xz" ]; then
            curl -L --retry 3 -o "$VENDOR_DIR/freetype-$FREETYPE_VER.tar.xz" \
                "https://download.savannah.gnu.org/releases/freetype/freetype-$FREETYPE_VER.tar.xz"
        fi
        tar -xf "$VENDOR_DIR/freetype-$FREETYPE_VER.tar.xz" -C "$VENDOR_DIR"
    fi

    # Minimal module list.  The default set pulls Type1/CFF/PFR/BDF/PCF/...
    # which is dead weight for the kernel (measured ~300 KB).
    cat > "$FT/include/freetype/config/ftmodule.h" <<'EOF'
/* NexOS: only what the kernel font engine actually uses. */
FT_USE_MODULE( FT_Driver_ClassRec, tt_driver_class )
FT_USE_MODULE( FT_Module_Class, sfnt_module_class )
FT_USE_MODULE( FT_Renderer_Class, ft_smooth_renderer_class )
EOF

    cd "$FT"
    rm -rf builddir-k64
    meson setup builddir-k64 \
        -Ddefault_library=static \
        -Db_staticpic=false \
        -Dzlib=disabled -Dbzip2=disabled -Dpng=disabled \
        -Dharfbuzz=disabled -Dbrotli=disabled -Dtests=disabled \
        -Dmmap=disabled \
        -Dc_args="-ffreestanding $KFLAGS -fno-pic" \
        --buildtype=release 2>&1 | tail -3
    ninja -C builddir-k64 2>&1 | tail -2
    cp -f builddir-k64/libfreetype.a "$ROOT/$BUILD_DIR/libfreetype.a"
    cd "$ROOT"
    echo "[FT] OK -> $BUILD_DIR/libfreetype.a ($(stat -c%s "$BUILD_DIR/libfreetype.a") bytes)"
fi

# =====================================================================
#  HarfBuzz
# =====================================================================
if [ -f "$BUILD_DIR/libharfbuzz.a" ]; then
    echo "[HB] build/libharfbuzz.a already exists -- skipping"
else
    echo "[HB] building HarfBuzz $HARFBUZZ_VER ..."
    if [ ! -d "$HB" ]; then
        if [ ! -f "$VENDOR_DIR/harfbuzz-$HARFBUZZ_VER.tar.gz" ]; then
            curl -L --retry 3 -o "$VENDOR_DIR/harfbuzz-$HARFBUZZ_VER.tar.gz" \
                "https://github.com/harfbuzz/harfbuzz/archive/refs/tags/$HARFBUZZ_VER.tar.gz"
        fi
        tar -xzf "$VENDOR_DIR/harfbuzz-$HARFBUZZ_VER.tar.gz" -C "$VENDOR_DIR"
    fi

    HBDEFS="-DHB_NO_MT -DHB_NO_MMAP -DHB_NO_OPEN -DHB_NO_ATEXIT \
            -DHB_NDEBUG -DHB_NO_BUFFER_VERIFY -DHB_NO_GETENV -DHB_NO_ERRNO \
            -DHB_NO_SETLOCALE -DHB_NO_AAT -DHB_NO_CFF -U_GLIBCXX_ASSERTIONS"

    cd "$HB"
    rm -rf builddir-k64
    # Hosted C++ on purpose: gcc 16 refuses <cmath> under -ffreestanding.
    # b_staticpic=false removes the PIC the kernel cannot relocate.
    meson setup builddir-k64 \
        -Ddefault_library=static -Db_staticpic=false \
        -Dglib=disabled -Dgobject=disabled -Dcairo=disabled \
        -Dicu=disabled -Dgraphite=disabled -Dfreetype=disabled \
        -Dtests=disabled -Ddocs=disabled -Dbenchmark=disabled \
        -Dintrospection=disabled -Dutilities=disabled \
        -Dc_args="$KFLAGS -fno-pic $HBDEFS" \
        -Dcpp_args="$KFLAGS -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-pic $HBDEFS" \
        --buildtype=release 2>&1 | tail -3
    ninja -C builddir-k64 2>&1 | tail -2
    cp -f builddir-k64/src/libharfbuzz.a "$ROOT/$BUILD_DIR/libharfbuzz.a"
    cd "$ROOT"
    echo "[HB] OK -> $BUILD_DIR/libharfbuzz.a ($(stat -c%s "$BUILD_DIR/libharfbuzz.a") bytes)"
fi

# =====================================================================
#  hb-ft.cc  (HarfBuzz-8.5.0 was configured with freetype=disabled, so the
#  bridge is not in the archive; compile it separately with HAVE_FREETYPE)
# =====================================================================
echo "[HB-FT] building hb-ft.o ..."
g++ $KFLAGS -fno-exceptions -fno-rtti -fno-threadsafe-statics \
    -DHAVE_FREETYPE \
    -DHB_NO_MT -DHB_NO_MMAP -DHB_NO_OPEN -DHB_NO_ATEXIT \
    -DHB_NDEBUG -DHB_NO_BUFFER_VERIFY -DHB_NO_GETENV -DHB_NO_ERRNO \
    -DHB_NO_SETLOCALE -DHB_NO_AAT -DHB_NO_CFF -U_GLIBCXX_ASSERTIONS \
    -I"$HB/src" -I"$FT/include" \
    -c "$HB/src/hb-ft.cc" -o "$ROOT/$BUILD_DIR/hb-ft.o"
echo "[HB-FT] OK -> $BUILD_DIR/hb-ft.o ($(stat -c%s "$BUILD_DIR/hb-ft.o") bytes)"

echo "=== font engine dependencies ready ==="
ls -la "$BUILD_DIR"/libfreetype.a "$BUILD_DIR"/libharfbuzz.a "$BUILD_DIR"/hb-ft.o
