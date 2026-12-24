#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
"""Tests for the daemon, run on the PC against the native build.

    make host && ./test_host.py

A stand-in for the console's ELF loader listens on a local port. It treats
the bytes after the ELF magic as a command (see fake_loader), which lets the
tests produce slow jobs, large outputs and, with "proc:", real processes:
like the console's loader, it starts them as its own children, which makes
them siblings of the daemon.
"""

import hashlib
import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

import ps5ctl as c

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = os.path.join(HERE, "ps5d-host")
HOST = "127.0.0.1"
DPORT, LPORT = 19078, 19021
MAGIC = b"\x7fELF"

TMP = tempfile.mkdtemp(prefix="ps5d-test-")
ROOT = TMP + "/root/"
os.mkdir(ROOT)

failures = 0
daemons = []
jobs_started = []  # processes started by the stand-in loader


def check(name, cond, detail=""):
    global failures
    print(("PASS  " if cond else "FAIL  ") + name + ("" if cond else f"   {detail!r}"))
    if not cond:
        failures += 1


def fake_loader():
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((HOST, LPORT))
    srv.listen(32)

    def serve(conn):
        data = b""
        while chunk := conn.recv(1 << 16):
            data += chunk
        cmd = data[4:64]
        if cmd.startswith(b"proc:"):
            shell = data[9:].split(b"\0")[0].decode()
            proc = subprocess.Popen(["sh", "-c", shell], stdin=subprocess.DEVNULL,
                                    stdout=conn.fileno(), stderr=conn.fileno())
            jobs_started.append(proc)
            conn.close()
            # Leave the exited process unreaped for a moment: that is when
            # the daemon reads its exit status.
            os.waitid(os.P_PID, proc.pid, os.WEXITED | os.WNOWAIT)
            time.sleep(0.5)
            proc.wait()
            return
        try:
            if cmd.startswith(b"sleep:"):
                conn.sendall(b"before sleep\n")
                time.sleep(float(cmd[6:].split(b";")[0]))
                conn.sendall(b"after sleep\n")
            elif cmd.startswith(b"big:"):
                conn.sendall(b"x" * int(cmd[4:].split(b";")[0]))
            else:
                digest = hashlib.sha256(data).hexdigest().encode()
                conn.sendall(b"got %d bytes sha=%s\n" % (len(data), digest))
        except OSError:
            pass  # the daemon stopped listening (timeout or client left)
        conn.close()

    def loop():
        while True:
            conn, _ = srv.accept()
            threading.Thread(target=serve, args=(conn,), daemon=True).start()

    threading.Thread(target=loop, daemon=True).start()


def start_daemon(loader_port=LPORT):
    """Start a daemon and wait until this very process answers a status call."""
    env = dict(os.environ, PS5D_PORT=str(DPORT), PS5D_LOADER_PORT=str(loader_port), PS5D_ROOT=ROOT,
               PS5D_FAST_SLOTS="2")
    log = open(os.path.join(TMP, "daemon.log"), "ab")
    proc = subprocess.Popen([BIN], env=env, stdout=log, stderr=log)
    daemons.append(proc)
    deadline = time.time() + 20
    while time.time() < deadline:
        try:
            t, b = req(c.STATUS)
            if t == c.STATUS_RESP and json.loads(b)["pid"] == proc.pid:
                return proc
        except (OSError, ConnectionError):
            pass
        time.sleep(0.1)
    raise SystemExit("daemon did not start; see " + log.name)


def req(msg_type, payload=b""):
    return c.request(HOST, DPORT, msg_type, payload)


def status():
    return json.loads(req(c.STATUS)[1])


def run_elf(elf, timeout_ms=0):
    return req(c.EXEC, struct.pack(">I", timeout_ms) + elf)


def upload(path, data):
    p = path.encode() if isinstance(path, str) else path
    return req(c.UPLOAD, struct.pack(">H", len(p)) + p + data)


def download(path):
    p = path.encode() if isinstance(path, str) else path
    return req(c.DOWNLOAD, struct.pack(">H", len(p)) + p)


def parse(body):
    return body[0], struct.unpack(">i", body[1:5])[0], body[5:]


def js(source, timeout_ms=10000, mem_mb=0):
    """Run a script; returns (flags, exit_code, output text)."""
    t, b = req(c.SCRIPT, struct.pack(">II", timeout_ms, mem_mb) + source.encode())
    assert t == c.RESULT, (t, b)
    flags, code, out = parse(b)
    return flags, code, out.decode(errors="replace")


class Conn:
    """One connection carrying several requests."""

    def __init__(self):
        self.sock = socket.create_connection((HOST, DPORT))

    def send(self, msg_type, payload=b""):
        self.sock.sendall(struct.pack(">IB", 1 + len(payload), msg_type) + payload)

    def recv(self):
        n, t = struct.unpack(">IB", c.recv_exact(self.sock, 5))
        return t, c.recv_exact(self.sock, n - 1)

    def rr(self, msg_type, payload=b""):
        self.send(msg_type, payload)
        return self.recv()

    def close(self):
        self.sock.close()


def stream(msg_type, payload, conn=None):
    """Send a _STREAM request; returns [(seconds since sent, type, body), ...] up to the final reply."""
    own = conn is None
    if own:
        conn = Conn()
    t0 = time.time()
    conn.send(msg_type, payload)
    frames = []
    while True:
        t, b = conn.recv()
        frames.append((time.time() - t0, t, b))
        if t != c.OUTPUT:
            break
    if own:
        conn.close()
    return frames


def stream_js(source, timeout_ms=10000, conn=None):
    return stream(c.SCRIPT_STREAM, struct.pack(">II", timeout_ms, 0) + source.encode(), conn)


def joined(frames):
    """The job's whole output, and the flags and exit code of its result."""
    assert frames[-1][1] == c.RESULT, frames[-1]
    flags, code, tail = parse(frames[-1][2])
    return b"".join(b for _, _, b in frames[:-1]) + tail, flags, code


