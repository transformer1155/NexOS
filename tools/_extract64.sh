#!/usr/bin/env bash
# Temp extraction helper #3 for ring-3 port (not part of the build).
cd /mnt/e/NexOS/NexOS || exit 1
OUT=build/extract64c.txt
{
  echo '===FLAGS==='
  sed -n '145,160p' Makefile
  echo '===K64OBJ_RULES==='
  sed -n '1775,1800p' Makefile
  echo '===K64OBJS_DEF==='
  grep -n 'KERNEL64_OBJS' Makefile | head -6
  sed -n "$(grep -n '^KERNEL64_OBJS' Makefile | head -1 | cut -d: -f1),+14p" Makefile
  echo '===K64_LINK_RULE==='
  sed -n '2030,2070p' Makefile
  echo '===BADPTR_RULES==='
  sed -n '838,860p' Makefile
  echo '===ENTRY64_RULE==='
  grep -n 'entry64.o' Makefile | head -5
  echo '===DONE3==='
} > "$OUT" 2>&1
echo "wrote $OUT"
