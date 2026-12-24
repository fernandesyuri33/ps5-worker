# Roadmap — ps5-worker

What is built, what is next, and what still needs a console switched on.
Last updated 2026-12-24.

## Goal

AI agents on the PC send work to the PS5 over the LAN and get the result
back as a normal tool call.

```
agent ──MCP──► mcp-server (PC, TypeScript) ──TCP 9078──► ps5d (PS5, C)
                                                          ├─ JS jobs: QuickJS inside the daemon
                                                          └─ ELF jobs: handed to the ELF loader on 127.0.0.1:9021
```

## Phases at a glance

| Phase | What | State |
|---|---|---|
| 0 | Probes: what the console lets a payload do | Done |
| 1 | Job daemon: ELF jobs, upload, status | Done, **validated on the console** |
| 2 | JavaScript jobs (QuickJS inside the daemon) | Done on the PC, **not yet run on the console** |
| 3 | MCP server: `ps5_run`, `ps5_upload`, `ps5_status` | Done on the PC, **not yet run against the console** |
| 4 | Console validation of phases 2 and 3 | **Next.** One command, needs the console on |
| 5 | Practical for daily use: get files back, control ELF jobs, autostart | Not started; one probe ready |
| 6 | Real compute: native-speed jobs | Not started |

Phases 0 to 3 are the original scope of the project. Phase 4 is what stands
between the current state and agents actually using the console. Phases 5
and 6 are what turns a working pipeline into something worth using; details
are under "Phases" below.

## What it does once phase 4 passes

An agent gets a tool that runs JavaScript on the PS5 and returns what the
script printed. It is an isolated compute sandbox, not a general-purpose
computer.

Works:
- **Running agent-written code away from the PC.** A script has no network
  and sees only `/data/` on the console.
- **Pure computation, in parallel.** Each job is single-threaded; an agent
  can run up to 16 at once, each with up to 4 GiB (1 GiB by default).
- **Processing files.** Upload data with `ps5_upload`, read it in a script,
  print the result.
- **Native code.** An ELF built on the PC with ps5-payload-sdk runs at full
  speed, with the ELF limits listed under "Decisions taken".

Does not work:
- No network, `npm` packages, imports, Node.js APIs or timers in scripts.
  Ordinary Node programs do not run. Neither does Python.
- Results come back only as printed output, capped at 8 MiB. There is no
  tool to fetch a file from the console (phase 5).
- No GPU.

Speed, honestly: QuickJS is an interpreter with no JIT, typically tens of
times slower than Node on numeric loops. For reference, a 30-million-
iteration `Math.sqrt` loop took about 2.9 s under QuickJS on the PC (while
the PC was busy with other work); the console figure is printed by
`make console-test`. Expect a JavaScript job on the PS5 to be slower than
the same code under Node on the PC. What phases 0 to 4 buy is isolation,
parallelism and keeping the PC free. Raw compute is phase 6.

## Next session with the console on

1. Switch the PS5 on, run the jailbreak, make sure the ELF loader listens
   on port 9021.
2. Run everything that is pending, in one command:

   ```bash
   cd daemon && make console-test
   ```

   It deploys the daemon (replacing a running one), builds the probes and
   runs `test_console.py`. Expect `all passed`. What it covers that has
   never run on the console:
   - JavaScript jobs: output, UTF-8, dates, errors, top-level await
   - script timeout, memory limit, a 512 MiB allocation, deep recursion
   - script file access under `/data/`, reading an uploaded file
   - 8 scripts in parallel (prints the speed-up, i.e. whether the cores
     are really used)
   - 8 MiB output cap, stopping a script by closing the connection
   - ELF job timeout
   - probe 6 output (job control, input for phase 5)
3. Try it from an agent. `.mcp.json` registers the server for Claude Code
   sessions started in this repository (it asks for approval once). Then
   ask the agent to call `ps5_status` and to run something with `ps5_run`.
   For another agent host, see "Registering the MCP server" below.

If a console test fails, the daemon log is at `/data/ps5-worker/daemon.log`
on the console; the last test prints its tail. If the daemon died, the
tests after that point report "lost the daemon": redeploy with
`make deploy` and look at which test was running.

Risks that only the console can settle, most likely first:
- **Worker stack size.** QuickJS assumes 1 MiB of stack; the daemon asks
  for 4 MiB threads. If the console ignores that request, deep recursion
  in a script would crash the daemon instead of raising `RangeError`. The
  recursion test runs near the end for this reason.
