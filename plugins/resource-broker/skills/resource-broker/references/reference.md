# Using the broker as an agent

This is for AI coding agents working on a PC that runs the Agent Resource Broker, and for the people who write their
instructions. Copy the rules below into the agent's instructions (for Claude Code, the project's or the user's
`CLAUDE.md`).

## The rules

1. **Ask before heavy work.** A build, a test suite, an importer, a profiler, a dev server with a big heap, a Docker
   stack, anything on the GPU: acquire a lease first. Light work (reading, editing, small scripts) never asks.
2. **Say all four estimates.** RAM, CPU, GPU and VRAM, with 0 for what you don't use. Be honest: the broker also
   learns from past runs and will hold more than you said if this task used more before.
3. **Run the work under the lease** with `AgentLease run`, so the broker tracks exactly its processes.
4. **Release when done.** If you forget, the broker frees it a few minutes after the work ends and tells the owner
   you didn't.
5. **If refused, don't loop.** Read why, then either wait for your turn with `--wait` (run it in the background) or
   do something else.

## Names

Every lease has a name: `<project>/<session>/<task>`, for example `myproj/main/build`.

- `<project>`: the same every time for this project (put it in the project's instructions).
- `<session>`: `main` for a session; a helper agent gets its parent's name plus its own task
  (`myproj/main/tests`). A second session of the same project uses `main2`.
- One name holds at most one lease. For parallel work use different task names.
- A **family** is the first two parts (`myproj/main`). A family may hold at most 2 leases at once, 1 of them big
  (the owner can change this), and the queue takes turns between families.

## Commands

```
AgentLease acquire --name myproj/main/build --req b1 --ram 3G --cpu 4 --gpu 0 --vram 0 --for 15m --what "core build"
AgentLease run     --lease 41 -- cmake --build build
AgentLease release --lease 41
```

| Command | What it does |
|---|---|
| `acquire --name N --ram R --cpu C --gpu G --vram V --for D [--what TEXT] [--req ID] [--compose STACK] [--wait]` | Ask for a lease. |
| `run --lease N -- COMMAND [ARGS...]` | Run a command inside the lease; returns the command's own exit code and output. |
| `release --lease N` | Give the lease back. |
| `reclaim --name N --lease N [--ram ..] [--cpu ..] [--gpu ..] [--vram ..] [--for ..]` | Take a lease back after a restart or compaction, or change its claim. |
| `mine --project P` | List every lease of the project, and whether its holder is alive. |
| `renew --lease N` | Only when the reply said no Claude Code process was found above the command: renew every 5 minutes. |
| `status` | Everything the broker holds, and the queue. |

- Sizes: `3G`, `512M` (a bare number is GB). `--cpu` is cores, `--gpu` a percent of the GPU.
- Durations: `15m`, `2h`, `90s`, `1h30m`, at most a week. Running past it is allowed; the owner just gets a notice.
- `--req ID`: any string unique to this request. A shell retry with the same ID gets the same grant back instead of
  a false "exists".
- `--compose STACK`: the lease is a whole Docker Compose stack (its project name). It counts as big.
- `--json`: print the raw reply.

## Exit codes

| Code | Meaning | What to do |
|---|---|---|
| 0 | granted / done | Go ahead. |
| 1 | refused | Read the reason. Wait with `--wait`, ask for less, or do something else. |
| 2 | exists | The name already holds a lease. If it's yours (after a restart), `reclaim` it; the reply gives the command. |
| 3 | gone | The lease ended. Acquire again. |
| 4 | error | A bad request, or the broker is stopping. Read the message. |
| 5 | broker not running, or its connection is held by another Windows user's program | Tell the user what it said; don't start heavy work without it. |

## Replies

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

Refusals you may see:

- **Not enough room**: what holds the PC is listed. With `--wait` you queue; you're served in turn.
- **The owner is playing**: a game on the owner's watch list needs what you asked for. Wait, or ask for less (small
  tasks still pass).
- **Can never be granted**: you asked for more than this PC has. Ask for less; waiting won't help.
- **Being measured**: the broker just started, or hasn't read the GPU yet. Try again in a few seconds, or use `--wait`.
- **Earlier requests are waiting**: someone ahead of you in the queue needs the same resource. Use `--wait`.

## After a restart or compaction

You may hold a lease you no longer remember:

1. `AgentLease mine --project myproj` lists the project's leases, and whether each holder is alive.
2. Re-claim yours: `AgentLease reclaim --name myproj/main/build --lease 41`. If your old session died, this adopts
   its lease and its running work (within 5 minutes of the death; after that it's freed).
3. Never take a lease whose holder is alive: that's another session's.

## Tiers

What a task claims decides how much must stay free after it's granted (the owner can change these):

| Tier | What it is | RAM that must stay free |
|---|---|---|
| small | a small check, about 100-200 MB | 4 GB |
| medium | 1 GB or more, or more than half the cores | 6 GB |
| big | any GPU or VRAM use, a whole stack, 4 GB or more, or more than three quarters of the cores | 8 GB |

A GPU task also starts only while at most 2 GB of VRAM is in use, and only if it fits.
