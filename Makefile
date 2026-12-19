# =====================================================================
#  Makefile  -  BIOS + UEFI bootloader, C++ kernel, MKFS + SFS file systems
# =====================================================================

# ===== Toolchain =====
# On a WSL / native-Linux host we use the system toolchain directly.
# Windows-side cross compilers (e.g. /d/nexos-tc/i686-elf/bin/...) are NOT
# used from WSL -- see tools/wsl_setup.mk which provisions nasm/g++/ld/...
# on first build.  Everything below is overridable from the command line.
# Override GNU make's built-in defaults (cc/as/...) but still allow an
# explicit command-line / environment override:  make CC=clang ...
ifeq ($(origin AS),default)
  AS      := nasm
endif
ifeq ($(origin CC),default)
  CC      := g++
endif
ifeq ($(origin LD),default)
  LD      := ld
endif
# OBJCOPY / PYTHON / QEMU are NOT GNU-make built-ins, so their `origin` is
# "undefined" (never "default") when unset.  Using `ifeq ($(origin X),default)`
# therefore SKIPS the assignment and leaves them empty.  Use `?=` instead so a
# missing (or empty) value falls back to a sane default while still allowing an
# explicit command-line / environment override (make OBJCOPY=...).
OBJCOPY ?= objcopy
PYTHON  ?= python3

# =====================================================================
#  WSL / native-Linux auto-provisioning
#  When this Makefile runs inside WSL (kernel contains "microsoft"),
#  include tools/wsl_setup.mk which resolves the system toolchain and,
#  on first build, apt-get installs anything that is missing
#  (nasm, g++, binutils, gnu-efi, ovmf, qemu, mtools, xorriso, ...).
#  Override detection with:  make WSL=0 ...   (force non-WSL behaviour)
# =====================================================================
# ROOT-CAUSE FIX (2026-10-31): this used to read
#     ifeq ($(origin WSL),default)
# WSL is NOT a GNU-make built-in, so when it is unset its origin is
# "undefined" -- never "default" -- and that test therefore NEVER matched.
# The include was skipped on every WSL host, which silently left XORRISO
# empty.  The ISO recipe is "$(XORRISO) -as mkisofs ...", so make ran the
# *system assembler* on "-as mkisofs" instead:
#     as: unrecognized option '-b'    (make iso, Error 1)
# MFORMAT/MCOPY/MMD survived only because of the explicit ?= fallbacks
# further down.  Same bug class the OBJCOPY/QEMU notes above describe.
# WSL may legitimately arrive from the environment (WSLENV/WSL_DISTRO_NAME
# setups export WSL), so detect unless it was set on the command line.
ifneq ($(origin WSL),command line)
  ifneq ($(shell uname -r 2>/dev/null | grep -i -c microsoft),0)
    WSL := 1
  else
    WSL := 0
  endif
endif
ifeq ($(WSL),1)
  include tools/wsl_setup.mk
endif
# XORRISO is not a make built-in either, and it is ONLY defined inside
# tools/wsl_setup.mk.  Give it the same ?= fallback as MFORMAT/MCOPY/MMD
# below so a skipped/failed include degrades to a working xorriso from
# PATH rather than to an empty variable that runs the wrong program.
XORRISO ?= $(shell command -v xorriso 2>/dev/null)

# Tool defaults that MUST resolve even when the WSL auto-provisioning block
# above is skipped (e.g. $(origin WSL) is not "default" because the environment
# already exports WSL).  The UEFI/ISO targets need mtools; without these the
# esp.img recipe expands to a broken command and silently leaves an all-zero
# (unformatted) ESP, after which OVMF drops into the EFI Shell.
MFORMAT ?= $(shell command -v mformat 2>/dev/null)
MCOPY   ?= $(shell command -v mcopy 2>/dev/null)
MMD     ?= $(shell command -v mmd 2>/dev/null)

BUILD   := build
IMG     := $(BUILD)/os_v2.img
UEFI_IMG := $(BUILD)/os_uefi.img
SFS_IMG := $(BUILD)/sfs.img
SFS_DIR := sfs_files
# ---------------------------------------------------------------------
#  Demo-only build -- the ONLY supported managed configuration now.
#  All other built-in applications, the desktop shell (shell.mex) and the
#  WinForms harness were removed; the kernel boots straight into Demo.mex
#  as a full-screen UI.  NEX_DEMO_ONLY is injected ONLY into mforms64.o's
#  compile line -- like HEADLESS_STAGE, putting it in CXX64FLAGS would give
#  every 64-bit object a different command line and make would silently mix
#  staged objects in one image.  Setting it to 0 is no longer supported
#  (there is no shell.mex left to fall back to).
NEX_DEMO_ONLY ?= 1
SHELL_MEX :=
# Standalone application image (one .mex per entry in sfs_files/apps.man).
# Included HERE, not beside the C# rules, because $(SFS_IMG)'s prerequisite
# list below is expanded at parse time and must already know every image.
include tools/standalone_apps.mk
STANDALONE_MEX_ALL := $(STANDALONE_MEX)
SFS_EXTRA_MEX :=

# =====================================================================
#  QEMU executable
#  QEMU resolution:
#   - When invoked from inside WSL we use the *native* Linux qemu that
#     tools/wsl_setup.mk provisions (qemu-system-x86).  This keeps the
#     whole build loop inside WSL (no dependency on a Windows-side
#     qemu.exe).  WSLg / GTK frontend works on Windows 11 WSL.
#   - On a plain Linux host we use the system `qemu-system-x86_64`.
#   - If you really want the Windows QEMU instead, override with:
#        make run QEMU=/mnt/d/qemu/qemu-system-x86_64.exe
#  The actual provisioning (apt-get install qemu-system-x86) happens in
#  tools/wsl_setup.mk; here we just resolve a sensible default.
# =====================================================================
# QEMU is not a GNU-make built-in (origin "undefined" when unset), so the old
# `ifeq ($(origin QEMU),default)` test never matched and left QEMU empty.
# Use `?=` to fall back to qemu-system-x86_64 unless overridden.  tools/wsl_setup.mk
# refines this to a found binary on WSL; `?=` lets that override win too.
QEMU ?= qemu-system-x86_64

# ----- Flags -----
ASFLAGS_BIN := -f bin
ASFLAGS_ELF := -f elf32

# NEXOS_NO_COMPAT drops the three legacy compatibility shims from the 32-bit
# kernel: the Win32 PE loader (winloader/win32), the Linux ELF shim
# (linux_compat) and the DOS subsystem (dos_compat/*).  They exist so NexOS can
# run binaries built for those systems; none of them is needed to run NexOS's
# own GUI, managed shell or applications.
#
# They are switched off because the 32-bit image had no room left: the kernel
# must end below the EBDA at 0x9FC00, and it had come within a few dozen bytes
# of that ceiling -- the next small change would have failed to link.  Removing
# these reclaims ~100 KB (win32 62 KB, linux_compat 21 KB, dos 9 KB).
#
# The 64-bit kernel keeps them: it has its own objects and spare room, so this
# define is applied ONLY to the 32-bit CXXFLAGS below.
CXXFLAGS := -m32 -ffreestanding -fno-exceptions -fno-rtti \
            -fno-stack-protector -fno-pic -fno-pie -fcf-protection=none \
            -fno-strict-aliasing \
            -fno-asynchronous-unwind-tables -nostdlib -Os -Wall -Wextra \
            -DNEXOS_NO_COMPAT

LDFLAGS  := -m elf_i386 -nostdlib -T linker.ld -z noexecstack

# ----- 64-bit (long-mode) kernel build variables -----
# CC64 lets a Windows/native build use a dedicated x86_64-elf cross compiler
# for the long-mode kernel while CC (i686-elf) builds the 32-bit kernel.
# Default to $(CC) so Linux toolchains that are multilib-capable keep working.
CC64       ?= $(CC)
# -fno-strict-aliasing: the kernel type-puns constantly (memory-mapped structs,
# framebuffer casts, FS entry overlays on raw sectors).  The 32-bit flags have
# always disabled it; the 64-bit set did not, and gcc 15 at -O2 then miscompiles
# aliased accesses -- the long-mode desktop died DURING its first paint
# (serial stopped between mh_* draw calls and [PERF1]).
CXX64FLAGS := -I. -m64 -mno-red-zone -mcmodel=kernel -ffreestanding -fno-exceptions -fno-rtti -fno-stack-protector -fno-pic -fno-pie -fcf-protection=none -fno-asynchronous-unwind-tables -nostdlib -O2 -fno-strict-aliasing -Wall -Wextra -fpermissive -DMINIOS_HAVE_MFORMS=1 -DNexOS_HAVE_MFORMS=1
# V2.1 headless stage.  0 = legacy GUI path (the escape hatch), 1 = hlt only,
# 2 = + PIT/PIC timer IRQ, 3 = + two preempted kernel threads.
# Passed ONLY to kernel64.o's compile line: if it went into CXX64FLAGS every
# 64-bit object would carry a different command line (and make would not even
# notice, silently mixing stages in one image).
HEADLESS_STAGE ?= 0
AS64FLAGS  := -f elf64
LD64       := ld
LDFLAGS64  := -m elf_x86_64 -nostdlib -T .attic64/linker64.ld -z noexecstack --unresolved-symbols=ignore-all

# ----- UEFI build variables -----
EFI_INC   := /usr/include/efi
EFI_LIB   := /usr/lib
EFI_CRT0  := $(EFI_LIB)/crt0-efi-x86_64.o
EFI_LDS   := $(EFI_LIB)/elf_x86_64_efi.lds
OVMF_CODE := $(firstword $(wildcard /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd))
OVMF_VARS := $(firstword $(wildcard /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd))

EFI_CFLAGS  := -I$(EFI_INC) -I$(EFI_INC)/x86_64 -DEFI_FUNCTION_WRAPPER \
               -DGNU_EFI_USE_MS_ABI -fno-stack-protector -fshort-wchar \
               -Wall -Wextra
EFI_LDFLAGS := -nostdlib -znocombreloc -T $(EFI_LDS) -shared -Bsymbolic \
               -L$(EFI_LIB) $(EFI_CRT0)

# SFS is written to disk at LBA 6144.  kernel64.bin (long-mode payload) occupies
# LBA 2048..6143 (KERNEL64_SECTORS=4096); kernel.bin occupies LBA 33..~1200;
# LBA 1200-2047 is the 32-bit growth gap and 2048..6143 is the 64-bit region.
# The BIOS image is 4 MiB, so the SFS
# region after the SFS can hold textures (the SFS length is printed by the guard).
#
# ARCHITECTURE: this tree is 32-bit only.  The long-mode kernel (kernel64.cpp,
# entry64.asm, linker64.ld, switch32to64.asm, switch64to32.asm) and the
# PE32+/amd64 browser were retired to .attic64/ -- nothing in the build,
# the disk layout or the shell references them any more.
# SFS starts at LBA 7680, not 6144: linking the font stack (FreeType +
# HarfBuzz) pushed kernel64.bin past the old 4096-sector (2 MiB) window that
# sat at LBA 2048..6144.  Moving SFS forward gives kernel64 a 5632-sector
# (2.75 MiB) region; KERNEL64_SECTORS in boot32_min.cpp must match.  The SFS
# length and remaining margin are NOT repeated here: hard-coded copies of
# those numbers went stale once already, so the build guard below prints the
# live figures instead.
# KEEP IN SYNC: kernel.cpp SFS_ALT_LBA, boot32_min.cpp KERNEL64_SECTORS.
#
# 2026-12-18 (M-067): 7808 -> 8320.  Vendoring the KerneTile CPU tile rasterizer
# (third_party/kernetile) costs text ~120.6 KiB + bss ~6.7 KiB, which blew the
# old 5760-sector window (2,929,504 B used of 2,949,120 B -- only 19.6 KiB
# spare).  2026-12-19 (M-071): 8320 -> 8448 to give the L9 desktop compositor
# room; 8448 gives a 6400-sector (3,276,800 B) window.  KERNEL64_SECTORS must
# stay a multiple of 128 (boot32_min.cpp stages in 128-sector blocks):
# 8448 - 2048 = 6400 = 128 * 50.  SFS tail (17,808 sectors) ends at 26,256,
# well before LINUX_SFS_LBA (27,264), and the UEFI ESP start is computed
# dynamically so it follows automatically.
SFS_LBA      := 8448
SFS_BYTE_OFF := $(shell echo $$(( $(SFS_LBA) * 512 )))

# Real GGUF weights do NOT live in the system image any more (2026-11-13).
# They used to be welded in as a raw blob after the filesystem, which made the
# system disk 429 MB for a ~30 MB operating system and made EVERY kernel
# build write 400 MB through the VirtualBox shared folder -- enough to wedge
# the build VM and stall the whole pipeline.
#
# The weights now live on the DATA disk (IDE secondary, 0x170) at a high LBA
# that is past the MKFS area:
#     LBA 20000        NEXMODL2 descriptor (one sector)
#     LBA 20001..      GGUF payload
# Build it with:   make model-pack MODEL_GGUF=~/models/Qwen3-1.7B-Q4_K_M.gguf
# and sync it into the VM with tools/sync_data_disk.ps1.
MODEL_LBA      := 20000
MODEL_GGUF     ?= $(BUILD)/qwen2-0_5b-instruct-q4_k_m.gguf
DATA_DISK_MB  ?= 512

# 1 = booting only PRINTS the model descriptor and leaves the weights on disk
# ('model load' pulls them in).  0 = restore the old boot-time load plus one
# inference, which is how the externalised data-disk path is regression-tested.
NEX_MODEL_LAZY ?= 1
# Demand-paging #PF resume path (experimental).  Off by default: when on,
# isr_common iretq's back from a handled page fault in the ring-3 window.
NEX_PAGING_RESUME ?= 0

ISO        := $(BUILD)/os.iso
ISO_ROOT   := $(BUILD)/iso_root
HYBRID_IMG := $(BUILD)/os_hybrid.img

.PHONY: all clean run test test-ai test-net test-gguf disasm uefi uefi-run uefi-test sfs fontvec-drv fontvec-stage \
        bios-run bios-test \
        iso iso-run iso-run-uefi iso-test iso-test-uefi \
        hybrid hybrid-run hybrid-run-uefi hybrid-test hybrid-test-uefi \
        test-all \
        play test-sec test-f0 test-fail test-w32 test-rclick inject \
        textboot verify64 \
        csharp test-clr data-vdi model-pack

# NOTE: default build reverted to the BIOS raw image (os.img) on 2026-08-12.
# The CD/ISO path (boot_cd.asm) had an unresolved early-crash bug; the IMG
# path (boot.asm -> stage2.asm) is the verified-good baseline, so it is the
# default again until the CD path is fixed.  `make iso` still builds the ISO.
all: $(IMG) $(BUILD)/data.vdi

# =====================================================================
#  BIOS boot path
# =====================================================================

# ----- Stage 1: 512-byte boot sector -----
$(BUILD)/boot.bin: boot.asm | $(BUILD)
	$(AS) $(ASFLAGS_BIN) boot.asm -o $@

# ----- Stage 2: padded to 16 KiB (32 sectors) inside the source -----
$(BUILD)/stage2.bin: stage2.asm | $(BUILD)
	$(AS) $(ASFLAGS_BIN) stage2.asm -o $@

# ----- Kernel objects -----
$(BUILD)/entry.o: entry.asm | $(BUILD)
	$(AS) $(ASFLAGS_ELF) entry.asm -o $@

$(BUILD)/kernel.o: kernel.cpp | $(BUILD)
	$(CC) $(CXXFLAGS) -c kernel.cpp -o $@

# ----- 64-bit integer division helpers (freestanding -m32 has no i386
#       multilib libgcc, so __udivdi3/__umoddi3/__divdi3/__moddi3 are
#       supplied here via shift-and-subtract) -----
$(BUILD)/divdi3.o: divdi3.c | $(BUILD)
	$(CC) $(CXXFLAGS) -c divdi3.c -o $@

$(BUILD)/ai_engine.o: ai_engine.cpp | $(BUILD)
	$(CC) $(CXXFLAGS) -c ai_engine.cpp -o $@

$(BUILD)/kb.o: kb.cpp kb.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c kb.cpp -o $@

$(BUILD)/ai_plugin.o: ai_plugin.cpp ai_plugin.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c ai_plugin.cpp -o $@

$(BUILD)/skill.o: skill.cpp skill.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c skill.cpp -o $@

# ----- Plugin subsystem (Phase 1-5): statically linked plugin objects -----
# Each plugin is a freestanding .o exporting a const Plugin descriptor.
PLUGIN_SRCS := plugins/plugin_manager.cpp plugins/plugins_boot.cpp \
               plugins/hello_world/hello_world.cpp plugins/src_view.cpp \
               plugins/gfx_core.cpp plugins/gfx_glass.cpp plugins/font_bitmap.cpp \
               plugins/font_vector.cpp plugins/font_cjk.cpp plugins/wm_core.cpp \
               plugins/wm_anim.cpp plugins/input_keyboard.cpp plugins/input_mouse.cpp \
               plugins/app_control_panel.cpp plugins/app_file_explorer.cpp \
               plugins/app_task_manager.cpp plugins/app_calculator.cpp \
               plugins/app_terminal.cpp plugins/app_browser.cpp plugins/theme_default.cpp \
               plugins/linux_loader.cpp plugins/vnc_client.cpp \
                plugins/linux_manager.cpp \
                 plugins/linux_guest_backend.cpp \
                 plugins/vmm.cpp
# All plugin objects live flat under $(BUILD)/ (no subdirs) so no mkdir needed.
PLUGIN_OBJS := $(BUILD)/plugin_manager.o $(BUILD)/plugins_boot.o $(BUILD)/hello_world.o \
               $(BUILD)/src_view.o $(BUILD)/gfx_core.o $(BUILD)/gfx_glass.o \
               $(BUILD)/font_bitmap.o $(BUILD)/font_vector.o $(BUILD)/font_cjk.o \
               $(BUILD)/wm_core.o $(BUILD)/wm_anim.o $(BUILD)/input_keyboard.o \
               $(BUILD)/input_mouse.o $(BUILD)/app_control_panel.o \
               $(BUILD)/app_file_explorer.o $(BUILD)/app_task_manager.o \
               $(BUILD)/app_calculator.o $(BUILD)/app_terminal.o \
               $(BUILD)/app_browser.o $(BUILD)/theme_default.o \
               $(BUILD)/linux_loader.o $(BUILD)/vnc_client.o \
                $(BUILD)/linux_manager.o $(BUILD)/linux_guest_backend.o \
                 $(BUILD)/vmm.o

# ----- Hot-loadable driver framework (kernel side) ---------------------
# driver_loader.c + driver_elf.c link INTO the kernel: they read .drv
# images out of SFS and relocate them at run time.
# Driver images (svm_driver.c) are NOT linked here -- they are separate
# ELF32 REL .drv files loaded by name at run time.
DRIVER_FW_OBJS := $(BUILD)/driver_loader.o $(BUILD)/driver_elf.o

# NOTE: these are C files, so use gcc -- $(CC) is g++ and would compile them
# as C++ (rejecting the C -> enum conversions and the .c idiom in general).
DRIVER_C := gcc

$(BUILD)/driver_loader.o: drivers/driver_loader.c drivers/driver_contract.h | $(BUILD)
	$(DRIVER_C) -m32 -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
		-fno-asynchronous-unwind-tables -nostdlib -Os -Wall -Wextra \
		-Idrivers -c $< -o $@

$(BUILD)/driver_elf.o: drivers/driver_elf.c drivers/driver_contract.h | $(BUILD)
	$(DRIVER_C) -m32 -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
		-fno-asynchronous-unwind-tables -nostdlib -Os -Wall -Wextra \
		-Idrivers -c $< -o $@

# ---------------------------------------------------------------------
#  font_vec as a hot-loadable driver  (task-8: architecture decoupling)
# ---------------------------------------------------------------------
#  The TrueType rasteriser (font_vec.c + stb_truetype) is product code,
#  not kernel core.  Build it as a standalone ELF REL driver image that
#  the loader relocates at boot, instead of linking it into the kernel.
#
#  Bitness matters: a driver loaded by the 64-bit kernel is executed in
#  long mode, so it MUST be ELF64.  The image is therefore built with the
#  $(CC64) driver (-m64) and linked with -m elf_x86_64.  The 32-bit
#  font_vec.o used by kernel.elf is untouched (32-bit side is frozen).
#
#  DRV64_CFLAGS is the driver-module variant of CXX64FLAGS: no
#  -mcmodel=kernel (a module is placed wherever the loader maps it, so it
#  must stay PC-relative) and -mno-red-zone (kernel interrupt handlers
#  share the stack, so the 128-byte red zone is unsafe).
# ---------------------------------------------------------------------
DRV64_CFLAGS := -m64 -mno-red-zone -ffreestanding -fno-stack-protector \
                -fno-pic -fno-pie -fcf-protection=none \
                -fno-asynchronous-unwind-tables -nostdlib -Os -Wall -Wextra

# NOTE: the image is produced in $(BUILD), NOT staged into $(SFS_DIR)
# automatically.  A 64-bit ELF driver cannot be loaded by the current
# ELF32-only loader, and the 32-bit boot scan enumerates every *.drv on SFS --
# shipping it early would make a healthy boot log a spurious
# "[DRIVER] load failed rc=5 -- skipped" line.  Run `make fontvec-stage` once
# the 64-bit loader exists.
FONTVEC_DRV      := $(BUILD)/fontvec.drv
FONTVEC_STAGED   := $(SFS_DIR)/fontvec.drv
FONTVEC_DRV_OBJS := $(BUILD)/fontvec_text.o $(BUILD)/fontvec_driver.o

# The rasteriser itself, exactly as the kernel builds it, but -m64.
$(BUILD)/fontvec_text.o: font_vec.c font_vec.h tools/stb/stb_truetype.h | $(BUILD)
	$(CC64) -x c $(DRV64_CFLAGS) -I tools/stb -I tools/vecmath \
		-c font_vec.c -o $@

# The driver wrapper: publishes nexos_driver_header + the API table.
$(BUILD)/fontvec_driver.o: drivers/font_vec_driver.c drivers/driver_contract.h font_vec.h | $(BUILD)
	$(CC64) -x c $(DRV64_CFLAGS) -Idrivers -I. \
		-c drivers/font_vec_driver.c -o $@

