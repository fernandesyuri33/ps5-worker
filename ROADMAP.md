# Roadmap — ps5-worker

What is built, what is next, and what still needs a console switched on.
Last updated 2026-12-24.

**Phases 0 to 5 are done and validated on a console. The work now is
phase 7, Node.js on the console: Node 24 starts there and runs scripts,
and is not usable for real work yet.** The owner's reason: the PC that
runs the agents is loud, so whatever work can move to the console should,
and a long port is acceptable. The project was paused for a few hours on
2026-12-24 before that turned up; it is not paused now, the port just
comes first. Phase 6 stays not started. "After each console restart" has
the steps to get a console ready.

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
| 1 | Job daemon: ELF jobs, upload, status | Done, validated on the console |
| 2 | JavaScript jobs (QuickJS inside the daemon) | Done, validated on the console |
| 3 | MCP server: `ps5_run`, `ps5_job`, `ps5_upload`, `ps5_download`, `ps5_status` | Done, validated against the console |
| 4 | Console validation of phases 2 and 3 | Done on 2026-12-24 |
| 5 | Practical for daily use: get files back, control ELF jobs, autostart | Done; three questions about the console stay open |
| 6 | Real compute: native-speed jobs | Not started |
| 7 | Node.js on the console | Under way: Node 24 runs on the console from a stored binary, each job with its own arguments, with crypto, HTTPS and `Intl`; the TypeScript 5.9 compiler runs, vitest runs a real application's unit tests, and since 2026-12-25 the same Node runs as an application of its own (`app/`) in about the PC's time; daily use still open |

Phases 0 to 4 are the original scope of the project: agents can use the
console. Phases 5 and 6 are what turns a working pipeline into something
worth using; details are under "Phases" below.

## What it does today

An agent gets a tool that runs JavaScript on the PS5 and returns what the
script printed. It is an isolated compute sandbox, not a general-purpose
computer.

Works:
- **Running agent-written code away from the PC.** A script has no network
  and sees only `/data/` on the console.
- **Pure computation, in parallel.** Each job is single-threaded; an agent
  can run up to 16 at once, each with up to 4 GiB (1 GiB by default). The
  console's CPUs are not alike, so parallel jobs do not scale evenly: see
  the figures below.
- **Processing files.** Upload data with `ps5_upload`, read it in a script,
  print the result or write it to a file and fetch that with
  `ps5_download`.
- **Native code.** An ELF built on the PC with ps5-payload-sdk runs at full
  speed as its own process. Its exit code comes back, and it is killed if
  it runs past its timeout or its caller goes away.

Does not work:
- No network, `npm` packages, imports, Node.js APIs or timers in scripts.
  Ordinary Node programs do not run. Neither does Python.
- Printed output beyond 8 MiB per job is cut off; a larger result has to
  go through a file and `ps5_download`.
- No GPU.

Speed, honestly: QuickJS is an interpreter with no JIT, typically tens of
times slower than Node on numeric loops. Measured on the console (firmware
14.10, at the home screen), with a 30-million-iteration `Math.sqrt` loop as
the job:

| Jobs at once | Work done, against one job alone | Slowest job |
|---|---|---|
| 1 | 1 (3.3 to 4.2 s for the loop) | |
| 4 | 2.7 to 2.8 times | 0.65 to 0.68 of a job alone |
| 8 | 4.5 to 4.8 times | 0.53 to 0.54 |
| 16 | 7.2 to 7.4 times | 0.41 to 0.44 |

The same loop took about 2.9 s under QuickJS on the PC (while the PC was
busy with other work), so one JavaScript job on the PS5 is no faster than
on the PC and far slower than Node. What phases 0 to 4 buy is isolation,
parallelism and keeping the PC free. Raw compute is phase 6.

## After each console restart

The daemon does not survive a restart of the console (autostart is phase
5):

1. Switch the PS5 on, run the jailbreak, make sure the ELF loader listens
   on port 9021.
2. `cd daemon && make deploy`, or `make console-test` to deploy and run the
   38 console cases (about a minute; expect `all passed`).
3. `.mcp.json` registers the MCP server for Claude Code sessions started in
   this repository (it asks for approval once). For another agent host,
   see "Registering the MCP server" below.

If a console test fails, the daemon log is at `/data/ps5-worker/daemon.log`
on the console; the last test prints its tail. If the daemon died, the
tests after that point report "lost the daemon": redeploy with
`make deploy` and look at which test was running.

## Decisions taken

