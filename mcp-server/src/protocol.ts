// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Yuri Fernandes

/**
 * Client for the PS5 job daemon's wire protocol.
 * The protocol is specified in daemon/protocol.h; keep the two in step.
 *
 * Framing, both directions: [u32 length, big-endian][u8 type][payload],
 * where length counts the type byte plus the payload.
 */

import net from "node:net";

export const MSG = {
  EXEC: 0x01,
  UPLOAD: 0x02,
  STATUS: 0x03,
  RESULT: 0x04,
  STATUS_RESP: 0x05,
  SHUTDOWN: 0x06,
  SCRIPT: 0x07,
  DOWNLOAD: 0x08,
  FILE: 0x09,
  OUTPUT: 0x0a,
  EXEC_STREAM: 0x0b,
  SCRIPT_STREAM: 0x0c,
  EXEC_FILE: 0x0d,
  EXEC_FILE_STREAM: 0x0e,
  ERROR: 0x7f,
} as const;

const RES_EXIT_KNOWN = 0x01;
const RES_TIMED_OUT = 0x02;
const RES_TRUNCATED = 0x04;
const RES_STILL_RUNNING = 0x08;

const CONNECT_TIMEOUT_MS = 5_000;
/** How long a request may take beyond the job's own timeout. */
const REPLY_MARGIN_MS = 15_000;
const TRANSFER_TIMEOUT_MS = 10 * 60_000;

export interface Endpoint {
  host: string;
  port: number;
}

export interface JobResult {
  /** Null when unknown: an ELF job whose process the daemon could not identify. */
  exitCode: number | null;
  timedOut: boolean;
  /** Timed out and could not be stopped: it may still be running on the console. */
  stillRunning: boolean;
  truncated: boolean;
  output: Buffer;
}

export interface DaemonStatus {
  version: string;
  quickjs: string;
  pid: number;
  uptime_s: number;
  ncpu: number | null;
  /** CPUs that jobs may run on. */
  ncpu_usable: number | null;
  /** Script jobs that get full-speed CPUs at a time; null when CPUs are alike. */
  fast_slots: number | null;
  fast_slots_busy: number | null;
  cpu_temp_c: number | null;
  soc_temp_c: number | null;
  cpu_freq_mhz: number | null;
  load: [number, number, number] | null;
  mem_total: number | null;
  mem_free: number | null;
  conns_active: number;
  jobs_active: number;
  jobs_total: number;
}

/** The daemon understood the request and refused it. */
export class DaemonError extends Error {}

/** The daemon could not be reached, or the connection broke. */
export class ConnectionError extends Error {
  /** The console answered and nothing listens on the port: no request was sent. */
  refused = false;
}

/**
 * Send one request on a fresh connection and return the reply.
 * `replyTimeoutMs` bounds the wait for the reply; 0 waits indefinitely.
 */
