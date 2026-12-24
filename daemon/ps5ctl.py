#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
"""Command-line client for the PS5 job daemon (protocol: see protocol.h).

  ps5ctl.py status
  ps5ctl.py exec job.elf [--timeout SECONDS]
  ps5ctl.py run /data/remote.elf [--timeout SECONDS] [--args-file FILE] [ARG ...]
  ps5ctl.py script job.js [--timeout SECONDS] [--memory MIB]
  ps5ctl.py script -e 'print(1 + 1)'
  ps5ctl.py upload local_file /data/remote_file
  ps5ctl.py download /data/remote_file [local_file]
  ps5ctl.py shutdown

exec, run and script print the job's output as it is produced. run starts
an ELF that is already on the console and hands it the arguments, one per
line, in a file the job can find (see PS5D_EXEC_FILE in protocol.h). Put
"--" before arguments that start with a dash.

The console's address comes from --host, else the PS5_HOST environment
variable, else the .env file at the repository root (see .env.example).
"""

import argparse
import json
import os
import socket
import struct
import sys

EXEC, UPLOAD, STATUS, RESULT, STATUS_RESP, SHUTDOWN, SCRIPT, DOWNLOAD, FILE, ERROR = 1, 2, 3, 4, 5, 6, 7, 8, 9, 0x7F
OUTPUT, EXEC_STREAM, SCRIPT_STREAM = 0x0A, 0x0B, 0x0C
EXEC_FILE, EXEC_FILE_STREAM = 0x0D, 0x0E
RES_EXIT_KNOWN, RES_TIMED_OUT, RES_TRUNCATED, RES_STILL_RUNNING = 1, 2, 4, 8


def load_local_env():
    """Read KEY=VALUE lines from the repository's .env into the environment.

    Variables that are already set win, so a real environment variable
    overrides the file.
    """
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".env")
    try:
        f = open(path)
    except OSError:
        return
    with f:
        for line in f:
            line = line.strip()
            if line and not line.startswith("#") and "=" in line:
                key, value = line.split("=", 1)
                os.environ.setdefault(key.strip(), value.strip())


NO_HOST = "no console address: pass --host, set PS5_HOST, or copy .env.example to .env and edit it"


def recv_exact(sock, n):
    chunks = []
    while n:
        chunk = sock.recv(min(n, 1 << 16))
        if not chunk:
            raise ConnectionError("daemon closed the connection")
        chunks.append(chunk)
        n -= len(chunk)
    return b"".join(chunks)


def request(host, port, msg_type, payload=b""):
    with socket.create_connection((host, port), timeout=10) as sock:
        sock.settimeout(None)
        sock.sendall(struct.pack(">IB", 1 + len(payload), msg_type) + payload)
        length, reply_type = struct.unpack(">IB", recv_exact(sock, 5))
        return reply_type, recv_exact(sock, length - 1)


def request_stream(host, port, msg_type, payload, on_output):
    """Like request, for the _STREAM requests: passes each part of the job's
    output to on_output as it arrives and returns the final reply."""
    with socket.create_connection((host, port), timeout=10) as sock:
        sock.settimeout(None)
        sock.sendall(struct.pack(">IB", 1 + len(payload), msg_type) + payload)
        while True:
            length, reply_type = struct.unpack(">IB", recv_exact(sock, 5))
            body = recv_exact(sock, length - 1)
            if reply_type != OUTPUT:
                return reply_type, body
            on_output(body)


def exec_file_payload(remote, timeout_ms, block=b""):
    """The payload of EXEC_FILE and EXEC_FILE_STREAM."""
    path = remote.encode()
    return struct.pack(">IH", timeout_ms, len(path)) + path + block


def args_block(args):
    """One argument per line, as the jobs expect it."""
    for a in args:
        if "\n" in a:
            raise SystemExit("ps5ctl: an argument cannot contain a line break")
    return "".join(a + "\n" for a in args).encode()


def write_output(data):
    sys.stdout.buffer.write(data)
    sys.stdout.flush()