1. **ELF jobs go through the loader that already runs on the console.**
   The daemon does not load ELFs itself; it connects to `127.0.0.1:9021`,
   sends the ELF and relays the output; stdout and stderr arrive
   interleaved. The loader hands back no pid, so the daemon finds the job
   itself: it is the one new child of the loader, which is also the
   daemon's parent. With the pid the daemon watches the process for its
   exit code and kills it on timeout or when the client goes away. To make
   "the one new child" hold, the daemon starts ELF jobs one at a time (they
   then run concurrently). An ELF that someone else sends to the loader in
   that same moment makes two new children, and the daemon then takes
   neither: that job still runs and returns its output, but gets no exit
   code and cannot be stopped, as before 0.4.0. Not covered: if the
   daemon's own ELF fails to start in that same moment, the daemon would
   take the other one for its job.

   Everything that goes through the daemon is queued and cannot collide;
   the gap is only for ELFs sent straight to the loader's port, which the
   daemon neither sees nor controls. In this project that is `make deploy`
   alone. Telling the processes apart by their sockets is not possible on
   the console (probe 12). The way to close the gap for good is for the
   daemon to load ELFs itself, so that a job is its own child with a known
   pid; that means carrying an ELF loader, which is firmware-specific
   code, and is left for when native jobs become the main use (phase 6).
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
8. **The daemon leaves the loader's CPU set, and up to 4 script jobs at a
   time are kept on the loader's CPUs.** The loader confines a payload to
   5 of the 16 CPUs, which capped parallel jobs at about 3 times one job.
   Outside that set, 8 CPUs run at a quarter speed, the scheduler puts a
   lone thread on one of them, and the console refuses every affinity mask
   that is not inside the loader's five. So the daemon joins the root CPU
   set and hands out 4 "fast slots": a job holding one pins its thread to
   the loader's CPUs, the other jobs run wherever the scheduler puts them
   and take a slot when one is freed. Measurements and the choice of 4 are
   in `probes/RESULTS.md`. Consequences: jobs past the fourth may be
   several times slower each, and the daemon now competes for CPUs the
   loader meant to keep payloads away from, so heavy jobs may disturb a
   game running at the same time (not tested). ELF jobs are started by the
   loader and stay on its five CPUs.
9. **Jobs give way: priority 749, and for scripts a 1 ms sleep every 20 ms.**
   Threads on the console are FIFO, all at the same priority, so a busy
   job could keep the daemon's own threads waiting, and the daemon stopped
   accepting connections for as long as a job ran. Lowering the jobs'
   priority fixes that part. It is 749 and not the lowest because
   something on the console runs at 750 and would take half of each job's
   CPU; and since connections stall when that something gets no CPU at
   all, jobs also sleep briefly. The measurements behind each number are
   in `probes/RESULTS.md`. Cost: about 6% of a job's time. ELF jobs
   cannot be made to sleep, but since 0.6.0 the daemon moves each job
   process to 749 too, with one call that reaches all its threads, half a
   second after it starts. Once, and never in a loop: a build that
   changed a job's priority many times a second, to make jobs take turns,
   crashed the console. The half second lets a short job finish ahead of
   long ones. Cost: 4 to 5% of a busy job's work.
10. **The daemon repairs its own listening socket, and a new daemon kills
   leftover ones.** On the console the listening socket was seen to stop
   working with the process still alive (cause unknown, see
   `probes/RESULTS.md`). The accept loop now detects that and listens
   again. Ten seconds after it starts, a daemon also kills any other
   process named `ps5d.elf`: an instance that lost its socket cannot be
   asked to shut down over TCP.
11. **The MCP server starts the daemon when it is missing.** The daemon
   does not survive a restart of the console, and nothing on this console
   starts payloads by itself: no autoload list in `/data/` or on a USB
   drive, and the payloads that run from boot arrive one by one over
   minutes, which points to something outside sending them (probe 13).
   So the start is done from the PC: when the console refuses the
   daemon's port, the server sends `daemon/daemon.elf` to the ELF loader,
   as `make deploy` does, waits for the daemon to answer and repeats the
   call, adding a note to the result. A refused call never reached a
   daemon, so repeating it cannot run a job twice; calls that find the
   daemon missing at the same moment share one deploy. The jailbreak and
   its ELF loader still have to be started by whatever starts them today.
   `PS5_AUTO_DEPLOY=0` switches it off. It also covers a daemon whose
   listening socket died for good (decision 10).
