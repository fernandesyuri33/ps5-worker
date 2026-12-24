#!/usr/bin/env node
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Yuri Fernandes

/**
 * MCP server that lets an agent use the PS5 as a compute worker.
 * It talks to the job daemon on the console (see daemon/) over TCP.
 *
 * Configuration:
 *   PS5_HOST         console address                         (required)
 *   PS5D_PORT        daemon port                             (default 9078)
 *   PS5_PORT         port of the console's ELF loader        (default 9021)
 *   PS5D_ELF         daemon build to send to the console     (default ../daemon/daemon.elf)
 *   PS5_AUTO_DEPLOY  0: never send the daemon to the console (default 1)
 * Both are read from the environment or, failing that, from the .env file at
 * the repository root (see .env.example). The console's address is local
 * configuration and is never hard-coded.
 */

import { mkdir, readFile, writeFile } from "node:fs/promises";
import path from "node:path";
import { fileURLToPath } from "node:url";

import { McpServer } from "@modelcontextprotocol/sdk/server/mcp.js";
import { StdioServerTransport } from "@modelcontextprotocol/sdk/server/stdio.js";
import { z } from "zod";

import {
  ConnectionError,
  type Endpoint,
  type JobResult,
  download,
  getStatus,
  runElf,
  runScript,
  sendToLoader,
  upload,
} from "./protocol.js";

try {
  // Variables already in the environment win over the file.
  process.loadEnvFile(fileURLToPath(new URL("../../.env", import.meta.url)));
} catch {
  // No .env: the environment alone decides.
}

/** Where the daemon is. Throws when the console's address is not configured. */
function endpoint(): Endpoint {
  const host = process.env.PS5_HOST;
  if (!host) {
    throw new Error(
      "The console's address is not configured: set PS5_HOST, or copy .env.example to .env at the repository root and edit it.",
    );
  }
  return { host, port: Number(process.env.PS5D_PORT || 9078) };
}

/**
 * The daemon does not survive a restart of the console, and nothing on the
 * console starts it. So when the console answers but the daemon's port does
 * not, send the daemon to the ELF loader, as `make deploy` does, and carry
 * on. Calls that find the daemon missing at the same moment share one
 * deploy.
 */
const DEPLOY_WAIT_MS = 15_000;
let deploying: Promise<string> | null = null;

async function deployDaemon(ep: Endpoint): Promise<string> {
  const elfPath = process.env.PS5D_ELF || fileURLToPath(new URL("../../daemon/daemon.elf", import.meta.url));
  const loader = { host: ep.host, port: Number(process.env.PS5_PORT || 9021) };
  const missing = `The daemon is not running on the console (nothing listens on ${ep.host}:${ep.port})`;

  const elf = await readFile(elfPath).catch(() => {
    throw new Error(
      `${missing}, and there is no daemon build to send: ${elfPath} does not exist. Build it (cd daemon && make) or set PS5D_ELF.`,
    );
  });
  const said = await sendToLoader(loader, elf).catch((err: Error) => {
    throw new Error(
      err instanceof ConnectionError && err.refused
        ? `${missing}, and neither is the ELF loader on port ${loader.port}. The console is on, but the jailbreak with its ELF loader has to be started before the PS5 can take jobs.`
        : `${missing}, and sending it failed: ${err.message}`,
    );
  });
  for (const deadline = Date.now() + DEPLOY_WAIT_MS; ; ) {
    try {
      const st = await getStatus(ep);
      return `note: the daemon was not running on the console, so ps5d ${st.version} was sent to its ELF loader and started.`;
    } catch (err) {
      if (!(err instanceof ConnectionError) || Date.now() >= deadline) {
        throw new Error(
          `${missing}. It was sent to the ELF loader on port ${loader.port} but did not start within ${DEPLOY_WAIT_MS / 1000} s.` +
            (said.trim() ? ` The loader answered: ${said.trim().slice(0, 500)}` : ""),
        );
      }
      await new Promise((r) => setTimeout(r, 250));
    }
  }
}

/**
 * Run `body` against the daemon, starting the daemon first if it is not
 * there. A request that was refused never reached a daemon, so sending it
 * again cannot run a job twice.
 */
async function withDaemon(body: (ep: Endpoint) => Promise<ToolResult>): Promise<ToolResult> {
  const ep = endpoint();
  try {
    return await body(ep);
  } catch (err) {
    if (!(err instanceof ConnectionError && err.refused) || process.env.PS5_AUTO_DEPLOY === "0") throw err;
  }
  deploying ??= deployDaemon(ep).finally(() => (deploying = null));
  const note = await deploying;
  const res = await body(ep);
  return { ...res, content: [...res.content, { type: "text", text: "\n" + note }] };
}

const DEFAULT_TIMEOUT_S = 60;
const MAX_TIMEOUT_S = 6 * 60 * 60;
/** Largest file that ps5_download hands back as text instead of saving it. */
const MAX_INLINE_BYTES = 256 * 1024;

