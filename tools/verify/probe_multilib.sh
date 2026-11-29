#!/bin/bash
# Probe whether 32-bit glibc headers / multilib are present in WSL.
echo "=== compiler & distro ==="
gcc --version | head -1
grep PRETTY_NAME /etc/os-release
echo "=== installed multilib packages ==="
dpkg -l 2>/dev/null | grep -E 'gcc-multilib|libc6-dev-i386|libc6-dev-amd64|g\+\+-multilib' | awk '{print $2, $3}'
echo "=== 32-bit compile probe ==="
cat > /tmp/nexos_t32.c <<'EOF'
#include <stdint.h>
int main(void){ return 0; }
EOF
gcc -m32 /tmp/nexos_t32.c -o /tmp/nexos_t32 2>&1 | head -12
if [ -x /tmp/nexos_t32 ]; then
    echo "M32_OK=1"
else
    echo "M32_OK=0"
fi