12. **Long jobs: output is streamed, and the MCP server holds background
   jobs.** An MCP tool call returns nothing until it ends, so streaming
   alone would not let an agent watch a job. The parts are: in the
   protocol, two request types that are answered with the output in
   pieces while the job runs (the plain ones are unchanged, so nothing
   that worked before depends on this); in the MCP server,
   `background: true` on `ps5_run`, which returns a job number at once,
   and `ps5_job`, which returns the output since the previous call, waits
   up to 5 minutes for the end, or stops the job. The daemon still ties a
   job to the connection that started it; the server keeps that
   connection. So background jobs last as long as the server process,
   that is, the agent session: there are no jobs that survive it, by
   choice, because a job nobody is connected to is a job nobody can stop.
   Script output goes out about four times a second, from the same place
   that checks whether the client is still there.

13. **A stored ELF gets its arguments from a file named after its
    connection.** The loader starts a payload with no arguments, and the
    job's standard input is useless for them: the loader starts the
    program only when the daemon has finished sending. But a job's
    standard output is the daemon's connection to the loader (probe 25),
    so both sides know one number, the port of the daemon's end. The
    daemon writes the arguments to `/data/ps5-worker/jobs/<port>.args`
    before it sends the ELF and removes the file when the job ends; the
    job reads the port with `getpeername(1)`. No change to the loader,
    no shared state between jobs, and a job that ignores the file works
    as before. The ELF itself is read from `/data/` (`PS5D_EXEC_FILE`),
    so a large program crosses the network once and not on every run.
14. **Heavy Node jobs run in an application, not in a payload.** The
    console gives a payload about 1.3 GB of real memory while an
    application is open, and moves the rest to its disk; an application
    gets about 12 GB. So the Node of phase 7 is also linked as a
    homebrew application (`app/`). An application must not end by
    itself, so it takes one job, answers, and has the console load it
    again, which gives every job a fresh process. The daemon stays: it
    moves files, reports status and runs everything when the
    application is closed.

## Phases

### Phase 0 — Probes (`probes/`) — done

- [x] Probes 1 to 4: system info, RWX memory, threads and TCP, filesystem
- [x] Probe 5: which load and memory figures a payload can read
- [x] Probe 6: process list, signals and exit watch between payloads
- [x] Probes 7 to 9: which CPUs a payload gets, how fast each is, and
      which affinity changes the console allows
- [x] Probes 10 and 11: how threads are scheduled, and what a thread gets
      at each priority
- [x] Probe 12: whether a payload can see another process's sockets (no)
- [x] Probe 13: what starts the payloads that run from boot (nothing on
      the console)
- [x] Probe 14: whether a payload can change another payload's priority
      (yes, all threads at once)
- [x] Probe 15: outbound TCP and DNS from a payload (yes)
- [x] Probe 16: pipes, socket pairs, kqueue filters, loading a shared
      library of our own (yes; a Unix socket bound to a path in `/data/`
      is refused)
- [x] Probe 17: whether a payload can create a child process with `fork`
      (yes)
- [x] Probes 18 and 19: `execve` of an SDK ELF in a child (refused:
      "Exec format error"), and where programs could be executed from
      (`/data` is not `noexec`)
- [x] Probe 20: memory as V8 uses it (4 GiB aligned reservation and
      writable/executable switching work; 16 GiB is refused)
- Results: `probes/RESULTS.md`

### Phase 1 — Job daemon (`daemon/`) — done, validated on the console

- [x] Wire protocol (`daemon/protocol.h`)
- [x] exec / upload / status / shutdown, one thread per connection
- [x] A new deploy replaces the running instance
- [x] Native build (`make host`) and test suite (`make test`, 108 checks)
- [x] CLI client (`daemon/ps5ctl.py`)
- [x] Validated on the PS5: status, exec, upload, path rejection, redeploy
- [x] Recovers when the listening socket stops working; removes leftover
      instances

### Phase 2 — Script jobs (QuickJS in the daemon) — done, validated on the console

- [x] QuickJS-ng 0.19.0 vendored under `vendor/quickjs/` (unmodified)
- [x] `PS5D_SCRIPT` message: run JS with a timeout and a memory cap
- [x] Script API: `console.log`/`print`, `ps5.readFile`, `ps5.readFileBytes`, `ps5.writeFile`
- [x] Tests on the PC against the native build
- [x] Cross-compiles and links for the PS5
- [x] CPU placement on the console: fast slots (decision 8)
- [x] Jobs give way to the rest of the console (decision 9)

### Phase 3 — MCP server (`mcp-server/`) — done, validated against the console