function request(
  ep: Endpoint,
  type: number,
  payload: Buffer[],
  replyTimeoutMs: number,
): Promise<{ type: number; body: Buffer }> {
  return new Promise((resolve, reject) => {
    const where = `${ep.host}:${ep.port}`;
    const socket = net.connect({ host: ep.host, port: ep.port });
    const chunks: Buffer[] = [];
    let received = 0;
    let expected = -1; // full size of the reply frame, once its header is in
    let settled = false;

    const finish = (err: Error | null, reply?: { type: number; body: Buffer }) => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      socket.destroy();
      if (err) reject(err);
      else resolve(reply!);
    };

    let timer = setTimeout(() => {
      finish(
        new ConnectionError(
          `cannot reach the PS5 daemon at ${where} (no answer in ${CONNECT_TIMEOUT_MS / 1000} s). ` +
            `Is the console on and the daemon deployed?`,
        ),
      );
    }, CONNECT_TIMEOUT_MS);

    socket.once("connect", () => {
      clearTimeout(timer);
      if (replyTimeoutMs > 0) {
        timer = setTimeout(() => {
          finish(new ConnectionError(`the PS5 daemon at ${where} did not reply within ${replyTimeoutMs / 1000} s`));
        }, replyTimeoutMs);
      }
      const length = payload.reduce((n, b) => n + b.length, 1);
      const header = Buffer.alloc(5);
      header.writeUInt32BE(length, 0);
      header.writeUInt8(type, 4);
      socket.write(Buffer.concat([header, ...payload]));
    });

    socket.on("data", (chunk: Buffer) => {
      chunks.push(chunk);
      received += chunk.length;
      if (expected < 0 && received >= 5) {
        const head = Buffer.concat(chunks);
        chunks.length = 0;
        chunks.push(head);
        const length = head.readUInt32BE(0);
        if (length < 1) {
          finish(new ConnectionError(`malformed reply from ${where}`));
          return;
        }
        expected = 4 + length;
      }
      if (expected >= 0 && received >= expected) {
        const all = Buffer.concat(chunks);
        finish(null, { type: all.readUInt8(4), body: all.subarray(5, expected) });
      }
    });

    socket.on("error", (err: NodeJS.ErrnoException) => {
      const hint =
        err.code === "ECONNREFUSED"
          ? " The console answers but nothing listens on that port: deploy the daemon (cd daemon && make deploy)."
          : err.code === "EHOSTUNREACH" || err.code === "ENETUNREACH" || err.code === "ETIMEDOUT"
            ? " Is the console switched on and on the network?"
            : "";
      const failed = new ConnectionError(`connection to the PS5 daemon at ${where} failed: ${err.message}.${hint}`);
      failed.refused = err.code === "ECONNREFUSED";
      finish(failed);
    });

    socket.on("close", () => {
      finish(new ConnectionError(`the PS5 daemon at ${where} closed the connection before replying`));
    });
  });
}

function expect(reply: { type: number; body: Buffer }, wanted: number): Buffer {
  if (reply.type === MSG.ERROR) throw new DaemonError(reply.body.toString("utf8"));
  if (reply.type !== wanted) {
    throw new ConnectionError(`unexpected reply type 0x${reply.type.toString(16)} from the PS5 daemon`);
  }
  return reply.body;
}

function parseResult(body: Buffer): JobResult {
  if (body.length < 5) throw new ConnectionError("truncated result from the PS5 daemon");
  const flags = body.readUInt8(0);
  return {
    exitCode: flags & RES_EXIT_KNOWN ? body.readInt32BE(1) : null,
    timedOut: (flags & RES_TIMED_OUT) !== 0,
    stillRunning: (flags & RES_STILL_RUNNING) !== 0,
    truncated: (flags & RES_TRUNCATED) !== 0,
    output: body.subarray(5),
  };
}

function u32(value: number): Buffer {
  const b = Buffer.alloc(4);
  b.writeUInt32BE(value >>> 0, 0);
  return b;
}

/** Reply deadline for a job: none when the job itself has no timeout. */
function replyTimeout(jobTimeoutMs: number): number {
  return jobTimeoutMs > 0 ? jobTimeoutMs + REPLY_MARGIN_MS : 0;
}

export async function getStatus(ep: Endpoint): Promise<DaemonStatus> {
  const body = expect(await request(ep, MSG.STATUS, [], REPLY_MARGIN_MS), MSG.STATUS_RESP);
  return JSON.parse(body.toString("utf8")) as DaemonStatus;
}

/** Run JavaScript inside the daemon. timeoutMs 0 = no limit; memoryMb 0 = daemon default. */
export async function runScript(ep: Endpoint, source: string, timeoutMs: number, memoryMb = 0): Promise<JobResult> {
  const payload = [u32(timeoutMs), u32(memoryMb), Buffer.from(source, "utf8")];
  return parseResult(expect(await request(ep, MSG.SCRIPT, payload, replyTimeout(timeoutMs)), MSG.RESULT));
}

/** Run an ELF through the console's loader. timeoutMs 0 = no limit. */
export async function runElf(ep: Endpoint, elf: Buffer, timeoutMs: number): Promise<JobResult> {
  const payload = [u32(timeoutMs), elf];
  return parseResult(expect(await request(ep, MSG.EXEC, payload, replyTimeout(timeoutMs)), MSG.RESULT));
}

/** Largest argument block the daemon accepts for one job. */
const MAX_JOB_ARGS = 1 << 20;

/**
 * Payload of a job that runs an ELF already stored on the console. The
 * arguments travel as a block of text, one per line; the daemon keeps it in a
 * file that only that job finds (see PS5D_EXEC_FILE in daemon/protocol.h).
 */
