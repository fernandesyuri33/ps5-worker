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
- **Conclusion: all three assumptions behind ELF job control hold.** The
  daemon uses them since 0.4.0, see below.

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

## p10_sched, p11_prio — How the Console Schedules Threads

Run through the daemon, console at the home screen.

- A payload thread is `SCHED_FIFO` at priority 700. The range is 256 to
  767 and the larger number gives way.
- Two busy threads of the same priority pinned to one CPU do not take turns
  in any regular way: either can be kept off the CPU for 170 to 300 ms at
  a time. If both call `sched_yield` every 5 ms, the longest wait is 7 ms.
- A thread that sleeps 20 ms at a time, sharing a CPU with a busy thread:

  | Busy thread's priority | The sleeper wakes |
  |---|---|
  | 700, same as the sleeper | 75 to 90 ms late on average, up to 200 ms |
  | 699 | never, for as long as the busy thread runs |
  | 701 | on time (1 ms at most) |

- The priority can be changed with `pthread_setschedparam` (same policy,
  other priority) or `rtprio_thread`. Leaving the FIFO class is refused:
  `SCHED_OTHER`, `RTP_PRIO_NORMAL` and `RTP_PRIO_IDLE` give `EINVAL`.
- A busy thread pinned to one of the loader's CPUs gets the whole CPU at
  priorities 700 to 749 and about 55% of it from 751 on, on all five CPUs;
  750 is in between. So something runs at 750 on each of them and takes
  about half the CPU when only lower threads want it. What it is was not
  found out.
- `usleep(1000)` takes 1.1 to 1.5 ms.

## Daemon 0.4.0 — ELF Job Control, and Jobs That Stalled the Daemon

### ELF job control

`make console-test` (31 cases) covers it:

- The exit status that kqueue reports for a sibling is the usual `wait()`
  status: an ELF returning 7 is reported as 7, one ending itself with
  SIGTERM as 143: ✅
- `kill(pid, SIGKILL)` on a job: ✅ A job that never exits is gone after
  its timeout, and after its client disconnects; a killed job no longer
  holds its listening port.
- The loader reaps its children: no finished job stays in the process
  list.
- The loader starts the job as soon as the bytes stop coming; it does
  **not** wait for the sending side to close. Found the hard way: with the
  ELF sent before the daemon had noted the loader's children, four jobs
  started at once got each other's exit codes. The daemon now takes the
  whole ELF from the client first, then, one job at a time, lists the
  loader's children, sends the ELF in one go and looks for the new child.

### p12_fds — Can the daemon recognise its own job for certain?

The daemon takes the one new child of the loader for its job. Certainty
would come from checking that the process holds the other end of the
daemon's connection to the loader, which a job gets as its stdout.

- `kern.proc.filedesc` and the older `kern.proc.ofiledesc`: ❌ `ENOENT`,
  for the probe's own pid and for every other payload. A payload cannot
  list the descriptors or sockets of a process, itself included.
- **Conclusion: not possible this way.** What is left is in ROADMAP.md,
  decision 1.

### Script jobs could stall the daemon

- Seen with 0.3.0 and reproduced on purpose: while script jobs were
  running, a status call sometimes took as long as the jobs still had to
  run, up to 4 s in the tests, and new jobs were not accepted meanwhile. It
  happened in roughly one round of jobs in three to ten.
- Cause, in two parts (probes 10 and 11). Job threads had the same
  priority as the daemon's other threads, so the thread that accepts
  connections could be left waiting behind a job. And with jobs moved to a
  lower priority, the stall remained whenever jobs at 710 or 749 kept
  every CPU busy, and went away with jobs at 767: something at priority
  750 has to run for a connection to get through.
- What was tried, sampling status calls every 50 ms while 4 to 15 jobs
  ran, 20 rounds of jobs each:

  | Script jobs run at | Stalls of a second or more |
  |---|---|
  | 700, as in daemon 0.3.0 | 2 in 8 rounds (1.4 s and 4 s) |
  | 710, with or without yielding every 5 ms | 4 in 40 rounds (1.0 to 4 s) |
  | 749, yielding every 5 ms | 10 in 60 rounds, with 8 to 15 jobs |
  | 767, yielding every 5 ms | none in 60 rounds; but jobs run at half speed |
  | 749, sleeping 1 ms every 50 ms | 1 in 60 rounds (1.0 s) |
  | 749, sleeping 1 ms every 20 ms | 1 in 140 rounds (1.1 s) |

- **Conclusion: script jobs run at priority 749 and sleep 1 ms every
  20 ms.** Status calls still take 200 to 500 ms now and then; whether
  that comes from the console or from the PC that measured it (which was
  busy with other work) is not known.

### Figures with 0.4.0

| What | Result |
|---|---|
| 30-million-iteration `Math.sqrt` loop, one job | 3.6 to 4.2 s |
| 4 jobs at once | 2.7 to 2.8 times the work of one job; slowest job 0.65 to 0.68 of a job alone |
| 8 jobs at once | 4.5 to 4.8 times; slowest job 0.53 to 0.54 |
| 16 jobs at once | 7.2 to 7.4 times; slowest job 0.41 to 0.44 |
| Slowest status call while 4 to 8 jobs ran, per test run | 29 to 140 ms |
| CPU temperature | 45 to 49 °C during the runs |

Two things to keep in mind when comparing with the 0.3.0 table above. The
single job was slower late in the session with every setting tried,
including the 0.3.0 ones (3.6 to 4.0 s against 3.3 s earlier); why is not
known. In absolute terms 16 jobs do about as much as before (roughly
10,900 units in 4 s against 11,500), and the pauses spread it far more
evenly: the slowest of 16 jobs did 0.20 of a job alone before.

## Daemon 0.5.0 — File Download

`make console-test` (34 cases): an 8 MiB file uploaded and downloaded
again arrives intact, as does a binary file written by a script; a missing
file, a directory and a path outside `/data/` are refused. Through the MCP
server: a job writes a JSON file and a 1 MiB binary one, `ps5_download`
returns the first as text and saves the second on the PC, correct byte for
byte.

Speed, measured once with the 8 MiB file over the home network: upload
9 MiB/s, download 6 MiB/s. Whether the network or the console's disk sets
that was not looked into.

## p13_autoload — What Starts the Payloads That Run From Boot

Run through the daemon, console up for three and a half hours.

- The ELF loader started 109 s after boot. Four more payloads followed 197,
  218, 264 and 340 s after boot: one at a time, at uneven intervals.
- `/data/` holds no list of payloads to start, and no directory of
  payloads. No USB drive was mounted.
- `kern.proc.pathname`: ❌ `ENOENT` for every payload, so a process does
  not say which file it was started from.
- **Conclusion: nothing on the console starts payloads; they are sent from
  outside after the jailbreak.** There is nothing for the daemon to be
  added to, so its start is automated from the PC (ROADMAP.md,
  decision 11).

With MCP server 0.5.1, after shutting the daemon down on the console: three
tool calls sent at once (one status, two script jobs) all succeeded in
under a second, each with the note that the daemon had been sent and
started; the console then had one daemon, and the next call took 11 ms.

## job_spin, p14_otherprio — Busy ELF Jobs, and Changing Their Priority

`job_spin.elf` keeps N threads of native code busy for a few seconds. Run
through daemon 0.5.0, which leaves ELF jobs at the priority they start
with, 700.

### What a busy ELF job does to everything else

- Status calls sampled every 50 ms while the job ran, 6 rounds of 4 s per
  thread count:

  | Busy threads | Slowest status call | Rounds with a call over 150 ms |
  |---|---|---|
  | 1 | 38 ms | 0 of 6 |
  | 5 | 122 ms | 0 of 6 (a second run of 8 rounds had one of 817 ms) |
  | 8 | 1.1 s (2.1 s in a second run) | 6 of 6 |
  | 16 | 1.5 s (3.3 s in a second run) | 1 of 6 |

- Another ELF job sent while a job with 4 or more busy threads runs does
  not come back until the busy job ends: a program that takes 0.5 s took
  6.9 to 7.3 s, the rest of the busy job's 8 s. The daemon's log shows the
  new process being created within about 110 ms; it then gets no CPU.
  With 1 busy thread the second job took 0.64 s.
- So ELF jobs have the problem that script jobs had before 0.4.0, and one
  more: a job with as many busy threads as the loader has CPUs holds up
  every other ELF job.

### What can be changed from outside (p14)

Tried from one payload on another, the probe's own `job_spin.elf`:

