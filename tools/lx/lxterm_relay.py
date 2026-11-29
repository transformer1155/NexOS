#!/usr/bin/env python3
"""Relay a real terminal to the NexOS LX guest.

The guest's console is the VMM's forwarded byte stream (host ttyS1, a plain
file), and the keyboard is a unix socket the VMM polls from an isa-serial at
0x640.  This script is the human between them:

    stdout  <- new bytes of the console log   (what the guest printed)
    socket  <- raw stdin bytes                (what you type)

Ctrl-A then x quits (Ctrl-C is passed through -- the guest may want it).
"""
import os
import re
import select
import socket
import sys
import termios
import time
import tty

sock_path, con_path = sys.argv[1], sys.argv[2]

sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
deadline = time.time() + 60
while True:
    try:
        sock.connect(sock_path)
        break
    except (FileNotFoundError, ConnectionRefusedError):
        if time.time() > deadline:
            sys.stderr.write("lxterm: keyboard socket never appeared\n")
            sys.exit(1)
        time.sleep(0.3)

out = sys.stdout.buffer
fd = sys.stdin.fileno()
is_tty = os.isatty(fd)
saved = termios.tcgetattr(fd) if is_tty else None
pos = 0
banner = (b"\r\n[lxterm] type at the nxsh prompt.  Ctrl-A x quits.\r\n")
out.write(banner)
out.flush()

try:
    if is_tty:
        tty.setraw(fd)
    while True:
        # console -> screen
        try:
            with open(con_path, "rb") as f:
                f.seek(pos)
                chunk = f.read()
                if chunk:
                    pos += len(chunk)
                    out.write(chunk.replace(b"\n", b"\r\n"))
                    out.flush()
        except FileNotFoundError:
            pass

        r, _, _ = select.select([fd], [], [], 0.2)
        if not r:
            continue
        data = os.read(fd, 256)
        if not data:
            break
        if data in (b"\x01", ):           # Ctrl-A: wait for the next key
            nxt = os.read(fd, 1)
            if nxt in (b"x", b"X"):
                break
            data = nxt
        sock.sendall(data)
finally:
    if is_tty:
        termios.tcsetattr(fd, termios.TCSADRAIN, saved)
    out.write(b"\r\n[lxterm] detached\r\n")
    out.flush()