def test_stream():
    known = c.RES_EXIT_KNOWN
    wait = "const t = Date.now(); while (Date.now() - t < %d) {}"

    fr = stream_js(f"print('first'); {wait % 800}; print('second')")
    out, flags, code = joined(fr)
    check("a streaming script sends its output while it runs",
          len(fr) >= 2 and fr[0][1] == c.OUTPUT and fr[0][2] == b"first\n" and fr[0][0] < 0.6
          and fr[-1][0] >= 0.75 and out == b"first\nsecond\n" and (flags, code) == (known, 0),
          [(round(t, 2), k, b[:40]) for t, k, b in fr])
    check("the result of a streaming job carries only what was not sent yet",
          parse(fr[-1][2])[2] == b"second\n", fr[-1])

    fr = stream_js("1 + 1")
    check("a streaming script that prints nothing gets just the result",
          len(fr) == 1 and joined(fr) == (b"", known, 0), fr)

    fr = stream_js(f"for (let i = 0; i < 40; i++) {{ print('line', i, 'x'.repeat(50000)); {wait % 20} }}")
    out, flags, code = joined(fr)
    want = b"".join(b"line %d %s\n" % (i, b"x" * 50000) for i in range(40))
    check("a streamed output arrives whole and in order, in several parts",
          out == want and len(fr) >= 3 and all(b for _, k, b in fr[:-1]) and (flags, code) == (known, 0),
          (len(out), len(want), len(fr)))

    fr = stream_js(f"print('x'); {wait % 500}; throw new Error('boom')")
    out, flags, code = joined(fr)
    check("a streaming script that fails sends its output, then the error",
          fr[0][2] == b"x\n" and out.startswith(b"x\n") and b"Error: boom" in out and (flags, code) == (known, 1),
          (out, flags, code))

    fr = stream_js("print('start'); for (;;) {}", 700)
    out, flags, code = joined(fr)
    check("a streaming script that times out has sent its output by then",
          fr[0][2] == b"start\n" and fr[0][0] < 0.6 and (flags, code) == (known | c.RES_TIMED_OUT, 124)
          and out.startswith(b"start\n"), (out[:80], flags, code))

    fr = stream_js(f"const s = 'y'.repeat(1 << 20); for (let i = 0; i < 9; i++) {{ print(s); {wait % 100} }}")
    out, flags, code = joined(fr)
    check("a streamed output is cut at 8 MiB in all",
          len(out) == 8 << 20 and flags == known | c.RES_TRUNCATED and len(fr) >= 3, (len(out), flags, len(fr)))

    fr = stream(c.EXEC_STREAM, struct.pack(">I", 10000) + MAGIC + b"proc:echo one; sleep 0.8; echo two; exit 3\0")
    out, flags, code = joined(fr)
    check("a streaming ELF job sends its output while it runs",
          len(fr) >= 2 and fr[0][2] == b"one\n" and fr[0][0] < 0.6 and fr[-1][0] >= 0.75
          and out == b"one\ntwo\n" and (flags, code) == (known, 3), [(round(t, 2), k, b[:40]) for t, k, b in fr])

    plain = run_elf(MAGIC + b"hi")
    fr = stream(c.EXEC_STREAM, struct.pack(">I", 0) + MAGIC + b"hi")
    check("a streaming ELF job whose process is not identified gives the same output",
          joined(fr)[0] == parse(plain[1])[2] != b"", (fr, plain))

    conn = Conn()
    a = joined(stream_js(f"print(1); {wait % 400}; print(2)", conn=conn))[0]
    b = conn.rr(c.SCRIPT, struct.pack(">II", 0, 0) + b"print(3)")
    d = joined(stream_js("print(4)", conn=conn))[0]
    e = conn.rr(c.STATUS)[0]
    conn.close()
    check("streaming and plain requests mix on one connection",
          (a, parse(b[1])[2], d, e) == (b"1\n2\n", b"3\n", b"4\n", c.STATUS_RESP), (a, b, d, e))

    conn = Conn()
    conn.send(c.SCRIPT_STREAM, struct.pack(">II", 0, 0) + b"print('going'); for (;;) {}")
    first = conn.recv()
    running = status()["jobs_active"]
    conn.close()
    deadline = time.time() + 5
    while status()["jobs_active"] and time.time() < deadline:
        time.sleep(0.1)
    check("a streaming job stops when its client leaves",
          first == (c.OUTPUT, b"going\n") and running == 1 and status()["jobs_active"] == 0, (first, running))

    t, b = req(c.SCRIPT_STREAM, b"abc")
    t2, b2 = req(c.EXEC_STREAM, struct.pack(">I", 0) + b"JUNKJUNK")
    check("streaming requests are checked like the plain ones", (t, t2) == (c.ERROR, c.ERROR), (b, b2))


def test_status():
    st = status()
    check("status", st["version"] and st["ncpu"] > 0 and st["ncpu_usable"] > 0
          and st["jobs_total"] == 0 and st["quickjs"], st)