- `rtprio(RTP_SET, pid, {RTP_PRIO_FIFO, 749})`: ✅ and it moves **every**
  thread of the process (the job's threads reported 749 afterwards).
- `sched_setparam(pid, 730)`: ✅ but it moves the main thread only.
- `sched_getparam(pid)` reads the main thread's priority back.
  `rtprio(RTP_LOOKUP, pid)` answers type 4, priority 767 whatever was set,
  so it is of no use.
- `kern.proc.pid` with threads: ❌ `ENOENT`. A payload cannot list another
  process's threads, so `rtprio_thread` on them is out.
- Inside the job, `pthread_getschedparam` keeps answering 700 after such a
  change: libpthread reports its own copy. `rtprio_thread(RTP_LOOKUP, 0)`
  gives the real value.
- A change made within a few milliseconds of the process appearing does
  not last: with the daemon setting 749 once, as soon as it had found the
  job, the job's threads ended at 700. Setting it again every 100 ms, they
  ended at 749.

### Experimental daemon builds, not kept

1. **ELF jobs set to 749 every 100 ms.** Status calls: none over 150 ms
   with 5 and with 8 busy threads (8 rounds each); one stall of 4.5 s with
   16. The job did about 15% less work than at 700. A second ELF job still
   waited for the busy one to end (7.3 to 7.7 s): its threads are at the
   same priority as the busy ones, and equal FIFO threads do not take
   turns.
2. **The same, and every 20 ms the job dropped to 767 for 1 ms.** A second
   ELF job now came back in 1.7 to 2.9 s instead of 7. **Then the console
   stopped answering**, during the next measurement (status calls while a
   one-thread job ran in 4 s rounds): no reply to ping or on either port,
   and still none twenty minutes later. The console was found switched
   off, with no light on; it did not wake from the controller and needed
   the power button, and on starting it reported that it had not been
   shut down properly and checked its storage. So it crashed. The build
   made about a hundred `rtprio` calls a second on another process, some
   of them necessarily while that process was starting or exiting, and
   that is the suspect; nothing else was running that had not run many
   times before. It was not reproduced, on purpose.

- **Conclusion: lowering an ELF job's priority from the daemon is
  possible and helps, but the build that changed it many times a second
  crashed the console, as far as can be told.** The daemon was put back
  to 0.5.0 behaviour. Any further attempt should change priority rarely
  (once or twice per job, well after the process has started and never
  near its exit), and only with the console's owner knowing that it may
  crash again. That attempt is daemon 0.6.0, below.

## Daemon 0.6.0 — ELF Jobs Lowered Once

What was taken from the crash: change a job's priority once, not in a
loop; half a second after the process appears, not in its first moments
and not when it is known to have exited; to 749 and never to 767. One read
(`sched_getparam`) a second later tells whether it held, and only if it
did not is the change made a second time. It was run on the console in
steps, checking after each that the console still answered: one job; nine
jobs one after another; `make console-test`; then the measurements below.
A few dozen job processes had their priority changed, once each. In the
daemon logs that were looked at, the change always held: no call failed
and none had to be made a second time.

Same session, same measurements, daemon 0.5.1 against 0.6.0 (status calls
sampled every 50 ms while `job_spin` ran, 4 rounds of 4 s each):

| Busy threads | 0.5.1, jobs stay at 700 | 0.6.0, jobs moved to 749 |
|---|---|---|
| 5: slowest status call | 83 ms | 42 ms (17 ms in a second run) |
| 8: slowest status call | 888 ms; 3 rounds of 4 had a call over 150 ms | 17 ms; none |
| 16: slowest status call | 1.8 s | 16 ms; a second run had one of 191 ms, 0.3 s into a job, before the change |
| 5: work done per round | 127 to 130 thousand chunks | 123 to 124 thousand (4 to 5% less) |
| 8: work done per round | 130 to 139 thousand | 125 to 128 thousand |
| A 0.4 s ELF job sent while 5 busy threads run | 7.3 s: it waits for the busy job to end | 0.40 to 0.49 s |
| The same with 8 busy threads | not measured in this session; 7.0 s before | 0.41 to 0.59 s |

- A job that starts runs ahead of the jobs already lowered for its first
  half second, which is why a short job no longer waits.
- Not solved: jobs that all stay busy for long, with more threads between
  them than the loader has CPUs, do not take turns. Whichever thread has a
  CPU keeps it until it blocks or its job ends. Making them take turns is
  what needed the priority changed in a loop.
- `make console-test`: 36 cases passed, among them a job whose three
  threads report priority 749 at the end.

## Daemon 0.7.0 — Output While the Job Runs

`make console-test` (38 cases), the two new ones:

- A script that prints, computes for 1.5 s and prints again: the first
  line reached the PC after 0.26 s, the second with the result at 1.51 s.
- An ELF job that prints four lines 300 ms apart: they arrived at 0.42,
  0.69, 0.99 and 1.34 s, the result at 1.59 s, exit code 5.

Through the MCP server against the console: a background script job that
prints once a second for 4 s was read in two calls (one line after 2 s,
the other three when it ended), with a foreground job answered in 14 ms
in between; a second job that never ends was stopped, and the daemon then
counted no job running.

## Native Code Against a Script, Roughly

From figures already above, same console, same session: one thread of
`job_spin` did 8,517 to 8,542 chunks of 20,000 square-root iterations in a
second, about 170 million iterations a second. The script loop used
throughout (30 million `Math.sqrt` iterations) took 2.7 to 3.0 s, 10 to 11
million a second. Native code is about 15 times faster. The loops are not
the same code, so take it as an order of magnitude.

## Daemon 0.5.1 — After the Restart

`make console-test` right after the console was restarted and jailbroken
again, with the daemon as one of the first payloads (pid 86): 35 cases
passed, among them status answered with all 16 connections taken.

| What | Result | Before the restart (0.4.0 figures above) |
|---|---|---|
| 30-million-iteration `Math.sqrt` loop, one job | 3.0 s | 3.6 to 4.2 s |
| 4 jobs at once | 3.5 times the work of one job; slowest job 0.85 | 2.7 to 2.8 times; 0.65 to 0.68 |
| 8 jobs at once | 4.8 times; slowest job 0.38 | 4.5 to 4.8 times; 0.53 to 0.54 |
| 16 jobs at once | 6.6 times; slowest job 0.30 | 7.2 to 7.4 times; 0.41 to 0.44 |
| Slowest status call while jobs ran | 17 ms | 29 to 140 ms |
| Upload and download of 8 MiB | 8 MiB/s each | 9 and 6 MiB/s |

One run. A job alone is a third faster than late in the previous session,
which fits the note above that jobs had slowed down as that session went
on; whether the cause is the console's uptime or the other payloads that
were running then is not known. The ratios for 8 and 16 jobs are against
that faster single job, so in absolute terms they did more work than
before, not less.

## p15_netout — Outbound Network and Name Resolution

Run through the daemon, console at the home screen, on the home network.

- TCP connection to a literal public address (`1.1.1.1`, ports 443 and
  80): ✅ connected in 6 ms each
- `getaddrinfo` for `example.com` and `registry.npmjs.org`: ✅ one IPv4
  address each, in 29 and 19 ms. No IPv6 address came back; whether the
  network or the console leaves it out was not looked into.
- Plain HTTP request to `example.com`: ✅ `HTTP/1.1 200 OK`
- TCP connection to port 443 of the npm registry: ✅ 7 ms. TLS was not
  tried: there is no TLS library in the probe.
- **Conclusion: a payload has outbound TCP and DNS through the libc
  resolver.** Nothing on the console side stands between a runtime and
  the internet.

## p16_ipc — Pipes, Socket Pairs, kqueue Filters, Own Shared Library

Run through the daemon. Everything acts on the probe's own process.

- `pipe`, `pipe2(O_CLOEXEC | O_NONBLOCK)`, `O_NONBLOCK` with `EAGAIN` on
  an empty read, `FD_CLOEXEC`, `dup2`, end-of-file when the write end
  closes: ✅
- `socketpair(AF_UNIX, SOCK_STREAM)`, both directions: ✅
- A Unix-domain socket bound to a path: ❌ `bind` to
  `/data/ps5-worker/p16.sock` gives `EOPNOTSUPP` (errno 45). Only that
  one path was tried, so it may be the filesystem of `/data/` and not
  Unix sockets as such.
- kqueue: `EVFILT_READ` and `EVFILT_WRITE` on a pipe, `EVFILT_USER`
  (register, trigger, receive), `EVFILT_TIMER` (50 ms), `EVFILT_VNODE`
  (fires on a write to a watched file): ✅ `EVFILT_SIGNAL` registers; no
  signal was raised.
- A shared library built with the SDK (`probes/lib_p16.so`), uploaded to
  `/data/ps5-worker/` and loaded with `dlopen` by its path: ✅ `dlsym`
  finds its functions, and they run, including one that calls the C
  library (`strlen`) and one that calls the kernel library (`getpid`).
  `dlclose` fails with `error_code=0xffffffff`; the library stays loaded
  until the process ends.
- **Conclusion: what an event loop such as libuv uses inside one process
  is there, and so is run-time loading of a library of our own, which is
  what a Node.js native addon is.** Open: Unix sockets at a path, and
  everything about starting another process.

## p17_fork — Creating a Child Process

Run through the daemon, once, with the owner's go-ahead. The console
answered before and after, and a script job ran normally afterwards.

- `fork()` in a payload: ✅ it returned a child pid (202, the parent was
  201).
- The child ran: it wrote its own pid to a pipe it had inherited (202,
  the same number the parent got) and left with `_exit(7)`.
- The parent saw the pipe close and `waitpid` reported exit code 7.
- **Conclusion: a payload can create a child process that is a copy of
  itself, pass it descriptors and collect its exit code.** Not tried:
  `execve` in the child, which is what turns a copy into another program
  and is not expected to work for our ELFs (see ROADMAP.md, phase 7);
  `fork` from a process with several threads; more than one child.

## p18_exec, p19_mounts — A Child Becoming Another Program

Probe 18 run through the daemon, once, with the owner's go-ahead. The
console answered before and after, and a script job ran normally
afterwards.

- One `fork`, then in the child `execve` of `job_exit7.elf`, built with
  the SDK and uploaded to `/data/ps5-worker/`: ❌ `EACCES` (errno 13).
  The child then left with the code that means "execve failed", and the
  parent collected it.
- **The run does not settle the question.** Probe 19 (read-only) shows
  the file had mode 644: an upload through the daemon gives no execute
  permission, and a FreeBSD kernel refuses such a file with exactly this
  error, for root too. So the refusal has an ordinary explanation, and
  what the console does with an executable SDK ELF is still unknown.
- Probe 19 also shows that `/data` is not mounted `noexec`: it is `nullfs`
  over `/user/data`, flags 0x1000. Of 1100 mount points, 1083 are under
  `/mnt/sandbox/`, of which 638 are `noexec`; none of the other 17 is.
- Second run, with the owner's go-ahead, once, the probe now setting
  mode 755 on the file first: ❌ `ENOEXEC`, "Exec format error" (errno 8).
  The child left with the "execve failed" code, the parent collected it,
  and the console answered before and after.
- **Conclusion: the kernel does not take an ELF built with the SDK as a
  program for `execve`.** A payload can make a copy of itself with
  `fork`, but turning a process into another program needs what the ELF
  loader does. ROADMAP.md, phase 7, lists the ways around it.

## p20_vmem — Memory the Way a JIT Engine Uses It

Run through the daemon, once, with the owner's go-ahead. About thirty
system calls on the probe's own process. The console answered before and
after, and a script job ran normally afterwards.

- Reserving address space with no access (`PROT_NONE`): 1 GiB ✅, 4 GiB
  ✅, 16 GiB ❌ `ENOMEM`. Larger sizes were not tried, and neither was
  anything between 4 and 16 GiB, nor two reservations held at once.
- 4 GiB aligned to 4 GiB with `MAP_ALIGNED(32)`: ✅ at `0x300000000`.
- Inside a 4 GiB reservation, `mprotect` on a part of it: no access to
  read-write ✅ (1 MiB written), read-write to read-execute ✅ (the code
  ran), back to read-write and to read-execute again ✅ (the changed code
  ran), read-write-execute at once ✅.
- `mprotect` on 4 KiB, a quarter of a page: accepted. What range it
  changed was not checked.
- Giving memory back: `madvise(MADV_FREE)` ✅, `mprotect` to no access
  ✅, fresh no-access pages mapped over the range with `MAP_FIXED` ✅.
- `sceKernelAvailableFlexibleMemorySize` read 8164 MiB at every point:
  with 4 GiB reserved, with 1 MiB in use, and after giving it back. So
  that figure says nothing about what a reservation costs, and it did not
  move for 1 MiB of use either.
- **Conclusion: a 4 GiB aligned reservation with pages switched between
  writable and executable works, which is the shape of V8's heap cage
  and code space. A reservation of 16 GiB does not, so anything in an
  engine that wants tens of gigabytes of address space (V8's sandbox,
  the guard regions it puts around WebAssembly memories) has to be
  switched off or made smaller.** Which V8 settings that means was not
  looked up yet.

## libuv 1.51.0 — First Build and a First Program

libuv is the event loop Node.js is built on. Version 1.51.0 was built
with the SDK on the PC and one program linked against it ran once on the
console. The copy of libuv with the changes and the program are not in
this repository yet.

Building:

- Configured with `prospero-cmake` as a static library. 35 of 36 files
  compiled unchanged.
- `src/unix/thread.c` did not: it calls `pthread_setname_np` and
  `pthread_getname_np`, and the SDK's header has the older names. Fixed
  by taking the branch libuv already has for OpenBSD (two lines).
- Linking a program failed on five functions the SDK does not have:
  `accept4`, `dup3`, `pthread_get_name_np`, `setproctitle`, `ttyname_r`.
  Small stand-ins were written: the first two with `accept`/`dup2` and
  `fcntl`, the other three doing nothing.

Run on the console (one program, once):

- Event loop on kqueue, repeating timer (3 ticks 100 ms apart) ✅
- Thread pool work item ✅
- File open, write, read, close, unlink in `/data/ps5-worker/` ✅
- `uv_getaddrinfo` on `example.com` ✅, then `uv_tcp_connect` to it ✅
- `uv_available_parallelism`: 16 ✅
- `uv_cpu_info` ❌ "no such file or directory"
- `uv_exepath` ❌ "no such file or directory"
- `uv_get_total_memory`, `uv_get_free_memory`: both 0 ❌
- `uv_cwd`: `/`
- **Conclusion: the core of libuv (loop, timers, thread pool, files,
  DNS, TCP) works on the console with small changes. Three calls that
  ask the system about itself do not and need console-specific code;
  Node uses them for `os.cpus()`, `process.execPath` and
  `os.totalmem()`.** Not tried: libuv's own test suite, pipes, child
  processes, signals, UDP, file watching, TTY.

## libuv 1.51.0 — Its Own Tests on the Console

libuv's test suite has 446 tests. 335 of them were run on the console,
one ELF job per test, with a status check every 20 tests. The console
answered at every check (42 to 46 °C, free memory unchanged, no job left
behind) and at the end.

Left out on purpose, 111 tests:

- 74 that start processes, send signals, or change priority, CPU
  affinity or limits. These act on the kernel in ways that need the
  owner's go-ahead first, and were not run.
- 29 that need a second helper process, which an ELF job cannot start.
- 3 that need a terminal and 5 that need UDP multicast.

Result, with the console-specific code below and the corrected system
call stubs (probe 22): **298 pass, 5 do not apply, 32 fail.** Before the
corrected stubs: 295, 4, 36. No test that passed before fails now.

Console-specific code written for libuv, all under `__PROSPERO__`:

- Thread names through `pthread_set_name_np` and `pthread_getname_np`.
- `accept4` and `dup3` made from `accept`/`dup2` plus `fcntl`;
  `setproctitle` and `ttyname_r` as stand-ins.
- `uv_get_total_memory` and `uv_get_free_memory` from the console's
  flexible-memory figures; `uv_cpu_info` that tolerates the missing model
  name and per-CPU times.
- `uv_resident_set_memory` asking the kernel for the record size first
  (probe 23).
- `uv_loadavg` reporting zeros, since the console has no load average.
- File times set through `utimes`/`futimes`/`lutimes`, because the kernel
  refuses `utimensat` and `futimens` (probe 22).

Why the 32 fail. Every one is something the console does not have, not a
fault in the event loop:

- **Unix sockets bound to a path, 10 tests** (`pipe_*`, `handle_fileno`,
  `udp_send_unix`): `bind` in `/tmp` is refused with `EACCES`, and in
  `/data/` with `EOPNOTSUPP` (probe 21). Socket pairs work (probe 16).
- **Symbolic links and hard links, 6 tests** (`fs_symlink`, `fs_link`,
  `fs_chown`, `fs_file_loop`, `fs_fstat_st_dev`, `fs_lutime`):
  `EOPNOTSUPP` in `/data/` (probe 21).
- **Access time, 3 tests** (`fs_utime`, `fs_futime`, `fs_utime_round`):
  `/data/` keeps the modification time a program sets but not the access
  time (probe 21).
- **No user database, 5 tests** (`get_passwd`, `get_passwd2`,
  `get_group`, `homedir`, `platform_output`): `getpwuid` finds nothing
  and `HOME` is not set (probe 23).
- **Eight others**: `gethostname` (the host name is empty),
  `getnameinfo_basic_ip6` (no IPv6), `tcp_reuseport` and `udp_reuseport`
  (`SO_REUSEPORT` refused), `watcher_cross_stop` (binding its many UDP
  sockets fails part way), `fs_statfs` (the file system reports more
  free file slots than it has in total), `dlerror` (the loader's error
  text does not name the file), `fs_realpath` (`realpath` of a missing
  file returns a path instead of failing).

`uv_exepath` still fails: a payload loaded from a socket has no path on
disk. Left as it is.

## p21_fs — What the Writable File Systems Allow, and the Process Limits

Run through the daemon. It works inside a directory it creates and
removes, with files of a few kilobytes.

Limits of a payload process: 13952 open files, 1604 processes, a 2 MiB
stack, 32 GiB of data, unlimited address space. 7 descriptors are open
at start. uid 1, effective uid 0, `HOME` unset, working directory `/`.

| | `/data/` | `/system_tmp`, `/mnt` |
| --- | --- | --- |
| File system | nullfs over Sony's "bfs" | tmpfs |
| Free space | 167 GB | 0 MiB and 1 MiB |
| Create, write, fsync, rename, truncate | ✅ | ✅ (until full) |
| Symbolic link | ❌ `EOPNOTSUPP` | ✅ |
| Hard link | ❌ `EOPNOTSUPP` | ✅ |
| Named pipe (`mkfifo`) | ❌ `EOPNOTSUPP` | ✅ |
| Unix socket bound to a path | ❌ `EOPNOTSUPP` | ✅ |
| Set modification time | ✅ | ✅ |
| Set access time | ❌ accepted, but reads back as "now" | ✅ |
| `chmod`, `flock`, `fcntl` lock, shared `mmap` | ✅ | ✅ |
| Case-sensitive names, 204-character names | ✅ | ✅ |

- **Conclusion: the only place with room has no symbolic links, no hard
  links, no named pipes and no Unix sockets on a path. The places that
  have them have no room.** A `node_modules` tree laid out by pnpm is
  made of symbolic links and hard links, so it cannot be copied to the
  console as it is. The other mounted file systems (`/system_data`,
  `/mnt/rnps`, both ufs) were not written to.

## p22_errconv — Do the File Functions Report Failure the Usual Way?

In libuv's tests `symlink` came back with 45, not -1. This probe calls 31
path functions on a path whose directory does not exist and 16
descriptor functions on a descriptor that is not open. It creates
nothing.

- With the SDK as it is: **17 of the 47 return the error number itself,
  as a positive value, and leave `errno` alone**: `chown`, `lchown`,
  `link`, `symlink`, `readlink`, `lutimes`, `utimensat`, `statfs`,
  `mkfifo`, `openat`, `fstatat`, `unlinkat`, `mkdirat`, `renameat`,
  `fchown`, `futimens`, `dup`. A caller that checks for `-1` or `< 0`
  reads every one of those failures as success: `dup(999)` "returns
  descriptor 9".
- Cause: one object in the SDK's `libc.a`, `syscalls.o`, defines 233
  functions as a bare system call with no check of the carry flag, which
  is how the kernel says "this failed". The functions the console's own
  `libkernel` exports (`open`, `stat`, `read`, `write`, `rename`, …)
  are not affected. The 233 include `fork`, `vfork`, `wait4`, `ppoll`,
  `setsid` and `ptrace`.
- Fix tried: an object with the same 233 names, each checking the carry
  flag and setting `errno`, generated from the SDK's own list and linked
  ahead of `libc.a`. With it, **45 of the 47 answer the usual way**.
- The two left are the kernel's own answer: `utimensat` fails with
  `EACCES` and `futimens` with `ESRCH` whatever they are given. A program
  has to use `utimes`, `futimes` and `lutimes` instead.
- The corrected stubs and their generator are in the port's repository
  (`ps5-node-port`, `kit/`). Reported to the SDK project as
  [ps5-payload-dev/sdk#97](https://github.com/ps5-payload-dev/sdk/issues/97).

## p23_procinfo — What a Process Can Learn About Itself

Read-only, this process only.

- Process record (`kern.proc.pid`): the kernel's record is 1096 bytes,
  the SDK's `struct kinfo_proc` 1088. Asking with the SDK's size fails
  with `ENOMEM`; asking for the size first works, and `ki_pid`,
  `ki_ppid`, `ki_comm` ("payload.elf") and `ki_rssize` read sensibly.
- Memory in use: `ki_rssize` said 3872 KiB before and after the probe
  touched 64 MiB from `malloc`, and `getrusage` the same. **Memory from
  `malloc` is not counted in the process's resident size**, so a runtime
  that reports its memory from these figures under-reports.
- Pages are 16 KiB (`getpagesize`).
- Load average: none. `sysctl vm.loadavg` fails with `ENOENT` and
  `getloadavg` returns -1.
- Host name: empty.
- User database: `getpwuid(1)` finds nothing.

## Node.js 24.11.1 — First Steps of the Build

On the PC only. What ran on the console is in the sections after this
one.

- Node 24.11.1 bundles V8 13.6 and libuv 1.51.0, the same libuv as above.
- Node's `configure` accepts `--dest-os=freebsd --cross-compiling` with
  the SDK's compiler as the target compiler and the PC's clang for the
  tools that run during the build. Its build files assume that those
  tools and the result are for the same system, so two of them
  (`tools/v8_gypfiles/v8.gyp`, `deps/uv/uv.gyp`) were changed to build
  the tools for Linux.
- V8's base library (`v8_libbase`) and libuv then compile for the console
  with no change to V8's source, given one stand-in header
  (`<malloc.h>`, which the console's C library refuses).
- V8's configuration in Node: the sandbox is off and pointer compression
  is off, so nothing asks for the 16 GiB reservation the console refuses
  (probe 20). WebAssembly's guard regions were not looked at yet.
- Node's ninja generator fails for a cross build ("multiple rules
  generate ... js_protocol.stamp"); the default make generator works.
  `GYP_DEFINES=host_os=linux` is needed alongside the two changed files.
- The SDK's compiler refuses the `preserve_most` calling convention V8
  uses for a few slow paths; it is switched off for the console in
  `deps/v8/include/v8config.h`, one line.
- For a target system V8 has no name for, `V8_TARGET_OS_LINUX` ends up
  defined on the PC, and defined empty, so `#if V8_TARGET_OS_LINUX` in
  two WebAssembly files does not preprocess for the PC-side tools. They
  were changed to `#ifdef`/`defined()`.
- The PC-side `mksnapshot` needs `-latomic`; Node's build files add it
  only when the target is Linux.
- The final link asks for `-lutil -lkvm -lm`, which the SDK does not
  have (its C library carries the math functions), and for two functions
  the SDK declares but does not provide, `dl_iterate_phdr` and
  `initgroups`. The port's kit supplies empty libraries and the two
  functions.
- Two things about the build itself: gyp's Makefile tests `ifdef V`, so
  `V=0` still means verbose; and the rule that archives V8's largest
  library puts about 900 absolute object paths in one shell argument,
  which Linux caps at 128 KiB, so the tree must live under a short path
  (or be built through a short symbolic link with `builddir_name=`).
- With those the whole tree builds and links: about 4,000 object files
  and a `node` of 79 MB (no OpenSSL, no ICU, no inspector).

## p24_vmhint — Address Hints and Trimming a Mapping

Run through the daemon, once, after V8 stopped on the console with
"MemoryChunk allocation failed during deserialization". About thirty
system calls on the probe's own process, on at most 1 MiB. The console
answered before and after.

- `mmap` with a suggested address (no `MAP_FIXED`): at `0x40000000`,
  `0x100000000` and `0x1000000000` (64 GiB) the console gave exactly that
  address ✅; at `0x800000000` it gave the next page ✅. At
  `0x10000000000` (2^40) and every larger value tried, up to
  `0x3ffff0000000`, it failed with `ENOMEM` ❌, for no-access and for
  read-write mappings alike. Nothing between 2^36 and 2^40 was tried.
- So on this console a hint the kernel cannot honour is an error, not a
  suggestion. V8 picks random hints up to 2^46 on x64, which is why its
  first allocation failed.
- Handing back the start and the end of a mapping with `munmap` while
  keeping the middle ✅, then `mprotect` on the kept part to read-write
  (written to), read-only and no access ✅.

## V8 13.6 — First Run on the Console

A small embedder (`v8_hello`, in the port's repository) that starts V8,
runs ten short scripts and prints what each returns. Run through the
daemon as an ELF job, one run per line below; the console answered
before and after each. V8 is the one inside Node 24.11.1 (13.6.233.10),
built as described above: sandbox off, pointer compression off.

| Run | Result |
|---|---|
| `--jitless`, V8 unchanged | Stops in `V8::Initialize`: "Check failed: 0 == address % CommitPageSize()" in `OS::SetDataReadOnly`. V8 write-protects its flags, which it aligns to `kMinimumOSPageSize`, 4 KiB on x64; the console's pages are 16 KiB. |
| `--jitless --no-freeze-flags-after-init` | Gets past that, then "Fatal JavaScript out of memory: MemoryChunk allocation failed during deserialization". Cause: the address hints (probe 24). |
| same, with the hint range changed | All scripts run: arithmetic, strings, JSON, a regular expression, 200,000 objects, BigInt, typed arrays, `Date`. `fib(30)` in 122 ms in the interpreter. `WebAssembly` is not defined, as expected without a JIT. |
| `--no-freeze-flags-after-init` (JIT on) | All scripts run, WebAssembly included (a module compiled and called). `fib(30)` in 15 ms. Heap limit V8 chose: 1592 MiB. |

- Two changes to V8 made it work, both in `src/base`: hints are kept
  between 32 and 64 GiB and a failed hinted `mmap` is tried again without
  a hint (`platform-posix.cc`); and `kMinimumOSPageSize` is 16 KiB for
  the console (`build_config.h`). The second one is written but was not
  on the console yet when this was recorded: the runs above used the
  flag instead.
- The startup snapshot is made on the PC, whose pages are 4 KiB, and it
  loads on the console as it is.
- Not measured: which CPUs the runs landed on (half of them run at a
  quarter speed), anything under memory pressure, WebAssembly beyond one
  tiny module, more than one isolate.

## Node.js 24.11.1 — First Run on the Console

`node` as an ELF job. A payload gets no arguments and no environment, so
the port's `node_main.cc` reads them from a text file on the console
(`/data/ps5-node/args`, one argument per line) and by default starts
Node without its signal handlers and without raising the open file
limit. Two runs, the console answering before and after each. This build
has no OpenSSL, no ICU and no inspector.

- `node -e 'console.log(...)'` printed
  `hello from node v24.11.1 freebsd x64 2`, exit code 0.
- A tour script, 18 checks, 16 pass:
  - ✅ `process` (pid, cwd `/`, 0 environment variables; `execPath` is
    just `node`), `os` (16 CPUs, 8.0 GiB; `hostname` is empty and
    `userInfo`/`homedir` throw, as probe 23 predicted), timers and
    promises (a 50 ms timer took 51.4 ms), `fs` sync and async with
    streams (4 MiB written, piped and read back in `/data`), gzip and
    brotli, a TCP echo and an HTTP server on loopback reached with
    `http.get` and with `fetch`, `dns.lookup('localhost')`, a worker
    thread, WebAssembly, dynamic `import()`.
  - ❌ `crypto` and a check that touches `globalThis.crypto`:
    `ERR_NO_CRYPTO`, because this build left OpenSSL out.
- Node was 0.13 s old when the script started (no startup snapshot), and
  used 70 MiB (resident) at that point.
- Three CPU-bound checks, one run each, next to the same Node version on
  the PC that built it (a desktop, 12 threads). One run is not a
  benchmark, and which console CPUs it used is not known:

  | Check | Console | PC |
  |---|---|---|
  | `fib(35)` | 132 ms | 103 ms |
  | Sort 1,000,000 doubles | 110 ms | 80 ms |
  | JSON round trip, 5.7 MiB | 229 ms | 92 ms |

- Each run took about 15 s end to end, nearly all of it sending the
  79 MB file to the console; the script itself ran in 1.4 s.
- Not run in this first pass: anything that starts a process
  (`child_process`), sends a signal, or Node's default start-up (signal
  handlers, raising the open file limit). The next section has the
  start-up and one spawn; sending signals is still not run.
- Not measured with this build: HTTPS and anything else that needs
  OpenSSL, and `Intl`. The build with both is two sections down.

## Node.js 24.11.1 — Default Start-up and One Spawn

Run 2026-12-24 with the owner's agreement, each once, with the same
binary as the section above. The daemon answered before and after each
run, with the same free memory.

- A read-only run first, for the limits Node sees (from
  `process.report`): open files 13,952 soft and hard, processes 1,604,
  stack 2 MiB, data segment 32 GiB, address space unlimited.
- **Default start-up** (the launcher lines `--ps5-signals` and
  `--ps5-rlimit`): Node starts and runs as before. It resets the
  dispositions of signals 1 to 31 in its own process and installs its
  SIGINT and SIGTERM handlers. It changes no limit: the open-file limit
  is already at its maximum, so the code that raises it has nothing to
  do. Whether the handlers work was not tested; no signal was sent.
- **One `child_process.spawn`** of an ELF built for the console
  (`/data/ps5-worker/job_exit7.elf`, mode 755):

  ```
  [9 ms] calling spawn
  [25 ms] spawn returned, child pid undefined
  [27 ms] event error: ENOENT spawn /data/ps5-worker/job_exit7.elf errno -2
  [32 ms] event close: code -2, signal null
  [2139 ms] after: file ok, worker 42, rss 77 MiB
  ```

  - `fork` works from Node, a process with several threads and JIT
    memory: the child was created, failed to become the program, told
    the parent why and exited; the parent collected it.
  - The kernel refuses the program, as in probe 18. The error that
    reaches JavaScript is `ENOENT`, not the "Exec format error" probe 18
    got from `execve`. Likely cause, not checked: libuv calls `execvp`,
    which after "Exec format error" tries the file as a shell script,
    and there is no shell.
  - Node went on working afterwards: a file written and read, a worker
    thread started and answered.
- What it means: stock `child_process` (`spawn`, `exec`, `fork`) cannot
  start anything on the console. Parallel work inside Node has to use
  worker threads, which work. Starting a second Node would need a
  change in how libuv starts a child (`fork` without `execve`, or the
  ELF loader); neither was tried.

## Node.js 24.11.1 — The Build With OpenSSL and ICU

Run 2026-12-24, three runs, each once, the daemon answering before and
after each with the same free memory. The build has OpenSSL 3.5.4 and
ICU 77.1 with full data, still no inspector: a 126 MB ELF. It has the
page-size fix compiled in, and the argument file no longer carries
`--no-freeze-flags-after-init`.

- `node -e` printed
  `hello from node v24.11.1 3.5.4 77.1 1.234,5` (OpenSSL and ICU
  versions, and a number formatted for pt-BR), exit code 0.
- The tour of the first run: **18 of 18** checks pass, the two that
  needed the crypto module included.
- A second script, 12 checks for what the build adds: **12 of 12** pass.
  - Hashes and HMAC (52 hashes and 134 ciphers listed), random bytes
    and UUIDs, an AES-256-GCM round trip, Ed25519 and RSA-2048 key
    generation with sign and verify, PBKDF2 and scrypt, WebCrypto.
  - `Intl` in pt-BR: a long date, currency, collation, plural rules and
    the segmenter.
  - TLS 1.3 on loopback and an HTTPS server on loopback, with a
    throwaway certificate.
  - One HTTPS `fetch` to the internet: status 200 in 121 ms, the
    certificate checked against Node's 146 bundled roots. The console's
    clock was within a few minutes of the PC's.
- Node was 0.15 to 0.18 s old when the script started and used 113 MiB
  (resident) at that point, against 70 MiB for the build without ICU.
- Each run took about 21 s end to end, nearly all of it sending the
  126 MB file; the scripts ran in 1.5 s and 0.7 s.
- One run each, next to the same Node version on the PC:

  | Check | Console | PC |
  |---|---|---|
  | `fib(35)` | 138 ms | 103 ms |
  | Sort 1,000,000 doubles | 106 ms | 80 ms |
  | JSON round trip, 5.7 MiB | 229 ms | 92 ms |
  | SHA-256 of 64 MiB | 1,252 MiB/s | 313 MiB/s |
  | PBKDF2-SHA-256, 100,000 rounds | 25 ms | 178 ms |

  The console is ahead on the two SHA-256 rows. Likely cause, not
  checked on the console: its CPU has SHA instructions, and the PC's
  has none.
- Not measured: npm packages, long runs, memory growth, many workers,
  HTTPS under load, the inspector.

## p25_stdio — What a Job's Standard Streams Are

Run once through the daemon, to find a way to hand arguments to an ELF
job (the loader starts a payload with none).

- Descriptors 0, 1 and 2 of a job are one and the same TCP stream
  socket: the loader's end of the connection the daemon opened to it.
  This end is `127.0.0.1` port 9021; the other end is `127.0.0.1` and
  the port the daemon's socket got (56241 in this run).
- So the port a job reads with `getpeername(1)` names the job, and the
  daemon knows it before the job exists.
- Standard input cannot carry the arguments: the loader starts the
  program when the bytes of the ELF stop coming, which means the daemon
  has already closed its sending side.

## Daemon 0.8.0 — Running a Stored ELF With Arguments

Two new requests, `PS5D_EXEC_FILE` and its streaming twin, run an ELF
that is already in `/data/` instead of one sent with the request, and
take a block of arguments (text, one per line, up to 1 MiB). The daemon
writes the block to `/data/ps5-worker/jobs/<port>.args`, `<port>` being
its end of the loader connection, before it sends the ELF, and removes
the file when the job ends. A job without arguments has no file.
`probes/job_args.c` is a job that prints its file.

Checked on the console, each once (`ps5ctl.py run`):

- a stored 115 KB ELF with three arguments, one with a space and one
  with accents, prints the three lines and exits 0, in 0.29 s;
- the same without arguments, and the same ELF sent the old way, print
  `job_args: no file`;
- a path that does not exist is an error and the daemon goes on;
- four jobs started at the same moment each saw their own arguments.

The whole console suite (`make console-test`) was then run once against
0.8.0: all 42 cases pass in 65 s, the four new ones among them, and the
daemon is the same process afterwards with nothing left running. On the
PC: 130 daemon tests and 33 MCP server tests pass.

## Node.js 24.11.1 — Stored on the Console: Start Time, Workers, Files, TypeScript

2026-12-24, with the daemon above. The Node launcher now looks for the
per-job arguments file first and falls back to `/data/ps5-node/args`.
Details, scripts and tables are in the port's repository
(`tests/node/README.md` there); the numbers that matter here:

- **A run from the stored binary takes 7 to 8 s end to end**, against
  21 s when the 126 MB ELF crosses the network each time. Both tours
  pass again (18 of 18, 12 of 12). About 6.3 s pass before Node's
  `main` runs, whatever the script; the 115 KB job above takes 0.3 s,
  so that time goes with the size of the ELF. Not split yet between the
  daemon reading the file, the loopback copy and the loader.
- **Worker threads: 11 with stock V8, and the 12th cannot start.** V8
  reserves 512 MiB of address space for the code of each isolate. With
  128 MiB per worker 16 of 16 started, with 64 MiB 24 of 24. The
  process had about 200 MiB resident and the console 8 GiB free when
  the 12th failed ("Failed to reserve virtual memory for CodeRange"),
  so the limit is on what a process may reserve, which fits probe 20
  (a 4 GiB reservation works, 16 GiB is refused). The port now gives
  workers 128 MiB by default. The limit itself is not measured.
- **Creating files in `/data` is slow; reading them is not.** Per call:
  `mkdir` 12.3 ms, `open` that creates a file 4.1 ms, the first `write`
  2.9 ms, `unlink` 5.0 ms; `stat` 0.03 ms and reading a small file
  0.07 ms. A 32 MiB file is written at 146 MiB/s. A real `node_modules`
  of 4,288 files (55 MiB), sent as one 16 MB archive and unpacked there
  by a Node script, took 33.2 s (129 files a second; 0.28 s on the PC)
  and arrived identical (same SHA-256 over paths and contents). Reading
  all of it back took 0.73 s (0.27 s on the PC). From several threads
  the rate about doubles and no more: 128, 252, 287 and 229 files a
  second with 1, 4, 8 and 16 threads.
- **The TypeScript 5.9.3 compiler runs**: it compiles a small file, the
  output runs, and a type error is reported with exit code 2.
  Type-checking that file took 2.9 s inside Node (about 1 s for the
  whole command on the PC). TypeScript 7 cannot run: it is a native
  program per platform, and the console starts no other program.
- Seen once, not again in three more runs: a job started a few seconds
  after one that had died with 11 workers alive aborted inside V8
  ("Check failed: 12 == errno").
- Not measured here: a project with dependencies, workers under load
  (an ELF job runs on five CPUs). The test runner is the next section.

## Node.js 24.11.1 — vitest on the Console, One Test Thread

2026-12-24. A demo package (two TypeScript files, nine test files, 51
tests) with vitest 4.1.0, vite 8.4.6 and rolldown 1.6.0, sent as one
archive (821 files, unpacked in 6.7 s, tree hash equal to the PC's).
The package, the preparation script and the commands are in the port's
repository (`tests/vitest/` there).

- The bundler's native part is a Linux file the console cannot load.
  Its WebAssembly build loads instead: 0.3 s to load, 58 ms to transform
  a small TypeScript file (PC: 0.19 s and 24 ms). The shared WebAssembly
  memory it asks for (1 GiB, ceiling 4 GiB) is granted.
- With one test thread reused for every file, all 51 tests pass. vitest
  reports 2.45 s (PC, same settings: 0.9 s); the whole command takes
  11.7 s, about 6.3 s of it before Node starts.
- With two test threads the run fails, twice out of two: V8 cannot
  reserve the code range of the new worker threads, and Node ends itself
  (exit code 137). Lowering the WebAssembly memory's ceiling to 1 GiB
  does not change that. The console answered before and after each run,
  with the same temperatures and free memory.
- Not explained at the time: the reservations involved are far smaller
  than the eleven of 512 MiB that fit in the section above, and sixteen
  worker threads start in a Node that has not loaded the bundler.
- Explained and fixed later the same day; two and four test threads now
  pass. See the sections from p26_vmlimit to "Worker Threads After the
  Three Fixes" below.
- Not measured: a real project.

## p26_vmlimit — How Much a Process Can Map

2026-12-24, run once with the owner's ok. The probe maps anonymous
memory without an address hint, in chunks of one size, until the console
refuses or the probe's own cap is reached, then unmaps everything before
the next case. It never writes to the memory.

| Case | Chunks granted | Total | Ended by |
|------|----------------|-------|----------|
| A: no access, 512 MiB | 13 | 6656 MiB | refusal (`ENOMEM`) |
| B: no access, 128 MiB | 53 | 6784 MiB | refusal |
| C: no access, 16 MiB | 429 | 6864 MiB | refusal |
| D: read-write, 128 MiB | 48 | 6144 MiB | the probe's cap |
| E: no access, 128 MiB, while holding 1 GiB read-write | 45 | 5760 MiB | refusal |
| F: no access, 128 MiB, while holding 4 GiB read-write | 21 | 2688 MiB | refusal |
| G: read-write-execute, 64 MiB | 32 | 2048 MiB | the probe's cap |
| B again | 53 | 6784 MiB | refusal |

- Every mapping without a hint lands in one window that starts at the
  program image: `[0x200c7c000, 0x3adc7c000)` at the widest, about
  6.8 GiB. Mappings are placed one after another in it.
- A reservation with no access counts the same as memory that can be
  written: 1 GiB held read-write leaves 1 GiB less to reserve, 4 GiB
  leaves 4 GiB less.
- The number of mappings was not the limit here: 429 of 16 MiB fit.
- The "flexible memory" counter stayed at 8164 MiB through every case.
  It does not move when memory is mapped without being written.
- So a process on this console has about 6.8 GiB for everything it maps
  this way, used or only reserved. The earlier limit of eleven V8
  isolates at 512 MiB of code range each fits that window filling up.
- Not measured: whether mappings placed outside the window by a hint
  come out of the same total.

## Node.js 24.11.1 — WebAssembly Memories and the Mapping Window

This build of V8 has no trap handler, so a WebAssembly memory reserves
its whole maximum. A module of a few kilobytes that declares a 4 GiB
maximum, or none, then takes more than half of the window above; two of
them, or one in each worker thread, do not fit.

The port changes the rule for the console (`wasm-objects.cc`): a memory
that is not shared reserves its initial size plus 16 MiB and grows by
copy, as V8 already does on 32-bit systems; a shared memory cannot move,
so it keeps the maximum its creator chose.

`tests/node/wasm-memory.js` in the port's repository checks it on the
console: twelve memories that each declare a 4 GiB maximum are created
and kept (each maps 16 MiB), one grows to 100 MiB with its contents
kept, and three shared memories of 1 GiB and eight worker threads fit
next to them. Peak mapped: 5860 MiB, nothing refused. The script was
not run on the console with the unpatched build.

## The SDK's Path for Executable Memory Is Not Safe With Threads

Found with vitest and two test threads, after the change above: V8 got
`EPERM` from `mprotect` on a 128 MiB code range it had just reserved,
and Node ended itself.

Read from the SDK's source: its `mmap` and `mprotect` do not ask the
kernel for executable memory. When `PROT_EXEC` is requested they call
`kernel_mprotect`, which walks the kernel's tree of the process's
mappings from user space, through one pair of sockets and one pipe the
whole process shares, with no lock, and writes the protection of each
entry directly. `dlopen`, `dlsym`, `dlclose` and `dladdr` read kernel
memory the same way. Two threads in there at once can move each other's
target address; and even one thread can miss an entry while the kernel
reshapes the tree for a mapping made elsewhere, which the SDK reports
as `EPERM`.

The port's kit (`kit/src/ps5-vmlock.c`) puts one lock around `mmap`,
`munmap`, `mprotect`, `madvise` and the four library calls, and repeats
a request for executable memory that came back with `EPERM`, up to 50
times. Measured on the console:

- a small test (`tests/kit/vmlock.c`: executable memory mapped and run,
  four threads mapping at once) passes;
- with `PS5_VM_TRACE` set, Node prints each retry. In the runs of this
  day a refused request passed at the first or second retry, a few
  times per run with four threads, and no run failed for it again;
- the lock is not free: over one `thread-scaling.js` run (about 4 s of
  work in one, two and then four threads) the threads waited 1.1 to
  2.0 s in all for it.

Not reported to the SDK project, by decision: the kit's lock and retry
cover it, so the port does not depend on a fix there.

## p27_malloc — The Console's Allocator Under Threads

2026-12-24. Each thread allocates and frees blocks of one size in a
loop; the figure is microseconds per allocation in the slowest thread.
"pair" frees each block at once; "batch" allocates 500 blocks and then
frees the 500, which is what Node was doing.

| Work | 1 thread | 2 threads | 4 threads |
|------|----------|-----------|-----------|
| pair, 64 bytes, console's `malloc` | 0.26 | 35.30 | 116.51 |
| pair, 64 KiB, console's `malloc` | 0.27 | 94.95 | 279.47 |
| batch, 64 KiB, console's `malloc` | 140.81 | 699.26 | 2694.04 |
| pair, 64 bytes, mimalloc 2.5.6 linked in | 0.02 | 0.04 | 0.06 |
| pair, 64 KiB, mimalloc | 0.04 | 0.05 | 0.06 |
| batch, 64 KiB, mimalloc | 1.72 | 1.73 | 2.45 |

One `mmap`, one write and `munmap` of 1 MiB: 12.8 µs in the run with
the console's allocator, 5.9 µs in the run with mimalloc. Why the two
runs differ was not looked at.

- The console's allocator is fine with one thread and collapses with
  more: a second thread makes each call over a hundred times slower.
  Node allocates from every thread all the time, so every worker thread
  made the whole program slower. `tests/node/thread-scaling.js` with
  the console's allocator: 10.4 s of work with one thread, 35.2 s with
  two, 85.9 s with four.
- The kit now links mimalloc into the program and sends `malloc` and
  friends to it (`kit/src/ps5-malloc.c`). What the console needed:
  - mimalloc tells threads apart by the thread pointer register, which
    reads as zero on the console; it is given `pthread_self()`;
  - its per-thread pointer lives in a pthread key, because the
    compiler's thread-local storage allocates with `malloc` on first
    use;
  - every block is aligned to 32 bytes. The SDK's compiler assumes it
    (`__STDCPP_DEFAULT_NEW_ALIGNMENT__` is 32) and writes new objects
    with 32-byte aligned vector instructions; with blocks aligned to 16
    Node died with a bus error;
  - the console's own libraries keep their allocator, and some hand the
    program a block to free (`strdup`, `realpath`, ...). `free` and
    `realloc` ask mimalloc whether a block is its own and pass the rest
    on. A Node run sees 20 to 120 such blocks.

## p28_madvise — What Giving Memory Back Does

2026-12-24. One 256 MiB mapping, every 16 KiB page written, then each
way of giving the pages back.

| Step | Time | Contents afterwards |
|------|------|---------------------|
| first write to every page | 136.75 ms | |
| second write | 2.34 ms | |
| `madvise(MADV_DONTNEED)` | 11.84 ms | kept, 65536 of 65536 pages |
| write again | 9.97 ms | |
| `madvise(MADV_FREE)` | 7.31 ms | kept, 65536 of 65536 pages |
| write again | 9.95 ms | |
| map no-access memory over it, then read-write again | 15.81 ms | gone, 0 of 65536 |
| write again | 10.01 ms | |
| `munmap` | 15.71 ms | |

- Neither `madvise` call empties the pages right away, unlike on Linux,
  where `MADV_DONTNEED` does. A program must not count on reading zeros
  after it.
- After either call the next write costs four times a plain rewrite.
- The flexible memory counter read 8164 MiB after every step, the 256
  MiB of written pages included. It does not show what a process uses.
- The port's allocator gives memory back with `MADV_FREE`, the cheaper
  of the two.

## Node.js 24.11.1 — Many Small Mappings at Scattered Addresses

2026-12-24. With the allocator fixed, four busy threads still ended in
refusals: `mmap` of 256 MiB for the allocator failed with `ENOMEM` 18
times in one run of `thread-scaling.js`, with only 2537 to 2719 MiB
mapped, far below the 6.8 GiB window.

A counter of mapped pieces was added to the kit for this
(`kit/src/ps5-vmtrack.c`, linked on request; the console has no `/proc`
to read mappings from). What it showed:

- V8 without pointer compression asks the system for every 256 KiB heap
  page by itself, each at a random address. The port had limited those
  wishes to between 32 and 64 GiB (p24), and the console honours them:
  mappings were seen from `0x206...` up to `0xfff03c000`.
- At each refusal the process had 2464 to 2497 separate pieces mapped.
  Requests of 32 MiB still succeeded at that point, so it is not a
  plain limit on the number of mappings.
- One thread is enough. `tests/node/heap-fill.js 1024` (fill the heap
  with small objects up to 1 GiB) died at about 706 MiB of heap with
  1913 MiB mapped in 3055 pieces: "MarkCompactCollector: young object
  promotion failed".
- With the address wishes dropped, so the console places each mapping
  after the previous one, the same script holds 1029 MiB of heap and
  checks it intact: 4370 pieces by calls, 58 once neighbours are
  merged, 2242 MiB mapped, nothing refused.

So a mapping that stands alone costs the process far more of its budget
than its size. The two failures fit a charge of about 2 MiB per isolated
piece against the 6.8 GiB window; that figure is a guess from two
measurements, not something the probe showed.

The fix is in the kit, not in V8: its `mmap` wrapper drops an address
given without `MAP_FIXED` (`PS5_VM_KEEP_HINTS` in the environment keeps
them, to compare). Nothing in this port needs a wish honoured: V8
treats the address as a wish too, and where it needs an alignment it
maps more than it needs and trims.

## Node.js 24.11.1 — Worker Threads After the Three Fixes

2026-12-24. The build with the lock, mimalloc and the dropped address
wishes is the one stored on the console now. Every run below ended with
"0 mappings refused" and the console answered before and after it.

`tests/node/thread-scaling.js`, the same work in 1, 2 and 4 worker
threads at once, time until every thread is done:

| Build | 1 thread | 2 threads | 4 threads |
|-------|----------|-----------|-----------|
| Console's allocator | 10.4 s | 35.2 s | 85.9 s |
| This build, three runs | 0.88, 0.93, 0.97 s | 1.14, 1.16, 1.27 s | 2.56, 1.93, 2.03 s |

With `--v8-pool-size=1` the script aborted three times out of three in
the build that still passed the address wishes on; it now passes three
out of three.

vitest, the demo package of the section above (51 tests, nine files).
Every setting passes 51 of 51; the time is the one vitest reports:

| Test threads | One thread reused (`--no-isolate`) | A fresh thread per file |
|--------------|------------------------------------|-------------------------|
| 1 | 1.28 s | 3.99 s |
| 2 | 1.38 s | 2.81 s |
| 4 | 1.67 s | 2.71 s, 2.64 s |

The same package took 2.45 s with one reused thread before the
allocator change, and did not start with two.

- Sixteen idle worker threads start and stop (`workers-alive.js 16`),
  3849 MiB mapped at the peak.
- The two tours still pass: 18 of 18 in 1.3 to 1.4 s, 12 of 12 in 0.6 s.
- `tests/node/memory-fill.js` writes and keeps 1, 2 and 3 GiB of
  buffers and reads them back intact (0.9 s, 12.3 s and 26.5 s; 3466,
  5002 and 6538 MiB mapped at the peak; measured with the build just
  before the address wishes were dropped). Writing past the first
  gigabyte is slow, about 11 s for the second and 15 s for the third,
  and the resident size reported stays near 1.3 GiB. Neither is
  explained.
- Four threads are not four times the work done: with a fresh thread
  per file, vitest takes a third less time with four threads than with
  one. Part of it is the kit's lock (see the section on executable
  memory); the rest is not separated.
- Not measured: more than four test threads, more than sixteen worker
  threads with this build, a package of real size.

One thing seen and not explained: for about 18 minutes of that evening
everything on the console ran 40 to 50 % slower, an unchanged probe and
the previous Node binary included (p27's 1 MiB `mmap` went from 5.9 to
8.0 µs). It began right after the three `memory-fill.js` runs and went
away by itself. The console exposes no load figure to a payload, so
what was busy is not known. Timings compared in this section were taken
outside that window.

## p29_loadcost — Where the Time Before `main` Goes

2026-12-24, late evening, daemon 0.8.0 (the same daemon process as
earlier that day; the owner had used the console for a game in between).
Each program was stored on the console and started with `ps5ctl.py run`;
the time is from the request on the PC to the first output.

| Program | Size | First output after |
| --- | --- | --- |
| `p29_loadcost.elf`, does nothing | 112 KB | 0.44 to 0.50 s |
| `p29_big.elf`, 96 MiB of initialised data | 101 MB | 0.73 to 0.84 s |
| `p29_text.elf`, 36 MiB in the executable segment | 38 MB | 0.51 to 0.57 s |
| `p29_rela.elf`, 100,000 relative relocations | 3.3 MB | 0.45 to 0.52 s |
| Node as built until now | 126 MB | 2.8 to 3.0 s in eleven runs, 2.0 s in two |
| Node linked without `-rdynamic` | 110 MB | 0.82 to 0.94 s |

- **Size is cheap**: 96 MiB add about 0.3 s, executable or not.
  Relative relocations cost nothing that shows.
- **Node spent 2.1 s of its own processor time before `main`.**
  `process.cpuUsage()` on the script's first line gave 2.1 s of user
  time with Node up for 0.08 s, in six runs out of six.
- **Cause: the SDK's start-up code and Node's exported names.** The
  SDK's start-up code (`crt/rtld_payload.c` in its public source) finds
  each function a program takes from the console's libraries by walking
  the program's own dynamic symbol table from the top, comparing names.
  Node's build files ask for `-rdynamic`, so that table held 107,168 of
  Node's own names (12 MB of text); 352 imports times that table is
  about 38 million string comparisons in every run.
- **Fix, in the port's kit**: `ps5-cc` drops `-rdynamic` and
  `--export-dynamic` when linking (`PS5_KEEP_EXPORTS=1` keeps them). The
  relinked Node exports 379 names, uses 0.09 s of user time before the
  script, and its first output comes after 0.82 to 0.94 s.
- **Nothing else changed with it**: both tours pass (18 of 18, 12 of
  12), `workers-alive.js` and `thread-scaling.js` run as before, vitest
  passes 51 of 51 with one and with four test threads. The whole vitest
  command with one thread took 2.95 s, against 4.99 s with the old
  binary in the same hour.
- What is left of the 0.9 s: about 0.45 s that any stored program
  costs, and the size. Not split further.

**The console has two speeds, and the table above was measured in the
fast one.** A one-line script with the old Node: 3.0 s end to end,
against 6.4 s in the afternoon. vitest with one thread, old Node:
0.76 s reported, against 1.28 s. `thread-scaling.js` with one thread:
0.66 s against 0.9 s. In between, the owner played a game; the daemon
was not restarted and no payload was reloaded.

About an hour later (from 23:45, processor at 42 to 45 °C instead of
47 to 52 °C) the console was back at the afternoon's speed, and both
binaries were measured again:

| State | Node as first built | Node linked without `-rdynamic` |
| --- | --- | --- |
| Fast | first output after 2.8 to 3.0 s, 2.1 s of user time before the script | 0.82 to 0.94 s, 0.09 s |
| Slow | 6.53 to 6.63 s in six runs, 5.3 s | 1.11 to 1.22 s, 0.11 to 0.13 s |

So the afternoon's 6.3 s before Node started were the same symbol
walk, and the fix takes it from 6.6 s to about 1.15 s in the slow
state. In that state the Node tour takes 1,344 to 1,382 ms (1,014 ms in
the fast one) and the vitest demo with one reused thread 1.32 to
1.47 s (0.79 s). What switches the console is not known, nor which
state is the usual one; the daemon's status reads 800 MHz in both.
The owner says the fast hour began when he had just stopped using
another homebrew application; whether it was still open during that
hour was not recorded. So the guess to test is that the console runs
payloads faster while an application is open. Not tested; probe 30
below is the measure for it. Until then, the state shows in Node's
processor time before a script's first line: 0.09 s fast, 0.11 to
0.13 s slow.
In the slow state a plain loop of 200 million additions and remainders
took 830 ms in Node on the console against 657 ms on the PC, so
arithmetic alone is not what the slow state costs most. The four-thread
line of `thread-scaling.js` still varies from run to run (1.2 to 3.8 s
in five runs, old and new binary alike).

## Node Port — Two Libraries of a Real Workspace Under vitest

2026-12-25, daemon 0.8.0, console in the slow state above. Two
libraries of a private pnpm + Nx monorepo (530 files, 21 test files,
341 tests, one of them importing zod), with the monorepo's tool
versions (vitest 4.1.0, vite 8.0.1, rolldown 1.0.0-rc.10). Details and
commands: `tests/workspace/README.md` in the port's repository.

**All 341 tests pass on the console in every setting tried.** Time
vitest reports, then the whole command:

| Test threads | Console | PC, same setup |
| --- | --- | --- |
| 1, reused | 4.61 to 4.68 s, 7.5 s | 1.41 s, 1.96 s |
| 2, reused | 4.13 to 4.27 s, 7.0 to 7.15 s | not run |
| 4, reused | 4.99 to 5.15 s, 7.8 to 8.1 s | 0.93 s, 1.48 s |
| 1, fresh per file | 13.47 s, 16.4 s | 3.94 s, 4.48 s |
| 4, fresh per file | 8.46 to 8.49 s, 11.3 to 11.4 s | 1.35 s, 1.90 s |

- The PC as the monorepo runs it (native bundler, child processes):
  about 1.0 s reported, 1.3 to 1.5 s for the command. **For this code
  the console takes four to five times as long as the PC.**
- Half of the console's time is the bundler (transform 2.3 s; 0.56 s
  on the PC with the same WebAssembly build, 0.23 s native). It runs
  on one thread, so more test threads only wait for it.
- More bundler threads are not an option with this rolldown version:
  its WebAssembly build panics with two or four, on the PC as well.
- Unpacking 2,166 files (57.5 MB) on `/data`: 17.6 s, 123 files a
  second.
- Needed around the libraries: npm's flat `node_modules`; the
  bundler's WebAssembly build with helper packages of its own date
  (newer ones fail on a PC too); a WebAssembly memory ceiling of 20480
  pages; the two Nx plugins out of the config; `--pool=threads` on the
  command line, because a root `pool` setting does not reach
  `projects`.

**`child_process` now fails before `fork`.** The first runs here used
vitest's default pool by mistake (the setting above). Each made Node
fork a child that the kernel then refused to turn into a program, about
six times in all; the console answered after each, and vitest printed
nothing until the timeout. libuv's `uv_spawn` now returns `ENOSYS` on
the console before `fork`, so no child is created: `spawn-once.js`
prints `spawn threw: ENOSYS spawn ENOSYS` after 10 ms and Node goes on
working, and vitest with the default pool ends in 12.8 s with `spawn
ENOSYS`. A first version of the change returned without initialising
the handle and Node aborted in `uv_close` (exit 137); the second
initialises it, as libuv's other error paths do.

## Node Port — A Whole Application's Unit Tests Under vitest

2026-12-25, daemon 0.8.0. One application of the same private monorepo
with the three libraries it imports through path aliases: 1,004 test
files, 9,456 tests; 95 files skip themselves for lack of a database,
909 run. A fresh thread per file, the bundler's WebAssembly build on
one thread. Details and the command: `tests/app/README.md` in the
port's repository.

| Run | vitest reports | Files passed / failed | Tests passed / failed |
| --- | --- | --- | --- |
| PC, native bundler, 6 child processes | 111.96 s | 897 / 12 | 9,079 / 16 |
| Console, 4 threads, started slow, application opened part way | 288.47 s | 891 / 18 | 9,057 / 38 |
| Console, 4 threads, application open behind the home screen | 231.56 s | 891 / 18 | 9,057 / 38 |
| Console, 5 threads, same state | 224.32 s | 891 / 18 | 9,057 / 38 |
| Console, 5 threads, same state, `os.tmpdir()` pointed at `/data` | 227.83 s | 894 / 15 | 9,075 / 20 |

- **Twice the PC's time in the fast state** (probe 30 read 158 to
  161 ns per random read before and after each run). The whole command
  takes 1 to 5 s more than vitest reports.
- The 12 files failing on the PC check parts of the monorepo that were
  not copied; they fail the same way on the console.
- **Three files fail only on the console.** One starts `node` as a
  child process (`ENOSYS`). One rewrites a small file 600 times, write
  then rename, under a 5 s limit: 6.2 s on `/data`, 0.45 s on the PC;
  it passes with a longer limit. One has two tests that reach a
  database on `localhost`; they fail on the PC as well when the port
  is pointed at a closed one.
- A fifth thread gains almost nothing. One reused thread is not an
  option here: 78 files fail that way on the PC.
- No whole run in the slow state. Two small folders, one thread:
  29.6 s on the console (21 s in the bundler) against 2.83 s on the PC
  with the native bundler and 3.67 s with the WebAssembly one.
- After the runs: CPU 50 to 53 °C, SoC 49 °C, the daemon answering
  with the same process.
- Unpacking the copy's 16,944 files on `/data`: 155 s, 109 files a
  second.

**A payload's user ids make Node ignore the environment.** In a Node
payload `getuid()` is 1 and `geteuid()` is 0 (both group ids are 1).
Node reads `TMPDIR`, `NODE_OPTIONS` and the home directory only when
the two user ids match, so on the console it reads none of them, and
`os.tmpdir()` answers `/tmp`, which does not exist there. Three more
test files failed for that until a preload overrode `os.tmpdir()`.

## Node Port — One Command For A Project's Tests (`ps5-vitest`)

2026-12-25, daemon 0.8.0, another homebrew application open behind the
home screen (probe 30: 158 to 160 ns a random read before the runs,
3.44 GHz after). `ps5-vitest`, in `cli/` of the port's repository,
sends the files of a project that changed, runs vitest on the console
and brings the results back. One run per line.

| Project | Run | Files sent | The job on the console | Whole command |
| --- | --- | --- | --- | --- |
| Demo, 9 test files, 51 tests | first | 418 in 6.0 s | 2.7 s | 8.8 s |
| Demo | nothing changed | 0 | not noted | 2.8 to 2.9 s |
| A copy of the demo | two files changed | 2 in 0.4 s | 3.2 s | 3.7 s |
| The application above, 5 threads | first | 11,341 (28.9 MiB packed) in 103 s | 234 s (vitest reports 230.98 s) | 337 s |
| The application, one folder, 2 test files | nothing changed | 0 | 2.6 s (vitest reports 0.96 s) | 3.0 s |

The same files of the application on the PC, through the tool's
`--local` (5 threads, the WebAssembly bundler): vitest reports 92 s,
the whole command 98 s.

- **Same result as by hand**: 894 files pass and 15 fail on the
  console (9,075 tests pass, 20 fail), against 899 and 10 in the PC
  run of the same files. The application had 9,501 tests by then.
- The five files that fail only on the console: three start `node` as
  a child process (one did in the hand-made copy, where 12 files
  failed on the PC instead of 10), one
  reaches the database on `localhost`, one is the 5 s file-rewrite
  limit.
- 11,341 files instead of the hand-made copy's 16,944: the tool leaves
  out type declarations, source maps and READMEs of the packages.
  Unpacking: 103 s against 155 s.
- With nothing changed, everything but the job takes 0.4 s: the PC
  compares the project's files with its record of what it sent, and
  the console is asked only for a 20-character id.
- A second run started while one was on the console waited for it. The
  command exits 3 in 0.3 s when the daemon does not answer.
- After the runs: CPU 51 to 52 °C, SoC 49 °C, the daemon answering
  with the same process, no job left.
- Not measured: the slow state through the tool, a project with a
  browser-like environment, stopping a run half-way.

## p30_speedstate — What the Slow State Is Slow At

2026-12-25, 00:25, daemon 0.8.0, console in the slow state (no
application open, processor at 41 °C). One run, three rounds of each
measurement, single thread; the same source built with gcc on the PC.

| Measurement | Console, slow state | PC |
| --- | --- | --- |
| chain of dependent additions (the clock the core really runs at) | 3.05 GHz | 4.0 GHz |
| random reads through a 64 MiB table | 581 ns a read | 80 to 83 ns |
| reading the same table in order | 3.0 GiB/s | 23 to 24 GiB/s |

- **The processor is not clocked down.** 3.05 GHz with nothing else
  open; the 800 MHz that `sceKernelGetCpuFrequency` reports is not the
  core's speed.
- **Memory is what is slow: seven to eight times slower than the PC**,
  for random and for ordered reads alike, while the clock is three
  quarters of the PC's. That fits what the slow state cost most (the
  symbol walk of probe 29, the bundler) and why a plain arithmetic loop
  in Node nearly matched the PC.
