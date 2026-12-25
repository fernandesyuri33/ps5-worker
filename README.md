# ps5-worker

Use a jailbroken PS5 as a compute worker for AI agents: an agent on your PC
sends a job over the local network and gets the result back as a normal
tool call.

```
agent ──MCP──► mcp-server (PC, TypeScript) ──TCP 9078──► ps5d (PS5, C)
                                                          ├─ JavaScript jobs: QuickJS inside the daemon
                                                          └─ ELF jobs: handed to the console's ELF loader
```

- **`ps5d`**, the job daemon, is a payload that runs on the console. It
  runs JavaScript itself, in an embedded QuickJS with a timeout and a
  memory limit per job, and hands native ELF jobs to the ELF loader the
  jailbreak already provides.
- **The MCP server** runs on the PC and gives agents five tools:
  `ps5_run`, `ps5_job`, `ps5_upload`, `ps5_download` and `ps5_status`. A
  long job can run in the background while the agent reads its output as
  it is produced.

**Status: working, and not paused.** Everything described here is built
and validated on a console (firmware 14.10). The current work is phase 7
of the roadmap, Node.js on the console: Node 24 runs there from a
binary stored on the console, each job with its own arguments, in a
[companion repository](https://github.com/fernandesyuri33/ps5-node-port).
Since 2026-12-25 it also runs as a homebrew application of its own, "PS5
Worker" (`app/`), which gets far more memory than a payload: the unit
tests of a whole TypeScript application take 2 minutes there, about as
long as on the PC. The section "Why this exists, and why it is paused"
below was written on 2026-12-24, hours before that work began; it is
kept as written and says why Node.js is the thing that matters.
[ROADMAP.md](ROADMAP.md) has the phases, what works today, the design
decisions and what would come next; [probes/RESULTS.md](probes/RESULTS.md)
has what was measured.

## Why this exists, and why it is paused

The idea was to put idle hardware to work. The console is a capable x86-64
machine that I rarely play on, and I hoped it could help with what I do
every day, which is programming with AI agents, instead of sitting unused.

The project did what I wanted from it: it explored what a jailbroken PS5
can offer to agents, and the result works. What it showed is that the
console, running payloads on its own system software, cannot take the
load that matters most to me: TypeScript development, tests and
deployments, all of which need Node.js, and Node does not run there. What
the console can run, sandboxed scripts and native code, I have no
immediate use for. So the project is parked, not abandoned. Whether I come
back to it depends on that need appearing.

If it is useful to you, or you want to take it further, you are welcome:
open an issue or a pull request on GitHub. The roadmap lists the open
questions and the next phase, native-speed jobs, which is where the
console's processor would start to pay off.

## What it is for

- Running agent-written code away from your PC: a script has no network
  and sees only `/data/` on the console.
- Pure computation in parallel: up to 16 jobs at once, each with up to
  4 GiB of memory. On the console tested, 4 jobs at a time get full-speed
  cores and 16 jobs together do about 7 times the work of one.
- Processing files you upload to the console, and fetching the files that
  jobs write there.
- Native code: an ELF built with the payload SDK runs as its own process,
  returns its exit code and is killed if it runs past its timeout. It can
  be sent with the request, or stored on the console once and run from
  there with arguments.

It is not a general-purpose computer: scripts have no network, no `npm`
packages and no Node.js APIs, and QuickJS is an interpreter, so a single
job is slower than the same code under Node on a desktop. See "What it does
today" in the roadmap for the full picture.

## Scope

- This is a networked application: a job server on the console and a
  client on the PC. It is not a jailbreak or an exploit, and it contains
  none. You need a console that is already jailbroken and running an ELF
  loader.
- It has nothing to do with piracy: no game dumps, no package installers,
  no license bypasses.
- **There is no authentication.** Anyone on your network who can reach the
  daemon's port can run code on the console, exactly as with the ELF loader
  itself. Use it only on a network you trust.

## Requirements

- A jailbroken PS5 with an ELF loader listening on port 9021. Developed on
  firmware 14.10.
- On the PC: Linux, `clang`, `make`, `socat`, `curl`, `unzip`, Python 3,
  and Node.js 20.12 or newer for the MCP server.

## Quick start

```bash
# 1. Get the PS5 payload SDK (not kept in this repository)
scripts/fetch-sdk.sh

# 2. Tell the tools where your console is
cp .env.example .env        # then edit PS5_HOST

# 3. Build the daemon and send it to the console
cd daemon
make
make deploy                 # optional: the MCP server does this when needed

# 4. Talk to it
./ps5ctl.py status
./ps5ctl.py script -e 'print("hello from the console", 6 * 7)' --timeout 10
./ps5ctl.py run /data/my/tool.elf --timeout 60 -- one "two words"   # an ELF stored on the console

# 5. Build the MCP server
cd ../mcp-server
npm install && npm run build
```

Then register the MCP server with your agent host: it is a stdio server,
`node mcp-server/dist/index.js`. For Claude Code sessions started in this
repository, `.mcp.json` already does it. Details are under "Registering the
MCP server" in the roadmap.

The daemon does not survive a restart of the console. When a tool call
finds the console's ELF loader running but no daemon, the MCP server sends
`daemon/daemon.elf` to the loader itself and carries on, so the console
only needs its jailbreak started. Set `PS5_AUTO_DEPLOY=0` to switch that
off.

## Tests

```bash
cd daemon && make test            # daemon, on the PC, against a native build
cd mcp-server && npm test         # MCP server, on the PC (needs `make host` in daemon/)
cd daemon && make console-test    # deploys, then runs the tests that need a console
```

The same daemon source builds for the console and for the PC, so most
behaviour is tested without a console.

## Project layout

```
app/             — "PS5 Worker", a homebrew application that runs Node.js jobs; see app/README.md
daemon/          — the job daemon (C), its tests and a CLI client (ps5ctl.py)
mcp-server/      — the MCP server (TypeScript)
probes/          — small payloads that check what the console allows; results in probes/RESULTS.md
scripts/         — fetch-sdk.sh, which downloads the SDK
vendor/quickjs/  — QuickJS-ng 0.19.0, linked into the daemon
vendor/sdk-dl/   — ps5-payload-sdk v0.50 (downloaded by fetch-sdk.sh, not in the repository)
```

The wire protocol between the PC and the daemon is specified in
`daemon/protocol.h`.

## Credits

This project stands on other people's work:

- **[ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk)** by John
  Törnblom and contributors (GPL-3.0-or-later). The daemon and the probes
  are built with it, and its ELF loader is what runs ELF jobs on the
  console.
- **[QuickJS-ng](https://github.com/quickjs-ng/quickjs)** by Fabrice
  Bellard, Charlie Gordon and the QuickJS-ng contributors (MIT). It is the
  JavaScript engine inside the daemon; an unmodified copy of version 0.19.0
  is in `vendor/quickjs/`, with its license.
- **[ps5-native-app-boilerplate](https://github.com/drakmor/ps5-native-app-boilerplate)**
  by BlackBearReloaded (GPL-3.0-or-later). The application in `app/` is
  built with its converter and runtime module, and its start-up code,
  linker script and screen drawing are adapted from it.
- **[Model Context Protocol TypeScript SDK](https://github.com/modelcontextprotocol/typescript-sdk)**
  (MIT) and **[Zod](https://github.com/colinhacks/zod)** (MIT), used by the
  MCP server.

Other projects that connect AI agents to a PS5 are listed under "Related
projects" in [ROADMAP.md](ROADMAP.md).

The code in this repository was written with Claude Code.

## License

Copyright (C) 2026 Yuri Fernandes

This program is free software: you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the Free
Software Foundation, either version 3 of the License, or (at your option)
any later version. It is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See [LICENSE](LICENSE)
for the full text.

`vendor/quickjs/` is third-party code under the MIT license; see
`vendor/quickjs/LICENSE`.

PlayStation and PS5 are trademarks of Sony Interactive Entertainment. This
project is not affiliated with or endorsed by Sony.