def test_exec():
    elf = MAGIC + os.urandom(300000)
    t, b = run_elf(elf)
    f, code, out = parse(b)
    want = b"got %d bytes sha=%s\n" % (len(elf), hashlib.sha256(elf).hexdigest().encode())
    check("exec relays the whole ELF", t == c.RESULT and f == 0 and out == want, (t, f, out[:80]))

    t, b = run_elf(MAGIC)
    check("exec accepts a 4-byte ELF", t == c.RESULT and parse(b)[2].startswith(b"got 4 bytes"), (t, b[:80]))

    t, b = run_elf(b"MZ" + b"\0" * 100000)
    check("exec rejects a non-ELF", t == c.ERROR and b"not an ELF" in b, (t, b))
    t, b = run_elf(b"ab")
    check("exec rejects a short payload", t == c.ERROR, (t, b))

    t0 = time.time()
    t, b = run_elf(MAGIC + b"sleep:5;", 700)
    f, code, out = parse(b)
    dt = time.time() - t0
    check("exec times out; a job with no process to stop is reported as still running",
          f == c.RES_TIMED_OUT | c.RES_STILL_RUNNING and out == b"before sleep\n" and 0.6 < dt < 1.5, (f, out, dt))

    t, b = run_elf(MAGIC + b"sleep:1;", 5000)
    f, code, out = parse(b)
    check("exec finishes within its timeout", f == 0 and out == b"before sleep\nafter sleep\n", (f, out))

    t, b = run_elf(MAGIC + b"big:9000000;")
    f, code, out = parse(b)
    check("exec output is cut at 8 MiB", f == c.RES_TRUNCATED and len(out) == 8 << 20, (f, len(out)))
    t, b = run_elf(MAGIC + b"big:3000000;")
    f, code, out = parse(b)
    check("exec large output arrives intact", f == 0 and out == b"x" * 3000000, (f, len(out)))

    conn = Conn()
    conn.send(c.EXEC, struct.pack(">I", 0) + MAGIC + b"sleep:30;")
    time.sleep(0.5)
    before = status()
    conn.close()
    time.sleep(1.5)
    after = status()
    check("exec stops waiting when the client leaves",
          before["jobs_active"] == 1 and after["jobs_active"] == 0 and after["conns_active"] == 1, (before, after))

    results = [None] * 8

    def job(i):
        results[i] = run_elf(MAGIC + b"sleep:1;" + bytes([i]) * 1000)

    t0 = time.time()
    threads = [threading.Thread(target=job, args=(i,)) for i in range(8)]
    [th.start() for th in threads]
    [th.join() for th in threads]
    dt = time.time() - t0
    ok = all(r[0] == c.RESULT and parse(r[1])[2] == b"before sleep\nafter sleep\n" for r in results)
    check("8 ELF jobs run concurrently", ok and dt < 2.5, dt)


def run_file(path, timeout_ms=10000, block=b""):
    return req(c.EXEC_FILE, c.exec_file_payload(path, timeout_ms, block))


def test_exec_file():
    known = c.RES_EXIT_KNOWN
    jobs_dir = ROOT + "ps5-worker/jobs"

    elf = MAGIC + os.urandom(200000)
    upload(ROOT + "stored/plain.elf", elf)
    t, b = run_file(ROOT + "stored/plain.elf")
    want = b"got %d bytes sha=%s\n" % (len(elf), hashlib.sha256(elf).hexdigest().encode())
    check("exec_file sends the stored ELF to the loader whole",
          t == c.RESULT and parse(b)[0] == 0 and parse(b)[2] == want, (t, b[:80]))

    # A job that does what a console job does: asks for the port at the
    # other end of its standard output and prints the file of that name.
    show = ("import os, socket\n"
            "s = socket.socket(fileno=1)\n"
            "port = s.getpeername()[1]\n"
            "s.detach()\n"
            "try:\n"
            "    data = open('%s/%%d.args' %% port, 'rb').read()\n"
            "except FileNotFoundError:\n"
            "    data = b'no file\\n'\n"
            "os.write(1, data)\n") % jobs_dir
    aux = tempfile.mkdtemp(prefix="ps5d-test-job-")
    with open(aux + "/show_args.py", "w") as f:
        f.write(show)
    shell = f"python3 {aux}/show_args.py; exit 3"
    upload(ROOT + "stored/show.elf", MAGIC + b"proc:" + shell.encode() + b"\0")

    block = "--flag\n/data/x y.js\nação\n".encode()
    t, b = run_file(ROOT + "stored/show.elf", block=block)
    check("a job finds its argument block by the port of its standard output",
          t == c.RESULT and parse(b) == (known, 3, block), (t, b[:120]))
    check("the argument file is removed when the job is over",
          os.path.isdir(jobs_dir) and os.listdir(jobs_dir) == [], os.path.isdir(jobs_dir) and os.listdir(jobs_dir))

    t, b = run_file(ROOT + "stored/show.elf")
    check("a job without arguments has no file", t == c.RESULT and parse(b) == (known, 3, b"no file\n"), (t, b[:120]))

    # A file left by an earlier job (a daemon that was killed, say) must not
    # reach a later job without arguments. Ports cannot be chosen from
    # here, so leave a stale file on every port the next job could get.
    probe = socket.create_connection((HOST, LPORT))
    near = probe.getsockname()[1]
    probe.close()
    stale = [f"{jobs_dir}/{port}.args" for port in range(max(1024, near - 300), min(65536, near + 300))]
    for name in stale:
        with open(name, "wb") as f:
            f.write(b"stale\n")
    t, b = run_proc(f"python3 {aux}/show_args.py"), None
    check("a job sent as bytes gets no argument file either, not even a stale one",
          t == (known, 0, b"no file\n"), t)
    for name in stale:
        if os.path.exists(name):
            os.unlink(name)

    big = os.urandom(1 << 20)
    upload(ROOT + "stored/len.elf", MAGIC + b"proc:" + (
        f"python3 -c \"import os,socket; s=socket.socket(fileno=1); p=s.getpeername()[1]; s.detach(); "
        f"os.write(1, str(os.path.getsize('{jobs_dir}/%d.args' % p)).encode())\"").encode() + b"\0")
    t, b = run_file(ROOT + "stored/len.elf", block=big)
    check("an argument block of 1 MiB arrives whole", t == c.RESULT and parse(b)[2] == b"1048576", (t, b[:80]))
    t, b = run_file(ROOT + "stored/len.elf", block=big + b"x")
    check("a larger argument block is refused", t == c.ERROR and b"argument block" in b, (t, b))

    frames = stream(c.EXEC_FILE_STREAM, c.exec_file_payload(ROOT + "stored/show.elf", 10000, b"one\ntwo\n"))
    out, flags, code = joined(frames)
    check("a streaming exec_file gives the same job", (out, flags, code) == (b"one\ntwo\n", known, 3), frames)

    upload(ROOT + "stored/slow.elf", MAGIC + b"proc:echo started; exec sleep 30\0")
    t0 = time.time()
    frames = stream(c.EXEC_FILE_STREAM, c.exec_file_payload(ROOT + "stored/slow.elf", 800, b"a\n"))
    out, flags, code = joined(frames)
    dt = time.time() - t0
    check("an exec_file job that times out is stopped, and its output came while it ran",
          out == b"started\n" and flags == c.RES_TIMED_OUT | known and code == 124 and frames[0][1] == c.OUTPUT
          and frames[0][0] < 0.7 and dt < 4, (frames, dt))
    check("its argument file is removed too", os.listdir(jobs_dir) == [], os.listdir(jobs_dir))

    upload(ROOT + "stored/not-elf", b"MZ" + b"\0" * 1000)
    upload(ROOT + "stored/tiny", b"\x7fE")
    os.mkdir(ROOT + "stored/dir")
    cases = [
        ("a file that is not an ELF", ROOT + "stored/not-elf", b"not an ELF"),
        ("a file shorter than the ELF magic", ROOT + "stored/tiny", b"not an ELF"),
        ("a missing file", ROOT + "stored/none.elf", b"cannot open"),
        ("a directory", ROOT + "stored/dir", b"not a regular file"),
        ("a path outside the root", "/etc/hostname", b"inside"),
        ("a path with ..", ROOT + "stored/../stored/plain.elf", b"inside"),
    ]
    conn = Conn()
    for name, path, want in cases:
        t, b = conn.rr(c.EXEC_FILE, c.exec_file_payload(path, 1000, b"x\n"))
        check("exec_file refuses " + name, t == c.ERROR and want in b, (t, b))
    t, b = conn.rr(c.EXEC_FILE, struct.pack(">I", 0) + b"\0")
    check("exec_file refuses a short payload", t == c.ERROR and b"too short" in b, (t, b))
    t, b = conn.rr(c.EXEC_FILE, struct.pack(">IH", 0, 50) + b"/short")
    check("exec_file refuses a path length beyond the payload", t == c.ERROR and b"path length" in b, (t, b))
    t, b = conn.rr(c.EXEC_FILE, struct.pack(">IH", 0, 0))
    check("exec_file refuses an empty path", t == c.ERROR and b"path length" in b, (t, b))
    t, b = conn.rr(c.STATUS)
    check("the connection is still usable after refused exec_file requests", t == c.STATUS_RESP, (t, b[:60]))
    conn.close()
    check("no argument file is left after the refused requests", os.listdir(jobs_dir) == [], os.listdir(jobs_dir))

    results = [None] * 6

    def job(i):
        results[i] = run_file(ROOT + "stored/show.elf", block=b"job %d\n" % i)

    threads = [threading.Thread(target=job, args=(i,)) for i in range(6)]
    [th.start() for th in threads]
    [th.join() for th in threads]
    ok = all(r[0] == c.RESULT and parse(r[1]) == (known, 3, b"job %d\n" % i) for i, r in enumerate(results))
    check("6 jobs at once each get their own arguments", ok, [r[1][:40] for r in results])
    shutil.rmtree(aux)