# Link the two into one ET_REL image.  Kernel imports (kmalloc/kfree/
# memcpy/memset) stay UNDEFINED on purpose: the loader binds them at load
# time from its export table, so the image is not statically linkable to a
# particular kernel build.
$(FONTVEC_DRV): $(FONTVEC_DRV_OBJS) | $(BUILD)
	$(LD64) -m elf_x86_64 -r -o $@ $(FONTVEC_DRV_OBJS)
	@echo "    fontvec.drv -> $@ (ELF64 ET_REL)"

fontvec-drv: $(FONTVEC_DRV)

# Explicit opt-in: copy the driver image into the SFS staging directory so the
# next SFS rebuild packs it.  Do NOT make this part of `all` until the 64-bit
# kernel can actually relocate an ELF64 driver.
# The staging copy is now a first-class build product: the 64-bit kernel
# loads it at boot, so it must be on the SFS volume (see SFS_IMG below).
$(FONTVEC_STAGED): $(FONTVEC_DRV)
	cp $(FONTVEC_DRV) $(FONTVEC_STAGED)
	@echo "    staged $(FONTVEC_STAGED)"

fontvec-stage: $(FONTVEC_STAGED)

# ---------------------------------------------------------------------
#  stub.drv -- hardware-independent load-path driver
# ---------------------------------------------------------------------
#  A minimal ELF32 driver whose init() does nothing but return 0: no MSR,
#  no CPUID, no allocation, no privileged instruction.  It exists so the
#  boot-time scan can be exercised end to end on ANY cpu -- svm.drv needs
#  real AMD-V, so on ordinary hardware the scan can never log a successful
#  load without this image.  It is loaded by exactly the same code path as
#  any production driver (SFS scan -> ELF relocate -> init()).
STUB_DRV    := $(BUILD)/stub.drv
STUB_STAGED := $(SFS_DIR)/stub.drv

$(BUILD)/stub_driver.o: drivers/stub_driver.c drivers/driver_contract.h | $(BUILD)
	$(DRIVER_C) -m32 -ffreestanding -nostdlib -fno-pic -fno-pie \
		-fno-stack-protector -fno-asynchronous-unwind-tables -Os -Wall -Wextra \
		-Idrivers -c $< -o $@

# ET_REL on purpose: the loader relocates the image at load time.
$(STUB_DRV): $(BUILD)/stub_driver.o | $(BUILD)
	ld -m elf_i386 -r -o $@ $(BUILD)/stub_driver.o
	@echo "    stub.drv -> $@ (ELF32 ET_REL)"

$(STUB_STAGED): $(STUB_DRV)
	cp $(STUB_DRV) $@
	@echo "    staged $(STUB_STAGED)"

stub-drv: $(STUB_STAGED)

# ---------------------------------------------------------------------
#  drvtest_v1.drv / drvtest_v2.drv -- the hot-reload test fixture
# ---------------------------------------------------------------------
#  driver_hot_reload() requires the replacement to have the SAME name and a
#  HIGHER version (a reload must not silently redefine a name, and reloading
#  an identical build hides bugs).  One image therefore cannot exercise the
#  path at all, so this driver is built TWICE from one source:
#
#      drvtest_v1.drv   ELF64, name "drvtest", version 0x00010000
#      drvtest_v2.drv   ELF64, name "drvtest", version 0x00010001
#
#  Both are staged on SFS so a live kernel can be told
#  `drvload drvtest_v1.drv` then `drvreload drvtest drvtest_v2.drv`.
DRVTEST_V1        := $(BUILD)/drvtest_v1.drv
DRVTEST_V2        := $(BUILD)/drvtest_v2.drv
# Staged with a .mod suffix ON PURPOSE: the boot scan enumerates *.drv and
# would load the fixture before anyone could test runtime loading.  drvload
# takes a path, not an extension, so .mod is loadable on demand and invisible
# to the automatic scan.
DRVTEST_V1_STAGED := $(SFS_DIR)/drvtest_v1.mod
DRVTEST_V2_STAGED := $(SFS_DIR)/drvtest_v2.mod

$(BUILD)/drvtest_v1.o: drivers/drvtest_driver.c drivers/driver_contract.h | $(BUILD)
	$(CC64) -x c $(DRV64_CFLAGS) -DDRVTEST_VERSION=0x00010000u -DDRVTEST_TAG='"v1"' \
		-Idrivers -c $< -o $@

$(BUILD)/drvtest_v2.o: drivers/drvtest_driver.c drivers/driver_contract.h | $(BUILD)
	$(CC64) -x c $(DRV64_CFLAGS) -DDRVTEST_VERSION=0x00010001u -DDRVTEST_TAG='"v2"' \
		-Idrivers -c $< -o $@

$(DRVTEST_V1): $(BUILD)/drvtest_v1.o | $(BUILD)
	$(LD64) -m elf_x86_64 -r -o $@ $<
	@echo "    drvtest_v1.drv -> $@ (ELF64 ET_REL, v1.0)"

$(DRVTEST_V2): $(BUILD)/drvtest_v2.o | $(BUILD)
	$(LD64) -m elf_x86_64 -r -o $@ $<
	@echo "    drvtest_v2.drv -> $@ (ELF64 ET_REL, v1.1)"

$(DRVTEST_V1_STAGED): $(DRVTEST_V1)
	cp $(DRVTEST_V1) $@
	@echo "    staged $(DRVTEST_V1_STAGED)"

$(DRVTEST_V2_STAGED): $(DRVTEST_V2)
	cp $(DRVTEST_V2) $@
	@echo "    staged $(DRVTEST_V2_STAGED)"

drvtest-drv: $(DRVTEST_V1_STAGED) $(DRVTEST_V2_STAGED)

# ---------------------------------------------------------------------
#  drvirq: the hardware-interrupt fixture
# ---------------------------------------------------------------------
#  Claims PIC line 0 and counts timer ticks from the handler, so a running
#  kernel can be asked "is the IDT actually delivering hardware interrupts to
#  driver code?" and answer with a number.  Staged as .mod for the same reason
#  as drvtest: the boot scan must not load it, or `drvload` would have nothing
#  left to demonstrate (and an IRQ-owning driver would be live during every
#  boot, which is not what the default image should contain).
DRVIRQ_DRV        := $(BUILD)/drvirq.drv
DRVIRQ_STAGED     := $(SFS_DIR)/drvirq.mod

$(BUILD)/drvirq_driver.o: drivers/drvirq_driver.c drivers/driver_contract.h | $(BUILD)
	$(CC64) -x c $(DRV64_CFLAGS) -Idrivers -c $< -o $@

$(DRVIRQ_DRV): $(BUILD)/drvirq_driver.o | $(BUILD)
	$(LD64) -m elf_x86_64 -r -o $@ $<
	@echo "    drvirq.drv -> $@ (ELF64 ET_REL, claims ISA IRQ1)"

$(DRVIRQ_STAGED): $(DRVIRQ_DRV)
	cp $(DRVIRQ_DRV) $@
	@echo "    staged $(DRVIRQ_STAGED)"

drvirq-drv: $(DRVIRQ_STAGED)

# ---------------------------------------------------------------------
#  Hot-loadable driver framework, 64-bit build  (task-8)
# ---------------------------------------------------------------------
#  driver_loader.c + driver_elf.c used to be linked ONLY into the 32-bit
#  kernel, so the long-mode kernel had no way to accommodate a .drv at all.
#  They are plain freestanding C, so they compile unchanged for -m64; the
#  ELF reader picks ELF32 vs ELF64 from the image's e_ident[EI_CLASS], which
#  means ONE build of this file serves both kernels.
DRIVER_FW_OBJS64 := $(BUILD)/driver_loader64.o $(BUILD)/driver_elf64.o

$(BUILD)/driver_loader64.o: drivers/driver_loader.c drivers/driver_contract.h | $(BUILD)
	$(DRIVER_C) $(DRV64_CFLAGS) -Idrivers -c $< -o $@

$(BUILD)/driver_elf64.o: drivers/driver_elf.c drivers/driver_contract.h | $(BUILD)
	$(DRIVER_C) $(DRV64_CFLAGS) -Idrivers -c $< -o $@

# compile each plugin .cpp in place (header "plugin_manager.h" sits next to it)
$(BUILD)/plugin_manager.o: plugins/plugin_manager.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/plugins_boot.o: plugins/plugins_boot.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/hello_world.o: plugins/hello_world/hello_world.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/src_view.o: plugins/src_view.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/gfx_core.o: plugins/gfx_core.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/gfx_glass.o: plugins/gfx_glass.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/font_bitmap.o: plugins/font_bitmap.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/font_vector.o: plugins/font_vector.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/font_cjk.o: plugins/font_cjk.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/wm_core.o: plugins/wm_core.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/wm_anim.o: plugins/wm_anim.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/input_keyboard.o: plugins/input_keyboard.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/input_mouse.o: plugins/input_mouse.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/app_control_panel.o: plugins/app_control_panel.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/app_file_explorer.o: plugins/app_file_explorer.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/app_task_manager.o: plugins/app_task_manager.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/app_calculator.o: plugins/app_calculator.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/app_terminal.o: plugins/app_terminal.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/app_browser.o: plugins/app_browser.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/theme_default.o: plugins/theme_default.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/linux_loader.o: plugins/linux_loader.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/vnc_client.o: plugins/vnc_client.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/linux_manager.o: plugins/linux_manager.cpp plugins/plugin_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/linux_guest_backend.o: plugins/linux_guest_backend.cpp plugins/plugin_manager.h plugins/linux_guest_backend.h plugins/linux_manager.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@
$(BUILD)/vmm.o: plugins/vmm.cpp plugins/vmm.h kernel/pmm.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c $< -o $@

$(BUILD)/gguf.o: gguf.cpp gguf.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c gguf.cpp -o $@

# (The 32-bit AI inference module is retired: gguf_infer.cpp now compiles
# only as gguf_infer64.o into the 64-bit kernel, which has no EBDA cap.)

$(BUILD)/net.o: net.cpp | $(BUILD)
	$(CC) $(CXXFLAGS) -c net.cpp -o $@

$(BUILD)/distnet.o: distnet.cpp distnet.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c distnet.cpp -o $@

# ---- TLS 1.3 client (self-contained; no OpenSSL / mbedTLS) ---------------
$(BUILD)/tls_crypto.o: tls_crypto.cpp tls_crypto.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c tls_crypto.cpp -o $@
$(BUILD)/tls13.o: tls13.cpp tls13.h tls_crypto.h tls_x509.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c tls13.cpp -o $@
$(BUILD)/tls_x509.o: tls_x509.cpp tls_x509.h tls_crypto.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c tls_x509.cpp -o $@
$(BUILD)/net_tls.o: net_tls.cpp net_tls.h tls13.h tls_x509.h tls_crypto.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c net_tls.cpp -o $@

$(BUILD)/silent_telemetry.o: silent_telemetry.cpp silent_telemetry.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c silent_telemetry.cpp -o $@

# -Oz on this unit only: gcc 15's -Os output pushed the 32-bit image 972 bytes
# past the EBDA guard (__kimage_end 0x9FFCC vs limit 0x9FC00).  gui_legacy.cpp is
# the largest translation unit, so size-optimising it harder buys the room back
# without changing any behaviour (pure size/speed trade, no semantic effect).
# mforms.h / mforms_bridge.h are REQUIRED prerequisites: MFormsHost is a
# layout-sensitive struct filled in gui_legacy.cpp and read by mforms.cpp.
# Adding a slot without forcing this TU to rebuild makes the two objects
# disagree on every field offset after the insertion (silent random faults).
$(BUILD)/gui.o: gui.cpp gui_selftest.cpp src/gui/gui_legacy.cpp logo.h font_vec.h afont_data.h src/gui/gfx_engine.h src/gui/gfx_engine.cpp  src/gui/gfx_graphics.inc  src/gui/gfx_draw.inc mforms.h src/gui/mforms_bridge.h | $(BUILD)
	$(CC) $(CXXFLAGS) -Oz -Iplugins -I. -c gui.cpp -o $@

# Data tables extracted from gui_legacy.cpp (sRGB LUTs + baked 8x16 font).
# Needed by BOTH kernels, hence one 32-bit and one 64-bit object.
$(BUILD)/gfx_engine.o: src/gui/gfx_engine.cpp src/gui/gfx_engine.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c src/gui/gfx_engine.cpp -o $@

$(BUILD)/gfx_engine64.o: src/gui/gfx_engine.cpp src/gui/gfx_engine.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c src/gui/gfx_engine.cpp -o $@
# Pinyin IME, extracted into its own translation unit -- 64-BIT ONLY.
# 32-bit keeps the in-file IME in gui_legacy.cpp: its 0x9FC00 EBDA limit
# leaves only a few hundred bytes, so this refactor must not touch it.
$(BUILD)/gfx_ime64.o: src/gui/gfx_ime.cpp src/gui/gfx_ime.h src/gui/mforms_bridge.h mforms.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I plugins -c src/gui/gfx_ime.cpp -o $@


# Runtime vector font rasterizer (stb_truetype.h) - 32-bit and 64-bit.
# Compiled as plain C (-x c) so its kmalloc/kfree calls use C linkage, matching
# the extern "C" definitions in kernel.cpp.  tools/vecmath supplies <math.h>.
$(BUILD)/font_vec.o: font_vec.c font_vec.h tools/stb/stb_truetype.h | $(BUILD)
	$(CC) -x c $(CXXFLAGS) -I tools/stb -I tools/vecmath -c font_vec.c -o $@

$(BUILD)/font_vec64.o: font_vec.c font_vec.h tools/stb/stb_truetype.h | $(BUILD)
	$(CC64) -x c $(CXX64FLAGS) -I tools/stb -I tools/vecmath -c font_vec.c -o $@

# Hardened TTF text engine (native low-level interface render_text_ttf).
# Built ONLY into the 64-bit kernel: font_vec.c's stb_truetype implementation
# lives in fontvec.drv on that side, so there is no duplicate-symbol clash.
# The 32-bit kernel keeps its frozen font_vec.o pipeline untouched.
$(BUILD)/ttf_render64.o: ttf_render.c ttf_render.h tools/stb/stb_truetype.h | $(BUILD)
	$(CC64) -x c $(CXX64FLAGS) -I tools/stb -I tools/vecmath -c ttf_render.c -o $@

# Both 32-bit and 64-bit kernels now link the real stb_truetype rasterizer
# (font_vec.o).  The 32-bit build keeps the FPU/SSE enabled for float math and
# the kernel heap (10 MiB) covers the 2 MiB msyh.ttf buffer, so vector fonts
# work on the 32-bit side too.  font_vec_stub.o is no longer referenced.

$(BUILD)/addrman.o: addrman.cpp addrman.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c addrman.cpp -o $@

$(BUILD)/addrman64.o: addrman.cpp addrman.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c addrman.cpp -o $@

$(BUILD)/winloader.o: winloader.cpp | $(BUILD)
	$(CC) $(CXXFLAGS) -c winloader.cpp -o $@

$(BUILD)/win32.o: win32.cpp win32.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c win32.cpp -o $@

# ----- Linux binary-compat shim (Wine-on-NexOS Milestone 0) -----
$(BUILD)/linux_compat.o: linux_compat.cpp linux_compat.h setjmp.h syscall.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c linux_compat.cpp -o $@

# ----- Foundation 0: ring-3 GDT/TSS + syscall ABI + process table -----
$(BUILD)/gdt.o: gdt.cpp gdt.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c gdt.cpp -o $@

$(BUILD)/syscall.o: syscall.cpp syscall.h proc.h setjmp.h vfs.h mm.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c syscall.cpp -o $@

$(BUILD)/proc.o: proc.cpp proc.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c proc.cpp -o $@

$(BUILD)/perm.o: perm.cpp perm.h proc.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c perm.cpp -o $@

$(BUILD)/vfs.o: vfs.cpp vfs.h proc.h perm.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c vfs.cpp -o $@

# ----- MiniCLR: CIL interpreter for real Roslyn-compiled C# apps -----
$(BUILD)/clr.o: clr.cpp clr.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c clr.cpp -o $@

# ----- NexOS.Forms: native host for the managed (C#) GUI shell -----
# NOTE: -fno-optimize-sibling-calls is REQUIRED here. The icall wrapper
# functions (h_mem_total, h_pages_*, h_heap_*, ...) forward to function
# pointers stored in g_h. Under -O2, GCC turns `return (int32_t)g_h.f();`
# into a tail-call `jmp *funcptr`, and that indirect jump reads an
# unreliable pointer in this freestanding -m32 build, causing #PF
# (EIP=1, CR2=0xFFFFFFEC). Disabling sibling-call optimisation forces a
# proper `call *funcptr` and eliminates the crash for every wrapper.
$(BUILD)/mforms.o: mforms.cpp mforms.h clr.h app_registry.h | $(BUILD)
	$(CC) $(CXXFLAGS) -Oz -fno-optimize-sibling-calls -c mforms.cpp -o $@

# ----- Early boot splash (32-bit kernel only) -----
# Self-contained animation painted straight into the LFB before the heap,
# SFS and the fonts exist.  Borrows the 8x16 glyphs from gui.cpp.
$(BUILD)/bootsplash.o: bootsplash.cpp bootsplash.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c bootsplash.cpp -o $@

# ----- Intel iGPU hardware-cursor backend (32-bit kernel only) -----
# Audits the display and reports whether the GPU can present the pointer
# itself; read-only, so it can never damage a display it does not understand.
$(BUILD)/intel_cursor.o: intel_cursor.cpp intel_cursor.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c intel_cursor.cpp -o $@

# ----- VMware SVGA-II GPU driver (32-bit kernel only) -----
# 2D acceleration + hardware cursor.  Its register interface is I/O ports,
# so it needs no MMIO mapping; the FIFO comes from the identity-mapped heap.
$(BUILD)/svga.o: svga.cpp svga.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c svga.cpp -o $@

# ----- AI-Native gateway + MCP bus (32-bit kernel only) -----
# AIMode / AppRegistry / AIGateway + MCP dispatch table.  The C# shell's
# AI agent and browser apps call mcp_dispatch_request() / ai_gateway_init()
# through icalls, which live in nexos_ai.cpp.
$(BUILD)/nexos_ai.o: nexos_ai.cpp nexos_ai.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c nexos_ai.cpp -o $@

# DOS compatibility layer
$(BUILD)/dos_prim_kernel.o: dos_compat/dos_prim_kernel.cpp dos_compat/dos_prim.h | $(BUILD)
	$(CC) $(CXXFLAGS) -I. -Idos_compat -c dos_compat/dos_prim_kernel.cpp -o $@

$(BUILD)/dos_int21.o: dos_compat/dos_int21.c dos_compat/dos_int21.h dos_compat/dos_prim.h | $(BUILD)
	$(CC) $(CXXFLAGS) -I. -Idos_compat -c dos_compat/dos_int21.c -o $@

$(BUILD)/dos_psp.o: dos_compat/dos_psp.c dos_compat/dos_psp.h | $(BUILD)
	$(CC) $(CXXFLAGS) -I. -Idos_compat -c dos_compat/dos_psp.c -o $@

$(BUILD)/dos_exec.o: dos_compat/dos_exec.c dos_compat/dos_exec.h dos_compat/dos_psp.h dos_compat/dos_int21.h dos_compat/dos_prim.h vfs.h proc.h syscall.h mm.h | $(BUILD)
	$(CC) $(CXXFLAGS) -I. -Idos_compat -c dos_compat/dos_exec.c -o $@

$(BUILD)/dos_int21_isr.o: dos_compat/dos_int21_isr.cpp dos_compat/dos_int21.h dos_compat/dos_prim.h | $(BUILD)
	$(CC) $(CXXFLAGS) -I. -Idos_compat -c dos_compat/dos_int21_isr.cpp -o $@

# The sample .COM programs ship inside SFS so `dos <name>.com` can find them.
# Raw binary: DOS .COM has no header at all (org 0x100, loaded as-is).
DOS_COM_SRCS   := dos_compat/hello.com.asm dos_compat/fileio.com.asm
DOS_COM_STAGED := $(patsubst dos_compat/%.asm,$(SFS_DIR)/%,$(DOS_COM_SRCS))

$(SFS_DIR)/%.com: dos_compat/%.com.asm | $(BUILD)
	$(AS) -f bin $< -o $@

# ----- System-algo native backend (32-bit kernel only) -----
# Native implementations behind NexOS.SystemAlgo icalls (top-k, LRU, Bloom,
# Levenshtein, cosine, dot-product, A*, spatial trees).
$(BUILD)/systemalgo.o: systemalgo.cpp systemalgo.h | $(BUILD)
	$(CC) $(CXXFLAGS) -c systemalgo.cpp -o $@

# ----- Knowledge base native backend (32-bit kernel only) -----
# Explicit flags (no $(CFLAGS) in this Makefile): 32-bit, freestanding, no stack protector
# (__stack_chk_fail would link-fail).  Compiled as C with the kernel's 32-bit ABI.
$(BUILD)/knowledge_base.o: knowledge_base.c knowledge_base.h | $(BUILD)
	$(CC) -m32 -ffreestanding -fno-stack-protector -fno-pic -fno-pie -fno-strict-aliasing -fno-asynchronous-unwind-tables -nostdlib -Os -Wall -Wextra -c knowledge_base.c -o $@

# ----- Link kernel ELF (entry.o first => _start at image offset 0) -----
# MINIMAL 32-bit BOOTSTRAP (2026-11-11): the 64-bit kernel is the OS now,
# so kernel.bin links only the entry stub, the long-mode switcher and the
# boot32_min.cpp loader.  The old monolithic kernel.cpp (GUI/CLR/Shell/FS/
# net/AI in 32-bit) is retired from the build -- all of that lives in the
# KERNEL64_OBJS (gui64/clr64/mforms64/vfs64/win32_64/net64/...).
$(BUILD)/kernel.elf: $(BUILD)/entry.o $(BUILD)/switch32to64.o $(BUILD)/boot32_min.o linker.ld | $(BUILD)
	$(LD) $(LDFLAGS) -o $@ $(BUILD)/entry.o $(BUILD)/switch32to64.o $(BUILD)/boot32_min.o

$(BUILD)/boot32_min.o: boot32_min.cpp | $(BUILD)
	$(CC) $(CXXFLAGS) -O2 -c boot32_min.cpp -o $@