- 16 KiB pages under a hypervisor would explain slow random reads but
  not slow ordered ones, and the test further down shows this is a
  state of the console, not a fixed cost.

Read on the web the same day, none of it checked here:

- ps5upload's release notes (9.2.1) say the "CPU frequency" figure is
  a fixed reference rate, 800 MHz on every console, and that the real
  clocks come from the console's power controller. Tried by its users
  on firmware 13.20 and 13.60.
- The public ps5-hwinfo tool reads them with
  `int sceKernelGetCpuCoreClock(int mhz[8])` and
  `int sceKernelGetSocClock(uint32_t mhz[26])`; its labels for the
  second include the memory and fabric clocks (`UCLK`, `FCLK`), marked
  as partly inferred. ps5-exporter's README gives the graphics clock as
  900 MHz in the menu and about 2150 MHz in a game: the console does
  change clocks with what is running.
- The notes of a homebrew emulator project (ProsperoEden) say the
  kernel picks a clock profile when a title starts, that
  `sceKernelSetCpumodeGame` accepts 0 and 1 and changes no clock, that
  `sceSystemServiceChangeCpuClock` returns success and changes nothing
  measurable, and that CPUs 2n and 2n+1 share a core.

`p30_clock.elf` is the same probe, first reading the two clock tables
once. Its one run so far is at the end of the next section.

