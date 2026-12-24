# Probe Results — PS5 14.10 (ElNino)

Collected 2026-12-24.

## p1_info — System Info
- OS: FreeBSD 0.0-prototype, build r230171/releases/14.10
- CPU: 16 threads (8 cores Zen 2), 800 MHz at idle, 41°C CPU / 39°C SoC
- Page size: 16384
- Firmware version: 0x14100003
- PID runs as uid=1 euid=0
- Kernel address pointers (text base, data base, allproc): all available

## p2_mmap — Executable Memory
- RW: ✅
- RX: ✅
- RWX: ✅
- JIT call test (write x86-64 `mov eax,42; ret` to RWX page, call it): ✅ returned 42
- **Conclusion: JIT-based runtimes (QuickJS, LuaJIT, potentially V8) are feasible.**

## p3_threads_net — Threads + Networking
- pthread_create 8 threads: ✅ 8/8
- TCP server socket (bind, listen, accept): ✅ on port 9077
- PC connected and received "hello from ps5": ✅
- **Conclusion: multi-threaded TCP daemon is feasible.**

## p4_fs — Filesystem
- Read `/` directory: ✅ (full listing)
- Read `/data` directory: ✅ (has homebrew/, shadowmount/, etc.)
- Write 32 bytes to `/data/`: ✅ 6ms
- Read back and verify: ✅ 0ms, data matches
- **Conclusion: `/data/` is writable, suitable for job scratch space.**

## p5_sysinfo — Load and Memory Figures

Run through the job daemon.

- Not available (sysctl returns ENOENT): `vm.loadavg` (so `getloadavg()`
  fails), `kern.cp_time`, `hw.physmem`, `hw.usermem`, `hw.realmem`,
  `vm.stats.vm.*`, `vm.vmtotal`
- Available: `hw.ncpu` (16), `hw.pagesize` (16384), `hw.availpages`
  (139888), `kern.boottime`
- `sceKernelConfiguredFlexibleMemorySize`: ✅ 8.0 GiB
- `sceKernelAvailableFlexibleMemorySize`: ✅ 7.97 GiB free in a fresh payload
- `sceKernelGetDirectMemorySize`: returns 0 for a payload process
- malloc and touch 4 GiB in 256 MiB blocks: ✅ (the probe stops at 4 GiB)
- **Conclusion: no load average and no system-wide memory figure. The
  daemon reports the flexible memory budget as its memory figure and its own
  running-job count as the load indicator.**

## Job daemon on the console

Validated the same day with `daemon/ps5ctl.py`:

- A payload can connect to the ELF loader on `127.0.0.1:9021`, send an ELF
  and read the job's output until the loader closes the connection: ✅
- Pointing stdin/stdout/stderr away from the loader's socket lets the
  deploy command return while the daemon keeps running: ✅
- A second deploy shuts the first daemon down and takes over port 9078: ✅
- Upload to `/data/ps5-worker/`, with parent directories created: ✅
- The daemon gets no exit code for an ELF job: the loader starts the job
  and only passes its output back. Probe 1 run through the daemon reported
  pid 141, ppid 81; probe 6 confirmed that pid 81 is the loader.

## p6_jobctl — Job Control for ELF Jobs

Run through the daemon.

- The loader is `elfldr.elf` (pid 81 in that session). The daemon, every
  ELF job and the other payloads (`kstuff.elf`, `ftpsrv.elf`, ...) are its
  children, so the daemon and its ELF jobs are siblings: ✅
- A payload can list processes with `sysctl kern.proc.proc` (84 visible),
  including each one's parent, name, start time and CPU time: ✅
- Null signal to a sibling (`kill(pid, 0)`): ✅, so the daemon could signal
  a job
- kqueue `EVFILT_PROC` with `NOTE_EXIT` on a sibling: ✅, so the daemon
  could learn a job's exit status
- **Conclusion: all three assumptions behind ELF job control hold
  (ROADMAP.md, phase 5).**

## p7_cpu, p8_cpumap, p9_cpuset — Which CPUs a Payload Gets

Run through the daemon, console at the home screen with no game running.
The unit is one pass of a small floating-point loop; only ratios matter.

What the loader gives a payload:
- A CPU set of its own (id 26) with 5 of the 16 CPUs: 9, 11, 13, 14, 15.
- Busy threads on those five top out at about 3 times one thread, not 5
  (29,000 units/s against 9,970): the other payloads and the system use
  those CPUs too.

How fast each CPU is (one busy thread on it):

| CPUs | units/s | Note |
|---|---|---|
| 0 to 7 | 2,995, the same on each | a quarter of full speed |
| 8, 10, 12 | 11,900 | full speed, idle, outside the loader's set |
| 9, 11 | 10,800 | loader's set |
| 13, 14, 15 | 7,700 to 8,500 | loader's set, shared with the system |

- `sceKernelGetCpuFrequency` reports 800 MHz before, during and after a
  run with all 16 CPUs busy. 800 MHz is a quarter of 3.2 GHz, which matches
  CPUs 0 to 7; why they run at that speed was not looked into.
  `libkernel` exports `sceKernelGetCpumode` and `sceKernelSetCpumodeGame`;
  they were **not** called.

What a payload may change:
- `cpuset_getaffinity` and `cpuset_setaffinity` accept a mask of exactly
  8 bytes; the `cpuset_t` of the SDK headers gives `ERANGE`.