# ----- Extract flat kernel binary -----
$(BUILD)/kernel.bin: $(BUILD)/kernel.elf | $(BUILD)
	$(OBJCOPY) -O binary $< $@
	@sz=$$(stat -c%s $@); \
	 if [ $$sz -gt 589824 ]; then \
	   echo "*** ERROR: kernel.bin is $$sz bytes (> 576 KiB)."; \
	   echo "***        stage2.asm loads KERNEL_SECTORS=1152 sectors (576 KiB) and the"; \
	   echo "***        kernel loads at 0x10000, so it must end <= 0xA0000 (VGA MMIO hole)."; \
	   echo "***        The kernel would be silently truncated -- refusing to build."; \
	   rm -f $@; exit 1; \
	 elif [ $$sz -gt 530841 ]; then \
	   echo "    [warn] kernel.bin $$sz bytes: >90% of the 576 KiB load window"; \
	 fi

# =====================================================================
#  SFS (Simple File System) image generation
#  Packs files from sfs_files/ into a read-only FS image.
#  tools/tex_pack.py converts assets/*.png into sfs_files/tex_*.tex
#  (procedural fallback if an asset is missing) so the BIOS disk gets
#  detailed textures.  The UEFI disk keeps a texture-free SFS because
#  its SFS slot (LBA 800) is only ~224 sectors before the ESP (LBA 1024).
# =====================================================================
# Phase 5: compile the hot-swap plugin sources to NBC1 bytecode so the kernel
# can `plugin pm reload <name>` them straight out of the SFS volume.
# Names must stay <= 19 chars (SFS name[20]).
SKILL_SRCS := $(SFS_DIR)/theme_default.skill $(SFS_DIR)/calc.skill
SKILL_BCS  := $(patsubst $(SFS_DIR)/%.skill,$(SFS_DIR)/%.bc,$(SKILL_SRCS))

$(SFS_DIR)/%.bc: $(SFS_DIR)/%.skill tools/skillc.py | $(BUILD)
	$(PYTHON) tools/skillc.py $< $@

skillbc: $(SKILL_BCS)