- [x] TCP client for the wire protocol (`src/protocol.ts`)
- [x] Tools: `ps5_run` (JS source or local ELF), `ps5_upload`, `ps5_status`,
      since 0.5.0 `ps5_download`, since 0.7.0 `ps5_job` and background jobs,
      since 0.8.0 `ps5_run` with `remote_elf` and `args`
- [x] End-to-end tests on the PC: MCP client → server → native daemon (`npm test`, 33 tests)
- [x] Registration for Claude Code (`.mcp.json`)

### Phase 4 — Console validation — done

Run on 2026-12-24 with daemon 0.3.0; figures in `probes/RESULTS.md`.

- [x] `make console-test` passes: 25 cases, script jobs on the real
      hardware
- [x] An MCP client drives `ps5_status`, `ps5_upload` and `ps5_run`
      (script and ELF) through the MCP server against the console
- [x] The same from an agent session (Claude Code) with the server
      registered through `.mcp.json`: status, upload, script jobs with
      exit codes 0, 1 and 124, and an ELF job
- [x] Measured figures and the probe 6 output recorded
- [x] Fixed what the console disagreed with:
  - Parallel jobs were capped at about 3 times one job, because the loader
    confines payloads to 5 CPUs (decision 8).
  - A daemon could lose its listening socket and spin (decision 10).

The three risks listed before the run did not materialise: worker threads
have enough stack (runaway recursion raises `RangeError`), QuickJS works
on the console's libc, and the reported clock stays at 800 MHz under load
(the CPUs differ in speed instead, see decision 8).

### Phase 5 — Practical for daily use — done, with open questions

Items 1 to 4, 6 and 7 are done. Item 5 waits for someone to need it. Items
8 and 9, and the turn-taking in item 6, are open questions about the
console.

1. **Get files back: `ps5_download`.** Done in daemon 0.5.0 and validated
   on the console: one more message type, one more tool. A download
   carries one whole file of up to 512 MiB; without a local path the tool
   returns the content as text, for UTF-8 files of up to 256 KiB. Not
   there: directories, listing, and parts of a file. A script can split a
   file into parts; nothing lists a directory yet (item 5).
2. **Control ELF jobs: kill on timeout, report the exit code.** Done in
   daemon 0.4.0 and validated on the console (decision 1): exit codes,
   128 + signal for a job ended by a signal, kill on timeout and when the
   client disconnects. Left open: being sure that a new child of the
   loader is the daemon's own job when someone else uses the loader
   directly at the same moment (decision 1 says what that takes).
3. **Start the daemon automatically.** Done from the PC side in MCP server
   0.5.1 (decision 11): a tool call that finds no daemon sends it to the
   ELF loader and carries on. Starting it on the console itself, with no
   PC involved, would need a list of payloads to start, and this console
   has none (probe 13).
4. **Streaming output for long jobs.** Done in daemon 0.7.0 and validated
   on the console (decision 12): the daemon sends a job's output while it
   runs, `ps5ctl.py` prints it as it comes, and the MCP server runs jobs
   in the background, with `ps5_job` to read the new output, wait or
   stop.
5. **More script API**, only if agents ask for it: directory listing,
   timers.
6. **Give ELF jobs the same manners as scripts** (decision 9). Done in
   daemon 0.6.0, as far as one priority change per job goes: the daemon
   stays quick to answer whatever a native job does, and a short job no
   longer waits for a long one. Left open: long busy jobs taking turns
   with each other. The first attempt at that crashed the console, and it
   stays out until there is a way that does not change priorities in a
   loop.
7. **Answer `status` when all 16 connections are taken.** Done in daemon
   0.5.1 and validated on the console: beyond the 16 connections that run
   jobs, 4 more are accepted for status and shutdown only.
8. **Find out why the listening socket dies** (decision 10). The daemon
   recovers, but the trigger is unknown.
9. **Look into the slow CPUs and into what runs at priority 750.** CPUs 0 to 7 run at a quarter speed at the
   home screen, and CPUs 8, 10 and 12 are fast but cannot be asked for.
   Whether that changes while a game runs, and what the `sceKernel*Cpumode*`
   functions do, is unknown. Nothing here was tried: changing a system-wide
   CPU mode is not something to do blindly.

### Phase 6 — Real compute — not started