function storedElfPayload(remotePath: string, args: string[], timeoutMs: number): Buffer[] {
  const path = Buffer.from(remotePath, "utf8");
  if (path.length === 0 || path.length > 0xffff) throw new DaemonError("remote path is empty or too long");
  for (const arg of args) {
    if (/[\r\n]/.test(arg)) throw new DaemonError("an argument cannot contain a line break");
    if (arg === "") throw new DaemonError("an argument cannot be empty");
  }
  const block = Buffer.from(args.map((arg) => arg + "\n").join(""), "utf8");
  if (block.length > MAX_JOB_ARGS) throw new DaemonError("the arguments add up to more than 1 MiB");
  const pathLen = Buffer.alloc(2);
  pathLen.writeUInt16BE(path.length, 0);
  return [u32(timeoutMs), pathLen, path, block];
}

/** Run an ELF stored on the console, with arguments. timeoutMs 0 = no limit. */
export async function runStoredElf(
  ep: Endpoint,
  remotePath: string,
  args: string[],
  timeoutMs: number,
): Promise<JobResult> {
  const payload = storedElfPayload(remotePath, args, timeoutMs);
  return parseResult(expect(await request(ep, MSG.EXEC_FILE, payload, replyTimeout(timeoutMs)), MSG.RESULT));
}

/** Write a file on the console. Returns the daemon's confirmation line. */
export async function upload(ep: Endpoint, remotePath: string, data: Buffer): Promise<string> {
  const path = Buffer.from(remotePath, "utf8");
  if (path.length === 0 || path.length > 0xffff) throw new DaemonError("remote path is empty or too long");
  const pathLen = Buffer.alloc(2);
  pathLen.writeUInt16BE(path.length, 0);
  const reply = await request(ep, MSG.UPLOAD, [pathLen, path, data], TRANSFER_TIMEOUT_MS);
  return parseResult(expect(reply, MSG.RESULT)).output.toString("utf8").trim();
}

/** Read a file from the console. */
export async function download(ep: Endpoint, remotePath: string): Promise<Buffer> {
  const path = Buffer.from(remotePath, "utf8");
  if (path.length === 0 || path.length > 0xffff) throw new DaemonError("remote path is empty or too long");
  const pathLen = Buffer.alloc(2);
  pathLen.writeUInt16BE(path.length, 0);
  return expect(await request(ep, MSG.DOWNLOAD, [pathLen, path], TRANSFER_TIMEOUT_MS), MSG.FILE);
}

/** A job whose output is delivered while it runs. */
export interface StreamingJob {
  /** The job's result. Its `output` is only what `onOutput` did not get. */
  done: Promise<JobResult>;
  /** Close the connection, which makes the daemon stop the job. */
  cancel(): void;
}

/**
 * Send one of the _STREAM requests: every part of the job's output goes to
 * `onOutput` as it arrives.
 */
function stream(
  ep: Endpoint,
  type: number,
  payload: Buffer[],
  replyTimeoutMs: number,
  onOutput: (part: Buffer) => void,
): StreamingJob {
  let cancel = () => {};
  const done = new Promise<JobResult>((resolve, reject) => {
    const where = `${ep.host}:${ep.port}`;
    const socket = net.connect({ host: ep.host, port: ep.port });
    let pending: Buffer = Buffer.alloc(0);
    let settled = false;

    const finish = (err: Error | null, result?: JobResult) => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      socket.destroy();
      if (err) reject(err);
      else resolve(result!);
    };
    cancel = () => finish(new ConnectionError("the job was stopped"));

    let timer = setTimeout(() => {
      finish(
        new ConnectionError(
          `cannot reach the PS5 daemon at ${where} (no answer in ${CONNECT_TIMEOUT_MS / 1000} s). ` +
            `Is the console on and the daemon deployed?`,
        ),
      );
    }, CONNECT_TIMEOUT_MS);

    socket.once("connect", () => {
      clearTimeout(timer);
      if (replyTimeoutMs > 0) {
        timer = setTimeout(() => {
          finish(new ConnectionError(`the PS5 daemon at ${where} did not finish the job within ${replyTimeoutMs / 1000} s`));
        }, replyTimeoutMs);
      }
      const header = Buffer.alloc(5);
      header.writeUInt32BE(
        payload.reduce((n, b) => n + b.length, 1),
        0,
      );
      header.writeUInt8(type, 4);
      socket.write(Buffer.concat([header, ...payload]));
    });

    socket.on("data", (chunk: Buffer) => {
      pending = pending.length ? Buffer.concat([pending, chunk]) : chunk;
      while (!settled && pending.length >= 5) {
        const length = pending.readUInt32BE(0);
        if (length < 1) {
          finish(new ConnectionError(`malformed reply from ${where}`));
          return;
        }
        if (pending.length < 4 + length) return;
        const kind = pending.readUInt8(4);
        const body = pending.subarray(5, 4 + length);
        pending = pending.subarray(4 + length);
        if (kind === MSG.OUTPUT) {
          onOutput(Buffer.from(body));
          continue;
        }
        try {
          finish(null, parseResult(expect({ type: kind, body }, MSG.RESULT)));
        } catch (err) {
          finish(err as Error);
        }
      }
    });

    socket.on("error", (err: NodeJS.ErrnoException) => {
      const failed = new ConnectionError(`connection to the PS5 daemon at ${where} failed: ${err.message}.`);
      failed.refused = err.code === "ECONNREFUSED";
      finish(failed);
    });

    socket.on("close", () => {
      finish(new ConnectionError(`the PS5 daemon at ${where} closed the connection before the job ended`));
    });
  });
  return { done, cancel: () => cancel() };
}

