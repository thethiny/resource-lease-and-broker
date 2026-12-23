---
name: resource-broker
description: Ask the Agent Resource Broker for a lease before heavy work on a shared Windows PC (builds, test suites, Docker stacks, GPU work), run the work under it, and release it, so the PC isn't overloaded or crashed. Use before starting any heavy command on Windows, when AgentLease or the broker is mentioned, or when a lease is refused or waiting. Also installs the broker if it's missing.
---

# Resource broker

A Windows PC shared by its owner and AI agents runs the Agent Resource Broker. Before heavy work you ask it for a
**lease** (RAM, CPU, GPU, VRAM); it says yes only if the PC can take it. The owner comes first. Windows only: on any
other OS, skip this skill.

## 1. Check the broker is there

Run `AgentLease status`.

- Exit code 0: it runs. Go to step 2.
- Exit code 5 ("broker not running"): it's installed but stopped. Tell the user; they start it from the Start menu
  search or `%LOCALAPPDATA%\Programs\AgentResourceBroker\AgentResourceBroker.exe`. Don't start heavy work meanwhile.
- Exit code 5 saying the connection "is held by a program of another Windows user": tell the user exactly that;
  starting the broker won't help (a restart of the PC does). Don't start heavy work meanwhile.
- The broker answers only programs running as the same Windows user. If your commands run as a separate account
  (some sandboxes do), every call fails as "not running": tell the user.
- `AgentLease` not found: it isn't installed. Go to "Installing" below.

## 2. Before heavy work: acquire

Heavy work is a build, a test suite, an importer, a profiler, a dev server with a big heap, a Docker stack, anything on
the GPU. Reading, editing and small scripts never ask.

```
AgentLease acquire --name <project>/main/<task> --req <unique-id> --ram 3G --cpu 4 --gpu 0 --vram 0 --for 15m --what "short description"
```

- Give all four estimates honestly (0 for what you don't use). Sizes `3G`/`512M`, `--cpu` in cores, `--gpu` a percent.
- `--for`: how long it will take (`15m`, `1h30m`, at most a week).
- Name: `<project>/<session>/<task>`. `<project>` is the same every time for this project; `<session>` is `main` (a
  second session uses `main2`); helpers you start get `<your name>/<their task>`. One name holds one lease.
- `--req`: any string unique to this request, so a retry gets the same grant back.
- A whole Docker Compose stack: add `--compose <project-name>`.

## 3. Run the work under it, then release

```
AgentLease run --lease <id> -- <command> [args...]
AgentLease release --lease <id>
```

`run` returns the command's own exit code and output. Always release when done.

## 4. If it's refused (exit code 1)

Read the reason; it names what holds the PC. Then do one of:

- wait your turn: run the same `acquire` with `--wait` **in the background** (it returns when granted);
- ask for less, if the reply says it can never be granted;
- do other, light work meanwhile.

Never retry in a loop. "The owner is playing" means a game needs those resources: wait, or ask for less.

## 5. After a restart or compaction

If `acquire` answers `exists` (exit 2), the name may hold your lease from before:
`AgentLease mine --project <project>` lists them, then `AgentLease reclaim --name <name> --lease <id>` takes yours
back (it also adopts a lease whose session died, within 5 minutes). Never take a lease whose holder is alive.

Every command, flag, exit code and reply, the tiers, and the full rules: [references/reference.md](references/reference.md).

## Installing

Ask the user first: installing adds the broker to their user PATH and, if they want, to Start with Windows. It needs
no admin rights and writes nothing system-wide.

Then run the installer script from this skill's folder (in Claude Code it is
`${CLAUDE_SKILL_DIR}/scripts/install.ps1`):

```
powershell -NoProfile -File scripts/install.ps1           # PATH; an existing install keeps its Start with Windows
powershell -NoProfile -File scripts/install.ps1 -Startup  # PATH and Start with Windows
```

It downloads the latest release from https://github.com/thethiny/resource-lease-and-broker, installs it for the
current user, starts it, and checks it answers. Open a new terminal afterwards so the PATH change applies, or call
`%LOCALAPPDATA%\Programs\AgentResourceBroker\AgentLease.exe` directly in the current one.

- If the repository is private and the download fails, add `-UseGh` (needs the GitHub CLI signed in).
- If PowerShell refuses to run the script because of its execution policy, stop and tell the user. Never change or
  bypass the execution policy yourself. They can install by hand instead: download
  `AgentResourceBroker-windows-x64.zip` from the repository's latest release, unzip it, and run
  `AgentResourceBroker.exe` (it asks Install or Run portable).

## Uninstalling

Only when the user asks for it. Before running anything, ask whether to keep their settings (watch list, limits):
uninstalling stops the broker, so no agent on this PC gets leases until it's installed again.

```
& "$env:LOCALAPPDATA\Programs\AgentResourceBroker\AgentResourceBroker.exe" --uninstall | Write-Output
& "$env:LOCALAPPDATA\Programs\AgentResourceBroker\AgentResourceBroker.exe" --uninstall --remove-settings | Write-Output
```

(PowerShell; the pipe makes it wait and shows its answer. From bash, run the exe directly: bash waits and captures
it too.) The first keeps the settings; add `--remove-settings` only if the user said to delete them. It asks the
running broker to exit, takes the folder off the user's PATH and off Start with Windows, and removes the programs once the broker has exited.

- It prints "uninstalled" on success; anything else is the reason it didn't (e.g. a broker started without a
  window can't be asked to exit: tell the user to stop it first).
- If an agent's `AgentLease` is still running, its file goes when that work ends (at the latest at the next
  sign-in): say so.
- The user can also do it themselves: right-click the tray icon, **Uninstall...**.