### What Switches the State: an Application Being Open

2026-12-25, 00:29 to 00:36. The owner opened another homebrew
application (a registered title, launched from the home screen), left
it at its menu, sent it behind the home screen, then closed it. After
each step: the probe once, a one-line Node script twice, and the
341-test run of the two-library workspace once (one reused test
thread). Every run passed all 341 tests; the console answered after
each, processor at 44 to 46 °C.

| Measurement | Nothing open (00:29) | Application in front, at its menu (00:31) | Open behind the home screen (00:32) | Closed one to two minutes before (00:34) | PC |
| --- | --- | --- | --- | --- | --- |
| chain of dependent additions | 3.04 to 3.07 GHz | 3.25, 3.25, 2.92 GHz | 3.42 to 3.44 GHz | 3.11 to 3.14 GHz | 4.0 GHz |
| random reads, 64 MiB table | 578 to 599 ns | 183 to 185 ns | 158 to 159 ns | 270 ns | 80 to 83 ns |
| ordered reads | 2.9 GiB/s | 8.1 to 9.1 GiB/s | 12.8 to 13.1 GiB/s | 7.5 to 7.7 GiB/s | 23 to 24 GiB/s |
| Node, first output of a one-line script | 1.13 to 1.19 s | 0.70 to 0.72 s | 0.61 to 0.71 s | 0.86 to 0.89 s | |
| Node, processor time before the script | 0.117 to 0.128 s | 0.080 to 0.082 s | 0.072 to 0.077 s | 0.083 s | |
| 341 tests, inside vitest | 4.61 to 4.68 s (earlier that night) | 3.14 s | 1.87 s | 2.66 s | 1.0 s |
| the whole command | 7.5 s (earlier that night) | 5.44 s | 3.45 s | 4.64 s | 1.3 s |

