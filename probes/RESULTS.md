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
  pid 141, ppid 81; whether pid 81 is the loader is one of the things
  probe 6 checks.

## p6_jobctl — Job Control for ELF Jobs

Built, **not yet run**. Checks whether the daemon could find a job in the
process list, watch it for exit and signal it. See ROADMAP.md, phase 5.

## Summary for Next Phase

All capabilities needed for a job daemon are confirmed:
1. Can map and execute dynamically generated code (RWX) → JIT runtimes work
2. Can create threads and listen on TCP sockets → daemon architecture works
3. Can read/write files in `/data/` → scratch space for job I/O
4. 8 cores available for parallel work

Next: build the job daemon (C, compiled with ps5-payload-sdk) and the MCP server (TypeScript, runs on the PC).
