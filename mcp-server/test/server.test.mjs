// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Yuri Fernandes

// End-to-end test on the PC: MCP client -> this server -> native daemon.
// Needs the native daemon build: (cd ../daemon && make host)

import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { existsSync, mkdtempSync, mkdirSync, readdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import net from "node:net";
import { tmpdir } from "node:os";
import path from "node:path";
import { after, before, test } from "node:test";
import { fileURLToPath } from "node:url";

import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";

const here = path.dirname(fileURLToPath(import.meta.url));
const daemonBin = path.join(here, "../../daemon/ps5d-host");
const serverJs = path.join(here, "../dist/index.js");
const DPORT = 19178;
const LPORT = 19121;

const tmp = mkdtempSync(path.join(tmpdir(), "ps5-mcp-test-"));
const root = tmp + "/root/";
mkdirSync(root);

let loader, daemon, client;

/**
 * Stand-in for the console's ELF loader: reports how many bytes it was sent
 * and, as a job on the console would find them, the arguments the daemon
 * left for the job behind this connection.
 */
function startLoader() {
  return new Promise((resolve) => {
    const srv = net.createServer({ allowHalfOpen: true }, (conn) => {
      let n = 0;
      conn.on("data", (chunk) => (n += chunk.length));
      conn.on("end", () => {
        const argsFile = `${root}ps5-worker/jobs/${conn.remotePort}.args`;
        const args = existsSync(argsFile) ? `args: ${JSON.stringify(readFileSync(argsFile, "utf8"))}\n` : "";
        conn.end(`loader got ${n} bytes\n${args}`);
      });
      conn.on("error", () => {});
    });
    srv.listen(LPORT, "127.0.0.1", () => resolve(srv));
  });
}

async function connectClient(port, env = {}) {
  const c = new Client({ name: "test", version: "0" });
  await c.connect(
    new StdioClientTransport({
      command: process.execPath,
      args: [serverJs],
      // PS5_PORT: a port where nothing listens, so that no test ever sends
      // anything to a real ELF loader.
      env: { ...process.env, PS5_HOST: "127.0.0.1", PS5D_PORT: String(port), PS5_PORT: "19122", ...env },
    }),
  );
  return c;
}

async function call(name, args = {}, c = client) {
  const res = await c.callTool({ name, arguments: args });
  return { text: res.content.map((part) => part.text).join(""), isError: res.isError === true };
}

before(async () => {
  assert.ok(existsSync(daemonBin), "native daemon missing: run `make host` in ../daemon first");
  loader = await startLoader();
  daemon = spawn(daemonBin, [], {
    env: { ...process.env, PS5D_PORT: String(DPORT), PS5D_LOADER_PORT: String(LPORT), PS5D_ROOT: root },
    stdio: "ignore",
  });
  client = await connectClient(DPORT);
  for (let i = 0; ; i++) {
    const res = await call("ps5_status");
    if (!res.isError) break;
    assert.ok(i < 50, "daemon did not start: " + res.text);
    await new Promise((r) => setTimeout(r, 100));
  }
});

after(async () => {
  await client?.close();
  daemon?.kill();
  loader?.close();
  rmSync(tmp, { recursive: true, force: true });
});

test("lists the five tools", async () => {
  const { tools } = await client.listTools();
  assert.deepEqual(tools.map((t) => t.name).sort(), ["ps5_download", "ps5_job", "ps5_run", "ps5_status", "ps5_upload"]);
});

test("ps5_status describes the daemon", async () => {
  const res = await call("ps5_status");
  assert.equal(res.isError, false);
  assert.match(res.text, /daemon: ps5d \d+\.\d+\.\d+ at 127\.0\.0\.1:19178/);
  assert.match(res.text, /script engine: QuickJS/);
  assert.match(res.text, /cpu: \d+ threads \(\d+ usable by jobs\)/);
  assert.match(res.text, /jobs: 0 running/);
});

test("ps5_run runs a script", async () => {
  const res = await call("ps5_run", { script: "print('sum', [1, 2, 3].reduce((a, b) => a + b)); print({ ok: true })" });
  assert.equal(res.isError, false);
  assert.equal(res.text, 'exit code: 0\n--- output ---\nsum 6\n{"ok":true}\n');
});

test("ps5_run reports a script with no output", async () => {
  const res = await call("ps5_run", { script: "1 + 1" });
  assert.equal(res.text, "exit code: 0\n(no output)");
});

test("ps5_run reports an uncaught script error", async () => {
  const res = await call("ps5_run", { script: "print('a'); throw new Error('broken')" });
  assert.equal(res.isError, false);
  assert.match(res.text, /^exit code: 1\n--- output ---\na\nUncaught: Error: broken\n/);
});

test("ps5_run enforces the timeout", async () => {
  const started = Date.now();
  const res = await call("ps5_run", { script: "print('go'); for (;;) {}", timeout_seconds: 0.5 });
  assert.ok(Date.now() - started < 3000);
  assert.equal(res.text, "exit code: 124\ntimed out after 0.5 s; the output below is partial\n--- output ---\ngo\n");
});

test("ps5_run enforces the memory limit", async () => {
  const res = await call("ps5_run", { script: "const a = []; for (;;) a.push(new Array(1e5).fill(0))", memory_mb: 32 });
  assert.match(res.text, /^exit code: 1\n/);
  assert.match(res.text, /out of memory/);
});

test("ps5_run sends an ELF to the loader", async () => {
  const elf = path.join(tmp, "job.elf");
  writeFileSync(elf, Buffer.concat([Buffer.from("\x7fELF", "latin1"), Buffer.alloc(100000, 7)]));
  const res = await call("ps5_run", { elf_path: elf });
  assert.equal(res.isError, false);
  // The stand-in loader starts no process, so there is no exit code to report.
  assert.equal(
    res.text,
    "exit code: unknown (the daemon could not tell which process the job was)\n--- output ---\nloader got 100004 bytes\n",
  );
});

test("ps5_run rejects a file that is not an ELF", async () => {
  const notElf = path.join(tmp, "notes.txt");
  writeFileSync(notElf, "just text, long enough");
  const res = await call("ps5_run", { elf_path: notElf });
  assert.equal(res.isError, true);
  assert.match(res.text, /not an ELF/);
});

test("ps5_run rejects a missing local file", async () => {
  const res = await call("ps5_run", { elf_path: path.join(tmp, "nope.elf") });
  assert.equal(res.isError, true);
  assert.match(res.text, /cannot read .*nope\.elf/);
});

test("ps5_run runs an ELF stored on the console, with its arguments", async () => {
  const stored = root + "bin/tool.elf";
  const up = await call("ps5_upload", {
    remote_path: stored,
    local_path: path.join(tmp, "job.elf"),
  });
  assert.equal(up.isError, false);
  const unknown = "exit code: unknown (the daemon could not tell which process the job was)\n--- output ---\n";

  const res = await call("ps5_run", { remote_elf: stored, args: ["--flag", "/data/a b.js", "ação"] });
  assert.equal(res.isError, false);
  assert.equal(res.text, unknown + 'loader got 100004 bytes\nargs: "--flag\\n/data/a b.js\\nação\\n"\n');

  // Without arguments the job has no file, and none is left from the job before.
  const bare = await call("ps5_run", { remote_elf: stored });
  assert.equal(bare.text, unknown + "loader got 100004 bytes\n");
  assert.deepEqual(readdirSync(root + "ps5-worker/jobs"), []);
});

test("ps5_run refuses a stored ELF it cannot run", async () => {
  await call("ps5_upload", { remote_path: root + "bin/notes.txt", content: "just text, long enough" });
  const cases = [
    [{ remote_elf: root + "bin/none.elf" }, /cannot open/],
    [{ remote_elf: root + "bin/notes.txt" }, /not an ELF/],
    [{ remote_elf: tmp + "/job.elf" }, /must be a file inside/],
    [{ remote_elf: root + "bin/tool.elf", args: ["two\nlines"] }, /line break/],
    [{ remote_elf: root + "bin/tool.elf", args: [""] }, /cannot be empty/],
    [{ elf_path: path.join(tmp, "job.elf"), args: ["x"] }, /`args` goes with `remote_elf` only/],
    [{ script: "1", args: ["x"] }, /`args` goes with `remote_elf` only/],
  ];
  for (const [args, message] of cases) {
    const res = await call("ps5_run", args);
    assert.equal(res.isError, true, JSON.stringify(args));
    assert.match(res.text, message);
  }
});

test("ps5_run needs exactly one of script, elf_path and remote_elf", async () => {
  for (const args of [{}, { script: "1", elf_path: "/x" }, { script: "1", remote_elf: "/x" }, { elf_path: "/x", remote_elf: "/y" }]) {
    const res = await call("ps5_run", args);
    assert.equal(res.isError, true);
    assert.match(res.text, /exactly one/);
  }
});

test("ps5_upload writes text content that a script can read", async () => {
  const up = await call("ps5_upload", { remote_path: root + "in/data.json", content: '{"n": 21, "s": "ação"}' });
  assert.equal(up.isError, false);
  assert.match(up.text, /^wrote 24 bytes to /);
  assert.equal(readFileSync(root + "in/data.json", "utf8"), '{"n": 21, "s": "ação"}');

  const run = await call("ps5_run", {
    script: "const d = JSON.parse(ps5.readFile(ps5.dataDir + 'in/data.json')); print(d.n * 2, d.s)",
  });
  assert.equal(run.text, "exit code: 0\n--- output ---\n42 ação\n");
});

test("ps5_upload sends a local file byte for byte", async () => {
  const local = path.join(tmp, "blob.bin");
  const data = Buffer.from(Array.from({ length: 300000 }, (_, i) => (i * 31) & 0xff));
  writeFileSync(local, data);
  const res = await call("ps5_upload", { remote_path: root + "blob.bin", local_path: local });
  assert.equal(res.isError, false);
  assert.ok(readFileSync(root + "blob.bin").equals(data));
});

test("ps5_upload refuses a path outside the data directory", async () => {
  const res = await call("ps5_upload", { remote_path: tmp + "/outside.txt", content: "x" });
  assert.equal(res.isError, true);
  assert.match(res.text, /path must be a file inside/);
  assert.equal(existsSync(tmp + "/outside.txt"), false);
});

test("ps5_upload needs exactly one of local_path and content", async () => {
  const res = await call("ps5_upload", { remote_path: root + "x" });
  assert.equal(res.isError, true);
  assert.match(res.text, /exactly one/);
});

test("ps5_download returns a text file that a script wrote", async () => {
  await call("ps5_run", { script: "ps5.writeFile(ps5.dataDir + 'out/result.json', JSON.stringify({ n: 42, s: 'ação' }))" });
  const res = await call("ps5_download", { remote_path: root + "out/result.json" });
  assert.equal(res.isError, false);
  assert.equal(res.text, '{"n":42,"s":"ação"}');
});

test("ps5_download saves a binary file byte for byte, creating directories", async () => {
  const data = Buffer.from(Array.from({ length: 700000 }, (_, i) => (i * 131 + (i >> 9)) & 0xff));
  writeFileSync(root + "out/blob.bin", data);
  const local = path.join(tmp, "fetched", "deep", "blob.bin");
  const res = await call("ps5_download", { remote_path: root + "out/blob.bin", local_path: local });
  assert.equal(res.isError, false);
  assert.equal(res.text, `saved 700000 bytes to ${local}`);
  assert.ok(readFileSync(local).equals(data));
});

test("ps5_download asks for local_path when the file is binary or large", async () => {
  const binary = await call("ps5_download", { remote_path: root + "out/blob.bin" });
  assert.equal(binary.isError, true);
  assert.match(binary.text, /too many to return as text\. Give `local_path`/);

  writeFileSync(root + "out/small.bin", Buffer.from([0x66, 0xff, 0xfe, 0x00]));
  const small = await call("ps5_download", { remote_path: root + "out/small.bin" });
  assert.equal(small.isError, true);
  assert.match(small.text, /\(4 bytes\) is not UTF-8 text\. Give `local_path`/);
});

test("ps5_download reports a missing file and a path outside the data directory", async () => {
  const missing = await call("ps5_download", { remote_path: root + "out/nothing-here" });
  assert.equal(missing.isError, true);
  assert.match(missing.text, /cannot open .*nothing-here/);

  writeFileSync(tmp + "/private.txt", "x");
  const outside = await call("ps5_download", { remote_path: tmp + "/private.txt" });
  assert.equal(outside.isError, true);
  assert.match(outside.text, /path must be a file inside/);
});

test("ps5_download reports a local path it cannot write", async () => {
  const res = await call("ps5_download", { remote_path: root + "out/result.json", local_path: root + "out/result.json/x" });
  assert.equal(res.isError, true);
  assert.match(res.text, /^cannot write /);
});

const busyWait = (ms) => `{ const t = Date.now(); while (Date.now() - t < ${ms}) {} }`;

test("a background job hands over its output while it runs, then its result", async () => {
  assert.equal((await call("ps5_job")).text, "no background jobs");

  const started = await call("ps5_run", {
    script: `print('first'); ${busyWait(1500)} print('second')`,
    background: true,
  });
  assert.equal(started.isError, false, started.text);
  const id = Number(started.text.match(/^job (\d+) started in the background \(script, timeout 60 s\)/)?.[1]);
  assert.ok(id > 0, started.text);

  const early = await call("ps5_job", { job_id: id, wait_seconds: 0.7 });
  assert.match(early.text, new RegExp(`^job ${id} \\(script\\): running for \\d+\\.\\d s\n--- output since the last call ---\nfirst\n$`));

  const list = await call("ps5_job");
  assert.match(list.text, new RegExp(`^job ${id} \\(script\\): running for \\d+\\.\\d s, 0 bytes of output not read yet$`));

  const t0 = Date.now();
  const end = await call("ps5_job", { job_id: id, wait_seconds: 30 });
  assert.ok(Date.now() - t0 < 5000, "waiting did not return when the job ended");
  assert.match(end.text, new RegExp(`^job ${id} \\(script\\): finished after \\d+\\.\\d s\nexit code: 0\n--- output since the last call ---\nsecond\n$`));

  const again = await call("ps5_job", { job_id: id });
  assert.match(again.text, /finished after \d+\.\d s\nexit code: 0\n\(no new output\)$/);
});

test("a background job can be stopped, and the console then stops it too", async () => {
  const started = await call("ps5_run", { script: "print('spinning'); for (;;) {}", background: true, timeout_seconds: 600 });
  const id = Number(started.text.match(/^job (\d+) started/)?.[1]);
  assert.ok(id > 0, started.text);

  const stopped = await call("ps5_job", { job_id: id, stop: true });
  assert.equal(stopped.isError, false);
  assert.match(stopped.text, new RegExp(`^job ${id} \\(script\\): stopped after`));
  for (let i = 0; ; i++) {
    const st = await call("ps5_status");
    if (/jobs: 0 running/.test(st.text)) break;
    assert.ok(i < 50, "the job kept running on the daemon: " + st.text);
    await new Promise((r) => setTimeout(r, 100));
  }
  assert.match((await call("ps5_job", { job_id: id, stop: true })).text, /stopped after/);
});

test("a background job that times out or fails says so", async () => {
  const slow = await call("ps5_run", { script: "print('a'); for (;;) {}", background: true, timeout_seconds: 1 });
  const slowId = Number(slow.text.match(/^job (\d+) started/)?.[1]);
  const bad = await call("ps5_run", { script: `${busyWait(600)} throw new Error('late failure')`, background: true });
  const badId = Number(bad.text.match(/^job (\d+) started/)?.[1]);
  assert.ok(slowId > 0 && badId > 0, slow.text + bad.text);

  const slowEnd = await call("ps5_job", { job_id: slowId, wait_seconds: 30 });
  assert.match(slowEnd.text, /finished after \d+\.\d s\nexit code: 124\ntimed out after 1 s; its output is partial\n--- output since the last call ---\na\n/);
  const badEnd = await call("ps5_job", { job_id: badId, wait_seconds: 30 });
  assert.match(badEnd.text, /finished after \d+\.\d s\nexit code: 1\n--- output since the last call ---\nUncaught: Error: late failure/);
});

test("an ELF job runs in the background too", async () => {
  const elf = path.join(tmp, "bg.elf");
  writeFileSync(elf, Buffer.concat([Buffer.from("\x7fELF"), Buffer.alloc(996)]));
  const started = await call("ps5_run", { elf_path: elf, background: true });
  const id = Number(started.text.match(/^job (\d+) started in the background \(ELF, /)?.[1]);
  assert.ok(id > 0, started.text);
  const end = await call("ps5_job", { job_id: id, wait_seconds: 30 });
  assert.match(end.text, /\(ELF\): finished after .*\nexit code: unknown[^\n]*\n--- output since the last call ---\nloader got 1000 bytes\n$/);
});

test("a stored ELF runs in the background with its arguments", async () => {
  const started = await call("ps5_run", { remote_elf: root + "bin/tool.elf", args: ["x"], background: true });
  const id = Number(started.text.match(/^job (\d+) started in the background \(ELF, /)?.[1]);
  assert.ok(id > 0, started.text);
  const end = await call("ps5_job", { job_id: id, wait_seconds: 10 });
  assert.match(end.text, /loader got 100004 bytes\nargs: "x\\n"\n$/);
});

test("ps5_job reports an unknown job, and a background job the daemon refuses is reported at once", async () => {
  const none = await call("ps5_job", { job_id: 9999 });
  assert.equal(none.isError, true);
  assert.match(none.text, /no background job 9999/);

  const notElf = path.join(tmp, "not.elf");
  writeFileSync(notElf, "this is not an ELF");
  const res = await call("ps5_run", { elf_path: notElf, background: true });
  assert.equal(res.isError, true);
  assert.match(res.text, /not an ELF/);
});

test("jobs sent in parallel all complete", async () => {
  const runs = await Promise.all(
    Array.from({ length: 8 }, (_, i) =>
      call("ps5_run", { script: `let s = 0; for (let i = 0; i < 2e6; i++) s += i % ${i + 2}; print(${i})` }),
    ),
  );
  runs.forEach((res, i) => assert.equal(res.text, `exit code: 0\n--- output ---\n${i}\n`));
});

test("with no daemon and no ELF loader, the error says what to start", async () => {
  const lonely = await connectClient(19179);
  try {
    const res = await call("ps5_status", {}, lonely);
    assert.equal(res.isError, true);
    assert.match(res.text, /The daemon is not running on the console \(nothing listens on 127\.0\.0\.1:19179\)/);
    assert.match(res.text, /neither is the ELF loader on port 19122.*jailbreak/);
  } finally {
    await lonely.close();
  }
});

test("with automatic deploy switched off, the error says how to deploy", async () => {
  const lonely = await connectClient(19179, { PS5_AUTO_DEPLOY: "0" });
  try {
    const res = await call("ps5_status", {}, lonely);
    assert.equal(res.isError, true);
    assert.match(res.text, /connection to the PS5 daemon at 127\.0\.0\.1:19179 failed/);
    assert.match(res.text, /make deploy/);
  } finally {
    await lonely.close();
  }
});

test("with no daemon build to send, the error says how to build one", async () => {
  const lonely = await connectClient(19179, { PS5D_ELF: tmp + "/no-such.elf" });
  try {
    const res = await call("ps5_status", {}, lonely);
    assert.equal(res.isError, true);
    assert.match(res.text, /no daemon build to send: .*no-such\.elf does not exist\. Build it/);
  } finally {
    await lonely.close();
  }
});

test("a missing daemon is sent to the ELF loader once, and the calls then go through", async () => {
  // A stand-in loader that "runs" the one ELF it knows by starting the
  // native daemon on the port the server expects it on.
  const fakeElf = Buffer.from("\x7fELF this stands for daemon.elf");
  const elfPath = tmp + "/daemon.elf";
  writeFileSync(elfPath, fakeElf);
  const root2 = tmp + "/root2/";
  mkdirSync(root2);
  let started = null;
  const received = [];
  const srv = net.createServer({ allowHalfOpen: true }, (conn) => {
    const chunks = [];
    conn.on("data", (chunk) => chunks.push(chunk));
    conn.on("end", () => {
      received.push(Buffer.concat(chunks));
      if (!started && received.at(-1).equals(fakeElf)) {
        started = spawn(daemonBin, [], {
          env: { ...process.env, PS5D_PORT: "19180", PS5D_LOADER_PORT: String(LPORT), PS5D_ROOT: root2 },
          stdio: "ignore",
        });
      }
      conn.write("started\n"); // and, like a daemon, keep the connection
    });
    conn.on("error", () => {});
  });
  await new Promise((resolve) => srv.listen(19123, "127.0.0.1", resolve));
  const c = await connectClient(19180, { PS5_PORT: "19123", PS5D_ELF: elfPath });
  try {
    const runs = await Promise.all(
      Array.from({ length: 4 }, (_, i) => call("ps5_run", { script: `print(${i} * 2)` }, c)),
    );
    runs.forEach((res, i) => {
      assert.equal(res.isError, false, res.text);
      assert.equal(
        res.text,
        `exit code: 0\n--- output ---\n${i * 2}\n\n` +
          "note: the daemon was not running on the console, so ps5d " +
          res.text.match(/ps5d (\d+\.\d+\.\d+)/)?.[1] +
          " was sent to its ELF loader and started.",
      );
    });
    assert.equal(received.length, 1, "the daemon was sent more than once");

    const later = await call("ps5_status", {}, c);
    assert.equal(later.isError, false);
    assert.doesNotMatch(later.text, /note:/);
    assert.equal(received.length, 1);
  } finally {
    await c.close();
    started?.kill();
    srv.close();
  }
});