def run_proc(shell, timeout_ms=10000):
    """Run a shell command as an ELF job's process; returns (flags, exit_code, output)."""
    t, b = run_elf(MAGIC + b"proc:" + shell.encode() + b"\0", timeout_ms)
    assert t == c.RESULT, (t, b)
    return parse(b)


def test_exec_job_control():
    known = c.RES_EXIT_KNOWN

    r = run_proc("echo hello; exit 0")
    check("exec reports exit code 0", r == (known, 0, b"hello\n"), r)
    r = run_proc("echo oops >&2; exit 7")
    check("exec reports a non-zero exit code, and stderr", r == (known, 7, b"oops\n"), r)
    r = run_proc("kill -TERM $$")
    check("exec reports a job ended by a signal as 128 + signal", r == (known, 143, b""), r)

    t0 = time.time()
    r = run_proc("echo started; exec sleep 30", 700)
    dt = time.time() - t0
    proc = jobs_started[-1]
    time.sleep(0.3)
    check("exec kills a job that times out",
          r == (known | c.RES_TIMED_OUT, 124, b"started\n") and dt < 2.5 and proc.poll() == -signal.SIGKILL,
          (r, dt, proc.poll()))

    t0 = time.time()
    r = run_proc("echo early; exec >&- 2>&-; sleep 1; exit 5")
    dt = time.time() - t0
    check("exec waits for the process to exit, not for its output to end",
          r == (known, 5, b"early\n") and 0.9 < dt < 3.5, (r, dt))

    count = len(jobs_started)
    conn = Conn()
    conn.send(c.EXEC, struct.pack(">I", 0) + MAGIC + b"proc:exec sleep 30\0")
    deadline = time.time() + 5
    while (len(jobs_started) == count or status()["jobs_active"] != 1) and time.time() < deadline:
        time.sleep(0.05)
    time.sleep(0.3)
    proc = jobs_started[-1]
    alive = proc.poll() is None
    conn.close()
    deadline = time.time() + 5
    while proc.poll() is None and time.time() < deadline:
        time.sleep(0.05)
    time.sleep(0.3)
    st = status()
    check("exec kills the job when the client leaves",
          alive and proc.poll() == -signal.SIGKILL and st["jobs_active"] == 0, (alive, proc.poll(), st))

    results = [None] * 4

    def job(i):
        results[i] = run_proc(f"sleep 0.3; echo job {i}; exit {i + 10}")

    threads = [threading.Thread(target=job, args=(i,)) for i in range(4)]
    [th.start() for th in threads]
    [th.join() for th in threads]
    ok = all(r == (known, i + 10, b"job %d\n" % i) for i, r in enumerate(results))
    check("4 ELF jobs at once each get their own exit code", ok, results)

    # A job process is moved to a lower priority once, half a second after
    # it starts (on the PC: its nice value goes to 10).
    nice = "cut -d' ' -f19 /proc/$$/stat"
    r = run_proc(nice)
    check("a job process starts at the usual priority", r == (known, 0, b"0\n"), r)
    r = run_proc(f"sleep 0.25; {nice}")
    check("a job process still has it after a quarter second", r == (known, 0, b"0\n"), r)
    r = run_proc(f"sleep 0.9; {nice}; sleep 1; {nice}")
    check("a job process is lowered after half a second and stays so", r == (known, 0, b"10\n10\n"), r)
    with open(os.path.join(TMP, "daemon.log"), errors="replace") as f:
        log = f.read()
    check("the priority change is made and logged once per job that lasts",
          log.count("priority lowered") == 1 and "lowering its priority failed" not in log
          and "gone back" not in log, [line for line in log.splitlines() if "priority" in line])

    with open(os.path.join(TMP, "daemon.log"), errors="replace") as f:
        log = f.read()
    check("the log says which jobs had a process and which had not",
          "process not identified" in log and "timed out, job stopped" in log
          and "client left, job stopped" in log and "timed out, job not stopped" in log, log[-600:])


