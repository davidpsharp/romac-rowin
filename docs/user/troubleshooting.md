# Troubleshooting

## Reporting a problem

Choose **Help → Report a Problem…** in either app. It puts the app's, Tarmac's and RISC OS's
versions and your computer's details on the clipboard, then opens the
[contact form](https://davidsharp.com/contact/) in your browser (no account needed). Paste the
details into your message and say what you did and what happened. If we need the log, we'll ask
for it (see below for where it is).

RoMac and RoWin are a separate product from RISC OS on Linux, made by David Sharp. Please send
every problem with them here, even one that looks like it's in RISC OS on Linux, and not to
Andrew Youll or the RISC OS on Linux project: if it turns out to be theirs, we'll pass it on.

## The log

**Help → Show RoMac's Log** or **Show RoWin's Log** shows it, ready to send.

| | RoMac | RoWin |
|---|---|---|
| This run's log | `~/Library/Logs/RoMac.log` | `%LOCALAPPDATA%\RoWin\rowin.log` |
| The run before | `~/Library/Logs/RoMac.previous.log` | `%LOCALAPPDATA%\RoWin\rowin.previous.log` |

Each start keeps the last run's log as the "previous" one, so if the problem was in the last
run, attach that.

## Extended Logging

If we ask for more detail: turn on **Help → Extended Logging**, then do what goes wrong again.
For that one start, the app logs everything RISC OS asks of it, with times. The title bar says
"Extended Logging" while it's on, and it turns itself off at the next start. It stops by itself
after 1 GB, so it can't fill your disc.

## Things to try

### The mouse is stuck in a game

Press **⌘** (RoMac) or **Ctrl+Alt** (RoWin) to let it go. See
[Games and the mouse](using.md#games-and-the-mouse).

### A program stops with an error that it doesn't on other machines

Check whether **Settings → Strict Hardware Mode** is on: it stops programs wherever a Raspberry
Pi would (see [Strict Hardware Mode](strict-hardware-mode.md)).

### RISC OS seems stuck

Choose **Restart RISC OS…** (RoMac menu, or RoWin's File menu). Anything not saved in RISC OS
is lost.

### Starting again from scratch

See [Getting started](getting-started.md#starting-again-from-scratch).
