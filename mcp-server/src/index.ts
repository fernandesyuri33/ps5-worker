#!/usr/bin/env node
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Yuri Fernandes

/**
 * MCP server that lets an agent use the PS5 as a compute worker.
 * It talks to the job daemon on the console (see daemon/) over TCP.
 *
 * Configuration:
 *   PS5_HOST   console address   (required)
 *   PS5D_PORT  daemon port       (default 9078)
 * Both are read from the environment or, failing that, from the .env file at
 * the repository root (see .env.example). The console's address is local
 * configuration and is never hard-coded.
 */

import { readFile } from "node:fs/promises";
import { fileURLToPath } from "node:url";

import { McpServer } from "@modelcontextprotocol/sdk/server/mcp.js";
import { StdioServerTransport } from "@modelcontextprotocol/sdk/server/stdio.js";
import { z } from "zod";

import { type Endpoint, type JobResult, getStatus, runElf, runScript, upload } from "./protocol.js";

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

const DEFAULT_TIMEOUT_S = 60;
const MAX_TIMEOUT_S = 6 * 60 * 60;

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

const server = new McpServer({ name: "ps5-worker", version: "0.4.0" });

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
      "Top-level await works. There are no timers (setTimeout), no network, no imports and no",
      "Node.js APIs. A script is single-threaded; to use more cores, call this tool several times in",
      "parallel (up to 16 jobs at once). The console's cores are not alike: only a few jobs at a time",
      "get full-speed cores (ps5_status says how many), and the jobs beyond that still add throughput",
      "but may each run several times slower. Exit code 0 = finished, 1 = uncaught error (shown in",
      "the output), 124 = timed out.",
      "",
      "`elf_path`: path on this PC of an ELF built with ps5-payload-sdk. It runs as its own process",
      "on the console, at native speed and with no sandbox. Its exit code is the program's own, or",
      "128 + N if signal N ended it, or 124 if it timed out; a job that times out is killed. Prefer",
      "`script` unless native code is needed.",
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
        return text(formatJob(await runScript(endpoint(), script, timeoutMs, memory_mb ?? 0), timeoutS));
      }
      const elf = await readFile(elf_path!).catch((err: Error) => {
        throw new Error(`cannot read ${elf_path}: ${err.message}`);
      });
      return text(formatJob(await runElf(endpoint(), elf, timeoutMs), timeoutS));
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
      return text(await upload(endpoint(), remote_path, data));
    }),
);

server.registerTool(
  "ps5_status",
  {
    title: "PS5 status",
    description:
      "Report whether the PS5 worker is reachable, its temperatures, free memory and how many jobs are running. " +
      "Use it to check the console is available before sending work.",
    inputSchema: {},
  },
  () =>
    guarded(async () => {
      const ep = endpoint();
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
);

await server.connect(new StdioServerTransport());
