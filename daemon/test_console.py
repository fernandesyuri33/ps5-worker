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
EXPECTED_VERSION = "0.2.0"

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
    return flags, out.decode(errors="replace")


def upload(path, data):
    p = path.encode()
    return req(c.UPLOAD, struct.pack(">H", len(p)) + p + data)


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
        return expect(st["version"] == EXPECTED_VERSION and st["ncpu"] == 16 and st["cpu_temp_c"] is not None
                      and st["mem_free"] is not None and st["quickjs"], st)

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

    @case("script: 8 jobs in parallel")
    def _():
        results = [None] * 8

        def job(i):
            results[i] = js(f"let s = 0; for (let i = 0; i < 3e7; i++) s += Math.sqrt(i); print({i}, Math.round(s))")

        t0 = time.time()
        threads = [threading.Thread(target=job, args=(i,)) for i in range(8)]
        [th.start() for th in threads]
        [th.join() for th in threads]
        total_ms = (time.time() - t0) * 1000
        if single_ms[0]:
            info(f"8 jobs in {total_ms:.0f} ms; one job alone took {single_ms[0]:.0f} ms "
                 f"(speed-up {8 * single_ms[0] / total_ms:.1f}x)")
        ok = all(r and r[1] == 0 and r[2] == f"{i} 109544508762\n" for i, r in enumerate(results))
        return expect(ok, results)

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

    @case("exec: an ELF runs through the loader and its output comes back")
    def _():
        f, out = run_elf("p1_info.elf")
        return expect("== p1_info ==" in out and "== done ==" in out, (f, out[-300:]))

    @case("exec: timeout returns the partial output")
    def _():
        # p3 waits up to 15 s for a connection on port 9077.
        t0 = time.time()
        f, out = run_elf("p3_threads_net.elf", timeout_ms=2000)
        dt = time.time() - t0
        try:  # let the probe finish now rather than in 15 s
            socket.create_connection((HOST, 9077), timeout=3).close()
        except OSError:
            pass
        return expect(f & c.RES_TIMED_OUT and "listening on port 9077" in out and dt < 5, (f, out, dt))

    @case("exec: job-control probe (informational, see ROADMAP.md phase 5)")
    def _():
        f, out = run_elf("p6_jobctl.elf")
        info(out)
        return expect("== done ==" in out, (f, out[-300:]))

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