def show(reply_type, body):
    """Print a reply and return the process exit status."""
    if reply_type == ERROR:
        print("daemon error: " + body.decode(errors="replace"), file=sys.stderr)
        return 1
    if reply_type == STATUS_RESP:
        print(json.dumps(json.loads(body), indent=2))
        return 0
    if reply_type == RESULT:
        flags, exit_code = struct.unpack(">Bi", body[:5])
        sys.stdout.buffer.write(body[5:])
        sys.stdout.flush()
        notes = []
        if flags & RES_TIMED_OUT:
            notes.append("timed out, job still running on the console" if flags & RES_STILL_RUNNING else "timed out")
        if flags & RES_TRUNCATED:
            notes.append("output truncated")
        notes.append(f"exit code {exit_code}" if flags & RES_EXIT_KNOWN else "exit code unknown")
        print("[" + ", ".join(notes) + "]", file=sys.stderr)
        if flags & RES_TIMED_OUT:
            return 124
        return exit_code & 0xFF if flags & RES_EXIT_KNOWN else 0
    print(f"unexpected reply type 0x{reply_type:02x}", file=sys.stderr)
    return 1


def main():
    load_local_env()
    parser = argparse.ArgumentParser(description="Client for the PS5 job daemon")
    parser.add_argument("--host", default=os.environ.get("PS5_HOST"))
    parser.add_argument("--port", type=int, default=int(os.environ.get("PS5D_PORT", "9078")))
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("status")
    sub.add_parser("shutdown")
    p_exec = sub.add_parser("exec")
    p_exec.add_argument("elf")
    p_exec.add_argument("--timeout", type=float, default=0, help="seconds, 0 = no limit")
    p_run = sub.add_parser("run")
    p_run.add_argument("remote", help="path of the ELF on the console")
    p_run.add_argument("--timeout", type=float, default=0, help="seconds, 0 = no limit")
    p_run.add_argument("--args-file", help="file holding the argument block, sent as it is")
    p_run.add_argument("args", nargs="*", help="arguments for the job")
    p_script = sub.add_parser("script")
    p_script.add_argument("file", nargs="?", help="JavaScript file, or - for stdin")
    p_script.add_argument("-e", "--eval", help="JavaScript source given inline")
    p_script.add_argument("--timeout", type=float, default=0, help="seconds, 0 = no limit")
    p_script.add_argument("--memory", type=int, default=0, help="MiB, 0 = daemon default")
    p_upload = sub.add_parser("upload")
    p_upload.add_argument("local")
    p_upload.add_argument("remote")
    p_download = sub.add_parser("download")
    p_download.add_argument("remote")
    p_download.add_argument("local", nargs="?", default="-", help="where to save it; default: standard output")
    args = parser.parse_args()
    if not args.host:
        parser.error(NO_HOST)

    if args.cmd == "status":
        reply = request(args.host, args.port, STATUS)
    elif args.cmd == "shutdown":
        reply = request(args.host, args.port, SHUTDOWN)
    elif args.cmd == "exec":
        with open(args.elf, "rb") as f:
            elf = f.read()
        payload = struct.pack(">I", int(args.timeout * 1000)) + elf
        reply = request_stream(args.host, args.port, EXEC_STREAM, payload, write_output)
    elif args.cmd == "run":
        if args.args_file is not None:
            if args.args:
                parser.error("give --args-file or arguments, not both")
            with open(args.args_file, "rb") as f:
                block = f.read()
        else:
            block = args_block(args.args)
        payload = exec_file_payload(args.remote, int(args.timeout * 1000), block)
        reply = request_stream(args.host, args.port, EXEC_FILE_STREAM, payload, write_output)
    elif args.cmd == "script":
        if args.eval is not None:
            source = args.eval.encode()
        elif args.file in (None, "-"):
            source = sys.stdin.buffer.read()
        else:
            with open(args.file, "rb") as f:
                source = f.read()
        payload = struct.pack(">II", int(args.timeout * 1000), args.memory) + source
        reply = request_stream(args.host, args.port, SCRIPT_STREAM, payload, write_output)
    elif args.cmd == "download":
        path = args.remote.encode()
        reply = request(args.host, args.port, DOWNLOAD, struct.pack(">H", len(path)) + path)
        if reply[0] == FILE:
            if args.local == "-":
                sys.stdout.buffer.write(reply[1])
                sys.stdout.flush()
            else:
                with open(args.local, "wb") as f:
                    f.write(reply[1])
            print(f"[{len(reply[1])} bytes]", file=sys.stderr)
            return 0
    else:
        with open(args.local, "rb") as f:
            data = f.read()
        path = args.remote.encode()
        reply = request(args.host, args.port, UPLOAD, struct.pack(">H", len(path)) + path + data)
    return show(*reply)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except OSError as e:
        print(f"ps5ctl: {e}", file=sys.stderr)
        sys.exit(2)
