#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
"""Tests against the daemon running on the real console.

    make deploy && ./test_console.py        (or: make console-test)

The daemon must already be deployed. Everything the tests write goes under
/data/ps5-worker/test/. Tests that are most likely to upset the daemon run
last, so the earlier results are kept if it goes down.
"""

import argparse
import hashlib
import json
import os
import socket
import struct
import sys
import threading
import time

import ps5ctl as c

HERE = os.path.dirname(os.path.abspath(__file__))
PROBES = os.path.join(HERE, "..", "probes")
TEST_DIR = "/data/ps5-worker/test/"
EXPECTED_VERSION = "0.8.0"

HOST = None
PORT = None
failures = 0


def req(msg_type, payload=b""):
    return c.request(HOST, PORT, msg_type, payload)


def status():
    t, b = req(c.STATUS)
    assert t == c.STATUS_RESP, (t, b)
    return json.loads(b)


def parse(body):
    return body[0], struct.unpack(">i", body[1:5])[0], body[5:]


def js(source, timeout_ms=30000, mem_mb=0):
    t, b = req(c.SCRIPT, struct.pack(">II", timeout_ms, mem_mb) + source.encode())
    if t != c.RESULT:
        raise RuntimeError("daemon error: " + b.decode(errors="replace"))
    flags, code, out = parse(b)
    return flags, code, out.decode(errors="replace")


def run_elf(name, timeout_ms=30000):
    with open(os.path.join(PROBES, name), "rb") as f:
        elf = f.read()
    t, b = req(c.EXEC, struct.pack(">I", timeout_ms) + elf)
    if t != c.RESULT:
        raise RuntimeError("daemon error: " + b.decode(errors="replace"))
    flags, code, out = parse(b)
    return flags, code, out.decode(errors="replace")


def upload(path, data):
    p = path.encode()
    return req(c.UPLOAD, struct.pack(">H", len(p)) + p + data)


def download(path):
    p = path.encode()
    return req(c.DOWNLOAD, struct.pack(">H", len(p)) + p)


def stream(msg_type, payload):
    """Send a _STREAM request; returns [(seconds since sent, type, body), ...] up to the final reply."""
    frames = []
    t0 = time.time()
    t, b = c.request_stream(HOST, PORT, msg_type, payload,
                            lambda part: frames.append((time.time() - t0, c.OUTPUT, part)))
    frames.append((time.time() - t0, t, b))
    return frames


def info(text):
    for line in text.rstrip("\n").split("\n"):
        print("      " + line)


def case(name):
    """Decorator: run a test, report PASS/FAIL, survive a lost connection."""

    def wrap(fn):
        global failures
        try:
            problem = fn()
        except (OSError, ConnectionError) as e:
            problem = f"lost the daemon: {e} (did it crash? redeploy with `make deploy`)"
        except Exception as e:  # noqa: BLE001 - report anything else as a failure
            problem = f"{type(e).__name__}: {e}"
        print(("FAIL  " if problem else "PASS  ") + name + (f"\n      {problem}" if problem else ""))
        if problem:
            failures += 1
        return fn

    return wrap


def expect(cond, detail):
    return None if cond else repr(detail)


