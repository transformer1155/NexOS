// =====================================================================
//  usr64/hello64.c - first REAL C program for NexOS 64-bit ring 3
// ---------------------------------------------------------------------
//  Built by the Makefile's "libc64 (agent: libc64)" section into a flat
//  blob (sfs_files/hello64), loaded with `probe64 hello64` from the
//  64-bit text shell.  Exercises the whole usr64/ stack: crt0 entry,
//  inline syscall wrappers (nxos.h), and the freestanding libc.
//
//  Markers the driver (tools/test_libc64.py) asserts on COM1:
//      HELLO_C64 / DEC=4242 / HEX=0x1092 / CH=Z / STR=ok
//      no STACK_BAD, probe64 returned rc=0x2A (return 42)
// =====================================================================
#include "nexos.h"

// Deterministic 256-byte pattern for the stack write/read check.
static unsigned char pattern_byte(int i){
    return (unsigned char)(((i * 7) + 0x5A) ^ (i << 1));
}

int main(void){
    // ---- 1. puts through the full libc -> write() -> int 0x80 path ----
    puts("HELLO_C64");

    // ---- 2. printf: all four required conversions ----------------------
    printf("DEC=%d HEX=0x%x CH=%c STR=%s\n", 4242, 4242, 'Z', "ok");

    // ---- 3. stack write/read check: 256-byte pattern on the stack ------
    // volatile so the compiler cannot fold the read back to the writes.
    volatile unsigned char buf[256];
    for (int i = 0; i < 256; i++) buf[i] = pattern_byte(i);
    int stack_bad = 0;
    for (int i = 0; i < 256; i++){
        if (buf[i] != pattern_byte(i)){ stack_bad = 1; break; }
    }

    // ---- 4. libc self-checks (evidence lines, driver-optional) ---------
    int libc_bad = 0;
    if (strlen("HELLO_C64") != 9) libc_bad = 1;
    if (strcmp("abc", "abd") >= 0) libc_bad = 1;
    if (strcmp("abd", "abc") <= 0) libc_bad = 1;
    if (strcmp("abc", "abc") != 0) libc_bad = 1;
    if (strncmp("abcdef", "abcxyz", 3) != 0) libc_bad = 1;
    if (strncmp("abcdef", "abcxyz", 4) == 0) libc_bad = 1;

    unsigned char m1[16], m2[16];
    memset(m1, 0x5A, sizeof(m1));
    for (int i = 0; i < 16; i++) if (m1[i] != 0x5A) libc_bad = 1;
    memset(m2, 0, sizeof(m2));
    memcpy(m2, m1, sizeof(m2));
    for (int i = 0; i < 16; i++) if (m2[i] != 0x5A) libc_bad = 1;

    // memmove must handle BOTH overlap directions
    unsigned char ov[8] = {1,2,3,4,5,6,7,8};
    memmove(ov + 2, ov, 6);            // forward overlap: ov={1,2,1,2,3,4,5,6}
    if (ov[2] != 1 || ov[3] != 2 || ov[7] != 6) libc_bad = 1;
    unsigned char ov2[8] = {1,2,3,4,5,6,7,8};
    memmove(ov2, ov2 + 2, 6);          // backward overlap
    if (ov2[0] != 3 || ov2[5] != 8) libc_bad = 1;

    puts(libc_bad ? "LIBC_BAD" : "LIBC_OK");

    // negative / unsigned / zero-pad / getpid (no-arg syscall) evidence
    printf("NEG=%d U=%u W=%05d\n", -7, -7, 42);
    printf("PID=%d\n", (int)nx_getpid());   // kernel answers 4242

    puts(stack_bad ? "STACK_BAD" : "STACK_OK");

    return stack_bad ? 1 : 42;
}