- **A payload runs faster while a registered application is open.**
  Memory reads get three to four and a half times faster and the core
  clock rises by an eighth; the test run falls from almost five times
  the PC's time to under two.
- **Fastest with the application suspended behind the home screen**,
  not in front. A guess, not measured: in front the application itself
  uses processor and memory.
- **Closing the application does not drop the console back at once.**
  A minute or two later it was between the two states, and five
  minutes after closing the probe gave the same figures again (3.11 to
  3.14 GHz, 270 ns, 7.5 to 7.7 GiB/s): a third, steady level, not a
  slide. Its Node start times (0.86 to 0.89 s, 0.083 s of processor
  time) match what 2026-12-24 called the fast state, which lasted about
  an hour after the owner stopped playing. So that "fast" hour was this
  middle level, and an open application is faster still.
- Not measured: whether any application does this or only this one,
  what the fast state costs in fan noise and power, and the gain with
  more than one thread. Why memory is the part that changes is not
  known.

The follow-up probe ten minutes after closing gave 3.08 to 3.13 GHz,
274 to 276 ns and 7.3 to 7.7 GiB/s: still the middle level. Twenty
minutes after closing (00:54) it gave 2.99 to 3.07 GHz, 604 to 606 ns
and 2.8 to 3.0 GiB/s: the slow level again. So this time the middle
level lasted between ten and twenty minutes; on 2026-12-24 it lasted
about an hour after a longer session. Nothing ran on the console
between the two readings except one clock-table read at 00:47.

