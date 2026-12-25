# ps5-worker

A remote job runner: a TCP daemon in C that runs on a jailbroken PS5
(`daemon/`) and an MCP server in TypeScript that runs on the PC
(`mcp-server/`). Agents call the MCP tools; the server sends jobs to the
daemon; the daemon runs them and returns the output.

Read `README.md` for the overview and `ROADMAP.md` before starting work: it
has the state of each phase, the design decisions and their reasons, and
what is pending.

## Layout

- `daemon/` — `main.c` (server, ELF jobs, file transfer, status), `script.c`
  (JavaScript jobs, embedded QuickJS), `protocol.h` (wire protocol),
  `ps5ctl.py` (CLI client), `test_host.py`, `test_console.py`
- `mcp-server/` — `src/protocol.ts` (protocol client), `src/index.ts`
  (tools), `test/`
- `app/` — "PS5 Worker", a homebrew application that runs one Node.js job
  at a time on port 9079. Built from a Node tree compiled with the
  ps5-node-port repository; `app/README.md` has the build, the protocol
  and what an application may not do. `app/src/demo_renderer.*`,
  `app/src/title-crt.cpp` and `app/title.ld` come from a template: keep
  their headers
- `probes/` — payloads that check what the console allows (`p*.c`);
  findings go in `probes/RESULTS.md`. Also the small test jobs that the
  console tests run (`job_*.c`)
- `vendor/quickjs/` — unmodified upstream QuickJS-ng; do not edit it
- `vendor/sdk-dl/` — ps5-payload-sdk, downloaded by `scripts/fetch-sdk.sh`,
  not in git

## Commands

- SDK, once: `scripts/fetch-sdk.sh`
- Daemon for the PS5: `cd daemon && make`
- Daemon for the PC: `cd daemon && make host`
- Daemon tests on the PC: `cd daemon && make test`
- MCP server: `cd mcp-server && npm install && npm run build`
- MCP server tests: `cd mcp-server && npm test` (needs `make host` first)
- Deploy to the console: `cd daemon && make deploy`
- Tests that need the console: `cd daemon && make console-test`
- The application: `app/template.sh` once, then
  `PS5_NODE_SRC=... app/build.sh`; its memory layer's test runs on the PC
  with `app/test/mem-test.sh`

## Configuration

The console's address is local configuration. It lives in `.env` at the
repository root (not committed; `.env.example` is the template) or in the
`PS5_HOST` environment variable. Never hard-code an address in source,
tests or documentation. The ELF loader listens on port 9021, the daemon
on 9078 and the application on 9079.

## Conventions

- `daemon/protocol.h` is the specification of the wire protocol. A protocol
  change is made there first, then in `daemon/main.c`,
  `mcp-server/src/protocol.ts` and `daemon/ps5ctl.py`.
- The daemon builds for the PS5 and for the PC from the same source. Keep
  console-only code under `#ifdef __PROSPERO__` so the PC build and its
  tests keep covering everything else.
- Every change in daemon behaviour gets a check in `daemon/test_host.py`.
  Behaviour that only the console can show gets a case in
  `daemon/test_console.py`.
- The console is not always switched on, and the daemon does not survive a
  restart: the MCP server deploys it again when a tool call finds it
  missing, `ps5ctl.py` does not. Check that the console is reachable
  before planning work that needs it, and keep console-only checks behind
  `make console-test` so they run in one go.
- The console is someone's own, and a crash costs them a storage check
  and a new jailbreak. An experiment that acts on the kernel repeatedly
  or on other processes (priorities, signals, affinity, memory) can crash
  it: one did, see "Busy ELF jobs" in `probes/RESULTS.md`. Say what the
  experiment does and get the owner's go-ahead before running one, and
  make such calls once, not in a loop.
- When a probe or a console test settles a question about the console,
  record it in `probes/RESULTS.md`.
- Update `ROADMAP.md` when the state of a phase changes or a design
  decision is made.
- New source files start with the SPDX header used by the existing ones
  (`GPL-3.0-or-later`).
- Code, comments and documentation are in English.

## Scope

This project builds on a console that is already jailbroken. It does not
include exploits or jailbreak development, and nothing related to piracy
(game dumps, package installers, license bypasses) belongs here.
