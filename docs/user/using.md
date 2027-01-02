# Using RISC OS in RoMac and RoWin

## The window

- **Resize the window** and RISC OS's desktop resizes to match when you let go, so it's always
  drawn at full sharpness. While you drag, the old desktop is stretched to fit.
- **RISC OS can choose a screen mode itself** (the display icon's menu on the icon bar, or a
  program's own mode): the window then takes that size.
- **Full screen:**
  - RoMac: the green button, **View → Enter Full Screen**, Control-⌘-F or ⌘-Return.
  - RoWin: **View → Full Screen** or Alt+Enter.

  Each time, a message says how to leave full screen again.
- **The status bar** under RISC OS's screen shows how fast RISC OS is running, how busy it is,
  and the screen mode. Turn it off with **View → Show Status Bar** (RoWin) or **Settings →
  Show Status Bar** (RoMac).
- **RoWin's screen scale.** On a PC whose display setting scales apps (125%, 150%), **View →
  Screen Scale** chooses between following Windows's scale and sharp whole pixels (1× or 2×).
  RoMac needs no such setting.
- **High Resolution** makes RISC OS itself sharper on a Retina or 4K-class screen: see below.
- **RoWin's menu bar** can hide itself (**Settings → Auto-Hide the Menu Bar**) and drop down
  when the pointer reaches the top of the window.
- **Restart RISC OS** starts RISC OS again from the beginning without quitting the app: RoMac
  menu → **Restart RISC OS…** (⌘⇧R), or RoWin's **File → Restart RISC OS…**. Anything not
  saved in RISC OS is lost, so the app asks first.
- **Quitting** stops RISC OS at once, so the app asks first. To close RISC OS's applications
  properly first, choose **Shutdown** from the Task Manager's menu on the icon bar.

## High Resolution

**Settings → High Resolution (Retina)** in RoMac, or **High Resolution** in RoWin, lets
RISC OS draw with every pixel of a Retina Mac's screen, or of a PC's 4K-class one. The desktop
stays the same size, and text and lines are much sharper.
It's on to start with; turning it off or on takes effect at once.

- **RoMac** uses it on a Retina display. On an ordinary display the window goes back to ordinary
  resolution by itself, and changes again when you drag it back.
- **RoWin** needs Windows's display scale to be 175% or more, or **View → Screen Scale → 2×**.
  Otherwise the menu says that it needs 2×.
- There are four times as many pixels to draw, so some programs will be slower. Turn it off if one
  is too slow.
- A program that was open when you switched may show text at the wrong size. Close it and open
  it again.

## The mouse

RISC OS uses three mouse buttons:

| RISC OS button | What it does | Mouse button |
|---|---|---|
| Select | Picks and opens things | Left |
| Menu | Opens a menu, wherever the pointer is: RISC OS has no menu bar | Middle (click the wheel) |
| Adjust | A variation on Select: for example, opens a folder and closes its parent | Right |

- **No middle button?** Turn off **Settings → RISC OS Mouse Button Order**: the right button
  is then Menu and the middle Adjust.
- **A Menu key** on a PC's keyboard (usually to the right of the space bar) works as the Menu
  button too.
- **RoMac:** a trackpad's secondary click (two-finger click) is always Menu.
- **RoWin:** a mouse's back or forward button is Menu too. If a mouse's own software sends a
  button as a left click, set that button to Middle Click there to use it as Menu.
- The scroll wheel and the trackpad scroll RISC OS's windows.

## The keyboard

Keys act as on a RISC OS keyboard. Caps Lock and Num Lock follow your computer's. A few
key combinations stay with the app rather than reaching RISC OS: on RoMac, ⌘ with a key (the
RoMac menus' shortcuts); on RoWin, Alt+Enter (full screen) and Alt+F4 (quit).

## The clipboard and drag and drop

- **Copy and paste** both ways. Text copied on your computer pastes into RISC OS with Ctrl+V;
  text copied in RISC OS pastes outside it. A picture copied on your computer pastes into
  RISC OS as a sprite or a PNG.
- **Paste files:** files copied in the Finder or Explorer paste into a RISC OS Filer window,
  which copies them into that folder. RoMac pastes with ⌘-V too.
- **Drag in:** drag files, folders, links, pictures or text from the Finder or Explorer onto
  RISC OS: onto a Filer window to copy them there, onto a program to open them in it.
- **Drag out:** drag files from RISC OS's Filer, or a document from a program's save box, onto
  the Finder, Explorer or the desktop.

RISC OS file types survive the trip: see [Files and discs](files-and-discs.md#file-types).

## Games and the mouse

Games that hide RISC OS's pointer and use the mouse to look around (Quake, Doom) need the
mouse to themselves. While RISC OS's pointer is off and the app's window is in front, the app
**captures** your mouse: the pointer disappears and every movement goes to the game.

| | RoMac | RoWin |
|---|---|---|
| Let the mouse go | Press **⌘** | Press **Ctrl+Alt** |
| Take it again | Click on the game | Click on the game |

The mouse is also let go when the game shows RISC OS's pointer (its menu, say) or when you
switch to another app. The window's title says how to let it go while it's captured.

## Game controllers

Plug a USB game pad or joystick into your Mac or PC and RISC OS can use it, as it would on a
Raspberry Pi: RISC OS's own USB joystick driver, USBJoystick, reads it. There's nothing to set
up, and a pad plugged in while RISC OS is running appears within a couple of seconds.

- **Games that support pads** bring USBJoystick with them and load it when they start, as the
  RISC OS versions of Quake II and Quake III do. Sticks, triggers, the D-pad and the buttons
  then work as in the game's own pad settings.
- **Tested:** a Google Stadia Controller on a Mac, and an Xbox One controller on a PC. Xbox
  pads in RoWin have their two triggers separate, as games expect.
- **USB only:** connect a pad by its cable. Bluetooth pads aren't given to RISC OS yet.
- **Not yet:** rumble.

## Screenshots

**RoMac:** **View → Save Screenshot** (⌘S) saves RISC OS's screen, a game's 3D picture
included, as a PNG in `HardDisc4.Screenshots`. A game keeps the mouse while you do it.
RoWin doesn't have this yet.

## 3D programs

RISC OS programs that draw with OpenGL through RISC3D, such as TORCS and ClassiCube, draw with
your graphics card: the Mac's GPU in RoMac, the PC's graphics card in RoWin. The hard disc comes
with **!RISC3D** and **!MesaLibs** in `!Boot.Resources`; keep them up to date with !PackMan, and
add **!SharedLibs** if a game's instructions ask for it.

## Installing more software

**!PackMan**, RISC OS's package manager, is in `Apps.Admin` on the hard disc. It installs
applications, games and libraries, and keeps them up to date.

## Your computer's commands

RISC OS can run commands on your computer, as you:

- `*macOS` (RoMac) or `*Windows` (RoWin), followed by a command, runs it. `*Linux` works in
  both, as on RISC OS on Linux.
- **RiSH**, in `Apps`, is a terminal window for your computer's commands. On RoWin, **Settings
  → RiSH Shell** chooses PowerShell or Command Prompt.

RISC OS programs can't see the rest of your computer's files (see
[Files and discs](files-and-discs.md)); these commands are the deliberate way out.