type ToolResult = { content: { type: "text"; text: string }[]; isError?: boolean };

const text = (s: string): ToolResult => ({ content: [{ type: "text", text: s }] });
const failure = (s: string): ToolResult => ({ content: [{ type: "text", text: s }], isError: true });

/** Run a tool body, turning any failure into an error result the agent can read. */
async function guarded(body: () => Promise<ToolResult>): Promise<ToolResult> {
  try {
    return await body();
  } catch (err) {
    return failure(err instanceof Error ? err.message : String(err));
  }
}

function formatJob(result: JobResult, timeoutS: number): string {
  const lines: string[] = [];
  lines.push(
    result.exitCode === null
      ? "exit code: unknown (the daemon could not tell which process the job was)"
      : `exit code: ${result.exitCode}`,
  );
  if (result.timedOut) {
    lines.push(
      result.stillRunning
        ? `timed out after ${timeoutS} s and could not be stopped: the job may still be running on the console; the output below is partial`
        : `timed out after ${timeoutS} s; the output below is partial`,
    );
  }
  if (result.truncated) lines.push("output was cut at the daemon's 8 MiB limit");
  const output = result.output.toString("utf8");
  lines.push(output.length ? "--- output ---" : "(no output)");
  return output.length ? lines.join("\n") + "\n" + output : lines.join("\n");
}

const gib = (bytes: number | null) => (bytes === null ? "unknown" : `${(bytes / 2 ** 30).toFixed(2)} GiB`);
const orUnknown = (v: number | null, unit: string) => (v === null ? "unknown" : `${v}${unit}`);

const server = new McpServer({ name: "ps5-worker", version: "0.6.0" });

server.registerTool(
  "ps5_run",
  {
    title: "Run a job on the PS5",
    description: [
      "Run a job on the PS5 (8 cores / 16 threads, x86-64) and return what it printed.",
      "Give exactly one of `script` or `elf_path`.",
      "",
      "`script`: JavaScript source, run by QuickJS (ES2023) inside the daemon. Each call gets a fresh,",
      "isolated runtime; nothing persists between calls except files. Available to the script:",
      "  print(...) / console.log(...)   append a line to the output (objects are shown as JSON)",
      "  ps5.dataDir                     '/data/', the only directory scripts can touch",
      "  ps5.readFile(path)              file contents as a string",
      "  ps5.readFileBytes(path)         file contents as a Uint8Array",
      "  ps5.writeFile(path, data)       data: string, ArrayBuffer or typed array",
      "Output is kept up to 8 MiB. For a larger or binary result, write a file and fetch it with",
      "ps5_download.",
      "Top-level await works. There are no timers (setTimeout), no network, no imports and no",
      "Node.js APIs. A script is single-threaded; to use more cores, call this tool several times in",
      "parallel (up to 16 jobs at once). The console's cores are not alike: only a few jobs at a time",
      "get full-speed cores (ps5_status says how many), and the jobs beyond that still add throughput",
      "but may each run several times slower. Exit code 0 = finished, 1 = uncaught error (shown in",
      "the output), 124 = timed out.",
      "",
      "`elf_path`: path on this PC of an ELF built with ps5-payload-sdk. It runs as its own process",
      "on the console, at native speed and with no sandbox. Its exit code is the program's own, or",
      "128 + N if signal N ended it, or 124 if it timed out; a job that times out is killed. A native",
      "job has 5 CPUs. Long jobs that keep all of them busy do not take turns: one of them, and the",
      "scripts running on those CPUs, may wait until another ends. Short jobs get in ahead of long",
      "ones. Prefer `script` unless native code is needed.",
    ].join("\n"),
    inputSchema: {
      script: z.string().optional().describe("JavaScript source to run"),
      elf_path: z.string().optional().describe("Path on this PC of a PS5 ELF payload to run"),
      timeout_seconds: z
        .number()
        .positive()
        .max(MAX_TIMEOUT_S)
        .optional()
        .describe(`Stop waiting after this many seconds (default ${DEFAULT_TIMEOUT_S})`),
      memory_mb: z
        .number()
        .int()
        .positive()
        .max(4096)
        .optional()
        .describe("Memory limit for a script, in MiB (default 1024, max 4096)"),
    },
  },
  ({ script, elf_path, timeout_seconds, memory_mb }) =>
    guarded(async () => {
      if ((script === undefined) === (elf_path === undefined)) {
        return failure("Give exactly one of `script` or `elf_path`.");
      }
      const timeoutS = timeout_seconds ?? DEFAULT_TIMEOUT_S;
      const timeoutMs = Math.round(timeoutS * 1000);

      if (script !== undefined) {
        return withDaemon(async (ep) =>
          text(formatJob(await runScript(ep, script, timeoutMs, memory_mb ?? 0), timeoutS)),
        );
      }
      const elf = await readFile(elf_path!).catch((err: Error) => {
        throw new Error(`cannot read ${elf_path}: ${err.message}`);
      });
      return withDaemon(async (ep) => text(formatJob(await runElf(ep, elf, timeoutMs), timeoutS)));
    }),
);