def test_framing():
    conn = Conn()
    a = conn.rr(c.STATUS)[0]
    b = conn.rr(c.EXEC, struct.pack(">I", 0) + b"JUNK" * 50000)[0]
    d = conn.rr(0x42, b"zzz")[0]
    e = conn.rr(c.SCRIPT, b"abc")[0]
    g = conn.rr(c.EXEC, struct.pack(">I", 0) + MAGIC + b"hi")
    h = conn.rr(c.SCRIPT, struct.pack(">II", 0, 0) + b"print('same connection')")
    conn.close()
    check("a connection stays usable after rejected requests",
          (a, b, d, e, g[0]) == (c.STATUS_RESP, c.ERROR, c.ERROR, c.ERROR, c.RESULT)
          and b"got 6 bytes" in g[1] and h[1].endswith(b"same connection\n"), (a, b, d, e, g, h))

    conn = Conn()
    conn.send(c.STATUS)
    conn.send(c.SCRIPT, struct.pack(">II", 0, 0) + b"print(1)")
    conn.send(c.STATUS)
    kinds = [conn.recv()[0] for _ in range(3)]
    conn.close()
    check("pipelined requests are answered in order", kinds == [c.STATUS_RESP, c.RESULT, c.STATUS_RESP], kinds)

    conn = Conn()
    conn.sock.sendall(struct.pack(">IB", 0, c.STATUS))
    check("zero length is rejected", conn.recv()[0] == c.ERROR)
    conn.close()

    socks = [socket.create_connection((HOST, DPORT)) for _ in range(16)]
    # The daemon accepts them one by one; ask until all 16 are counted
    # (the status call itself is the 17th).
    deadline = time.time() + 10
    while True:
        t, b = req(c.STATUS)
        if (t == c.STATUS_RESP and json.loads(b)["conns_active"] == 17) or time.time() > deadline:
            break
        time.sleep(0.1)
    check("status is answered with all 16 connections taken",
          t == c.STATUS_RESP and json.loads(b)["conns_active"] == 17, (t, b))
    t, b = req(c.SCRIPT, struct.pack(">II", 0, 0) + b"print(1)")
    check("a job on a 17th connection is refused as busy", t == c.ERROR and b"busy" in b and b"only status" in b, (t, b))
    conn = Conn()
    first = conn.rr(c.STATUS)[0]
    second = conn.rr(c.STATUS)[0]
    conn.send(c.UPLOAD, struct.pack(">H", 5) + b"/tmp/" + b"x" * 100000)
    third = conn.recv()
    try:
        conn.send(c.STATUS)
        closed = conn.sock.recv(1) == b""
    except OSError:
        closed = True
    conn.close()
    check("a status-only connection answers status repeatedly, refuses the rest and closes",
          (first, second, third[0]) == (c.STATUS_RESP, c.STATUS_RESP, c.ERROR) and b"busy" in third[1] and closed,
          (first, second, third, closed))
    extra = [socket.create_connection((HOST, DPORT)) for _ in range(4)]
    deadline = time.time() + 10
    while True:
        try:
            t, b = req(c.STATUS)
        except (ConnectionError, OSError) as e:
            t, b = None, repr(e).encode()
        if t == c.ERROR or time.time() > deadline:
            break
        time.sleep(0.1)
    check("with the 4 status connections taken too, the next one is refused", t == c.ERROR and b"busy: 20" in b, (t, b))
    t0 = time.time()
    while time.time() - t0 < 8:
        try:
            t, b = req(c.STATUS)
        except (ConnectionError, OSError) as e:
            t, b = None, repr(e).encode()
        if t == c.STATUS_RESP:
            break
        time.sleep(0.2)
    check("idle status-only connections are dropped after a few seconds",
          t == c.STATUS_RESP and 3 < time.time() - t0 < 8, (t, b, time.time() - t0))
    [s.close() for s in extra]
    [s.close() for s in socks]
    time.sleep(0.5)
    check("connections are released", status()["conns_active"] == 1)


