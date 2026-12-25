# PS5 Worker, the application

A homebrew application that runs Node.js jobs on the console, one at a time.
A payload does the same work with about 1.3 GB of real memory; an application
gets about 12 GB and more of the processor. With it, the unit tests of a
whole TypeScript application run in about the PC's time, and type checking of
large projects, which does not fit in a payload, runs at all. The measurements are in
[`../probes/RESULTS.md`](../probes/RESULTS.md).

It is meant to be used through `ps5-vitest` and `ps5-tsc`, two commands in
`cli/` of [ps5-node-port](https://github.com/fernandesyuri33/ps5-node-port).
They find it on port 9079 when it is open.

**There is no password.** Whoever reaches port 9079 of the console can run
code on it, as with the daemon. Use it only on a network you trust.

No program is published here: you build it.

## What it needs

- The console: jailbroken, with something that lists applications placed in
  `/data/homebrew`, this repository's daemon running, and the Node payload of
  ps5-node-port stored at the path its `tests/node/run.sh` expects.
- The PC: Linux, clang 18, `make`, Python 3, binutils, and the payload SDK
  (`../scripts/fetch-sdk.sh`).
- ps5-node-port, with its kit built, and a Node.js 24.11.1 tree with that
  repository's patch applied and compiled, as its README says. That compile
  is the long part; linking the application takes under a minute.

## Building

```bash
export PS5_NODE_SRC=/path/to/node-v24.11.1    # patched and compiled
export PS5_NODE_PORT=/path/to/ps5-node-port   # default: next to this repository
./template.sh       # once: fetches the application template and builds its tools
./build.sh          # the application, in dist/PPSA99078
```

`build.sh` compiles this folder's code, compiles two of Node's files once
more with small differences, and links them with the objects Node's own build
left behind.

## Installing and updating

```bash
./install.sh                      # first time; "replace" to install over it
./build.sh && ./update.sh         # later: swaps the program in the open application
```

Open it with the controller, from the home screen. It can stay behind the
home screen after that. It has to be opened again after the console restarts.

## Sending a job by hand

```bash
./job.py -t 60 /data/path/on/the/console/script.js one "two words"
```

`job.py` waits for the application, prints what the job prints and exits with
its code: 3 when the application does not answer, 4 when the connection ended
without a code, 124 when time is up.

The protocol is text. The client sends one argument per line and an empty
line. The arguments are those of the port's launcher, such as
`--ps5-cwd=DIR` and `--ps5-env=NAME=VALUE`, then Node's. Everything the job
prints comes back on the connection, and the last line is `\x1eps5-exit
CODE`, where `\x1e` is the byte 30. When the client goes away the job ends.

An application must not end by itself, or the console shows an error. So
after a job it asks the console to load it again: about 2 seconds with nobody
on the port, and a fresh process for every job.

| Sent instead of a job | What it does |
| --- | --- |
| `--title-reload` | Only starts the application again |
| `--title-check` | Prints what the system calls Node depends on answer |

`--title-stay` as one of a job's lines leaves the application as it is after
the job.

## What is where

| Path | What it is |
| --- | --- |
| `src/title-main.cpp`, `src/title-job.c` | The screen, and the job service |
| `src/title-mem.c` | `mmap` and friends on the memory an application gets |
| `src/title-missing.c` | Functions an application does not have, built from what it has |
| `src/title-crt.cpp`, `src/demo_renderer.*`, `title.ld` | From the template, changed where their headers say so |
| `imports.txt` | The console's functions it uses |
| `template.sh`, `template.patch` | The template, at a fixed commit, and one correction to its converter |
| `segments.py` | Checks the layout of the finished program |
| `log.sh`, `where.sh` | The application's log; names for the addresses in a crash |
| `test/mem-test.sh` | The memory code's test, on the PC |
| `test/first.js` | A first job: speed, memory, files, workers, HTTP |

Differences a job can notice: `performance.now()` counts from when the
application opened, not from when the job began, and memory marked as not
accessible can still be read and written.

## Credits and licence

The template is
[ps5-native-app-boilerplate](https://github.com/drakmor/ps5-native-app-boilerplate)
by BlackBearReloaded, GPL-3.0-or-later. This folder is GPL-3.0-or-later like
the rest of the repository; the files that say MIT in their first line are
also usable under that licence. A program built here contains Node.js, V8 and
mimalloc, which keep their own licences.