/** Like runScript, with the output delivered while the script runs. */
export function startScript(
  ep: Endpoint,
  source: string,
  timeoutMs: number,
  memoryMb: number,
  onOutput: (part: Buffer) => void,
): StreamingJob {
  const payload = [u32(timeoutMs), u32(memoryMb), Buffer.from(source, "utf8")];
  return stream(ep, MSG.SCRIPT_STREAM, payload, replyTimeout(timeoutMs), onOutput);
}

/** Like runElf, with the output delivered while the job runs. */
export function startElf(ep: Endpoint, elf: Buffer, timeoutMs: number, onOutput: (part: Buffer) => void): StreamingJob {
  return stream(ep, MSG.EXEC_STREAM, [u32(timeoutMs), elf], replyTimeout(timeoutMs), onOutput);
}

/** Like runStoredElf, with the output delivered while the job runs. */
export function startStoredElf(
  ep: Endpoint,
  remotePath: string,
  args: string[],
  timeoutMs: number,
  onOutput: (part: Buffer) => void,
): StreamingJob {
  const payload = storedElfPayload(remotePath, args, timeoutMs);
  return stream(ep, MSG.EXEC_FILE_STREAM, payload, replyTimeout(timeoutMs), onOutput);
}

/**
 * Send an ELF straight to the console's ELF loader, which starts it, and
 * return what came back on the connection in the first moments. This is what
 * `make deploy` does. Rejects with a ConnectionError (`refused` set when
 * nothing listens there).
 */
export function sendToLoader(ep: Endpoint, elf: Buffer, listenMs = 1_000): Promise<string> {
  return new Promise((resolve, reject) => {
    const where = `${ep.host}:${ep.port}`;
    const socket = net.connect({ host: ep.host, port: ep.port });
    const chunks: Buffer[] = [];
    let settled = false;
    const finish = (err: Error | null) => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      socket.destroy();
      if (err) reject(err);
      else resolve(Buffer.concat(chunks).toString("utf8"));
    };
    let timer = setTimeout(
      () => finish(new ConnectionError(`the ELF loader at ${where} did not answer in ${CONNECT_TIMEOUT_MS / 1000} s`)),
      CONNECT_TIMEOUT_MS,
    );
    socket.once("connect", () => {
      clearTimeout(timer);
      // The program's output comes back on this connection for as long as
      // it keeps its stdout; a daemon keeps it, so do not wait for the end.
      socket.end(elf, () => {
        timer = setTimeout(() => finish(null), listenMs);
      });
    });
    socket.on("data", (chunk: Buffer) => chunks.push(chunk));
    socket.on("error", (err: NodeJS.ErrnoException) => {
      const failed = new ConnectionError(`connection to the ELF loader at ${where} failed: ${err.message}`);
      failed.refused = err.code === "ECONNREFUSED";
      finish(failed);
    });
    socket.on("close", () => finish(null));
  });
}