def test_upload():
    data = os.urandom(1234567)
    target = ROOT + "a/b/c/file.bin"
    t, b = upload(target, data)
    f, code, out = parse(b)
    check("upload creates parent directories",
          t == c.RESULT and f == c.RES_EXIT_KNOWN and code == 0 and open(target, "rb").read() == data, (t, b[:100]))
    t, b = upload(target, b"short")
    check("upload overwrites and leaves no temp file",
          open(target, "rb").read() == b"short" and os.listdir(ROOT + "a/b/c") == ["file.bin"], os.listdir(ROOT + "a/b/c"))
    t, b = upload(ROOT + "empty", b"")
    check("upload of an empty file", t == c.RESULT and os.path.getsize(ROOT + "empty") == 0, (t, b))

    bad = [ROOT + "../evil", ROOT + "a/../../evil", "/etc/evil", "relative", ROOT, ROOT + "dir/",
           ROOT + "a//b", ROOT + "./x", TMP + "/rootevil", ROOT + "x\0y"]
    rejected = [upload(p, b"data")[0] == c.ERROR for p in bad]
    check("upload rejects paths outside the root", all(rejected), list(zip(bad, rejected)))
    check("nothing was written outside the root", sorted(os.listdir(TMP)) == ["daemon.log", "root"], os.listdir(TMP))

    t, b = upload(target + "/x", b"data")
    check("upload below a regular file fails cleanly", t == c.ERROR, (t, b))
    t, b = req(c.UPLOAD, struct.pack(">H", 5000) + b"x" * 100)
    check("upload rejects a bad path length", t == c.ERROR, (t, b))


def test_download():
    data = os.urandom(2345678)
    target = ROOT + "dl/file.bin"
    upload(target, data)
    t, b = download(target)
    check("download returns an uploaded file byte for byte", t == c.FILE and b == data, (t, len(b), b[:100]))
    upload(ROOT + "dl/empty", b"")
    t, b = download(ROOT + "dl/empty")
    check("download of an empty file", (t, b) == (c.FILE, b""), (t, b))
    js(f"ps5.writeFile('{ROOT}dl/from-script.txt', 'résultat: ' + 6 * 7)")
    t, b = download(ROOT + "dl/from-script.txt")
    check("download returns a file that a script wrote", (t, b) == (c.FILE, "résultat: 42".encode()), (t, b))

    t, b = download(ROOT + "dl/missing")
    check("download of a missing file is an error", t == c.ERROR and b"cannot open" in b, (t, b))
    t, b = download(ROOT + "dl")
    check("download of a directory is an error", t == c.ERROR and b"not a regular file" in b, (t, b))
    os.mkfifo(ROOT + "dl/fifo")
    done = []
    th = threading.Thread(target=lambda: done.append(download(ROOT + "dl/fifo")), daemon=True)
    th.start()
    th.join(5)
    check("download of a FIFO is an error and does not hang",
          bool(done) and done[0][0] == c.ERROR and b"not a regular file" in done[0][1], done)
    if not done:
        # Unblock the daemon thread that is stuck opening the FIFO.
        os.close(os.open(ROOT + "dl/fifo", os.O_WRONLY))
    os.remove(ROOT + "dl/fifo")

    secret = TMP + "/secret"
    with open(secret, "w") as f:
        f.write("not for download")
    bad = [ROOT + "../secret", ROOT + "dl/../../secret", secret, "/etc/hostname", "relative", ROOT,
           ROOT + "dl/", ROOT + "dl//file.bin", ROOT + "./dl/file.bin", ROOT + "dl/file.bin\0x"]
    replies = [download(p) for p in bad]
    check("download rejects paths outside the root",
          all(t == c.ERROR and b"inside" in b for t, b in replies), list(zip(bad, replies)))
    os.remove(secret)

    p = target.encode()
    t, b = req(c.DOWNLOAD, struct.pack(">H", 5000) + b"x" * 100)
    t2, b2 = req(c.DOWNLOAD, struct.pack(">H", len(p)) + p + b"extra")
    t3, b3 = req(c.DOWNLOAD, b"\0")
    check("download rejects a bad path length", (t, t2, t3) == (c.ERROR,) * 3, (b, b2, b3))

    big = ROOT + "dl/big"
    with open(big, "wb") as f:
        f.truncate((512 << 20) + 1)  # sparse: takes no disk space
    t, b = download(big)
    check("download refuses a file over the limit", t == c.ERROR and b"more than the 512 MiB" in b, (t, b[:200]))
    os.remove(big)

    conn = Conn()
    kinds = [conn.rr(c.DOWNLOAD, struct.pack(">H", len(p)) + p), conn.rr(c.DOWNLOAD, b"\0\1x"),
             conn.rr(c.DOWNLOAD, struct.pack(">H", len(p)) + p), conn.rr(c.STATUS)]
    conn.close()
    check("a connection stays usable across downloads",
          [k[0] for k in kinds] == [c.FILE, c.ERROR, c.FILE, c.STATUS_RESP] and kinds[2][1] == data,
          [(k[0], len(k[1])) for k in kinds])

    with open(TMP + "/daemon.log") as f:
        log = f.read()
    check("downloads are logged", f"download: {target}, {len(data)} bytes" in log, log[-400:])