server.registerTool(
  "ps5_upload",
  {
    title: "Upload a file to the PS5",
    description: [
      "Write a file on the PS5 so that jobs can read it (scripts via ps5.readFile).",
      "Give exactly one of `local_path` (a file on this PC) or `content` (text to write).",
      "`remote_path` must be an absolute path inside /data/, for example /data/ps5-worker/input.json.",
      "Missing directories are created and an existing file is replaced.",
    ].join("\n"),
    inputSchema: {
      remote_path: z.string().describe("Destination on the PS5, inside /data/"),
      local_path: z.string().optional().describe("Path on this PC of the file to send"),
      content: z.string().optional().describe("Text to write, as UTF-8"),
    },
  },
  ({ remote_path, local_path, content }) =>
    guarded(async () => {
      if ((local_path === undefined) === (content === undefined)) {
        return failure("Give exactly one of `local_path` or `content`.");
      }
      const data =
        content !== undefined
          ? Buffer.from(content, "utf8")
          : await readFile(local_path!).catch((err: Error) => {
              throw new Error(`cannot read ${local_path}: ${err.message}`);
            });
      return withDaemon(async (ep) => text(await upload(ep, remote_path, data)));
    }),
);

server.registerTool(
  "ps5_download",
  {
    title: "Download a file from the PS5",
    description: [
      "Read a file from the PS5, for example one that a job wrote with ps5.writeFile.",
      "With `local_path` the file is saved on this PC, byte for byte; missing directories are created and an existing file is replaced.",
      `Without it the content comes back as text, which works for UTF-8 files of up to ${MAX_INLINE_BYTES / 1024} KiB.`,
      "`remote_path` must be an absolute path inside /data/. One download carries at most 512 MiB.",
    ].join("\n"),
    inputSchema: {
      remote_path: z.string().describe("File on the PS5, inside /data/"),
      local_path: z.string().optional().describe("Where to save the file on this PC"),
    },
  },
  ({ remote_path, local_path }) =>
    guarded(() =>
      withDaemon(async (ep) => {
        const data = await download(ep, remote_path);
        if (local_path !== undefined) {
          try {
            await mkdir(path.dirname(path.resolve(local_path)), { recursive: true });
            await writeFile(local_path, data);
          } catch (err) {
            throw new Error(`cannot write ${local_path}: ${(err as Error).message}`);
          }
          return text(`saved ${data.length} bytes to ${local_path}`);
        }
        if (data.length > MAX_INLINE_BYTES) {
          return failure(
            `${remote_path} has ${data.length} bytes, too many to return as text. Give \`local_path\` to save it on this PC.`,
          );
        }
        try {
          return text(new TextDecoder("utf-8", { fatal: true }).decode(data));
        } catch {
          return failure(
            `${remote_path} (${data.length} bytes) is not UTF-8 text. Give \`local_path\` to save it on this PC.`,
          );
        }
      }),
    ),
);

server.registerTool(
  "ps5_status",
  {
    title: "PS5 status",
    description:
      "Report whether the PS5 worker is reachable, its temperatures, free memory and how many jobs are running. " +
      "Use it to check the console is available before sending work. " +
      "If the console is on with its ELF loader running but the worker's daemon is not, this and the other tools start the daemon first and say so.",
    inputSchema: {},
  },
  () =>
    guarded(() =>
      withDaemon(async (ep) => {
        const st = await getStatus(ep);
        return text(
          [
            `daemon: ps5d ${st.version} at ${ep.host}:${ep.port}, up ${st.uptime_s} s`,
            `script engine: QuickJS ${st.quickjs}`,
            `cpu: ${orUnknown(st.ncpu, " threads")} (${orUnknown(st.ncpu_usable, "")} usable by jobs), ${orUnknown(st.cpu_freq_mhz, " MHz")}`,
            ...(st.fast_slots === null
              ? []
              : [
                  `full-speed job slots: ${st.fast_slots} (${st.fast_slots_busy ?? 0} busy); script jobs beyond that run on whatever core is free, often a slower one`,
                ]),
            `temperature: cpu ${orUnknown(st.cpu_temp_c, " °C")}, soc ${orUnknown(st.soc_temp_c, " °C")}`,
            `memory available to jobs: ${gib(st.mem_free)} of ${gib(st.mem_total)}`,
            `jobs: ${st.jobs_active} running, ${st.jobs_total} since the daemon started`,
          ].join("\n"),
        );
      }),
    ),
);

await server.connect(new StdioServerTransport());
