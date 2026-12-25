#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
"""Sends one Node job to the app and prints what comes back.

job.py [-t SECONDS] [launcher and node arguments...]
job.py [-t SECONDS] --args-file FILE    the same arguments, one per line
Exit status: the job's, 3 when the app does not answer, 4 when the
connection ended without a status, 124 on timeout."""
import os
import re
import socket
import sys
import time


def host():
    if "PS5_HOST" in os.environ:
        return os.environ["PS5_HOST"]
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    try:
        for line in open(os.path.join(root, ".env")):
            if line.startswith("PS5_HOST="):
                return line.split("=", 1)[1].strip().strip("\"'")
    except OSError:
        pass
    sys.exit("PS5_HOST is not set, here or in .env at the root of the repository")


args, limit = sys.argv[1:], 60
if args[:1] == ["-t"]:
    limit, args = float(args[1]), args[2:]
if args[:1] == ["--args-file"]:
    args = [l for l in open(args[1]).read().split("\n") if l]
if not args or any("\n" in a or not a for a in args):
    sys.exit(__doc__)
# Between two jobs the app loads itself again: a few seconds with nobody on
# the port.
give_up = time.time() + float(os.environ.get("APP_WAIT", 12))
while True:
    try:
        s = socket.create_connection((host(), 9079), 5)
        break
    except OSError as e:
        if time.time() > give_up:
            print("the app does not answer:", e.strerror or "timeout", file=sys.stderr)
            sys.exit(3)
        time.sleep(0.1)
start = time.time()
s.sendall(("\n".join(args) + "\n\n").encode())
tail = b""
while True:
    left = start + limit - time.time()
    if left <= 0:
        print("\njob.py: time is up", file=sys.stderr)
        sys.exit(124)
    s.settimeout(left)
    try:
        data = s.recv(65536)
    except socket.timeout:
        continue
    except ConnectionError:
        data = b""
    if not data:
        break
    sys.stdout.buffer.write(re.sub(rb"\n?\x1eps5-exit -?\d+\n", b"", data))
    sys.stdout.flush()
    tail = (tail + data)[-200:]
    if re.search(rb"\x1eps5-exit -?\d+\n$", tail):
        break
s.close()
code = re.search(rb"\x1eps5-exit (-?\d+)\n$", tail)
print("[%s, %.2f s]" % ("exit " + code[1].decode() if code else "no status", time.time() - start), file=sys.stderr)
sys.exit(int(code[1]) & 255 if code else 4)