def test_script():
    f, code, out = js("print('hello', 1 + 1); console.log({a: [1, 2], b: 'x'}); console.error('err')")
    check("script prints", (f, code, out) == (c.RES_EXIT_KNOWN, 0, 'hello 2\n{"a":[1,2],"b":"x"}\nerr\n'), (f, code, out))

    f, code, out = js("")
    check("empty script", (code, out) == (0, ""), (code, out))

    f, code, out = js("print('ação ✓ 日本')")
    check("script handles UTF-8", out == "ação ✓ 日本\n", out)

    f, code, out = js("let s = 0; for (let i = 0; i < 1e6; i++) s += i; print(s); print(typeof performance.now(), new Date().getFullYear() > 2000)")
    check("script computes", out == "499999500000\nnumber true\n", out)

    f, code, out = js("print('before');\nfunction boom() { throw new TypeError('bad thing'); }\nboom();\nprint('after')")
    check("uncaught error is reported with its stack",
          code == 1 and out.startswith("before\nUncaught: TypeError: bad thing\n") and "boom" in out and "after" not in out, (code, out))

    f, code, out = js("throw 42")
    check("uncaught non-error value", (code, out) == (1, "Uncaught: 42\n"), (code, out))

    f, code, out = js("print('x'); let = ;")
    check("syntax error", code == 1 and out.startswith("Uncaught: SyntaxError") and "x\n" not in out, (code, out))

    f, code, out = js("const v = await Promise.resolve(41); print(v + 1); const r = await (async () => 'async ok')(); print(r)")
    check("top-level await", (code, out) == (0, "42\nasync ok\n"), (code, out))

    f, code, out = js("Promise.resolve().then(() => print('then ran')); print('first')")
    check("pending promise reactions run", (code, out) == (0, "first\nthen ran\n"), (code, out))

    f, code, out = js("await Promise.reject(new Error('rejected'))")
    check("rejected top-level await", code == 1 and out.startswith("Uncaught: Error: rejected"), (code, out))

    f, code, out = js("(async () => { throw new Error('lost') })(); print('continues')")
    check("unhandled rejection is reported",
          code == 1 and out.startswith("continues\nUnhandled promise rejection: Error: lost"), (code, out))

    f, code, out = js("const p = Promise.reject(new Error('late')); await null; p.catch(e => print('caught', e.message))")
    check("rejection handled later is not an error", (code, out) == (0, "caught late\n"), (code, out))

    f, code, out = js("print('waiting'); await new Promise(() => {})")
    check("await that can never settle is reported", code == 1 and out.startswith("waiting\nerror: the script is still waiting"), (code, out))

    t0 = time.time()
    f, code, out = js("print('spin'); for (;;) {}", timeout_ms=500)
    dt = time.time() - t0
    check("script timeout stops a busy loop",
          f == c.RES_EXIT_KNOWN | c.RES_TIMED_OUT and code == 124 and out == "spin\n" and 0.4 < dt < 1.5, (f, code, out, dt))

    f, code, out = js("try { for (;;) {} } catch (e) { print('caught') } finally { print('finally') }; print('after')", timeout_ms=300)
    check("timeout cannot be caught by the script", code == 124 and "caught" not in out and "after" not in out, (code, out))

    f, code, out = js("await null; for (;;) {}", timeout_ms=300)
    check("timeout inside async code", code == 124 and f & c.RES_TIMED_OUT, (f, code, out))

    f, code, out = js("Promise.resolve().then(() => { for (;;) {} })", timeout_ms=300)
    check("timeout inside a promise reaction", code == 124, (code, out))

    f, code, out = js("/(a+)+$/.test('a'.repeat(40) + 'b'); print('done')", timeout_ms=500)
    check("timeout inside a runaway regex", code == 124, (code, out))

    f, code, out = js("const a = []; for (;;) a.push(new Array(100000).fill(1))", mem_mb=64)
    check("memory limit", code == 1 and "out of memory" in out, (code, out[:200]))

    f, code, out = js("function f() { return f() + 1 } try { f() } catch (e) { print(e.constructor.name) }")
    check("stack overflow is a catchable error", (code, out) == (0, "RangeError\n"), (code, out))

    f, code, out = js("function f() { return f() + 1 } f()")
    check("uncaught stack overflow", code == 1 and "RangeError" in out, (code, out[:200]))

    f, code, out = js("for (let i = 0; i < 300000; i++) print('line ' + 'x'.repeat(40))")
    check("script output is cut at 8 MiB", f == c.RES_EXIT_KNOWN | c.RES_TRUNCATED and len(out) == 8 << 20, (f, len(out)))

    f, code, out = js(f"""
        const p = ps5.dataDir + 'js/out/text.txt';
        ps5.writeFile(p, 'olá\\n');
        print(JSON.stringify(ps5.readFile(p)));
        const bytes = new Uint8Array([0, 1, 2, 255]);
        ps5.writeFile(ps5.dataDir + 'js/bytes.bin', bytes);
        ps5.writeFile(ps5.dataDir + 'js/slice.bin', new Uint16Array([1, 2, 3, 4]).subarray(1, 3));
        ps5.writeFile(ps5.dataDir + 'js/buf.bin', bytes.buffer);
        const back = ps5.readFileBytes(ps5.dataDir + 'js/bytes.bin');
        print(back instanceof Uint8Array, Array.from(back).join(','));
        print(ps5.dataDir === {json.dumps(ROOT)});
    """)
    files_ok = (open(ROOT + "js/out/text.txt", "rb").read() == "olá\n".encode()
                and open(ROOT + "js/bytes.bin", "rb").read() == bytes([0, 1, 2, 255])
                and open(ROOT + "js/slice.bin", "rb").read() == struct.pack("<HH", 2, 3)
                and open(ROOT + "js/buf.bin", "rb").read() == bytes([0, 1, 2, 255]))
    check("script file access", code == 0 and out == '"olá\\n"\ntrue 0,1,2,255\ntrue\n' and files_ok, (code, out))

    blob = os.urandom(200000)
    upload(ROOT + "in/blob.bin", blob)
    f, code, out = js("const b = ps5.readFileBytes(ps5.dataDir + 'in/blob.bin'); let s = 0; for (const x of b) s += x; print(b.length, s)")
    check("script reads an uploaded file", out == f"{len(blob)} {sum(blob)}\n", out)

    f, code, out = js("""
        for (const p of ['/etc/passwd', ps5.dataDir + '../x', 'rel', ps5.dataDir]) {
            try { ps5.readFile(p); print('read', p) } catch (e) { print(e.constructor.name) }
            try { ps5.writeFile(p, 'x'); print('wrote', p) } catch (e) { print(e.constructor.name) }
        }
        try { ps5.readFile(ps5.dataDir + 'missing') } catch (e) { print(e.message.includes('cannot read')) }
    """)
    check("script file access is confined to the root", (code, out) == (0, "RangeError\n" * 8 + "true\n"), (code, out))

    conn = Conn()
    conn.send(c.SCRIPT, struct.pack(">II", 0, 0) + b"for (;;) {}")
    time.sleep(0.5)
    before = status()
    conn.close()
    time.sleep(1.0)
    after = status()
    check("closing the connection stops the script",
          before["jobs_active"] == 1 and after["jobs_active"] == 0, (before, after))

    results = [None] * 8

    def job(i):
        results[i] = js(f"let s = 0; for (let i = 0; i < 3e6; i++) s += i % {i + 2}; print({i}, s)")

    threads = [threading.Thread(target=job, args=(i,)) for i in range(8)]
    [th.start() for th in threads]
    [th.join() for th in threads]
    ok = all(r[1] == 0 and r[2].startswith(f"{i} ") for i, r in enumerate(results))
    check("8 scripts run concurrently and stay isolated", ok, results)

    f, code, out = js("globalThis.leak = 1; print(typeof leak)")
    f2, code2, out2 = js("print(typeof leak)")
    check("each script gets a fresh runtime", out == "number\n" and out2 == "undefined\n", (out, out2))

    f, code, out = js("try { ps5.writeFile(ps5.dataDir + 'nodata') } catch (e) { print(e.constructor.name) }")
    check("writeFile without data is a TypeError", out == "TypeError\n" and not os.path.exists(ROOT + "nodata"), out)

    t, b = req(c.SCRIPT, b"\0\0")
    check("script rejects a short payload", t == c.ERROR, (t, b))