- **QuickJS on the console's libc.** It compiles and links; `Date`,
  `performance.now()` and large allocations are exercised by the tests.
- **CPU scaling.** The console idles at 800 MHz; whether it clocks up
  under load, and how 8 parallel jobs scale, is measured by the tests.

## Decisions taken

1. **ELF jobs go through the loader that already runs on the console.**
   The daemon does not load ELFs itself; it connects to `127.0.0.1:9021`,
   sends the ELF and relays the output. Consequences, all inherent to the
   loader: no exit code, stdout and stderr arrive interleaved, and a job
   that times out keeps running on the console (the daemon only stops
   waiting for it). Phase 5 addresses the exit code and the runaway job.
2. **Scripts run inside the daemon, not as a separate ELF.** The first
   design had a standalone interpreter ELF in `/data/`. Embedding QuickJS in
   the daemon instead gives what the loader path cannot: a real exit code,
   a timeout that actually stops the script, a memory cap, and clean output
   capture. The cost is no process isolation: a crash inside the
   interpreter takes the daemon down (redeploy to recover).
3. **JavaScript (QuickJS-ng 0.19.0) rather than Lua.** Agents write JS more
   reliably, and the MCP side is already TypeScript.
4. **Scripts get a deliberately small API**: `print`/`console.log`, and
   `ps5.readFile`, `ps5.readFileBytes`, `ps5.writeFile` confined to
   `/data/`. No timers, network or imports. Each job gets a fresh runtime.
5. **Status reports the flexible memory budget, and no load average.** The
   console exposes neither system memory nor load (probe 5). `jobs_active`
   is the load indicator.
6. **Uploads and script file access are confined to `/data/`.** This guards
   against mistakes; it is not a security boundary, since ELF jobs run with
   full privileges.
7. **No authentication.** Anyone on the LAN who can reach port 9078 can run
   code on the console, exactly as with the loader on 9021. Acceptable on a
   home network; revisit before exposing the port anywhere else.

## Phases

### Phase 0 — Probes (`probes/`) — done

- [x] Probes 1 to 4: system info, RWX memory, threads and TCP, filesystem
- [x] Probe 5: which load and memory figures a payload can read
- Results: `probes/RESULTS.md`

### Phase 1 — Job daemon (`daemon/`) — done, validated on the console

- [x] Wire protocol (`daemon/protocol.h`)
- [x] exec / upload / status / shutdown, one thread per connection
- [x] A new deploy replaces the running instance
- [x] Native build (`make host`) and test suite (`make test`, 58 checks)
- [x] CLI client (`daemon/ps5ctl.py`)
- [x] Validated on the PS5: status, exec, upload, path rejection, redeploy

### Phase 2 — Script jobs (QuickJS in the daemon) — done on the PC

- [x] QuickJS-ng 0.19.0 vendored under `vendor/quickjs/` (unmodified)
- [x] `PS5D_SCRIPT` message: run JS with a timeout and a memory cap
- [x] Script API: `console.log`/`print`, `ps5.readFile`, `ps5.readFileBytes`, `ps5.writeFile`
- [x] Tests on the PC against the native build
- [x] Cross-compiles and links for the PS5

### Phase 3 — MCP server (`mcp-server/`) — done on the PC

- [x] TCP client for the wire protocol (`src/protocol.ts`)
- [x] Tools: `ps5_run` (JS source or local ELF), `ps5_upload`, `ps5_status`
- [x] End-to-end tests on the PC: MCP client → server → native daemon (`npm test`, 17 tests)
- [x] Registration for Claude Code (`.mcp.json`)

### Phase 4 — Console validation — next, needs the console on

Steps are in "Next session with the console on" above.

- [ ] `make console-test` passes (script jobs on the real hardware)
- [ ] An agent calls `ps5_status` and `ps5_run` through the MCP server
- [ ] Record the measured figures (single-job time, 8-job speed-up, CPU
      frequency under load) and the probe 6 output in `probes/RESULTS.md`
- [ ] Fix whatever the console disagrees with; the likely candidates are
      listed under "Risks that only the console can settle"

Done when an agent can run a script on the console and the daemon survives
the whole test run.

### Phase 5 — Practical for daily use — not started

In suggested order:

1. **Get files back: `ps5_download`.** Results larger than 8 MiB, or binary
   ones, currently have no way home. Small: one more message type in the
   daemon, one more tool. Needs no new knowledge of the console.