def main():
    global HOST, PORT
    c.load_local_env()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", default=os.environ.get("PS5_HOST"))
    ap.add_argument("--port", type=int, default=int(os.environ.get("PS5D_PORT", "9078")))
    args = ap.parse_args()
    if not args.host:
        ap.error(c.NO_HOST)
    HOST, PORT = args.host, args.port

    try:
        first = status()
    except (OSError, ConnectionError) as e:
        print(f"cannot reach the daemon at {HOST}:{PORT}: {e}\nIs the console on and the daemon deployed (make deploy)?")
        return 2
    print(f"daemon {first['version']} (QuickJS {first.get('quickjs')}), pid {first['pid']}, at {HOST}:{PORT}\n")

    @case("status reports version, CPU, temperature and memory")
    def _():
        st = status()
        info(json.dumps(st))
        return expect(st["version"] == EXPECTED_VERSION and st["ncpu"] == 16 and st["ncpu_usable"] == 16 and st["fast_slots"] == 4
                      and st["cpu_temp_c"] is not None and st["mem_free"] is not None and st["quickjs"], st)

    @case("script: prints text, JSON and UTF-8")
    def _():
        f, code, out = js("print('hello from the ps5', 1 + 1); console.log({a: [1, 2]}); print('ação ✓')")
        return expect((code, out) == (0, 'hello from the ps5 2\n{"a":[1,2]}\nação ✓\n'), (code, out))

    @case("script: clock and date")
    def _():
        f, code, out = js("const t = performance.now(); print(new Date().toISOString(), typeof t)")
        info(out)
        return expect(code == 0 and out.startswith("20") and out.rstrip().endswith("number"), (code, out))

    single_ms = [None]

    @case("script: CPU-bound loop")
    def _():
        t0 = time.time()
        f, code, out = js("let s = 0; for (let i = 0; i < 3e7; i++) s += Math.sqrt(i); print(Math.round(s))")
        single_ms[0] = (time.time() - t0) * 1000
        info(f"3e7 iterations in {single_ms[0]:.0f} ms")
        return expect((code, out) == (0, "109544508762\n"), (code, out))

    @case("script: uncaught error gives exit code 1 and a stack")
    def _():
        f, code, out = js("function boom() { throw new TypeError('bad') }\nboom()")
        return expect(code == 1 and out.startswith("Uncaught: TypeError: bad") and "boom" in out, (code, out))

    @case("script: top-level await")
    def _():
        f, code, out = js("print(await Promise.resolve(42))")
        return expect((code, out) == (0, "42\n"), (code, out))

    @case("script: timeout stops a busy loop")
    def _():
        t0 = time.time()
        f, code, out = js("print('spin'); for (;;) {}", timeout_ms=1000)
        dt = time.time() - t0
        return expect(f & c.RES_TIMED_OUT and code == 124 and out == "spin\n" and dt < 3, (f, code, out, dt))

    @case("script: memory limit")
    def _():
        f, code, out = js("const a = []; for (;;) a.push(new Array(100000).fill(1))", mem_mb=64)
        return expect(code == 1 and "out of memory" in out, (code, out[:200]))

    @case("script: 512 MiB allocation inside a 1 GiB limit")
    def _():
        f, code, out = js("const a = new Uint8Array(512 << 20); for (let i = 0; i < a.length; i += 4096) a[i] = 1; print(a.length)",
                          timeout_ms=60000, mem_mb=1024)
        return expect((code, out) == (0, f"{512 << 20}\n"), (code, out[:200]))

    @case("script: writes and reads files under /data/")
    def _():
        f, code, out = js(f"""
            const p = '{TEST_DIR}js/text.txt';
            ps5.writeFile(p, 'olá\\n'); print(JSON.stringify(ps5.readFile(p)));
            ps5.writeFile('{TEST_DIR}js/bytes.bin', new Uint8Array([0, 1, 255]));
            print(Array.from(ps5.readFileBytes('{TEST_DIR}js/bytes.bin')).join(','));
            try {{ ps5.readFile('/system/x') }} catch (e) {{ print(e.constructor.name) }}
        """)
        return expect((code, out) == (0, '"olá\\n"\n0,1,255\nRangeError\n'), (code, out))

    @case("upload: a 1 MiB file arrives intact")
    def _():
        blob = os.urandom(1 << 20)
        t, b = upload(TEST_DIR + "blob.bin", blob)
        if t != c.RESULT:
            return repr((t, b))
        f, code, out = js(f"const b = ps5.readFileBytes('{TEST_DIR}blob.bin'); let s = 0; for (const x of b) s += x; print(b.length, s)")
        return expect(out == f"{len(blob)} {sum(blob)}\n", out)

    @case("upload: a path outside /data/ is refused")
    def _():
        t, b = upload("/system/ps5-worker-test", b"x")
        return expect(t == c.ERROR and b"inside /data/" in b, (t, b))

    @case("exec: a job's threads are moved to the job priority after half a second")
    def _():
        upload(TEST_DIR + "spin.txt", b"2 2")
        flags, code, out = run_elf("job_spin.elf", 20000)
        prios = [line.split("priority ")[1].split(",")[0] for line in out.splitlines() if "priority" in line]
        info(f"priorities at the end: {', '.join(prios)}")
        return expect(code == 0 and prios == ["749"] * 3, (flags, code, out))

    @case("stream: a script's output arrives while it runs")
    def _():
        src = "print('first'); const t = Date.now(); while (Date.now() - t < 1500) {} print('second')"
        fr = stream(c.SCRIPT_STREAM, struct.pack(">II", 20000, 0) + src.encode())
        out = b"".join(b for _, k, b in fr[:-1]) + fr[-1][2][5:]
        info("parts: " + ", ".join(f"{t:.2f} s {len(b)} bytes" for t, k, b in fr))
        return expect(fr[0][1] == c.OUTPUT and fr[0][2] == b"first\n" and fr[0][0] < 1.0 and fr[-1][0] >= 1.4
                      and fr[-1][1] == c.RESULT and out == b"first\nsecond\n", fr)

    @case("stream: an ELF job's output arrives while it runs")
    def _():
        with open(os.path.join(PROBES, "job_ticks.elf"), "rb") as f:
            elf = f.read()
        fr = stream(c.EXEC_STREAM, struct.pack(">I", 20000) + elf)
        out = b"".join(b for _, k, b in fr[:-1]) + fr[-1][2][5:]
        flags, code = fr[-1][2][0], struct.unpack(">i", fr[-1][2][1:5])[0]
        info("parts: " + ", ".join(f"{t:.2f} s {len(b)} bytes" for t, k, b in fr))
        return expect(len(fr) >= 3 and fr[0][1] == c.OUTPUT and fr[0][2].startswith(b"tick 1\n") and fr[0][0] < 0.8
                      and fr[-1][0] >= 1.1 and out == b"tick 1\ntick 2\ntick 3\ntick 4\n"
                      and (flags, code) == (c.RES_EXIT_KNOWN, 5), fr)

    @case("status is answered while all 16 connections are taken")
    def _():
        socks = [socket.create_connection((HOST, PORT), timeout=10) for _ in range(16)]
        try:
            deadline = time.time() + 10
            while True:
                st = status()
                if st["conns_active"] == 17 or time.time() > deadline:
                    break
                time.sleep(0.1)
            t, b = req(c.SCRIPT, struct.pack(">II", 0, 0) + b"print(1)")
        finally:
            for s in socks:
                s.close()
        time.sleep(0.5)
        return expect(st["conns_active"] == 17 and t == c.ERROR and b"only status" in b, (st["conns_active"], t, b))

    @case("download: an 8 MiB file comes back intact")
    def _():
        blob = os.urandom(8 << 20)
        t0 = time.time()
        t, b = upload(TEST_DIR + "dl.bin", blob)
        t1 = time.time()
        if t != c.RESULT:
            return repr((t, b))
        t, b = download(TEST_DIR + "dl.bin")
        t2 = time.time()
        info(f"upload {8 / (t1 - t0):.0f} MiB/s, download {8 / (t2 - t1):.0f} MiB/s")
        return expect(t == c.FILE and b == blob, (t, len(b), b[:80]))

    @case("download: a binary file that a script wrote")
    def _():
        f, code, out = js(f"""
            const a = new Uint8Array(300000);
            for (let i = 0; i < a.length; i++) a[i] = (i * 7 + (i >> 8)) & 255;
            ps5.writeFile('{TEST_DIR}made.bin', a);
        """)
        t, b = download(TEST_DIR + "made.bin")
        want = bytes((i * 7 + (i >> 8)) & 255 for i in range(300000))
        return expect(code == 0 and t == c.FILE and b == want, (code, out, t, len(b)))

    @case("download: a missing file, a directory and a path outside /data/ are refused")
    def _():
        replies = [download(TEST_DIR + "no-such-file"), download(TEST_DIR.rstrip("/")),
                   download("/system/ps5-worker-test")]
        return expect([t for t, _ in replies] == [c.ERROR] * 3 and b"cannot open" in replies[0][1]
                      and b"not a regular file" in replies[1][1] and b"inside /data/" in replies[2][1], replies)

    # Each job counts how much work it gets done in a fixed time, so the
    # sum is a throughput and slow CPUs do not hide behind a finish time.
    WORK = ("const t0 = Date.now(); let n = 0, s = 0;"
            "while (Date.now() - t0 < 4000) { for (let i = 0; i < 20000; i++) s += Math.sqrt(i); n++; }"
            "print(n)")
    alone = [None]

    def throughput(n, with_status=True):
        """Run n timed jobs at once; returns each job's work, and a status taken mid-run."""
        results = [None] * n

        def job(i):
            try:
                results[i] = js(WORK, timeout_ms=60000)
            except (OSError, RuntimeError) as e:
                results[i] = (0, -1, str(e))

        threads = [threading.Thread(target=job, args=(i,)) for i in range(n)]
        [th.start() for th in threads]
        time.sleep(2)
        # A status call is a connection too, and 16 jobs leave none free.
        mid = status() if with_status else None
        [th.join() for th in threads]
        if not all(r and r[1] == 0 for r in results):
            return None, (mid, results)
        return sorted(int(r[2]) for r in results), mid

    def report(work):
        total = sum(work)
        info(f"{len(work)} jobs: {total / alone[0]:.1f}x the work of one job alone; "
             f"slowest job {work[0] / alone[0]:.2f}x, fastest {work[-1] / alone[0]:.2f}x")
        return total / alone[0], work[0] / alone[0]

    @case("script: a job alone gets a fast CPU")
    def _():
        work, mid = throughput(1)
        if not work:
            return expect(False, mid)
        alone[0] = work[0]
        info(f"one job alone: {work[0]} units in 4 s; 3e7 iterations took {single_ms[0]:.0f} ms")
        # On a slow CPU the 3e7 loop takes about 10 s, on a fast one about 3.3 s.
        return expect(mid["fast_slots_busy"] == 1 and single_ms[0] < 5500, (mid, single_ms[0]))

    @case("script: 4 jobs in parallel all get fast CPUs")
    def _():
        work, mid = throughput(4)
        if not work or not alone[0]:
            return expect(False, (work, mid))
        total, slowest = report(work)
        return expect(mid["fast_slots_busy"] == 4 and total > 2.2 and slowest > 0.45, (work, mid))

    @case("script: 8 jobs in parallel")
    def _():
        work, mid = throughput(8)
        if not work or not alone[0]:
            return expect(False, (work, mid))
        total, slowest = report(work)
        return expect(mid["jobs_active"] == 8 and mid["fast_slots_busy"] == 4 and total > 3.2, (work, mid))

    @case("script: 16 jobs in parallel use the slower CPUs too")
    def _():
        work, mid = throughput(16, with_status=False)
        if not work or not alone[0]:
            return expect(False, (work, mid))
        total, slowest = report(work)
        return expect(total > 5, work)

    @case("the daemon answers at once while jobs keep the fast CPUs busy")
    def _():
        # Before jobs ran at a lower priority, a status call could wait
        # here for seconds, in some rounds only. So: several rounds.
        worst = 0
        for jobs in (4, 8, 8):
            threads = [threading.Thread(target=js, args=(WORK,)) for _ in range(jobs)]
            t_start = time.time()
            [th.start() for th in threads]
            while time.time() - t_start < 3.5:
                t0 = time.time()
                status()
                worst = max(worst, time.time() - t0)
                time.sleep(0.05)
            [th.join() for th in threads]
        info(f"slowest status call: {worst * 1000:.0f} ms")
        # The stall this guards against lasted until the jobs ended (up to
        # 4 s); a hiccup of a few hundred ms now and then is not it.
        return expect(worst < 2.0, worst)

    @case("script: a job without a fast slot takes one when it is freed")
    def _():
        # Five jobs: four short ones take the slots, the long one starts on any CPU.
        short = WORK.replace("4000", "1500")
        threads = [threading.Thread(target=js, args=(short,)) for _ in range(4)]
        [th.start() for th in threads]
        time.sleep(0.5)
        before = status()
        result = [None]
        long_job = threading.Thread(target=lambda: result.__setitem__(0, js(WORK, timeout_ms=60000)))
        long_job.start()
        [th.join() for th in threads]
        time.sleep(1)
        after = status()
        long_job.join()
        ok = (before["fast_slots_busy"] == 4 and after["jobs_active"] == 1 and after["fast_slots_busy"] == 1
              and result[0] and result[0][1] == 0)
        if ok and alone[0]:
            info(f"the late job did {int(result[0][2]) / alone[0]:.2f}x the work of a job alone")
        return expect(ok, (before, after, result[0]))

    @case("script: output is cut at 8 MiB")
    def _():
        f, code, out = js("for (let i = 0; i < 300000; i++) print('line ' + 'x'.repeat(40))", timeout_ms=60000)
        return expect(f & c.RES_TRUNCATED and len(out) == 8 << 20, (f, len(out)))

    @case("script: closing the connection stops it")
    def _():
        payload = struct.pack(">II", 0, 0) + b"for (;;) {}"
        s = socket.create_connection((HOST, PORT), timeout=10)
        s.sendall(struct.pack(">IB", 1 + len(payload), c.SCRIPT) + payload)
        time.sleep(0.7)
        before = status()["jobs_active"]
        s.close()
        time.sleep(1.5)
        after = status()["jobs_active"]
        return expect((before, after) == (1, 0), (before, after))

    KNOWN = c.RES_EXIT_KNOWN
    HEARTBEAT = "/data/ps5-worker/test/hang.txt"

    def heartbeat_size():
        f, code, out = js(f"try {{ print(ps5.readFileBytes('{HEARTBEAT}').length) }} catch (e) {{ print(0) }}")
        return int(out)

    def hang_job_is_dead():
        """True if job_hang's heartbeat file has stopped growing."""
        a = heartbeat_size()
        time.sleep(1)
        b = heartbeat_size()
        info(f"heartbeat file: {a} bytes, a second later {b}")
        return a > 0 and a == b

    @case("exec: an ELF runs through the loader; output and exit code 0 come back")
    def _():
        f, code, out = run_elf("p1_info.elf")
        return expect(f == KNOWN and code == 0 and "== p1_info ==" in out and "== done ==" in out,
                      (f, code, out[-300:]))

    @case("exec: a non-zero exit code is reported, with stdout and stderr")
    def _():
        f, code, out = run_elf("job_exit7.elf")
        return expect(f == KNOWN and code == 7 and "job_exit7: stdout" in out and "job_exit7: stderr" in out,
                      (f, code, out))

    @case("exec: a job ended by a signal is reported as 128 + signal")
    def _():
        f, code, out = run_elf("job_sigterm.elf")
        return expect(f == KNOWN and code == 143 and "still here" not in out, (f, code, out))

    @case("exec: 4 ELF jobs at once each get their exit code")
    def _():
        results = [None] * 4

        def job(i):
            results[i] = run_elf("job_exit7.elf" if i % 2 else "p1_info.elf")

        threads = [threading.Thread(target=job, args=(i,)) for i in range(4)]
        [th.start() for th in threads]
        [th.join() for th in threads]
        ok = all(r and r[0] == KNOWN and r[1] == (7 if i % 2 else 0) for i, r in enumerate(results))
        return expect(ok, [(r[0], r[1]) if r else None for r in results])

    @case("exec: a job that times out is killed; the partial output comes back")
    def _():
        upload(HEARTBEAT, b"")
        t0 = time.time()
        f, code, out = run_elf("job_hang.elf", timeout_ms=1500)
        dt = time.time() - t0
        info(out.strip())
        return expect(f == KNOWN | c.RES_TIMED_OUT and code == 124 and "job_hang: pid" in out and dt < 5
                      and hang_job_is_dead(), (f, code, out, dt))

    @case("exec: closing the connection kills the job")
    def _():
        upload(HEARTBEAT, b"")
        with open(os.path.join(PROBES, "job_hang.elf"), "rb") as fh:
            elf = fh.read()
        payload = struct.pack(">I", 0) + elf
        sock = socket.create_connection((HOST, PORT), timeout=10)
        sock.sendall(struct.pack(">IB", 1 + len(payload), c.EXEC) + payload)
        time.sleep(1.5)
        before = status()["jobs_active"]
        grew = heartbeat_size() > 0
        sock.close()
        time.sleep(1)
        after = status()["jobs_active"]
        return expect(before == 1 and grew and after == 0 and hang_job_is_dead(), (before, grew, after))

    @case("exec: a timed-out job no longer holds its port")
    def _():
        # p3 waits up to 15 s for a connection on port 9077. Once killed,
        # nothing listens there.
        f, code, out = run_elf("p3_threads_net.elf", timeout_ms=2000)
        try:
            socket.create_connection((HOST, 9077), timeout=3).close()
            listening = True
        except OSError:
            listening = False
        return expect(f == KNOWN | c.RES_TIMED_OUT and code == 124 and "listening on port 9077" in out
                      and not listening, (f, code, out, listening))

    @case("exec: process list after the jobs (informational)")
    def _():
        f, code, out = run_elf("p6_jobctl.elf")
        info(out)
        return expect("== done ==" in out, (f, out[-300:]))
    def run_file(path, block=b"", timeout_ms=30000):
        t, b = req(c.EXEC_FILE, c.exec_file_payload(path, timeout_ms, block))
        if t != c.RESULT:
            raise RuntimeError("daemon error: " + b.decode(errors="replace"))
        return parse(b)

    @case("exec_file: an ELF stored on the console runs and finds its arguments")
    def _():
        with open(os.path.join(PROBES, "job_args.elf"), "rb") as fh:
            t, b = upload(TEST_DIR + "job_args.elf", fh.read())
        if t != c.RESULT:
            return repr((t, b))
        block = "--flag\n/data/a b.js\nação\n".encode()
        f, code, out = run_file(TEST_DIR + "job_args.elf", block)
        return expect((f, code, out) == (KNOWN, 0, block), (f, code, out))

    @case("exec_file: a job without arguments finds no file")
    def _():
        f, code, out = run_file(TEST_DIR + "job_args.elf")
        return expect((f, code, out) == (KNOWN, 0, b"job_args: no file\n"), (f, code, out))

    @case("exec_file: 4 jobs at once each get their own arguments")
    def _():
        results = [None] * 4

        def job(i):
            results[i] = run_file(TEST_DIR + "job_args.elf", b"job %d\n" % i)

        threads = [threading.Thread(target=job, args=(i,)) for i in range(4)]
        [th.start() for th in threads]
        [th.join() for th in threads]
        ok = all(r == (KNOWN, 0, b"job %d\n" % i) for i, r in enumerate(results))
        return expect(ok, results)

    @case("exec_file: a missing ELF is an error")
    def _():
        t, b = req(c.EXEC_FILE, c.exec_file_payload(TEST_DIR + "none.elf", 1000, b"x\n"))
        return expect(t == c.ERROR and b"cannot open" in b, (t, b))

    @case("script: deep recursion is a catchable RangeError")
    def _():
        f, code, out = js("function f() { return f() + 1 } try { f() } catch (e) { print(e.constructor.name) }")
        return expect((code, out) == (0, "RangeError\n"), (code, out[:200]))

    @case("the daemon is still the same process, with nothing left running")
    def _():
        time.sleep(1)
        st = status()
        return expect(st["pid"] == first["pid"] and st["jobs_active"] == 0, st)

    @case("daemon log is readable (last lines below)")
    def _():
        f, code, out = js("print(ps5.readFile('/data/ps5-worker/daemon.log').trimEnd().split('\\n').slice(-6).join('\\n'))")
        info(out)
        return expect(code == 0 and "script:" in out, (code, out[:200]))

    print(f"\n{failures} failure(s)" if failures else "\nall passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
