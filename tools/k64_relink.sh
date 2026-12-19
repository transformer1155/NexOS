#!/usr/bin/env bash
# Reproduce the strict k64 re-link and print ld diagnostics verbatim.
set -u
cd /mnt/e/NexOS/NexOS
OBJS=$(grep '^KERNEL64_OBJS' Makefile | head -1 | sed 's/^KERNEL64_OBJS *:= *//' | sed 's/\\$//')
# Expand $(BUILD) manually
OBJS=${OBJS//\$\(BUILD\)/build}
# The first line may be continued; append the known continuation lines
OBJS="$OBJS $(grep -A3 '^KERNEL64_OBJS :=' Makefile | tail -3 | tr -d '\\' | tr '\n' ' ' | sed 's/\$(BUILD)/build/g')"
# Clean up make conditional lines accidentally captured
OBJS=$(printf '%s' "$OBJS" | tr ' ' '\n' | grep '^build/.*\.o$' | tr '\n' ' ')
echo "objects: $(printf '%s' "$OBJS" | wc -w)"
ld -m elf_x86_64 -nostdlib -T .attic64/linker64.ld -z noexecstack \
    -o /tmp/k64-relink.elf $OBJS \
    --start-group build/libharfbuzz.a build/libfreetype.a --end-group 2>&1 | head -40
echo "ld rc=$?"