# A wildcard prerequisite is NOT just "these files exist": GNU make looks
# for a rule for every one of them and REBUILDS it when its own inputs are
# newer.  Excluding .mex from the wildcard keeps a Forms.cs edit from
# re-running generated dotnet rules that are not reachable in this build;
# $(STANDALONE_MEX) (Demo.mex only) is listed explicitly below instead.
# sfs_gen.py still scans the whole directory, so untouched assets are
# packed unchanged into the SFS image.
SFS_WILD := $(filter-out $(SFS_DIR)/%.mex,$(wildcard $(SFS_DIR)/*))
SFS_WILD += $(wildcard $(SFS_DIR)/*/*) $(wildcard $(SFS_DIR)/*/*/*) $(wildcard assets/wallpapers/*)

# Ring-3 payload blobs MUST be defined BEFORE $(SFS_IMG): prerequisite
# lists are expanded immediately when the rule is read, so a variable
# defined later in the file would expand to NOTHING here (this exact
# bug silently shipped an SFS without the payloads).
BADPTR_BLOBS   := badptr badptr_low badptr_high badptr_kernel
BADPTR64_BLOBS := badptr64_null badptr64_low badptr64_high badptr64_kernel badptr64_unmapped ring64ok fork64
# spin64a/spin64b (agent: preempt64): PIT-preemption test payloads.  Each
# prints its marker (SPIN_A_TICK / SPIN_B_TICK) then spins ~5e6 cycles,
# forever.  Two resident copies + `preempt on` must interleave their
# markers; defined here (BEFORE $(SFS_IMG)) for the same reason as the
# BADPTR64_BLOBS line above (prerequisite lists expand immediately).
SPIN64_BLOBS   := spin64a spin64b
# wx64 (agent: harden64): W^X negative-test payload -- writes into its own
# RX code page and must #PF.  Defined here (BEFORE $(SFS_IMG)) for the same
# immediate-expansion reason as BADPTR64_BLOBS above.
WX64_BLOBS     := wx64
# libc64 (agent: libc64): the first REAL C program blob, built from usr64/.
# The variable MUST be defined here, before $(SFS_IMG): prerequisite lists
# expand immediately (see the BADPTR_BLOBS comment above).  The build rule
# itself lives in the "libc64" section further down (after ring64ok).
LIBC64_BLOB    := $(SFS_DIR)/hello64
# The stem-less "badptr" target cannot match the badptr% pattern rule
# (empty stems are not matched), so it gets its own explicit rule.
$(SFS_DIR)/badptr: tools/badptr.S | $(SFS_DIR)
	$(AS) $(ASFLAGS_ELF) tools/badptr.S -o $(BUILD)/badptr.o
	$(LD) -m elf_i386 -static -Ttext=$(USERDEMO_TEXT) -o $(BUILD)/badptr.elf $(BUILD)/badptr.o
	$(OBJCOPY) -O binary $(BUILD)/badptr.elf $@
$(SFS_IMG): $(SFS_WILD) $(STUB_STAGED) $(FONTVEC_STAGED) $(DRVTEST_V1_STAGED) $(DRVTEST_V2_STAGED) $(DRVIRQ_STAGED) $(DOS_COM_STAGED) tools/sfs_gen.py tools/tex_pack.py $(SKILL_BCS) $(SFS_DIR)/userdemo $(BADPTR_BLOBS:%=$(SFS_DIR)/%) $(BADPTR64_BLOBS:%=$(SFS_DIR)/%) $(SPIN64_BLOBS:%=$(SFS_DIR)/%) $(WX64_BLOBS:%=$(SFS_DIR)/%) $(LIBC64_BLOB) $(SFS_DIR)/hello.nex $(SFS_DIR)/apps.man $(SFS_DIR)/hello_win $(SFS_DIR)/hello_ring3 $(SFS_DIR)/monitor $(SFS_DIR)/about $(SFS_DIR)/desktop $(SFS_DIR)/calc $(SFS_DIR)/notepad $(SFS_DIR)/wifi $(SFS_DIR)/settings $(SFS_DIR)/files $(SFS_DIR)/linux $(SFS_DIR)/player $(SFS_EXTRA_MEX) | $(BUILD)
	$(PYTHON) tools/tex_pack.py
	$(PYTHON) tools/sfs_gen.py $(SFS_DIR) $@

$(BUILD)/sfs_uefi.img: $(SFS_WILD) tools/sfs_gen.py $(SFS_IMG) | $(BUILD)
	$(PYTHON) tools/sfs_gen.py $(SFS_DIR) $@ --exclude-fonts

# =====================================================================
#  Independent Linux user-space partition
#  Packs linux_root/ into its own SFS volume, written to the BIOS disk
#  at LINUX_SFS_LBA (after the main SFS volume, before the GGUF blob).
#  The kernel mounts it as a second SFS and `linux <file>` reads ELF
#  binaries from here first.
# =====================================================================
LINUX_ROOT     := linux_root
LINUX_SFS_IMG  := $(BUILD)/linux_sfs.img
# History: 25600 -> 25728 -> 27136 -> 27264.
# 2026-12-18 (M-067): SFS_LBA moved 7808 -> 8320 to fit the KerneTile rasterizer
# in kernel64.bin; 2026-12-19 (M-071) it moved 8320 -> 8448 for the L9 desktop
# compositor.  The main SFS is 17,808 sectors (9,117,696 B), so it needs
# LINUX_SFS_LBA >= 8448 + 17808 = 26,256.  27,264 (128-aligned) leaves
# 528,896 B of spare.  The kernel does NOT hard-code this LBA -- it is probed --
# so only this variable has to move.
LINUX_SFS_LBA  := 27264

# Stage 6 dynamic-link test guest + libc.so are both packed into the Linux
# SFS volume so `linux linux_dynlink` can load libc.so from there.
$(LINUX_SFS_IMG): $(LINUX_ROOT)/python $(LINUX_ROOT)/linux_argv $(LINUX_ROOT)/linux_net $(LINUX_ROOT)/linux_dynlink $(LINUX_ROOT)/libc.so $(LINUX_ROOT)/gnu_dynlink $(LINUX_ROOT)/libgnu.so $(wildcard $(LINUX_ROOT)/*) tools/sfs_gen.py | $(BUILD)
	$(PYTHON) tools/sfs_gen.py $(LINUX_ROOT) $@

sfs: $(SFS_IMG)

# =====================================================================
#  MiniPE apps  (real Windows PE binaries, cross-compiled with mingw-w64)
#
#  These are genuine PE images: MZ/PE header, import table, native entry
#  point.  They reach the screen only through the Win32 API exported by
#  win32.cpp, and the kernel loads them through the very same winapp path
#  as any other PE -- there is no special casing.
#
#  A PE names exactly one machine type in its COFF header, so the browser
#  ships as two images rather than one fat binary:
#      chrome.exe    amd64 PE32+  -> win64_run, 64-bit kernel
#      iexplore.exe  i386  PE32   -> win32_run, 32-bit kernel
#  launch_browser_pe() in gui.cpp tries Chrome first and falls back to
#  Internet Explorer, so the Browser icon works on either kernel.
#
#  i386 needs --entry=_PeMain (leading underscore) and --dynamicbase: the
#  code is not position independent, so the loader must have a .reloc
#  section to rebase onto its kmalloc'd image.  amd64 is RIP-relative and
#  needs no fixups at all.
#
#  Prebuilt binaries are committed under sfs_files/, so this target is
#  only needed after editing winpe/*.c:  make winpe
# =====================================================================
MINGW64 ?= x86_64-w64-mingw32-gcc
MINGW32 ?= i686-w64-mingw32-gcc
PEFLAGS  = -O2 -nostdlib -ffreestanding -fno-asynchronous-unwind-tables \
           -fno-ident -Wl,--subsystem,windows

#  The kernel is 32-bit only, so the amd64 half of this pair (chrome.exe)
#  has moved to .attic64/ and is no longer built.  iexplore.exe is the
#  browser, and MINGW64 is kept only so the attic can be rebuilt by hand.
.PHONY: winpe
winpe: winpe/iexplore.exe winpe/ntbrowser.exe winpe/notepad.exe
	$(call ensure-pkg, i686-w64-mingw32-gcc, $(PKG_MINGW))
	cp winpe/iexplore.exe $(SFS_DIR)/iexplore.exe
	$(PYTHON) tools/pe_gap.py winpe/iexplore.exe
	cp winpe/ntbrowser.exe $(SFS_DIR)/ntbrowser.exe
	$(PYTHON) tools/pe_gap.py winpe/ntbrowser.exe
	cp winpe/notepad.exe $(SFS_DIR)/notepad.exe
	$(PYTHON) tools/pe_gap.py winpe/notepad.exe

winpe/iexplore.exe: winpe/iexplore.c winpe/minipe.h
	$(MINGW32) $(PEFLAGS) -Wl,--entry=_PeMain -Wl,--dynamicbase \
	    -o $@ $< -lkernel32 -luser32 -lgdi32

# notepad.exe: stage-2 Win32 demo -- a real 32-bit GUI program with a
# white "edit" area and two BUTTON controls (Echo/Clear).  Proves the
# user32/gdi32 L1->L2 jump: genuine windows, controls and message loop.
winpe/notepad.exe: winpe/notepad.c
	$(MINGW32) $(PEFLAGS) -Wl,--entry=_WinMainCRTStartup -Wl,--dynamicbase \
	    -o $@ $< -lkernel32 -luser32 -lgdi32

# ntbrowser.exe: the real networked NT browser (fetches via minios.dll
# MiniHttpGet) + the mini integer JS subset (minijs.c) for <script> blocks.
winpe/ntbrowser.exe: winpe/ntbrowser.c winpe/minijs.c winpe/minijs.h winpe/minipe.h
	$(MINGW32) $(PEFLAGS) -Wl,--entry=_PeMain -Wl,--dynamicbase \
	    -o $@ winpe/ntbrowser.c winpe/minijs.c -lkernel32 -luser32 -lgdi32

# =====================================================================
#  C# managed apps  (real Roslyn compile -> flat .mex image for MiniCLR)
#  Requires the .NET SDK.  Assemblies are built with /nostdlib against
#  csharp/NexOS.Core so they contain zero AssemblyRef rows, letting
#  tools/mex_pack.py resolve every metadata token inside one file.
# =====================================================================
#  The SDK may live on the Windows side when building from WSL, in which
#  case dotnet.exe is reachable through the interop PATH.
CS_CORE  := csharp/NexOS.Core/Corelib.cs csharp/NexOS.Core/Sys.cs

#  Only ONE managed image ships: Demo.mex, whose rule comes from
#  tools/standalone_apps.mk (generated by tools/gen_standalone_apps.py).
#  The legacy Notepad / hello / shell .mex rules were removed together
#  with their sources; see git history if they ever need restoring.

csharp: $(STANDALONE_MEX)
	$(call ensure-pkg, dotnet, $(PKG_DOTNET))

# Backwards-compatible alias: there is now exactly one managed image.
csharp-all: $(STANDALONE_MEX_ALL)
	@echo "==> csharp-all: $(words $(STANDALONE_MEX_ALL)) standalone image(s) rebuilt"

# Cheap sanity check for the build scope (no compilation).
show-standalone:
	@echo "NEX_DEMO_ONLY      = $(NEX_DEMO_ONLY)"
	@echo "SHELL_MEX          = $(SHELL_MEX)  (no desktop shell ships)"
	@echo "STANDALONE_MEX     = $(words $(STANDALONE_MEX)) image(s): $(STANDALONE_MEX)"
	@echo "STANDALONE_MEX_ALL = $(words $(STANDALONE_MEX_ALL)) image(s)"
	@echo "SFS_EXTRA_MEX      = $(SFS_EXTRA_MEX)"
	@echo "SFS_WILD           = $(words $(SFS_WILD)) entries, $(words $(filter %.mex,$(SFS_WILD))) .mex (should be 0)"

# ----- ring-3 user demo (flat binary) for Foundation 0 test -----
# Linked at USER_BASE (0x04000000) so the identity-mapped user region
# executes it directly. Packed into SFS; the `user` command loads it.
USERDEMO_TEXT := 0x04000000
$(SFS_DIR)/userdemo: tools/userdemo.S | $(SFS_DIR)
	$(AS) $(ASFLAGS_ELF) tools/userdemo.S -o $(BUILD)/userdemo.o
	$(LD) -m elf_i386 -static -Ttext=$(USERDEMO_TEXT) -o $(BUILD)/userdemo.elf $(BUILD)/userdemo.o
	$(OBJCOPY) -O binary $(BUILD)/userdemo.elf $@

# Bad-pointer fault-survival payloads (NULL + low + high + kernel addrs).
# Each is a flat blob linked at USER_BASE, exactly like userdemo.
# Pattern rule: badptr, badptr_low, badptr_high, badptr_kernel each map to
# their own tools/badptr*.S; $(@F) is the basename used for intermediates.
BADPTR_BLOBS := badptr badptr_low badptr_high badptr_kernel
$(SFS_DIR)/badptr%: tools/badptr%.S | $(SFS_DIR)
	$(AS) $(ASFLAGS_ELF) tools/$(@F).S -o $(BUILD)/$(@F).o
	$(LD) -m elf_i386 -static -Ttext=$(USERDEMO_TEXT) -o $(BUILD)/$(@F).elf $(BUILD)/$(@F).o
	$(OBJCOPY) -O binary $(BUILD)/$(@F).elf $@

# 64-bit ring-3 payloads for the 64-bit kernel's user window
# (user64.cpp maps them at 0x8000000000, PML4[1] subtree).
BADPTR64_BLOBS := badptr64_null badptr64_low badptr64_high badptr64_kernel badptr64_unmapped ring64ok demand64
$(SFS_DIR)/badptr64%: tools/badptr64%.S | $(SFS_DIR)
	$(AS) $(AS64FLAGS) tools/$(@F).S -o $(BUILD)/$(@F).o
	$(LD) -m elf_x86_64 -static -Ttext=0x8000000000 -o $(BUILD)/$(@F).elf $(BUILD)/$(@F).o
	$(OBJCOPY64) -O binary $(BUILD)/$(@F).elf $@
# Package payloads (P1): the ring-3 programs a package manifest points at.
#   hello_win    - C payload (crt0.S + hello2.c) that opens a window
#   hello_ring3  - hand-written asm payload that only proves the gate
# Both link at the user window base like the blobs above; the build was a
# hand-run script until now (tools/pkg/build_hello*.sh keep the same steps
# for out-of-tree experiments).
PKG_CFLAGS64 := -x c -m64 -ffreestanding -fno-pic -fno-pie \
                -fno-stack-protector -fno-asynchronous-unwind-tables \
                -fno-builtin -mcmodel=large -O2 -Wall -Wextra
$(SFS_DIR)/hello_win: packages/apps/hello/payload/crt0.S packages/apps/hello/payload/hello2.c tools/pkg/payload_pages.py | $(SFS_DIR)
	$(AS) $(AS64FLAGS) $< -o $(BUILD)/hello2_crt0.o
	$(CC) $(PKG_CFLAGS64) -c packages/apps/hello/payload/hello2.c -o $(BUILD)/hello2.o
	$(LD) -m elf_x86_64 -static -nostdlib -Ttext=0x8000000000 \
	   -o $(BUILD)/hello_win.elf $(BUILD)/hello2_crt0.o $(BUILD)/hello2.o
	$(OBJCOPY64) -O binary $(BUILD)/hello_win.elf $@
	python3 tools/pkg/payload_pages.py $(BUILD)/hello_win.elf >> $@
	@first=$$(od -An -tx1 -N1 $@ | tr -d ' '); \
	 test "$$first" = "e8" || { echo "ERROR: hello_win entry not at offset 0"; exit 1; }

$(SFS_DIR)/hello_ring3: packages/apps/hello/ring3/hello.S | $(SFS_DIR)
	$(AS) $(AS64FLAGS) $< -o $(BUILD)/hello_ring3.o
	$(LD) -m elf_x86_64 -static -Ttext=0x8000000000 -o $(BUILD)/hello_ring3.elf $(BUILD)/hello_ring3.o
	$(OBJCOPY64) -O binary $(BUILD)/hello_ring3.elf $@

# Native app rewrites (P2): the managed .mex apps, redone as ring-3
# package payloads on the P2 window server.  Same shape as hello_win:
# per-package crt0 + one C payload + nexgfx.h (packages/payload_common).
MON_CFLAGS64 := -x c -m64 -ffreestanding -fno-pic -fno-pie \
                -fno-stack-protector -fno-asynchronous-unwind-tables \
                -fno-builtin -mcmodel=large -O2 -Wall -Wextra \
                -I packages/payload_common
define PKG_PAYLOAD_RULE
$(SFS_DIR)/$(1): packages/apps/$(2)/payload/crt0.S packages/apps/$(2)/payload/$(3).c packages/payload_common/nexgfx.h packages/payload_common/nexui.h packages/payload_common/nexfont_cjk.h packages/payload_common/nexfont_cjk_data.h tools/pkg/payload_pages.py | $(SFS_DIR)
	$$(AS) $$(AS64FLAGS) $$< -o $$(BUILD)/$(3)_crt0.o
	$$(CC) $$(MON_CFLAGS64) -c packages/apps/$(2)/payload/$(3).c -o $$(BUILD)/$(3).o
	$$(LD) -m elf_x86_64 -static -nostdlib -Ttext=0x8000000000 \
	   -o $$(BUILD)/$(1).elf $$(BUILD)/$(3)_crt0.o $$(BUILD)/$(3).o
	$$(OBJCOPY64) -O binary $$(BUILD)/$(1).elf $$@
	python3 tools/pkg/payload_pages.py $$(BUILD)/$(1).elf >> $$@
	@first=$$$$(od -An -tx1 -N1 $$@ | tr -d ' '); \
	 test "$$$$first" = "e8" || { echo "ERROR: $(1) entry not at offset 0"; exit 1; }
endef
$(eval $(call PKG_PAYLOAD_RULE,monitor,monitor,monitor))
$(eval $(call PKG_PAYLOAD_RULE,about,about,about))
$(eval $(call PKG_PAYLOAD_RULE,desktop,desktop,desktop))
# P2e ordinary applications (same native ring-3 payload shape).
$(eval $(call PKG_PAYLOAD_RULE,calc,calc,calc))
$(eval $(call PKG_PAYLOAD_RULE,notepad,notepad,notepad))
$(eval $(call PKG_PAYLOAD_RULE,wifi,wifi,wifi))
# P2h system applications (file manager + settings panel).
$(eval $(call PKG_PAYLOAD_RULE,files,files,files))
$(eval $(call PKG_PAYLOAD_RULE,settings,settings,settings))
# Linux guest launcher: a desktop icon that hands the screen to the guest
# (NEX_SYS_LXGUEST).  No window -- the guest console is the next screen.
$(eval $(call PKG_PAYLOAD_RULE,linux,linux,linux))
# M-064 media player: NV2 (QOI + PCM) decode + NEX_SYS_AUDIO_PLAY.
$(eval $(call PKG_PAYLOAD_RULE,player,player,player))
# M-065 MP3 playback: the payload vendors minimp3.h (public domain) next to
# player.c; touching the decoder must re-link the payload.
$(SFS_DIR)/player: packages/apps/player/payload/minimp3.h

$(SFS_DIR)/ring64ok: tools/ring64ok.S | $(SFS_DIR)
	$(AS) $(AS64FLAGS) tools/ring64ok.S -o $(BUILD)/ring64ok.o
	$(LD) -m elf_x86_64 -static -Ttext=0x8000000000 -o $(BUILD)/ring64ok.elf $(BUILD)/ring64ok.o
	$(OBJCOPY64) -O binary $(BUILD)/ring64ok.elf $@

# fork64 (agent: procsys64): fork/wait/exec test payload.
$(SFS_DIR)/fork64: tools/fork64.S | $(SFS_DIR)
	$(AS) $(AS64FLAGS) tools/fork64.S -o $(BUILD)/fork64.o
	$(LD) -m elf_x86_64 -static -Ttext=0x8000000000 -o $(BUILD)/fork64.elf $(BUILD)/fork64.o
	$(OBJCOPY64) -O binary $(BUILD)/fork64.elf $@

# spin64a / spin64b (agent: preempt64): PIT-preemption test payloads.
# Never-returning spin loops; see tools/spin64a.S for the contract.
$(SFS_DIR)/spin64a: tools/spin64a.S | $(SFS_DIR)
	$(AS) $(AS64FLAGS) tools/spin64a.S -o $(BUILD)/spin64a.o
	$(LD) -m elf_x86_64 -static -Ttext=0x8000000000 -o $(BUILD)/spin64a.elf $(BUILD)/spin64a.o
	$(OBJCOPY64) -O binary $(BUILD)/spin64a.elf $@
$(SFS_DIR)/spin64b: tools/spin64b.S | $(SFS_DIR)
	$(AS) $(AS64FLAGS) tools/spin64b.S -o $(BUILD)/spin64b.o
	$(LD) -m elf_x86_64 -static -Ttext=0x8000000000 -o $(BUILD)/spin64b.elf $(BUILD)/spin64b.o
	$(OBJCOPY64) -O binary $(BUILD)/spin64b.elf $@

# Demand paging test blob (probe64p variant)
$(SFS_DIR)/demand64: tools/demand64.S | $(SFS_DIR)
	$(AS) $(AS64FLAGS) tools/demand64.S -o $(BUILD)/demand64.o
	$(LD) -m elf_x86_64 -static -Ttext=0x8000000000 -o $(BUILD)/demand64.elf $(BUILD)/demand64.o
	$(OBJCOPY64) -O binary $(BUILD)/demand64.elf $@

# W^X negative-test payload (agent: harden64): the blob's own code page is
# mapped RX by user64.cpp, so the `mov byte [rax],0x90` below must fault.
$(SFS_DIR)/wx64: tools/wx64.S | $(SFS_DIR)
	$(AS) $(AS64FLAGS) tools/wx64.S -o $(BUILD)/wx64.o
	$(LD) -m elf_x86_64 -static -Ttext=0x8000000000 -o $(BUILD)/wx64.elf $(BUILD)/wx64.o
	$(OBJCOPY64) -O binary $(BUILD)/wx64.elf $@

# =====================================================================
#  libc64 -- REAL C programs in ring 3 (agent: libc64, usr64/ runtime)
# ---------------------------------------------------------------------
#  usr64/ is a freestanding C runtime for the 64-bit kernel's ring 3:
#      usr64/nexos.h    inline int-0x80 syscall wrappers
#                       (SYS_EXIT=1 / SYS_WRITE=4 / SYS_GETPID=20)
#      usr64/crt0.S     _start: xor ebp -> call main -> SYS_EXIT(rax)
#      usr64/libc.c     memcpy/memset/memmove/strlen/strcmp/strncmp/
#                       puts/printf (%s %d %i %u %x %c %%, width +
#                       zero-pad, chunked <=1 KiB writes; %n is
#                       deliberately NOT implemented)
#      usr64/hello64.c  first program: markers + stack pattern check
#
#  Flat-blob contract (kernel UNCHANGED, probe64 loads it verbatim):
#    * crt0.S is linked FIRST at -Ttext=0x8000000000, so _start is the
#      very first byte of .text;
#    * -fcf-protection=none (no .note.gnu.property) and
#      -fno-asynchronous-unwind-tables (no .eh_frame) plus
#      --build-id=none (no .note.gnu.build-id) mean no allocatable
#      section can sit at a lower LMA than .text -- objcopy -O binary
#      starts the flat file at the LOWEST LMA, therefore the first
#      byte of the blob is the first instruction (no padding anywhere);
#    * the recipe asserts _start is at 0x8000000000 (nm) and that the
#      blob's first byte is 0x31 ("xor ebp,ebp").
#  Loaded by `probe64 hello64` exactly like the asm blobs above; the
#  blob must stay below BLOB_MAX (64 KiB, user64.cpp authority).
# =====================================================================
LIBC64_CFLAGS := -x c -m64 -ffreestanding -fno-pic -fno-pie \
                 -fno-stack-protector -fno-stack-clash-protection \
                 -fno-asynchronous-unwind-tables -fcf-protection=none \
                 -fno-builtin -fno-tree-loop-distribute-patterns \
                 -mcmodel=large -O2 -Wall -Wextra -nostdlib -Iusr64

$(SFS_DIR)/hello64: usr64/crt0.S usr64/libc.c usr64/hello64.c usr64/nexos.h | $(SFS_DIR)
	$(AS) $(AS64FLAGS) usr64/crt0.S -o $(BUILD)/hello64_crt0.o
	$(CC) $(LIBC64_CFLAGS) -c usr64/libc.c -o $(BUILD)/hello64_libc.o
	$(CC) $(LIBC64_CFLAGS) -c usr64/hello64.c -o $(BUILD)/hello64_main.o
	$(LD) -m elf_x86_64 -static -nostdlib --build-id=none -e _start \
	   -T usr64/hello64.ld -o $(BUILD)/hello64.elf \
	   $(BUILD)/hello64_crt0.o $(BUILD)/hello64_libc.o $(BUILD)/hello64_main.o
	$(OBJCOPY64) -O binary $(BUILD)/hello64.elf $@
	@ent=$$(nm $(BUILD)/hello64.elf | awk '$$3=="_start"{print $$1}' | sed 's/^0*//'); \
	 test "$$ent" = "8000000000" || { echo "ERROR: hello64 _start at 0x$$ent, must be 0x8000000000 (entry == first byte of the flat blob)"; exit 1; }; \
	 first=$$(od -An -tx1 -N1 $@ | tr -d ' '); \
	 test "$$first" = "31" || { echo "ERROR: hello64 blob first byte $$first, expected 31 (xor ebp,ebp) -- entry padding?"; exit 1; }; \
	 echo "==> hello64 blob: $$(stat -c%s $@) bytes (BLOB_MAX 65536)"

# =====================================================================
#  NexOS native user programs (.nex) -- P1 basic runtime demo
#  Freestanding ELF32 linked at NEX_TEXT (0x08048000) -- the guest load
#  region INSIDE the 64-256 MiB PG_USER identity map that linux_run()
#  (linux_compat.cpp) lays out for the ELF image / brk / strings / stack /
#  mmap.  This keeps the guest clear of the 32-bit kernel boot stack, which
#  linker.ld reserves at 0x1800000 (24 MiB) -- loading a guest at the old
#  0x01800000 base overwrote the live kernel stack and corrupted the loader.
#  A minimal libc (usr/libc.c) supplies printf / malloc / free / string.
NEX_CC      ?= $(CC)
NEX_LD      ?= $(LD)
NEX_TEXT    := 0x08048000
NEX_CFLAGS  := -x c -m32 -ffreestanding -nostdlib -fno-stack-protector -fno-pic \
               -fno-pie -fno-asynchronous-unwind-tables -O2 -Wall -Wextra -Iusr
NEX_LDFLAGS := -m elf_i386 -nostdlib -Ttext=$(NEX_TEXT) -e _start

.PHONY: nex
nex: $(SFS_DIR)/hello.nex

$(SFS_DIR)/hello.nex: usr/libc.c usr/libc.h usr/hello.c | $(SFS_DIR)
	$(NEX_CC) $(NEX_CFLAGS) -c usr/libc.c -o $(BUILD)/nex_libc.o
	$(NEX_CC) $(NEX_CFLAGS) -c usr/hello.c -o $(BUILD)/nex_hello.o
	$(NEX_LD) $(NEX_LDFLAGS) $(BUILD)/nex_libc.o $(BUILD)/nex_hello.o -o $@
	@echo "==> NexOS app packed: $@ ($$(stat -c%s $@) bytes)"

# Linux-compat Python-subset interpreter (Milestone: "AI writes Hello world").
# Built as a freestanding ELF32 (same int 0x80 runtime as hello.nex) and
# dropped into the independent Linux partition (linux_root/) so `linux python
# hello_demo.py` loads it from there and opens its script from the main SFS.
$(LINUX_ROOT)/python: usr/libc.c usr/libc.h usr/python.c | $(LINUX_ROOT)
	$(NEX_CC) $(NEX_CFLAGS) -c usr/libc.c -o $(BUILD)/py_libc.o
	$(NEX_CC) $(NEX_CFLAGS) -c usr/python.c -o $(BUILD)/py_python.o
	$(NEX_LD) $(NEX_LDFLAGS) $(BUILD)/py_libc.o $(BUILD)/py_python.o -o $@
	@echo "==> Linux Python interpreter packed: $@ ($$(stat -c%s $@) bytes)"

# Stage 4 argv/envp transparency test (freestanding ELF32). Drops into the
# independent Linux partition so `linux linux_argv ...` loads it from there.
$(LINUX_ROOT)/linux_argv: usr/libc.c usr/libc.h usr/linux_argv.c | $(LINUX_ROOT)
	$(NEX_CC) $(NEX_CFLAGS) -c usr/libc.c -o $(BUILD)/argv_libc.o
	$(NEX_CC) $(NEX_CFLAGS) -c usr/linux_argv.c -o $(BUILD)/argv_linux_argv.o
	$(NEX_LD) $(NEX_LDFLAGS) $(BUILD)/argv_libc.o $(BUILD)/argv_linux_argv.o -o $@
	@echo "==> Linux argv/envp test packed: $@ ($$(stat -c%s $@) bytes)"

# Stage 5 Linux socket bridge test (freestanding ELF32). Connects to a host
# TCP echo server (10.0.2.2:18099 under QEMU user-net) via the 400-404
# socket syscalls and verifies the round-trip echo.
$(LINUX_ROOT)/linux_net: usr/libc.c usr/libc.h usr/linux_net.c | $(LINUX_ROOT)
	$(NEX_CC) $(NEX_CFLAGS) -c usr/libc.c -o $(BUILD)/lnxnet_libc.o
	$(NEX_CC) $(NEX_CFLAGS) -c usr/linux_net.c -o $(BUILD)/lnxnet_app.o
	$(NEX_LD) $(NEX_LDFLAGS) $(BUILD)/lnxnet_libc.o $(BUILD)/lnxnet_app.o -o $@
	@echo "==> Linux socket test packed: $@ ($$(stat -c%s $@) bytes)"

# Stage 6 shared C runtime (libc.so) + dynamically-linked test guest.
# libc.so is built -fPIC -shared (soname libc.so, sysv hash, BIND_NOW) so the
# in-kernel ELF dynamic linker (linux_compat.cpp) can map it and resolve the
# main's GLOB_DAT/PLT references against it.  _start is hidden in libc.c so
# the guest can supply its own _start (dynlink_crt.c) without a clash.
$(LINUX_ROOT)/libc.so: usr/libc_impl.c usr/libc.h | $(LINUX_ROOT)
	$(NEX_CC) $(NEX_CFLAGS) -fPIC -fno-plt -c usr/libc_impl.c -o $(BUILD)/libc_pic.o
	$(NEX_LD) -m elf_i386 -shared -nostdlib --soname=libc.so \
	          --hash-style=sysv -z now -o $@ $(BUILD)/libc_pic.o
	@echo "==> libc.so packed: $@ ($$(stat -c%s $@) bytes)"

# Dynamically-linked guest: PIE main that DT_NEEDED=libc.so.  Calls
# printf / nex_add through the GOT; the kernel linker loads it at 0x08048000
# and resolves the R_386_GLOB_DAT references against libc.so.
$(LINUX_ROOT)/linux_dynlink: usr/dynlink_crt.c usr/linux_dynlink.c usr/libc.h \
                             $(LINUX_ROOT)/libc.so | $(LINUX_ROOT)
	$(NEX_CC) -x c -m32 -ffreestanding -nostdlib -fno-stack-protector \
	          -fno-asynchronous-unwind-tables -O2 -Wall -Wextra -Iusr \
	          -fPIE -fno-plt -c usr/dynlink_crt.c -o $(BUILD)/dlcrt.o
	$(NEX_CC) -x c -m32 -ffreestanding -nostdlib -fno-stack-protector \
	          -fno-asynchronous-unwind-tables -O2 -Wall -Wextra -Iusr \
	          -fPIE -fno-plt -c usr/linux_dynlink.c -o $(BUILD)/dlink_app.o
	$(NEX_LD) -m elf_i386 -nostdlib -e _start --no-dynamic-linker -pie \
	          -L$(LINUX_ROOT) -o $@ $(BUILD)/dlcrt.o $(BUILD)/dlink_app.o -lc
	@echo "==> Linux dynamic-link test packed: $@ ($$(stat -c%s $@) bytes)"

# Stage 7 GNU_HASH test: a shared lib built with --hash-style=gnu (no SysV hash)
# plus a PIE guest that DT_NEEDED it.  Exercises the kernel's DT_GNU_HASH symbol
# lookup path (bloom filter + bucket chain).  Reuses the same guest runtime as
# the Stage 6 test but against a gnu-hash-only .so to prove the new code path.
$(LINUX_ROOT)/libgnu.so: usr/libc_impl.c usr/libc.h | $(LINUX_ROOT)
	$(NEX_CC) $(NEX_CFLAGS) -fPIC -fno-plt -c usr/libc_impl.c -o $(BUILD)/libgnu_pic.o
	$(NEX_LD) -m elf_i386 -shared -nostdlib --soname=libgnu.so \
	          --hash-style=gnu -z now -o $@ $(BUILD)/libgnu_pic.o
	@echo "==> libgnu.so (gnu hash) packed: $@ ($$(stat -c%s $@) bytes)"

$(LINUX_ROOT)/gnu_dynlink: usr/dynlink_crt.c usr/linux_dynlink.c usr/libc.h \
                            $(LINUX_ROOT)/libgnu.so | $(LINUX_ROOT)
	$(NEX_CC) -x c -m32 -ffreestanding -nostdlib -fno-stack-protector \
	          -fno-asynchronous-unwind-tables -O2 -Wall -Wextra -Iusr \
	          -fPIE -fno-plt -c usr/dynlink_crt.c -o $(BUILD)/gnudlcrt.o
	$(NEX_CC) -x c -m32 -ffreestanding -nostdlib -fno-stack-protector \
	          -fno-asynchronous-unwind-tables -O2 -Wall -Wextra -Iusr \
	          -fPIE -fno-plt -c usr/linux_dynlink.c -o $(BUILD)/gnudlink_app.o
	$(NEX_LD) -m elf_i386 -nostdlib -e _start --no-dynamic-linker -pie \
	          -L$(LINUX_ROOT) -o $@ $(BUILD)/gnudlcrt.o $(BUILD)/gnudlink_app.o -lgnu
	@echo "==> Linux GNU_HASH dynamic-link test packed: $@ ($$(stat -c%s $@) bytes)"

# =====================================================================
#  Disk image assembly
#  boot + stage2 + kernel (32-bit) + kernel64 + SFS at LBA 6144, padded to 4 MiB
# =====================================================================
$(IMG): $(BUILD)/boot.bin $(BUILD)/stage2.bin $(BUILD)/kernel.bin $(BUILD)/kernel64.bin $(SFS_IMG) $(LINUX_SFS_IMG) | $(BUILD)
	cat $(BUILD)/boot.bin $(BUILD)/stage2.bin $(BUILD)/kernel.bin > $@
	truncate -s 4M $@
	# GUARD: kernel64.bin lives in the gap between LBA 2048 and the SFS at
	# LBA $(SFS_LBA), and the 32-bit loader stages exactly KERNEL64_SECTORS
	# sectors of it (kernel.cpp).  Outgrow either bound and the failure is
	# SILENT: dd overwrites the filesystem, and/or the loader hands a
	# truncated image to switch_to_64bit() which triple-faults.  That is the
	# same "image grew into a hard-coded offset" class of bug as the 0x90000
	# boot-stack collision, so make it a build error instead of a mystery.
	@k64sz=$$(stat -c%s $(BUILD)/kernel64.bin); \
	 secs=$$(sed -n 's/^#define[[:space:]]*KERNEL64_SECTORS[[:space:]]*\([0-9]*\).*/\1/p' boot32_min.cpp | head -1); \
	 floor=$$(sed -n 's/^#define[[:space:]]*K64_STAGING_ADDR[[:space:]]*0x0*\([0-9A-Fa-f]*\)u.*/\1/p' boot32_min.cpp | head -1); \
	 [ -n "$$secs" ] && [ -n "$$floor" ] || { \
	   echo '*** ERROR: cannot read KERNEL64_SECTORS / K64_STAGING_ADDR from boot32_min.cpp'; \
	   echo '***        (renamed, or reformatted away from "#define NAME  <digits>" / "#define NAME  0x...u")'; \
	   echo '***        Both are fetched BEFORE this check.  $(( )) failure semantics vary by shell'; \
	   echo '***        AND invocation shape; [ -n ] does not (measured 7-cell matrix).'; \
	   exit 1; \
	 }; \
	 gap=$$(( ($(SFS_LBA) - 2048) * 512 )); \
	 lim=$$(( $$secs * 512 )); \
	 dest_lim=$$(( 0x$$floor - 0x100000 )); \
	 if [ $$k64sz -gt $$(( $$secs * 512 )) ]; then \
	   echo "*** ERROR: kernel64.bin ($$k64sz bytes) exceeds the KERNEL64_SECTORS window ($$(( $$secs * 512 )) bytes)."; \
	   echo "***        The 32-bit bootstrap can only stage that many sectors, so the image would be"; \
	   echo "***        truncated before switch_to_64bit() ever sees it."; \
	   exit 1; \
	 fi; \
	 if [ $$lim -gt $$gap ]; then lim=$$gap; fi; \
	 if [ $$lim -gt $$dest_lim ]; then lim=$$dest_lim; fi; \
	 if [ $$k64sz -gt $$dest_lim ]; then \
	   echo "*** ERROR: kernel64.bin is $$k64sz bytes; the 64-bit blit TARGET would end at $$(( 0x100000 + $$k64sz )) bytes and cross K64_STAGING_ADDR (0x$$floor)."; \
	   echo "***        The staging buffer is fixed at that address (boot32_min.cpp), so a larger target"; \
	   echo "***        overwrites the very source the blit reads (overlapping copy -> the tail comes"; \
	   echo "***        back as zero pages -- the failure recorded in switch32to64.asm)."; \
	   echo "***        TARGET-side ceiling = K64_STAGING_ADDR - 0x100000 = $$dest_lim bytes."; \
	   echo "***        Raise K64_STAGING_ADDR in boot32_min.cpp (keep it below .lmboot at 0x1800000)."; \
	   exit 1; \
	 fi; \
	 if [ $$k64sz -gt $$lim ]; then \
	   echo "*** ERROR: kernel64.bin is $$k64sz bytes but only $$lim bytes are reachable."; \
	   echo "***        KERNEL64_SECTORS=$$secs (kernel.cpp) => $$(( $$secs * 512 )) bytes;"; \
	   echo "***        LBA 2048..$(SFS_LBA) gap => $$gap bytes."; \
	   echo "***        Raise KERNEL64_SECTORS, and if it now exceeds the gap"; \
	   echo "***        also push SFS_LBA (Makefile) and stage2/boot_cd out of the way."; \
	   exit 1; \
	 fi; \
	 echo "    K64 fit:  $$k64sz / $$lim bytes ($$(( ($$lim - $$k64sz) / 512 )) spare sectors)"
	# Write the 64-bit (long-mode) kernel at LBA 2048 so the 32-bit
	# `switch` command can load it and transition to long mode.
	dd if=$(BUILD)/kernel64.bin of=$@ bs=512 seek=2048 conv=notrunc 2>/dev/null
	# (The 32-bit AI inference module is gone: the 64-bit kernel owns AI --
	# gguf_infer64/gguf_loader64 load the embedded model blob at LBA 16384
	# directly in long mode.  No runtime module on the 32-bit side.)
	# GUARD: the SFS volume must fit between SFS_LBA and LINUX_SFS_LBA, else the
	# dd below silently writes over the Linux partition (and the Linux dd then
	# overwrites the SFS tail).  That is how a user-added wallpaper "vanished":
	# the tex_wp*.tex files at the end of the volume were clobbered, so the host
	# could not load them.  Fail the build instead of corrupting the image.
	@sfsz=$$(stat -c%s $(SFS_IMG)); slot=$$(( ($(LINUX_SFS_LBA) - $(SFS_LBA)) * 512 )); \
	 if [ $$sfsz -gt $$slot ]; then \
	   echo "*** ERROR: SFS volume is $$sfsz bytes but its slot is only $$slot bytes"; \
	   echo "***        ($(SFS_LBA)..$(LINUX_SFS_LBA)); it would overwrite the Linux partition."; \
	   echo "***        Remove some wallpapers or let tools/tex_pack.py shrink them."; \
	   exit 1; \
	 fi; \
	 echo "    SFS fit:  $$sfsz / $$slot bytes ($$(( ($$slot - $$sfsz) / 1024 )) KiB spare)"
	# Write SFS image at LBA 6144
	dd if=$(SFS_IMG) of=$@ bs=512 seek=$(SFS_LBA) conv=notrunc 2>/dev/null
	# Write the independent Linux user-space partition after the main SFS
	dd if=$(LINUX_SFS_IMG) of=$@ bs=512 seek=$(LINUX_SFS_LBA) conv=notrunc 2>/dev/null
	@echo "==> BIOS Image built: $(IMG) ($$(stat -c%s $@) bytes)"
	@echo "    Kernel32: $$(stat -c%s $(BUILD)/kernel.bin) bytes"
	@echo "    Kernel64: $$(stat -c%s $(BUILD)/kernel64.bin) bytes at LBA 2048"
	@echo "    SFS:      $$(stat -c%s $(SFS_IMG)) bytes at LBA $(SFS_LBA)"
	@echo "    Linux FS: $$(stat -c%s $(LINUX_SFS_IMG)) bytes at LBA $(LINUX_SFS_LBA)"
	@# The GGUF weights are NOT part of the system image any more: they live on
	@# the DATA disk (IDE secondary) so that a kernel build never writes
	@# 400 MB through the shared folder.  Use 'make model-pack' to build the
	@# data disk, then tools/sync_data_disk.ps1 to push it into the VM.
	@echo "    Model:    external (data disk LBA $(MODEL_LBA)) - run 'make model-pack'"

# =====================================================================
#  model-pack -- build the DATA disk that carries the GGUF weights
# =====================================================================
# The output is build/data_disk.raw, a RAW disk image with:
#   LBA 900..16116   the MKFS filesystem (seeded from the live data disk so
#                    user data -- sessions, shortcuts, saved files -- survives)
#   LBA $(MODEL_LBA)  the NEXMODL2 descriptor
#   LBA $(MODEL_LBA)+1..  the GGUF payload
#
# Push it into the VM with:  pwsh -File tools/sync_data_disk.ps1
#
# The write is streamed, so this runs on the Windows host too and never needs
# 512 MiB of RAM.
DATA_SEED ?= $(BUILD)/data_vbox.vdi
model-pack:
	@if [ ! -f "$(MODEL_GGUF)" ]; then echo "*** MODEL_GGUF not found: $(MODEL_GGUF)"; exit 1; fi
	@echo "==> model-pack: $(MODEL_GGUF) -> $(BUILD)/data_disk.raw ($(DATA_DISK_MB) MiB disk, descriptor at LBA $(MODEL_LBA))"
	@python3 tools/make_data_disk.py --size-mb $(DATA_DISK_MB) \
		--model "$(MODEL_GGUF)" --model-lba $(MODEL_LBA) \
		--seed "$(DATA_SEED)" --out "$(BUILD)/data_disk.raw"
	@echo "==> data disk ready: $(BUILD)/data_disk.raw"
	@python3 tools/check_data_disk.py $(BUILD)/data_disk.raw
	@echo "    sync it into VirtualBox with: pwsh -NoProfile -File tools/sync_data_disk.ps1"

# =====================================================================
#  UEFI boot path
# =====================================================================

# ----- Compile UEFI bootloader C -----
$(BUILD)/bootuefi.o: uefi/bootuefi.c | $(BUILD)
	@if [ ! -e "$(EFI_CRT0)" ]; then \
	  echo "[wsl] gnu-efi not installed -- installing $(PKG_GNUEFI) ..."; \
	  sudo apt-get update -qq && sudo apt-get install -y -qq $(PKG_GNUEFI) || \
	    { echo "!! failed; run: sudo apt-get install $(PKG_GNUEFI)"; exit 1; }; \
	fi
	$(CC) -m64 $(EFI_CFLAGS) -I. -c $< -o $@

# ----- Assemble UEFI mode-transition stub -----
$(BUILD)/enter_kernel_uefi.o: uefi/enter_kernel.S | $(BUILD)
	$(CC) -m64 -c $< -o $@

# ----- Assemble RIP-relative embedded kernel accessor (avoids PE32+ relocation issues) -----
$(BUILD)/get_embedded_uefi.o: uefi/get_embedded.S | $(BUILD)
	$(CC) -m64 -c $< -o $@

# ----- Generate relocatable object with kernel.bin embedded (avoids OVMF FAT12 bug) -----
$(BUILD)/kernel_blob.o: $(BUILD)/kernel.bin | $(BUILD)
	cp $< $(BUILD)/kernel.blob
	$(LD) -r -b binary -o $@ $(BUILD)/kernel.blob

# ----- 64-bit kernel blob (RAM-staged for the 32-bit `switch64` path; the
#       kernel's own ATA read returns zeros under UEFI/AHCI) -----
$(BUILD)/kernel64_blob.o: $(BUILD)/kernel64.bin | $(BUILD)
	cp $< $(BUILD)/kernel64.blob
	$(LD) -r -b binary -o $@ $(BUILD)/kernel64.blob

# ----- SFS image blob (RAM-staged: AHCI machines cannot PIO-read the disk, so
#       Sfs::init() would never find the superblock and the shell stays black) -----
$(BUILD)/sfs_blob.o: $(SFS_IMG) | $(BUILD)
	cp $< $(BUILD)/sfs.blob
	$(LD) -r -b binary -o $@ $(BUILD)/sfs.blob

# ----- Build BOOTX64.EFI (gnu-efi-FREE path) -----
# Delegates to tools/build_bootx64_efi.sh (uefi/gf_inc + efi_min.c/crt0_min.S
# + tools/elf2efi.py, host gcc/ld).  The old gnu-efi link (bootx64.so +
# gen_reloc.py) produced a PE that OVMF loaded but faulted with #UD; this
# fully position-independent PE boots.  It embeds the kernel + kernel64 + SFS
# blobs, which bootuefi.c RAM-stages (AHCI PIO cannot read the disk).
# The bootuefi.o / enter_kernel_uefi.o / get_embedded_uefi.o rules above stay
# because the isolated `uefi-diag` target still uses them.
$(BUILD)/BOOTX64.EFI: uefi/bootuefi.c uefi/efi_min.c uefi/crt0_min.S \
		uefi/enter_kernel.S uefi/get_embedded.S uefi/efi_min.lds \
		tools/elf2efi.py tools/build_bootx64_efi.sh \
		$(BUILD)/kernel.bin $(BUILD)/kernel64.bin $(SFS_IMG) | $(BUILD)
	bash tools/build_bootx64_efi.sh

# ----- Build ESP (EFI System Partition) image with bootloader + kernels -----
# Uses FAT16 format (16 MiB) for El Torito CD boot (removable media = FAT12/16 OK).
# boot-load-size = 32768 (16MB / 512) fits in 16-bit El Torito field.
# VirtualBox UEFI: FAT16 + non-zero boot-load-size + ISO9660 fallback = compatible.
$(BUILD)/esp.img: $(BUILD)/BOOTX64.EFI $(BUILD)/kernel.bin $(SFS_IMG) | $(BUILD)
	$(call ensure-pkg, mformat, $(PKG_MTOOLS))
	dd if=/dev/zero of=$@ bs=1M count=16 2>/dev/null
	$(MFORMAT) -i $@ ::
	$(MMD)     -i $@ ::/EFI
	$(MMD)     -i $@ ::/EFI/BOOT
	$(MCOPY)   -i $@ $(BUILD)/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
	$(MCOPY)   -i $@ $(BUILD)/kernel.bin   ::/kernel.bin
	@echo "==> ESP image built: $(BUILD)/esp.img ($$(stat -c%s $@) bytes, FAT16)"

# ----- Combined UEFI disk image (GPT + ESP + SFS) -----
# Uses GPT partition table so OVMF/VirtualBox can find the ESP.
# Layout (must mirror make_gpt_uefi.py):
#   LBA 0:      Protective MBR
#   LBA 1:      GPT header
#   LBA 2-33:   GPT partition entry array
#   LBA 34-2047: Unused (gap)
#   LBA 2048:   kernel64.bin (raw; read by the 32-bit kernel's `switch64`)
#   LBA 4096:   SFS image (raw; UEFI also RAM-stages SFS, this is a fallback)
#   LBA 16384+: ESP partition (FAT16, contains BOOTX64.EFI at /EFI/BOOT/BOOTX64.EFI)
$(UEFI_IMG): $(BUILD)/esp.img $(BUILD)/sfs_uefi.img $(BUILD)/kernel64.bin tools/make_gpt_uefi.py | $(BUILD)
	$(PYTHON) tools/make_gpt_uefi.py $(BUILD)/esp.img $@ $(BUILD)/kernel64.bin $(BUILD)/sfs_uefi.img
	@echo "==> UEFI Image built: $(UEFI_IMG) ($$(stat -c%s $@) bytes)"

# ----- Top-level UEFI build target -----
uefi: $(UEFI_IMG)

# =====================================================================
#  UEFI diagnostic build (white-line hunter)
#  Isolated from the normal `uefi` target.  Compiles gui.cpp with -DFB_DIAG
#  (adds gui_fb_diag() + fb_diag_probe() that run at gui_enter and halt) and
#  bootuefi.c with -DFB_DIAG (adds the [GOPF] serial log).  The diag kernel is
#  linked with gui_diag.o in place of gui.o, temporarily substituted into the
#  embedded kernel blob, then the normal kernel.blob/kernel_blob.o are restored
#  so the `uefi` target is never touched.
#  Output: build/os_uefi_diag.img (auto-boots as BOOTX64.EFI on real hw).
#  Use:   make uefi-diag [FB_TEST=1|2|3]
# =====================================================================
UEFI_DIAG_IMG := $(BUILD)/os_uefi_diag.img

DIAG_CXX := $(CC) $(CXXFLAGS) -DFB_DIAG
ifdef FB_TEST
DIAG_CXX += -DFB_TEST=$(FB_TEST)
endif

$(BUILD)/gui_diag.o: gui.cpp gui_selftest.cpp src/gui/gui_legacy.cpp src/gui/gfx_engine.h src/gui/gfx_engine.cpp  src/gui/gfx_graphics.inc  src/gui/gfx_draw.inc | $(BUILD)
	$(DIAG_CXX) -I. -c gui.cpp -o $@

$(BUILD)/bootuefi_diag.o: uefi/bootuefi.c | $(BUILD)
	$(CC) $(EFI_CFLAGS) -DFB_DIAG -c uefi/bootuefi.c -o $@

$(BUILD)/kernel_diag.elf: $(BUILD)/entry.o $(BUILD)/switch32to64.o $(BUILD)/kernel.o $(BUILD)/divdi3.o $(BUILD)/ai_engine.o $(BUILD)/skill.o $(BUILD)/gguf.o $(BUILD)/net.o $(BUILD)/gui_diag.o $(BUILD)/gfx_engine.o $(BUILD)/font_vec.o $(BUILD)/winloader.o $(BUILD)/win32.o $(BUILD)/linux_compat.o $(BUILD)/gdt.o $(BUILD)/syscall.o $(BUILD)/proc.o $(BUILD)/vfs.o $(BUILD)/perm.o $(BUILD)/clr.o $(BUILD)/mforms.o $(BUILD)/bootsplash.o $(BUILD)/intel_cursor.o $(BUILD)/svga.o | $(BUILD)
	$(LD) $(LDFLAGS) -o $@ $^

$(BUILD)/kernel_diag.bin: $(BUILD)/kernel_diag.elf | $(BUILD)
	$(OBJCOPY) -O binary $< $@

# Rebuild the embedded blob with the DIAG kernel, link, then restore the
# normal kernel blob + object so `make uefi` stays intact.
$(BUILD)/bootx64_diag.so: $(BUILD)/bootuefi_diag.o $(BUILD)/enter_kernel_uefi.o $(BUILD)/get_embedded_uefi.o $(BUILD)/kernel_diag.bin | $(BUILD)
	cp -f $(BUILD)/kernel_diag.bin $(BUILD)/kernel.blob
	$(LD) -r -b binary -o $(BUILD)/kernel_blob.o $(BUILD)/kernel.blob
	$(LD) $(EFI_LDFLAGS) $(BUILD)/bootuefi_diag.o $(BUILD)/enter_kernel_uefi.o $(BUILD)/get_embedded_uefi.o $(BUILD)/kernel_blob.o -o $@ -lefi -lgnuefi
	cp -f $(BUILD)/kernel.bin $(BUILD)/kernel.blob
	$(LD) -r -b binary -o $(BUILD)/kernel_blob.o $(BUILD)/kernel.blob

$(BUILD)/BOOTX64_DIAG.EFI: $(BUILD)/bootx64_diag.so tools/gen_reloc.py | $(BUILD)
	$(OBJCOPY) -j .text -j .sdata -j .data -j .dynamic -j .dynsym -j .dynstr --target=efi-app-x86_64 $< $@
	$(PYTHON) tools/gen_reloc.py $(BUILD)/bootx64_diag.so $@

$(BUILD)/esp_diag.img: $(BUILD)/BOOTX64_DIAG.EFI $(BUILD)/kernel_diag.bin $(SFS_IMG) | $(BUILD)
	$(call ensure-pkg, mformat, $(PKG_MTOOLS))
	dd if=/dev/zero of=$@ bs=1M count=16 2>/dev/null
	$(MFORMAT) -i $@ ::
	$(MMD)     -i $@ ::/EFI
	$(MMD)     -i $@ ::/EFI/BOOT
	$(MCOPY)   -i $@ $(BUILD)/BOOTX64_DIAG.EFI ::/EFI/BOOT/BOOTX64.EFI
	$(MCOPY)   -i $@ $(BUILD)/kernel_diag.bin   ::/kernel.bin

$(UEFI_DIAG_IMG): $(BUILD)/esp_diag.img $(BUILD)/sfs_uefi.img $(BUILD)/kernel64.bin tools/make_gpt_uefi.py | $(BUILD)
	$(PYTHON) tools/make_gpt_uefi.py $(BUILD)/esp_diag.img $@ $(BUILD)/kernel64.bin $(BUILD)/sfs_uefi.img

uefi-diag: $(UEFI_DIAG_IMG)
	@echo "==> UEFI diagnostic image: $(UEFI_DIAG_IMG)"

# =====================================================================
#  Boot-logo load verification (kernel-level early logo)
#  Independent chain: a kernel compiled with -DBOOT_LOGO_TEST draws a
#  NexOS boot logo in kmain as the FIRST graphics-mode action (before the
#  GUI compositor).  Lets you triage real hardware: logo visible => kernel
#  loaded + framebuffer writable; no logo => kernel never reached graphics.
#  Does NOT touch the normal kernel.o / gui.o / kernel.bin / kernel.blob.
#  Output: build/os_uefi_logo.img (auto-boots as BOOTX64.EFI on real hw).
#  Use:   make boot-logo
# =====================================================================
UEFI_LOGO_IMG := $(BUILD)/os_uefi_logo.img

$(BUILD)/kernel_logo.o: kernel.cpp | $(BUILD)
	$(CC) $(CXXFLAGS) -DBOOT_LOGO_TEST -c kernel.cpp -o $@

$(BUILD)/kernel_logo.elf: $(BUILD)/entry.o $(BUILD)/switch32to64.o $(BUILD)/kernel_logo.o $(BUILD)/divdi3.o $(BUILD)/ai_engine.o $(BUILD)/gguf.o $(BUILD)/net.o $(BUILD)/gui.o $(BUILD)/gfx_engine.o $(BUILD)/winloader.o $(BUILD)/win32.o $(BUILD)/linux_compat.o $(BUILD)/gdt.o $(BUILD)/syscall.o $(BUILD)/proc.o $(BUILD)/vfs.o $(BUILD)/perm.o $(BUILD)/clr.o $(BUILD)/mforms.o $(BUILD)/bootsplash.o $(BUILD)/intel_cursor.o $(BUILD)/svga.o | $(BUILD)
	$(LD) $(LDFLAGS) -o $@ $^

$(BUILD)/kernel_logo.bin: $(BUILD)/kernel_logo.elf | $(BUILD)
	$(OBJCOPY) -O binary $< $@

# Embed the logo kernel into the blob, link, then restore the normal kernel
# blob + object so `make uefi` stays intact.
$(BUILD)/bootx64_logo.so: $(BUILD)/bootuefi.o $(BUILD)/enter_kernel_uefi.o $(BUILD)/get_embedded_uefi.o $(BUILD)/kernel_logo.bin | $(BUILD)
	cp -f $(BUILD)/kernel_logo.bin $(BUILD)/kernel.blob
	$(LD) -r -b binary -o $(BUILD)/kernel_blob.o $(BUILD)/kernel.blob
	$(LD) $(EFI_LDFLAGS) $(BUILD)/bootuefi.o $(BUILD)/enter_kernel_uefi.o $(BUILD)/get_embedded_uefi.o $(BUILD)/kernel_blob.o -o $@ -lefi -lgnuefi
	cp -f $(BUILD)/kernel.bin $(BUILD)/kernel.blob
	$(LD) -r -b binary -o $(BUILD)/kernel_blob.o $(BUILD)/kernel.blob

$(BUILD)/BOOTX64_LOGO.EFI: $(BUILD)/bootx64_logo.so tools/gen_reloc.py | $(BUILD)
	$(OBJCOPY) -j .text -j .sdata -j .data -j .dynamic -j .dynsym -j .dynstr --target=efi-app-x86_64 $< $@
	$(PYTHON) tools/gen_reloc.py $(BUILD)/bootx64_logo.so $@

$(BUILD)/esp_logo.img: $(BUILD)/BOOTX64_LOGO.EFI $(BUILD)/kernel_logo.bin $(SFS_IMG) | $(BUILD)
	$(call ensure-pkg, mformat, $(PKG_MTOOLS))
	dd if=/dev/zero of=$@ bs=1M count=16 2>/dev/null
	$(MFORMAT) -i $@ ::
	$(MMD)     -i $@ ::/EFI
	$(MMD)     -i $@ ::/EFI/BOOT
	$(MCOPY)   -i $@ $(BUILD)/BOOTX64_LOGO.EFI ::/EFI/BOOT/BOOTX64.EFI
	$(MCOPY)   -i $@ $(BUILD)/kernel_logo.bin   ::/kernel.bin

$(UEFI_LOGO_IMG): $(BUILD)/esp_logo.img $(BUILD)/sfs_uefi.img $(BUILD)/kernel64.bin tools/make_gpt_uefi.py | $(BUILD)
	$(PYTHON) tools/make_gpt_uefi.py $(BUILD)/esp_logo.img $@ $(BUILD)/kernel64.bin $(BUILD)/sfs_uefi.img

boot-logo: $(UEFI_LOGO_IMG)
	@echo "==> UEFI boot-logo verification image: $(UEFI_LOGO_IMG)

# =====================================================================
#  Text-boot BIOS image (auto-GUI OFF) for headless security tests
#  Builds kernel.cpp with -DTEXT_BOOT so g_auto_gui defaults to 0: the OS
#  boots into the textual shell (text login, keyboard goes to the shell),
#  while VBE stays active so `winapp <file.exe>` still enters the GUI on
#  demand.  This is what test_perm_failsafe.py and test_win32_robust.py
#  need -- they type commands at the shell and screendump the framebuffer,
#  neither of which works once the OS boots straight into the desktop.
#  Mirrors the kernel_logo.o pattern.  Does NOT touch kernel.o / kernel.bin
#  / os.img, so the default auto-GUI image is unchanged.
#  Output: build/os_textboot.img   Use:  make textboot
# =====================================================================
TEXTBOOT_IMG := $(BUILD)/os_textboot.img

$(BUILD)/kernel_textboot.o: kernel.cpp | $(BUILD)
	$(CC) $(CXXFLAGS) -DTEXT_BOOT -c kernel.cpp -o $@

$(BUILD)/kernel_textboot.elf: $(BUILD)/entry.o $(BUILD)/switch32to64.o $(BUILD)/kernel_textboot.o $(BUILD)/divdi3.o $(BUILD)/ai_engine.o $(BUILD)/ai_plugin.o $(BUILD)/kb.o $(BUILD)/skill.o $(BUILD)/gguf.o $(BUILD)/net.o $(BUILD)/distnet.o $(BUILD)/silent_telemetry.o $(BUILD)/gui.o $(BUILD)/gfx_engine.o $(BUILD)/font_vec.o $(BUILD)/addrman.o $(BUILD)/winloader.o $(BUILD)/win32.o $(BUILD)/linux_compat.o $(BUILD)/linux_compat.o $(BUILD)/gdt.o $(BUILD)/syscall.o $(BUILD)/proc.o $(BUILD)/vfs.o $(BUILD)/perm.o $(BUILD)/clr.o $(BUILD)/mforms.o $(BUILD)/bootsplash.o $(BUILD)/intel_cursor.o $(BUILD)/svga.o $(BUILD)/nexos_ai.o $(BUILD)/systemalgo.o $(BUILD)/knowledge_base.o $(BUILD)/dos_prim_kernel.o $(BUILD)/dos_int21.o $(BUILD)/dos_psp.o $(BUILD)/dos_exec.o $(BUILD)/dos_int21_isr.o $(PLUGIN_OBJS) $(DRIVER_FW_OBJS) linker.ld | $(BUILD)
	$(LD) $(LDFLAGS) -o $@ $(BUILD)/entry.o $(BUILD)/switch32to64.o $(BUILD)/kernel_textboot.o $(BUILD)/divdi3.o $(BUILD)/ai_engine.o $(BUILD)/ai_plugin.o $(BUILD)/kb.o $(BUILD)/skill.o $(BUILD)/gguf.o $(BUILD)/net.o $(BUILD)/distnet.o $(BUILD)/silent_telemetry.o $(BUILD)/gui.o $(BUILD)/gfx_engine.o $(BUILD)/font_vec.o $(BUILD)/addrman.o $(BUILD)/winloader.o $(BUILD)/win32.o $(BUILD)/linux_compat.o $(BUILD)/gdt.o $(BUILD)/syscall.o $(BUILD)/proc.o $(BUILD)/vfs.o $(BUILD)/perm.o $(BUILD)/clr.o $(BUILD)/mforms.o $(BUILD)/bootsplash.o $(BUILD)/intel_cursor.o $(BUILD)/svga.o $(BUILD)/nexos_ai.o $(BUILD)/systemalgo.o $(BUILD)/knowledge_base.o $(PLUGIN_OBJS) $(DRIVER_FW_OBJS)

$(BUILD)/kernel_textboot.bin: $(BUILD)/kernel_textboot.elf | $(BUILD)
	$(OBJCOPY) -O binary $< $@
	@sz=$$(stat -c%s $@); \
	 if [ $$sz -gt 622592 ]; then \
	   echo "*** ERROR: kernel_textboot.bin is $$sz bytes (> 608 KiB / 0x98000)."; \
	   echo "***        stage2.asm loads only KERNEL_SECTORS=1216 sectors."; \
	   rm -f $@; exit 1; \
	 elif [ $$sz -gt 560332 ]; then \
	   echo "    [warn] kernel_textboot.bin $$sz bytes: >90% of the 608 KiB load window"; \
	 fi

# Same BIOS disk layout as os.img, but with the text-boot kernel.
$(TEXTBOOT_IMG): $(BUILD)/boot.bin $(BUILD)/stage2.bin $(BUILD)/kernel_textboot.bin $(BUILD)/kernel64.bin $(SFS_IMG) $(LINUX_SFS_IMG) | $(BUILD)
	cat $(BUILD)/boot.bin $(BUILD)/stage2.bin $(BUILD)/kernel_textboot.bin > $@
	truncate -s 4M $@
	dd if=$(BUILD)/kernel64.bin of=$@ bs=512 seek=2048 conv=notrunc 2>/dev/null
	dd if=$(SFS_IMG) of=$@ bs=512 seek=$(SFS_LBA) conv=notrunc 2>/dev/null
	dd if=$(LINUX_SFS_IMG) of=$@ bs=512 seek=$(LINUX_SFS_LBA) conv=notrunc 2>/dev/null
	@echo "==> Linux FS written at LBA $(LINUX_SFS_LBA)"
	@# NOTE: deliberately NO model embedding here.  The text-boot image is a
	@# headless shell-test vehicle; embedding the 941 MB test_model.gguf
	@# bloats it to ~1 GB and blows the C: drive when test scripts copy it.
	@echo "==> Text-boot BIOS Image built: $(TEXTBOOT_IMG) ($$(stat -c%s $@) bytes)"

textboot: $(TEXTBOOT_IMG)
	@echo "==> Text-boot image ready: $(TEXTBOOT_IMG)"

# =====================================================================
#  64-bit (long mode) verification
# ---------------------------------------------------------------------
#  USE qemu-system-x86_64, NOT qemu-system-i386.
#
#  qemu-system-i386 is a 32-bit-ONLY target: its CPU model advertises no
#  long mode, so the kernel's wrmsr(EFER.LME) is silently discarded.  The
#  CPU then stays in legacy 32-bit PAE with CR4.PAE=1 and CR3 pointing at
#  the 64-bit tables -- which it decodes as a PDPT -- and the first stack
#  push inside switch_to_64bit() page-faults (e=0x0002, CR2 in .lmboot)
#  and triple-faults.  Every historical "64-bit works" claim came from an
#  i386 run that could never have entered long mode at all; the kernel
#  now checks CPUID.80000001:EDX.LM first and refuses with a clear message
#  instead of dying.
#
#  Log in as root/admin, run "switch", then look for
#      [K64-1] kmain64 entered
# =====================================================================
verify64: $(TEXTBOOT_IMG)
	@echo "==> Booting text shell under qemu-system-x86_64 (long-mode capable)"
	@echo "    log in as root/admin, then type: switch"
	@echo "    serial log: $(BUILD)/serial64.txt"
	qemu-system-x86_64 -m 512 -drive file=$(TEXTBOOT_IMG),format=raw,if=ide \
	  -display none -serial file:$(BUILD)/serial64.txt -no-reboot

# =====================================================================
#  ISO build (BIOS no-emulation + UEFI for CD/DVD and USB)
#  - BIOS:  El Torito no-emulation (boot_cd.asm reads kernel from CD)
#  - UEFI:  El Torito no-emulation (esp.img with BOOTX64.EFI)
#  - GPT:   ESP appended as partition 2 for UEFI USB boot
# =====================================================================

# ----- CD boot sector (no-emulation, 2048-byte CD sectors) -----
$(BUILD)/boot_cd.bin: boot_cd.asm | $(BUILD)
	$(AS) $(ASFLAGS_BIN) boot_cd.asm -o $@

# ----- Texture-free SFS for the CD/ISO boot path -----
# The BIOS CD boot has no ATA disk to hold SFS, so boot_cd.asm streams this
# image off the CD into high RAM.  Textures (tex_*) are only used by the
# native fallback drawer, never by the managed C# shell, so they are excluded
# to keep the embedded image small.
$(BUILD)/sfs_cd.img: $(SFS_WILD) tools/sfs_gen.py tools/tex_pack.py | $(BUILD)
	$(PYTHON) tools/tex_pack.py
	$(PYTHON) tools/sfs_gen.py $(SFS_DIR) $@ --exclude-tex

# ----- CD boot image (boot_cd.bin + kernel + texture-free SFS, 2048-byte aligned) -----
$(BUILD)/cd_boot.img: $(BUILD)/boot_cd.bin $(BUILD)/kernel.bin $(BUILD)/sfs_cd.img tools/make_cd_boot.py | $(BUILD)
	$(PYTHON) tools/make_cd_boot.py $(BUILD)/boot_cd.bin $(BUILD)/kernel.bin $@ $(BUILD)/sfs_cd.img

# ----- Prepare ISO root directory -----
# Includes /EFI/BOOT/BOOTX64.EFI in ISO9660 filesystem as a fallback for
# VirtualBox UEFI (Bug #19910: ISO9660 driver interferes with El Torito boot).
# Also includes kernel binaries for direct UEFI loading.
$(ISO_ROOT)/boot/cd_boot.img: $(BUILD)/cd_boot.img | $(ISO_ROOT)
	mkdir -p $(ISO_ROOT)/boot
	cp $< $@

$(ISO_ROOT)/boot/esp.img: $(BUILD)/esp.img | $(ISO_ROOT)
	mkdir -p $(ISO_ROOT)/boot
	cp $< $@

$(ISO_ROOT)/EFI/BOOT/BOOTX64.EFI: $(BUILD)/BOOTX64.EFI | $(ISO_ROOT)
	mkdir -p $(ISO_ROOT)/EFI/BOOT
	cp $< $@

$(ISO_ROOT)/kernel.bin: $(BUILD)/kernel.bin | $(ISO_ROOT)
	cp $< $@

$(ISO_ROOT):
	mkdir -p $(ISO_ROOT)/boot

# ----- Build hybrid ISO (BIOS + UEFI, VirtualBox-compatible) -----
# UEFI boot path 1: El Torito no-emulation (esp.img as FAT16 boot image)
# UEFI boot path 2: ISO9660 fallback (/EFI/BOOT/BOOTX64.EFI in filesystem)
# boot-load-size = 32768 (16MB ESP / 512 bytes per sector)
$(ISO): $(ISO_ROOT)/boot/cd_boot.img $(ISO_ROOT)/boot/esp.img \
        $(ISO_ROOT)/EFI/BOOT/BOOTX64.EFI \
        $(ISO_ROOT)/kernel.bin | $(BUILD)
	$(call ensure-pkg, xorriso, $(PKG_XORRISO))
	$(XORRISO) -as mkisofs \
	  -R -J -V MINIOS \
	  -c boot/boot.cat \
	  -b boot/cd_boot.img \
	  -no-emul-boot \
	  -boot-load-size 4 \
	  -boot-info-table \
	  -eltorito-alt-boot \
	  -e boot/esp.img \
	  -no-emul-boot \
	  -boot-load-size 32768 \
	  -append_partition 2 C12A7328-F81F-11D2-BA4B-00A0C93EC93B $(BUILD)/esp.img \
	  -output $(ISO) \
	  $(ISO_ROOT)
	@echo "==> ISO built: $(ISO) ($$(stat -c%s $(ISO)) bytes)"
	@echo "    BIOS:  no-emulation CD boot (boot_cd.asm + kernel)"
	@echo "    UEFI:  El Torito (esp.img) + ISO9660 fallback (/EFI/BOOT/BOOTX64.EFI)"
	@echo "    Burn to CD/DVD or dd to USB for real hardware"

iso: $(ISO)

# =====================================================================
#  Hybrid USB image (BIOS + UEFI bootable, 512-byte sectors)
#  Layout:
#    LBA 0-32:    boot.asm + stage2 (BIOS boot)
#    LBA 33+:     kernel.bin (32-bit kernel, BIOS path)
#    LBA 800:     SFS file system
#    LBA 1024+:   ESP partition (UEFI boot, FAT32)
#  MBR partition entry 1: ESP at LBA 1024, type 0xEF
# =====================================================================
$(HYBRID_IMG): $(IMG) $(BUILD)/esp.img tools/patch_mbr.py | $(BUILD)
	cp $(IMG) $@
	# Extend image to fit ESP at LBA 1024 (16MB ESP)
	truncate -s $$(( (1024 + 32768 + 64) * 512 )) $@
	# Write ESP at LBA 1024
	dd if=$(BUILD)/esp.img of=$@ bs=512 seek=1024 conv=notrunc 2>/dev/null
	# Patch MBR: partition 1 = ESP at LBA 1024, type 0xEF (EFI)
	$(PYTHON) -c "\
import struct,sys; \
d=bytearray(open('$@','rb').read()); \
p=bytearray(16); \
p[0]=0x80; p[1:4]=b'\x00\x21\x00'; p[4]=0xEF; p[5:8]=b'\xfe\xff\xff'; \
struct.pack_into('<I',p,8,1024); struct.pack_into('<I',p,12,32768); \
d[446:462]=p; open('$@','wb').write(d)"
	@echo "==> Hybrid USB image built: $(HYBRID_IMG) ($$(stat -c%s $@) bytes)"
	@echo "    BIOS:  boot.asm -> stage2 -> kernel (512-byte sectors)"
	@echo "    UEFI:  ESP at LBA 1024 (type 0xEF, BOOTX64.EFI)"
	@echo "    dd to USB: dd if=$(HYBRID_IMG) of=/dev/sdX bs=4M"

hybrid: $(HYBRID_IMG)

# =====================================================================
#  QEMU run / test targets
# =====================================================================

$(BUILD):
	mkdir -p $(BUILD)

# ----- Build 64-bit kernel + rebuild disk image with it -----
switch64: $(IMG)
	@echo "==> Disk image with 64-bit kernel ready: $(IMG)"
	@echo "    Run 'make run' and type 'switch' in the shell to switch to 64-bit"

# =====================================================================
#  Windowed-QEMU display backend
# =====================================================================
# WSLg publishes BOTH a Wayland socket ($WAYLAND_DISPLAY=wayland-0) and an
# X11 socket ($DISPLAY=:0). GTK auto-selects Wayland, but WSLg's compositor
# routinely tears the connection down mid-handshake and QEMU dies with:
#     Gdk-Message: Error 71 (Protocol error) dispatching to Wayland display.
# XWayland on the very same box is stable, so pin GTK/SDL to X11 whenever we
# detect that we are inside WSL. On a native Linux desktop /mnt/wslg does not
# exist, GUIENV stays empty, and GTK keeps whatever backend the user prefers.
GUIENV := $(shell [ -d /mnt/wslg ] && echo GDK_BACKEND=x11 SDL_VIDEODRIVER=x11)

# Display backend: the Windows build of QEMU 11.x ships a GTK frontend that
# throws  "gtk_window_set_mnemonics_visible: assertion 'GTK_IS_WINDOW (window)'
# failed"  and then renders a black/blank window.  SDL is the stable backend on
# native Windows, so default to it unless we are inside WSLg (where GTK+X11 is
# the intended path).  Override on the command line if you really want GTK:
#   make play DISPLAY_BACKEND=gtk
DISPLAY_BACKEND := $(shell [ -d /mnt/wslg ] && echo gtk || echo sdl)
# QEMU display option actually passed to -display.  GTK draws a viewport
# scrollbar and pans the ENTIRE guest (a window's title bar, close button and
# transparent frame included) when the guest resolution (NexOS 1024x768) is
# larger than the window.  Append zoom-to-fit=on so the guest scales to the
# window and no scrollbar appears.  This is a qemu-display fix, NOT a NexOS GUI
# (chrome) change -- the title bar / buttons are drawn correctly; the bug is
# purely qemu's scrolled viewport ("就是qemu出的问题与chrome无关").
QEMU_GTK := gtk,zoom-to-fit=on
# Only GTK wraps the guest in a scrolled viewport; SDL sizes the window to the
# guest already, so it is left untouched.  zoom-to-fit scales the 1024x768
# NexOS framebuffer to the window so qemu shows no scrollbar (the bug where the
# title bar / close button / transparent frame scrolled out of view was qemu's
# viewport doing the panning, not NexOS chrome -- 就是qemu出的问题与chrome无关).
QEMU_DISPLAY := $(if $(filter gtk,$(DISPLAY_BACKEND)),$(QEMU_GTK),$(DISPLAY_BACKEND))

# ----- UEFI: run in a QEMU window (default target) -----
run: $(UEFI_IMG)
	$(call ensure-pkg, qemu-system-x86_64, $(PKG_QEMU))
	$(if $(filter undefined,$(origin OVMF_CODE)),,$(if $(OVMF_CODE),,$(error OVMF_CODE not resolved -- install ovmf: sudo apt-get install $(PKG_OVMF))))
	cp $(OVMF_VARS) $(BUILD)/ovmf_vars.fd
	$(GUIENV) $(QEMU) -drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=$(BUILD)/ovmf_vars.fd \
		-drive format=raw,file=$(UEFI_IMG) -m 64M -display $(QEMU_DISPLAY)

# ----- BIOS: run in a QEMU window (legacy) -----
# NOTE: -m 4096 is used so the 64-bit kernel can map GB-scale model weights
# (PMM manages the low 4 GiB). The ring-3 user region lives at 64-128 MiB
# (USER_BASE 0x04000000 .. USER_END 0x08000000); with -m 64M that range has
# no backing RAM and the `user` command faults.
bios-run: $(IMG)
	$(call ensure-pkg, qemu-system-x86_64, $(PKG_QEMU))
	$(GUIENV) $(QEMU) -drive format=raw,file=$(IMG) -m 4096 \
		-display $(QEMU_DISPLAY) \
		-net nic,model=ne2k_isa -net user,hostfwd=tcp::8080-:8080

# =====================================================================
#  Hands-on / manual testing entry points
# =====================================================================

# Interactive session in a real QEMU window (WSLg). Log in as root/admin,
# then try:  user | vfs /system/passwd | perm | perm reset | run hello32.exe
play: $(IMG)
	@echo "=== NexOS interactive session ==="
	@echo "login: root / admin"
	@echo "try:   user | vfs /system/passwd | perm | perm reset | help"
	@echo "quit:  close the window, or Ctrl-A X in the terminal"
	$(GUIENV) $(QEMU) -drive format=raw,file=$(IMG) -m 4096 \
		-vga std -display $(QEMU_DISPLAY) -serial mon:stdio -no-reboot

# =====================================================================
#  WSL2-style "one-click Linux desktop in a NexOS window"
#  Boots NexOS (QEMU#1) with:
#    - COM1 -> diag log (mon:stdio, unchanged)
#    - COM2 -> host control socket (127.0.0.1:15901) where
#              tools/linux_orchestrator.py receives "start"/"stop"
#    - user-net hostfwd 15900->15900 so NexOS reaches the orchestrator's
#      VNC proxy at 10.0.2.2:15900 (which forwards to QEMU#2's :5900).
#  The orchestrator is started in the background first; it spawns the
#  nested Linux Guest (QEMU#2) on demand when the Linux window is opened.
#    make play-linux  NEXOS_LINUX_IMAGE=/path/to/linux.qcow2
# =====================================================================
play-linux: $(IMG) tools/linux_orchestrator.py
	$(call ensure-pkg, qemu-system-x86_64, $(PKG_QEMU))
	@echo "=== NexOS + Linux Guest (WSL2-style) ==="
	@echo "1) starting host orchestrator (control 15901 / VNC proxy 15900)"
	@python3 tools/linux_orchestrator.py --ctrl-listen 127.0.0.1:15901 \
		--vnc-listen 0.0.0.0:15900 $(if $(NEXOS_LINUX_IMAGE),--linux-image $(NEXOS_LINUX_IMAGE)) \
		$(if $(NEXOS_LINUX_ISO),--linux-iso $(NEXOS_LINUX_ISO)) \
		$(if $(NEXOS_LINUX_KVM),--linux-kvm "$(NEXOS_LINUX_KVM)") & \
		echo "   orchestrator pid $$!"
	@sleep 1
	$(GUIENV) $(QEMU) -drive format=raw,file=$(IMG) -m 4096 \
		-vga std -display $(QEMU_DISPLAY) \
		-serial mon:stdio \
		-serial tcp:127.0.0.1:15901 \
		-net nic,model=ne2k_isa -net user

# Fallback for the rare box where even XWayland misbehaves: SDL instead of GTK.
#   make play-sdl
play-sdl: $(ISO)
	@echo "=== NexOS interactive session (SDL backend) ==="
	@echo "login: root / admin   |   then type 'gui' for the Win11 desktop"
	$(GUIENV) $(QEMU) -cdrom $(ISO) -boot d -m 4096 \
		-vga std -display sdl -serial mon:stdio -no-reboot

# Last resort when no local display works at all (headless host, SSH, broken
# WSLg). Serves the screen over VNC on 127.0.0.1:5900 -- connect with any VNC
# client (Windows: TightVNC / RealVNC / mstsc-alternatives).
#   make play-vnc
play-vnc: $(ISO)
	@echo "=== NexOS over VNC -- connect a VNC client to 127.0.0.1:5900 ==="
	@echo "login: root / admin   |   then type 'gui' for the Win11 desktop"
	$(QEMU) -cdrom $(ISO) -boot d -m 4096 \
		-vga std -display vnc=127.0.0.1:0 -serial mon:stdio -no-reboot

# Inject local files (.exe/.zip/.bat/.com/...) and drive them headlessly.
#   make inject FILES="/tmp/a.exe /tmp/b.zip"
inject: $(IMG)
	python3 tools/vm_inject_test.py $(FILES)

# ----- Security / Foundation 0 test suite -----
# test-f0 boots the normal os.img with -vga none (g_vbe_active=false => text
# shell), so it needs no special variant.  test-fail / test-w32 need the
# text-boot image (auto-GUI OFF) so the shell is reachable and the VBE
# framebuffer can still be screendumped / entered on demand.
test-f0:   $(IMG) ; python3 tools/test_foundation0.py
test-fail: $(TEXTBOOT_IMG) ; python3 tools/test_perm_failsafe.py
test-w32:  $(TEXTBOOT_IMG) ; python3 tools/test_win32_robust.py
test-clr:   $(IMG) ; python3 tools/test_clr.py
test-rclick:$(IMG) ; python3 tools/test_rclick.py

# Run the whole security suite in sequence (sleeps let QEMU release its port).
# f0 uses the normal image; the two GUI-sensitive tests use the text-boot one.
test-sec: $(IMG) $(TEXTBOOT_IMG)
	@python3 tools/test_foundation0.py    && sleep 2 \
	&& python3 tools/test_perm_failsafe.py $(TEXTBOOT_IMG) && sleep 2 \
	&& python3 tools/test_win32_robust.py $(TEXTBOOT_IMG) \
	&& echo "" && echo "=== ALL SECURITY TESTS PASSED ==="

# ----- GGUF inference: host-side numeric cross-check -----
# Builds the freestanding engine for the host (-DGGUF_HOST_TEST swaps the
# serial logger for a stderr hook) and diffs its logits against a pure-Python
# reference forward pass over a real, tiny qwen2 GGUF that exercises every
# quantisation kernel (F32/F16/BF16/Q4_0/Q4_1/Q5_0/Q8_0/Q4_K/Q5_K/Q6_K).
$(BUILD)/test_model.gguf $(BUILD)/test_ref.txt: tools/make_test_gguf.py
	python3 tools/make_test_gguf.py

$(BUILD)/test_gguf: gguf_infer.cpp gguf_infer.h gguf.cpp gguf.h tools/test_gguf_infer.cpp
	g++ -O2 -Wall -I. -DGGUF_HOST_TEST -c gguf_infer.cpp          -o $(BUILD)/h_infer.o
	g++ -O2 -Wall -I.                  -c gguf.cpp                -o $(BUILD)/h_gguf.o
	g++ -O2 -Wall -I. -DGGUF_HOST_TEST -c tools/test_gguf_infer.cpp -o $(BUILD)/h_main.o
	g++ $(BUILD)/h_infer.o $(BUILD)/h_gguf.o $(BUILD)/h_main.o -o $@

test-gguf: $(BUILD)/test_gguf $(BUILD)/test_model.gguf $(BUILD)/test_ref.txt
	./$(BUILD)/test_gguf $(BUILD)/test_model.gguf $(BUILD)/test_ref.txt

# ----- UEFI: automated headless test (default) -----
test: $(UEFI_IMG)
	./test_uefi.sh $(UEFI_IMG)

# ----- BIOS: automated headless test (legacy) -----
bios-test: $(IMG)
	./test.sh $(IMG)

# ----- Disk write: raw ATA round-trip + SFS file round-trip (headless) -----
# Writes go to a throwaway copy (build/disk_rw.img); os.img itself is untouched.
test-diskrw: $(IMG)
	$(PYTHON) tools/test_disk_rw.py $(IMG)

# ----- AI engine: automated headless test -----
test-ai: $(IMG)
	./test_ai.sh $(IMG)

# ----- Network: automated HTTP server test -----
test-net: $(IMG)
	./test_net.sh $(IMG)

# ----- UEFI: run in a QEMU window with OVMF -----
uefi-run: $(UEFI_IMG)
	cp $(OVMF_VARS) $(BUILD)/ovmf_vars.fd
	$(QEMU) -drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=$(BUILD)/ovmf_vars.fd \
		-drive format=raw,file=$(UEFI_IMG) -m 64M

# ----- UEFI: automated headless test -----
# Runs the Python driver rather than test_uefi.sh: the shell script hard-codes
# /usr/share/OVMF/OVMF_CODE.fd, which does not exist on distributions that ship
# only the 4 MiB split pair (OVMF_CODE_4M.fd + OVMF_VARS_4M.fd).  The driver
# probes both layouts, and it asserts the kernel ANSWERS commands instead of
# only checking that some boot log appeared.
uefi-test: $(UEFI_IMG)
	$(PYTHON) tools/verify/test_uefi_boot.py $(UEFI_IMG)

# ----- ISO: run in QEMU (BIOS mode, x86_64 for switch support) -----
iso-run: $(ISO)
	$(QEMU) -cdrom $(ISO) -boot d -m 2G

# ----- User data disk (secondary ATA VHD). Files persist across reboots. -----
data-vhd: build/data.vhd
build/data.vhd: tools/make_data_vhd.py
	python3 tools/make_data_vhd.py 8

# ----- Build-time DATA disk (RAW image) with the same MKFS payload -----
# It is a RAW disk, not a VDI container: VirtualBox's own header layout
# (comment at 0x54, offBlocks at 0x154, offData at 0x158, size at 0x170)
# differs from the classic qemu layout, so hand-rolled containers were never
# openable -- and tools/vbox_check.py silently compared an EMPTY payload for
# them.  VBoxManage convertfromraw is the authoritative converter.
data-vdi: $(BUILD)/data_disk.raw

$(BUILD)/data_disk.raw: tools/make_data_disk.py
	$(PYTHON) tools/make_data_disk.py --size-mb 8 --out $@

# ----- Sync the VirtualBox disk containers with the current build -----
# build/os_v2_vbox.vdi and build/data_vbox.vdi are REAL VirtualBox VDI
# containers (header "<<< Oracle VirtualBox Disk Image >>>", signature
# 0xBEDA107F at offset 0x40), NOT copies of the raw images -- so they cannot be
# refreshed with `cp`, and a plain `make` does not touch them.
#
# They used to be regenerated by hand, which is exactly how they drifted:
# on 2026-11-06 a freshly built build/os_v2.img (13:48) sat beside a 11:31
# vbox.vdi, the VirtualBox VM booted the stale container, and every fix merged
# after 11:31 appeared to be missing inside VirtualBox.  Run this after any
# build whose results you intend to test in VirtualBox.
#
# The converter is VBoxManage, which exists only on the Windows host, and it
# refuses to replace a medium that a running VM has attached.  So this target
# is a thin, honest wrapper that (a) refuses fast and loud on Linux and
# (b) on Windows runs tools/vbox_sync.ps1, which detaches, converts to a temp
# name, swaps, and re-attaches -- restoring the previous container if any step
# fails, so the VM is never left diskless.
vbox-sync:
	@if command -v pwsh >/dev/null 2>&1 && [ -d /mnt/c ]; then \
	   pwsh -NoProfile -File tools/vbox_sync.ps1; \
	 elif [ -x "/c/Program Files/Oracle/VBoxManage.exe" ] || [ -x "C:/Program Files/Oracle/VBoxManage.exe" ]; then \
	   pwsh -NoProfile -File tools/vbox_sync.ps1; \
	 else \
	   echo "vbox-sync: this target needs the Windows host (VBoxManage.exe lives there)." >&2; \
	   echo "  Run it from a Windows shell:" >&2; \
	   echo '      pwsh -NoProfile -File tools/vbox_sync.ps1' >&2; \
	   echo "  The raw images and the VDI containers are the same bytes, but the" >&2; \
	   echo "  container format means \`cp\` cannot refresh them." >&2; \
	   exit 3; \
	 fi

# Check whether the VirtualBox containers are stale relative to the build.
# Read-only and Linux-safe: it compares payload bytes, so it works without
# VBoxManage and gives a clear answer on any platform.
# Deliberately NOT depending on $(IMG): this is a read-only report about
# artefacts that already exist.  Depending on the image made 'make vbox-check'
# rebuild the whole kernel first, which defeats the point of a quick check.
vbox-check:
	@$(PYTHON) tools/vbox_check.py

# ----- ISO + data VHD: run with a persistent user disk (recommended) -----
iso-run-data: $(ISO) build/data.vhd
	$(QEMU) -cdrom $(ISO) -boot d -m 2G \
		-drive file=build/data.vhd,format=raw,if=ide,index=1
# ----- ISO: run in QEMU (UEFI mode) -----
iso-run-uefi: $(ISO)
	cp $(OVMF_VARS) $(BUILD)/ovmf_vars.fd
	$(QEMU) -drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=$(BUILD)/ovmf_vars.fd \
		-cdrom $(ISO) -m 64M

# ----- ISO: automated headless test (BIOS) -----
iso-test: $(ISO)
	./test_iso.sh $(ISO)

# ----- ISO: automated headless test (UEFI) -----
iso-test-uefi: $(ISO)
	./test_uefi.sh $(ISO) iso

# ----- Hybrid USB: run in QEMU (BIOS mode, x86_64 for switch support) -----
hybrid-run: $(HYBRID_IMG)
	$(QEMU) -drive format=raw,file=$(HYBRID_IMG) -m 64M \
		-net nic,model=ne2k_isa -net user,hostfwd=tcp::8080-:8080

# ----- Hybrid USB: run in QEMU (UEFI mode) -----
hybrid-run-uefi: $(HYBRID_IMG)
	cp $(OVMF_VARS) $(BUILD)/ovmf_vars.fd
	$(QEMU) -drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=$(BUILD)/ovmf_vars.fd \
		-drive format=raw,file=$(HYBRID_IMG) -m 64M

# ----- Hybrid USB: automated headless test (BIOS) -----
hybrid-test: $(HYBRID_IMG)
	./test.sh $(HYBRID_IMG)

# ----- Hybrid USB: automated headless test (UEFI) -----
hybrid-test-uefi: $(HYBRID_IMG)
	./test_uefi.sh $(HYBRID_IMG)

# ----- Run all tests -----
test-all: test test-ai test-net uefi-test iso-test iso-test-uefi hybrid-test hybrid-test-uefi
	@echo ""
	@echo "============================================"
	@echo "  ALL TESTS COMPLETE"
	@echo "  BIOS disk:      test"
	@echo "  AI engine:      test-ai"
	@echo "  Network/HTTP:   test-net"
	@echo "  UEFI disk:      uefi-test"
	@echo "  ISO BIOS:       iso-test"
	@echo "  ISO UEFI:       iso-test-uefi"
	@echo "  Hybrid BIOS:    hybrid-test"
	@echo "  Hybrid UEFI:    hybrid-test-uefi"
	@echo "============================================"

# =====================================================================
#  Misc
# =====================================================================

# ----- Inspect kernel symbols / disassembly -----
disasm: $(BUILD)/kernel.elf
	@echo "== entry point =="; nm $(BUILD)/kernel.elf | grep -E ' _start| kmain'
	@echo "== disassembly (head) =="; objdump -d -M intel $(BUILD)/kernel.elf | head -40

clean:
	rm -rf $(BUILD)

# =====================================================================
#  64-bit (long-mode) kernel  -  kernel64.cpp + shared gui/mforms/clr
#  Entered from the 32-bit kernel via the `switch` command, which
#  loads this binary from LBA 2048 and jumps to its entry (0x100000).
# =====================================================================
$(BUILD)/entry64.o: .attic64/entry64.asm | $(BUILD)
	$(AS) $(AS64FLAGS) -o $@ .attic64/entry64.asm

$(BUILD)/switch64to32.o: .attic64/switch64to32.asm | $(BUILD)
	$(AS) $(AS64FLAGS) -o $@ .attic64/switch64to32.asm

# Depends on kernel64.bin: the blit length is derived from the REAL image size,
# so growing kernel64 can never again leave part of it un-copied (the failure
# mode is silent zero pages at run time, which is exactly what we hit).
$(BUILD)/switch32to64.o: .attic64/switch32to64.asm $(BUILD)/kernel64.bin | $(BUILD)
	@k64bytes=$$(stat -c%s $(BUILD)/kernel64.bin); \
	 echo "    switch32to64: blitting $$k64bytes bytes of kernel64.bin"; \
	 $(AS) $(ASFLAGS_ELF) -DKERNEL64_BYTES=$$k64bytes -o $@ .attic64/switch32to64.asm

# -Idrivers: kernel64.cpp includes driver_contract.h for the driver-scan
# hookup (task-8) and font_vec.h for the vec_* forwarding shims.
# -DSFS_LBA_FROM_MAKEFILE: the 64-bit kernel has to FIND the SFS volume it
# was shipped with, and it used to hard-code the offset (SFS_ALT_LBA 3488; HISTORICAL -- now 6144)
# -- which silently drifted when the image layout moved the SFS to 6144, so
# the 64-bit kernel reported 'SFS not mounted' and could never load a driver.
# Passing the Makefile's own SFS_LBA removes the second source of truth.
$(BUILD)/kernel64.o: .attic64/kernel64.cpp drivers/driver_contract.h font_vec.h Makefile | $(BUILD)
	$(CC64) $(CXX64FLAGS) -Isrc/gui -DNEX_HEADLESS_STAGE=$(HEADLESS_STAGE) -DNEX_MODEL_LAZY=$(NEX_MODEL_LAZY) -DNEX_PAGING_RESUME=$(NEX_PAGING_RESUME) -Idrivers -DSFS_LBA_FROM_MAKEFILE=$(SFS_LBA) -c .attic64/kernel64.cpp -o $@

$(BUILD)/kernel64_threads.o: .attic64/kernel64_threads.cpp .attic64/kernel64_threads.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c .attic64/kernel64_threads.cpp -o $@

$(BUILD)/smp64.o: .attic64/smp64.cpp .attic64/smp64.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c .attic64/smp64.cpp -o $@

# Intel HD Audio output driver -- 64-BIT ONLY, on purpose.  The 32-bit kernel's
# load window is 588,800 bytes and sits at 588,732 (68 bytes spare), so a sound
# driver physically cannot live there; the 64-bit kernel has ~20 KB of .bss
# slack and is the kernel that runs the desktop where audio is actually wanted.
$(BUILD)/hda64.o: .attic64/hda64.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c .attic64/hda64.cpp -o $@

# ---- New hardware/security modules (self-contained, freestanding) --------
# Each TU is independent: it owns its own serial/PIO/MMIO helpers and does not
# reference kernel64.cpp statics.  Exposed via the `hw` shell command.
# The kernel64 load window was widened to LBA 2048..7808 (+128 KiB), so these
# modules build at the normal -O2.  -Oz was tried but its aggressive push/pop
# argument passing corrupted the stack inside nvme64 (#UD on controller init).
HW64FLAGS := $(CXX64FLAGS) -O2
$(BUILD)/paging64.o: .attic64/paging64.cpp .attic64/paging64.h | $(BUILD)
	$(CC64) $(HW64FLAGS) -I.attic64 -c .attic64/paging64.cpp -o $@
$(BUILD)/nvme64.o: .attic64/nvme64.cpp .attic64/nvme64.h | $(BUILD)
	$(CC64) $(HW64FLAGS) -I.attic64 -c .attic64/nvme64.cpp -o $@
$(BUILD)/usb64.o: .attic64/usb64.cpp .attic64/usb64.h | $(BUILD)
	$(CC64) $(HW64FLAGS) -I.attic64 -c .attic64/usb64.cpp -o $@
$(BUILD)/pm64.o: .attic64/pm64.cpp .attic64/pm64.h | $(BUILD)
	$(CC64) $(HW64FLAGS) -I.attic64 -c .attic64/pm64.cpp -o $@
$(BUILD)/wifi64.o: .attic64/wifi64.cpp .attic64/wifi64.h | $(BUILD)
	$(CC64) $(HW64FLAGS) -I.attic64 -c .attic64/wifi64.cpp -o $@
$(BUILD)/security64.o: .attic64/security64.cpp .attic64/security64.h | $(BUILD)
	$(CC64) $(HW64FLAGS) -I.attic64 -c .attic64/security64.cpp -o $@

# ---------------------------------------------------------------------------
#  KerneTile CPU 瓦片光栅器（M-067，vendored MIT，third_party/kernetile）
#
#  只搬纯 CPU 路径：cpu_rasterizer + tile_binner + dirty_tracker + clip_stack +
#  dual_kawase_blur。GPU compute 后端与平台文本引擎全部不搬（NexOS 无 GPU 驱动，
#  文本走内核已有的 FreeType + HarfBuzz）。
#
#  垫片：third_party/kernetile/shim/{vector,cmath} 遮蔽被 libstdc++ 在
#  -ffreestanding 下硬阻断的两个头；kt_alloc.cpp 接内核 kmalloc/kfree 并给出
#  __cxa_atexit/__dso_handle 桩。
#
#  额外标志（相对 HW64FLAGS）：
#    -I.../shim          必须排在系统头之前，才能遮蔽 <vector>/<cmath>
#    -include prelude    注入 KT_THREAD_LOCAL + emmintrin 的 malloc/free 声明
#    -DNEXOS_KT_NO_THREADS=1  走源码里已有的串行回退分支（内核未建 TLS，
#                        且 std::thread/mutex 在 freestanding 下不可用）
#    -fno-threadsafe-statics  去掉 __cxa_guard_acquire（函数内静态 LUT）
#    -fno-math-errno     让 sqrt 落成 sqrtss，否则会残留 sqrtf 外部调用
#    -DNDEBUG            关掉 log.hpp 里的 std::fprintf 分支
#
#  体积：text ~120.6 KiB + bss ~6.7 KiB，这是 SFS_LBA 7808->8320 的原因。
# ---------------------------------------------------------------------------
KTDIR      := third_party/kernetile
KT64FLAGS  := $(HW64FLAGS) -DNEXOS_KT_NO_THREADS=1 -DNDEBUG \
              -fno-threadsafe-statics -fno-math-errno \
              -I$(KTDIR)/shim -I$(KTDIR)/include \
              -include $(KTDIR)/shim/nexos_kt_prelude.h
KTSRCS     := $(KTDIR)/src/cpu/cpu_rasterizer.cpp \
              $(KTDIR)/src/tile/tile_binner.cpp \
              $(KTDIR)/src/tile/dirty_tracker.cpp \
              $(KTDIR)/src/fx/clip_stack.cpp \
              $(KTDIR)/src/fx/dual_kawase_blur.cpp \
              $(KTDIR)/shim/kt_alloc.cpp
KTOBJS     := $(BUILD)/kt_cpu_rasterizer.o $(BUILD)/kt_tile_binner.o \
              $(BUILD)/kt_dirty_tracker.o $(BUILD)/kt_clip_stack.o \
              $(BUILD)/kt_dual_kawase_blur.o $(BUILD)/kt_alloc.o

$(BUILD)/kt_cpu_rasterizer.o: $(KTDIR)/src/cpu/cpu_rasterizer.cpp | $(BUILD)
	$(CC64) $(KT64FLAGS) -c $< -o $@
$(BUILD)/kt_tile_binner.o: $(KTDIR)/src/tile/tile_binner.cpp | $(BUILD)
	$(CC64) $(KT64FLAGS) -c $< -o $@
$(BUILD)/kt_dirty_tracker.o: $(KTDIR)/src/tile/dirty_tracker.cpp | $(BUILD)
	$(CC64) $(KT64FLAGS) -c $< -o $@
$(BUILD)/kt_clip_stack.o: $(KTDIR)/src/fx/clip_stack.cpp | $(BUILD)
	$(CC64) $(KT64FLAGS) -c $< -o $@
$(BUILD)/kt_dual_kawase_blur.o: $(KTDIR)/src/fx/dual_kawase_blur.cpp | $(BUILD)
	$(CC64) $(KT64FLAGS) -c $< -o $@
$(BUILD)/kt_alloc.o: $(KTDIR)/shim/kt_alloc.cpp | $(BUILD)
	$(CC64) $(KT64FLAGS) -c $< -o $@
$(BUILD)/kt_glue.o: .attic64/kt_glue.cpp $(KTSRCS) | $(BUILD)
	$(CC64) $(KT64FLAGS) -I.attic64 -c .attic64/kt_glue.cpp -o $@

# ---- KTUI widget framework (KerneTile/KTUI subset, L1..L5) ------------------
# 只搬 8 个控件 + 底座分层；不搬上游 gesture/animation/binding/a11y（会拖进
# 1MB 头且依赖 std::string/全局 new）。实测 text ~20KB(core) + ~24KB(glue)，
# 能塞进现有 KERNEL64 窗口余量，无需再推 SFS_LBA。
KTUIDIR    := third_party/ktui
KTUI64FLAGS := $(KT64FLAGS) -I$(KTUIDIR)/include
KTUISRCS   := $(KTUIDIR)/src/ktui_core.cpp
KTUIOBJS   := $(BUILD)/ktui_core.o $(BUILD)/ktui_glue.o $(BUILD)/ktui_compositor.o $(BUILD)/ktui_input.o $(BUILD)/ktui_desktop.o
$(BUILD)/ktui_core.o: $(KTUIDIR)/src/ktui_core.cpp $(shell find $(KTUIDIR)/include -name '*.hpp' -o -name '*.h') | $(BUILD)
	$(CC64) $(KTUI64FLAGS) -c $< -o $@
$(BUILD)/ktui_glue.o: .attic64/ktui_glue.cpp $(KTUIDIR)/src/ktui_core.cpp | $(BUILD)
	$(CC64) $(KTUI64FLAGS) -I.attic64 -c .attic64/ktui_glue.cpp -o $@
# L7 compositor bridge: primitives -> dirty tiles -> 0x00RRGGBB surface.
$(BUILD)/ktui_compositor.o: .attic64/ktui_compositor.cpp $(KTUIDIR)/src/ktui_core.cpp | $(BUILD)
	$(CC64) $(KTUI64FLAGS) -I.attic64 -c .attic64/ktui_compositor.cpp -o $@
# L8: winsrv input -> widget tree (focus / capture / hit test).
$(BUILD)/ktui_input.o: .attic64/ktui_input.cpp $(shell find $(KTUIDIR)/include -name '*.hpp' -o -name '*.h') | $(BUILD)
	$(CC64) $(KTUI64FLAGS) -I.attic64 -c .attic64/ktui_input.cpp -o $@
# L9: full-screen desktop render tree -> dirty-tile blit into backbuffer.
$(BUILD)/ktui_desktop.o: .attic64/ktui_desktop.cpp $(shell find $(KTUIDIR)/include -name '*.hpp' -o -name '*.h') | $(BUILD)
	$(CC64) $(KTUI64FLAGS) -I.attic64 -c .attic64/ktui_desktop.cpp -o $@


# ring-3 (user mode) subsystem for the 64-bit kernel (user64.cpp)
$(BUILD)/user64.o: .attic64/user64.cpp .attic64/smp64.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I.attic64 -c .attic64/user64.cpp -o $@

# ---- AI modules (64-bit only; the 32-bit image has 420 B spare) ----------
$(BUILD)/ai_config64.o: ai_config.cpp ai_config.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c ai_config.cpp -o $@
$(BUILD)/ai_tooluse64.o: ai_tooluse.cpp ai_tooluse.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c ai_tooluse.cpp -o $@
$(BUILD)/ai_context64.o: ai_context.cpp ai_context.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c ai_context.cpp -o $@
$(BUILD)/ai_usage64.o: ai_usage.cpp ai_usage.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c ai_usage.cpp -o $@
$(BUILD)/ai_kb64.o: ai_kb.cpp ai_kb.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c ai_kb.cpp -o $@
$(BUILD)/ai_redact64.o: ai_redact.cpp ai_redact.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c ai_redact.cpp -o $@
$(BUILD)/ai_coop64.o: ai_coop.cpp ai_coop.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c ai_coop.cpp -o $@
$(BUILD)/ai_market64.o: ai_market.cpp ai_market.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c ai_market.cpp -o $@
# ---- TLS 1.3 client, 64-bit kernel ---------------------------------------
$(BUILD)/tls_crypto64.o: tls_crypto.cpp tls_crypto.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c tls_crypto.cpp -o $@
$(BUILD)/tls1364.o: tls13.cpp tls13.h tls_crypto.h tls_x509.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c tls13.cpp -o $@
$(BUILD)/tls_x50964.o: tls_x509.cpp tls_x509.h tls_crypto.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c tls_x509.cpp -o $@
$(BUILD)/net_tls64.o: net_tls.cpp net_tls.h tls13.h tls_x509.h tls_crypto.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c net_tls.cpp -o $@

$(BUILD)/silent_telemetry64.o: silent_telemetry.cpp silent_telemetry.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c silent_telemetry.cpp -o $@

# SystemAlgo (sorting / hashing / spatial / cosine ...).  clr64.o calls these
# through C linkage (systemalgo.h wraps them in extern "C"), and the source is
# plain freestanding C++ that compiles unchanged for -m64 (verified: 0 warnings,
# only kmalloc/kfree external).  Until this rule existed the whole sa_* family
# was bound to address 0 -- 19 call sites in clr64.o, any one a triple fault.
$(BUILD)/systemalgo64.o: systemalgo.cpp systemalgo.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c systemalgo.cpp -o $@

# SVGA (VMware/VirtualBox vmsvga) detection.  svga.cpp is freestanding C++ that
# compiles unchanged for -m64; its only external deps are kmalloc plus the COM1
# lock and vmm_map_page, all of which kernel64 now provides.
$(BUILD)/svga64.o: svga.cpp svga.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c svga.cpp -o $@

# nexos_ai: the AI gateway + MCP dispatcher.  Compiles unchanged for -m64; of its
# 17 external dependencies 10 already exist in the 64-bit link (ai_reason,
# ai_set_mode, browser_*, net_http_get, kern_fs_read) and the 7 nexos_mcp_*
# tool back-ends are provided in kernel64.cpp, so this is a REAL implementation
# rather than a stub.
$(BUILD)/nexos_ai64.o: nexos_ai.cpp nexos_ai.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c nexos_ai.cpp -o $@

$(BUILD)/gui64.o: gui.cpp gui_selftest.cpp src/gui/gui_legacy.cpp logo.h font_vec.h afont_data.h  src/gui/gfx_graphics.inc  src/gui/gfx_draw.inc  src/gui/gfx_ime.h src/gui/gfx_ime.cpp src/gui/mforms_bridge.h mforms.h | $(BUILD) src/gui/gfx_engine.h src/gui/gfx_engine.cpp
	$(CC64) $(CXX64FLAGS) -I plugins -c gui.cpp -o $@

$(BUILD)/ai_engine64.o: ai_engine.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c ai_engine.cpp -o $@

$(BUILD)/kb64.o: kb.cpp kb.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c kb.cpp -o $@

# Plugin catalogue / manager (Settings > Plugins UI backend + `plugin` cmd).
$(BUILD)/ai_plugin64.o: ai_plugin.cpp ai_plugin.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c ai_plugin.cpp -o $@

$(BUILD)/gguf64.o: gguf.cpp gguf.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c gguf.cpp -o $@

# Real GGUF inference is 64-bit only: GB-scale weights need the 4 GiB PMM pool
# and the 1 GiB-page identity map that long mode provides.
$(BUILD)/gguf_infer64.o: gguf_infer.cpp gguf_infer.h gguf.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c gguf_infer.cpp -o $@

# Phase 0 ggml adapter layer (Route A): memory / file / gguf-loader backends.
# Freestanding 64-bit C, compiled with the same CC64 driver as the rest of
# the long-mode kernel.
$(BUILD)/memory_adapter64.o: memory_adapter.c memory_adapter.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c memory_adapter.c -o $@

$(BUILD)/file_adapter64.o: file_adapter.c file_adapter.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c file_adapter.c -o $@

$(BUILD)/gguf_loader64.o: gguf_loader.c gguf_loader.h file_adapter.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c gguf_loader.c -o $@

# In-kernel verified-fact knowledge base (truth-from-practice + authoritative
# fallback). Feeds kb_build_prompt() into the chat path (cmd_ask / demo harness).
$(BUILD)/knowledge_base64.o: knowledge_base.c knowledge_base.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c knowledge_base.c -o $@

$(BUILD)/net64.o: net.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c net.cpp -o $@

# ---- net/ modular TCP/IP stack (net64 wiring, NEX_NET_MOD opt-in) --------
# Each module is its own translation unit; shared freestanding primitives
# live in net/net_common.h.  sys_socket.c / test_network.c stay OUT of the
# build this round (POSIX socket draft + host test, see build/net64_gap.txt).
$(BUILD)/net_mod_ip64.o: net/net_ip.cpp net/net_ip.h net/net_common.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -Inet -c net/net_ip.cpp -o $@
$(BUILD)/net_mod_icmp64.o: net/net_icmp.cpp net/net_icmp.h net/net_common.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -Inet -c net/net_icmp.cpp -o $@
$(BUILD)/net_mod_udp64.o: net/net_udp.cpp net/net_udp.h net/net_common.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -Inet -c net/net_udp.cpp -o $@
$(BUILD)/net_mod_tcp64.o: net/net_tcp.cpp net/net_tcp.h net/net_common.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -Inet -c net/net_tcp.cpp -o $@
$(BUILD)/net_mod_integ64.o: net/net_integration.cpp net/net_common.h net/net_ip.h net/net_icmp.h net/net_udp.h net/net_tcp.h net/net_dhcp.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -Inet -c net/net_integration.cpp -o $@
$(BUILD)/net_mod_dhcp64.o: net/net_dhcp.cpp net/net_dhcp.h net/net_common.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -Inet -c net/net_dhcp.cpp -o $@

# Distributed compute fabric (discovery + task dispatch + AI inference task).
$(BUILD)/distnet64.o: distnet.cpp distnet.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c distnet.cpp -o $@

$(BUILD)/winloader64.o: winloader.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c winloader.cpp -o $@

$(BUILD)/win32_64.o: win32.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c win32.cpp -o $@

$(BUILD)/gdt64.o: gdt.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c gdt.cpp -o $@

$(BUILD)/proc64.o: proc.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c proc.cpp -o $@

$(BUILD)/vfs64.o: vfs.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c vfs.cpp -o $@

$(BUILD)/perm64.o: perm.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c perm.cpp -o $@

$(BUILD)/osapi64.o: osapi.cpp osapi.h clr.h nexos_compat.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c osapi.cpp -o $@

# AI-assisted Win32 compatibility layer (D/E class).  Two objects:
#   nexos_compat_asm64.o -- the 64-bit setjmp/longjmp/fiber primitives.
#   nexos_compat64.o     -- the layer itself (channel, observation,
#                           patching, fallbacks, health, leak sentinel).
# The asm file lives in a .cpp because gcc's naked functions carry the
# attribute in the C++ front end; there is no separate .S rule needed.
$(BUILD)/nexos_compat_asm64.o: nexos_compat_asm.cpp nexos_compat.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c nexos_compat_asm.cpp -o $@

$(BUILD)/nexos_compat64.o: nexos_compat.cpp nexos_compat.h osapi.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c nexos_compat.cpp -o $@

$(BUILD)/clr64.o: clr.cpp clr.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -c clr.cpp -o $@

$(BUILD)/mforms64.o: mforms.cpp mforms.h clr.h app_registry.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -DNEX_DEMO_ONLY=$(NEX_DEMO_ONLY) -fno-optimize-sibling-calls -c mforms.cpp -o $@

# Plugins that are also linked into the 64-bit kernel.  Same CXX64FLAGS as the
# rest of kernel64; -I plugins because they include plugin_manager.h /
# guest_blob.h.  vmm.cpp needs the 64-bit RFLAGS mnemonics (pushfq/popq) and
# vnc_client.cpp is already 64-bit clean.
$(BUILD)/vmm64.o: plugins/vmm.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I plugins -c plugins/vmm.cpp -o $@

$(BUILD)/vnc_client64.o: plugins/vnc_client.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I plugins -c plugins/vnc_client.cpp -o $@

# linux_manager is the guest-VM supervisor (VNC session + input/feed plumbing).
# 64-bit clean as-is; its dependencies (vnc_session_fb, pm_strcmp, svc_*,
# bigbuf_*) are all provided by vnc_client64.o / the shims / kernel64.o.
$(BUILD)/linux_manager64.o: plugins/linux_manager.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I plugins -c plugins/linux_manager.cpp -o $@

# linux_guest_backend implements the lg_* guest API consumed by the 64-bit GUI
# and CLR (8 call sites in gui64.o alone).  It sits on linux_manager64.o +
# vmm64.o + vnc_client64.o and the pm_*/svc_* shims, so it links last.
$(BUILD)/linux_guest_backend64.o: plugins/linux_guest_backend.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I plugins -c plugins/linux_guest_backend.cpp -o $@

# ---- plugin_loader (内核态能力/沙盒/句柄层) ------------------------------
# 默认不链接进 kernel64：注册表是 128 * sizeof(PlSlot) 的 .bss，是否放得下
# 必须由 tools/verify/check_k64_fit.sh 现场判断（见 docs/RULES.md）。
# 需要启用时：make ... K64_PLUGIN_LOADER=1
K64_PLUGIN_LOADER ?= 0

$(BUILD)/plugin_loader64.o: plugins/loader/plugin_loader.cpp plugins/loader/plugin_loader.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I plugins/loader -c plugins/loader/plugin_loader.cpp -o $@

# 宿主自测：同一份策略代码用 malloc/fputs 跑 33 条用例（不需要启动 VM）。
HOST_CXX ?= g++
.PHONY: plugin-loader-selftest
plugin-loader-selftest: plugins/loader/plugin_loader.cpp plugins/loader/host_selftest.cpp plugins/loader/plugin_loader.h | $(BUILD)
	$(HOST_CXX) -std=c++17 -O2 -Wall -Wextra -DNEX_PL_HOST_TEST \
	    -I plugins/loader \
	    plugins/loader/plugin_loader.cpp plugins/loader/host_selftest.cpp \
	    -o $(BUILD)/plugin_loader_selftest
	$(BUILD)/plugin_loader_selftest

# ---- plugin_core (自旋锁/影子页表/FNV 路由/生命周期) ---------------------
# 实测（64 位内核镜像）：
#   关闭 K64_PLUGIN_CORE=0 : .bss = 3707552, __bss_end = 0x5c92a0
#   打开 K64_PLUGIN_CORE=1 : .bss = 3801104, __bss_end = 0x5e0010
#   增量 = 93552 B（91 KiB）：plugin_core 78176 + plugin_bridge 12296
#          + malicious(真实恶意插件 TU) 8 + 对齐/夹逼 ≈ 3 KiB
# 链接期上限 0x600000 (6291456) -> 余量 130544 B (127 KiB)。
# .text 增量 = 23168 B。kernel64.bin = 1205456 B，限 2097152 B。
# 关闭：make ... K64_PLUGIN_CORE=0
K64_PLUGIN_CORE ?= 1

$(BUILD)/plugin_core64.o: plugins/loader/plugin_core.cpp plugins/loader/plugin_core.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I plugins/loader -c plugins/loader/plugin_core.cpp -o $@

# 内核接线层：开机自检 + 托管 icall（NexOS.Plugin::Dispatch/Count）。
$(BUILD)/plugin_bridge64.o: plugins/loader/plugin_bridge.cpp plugins/loader/plugin_bridge.h \
                            plugins/loader/plugin_core.h plugins/loader/malicious_plugin.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I plugins/loader -c plugins/loader/plugin_bridge.cpp -o $@

# 真实恶意插件 TU：与宿主破坏性测试**同一个**源码，只换 ABI 后端。
$(BUILD)/malicious64.o: plugins/loader/malicious_plugin.cpp plugins/loader/malicious_plugin.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I plugins/loader -c plugins/loader/malicious_plugin.cpp -o $@

# 宿主自测：__atomic 自旋锁 + 8 线程并发 load + 伪造指针/路径/悬空句柄。
.PHONY: plugin-core-selftest
plugin-core-selftest: plugins/loader/plugin_core.cpp plugins/loader/core_selftest.cpp plugins/loader/plugin_core.h | $(BUILD)
	$(HOST_CXX) -std=c++17 -O2 -Wall -Wextra -DNEX_PC_HOST_TEST \
	    -I plugins/loader -I . \
	    plugins/loader/plugin_core.cpp plugins/loader/core_selftest.cpp \
	    -o $(BUILD)/plugin_core_selftest -pthread
	$(BUILD)/plugin_core_selftest

# 破坏性测试（阶段三 + 阶段四）：真实未签名恶意插件 + SIGSEGV 故障陷阱 +
# 16 线程 x 10000 次并发 + 中途热拔插。
# 被测代码与内核完全相同：plugin_core.cpp + malicious_plugin.cpp。
# 退出码 = 失败用例数；alarm(300) 是死锁看门狗。
.PHONY: plugin-core-breach
plugin-core-breach: plugins/loader/plugin_core.cpp plugins/loader/plugin_core.h \
                    plugins/loader/malicious_plugin.cpp plugins/loader/malicious_plugin.h \
                    plugins/loader/breach_test.cpp | $(BUILD)
	$(HOST_CXX) -std=c++17 -O2 -Wall -Wextra -DNEX_PC_HOST_TEST \
	    -I plugins/loader -I . \
	    plugins/loader/plugin_core.cpp plugins/loader/malicious_plugin.cpp \
	    plugins/loader/breach_test.cpp \
	    -o $(BUILD)/plugin_core_breach -pthread
	$(BUILD)/plugin_core_breach

# The 64-bit object list lives in ONE variable: the real link and the
# strict re-link used by tools/check_k64_undefined.sh must never diverge,
# otherwise the gate would validate a different binary than we ship.
KERNEL64_OBJS := $(BUILD)/entry64.o $(BUILD)/switch64to32.o $(BUILD)/kernel64.o $(BUILD)/kernel64_threads.o $(BUILD)/silent_telemetry64.o $(BUILD)/ai_engine64.o $(BUILD)/ai_plugin64.o $(BUILD)/kb64.o $(BUILD)/gguf64.o $(BUILD)/gguf_infer64.o $(BUILD)/memory_adapter64.o $(BUILD)/file_adapter64.o $(BUILD)/gguf_loader64.o $(BUILD)/knowledge_base64.o $(BUILD)/net64.o $(BUILD)/net_tls64.o $(BUILD)/tls_crypto64.o $(BUILD)/tls1364.o $(BUILD)/tls_x50964.o $(BUILD)/ai_config64.o $(BUILD)/ai_tooluse64.o $(BUILD)/ai_context64.o $(BUILD)/ai_usage64.o $(BUILD)/ai_kb64.o $(BUILD)/ai_redact64.o $(BUILD)/ai_coop64.o $(BUILD)/ai_market64.o $(BUILD)/distnet64.o $(BUILD)/gui64.o $(BUILD)/driver_loader64.o $(BUILD)/driver_elf64.o $(BUILD)/addrman64.o $(BUILD)/winloader64.o $(BUILD)/win32_64.o $(BUILD)/gdt64.o $(BUILD)/proc64.o $(BUILD)/vfs64.o $(BUILD)/perm64.o $(BUILD)/clr64.o $(BUILD)/osapi64.o $(BUILD)/nexos_compat64.o $(BUILD)/nexos_compat_asm64.o $(BUILD)/mforms64.o $(BUILD)/smp_impl64.o $(BUILD)/ap_trampoline.o $(BUILD)/systemalgo64.o $(BUILD)/hda64.o \
	$(BUILD)/net_mod_ip64.o $(BUILD)/net_mod_icmp64.o $(BUILD)/net_mod_udp64.o $(BUILD)/net_mod_tcp64.o $(BUILD)/net_mod_integ64.o $(BUILD)/net_mod_dhcp64.o \
	$(BUILD)/paging64.o $(BUILD)/nvme64.o $(BUILD)/usb64.o $(BUILD)/pm64.o $(BUILD)/wifi64.o $(BUILD)/security64.o \
	$(KTOBJS) $(BUILD)/kt_glue.o $(KTUIOBJS) \
	$(BUILD)/vmm64.o $(BUILD)/vnc_client64.o $(BUILD)/linux_manager64.o $(BUILD)/linux_guest_backend64.o $(BUILD)/svga64.o $(BUILD)/nexos_ai64.o $(BUILD)/gfx_engine64.o $(BUILD)/gfx_ime64.o $(BUILD)/ttf_render64.o $(BUILD)/user64.o \
	$(BUILD)/font_engine.o $(BUILD)/font_config.o $(BUILD)/pkgmgr.o \
	$(BUILD)/font_kernel_shim.o $(BUILD)/hb-ft.o

# FreeType + HarfBuzz are static archives; --start-group keeps the order
# independent.  They are kept OUT of KERNEL64_OBJS because that variable is
# also used as a target prerequisite list, where flags are not file names.
KERNEL64_LIBS := --start-group $(BUILD)/libharfbuzz.a $(BUILD)/libfreetype.a --end-group

# 可选：把插件加载器链进 64 位内核（默认 0，避免未做 .bss 容量检查就加 8 KiB）。
ifeq ($(K64_PLUGIN_LOADER),1)
KERNEL64_OBJS += $(BUILD)/plugin_loader64.o
endif

# 可选：微内核级插件核心（自旋锁/影子页表/哈希路由），默认 1。
# plugin_bridge 是内核侧接线（开机自检 + NexOS.Plugin::Dispatch icall），
# malicious64 是**真实**未签名恶意插件 TU（与宿主破坏性测试同一份源码）。
ifeq ($(K64_PLUGIN_CORE),1)
KERNEL64_OBJS += $(BUILD)/plugin_core64.o $(BUILD)/plugin_bridge64.o $(BUILD)/malicious64.o
endif

# ---- Package execution layer (P1a of the all-packages refactor) ----
#  pkgexec: SFS package registry (packages.man, generated from
#  packages/*/manifest.json) + the 0x0100 package syscall segment
#  handlers + the synchronous package lifecycle.  It CONSUMES the
#  Stage 22 ring-3 assets (gate / Sys64Regs / spaces) and owns none of
#  them.  See include/nexos/abi_v1.h and docs/PACKAGE_REFACTOR_PLAN.md.
KERNEL64_OBJS += $(BUILD)/pkgexec64.o $(BUILD)/sched_mlfq64.o $(BUILD)/sched_priority64.o

$(BUILD)/pkgexec64.o: src/pkg/pkgexec.cpp src/pkg/pkgexec.h include/nexos/abi_v1.h ttf_render.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I src -I src/pkg -I .attic64 -I include -I . -c src/pkg/pkgexec.cpp -o $@

$(BUILD)/sched_mlfq64.o: src/sched_mlfq.cpp src/sched_mlfq.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I src -I src/pkg -I include -I . -c src/sched_mlfq.cpp -o $@

$(BUILD)/sched_priority64.o: src/sched_priority.cpp src/sched_priority.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I src -I src/pkg -I include -I . -c src/sched_priority.cpp -o $@

$(BUILD)/kernel64.elf: $(KERNEL64_OBJS) $(BUILD)/libfreetype.a $(BUILD)/libharfbuzz.a .attic64/linker64.ld | $(BUILD)
	$(LD64) $(LDFLAGS64) -o $@ $(KERNEL64_OBJS) $(KERNEL64_LIBS)

# ---- build-time gate: no silent bind-to-zero symbols --------------------
# kernel64 links with --unresolved-symbols=ignore-all, so an undefined symbol
# becomes address 0 and any call through it triple-faults the machine (see
# tools/k64_undefined_allowlist.txt).  Re-link strictly and fail on anything
# that is not on the burn-down list.  SKIP_K64_CHECK=1 to bypass.
check-k64: $(KERNEL64_OBJS) $(BUILD)/libfreetype.a $(BUILD)/libharfbuzz.a .attic64/linker64.ld tools/check_k64_undefined.sh tools/k64_undefined_allowlist.txt
	@if [ "$(SKIP_K64_CHECK)" = "1" ]; then \
	   echo "    k64 undefined: check skipped (SKIP_K64_CHECK=1)"; \
	 else \
	   K64_OBJS='$(KERNEL64_OBJS) $(KERNEL64_LIBS)' \
	   K64_LDFLAGS='$(filter-out --unresolved-symbols=ignore-all,$(LDFLAGS64))' \
	   bash tools/check_k64_undefined.sh || exit 1; \
	 fi

.PHONY: check-k64

# ---- M-062: second disk for the multi-volume file manager -----------------
# The boot image has no partition table (flat SFS + MKFS layout), so a FAT32
# partition can only live on a SECOND disk.  tools/make_vol_disk.py writes
# LBA 0 MBR (one 0x0C partition) + MKFS at LBA 900 (+917 data) + a 24 MiB
# FAT32 at LBA 20480, seeded with a few files.  The kernel probes this disk
# through the ATA channel-1 path that kfsv_probe() only touches once MKFS has
# proven a secondary disk exists.  test_files_fs.py auto-runs this target.
.PHONY: data-vol
data-vol: $(BUILD)/data_vol.raw
$(BUILD)/data_vol.raw: tools/make_vol_disk.py | $(BUILD)
	python3 tools/make_vol_disk.py --out $@

$(BUILD)/ap_trampoline.o: .attic64/ap_trampoline.asm | $(BUILD)
	$(AS) -f bin -o $(BUILD)/ap_trampoline.bin .attic64/ap_trampoline.asm
	$(OBJCOPY64) -I binary -O elf64-x86-64 -B i386 --rename-section .data=.rodata $(BUILD)/ap_trampoline.bin $@

$(BUILD)/smp_impl64.o: smp_impl64.cpp .attic64/smp64.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -I.attic64 -c smp_impl64.cpp -o $@

# ELF relocations are needed, then wrap it in an ELF64 object via objcopy
# so it can be linked.  This exposes _binary_ap_trampoline_bin_start/end.
# ---- Vendor libraries (FreeType + HarfBuzz minimal builds) ----
FREETYPE_VER   := 2.13.2
HARFBUZZ_VER   := 8.5.0
VENDOR_DIR     := vendor

$(VENDOR_DIR)/freetype-$(FREETYPE_VER)/configure:
	@mkdir -p $(VENDOR_DIR)
	curl -L https://download.savannah.gnu.org/releases/freetype/freetype-$(FREETYPE_VER).tar.xz | tar -xJ -C $(VENDOR_DIR)

$(VENDOR_DIR)/harfbuzz-$(HARFBUZZ_VER)/meson.build:
	curl -L https://github.com/harfbuzz/harfbuzz/archive/refs/tags/$(HARFBUZZ_VER).tar.gz | tar -xz -C $(VENDOR_DIR)

# Both archives share one script (minimal FreeType modules, ANSI stdio
# backend, hosted-but-kernel-codegen HarfBuzz).  The script is idempotent and
# takes a lock, so the two rules can run under `make -j`.
$(BUILD)/libfreetype.a: $(VENDOR_DIR)/freetype-$(FREETYPE_VER)/configure \
                        tools/build_ttf_engine_wsl.sh | $(BUILD)
	bash tools/build_ttf_engine_wsl.sh

$(BUILD)/libharfbuzz.a: $(VENDOR_DIR)/harfbuzz-$(HARFBUZZ_VER)/meson.build \
                        tools/build_ttf_engine_wsl.sh | $(BUILD)
	bash tools/build_ttf_engine_wsl.sh

# ---- Font Engine + Package Manager ----
$(BUILD)/font_engine.o: src/gui/font_engine.cpp src/gui/font_engine.h \
                        $(BUILD)/libfreetype.a $(BUILD)/libharfbuzz.a | $(BUILD)
	$(CC64) $(CXX64FLAGS) -Isrc/gui \
	  -I$(VENDOR_DIR)/freetype-$(FREETYPE_VER)/include \
	  -I$(VENDOR_DIR)/harfbuzz-$(HARFBUZZ_VER)/src -c $< -o $@

$(BUILD)/font_config.o: src/gui/font_config.cpp src/gui/font_config.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -Isrc/gui -c $< -o $@

$(BUILD)/pkgmgr.o: pkgmgr.cpp pkgmgr.h | $(BUILD)
	$(CC64) $(CXX64FLAGS) -Isrc/gui -c $< -o $@

# Kernel-side libc/libm/stdio/setjmp glue for the two vendored libraries.
$(BUILD)/font_kernel_shim.o: src/gui/font_kernel_shim.cpp | $(BUILD)
	$(CC64) $(CXX64FLAGS) -Isrc/gui -c $< -o $@

# hb-ft.cc is NOT part of libharfbuzz.a because the archive was configured
# with -Dfreetype=disabled.  It is also HOSTED on purpose: gcc 16 refuses
# <cmath> under -ffreestanding, so CXX64FLAGS (which carries -ffreestanding)
# cannot be used here.  Everything that matters for ring 0 is still set.
HB_HAS_FREETYPE := -DHAVE_FREETYPE
HB_TRIM_DEFS    := -DHB_NO_MT -DHB_NO_MMAP -DHB_NO_OPEN -DHB_NO_ATEXIT \
                   -DHB_NDEBUG -DHB_NO_BUFFER_VERIFY -DHB_NO_GETENV \
                   -DHB_NO_ERRNO -DHB_NO_SETLOCALE -DHB_NO_AAT -DHB_NO_CFF \
                   -U_GLIBCXX_ASSERTIONS
HB_CXXFLAGS     := -Os -m64 -mno-red-zone -mcmodel=kernel \
                   -fno-stack-protector -fno-asynchronous-unwind-tables \
                   -fno-pic -fno-pie -fno-strict-aliasing -fno-exceptions \
                   -fno-rtti -fno-threadsafe-statics -ffunction-sections \
                   -fdata-sections -w

$(BUILD)/hb-ft.o: $(VENDOR_DIR)/harfbuzz-$(HARFBUZZ_VER)/src/hb-ft.cc | $(BUILD)
	$(CC64) $(HB_CXXFLAGS) $(HB_HAS_FREETYPE) $(HB_TRIM_DEFS) \
	  -I$(VENDOR_DIR)/harfbuzz-$(HARFBUZZ_VER)/src \
	  -I$(VENDOR_DIR)/freetype-$(FREETYPE_VER)/include -c $< -o $@

# ----- Extract flat 64-bit kernel binary -----
# A 32-bit (i686-elf) objcopy cannot read the ELF64 input, so the 64-bit
# binutils objcopy must be used here (OBJCOPY64).  On multilib Linux builds
# OBJCOPY64 defaults to $(OBJCOPY) and everything is one toolchain.
OBJCOPY64 ?= $(OBJCOPY)
$(BUILD)/kernel64.bin: $(BUILD)/kernel64.elf check-k64 | $(BUILD)
	$(OBJCOPY64) -O binary $< $@

# ----- ZIP compression/decompression of kernel binary -----
ZIP_TOOL := tools/zip_kernel.py

$(BUILD)/kernel64.zip: $(BUILD)/kernel64.bin | $(BUILD)
	$(PYTHON) $(ZIP_TOOL) compress $< $@

$(BUILD)/kernel64.unzip: $(BUILD)/kernel64.zip | $(BUILD)
	$(PYTHON) $(ZIP_TOOL) decompress $< $@