**The clock tables, read once** (`p30_clock.elf`, 00:47, with the
owner's ok, thirteen minutes after the application was closed, middle
level). Both calls returned 0 from a plain payload, no raised
privileges; the console answered afterwards, processor at 44 °C.

- `sceKernelGetCpuCoreClock` wrote 8 entries, in MHz:
  `3200 3200 3200 3200 800 800 800 800`. Four cores at 3200 MHz and
  four at 800 MHz, which is the quarter speed that probes 7 to 9
  measured on half of the CPUs. The chain measurement in the same run
  gave 3.09 to 3.12 GHz.
- `sceKernelGetSocClock` wrote 26 entries:
  `1254 500 762 762 762 2000 1000 1000 500 738 1000 1200 1200 600 1111
  1250 1394 330 660 400 900 2000 2000 425 750 900`. By the labels of
  the public ps5-hwinfo tool, partly inferred there and not checked
  here: entry 5 a memory clock (2000), 20 the graphics clock (900, the
  figure ps5-exporter gives for the menu), 23 and 24 the memory
  controller and fabric clocks (425 and 750).
- One reading says nothing about what changes. The same reading with
  nothing open for a long time and with an application open is what
  would show which clocks move with the state. Not done.

## "PS5 Worker" — Node.js as an Application of Its Own (`app/`)