Where it stands. Native code already runs: `ps5_run` with `elf_path` takes
an ELF built on the PC. One thread of the native test job (`job_spin`)
does about 170 million square-root iterations a second, against 10 to 11
million for a similar loop in a script, so native code is roughly 15
times faster than a script on the same console. The two loops are alike,
not identical, and neither was compared with Node on a PC. What phase 6
would add first is convenience: the agent sends C source instead of a
built ELF. That is about one working session. The other two candidates
below are days to weeks, with the porting effort unknown.

Also looked at, and left out:

- **Network access for scripts.** Scripts have none by design, not because
  the console lacks it: the daemon talks TCP and an ELF job can open
  sockets. Outbound connections from the console to the internet were
  never tested. HTTPS for scripts would need a TLS library in the daemon.
- **Node.js on the console.** It would take a port of Node to run as a
  payload. JIT memory is available (probe 2); everything else about that
  port is unknown. Without it, nothing that needs Node, npm or a browser
  runs here.
- **Running language models.** On the CPU it looks feasible as a native
  job, within the 8 GiB a payload gets; not measured. A payload has no
  known usable access to the GPU for computation; not investigated.

The goal is jobs that run at native speed, so that sending work to the
console is faster than running it on the PC. Phase 4 showed what there is
to gain: one QuickJS job on the console is about as fast as QuickJS on the
PC, and 16 of them do about 7 times the work of one. Candidates, cheapest
first:

- **C jobs.** The agent sends C source; the MCP server compiles it on the
  PC with the SDK already in `vendor/` and runs the ELF through the
  existing exec path. No new runtime on the console. ELF job control is in
  place for the code that hangs. It has no sandbox: the code runs with the
  daemon's privileges.
- **A WebAssembly runtime in the daemon.** Keeps the sandbox, timeout and
  memory cap that scripts have today, and agents can target it from C or
  Rust. An interpreter-only runtime gains little over QuickJS; the gain
  comes from one with a JIT or ahead-of-time compiler.
- **A JIT runtime (LuaJIT or a JS engine with a JIT).** RWX memory is
  confirmed (probe 2), so it is feasible; porting effort is the unknown.

### Phase 7 — Node.js on the console — under way

Why: the work the owner wants off the PC is a TypeScript monorepo (Node
24, pnpm, Nx, vitest, tsc), and nothing short of Node runs it. As told by
the manager of the agents that do that work, the parts that are plain CPU
with no database and no browser are the unit tests and the type check;
integration tests (Postgres in Docker), the visual catalogue (Chromium)
and the deploy (Docker, Terraform) stay on the PC whatever happens here.
No Node.js port for the PS5 turned up in a search on 2026-12-24.

Cheapest step first; each one decides whether the next is worth doing.

1. [x] Outbound TCP and DNS from a payload: yes (probe 15).
2. [x] Pipes, socket pairs, kqueue filters, loading a shared library of
   our own: yes, except a Unix socket bound to a path in `/data/`
   (probe 16).