2. **Control ELF jobs: kill on timeout, report the exit code.** Today a
   runaway ELF job can only be stopped by restarting the console. Needs
   the job's pid. Idea, unverified: an ELF job is a new child of the
   loader, and the loader is also the daemon's parent, so the job can be
   found in the process list, watched with kqueue `EVFILT_PROC` for its
   exit status, and killed on timeout. Probe 6 (`probes/p6_jobctl.c`)
   checks each assumption and runs as part of phase 4. Implement only if
   the probe says all three work.
3. **Start the daemon automatically.** Today it is sent by hand after each
   jailbreak. Depends on what the jailbreak offers for autoload; to be
   looked at with the console on.
4. **Streaming output for long jobs.** Today output arrives when the job
   ends, so a long job looks dead until it finishes.
5. **More script API**, only if agents ask for it: directory listing,
   timers.

### Phase 6 — Real compute — not started

The goal is jobs that run at native speed, so that sending work to the
console is faster than running it on the PC. Candidates, cheapest first;
pick after phase 4 shows how the console performs:

- **C jobs.** The agent sends C source; the MCP server compiles it on the
  PC with the SDK already in `vendor/` and runs the ELF through the
  existing exec path. No new runtime on the console. It leans on ELF job
  control from phase 5, because agent-written native code will sometimes
  hang, and it has no sandbox: the code runs with the daemon's privileges.
- **A WebAssembly runtime in the daemon.** Keeps the sandbox, timeout and
  memory cap that scripts have today, and agents can target it from C or
  Rust. An interpreter-only runtime gains little over QuickJS; the gain
  comes from one with a JIT or ahead-of-time compiler.
- **A JIT runtime (LuaJIT or a JS engine with a JIT).** RWX memory is
  confirmed (probe 2), so it is feasible; porting effort is the unknown.

## Related projects

Looked up on 2026-12-24 from their READMEs; none was tried here.

- **[ps5upload](https://github.com/phantomptr/ps5upload)** — file transfer
  and console management with an MCP server of 120+ tools, including
  `shell_run` (run a command on the console) and `payloads_send`. Its
  README lists it as tested on firmware 5.10, 9.60 and 13.60, with 14.00
  to 14.22 not yet tested. Worth a look before building phase 5's file
  download, since it already moves files both ways.
- **[Gl0ttis/ps5-mcp](https://github.com/Gl0ttis/ps5-mcp)** — a payload
  that is itself an MCP server on the console. Its `elf_run` starts an ELF
  through the loader on `127.0.0.1:9021` and returns what it printed, the
  same technique as our exec path. It also lists `list_processes` and
  `kill_process`, which suggests a payload can list and kill processes
  (tested by its author on 13.20) — relevant to phase 5's ELF job control.
- **Screen-and-controller servers** ([PS5_DevLoop](https://github.com/EpicKitten/PS5_DevLoop),
  [leolobato/ps5-mcp](https://github.com/leolobato/ps5-mcp)) — let an agent
  see the screen and press buttons. A different goal from ours.

What the search did not turn up: a script runtime on the console (QuickJS,
Lua, Python) or the console used as a compute worker with sandboxed jobs,
timeouts, memory limits and exit codes. That part appears to be new, with
the caveat that a search not finding something does not prove it does not
exist.

## Day-to-day commands

```bash
# daemon
cd daemon
make                  # daemon.elf for the PS5
make host             # ps5d-host for the PC
make test             # protocol and script tests on the PC
make deploy           # send daemon.elf to the loader (replaces a running daemon)
make console-test     # deploy, then run the tests that need the console

./ps5ctl.py status
./ps5ctl.py script -e 'print(1 + 1)' --timeout 10
./ps5ctl.py script job.js --timeout 60 --memory 2048
./ps5ctl.py exec ../probes/p1_info.elf --timeout 20
./ps5ctl.py upload local.bin /data/ps5-worker/local.bin
./ps5ctl.py shutdown

# MCP server
cd mcp-server
npm install && npm run build
npm test              # needs daemon/ps5d-host (make host)
```

## Registering the MCP server

The server is a stdio MCP server: `node mcp-server/dist/index.js`. It reads
the console's address from `PS5_HOST` and the daemon port from `PS5D_PORT`
(default `9078`). Both come from the environment or, failing that, from the
`.env` file at the repository root (see `.env.example`).

- **Claude Code, in this repository:** already set up by `.mcp.json`.
- **Claude Code, everywhere:**
  `claude mcp add --scope user ps5 -- node "$PWD/mcp-server/dist/index.js"` (run from the repository root)
- **Any other MCP host:** add a stdio server with command `node` and the
  absolute path of `mcp-server/dist/index.js` as its argument.
