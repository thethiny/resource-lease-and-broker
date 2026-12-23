# Using the broker as the PC's owner

The broker keeps AI agents from overloading your PC: they ask it before heavy work, and it says yes only when the
PC can take it. You come first. This page covers what you see and what you can change.

## Installing it

Run `AgentResourceBroker.exe` (keep `AgentLease.exe` next to it). It asks:

- **Install**: copies both programs to `%LOCALAPPDATA%\Programs\AgentResourceBroker` (for you only, no admin rights),
  adds that folder to **your** PATH so agents can call `AgentLease`, and starts the installed copy. Tick **Start with
  Windows** to have it start with you. Nothing else on the PC changes: no system files, no system PATH.
- **Run portable**: runs from where it is, this time. Only its settings are saved. Agents need `AgentLease.exe` on
  their PATH, or its full path.

Running a newer download and choosing Install again updates it: the new programs are copied first, then the running
broker exits (keeping its leases) and the new one starts. An `AgentLease` an agent is running at that moment keeps
running; the new one is used from its next call. If the update can't finish, the old programs stay and the broker
starts again. The **Start with Windows** tick keeps your earlier choice.

The broker opens with its window. Started with Windows, it starts in the tray with its window closed. Only one
broker runs at a time: starting the installed copy again brings up the running one's window (a copy that isn't
installed asks Install or Run portable first).

To remove it, right-click the tray icon and choose **Uninstall...** (shown on the installed copy). It takes the
folder off your PATH and off Start with Windows, removes the programs once the broker has exited, and asks whether to
keep your settings. Not keeping them deletes `config.json`, `state.json` and `update.json` from
`%LOCALAPPDATA%\AgentResourceBroker`, and that folder only if nothing else is in it. Only the broker's own files are
removed from its program folder. An `AgentLease` an agent is still running is removed when that work ends (at the
latest at your next sign-in); uninstall tells you when that's the case.

## Updates

The broker checks GitHub for a new release at most once a day: a minute after it starts if a day has passed, then
daily (a PC that slept checks when it wakes). When there's one, a
notice pops up from the tray icon; click it (or **Update to …** in the tray menu) to choose:

- **Update now**: downloads the new version, checks it matches its release, and installs it the same way as a
  download would (the broker restarts and keeps its leases).
- **Remind me tomorrow** / **Remind me in 7 days**: no notice until then.
- **Never**: no more automatic checks. **Check for updates** in the tray menu still works, and choosing a reminder
  there turns them back on.

A portable copy is told about new versions too, and its button opens the download page instead.

From a script: `--check-update` prints the latest version, `--update-now` installs it if it's newer.

## Scripts

`AgentResourceBroker.exe --install [--startup | --no-startup]` (neither: an existing install keeps its Start with
Windows choice, a new one starts without), `--uninstall [--remove-settings]`, and `--portable` to skip the question. It's a windowed program, so wait for it to see its result: `start /wait AgentResourceBroker.exe
--install` in cmd, or `Start-Process -Wait` in PowerShell. `--uninstall` asks a running broker to exit first; one
started with `--no-dialog` can't be asked, so stop it yourself before. Installing over version 1.0 stops its broker too.

The broker answers only programs running as your own Windows user. An agent whose commands run as a separate
account (some sandboxes do) sees it as not running.

## The tray icon

The folded cube with a badge says how free your PC is:

| Badge | Means |
|---|---|
| ✓ green | Free for agents: nothing leased, and a normal task would be granted now. |
| ⏳ amber | An agent is using it, and there's still room. |
| ✗ red | Not free for agents: a normal task would be refused, someone is waiting, or you're gaming. |
| ⚠ red | Not free for agents nor you: the PC itself is low on memory. |

Hover it to see the state, how busy RAM, CPU, GPU and VRAM are (a `*` where an agent uses them), and how much the
broker itself uses (when it fits: Windows shows tooltips of up to 127 characters). Click it to open the window. Right-click: **Open**, **Start with Windows** (installed copy only; greyed out on a portable one), **Update to …** (when one is out), **Check for updates**,
**Uninstall...** (installed copy; greyed out while an update downloads), **Exit**.

Closing the window keeps the broker running in the tray, and a notice from the tray says so (Settings can make the
X exit instead). **Exit** stops it: agents can't get leases until it runs again, and their leases are kept and picked
up when it starts.

## The window

On Windows 11 the title bar is coloured by the same state as the badge: blue when free, orange while an agent is
using the PC, red when there's no room for agents, dark red when there's none for you either.

The panel on the right shows each resource as a bar of the PC's total use. The lighter part is what agents use, and
the line under it says which agent. A bar is blue while no agent uses that resource, orange while one does, and red
when agents can't get any more of it. At the bottom: how much RAM and CPU the broker itself uses.

The tabs (a button is greyed out until it can act: pick a row first; Suspend only for a running lease, Resume only
for a suspended one):

- **Leases**: every lease and the queue. Buttons:
  - **Release**: ends a lease.
  - **Suspend** / **Resume**: pause a lease's work (its memory stays held).
  - **End work**: ends its programs.
  - **Let through**: grants a waiting request now.
  - **Remove**: takes a request out of the queue.
- **Notices**: what needs you: an agent died while its work runs, an agent didn't release, a lease is far past its
  time, or work uses well over its claim. Nothing is stopped for you; you decide.
- **Watch list**: your games (see below).
- **Processes**: every program with its RAM, CPU and VRAM and who owns it. **Add to watch list** adds one to your
  watch list; **Mark as expected** marks it as a program you expect.
- **Limits**: what counts as small, medium and big, how much must stay free at each, the families' limits, and
  programs you expect (Docker, WSL, VS Code) so they show as known rather than as a surprise.
- **Log**: what the broker decided and why.
- **Settings**: what the window's X does (keep running in the tray, or exit), Start with Windows (a portable copy
  can't start with Windows: it would start from wherever the file happens to be; **Install...** is right there),
  the version and licence, the link to the repository, and **Check for updates**.

## Game mode and the watch list

While a program on your watch list runs, heavy agent work that needs what that program uses waits. Small tasks
still pass. Work that was already running isn't stopped. Game mode ends about 2 minutes after the game closes.

The watch list starts empty. To add a game:

1. Start the game, open the **Processes** tab, pick its program and click **Add to watch list**. The Watch list tab
   opens with a name and a pattern proposed from the program's name (`MyGameClient-Win64-Shipping.exe` becomes
   `MyGame*`); the preview shows which running programs the pattern catches.
2. Tick what the game needs: RAM, CPU, GPU, VRAM. Only agent work heavy on those waits.
3. Add **exceptions** for your own tools that share the game's name.
4. Click **Add as new**.

You can also switch game mode on and off by hand with the button at the top.

## Where your settings live

`%LOCALAPPDATA%\AgentResourceBroker\config.json` holds your watch list, limits and timings;
`state.json` beside it holds the leases. Back up `config.json` if you've built up a watch list.