- Joining the root CPU set, `cpuset_setid(CPU_WHICH_PID, -1, 0)`: ✅ The
  process mask becomes all 16. Going back to set 26 also works.
- Any affinity mask containing a CPU outside the loader's five: ❌ `EPERM`.
  That holds for a thread, for the process, for a set made with `cpuset()`,
  and even for restating the all-16 mask the process already has.
- A thread narrowing itself to the loader's five, or to one of them: ✅ It
  cannot widen again afterwards.
- So there are three states to choose from: the loader's five, all 16 with
  the scheduler choosing, or a thread pinned inside the loader's five.
  There is no way to ask for CPUs 8, 10 and 12.

What the scheduler does with unrestricted threads in the root set:
- One thread lands on a slow CPU: 3,000 units/s, a third of what it gets
  inside the loader's set. Two threads: both on slow CPUs.
- From four threads on it starts using CPUs 8, 10 and 12.
- 16 threads: 87,000 to 93,000 units/s in total, about 9 times one thread
  on a fast CPU and 3 times what the loader's five give.

Total units/s when the first k threads are narrowed to the loader's CPUs
and the rest are left alone (one-second runs, so a few thousand of noise):

| Threads | k=0 | k=2 | k=3 | k=4 | k=5 |
|---|---|---|---|---|---|
| 1 | 3,174 | 9,944 | 9,829 | 9,842 | 9,926 |
| 2 | 6,074 | 18,440 | 18,386 | 18,710 | 18,284 |
| 3 | 11,917 | 21,409 | 25,624 | 25,475 | 25,447 |
| 4 | 29,542 | 32,654 | 28,507 | 29,055 | 29,812 |
| 5 | 41,119 | 27,208 | 31,098 | 33,120 | 28,878 |
| 6 | 44,806 | 48,213 | 34,084 | 35,054 | 31,927 |
| 8 | 50,658 | 63,004 | 61,559 | 56,543 | 46,606 |
| 12 | 72,753 | 74,831 | 78,955 | 79,429 | 76,315 |
| 16 | 93,434 | 93,907 | 93,698 | 87,461 | 87,096 |

- **Conclusion: the daemon joins the root set and keeps up to 4 script jobs
  at a time on the loader's CPUs ("fast slots"); further jobs run where the
  scheduler puts them.** k=4 is the largest value where every one of the
  first k threads still gets a fast CPU (slowest thread 7,054 with four
  threads; with k=3 the fourth thread drops to 3,018). k=2 and k=3 score a
  little higher at 8 and 16 threads, within the noise of these runs.

## Phase 4 — Daemon 0.3.0 on the Console

`make console-test` passes (25 cases) and the MCP server was driven by an
MCP client against the console. Measured with QuickJS jobs:

| What | Result |
|---|---|
| 30-million-iteration `Math.sqrt` loop, one job | 3.3 to 3.4 s on a fast CPU; 9.9 s when the job ran on a slow one |
| 4 jobs at once | 2.8 to 3.2 times the work of one job; slowest job 0.68 to 0.78 of a job alone |
| 8 jobs at once | 4.5 to 4.7 times; slowest job 0.31 |
| 16 jobs at once | 6.5 to 6.6 times; slowest job 0.20 |
| CPU temperature | 37 °C at the start, 41 to 43 °C during the runs |

For comparison, daemon 0.2.0 stayed inside the loader's five CPUs: 8 jobs
finished in 2.7 times the time of one (a speed-up of 3.0). An older daemon
was spinning on one of those CPUs during that run (see below), so 3.0 is on
the low side.

Also settled:
- Worker threads get the stack they ask for, or at least enough: runaway
  recursion in a script raises `RangeError` and the daemon keeps running.
- QuickJS works on the console's libc: dates, `performance.now()`,
  top-level await, a 512 MiB allocation, the memory limit and the timeout.
- Through the MCP server: `ps5_status` 27 ms, `ps5_upload` 29 ms, a sieve
  of primes up to 2 million 1.2 s, an ELF job 0.5 s, four parallel
  `ps5_run` calls of a 10-million-iteration loop 1.7 s.

### The listening socket can die

- Seen on three daemon instances. A 0.2.0 daemon was found alive, refusing connections and
  using a full CPU, which is what its accept loop does when the listening
  socket stops working. A 0.3.0 daemon logged the event itself, 123 s
  after it started: `poll` flagged the listening socket, with error 163
  (0xa3), which is not in the SDK's `errno.h`.
- What triggers it is **not known**. A later 0.3.0 instance ran for ten
  minutes, tests included, without it, then logged it six times within 35
  seconds while no job was running, and kept serving afterwards.
- The daemon now reopens the socket (worked on the console: "listening
  again on port 9078" in the same second) and a new daemon kills leftover
  instances that no longer answer.

## Summary

What a payload can do on this console, as far as this project needed to
know:
1. Map and execute generated code (RWX), so JIT runtimes are possible
2. Create threads and listen on TCP sockets
3. Read and write files in `/data/`
4. Allocate at least 4 GiB out of an 8 GiB budget
5. Use all 16 CPUs, of which 8 run at a quarter speed, and choose only
   between the loader's five CPUs and "anywhere"
6. See, signal and watch the other payload processes
