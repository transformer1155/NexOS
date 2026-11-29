#!/bin/busybox sh
# Guest-side TCP evidence: fetch a body from the VMM's HTTP peer at 10.0.2.2.
#
# Reuse the proven stage-12 bring-up verbatim rather than duplicating it:
# net.sh loads failover -> net_failover -> virtio_net, brings eth0 up, sets
# 10.0.2.15/24 and the default route, and pings 10.0.2.2 three times.  That
# ping is deliberately kept -- it is the link-evidence that precedes TCP.
#
# Every external command is spelled "busybox <applet>": the initramfs has no
# /bin symlink farm.  No sleeps: this VMM charges a timer wakeup for each one.
URL=http://10.0.2.2/
say() { echo "[tcp] $1"; }

say "reusing net.sh bring-up"
busybox sh /net.sh
say "net.sh exit=$?"

say "fetching $URL"
# The initramfs is a bare cpio: /tmp is not pre-created.  Without it busybox
# wget fails with "can't open '/tmp/http.out'" *after* a perfectly good HTTP
# exchange, which looks exactly like a broken TCP peer in the logs.
busybox mkdir -p /tmp
busybox wget -q -T 15 -O /tmp/http.out "$URL"
say "wget exit=$?"

BODY=$(busybox cat /tmp/http.out 2>/dev/null)
say "body=$BODY"
say "ready"

# The peer is expected to serve exactly NEXOS-TCP-OK (command substitution
# above strips the trailing newline).  Report the mismatch as a distinct
# marker so the acceptance log tells "transport failed" from "wrong body".
if [ "$BODY" = "NEXOS-TCP-OK" ]; then
    say "MATCH"
    exit 0
else
    say "MISMATCH"
    exit 1
fi
