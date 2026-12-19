#!/usr/bin/env bash
set -u
cd /mnt/e/NexOS/NexOS
cp .attic64/linker64.ld /tmp/linker64.measure.ld
sed -i 's/ASSERT(__bss_end <= 0x840000/ASSERT(__bss_end <= 0x900000/' /tmp/linker64.measure.ld
CMD=$(cat /tmp/k64cmd.txt)
CMD=${CMD/-T .attic64\/linker64.ld/-T \/tmp\/linker64.measure.ld}
CMD=${CMD/-o \/tmp\/k64.elf/-o \/tmp\/k64.measure.elf}
bash -c "$CMD" >/dev/null 2>/tmp/k64m.err
echo "rc=$?"
readelf -sW /tmp/k64.measure.elf | grep -E '__bss_end| __bss_start' | head
size /tmp/k64.measure.elf
head -5 /tmp/k64m.err