2026-12-25, firmware 14.10. The Node 24.11.1 of the port, linked as a
homebrew application instead of a payload. The owner opened it with the
controller; jobs reach it on port 9079. The tests and the types are those
of the application and workspace measured above; the PC's figures were
taken the same day.

| Work | Application, in front or not noted | Behind the home screen | Payload | PC |
| --- | --- | --- | --- | --- |
| Unit suite: 918 test files, 9,470 tests, all pass; 96 files skipped | 113 s, 8 threads | 120 s | 227 to 235 s | 112 s |
| Types of 12 projects, 6 or 8 at a time | 50.9 s | 51.6 s | the four largest do not fit in memory | 50 s |
| Types of 12 projects, 4 at a time | 58 s | not measured | | |
| `node` printing one line | 0.10 s | not measured | 0.9 s | not measured |

- Processor at 51 °C after the first runs and 58 to 60 °C after the ones
  behind the home screen. The daemon kept answering with the same process.
- Peak memory: 7 to 9 GB for the types, 5.5 GB for the tests.
- Eight workers doing one computation each take as long as one.
- After each job the application loads itself again
  (`sceSystemServiceLoadExec`): about 2 s with nobody on the port.

**What an application gets.** Measured with a small one first:

- 12,480 MiB of "direct" memory, 8 GiB of it mapped and written in one go,
  and only a few hundred MiB of the ordinary kind (what `mmap` gives; the
  amount is asked for in `param.json`). So `app/src/title-mem.c` builds
  `mmap` on direct memory.
