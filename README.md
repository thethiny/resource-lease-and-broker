# Agent Resource Broker

[![Downloads](https://img.shields.io/github/downloads/thethiny/resource-lease-and-broker/total)](https://github.com/thethiny/resource-lease-and-broker/releases)
[![Latest release](https://img.shields.io/github/v/release/thethiny/resource-lease-and-broker)](https://github.com/thethiny/resource-lease-and-broker/releases/latest)

## Download

Each [release](https://github.com/thethiny/resource-lease-and-broker/releases/latest) has:

- `AgentResourceBroker-windows-x64.zip`: **for downloading by hand.** Unzip it and run `AgentResourceBroker.exe`.
- `AgentResourceBroker.exe` and `AgentLease.exe`: **for automation pipelines** (the broker's own updater, scripts).
  Fetch them directly, no unzipping.
- `SHA256SUMS.txt`: the SHA-256 of every file above, to check a download.

A resource broker for one shared Windows PC, used by both its owner and the AI coding agents working on it. Before
heavy work (a build, a test suite, a Docker stack, anything on the GPU) an agent asks the broker for a **lease** on
RAM, CPU, GPU and VRAM. The broker grants it only if the PC can take it, so agents stop piling work onto a machine
they would otherwise crash, and stop getting in the owner's way.

**Windows only** (10 and 11, x64).

- The owner comes first: while a game from their watch list runs, heavy agent work waits.
- When a request is refused, the reply says exactly what holds the PC (which program, which agent's lease, how much).
- Refused requests can wait in a fair queue and are granted when there's room.
- The broker watches the PC itself: whose processes belong to which lease, whether an agent died, whether its work
  ended. It never stops anything on its own; the owner has buttons for that.
- It lives in the tray, with an icon that says how free the PC is, and costs a few MB of RAM.

## Who reads what

- [The agent guide](plugins/resource-broker/skills/resource-broker/references/reference.md): for AI agents (and the
  people writing their instructions): how to ask for a lease, run work under it, wait, re-claim after a restart, and
  read the replies. Agents get it through the [agent plugin](#agent-plugin).
- [docs/humans.md](docs/humans.md): for the PC's owner: installing, the tray and the window, the watch list, limits,
  notices, and what each colour means.

## Two programs

- `AgentResourceBroker.exe`: the broker. One runs per PC, in the tray; it owns every lease.
- `AgentLease.exe`: the small command-line client agents call. It keeps no state.

Run `AgentResourceBroker.exe` once and it asks to install (for your user only: its own folder, your PATH, and
Start with Windows if you tick it; no admin rights) or to run portable. See [docs/humans.md](docs/humans.md).

## Agent plugin

A plugin for Claude Code and Codex gives agents the `resource-broker` skill: when to ask for a lease, how, what to do
when refused, and how to install the broker (with your OK) if it's missing. The same folder,
[plugins/resource-broker](plugins/resource-broker), serves both.

Claude Code:

```
/plugin marketplace add thethiny/resource-lease-and-broker
/plugin install resource-broker@resource-broker
```

Codex:

```
codex plugin marketplace add thethiny/resource-lease-and-broker
```

then open `/plugins` in Codex and install **Resource Broker**.

The skill installs the broker from the latest GitHub release (`AgentResourceBroker-windows-x64.zip`), which the
release workflow publishes when a new version reaches master.

## Build

Visual Studio 2022 (C++ desktop workload) and CMake 3.20 or newer:

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

The programs land in `build/Release`. GitHub Actions builds the same way only when a push to master raises
`BROKER_VERSION` in `CMakeLists.txt` to a version with no release yet: it runs the core tests and publishes release
`v<version>` (`.github/workflows/build.yml`).

## Tests

- `build/Release/CoreTests.exe`: the broker's rules against a fake machine and clock.
- `bash tests/integration/run.sh [scenario...]` (Git Bash): a real broker on a private pipe in simulation mode, with
  pretend agents and pretend work (at most 50 MB each). Its checks have timings of seconds, so run it on a quiet PC:
  another heavy job at the same time can make a check miss.
- `python tests/integration/setup_test.py`: install, update and uninstall in test mode (a scratch folder, test
  registry keys and a private pipe; your own install, PATH and broker are never touched, and no box opens). Set
  `AGENT_BROKER_V10` to a 1.0 `AgentResourceBroker.exe` (built from tag or commit `2ab4964`) to also test updating
  over a 1.0 broker.

## Settings and state

Kept per user in `%LOCALAPPDATA%\AgentResourceBroker\`: `config.json` (the watch list, limits, timings) and
`state.json` (leases, so a restarted broker picks them up again). Nothing personal is built into the program: the
watch list starts empty and the owner fills it in.

## License

[Mozilla Public License 2.0](LICENSE). Use it for anything. If you change the broker's own files and share the
result, those changes stay open source under the same license. What you build with it, or alongside it, can stay
closed.