3. [ ] Starting another process from a payload. This is the step that
   decides how much of a development workflow can run, since test runners
   and build scripts start processes.
   - [x] `fork`: works. The child is a copy of the payload, inherits its
     descriptors, and its exit code comes back (probe 17, run once).
   - [x] `execve` in the child, to become another program: refused.
     With execute permission on the file the kernel answers "Exec format
     error" (probe 18, second run): it does not take an SDK ELF as a
     program. Consistent with how
     [shsrv](https://github.com/ps5-payload-dev/shsrv) starts programs
     (read from its source, not tried): `rfork_thread`, then `execve` of
     a system executable, then the parent loads the ELF into the stopped
     child with ptrace.
   - [ ] Decide how a runtime on the console starts programs. The ways
     left, cheapest first:
     1. `fork` alone: a child that is a copy of the runtime and goes on
        to run other code, never calling `execve`. Enough for Node
        starting Node (test workers, `child_process.fork`), not for Node
        starting a shell or git. `fork` from Node, a process with many
        threads, works (run once, see step 7).
     2. Hand the ELF to the loader that already runs on the console, as
        the daemon does for ELF jobs. Works today for programs built with
        the SDK; the child is the loader's, not the runtime's, so pipes
        to it and its exit code need the daemon's tricks.
     3. Carry the loader's code in the runtime, as shsrv does.
        Firmware-specific, and it acts on another process with ptrace:
        the kind of thing that can crash the console.
     Whatever is chosen, only programs built for the console can be
     started: there is no shell, git or stock binary to run.
4. [x] What V8 asks of memory (probe 20): a 4 GiB reservation aligned to
   4 GiB works, and pages in it go between writable and executable and
   back. A 16 GiB reservation is refused, so V8's sandbox and the large
   guard regions for WebAssembly memories have to be off or smaller.
5. [x] Build libuv with the SDK and run its test suite.
   - [x] libuv 1.51.0 builds as a static library with a two-line change
     and five small stand-in functions, and a first program ran on the
     console: loop, timers, thread pool, files, DNS and TCP work.
   - [x] Console-specific code for the CPU list, the memory totals, the
     resident memory, the load average (answers zero: the console keeps
     none) and the file-time calls (`futimens` and `utimensat` fail in
     the kernel; `futimes`, `utimes` and `lutimes` stand in).
   - [x] libuv's own tests on the console, one process per test, leaving
     out the ones that start processes, send signals or change priority,
     affinity or limits: 298 of 335 pass, 5 do not apply, 32 fail. The
     failures are limits of the console, not of the port, and they are
     the list a Node on the console has to live with:
     - no symbolic or hard links, named pipes or Unix sockets on a path
       in `/data` (the only place with room); the tmpfs mounts allow
       them and hold 1 MiB;
     - `/data` does not keep a file's access time;
     - no user database, no host name, no load average;
     - `SO_REUSEPORT` balancing is refused.
     See `probes/RESULTS.md` for the table per test.
   - [x] Found on the way: the SDK's `libc.a` has 233 system-call
     functions that return the error number instead of -1 with `errno`
     set, so a program checking `< 0` or `== -1` never sees a failure.
     A replacement object linked first fixes it (confirmed on the
     console with probe 22). Reported as
     [ps5-payload-dev/sdk#97](https://github.com/ps5-payload-dev/sdk/issues/97).
   - What the no-links limit means for the target workload: pnpm lays
     `node_modules` out with symbolic links and hard links, so that
     layout cannot be copied to `/data` as it is. Ways out, none tried:
     a flat install (`node-linker=hoisted`), or bundling each test run
     into files with no `node_modules` at all.
   The changed libuv, the replacement object, the compiler wrapper and
   the Node patches are in a repository of their own, `ps5-node-port`
   (private for now).
6. [x] Build V8 alone and run a script. V8 13.6 was built as part of
   Node 24.11.1, and a small embedder linked against those libraries ran
   on the console, first with `--jitless` (no machine code written),
   then with the JIT, WebAssembly included.
   - [x] Node's `configure` and the first libraries (V8's base library,
     libuv, c-ares, and others) compile for the console. What it took
     is in `probes/RESULTS.md`: the make generator instead of ninja,
     `host_os=linux` plus two gyp files taught that the build tools run
     on Linux while the target is FreeBSD-like, a stand-in `malloc.h`,
     and V8's `preserve_most` calling convention switched off (the
     SDK's compiler refuses it).
   - [x] The whole build without errors: about 4,000 object files.
   - [x] The embedder on the console. Two things about the console
     stopped V8 and are patched (probe 24 and `probes/RESULTS.md`):
     its pages are 16 KiB where V8 assumed 4 KiB for x64, and `mmap`
     with an address hint at 2^40 or above fails instead of picking
     another address. The snapshot made on the PC, with 4 KiB pages,
     loads as it is. Measured once: `fib(30)` in 122 ms without the JIT
     and 15 ms with it.
7. [ ] Node itself; then a pure-TypeScript package with its tests.
   - [x] Node 24.11.1 starts on the console and runs a script
     (2026-12-24). First build without OpenSSL, ICU and the inspector:
     a 79 MB ELF, started in 0.13 s, 70 MiB resident. A tour of 18
     checks passed 16 (files, streams, zlib, TCP and HTTP on loopback,
     `fetch`, DNS, a worker thread, WebAssembly, ES modules, timers);
     the other two need the crypto module, which that build leaves out.
     Three one-run timings against Node 24 on the PC: 132 against
     103 ms, 110 against 80 ms, 229 against 92 ms.
   - An ELF job takes no arguments, so this Node reads them from a file
     on the console (`/data/ps5-node/args`, one per line). By default it
     starts without installing signal handlers and without raising its
     open-file limit; both are opt-in lines in that file, not run yet.
   - [x] The build with OpenSSL 3.5.4 and ICU 77.1 (2026-12-24): a
     126 MB ELF, 113 MiB resident at start. The same tour passes 18 of
     18, and a second one passes 12 of 12: hashes, ciphers, signatures,
     WebCrypto, `Intl` in pt-BR, TLS and HTTPS on loopback, and one
     HTTPS request to the internet. The page-size fix replaces the
     start-up flag that stood in for it.
   - [x] Arguments per job through the daemon, instead of one file on
     the console (2026-12-24, daemon 0.8.0, decision 13). The Node
     binary is stored on the console once and run from there: 7 to 8 s
     a run instead of 21 s, of which 6.3 s pass before Node starts.
     Environment variables and the working directory go as launcher
     lines among the arguments.
   - [x] A whole directory to the console: packed on the PC, sent as
     one file, unpacked there by a Node script. A `node_modules` of
     4,288 files arrived identical, in 33 s: `/data` creates about 130
     files a second from one thread and under 300 from several, and
     reads at PC speed.
   - [x] More than 11 worker threads: stock V8 reserves 512 MiB of
     address space per isolate and the 12th worker could not start. The
     port gives workers 128 MiB; 16 start.
   - [x] The TypeScript 5.9.3 compiler runs under it (one small file).
     TypeScript 7, a native program, cannot run on the console.
   - [x] Where the time before Node starts went (2026-12-24, probe
     29): Node was linked with `-rdynamic`, and the SDK's start-up code
     walks the program's whole table of exported names once for each
     imported function. 2.1 s of processor time in every run. The kit
     now drops the option when linking. The console has two speeds
     (see the probe 30 item below): in the slow one, where the
     6.3 s above were measured, Node's first output now comes after
     1.15 s instead of 6.6 s; in the fast one after 0.9 s instead of
     3.0 s.
   - [x] Node's default start-up (signal handlers, open-file limit),
     run once with the owner's ok: works. The limit is already at its
     maximum (13,952), so nothing is raised.
   - [x] One `child_process.spawn` of a console ELF, run once with the
     owner's ok: Node forks, the kernel refuses the program, the error
     comes back as `ENOENT`, and Node goes on working. So stock
     `child_process` starts nothing on the console; parallel work
     inside Node means worker threads, which work.
   - [x] `child_process` refuses before creating a child (2026-12-25):
     libuv's `uv_spawn` returns `ENOSYS` on the console ahead of
     `fork`. A tool that starts processes by default (vitest's default
     pool) now fails in seconds with that error instead of waiting for
     children that never start.
   - [ ] If a second Node process turns out to be needed: teach libuv
     to start a child without `execve` (step 3). Not needed for a test
     runner that can use worker threads; whether the target's runner
     can is not checked.
   - [ ] The libuv tests held back (processes, signals, priority,
     affinity, limits): still not run.
   - [x] A pure-TypeScript package with its tests under vitest, in
     worker threads: 51 of 51 pass with one test thread (2.45 s inside
     vitest, 0.9 s on the PC). The bundler runs as WebAssembly.
   - [x] More than one test thread (2026-12-24). Two failed to start
     next to the bundler; four separate things were found and fixed
     in the port, none of them in vitest:
     - a process has about 6.8 GiB for everything it maps, reserved or
       used (probe 26), and every WebAssembly memory reserved its whole
       maximum; a memory that is not shared now reserves what it starts
       with;
     - the SDK's way of making memory executable is not safe with
       threads; the port's kit puts a lock around it and repeats a
       request that was refused by mistake;
     - the console's `malloc` gets over a hundred times slower with a
       second thread (probe 27); the kit links mimalloc instead;
     - V8 asked for each small heap page at a random address, and the
       console charges a mapping that stands alone far more than its
       size; the kit drops those address wishes.
     vitest now passes 51 of 51 with one, two and four test threads:
     1.28 s with one reused thread (2.45 s before), 2.7 s with four
     fresh ones against 4.0 s with one. A heap of 1 GiB in one thread
     and 3 GiB of buffers hold. Measures in `probes/RESULTS.md`.
   - [ ] What four threads still lose: a third less time, not three
     quarters. The kit's lock is part of it.
   - Decided (24/12/2026): the executable-memory path is not reported
     to the SDK project. The kit's lock and retry cover it, so the
     port does not depend on a fix there.
   - [x] Two libraries of a real workspace (2026-12-25): 21 test
     files, 341 tests, all passing on the console with one, two and
     four test threads. Best time 4.1 to 4.7 s inside vitest and 7.0 to
     7.5 s for the command, against about 1.0 s and 1.3 s on the PC:
     four to five times as long. Half of it is the bundler, which runs
     as WebAssembly on one thread; more test threads do not help, and
     more bundler threads crash this rolldown version on a PC too.
     Installed flat with npm, sent as one archive.
   - [x] An application of the same workspace, unit tests only
     (2026-12-25): 1,004 test files, 9,456 tests, three libraries
     imported through path aliases. 95 files skip themselves for lack
     of a database; of the other 909, 894 pass on the console and 897
     on the PC. With another homebrew application open on the console
     the suite takes 224 to 232 s, against 112 s on the PC as the
     monorepo runs it: twice as long. The three files that fail only on
     the console: one starts `node` as a child process, one rewrites a
     file 600 times under a 5 s limit (6.2 s on `/data`), one reaches a
     database on `localhost` that only the PC has. Needs a fresh thread
     per file: with one reused thread 78 files fail, on a PC too.
     Details in `tests/app/README.md` of the port.
   - [ ] Node ignores the environment on the console (`TMPDIR`,
     `NODE_OPTIONS`, the home directory): a payload has a real user id
     of 1 and an effective one of 0, which Node takes for a set-uid
     program. `os.tmpdir()` answers `/tmp`, which does not exist there.
     To fix in the Node patch; a preload stands in for now.
   - [x] One command that sends only the changed files of a project to
     the console, runs its tests and brings the result back
     (2026-12-25): `ps5-vitest`, in `cli/` of the port, for any project
     with vitest and vite 8 or later. It builds the project's packages
     for the console on the PC, keeps a record on the console of what
     it sent, shows vitest's output with the PC's paths and returns
     vitest's JSON results and an exit code (3 means the console is
     unavailable, so a caller can fall back to the PC). The same
     application through it: 11,341 files sent once in 103 s, the same
     pass counts as by hand in 231 s, and a run of one folder with
     nothing changed in 3.0 s for the whole command. `ps5-vitest
     pause` keeps every run on the PC off the console while its owner
     uses it. Details in `cli/README.md` of the port.
   - [ ] The same application's database tests and the workspace's front
     ends (a browser-like environment). Not tried.
   - [x] Type checking (2026-12-25): the workspace's 12 projects in
     51 s, in the application below. A payload cannot do it: it has
     about 1.3 GB of real memory while an application is open, and the
     larger projects need more.
   - [ ] A newer rolldown WebAssembly build, where the bundler may use
     more than one thread.
   - [x] What switches the console between its two speeds (2026-12-25,
     probe 30): a registered application being open. With nothing open
     the core runs at 3.05 GHz but memory reads are seven to eight
     times slower than the PC's; with another homebrew application
     open behind the home screen they are three to four and a half
     times faster, and the same 341 tests take 1.9 s inside vitest and
     3.5 s for the command (4.6 s and 7.5 s with nothing open, 1.0 s
     and 1.3 s on the PC). Closing the application does not drop the
     speed at once.
   - [x] An application of our own (decided and built on 2026-12-25):
     "PS5 Worker", in `app/`, runs the same Node with an application's
     memory (about 12 GB) and cores, and being open it also holds the
     fast state. The application's whole unit suite takes 113 s with
     eight threads, 120 s from behind the home screen, against 227 to
     235 s as a payload and 112 s on the PC. It runs one job at a time
     and starts itself again after each. `ps5-vitest` uses it when it
     is open, and `ps5-tsc`, also in `cli/` of the port, needs it.
     Measurements in `probes/RESULTS.md`.
   - [ ] What the application leaves open: hours of use, a game opened
     while a job runs, fan noise and power, and starting it without the
     controller. Nobody else has built it yet.

Steps 1 to 4 were probes and step 5 a library; steps 6 and the first
part of 7 took one day more. For this kind of work a payload takes five
to eight times the PC's time with nothing open and about twice with an
application open; our own application takes about the PC's time. What it
saves is the PC's processor, and with it the noise, not time.

Known in advance, not tested: the native binaries the monorepo's tools
bring (esbuild, swc, rollup, lightningcss, oxc-resolver) are published
for Linux, macOS, Windows and partly FreeBSD, none for this console;
each would have to be rebuilt with the SDK or replaced by its
WebAssembly build where one exists.

## Related projects

Looked up on 2026-12-24 from their READMEs; none was tried here.

- **[ps5upload](https://github.com/phantomptr/ps5upload)** — file transfer
  and console management with an MCP server of 120+ tools, including
  `shell_run` (run a command on the console) and `payloads_send`. Its
  README lists it as tested on firmware 5.10, 9.60 and 13.60, with 14.00
  to 14.22 not yet tested. It moves files both ways, and whole
  directories; this project's own transfer is one file per call.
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
./ps5ctl.py download /data/ps5-worker/result.bin result.bin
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