- Executable memory: `mprotect` to read, write and execute on direct
  memory works, one view, which is what V8 expects. Mapping it as
  executable at once (0x80020016), plain `mmap` and the `sceKernelJit`
  functions (0x80020001) do not work.
- Pure computation over threads: 2 do 2.0 times the work of one, 4 do
  3.97, 6 do 5.5, 8 do 6.1. The CPU mask has 13 CPUs.
- 147 ns a random read and 3.47 GHz, the same behind the home screen.
- Reserving 64 GiB of address space is refused.
- `/data` can be read and written, with no extra privilege. User id and
  effective user id are the same, so Node reads its environment.

**What an application may not do**, and `app/src/title-missing.c` stands
in for:

- Read its own code. V8 keeps constants among its ready-made routines, so
  the application copies those to memory that can be read and executed
  (the `PS5_TITLE` part of the port's Node patch).
- `getcwd`, `realpath`, `chdir` and relative paths.
- `lstat`, `access`, `opendir` and `fdopendir`; folders are read with
  `sceKernelGetdents`. `/data` itself does not answer `stat`.
- `dup`, `dup2` and closing 0, 1 and 2, so output goes through a socket
  pair.
- Make a socket non-blocking the usual ways; socket option 0x1200 does.
- End by itself: the console shows an error.

**An application that does not open.** The console only says that it
cannot start it; the kernel's log had `[rtld] found illegal segment
header`. The template's converter took `.got` for the first section of its
read-only-after-start segment, and with `.data.rel.ro` before it the
segment came out misaligned. `app/template.patch` corrects it and
`app/segments.py` checks for it.

Not measured: hours of use, a game opened while a job runs, noise and
power, more than one job at a time (it takes one).

## Smaller Facts Found on the Way

- A program that faults ends with exit code 137 and no message. The kit
  has an optional handler (`kit/src/ps5-fault.c`) that prints the
  signal, the address and the registers. The kernel hands a handler the
  registers 0x30 bytes further into `ucontext_t` than the SDK's header
  says: the fault address showed up where the header puts the stack
  pointer.
- Reading the thread pointer the usual way (`%fs:0`) gives zero in
  every thread, so code that tells threads apart by it sees one thread.
- The SDK's start-up code runs the program's `.fini_array` after `main`
  returns and before the C library's exit handlers, so a destructor
  cannot rely on running after `atexit` functions.
- `vm.loadavg` and `kern.cp_time` cannot be read by a payload.

## Summary

What a payload can do on this console, as far as this project needed to
know:
1. Map and execute generated code (RWX), so JIT runtimes are possible
2. Create threads and listen on TCP sockets
3. Read and write files in `/data/`
4. Allocate at least 4 GiB out of an 8 GiB budget
5. Use all 16 CPUs, of which 8 run at a quarter speed, and choose only
   between the loader's five CPUs and "anywhere"
6. See, signal, kill and watch the other payload processes
7. Lower or raise a thread's priority within the FIFO class it starts in,
   and that of every thread of another payload at once
8. Open outbound TCP connections to the internet and resolve names
9. Use pipes, socket pairs and the kqueue filters an event loop needs
10. Load a shared library of its own from `/data/` at run time
11. Create a child process with `fork` and collect its exit code; the
    child cannot become another program with `execve`
12. Reserve 4 GiB of address space, aligned, and switch pages in it
    between writable and executable; a 16 GiB reservation is refused
13. Run libuv's event loop: 298 of the 335 tests of its suite that were
    run pass
14. Run V8 with its JIT and WebAssembly, and Node.js 24 on top of it:
    files, timers, TCP, HTTP, worker threads, crypto, TLS, HTTPS to the
    internet and `Intl` (with a handful of small changes to V8)
15. Tell which job it is: its standard output is the daemon's connection
    to the loader, and the port of the other end names it. That is how a
    job gets arguments
16. Run the TypeScript 5.9 compiler under that Node, and under vitest
    the unit tests of a whole application (909 test files, 894 passing
    against 897 on a PC) in twice the PC's time in the fast state
17. Map about 6.8 GiB in all, reserved or used, when the console chooses
    the addresses; write and keep at least 3 GiB of it
18. Allocate from several threads at full speed, with an allocator of
    its own linked in

An application of our own gets more: about 12 GB of memory, and the
same tests in about the PC's time (see "PS5 Worker" above).

What a payload cannot do, as far as measured:
1. Make symbolic links, hard links, named pipes or Unix sockets on a path
   in `/data/`, the only writable place with room
2. Turn a child process into another program with `execve`; Node's
   `child_process` fails for the same reason
3. Trust 233 of the SDK's C functions to report failure, unless it links
   corrected ones
4. Learn its own path, a host name, a user's home directory or a load
   average from the system
5. Ask for memory at a suggested address of 2^40 or above: the call
   fails instead of falling back to another address
6. Reserve address space as freely as on a PC: everything a process
   maps, reserved or used, comes out of about 6.8 GiB, and thousands of
   small mappings at scattered addresses run out far sooner
7. Create files quickly in `/data/`: a new file costs about 7 ms and a
   new directory 12 ms, so a tree of many small files unpacks at some
   130 to 290 files a second
8. Use the console's `malloc` from several busy threads: each call gets
   over a hundred times slower with a second thread
9. Ask for executable memory, or load a library, from two threads at
   once through the SDK without a lock of its own
10. Get zeroed pages back from `madvise`: neither `MADV_DONTNEED` nor
    `MADV_FREE` empties them

What a payload has to do itself: give way. Threads are FIFO, so a busy
thread that never sleeps keeps equal and lower threads off its CPU for as
long as it runs.
