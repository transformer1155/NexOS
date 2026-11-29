#!/bin/bash
echo "=== modules dir ==="
ls -d /lib/modules/* 2>&1
for d in /lib/modules/*/kernel/arch/x86/kvm; do
  echo "-- $d --"
  ls -la "$d" 2>&1
done
echo "=== built-in kvm config ==="
for c in /proc/config.gz /boot/config-$(uname -r); do
  if [ -f "$c" ]; then
    echo "-- $c --"
    zcat "$c" 2>/dev/null | grep -E '^CONFIG_KVM|^CONFIG_KVM_AMD|^CONFIG_KVM_INTEL' || grep -E '^CONFIG_KVM|^CONFIG_KVM_AMD|^CONFIG_KVM_INTEL' "$c"
    break
  fi
done
echo "=== kvm device nodes ==="
ls -la /dev | grep -i kvm || echo "none"