def test_fast_slots():
    # The PC has no slow CPUs; PS5D_FAST_SLOTS makes the daemon keep the books anyway.
    spin = struct.pack(">II", 60000, 0) + b"for (;;) {}"

    def wait_for(pred, seconds=8):
        deadline = time.time() + seconds
        while True:
            st = status()
            if pred(st) or time.time() > deadline:
                return st
            time.sleep(0.05)

    def start(conn, jobs):
        conn.send(c.SCRIPT, spin)
        return wait_for(lambda s: s["jobs_active"] == jobs)

    st = status()
    check("status reports the fast slots", st["fast_slots"] == 2 and st["fast_slots_busy"] == 0, st)

    a, b, x = Conn(), Conn(), Conn()
    start(a, 1)
    st = start(b, 2)
    check("the first jobs take the fast slots", st["fast_slots_busy"] == 2, st)
    start(x, 3)
    time.sleep(0.7)  # longer than the interval at which a job asks for a slot
    st = status()
    check("a third job runs without one", st["jobs_active"] == 3 and st["fast_slots_busy"] == 2, st)
    a.close()
    st = wait_for(lambda s: s["jobs_active"] == 2 and s["fast_slots_busy"] == 2)
    check("it takes the slot that a finished job frees", st["jobs_active"] == 2 and st["fast_slots_busy"] == 2, st)
    b.close()
    x.close()
    st = wait_for(lambda s: s["jobs_active"] == 0)
    check("the slots are free once the jobs end", st["fast_slots_busy"] == 0, st)

    # A thread that moved to the fast CPUs cannot move back, so its
    # connection counts as fast for every later job, slot or no slot.
    keep = Conn()
    t, body = keep.rr(c.SCRIPT, struct.pack(">II", 5000, 0) + b"print(1)")
    a, b = Conn(), Conn()
    start(a, 1)
    start(b, 2)
    st = start(keep, 3)
    check("a connection already on the fast CPUs stays counted there",
          t == c.RESULT and st["jobs_active"] == 3 and st["fast_slots_busy"] == 3, st)
    for conn in (a, b, keep):
        conn.close()
    st = wait_for(lambda s: s["jobs_active"] == 0)
    check("and the count returns to zero", st["fast_slots_busy"] == 0, st)


def cpu_seconds(pid):
    with open(f"/proc/{pid}/stat") as f:
        fields = f.read().rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")


def test_listener_recovery(daemon):
    # SIGUSR1 breaks the listening socket in the PC build (see main.c).
    for attempt in (1, 2):
        os.kill(daemon.pid, signal.SIGUSR1)
        deadline = time.time() + 10
        st = None
        while time.time() < deadline and st is None:
            try:
                st = status()
            except (OSError, ConnectionError):
                time.sleep(0.2)
        check(f"daemon reopens a dead listening socket (round {attempt})",
              st is not None and st["pid"] == daemon.pid, st)
    with open(os.path.join(TMP, "daemon.log"), errors="replace") as f:
        log = f.read()
    check("the recovery is logged", log.count("reopening it") == 2 and log.count("listening again") == 2, log[-400:])

    before = cpu_seconds(daemon.pid)
    time.sleep(2)
    used = cpu_seconds(daemon.pid) - before
    check("an idle daemon does not spin", used < 0.2, used)


def test_lifecycle(first):
    second = start_daemon()
    check("a new daemon replaces the running one", first.wait(timeout=10) == 0 and second.poll() is None)
    check("the new daemon starts clean", status()["jobs_total"] == 0)

    t, b = req(c.SHUTDOWN)
    check("shutdown", t == c.RESULT and parse(b)[1] == 0 and second.wait(timeout=10) == 0, (t, b))

    third = start_daemon(loader_port=19999)
    t, b = run_elf(MAGIC + b"x" * 200000)
    check("unreachable loader is reported", t == c.ERROR and b"loader" in b, (t, b))
    req(c.SHUTDOWN)
    third.wait(timeout=10)


def main():
    if not os.path.exists(BIN):
        raise SystemExit("ps5d-host not found: run `make host` first")
    fake_loader()
    first = start_daemon()
    try:
        test_status()
        test_exec()
        test_exec_job_control()
        test_exec_file()
        test_framing()
        test_upload()
        test_download()
        test_script()
        test_stream()
        test_fast_slots()
        test_listener_recovery(first)
        check("the daemon survived every test", first.poll() is None)
        test_lifecycle(first)
    finally:
        for proc in daemons:
            if proc.poll() is None:
                proc.kill()
    if failures:
        print(f"\n{failures} failure(s); daemon log kept at {TMP}/daemon.log")
        return 1
    shutil.rmtree(TMP)
    print("\nall passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
