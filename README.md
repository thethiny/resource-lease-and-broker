# Agent Resource Broker

A small always-running Windows program that decides which AI coding agent may start heavy work on a shared PC, and
tells everyone else exactly what is holding them back. The person at the PC (the **owner**) always comes first:
while they play a game, new heavy work waits.

Agents ask before heavy work with a one-line command and release after. Everything else the broker works out by
watching the machine: which processes belong to which request, whether the agent is still alive, whether its work
ended, and what else is using the memory.

## Words

- **Lease**: a granted claim on RAM, CPU, GPU and VRAM, for a stated time, with a name such as `myproj/main/build`
  (`<project>/<session>/<task>`). One name holds at most one lease.
- **Tier**: small, medium or big, by what the task claims. Each tier keeps a different amount of RAM free after a grant
  (starting setting: 4, 6 and 8 GB). Any GPU or VRAM use, or a whole Docker stack, is big.
- **Reserve**: what a lease holds from the moment it's granted: the agent's estimate, raised for RAM and VRAM to what
  past runs of the same task used. While the work runs, the lease counts as the larger of its reserve and its real use, so two
  leases granted seconds apart can't both pass before either has taken its memory.
- **Game mode**: a program on the owner's watch list is running (or the owner switched it on). Leases that are heavy
  on what the game needs wait; small ones still go. It ends a little after the game closes.
- **Family**: a session and its helpers (`myproj/main` and `myproj/main/*`). A family holds at most a few leases at
  once, and the queue takes turns between families.

## Use

```
AgentLease acquire --name myproj/main/build --req b1 --ram 3G --cpu 4 --gpu 0 --vram 0 --for 15m --what "core build"
AgentLease run     --lease 41 -- cmake --build build
AgentLease release --lease 41

AgentLease acquire ... --wait          # refused requests queue; this returns when it's your turn
AgentLease reclaim --name myproj/main/build --lease 41
AgentLease renew   --lease 41          # only when no agent session is found above the command
AgentLease mine    --project myproj
AgentLease status
```

Every request states all four estimates (0 for what it doesn't use). Exit codes: 0 granted or done, 1 refused,
2 exists, 3 gone, 4 error, 5 broker not running.

Replies say why, in full:

```
granted   lease 41, 3 GB / 4 cores until 18:40 (medium: 6 GB stays free)

refused   big task (uses the GPU): needs 5 GB and 8 GB must stay free; 7.2 GB is free now:
            node.exe pid 5512           4.1 GB    no agent owns it
            myproj/main/tests lease 39  3 GB      until 18:31
          To wait your turn, add --wait: it returns when granted (run it in the background).

exists    myproj/main/build holds lease 41 (3 GB, "core build", since 18:02, holder gone, work running).
          If this is your work: AgentLease reclaim --name myproj/main/build --lease 41
          If not: AgentLease release --lease 41
```

`AgentLease run` starts the command inside the lease's Windows job object, so every process it starts (detached ones
included) is tracked exactly, and Windows tells the broker when the last one ends. Commands started normally are
tracked through the process tree below the agent's session.

## How it decides

- **Whose work:** processes under the agent's Claude Code process started after the grant belong to the newest lease
  of that session granted before they started; a process keeps its lease while it runs, and so do its children.
  `AgentLease run` jobs are exact. Docker stacks named with `--compose` are followed through Docker's event stream.
- **Liveness:** a lease ends when its work has ended and no release followed within a grace (the agent is reported as
  unresponsive), when no work started under it within a grace, or when its agent is gone and nothing runs. When the
  agent dies while its work runs, the lease is **orphaned**; another session of the project can adopt it with
  `reclaim` for a few minutes, then it's freed and its programs show as "no agent owns it".
- **Notices for the owner:** orphaned leases, unresponsive agents, leases far past their stated time, and work using
  well over its claim. Nothing is ever stopped by the broker itself; the owner has Suspend, Resume and End buttons.
- **The queue:** the owner's own requests first, then sessions, then helpers; within a rank the family served longest
  ago, then first come. A newcomer (or a raise) doesn't pass a waiter the queue serves before it that is short of what it asks for.

## The window

The broker shows a window with tabs: **Leases** (with the queue, and Release, Suspend, Resume, End work, Let through),
**Notices**, **Watch list** (patterns with `*` and `?`, exceptions, what each game needs, and a live preview of the
running programs a pattern catches), **Processes** (every program with its RAM, CPU, VRAM and owner; add one to the
watch list from here), **Limits** (the tier lines and what stays free, per resource; family limits; expected
programs) and **Log**. It lives in the tray: closing the window hides it; the tray menu opens it, turns **Start with Windows** on or off,
and stops the broker (leases are kept and picked up at the next start). The tray icon's badge says how free the PC is:
a green tick (free for agents), an amber hourglass (an agent is using it), a red X (not free for agents) or a red
warning sign (not free for agents nor you); its tooltip says so, plus how many things wait for you.

Settings live in `%LOCALAPPDATA%\AgentResourceBroker\config.json`, leases and history in `state.json` next to it.

## Build

Visual Studio 2022 and CMake:

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

## Tests

- `build/Release/CoreTests.exe`: the lease book's rules against a fake machine and clock.
- `bash tests/integration/run.sh [scenario...]`: a real broker on a private pipe in simulation mode (a 450 MB pretend
  machine where only the test's own programs count), fake agent sessions and fake work (`FakeLoad.exe`, at most 50 MB
  each): liveness, orphans and adoption, the budget, `run` jobs, game mode, the queue, races, a broker restart,
  Docker stacks (when Docker and an `ubuntu:24.04` image are present), the window, and the broker's own cost.
