# Menus and settings

Both apps have the same settings, in a **Settings** menu. RoMac keeps them in macOS's
preferences, RoWin in the Windows registry (`HKCU\Software\RoWin`); either way they stay
from one start to the next.

## Where things are

| | RoMac | RoWin |
|---|---|---|
| About the app | RoMac → **About RoMac** | Help → **About RoWin** |
| Restart RISC OS | RoMac → **Restart RISC OS…** (⌘⇧R) | File → **Restart RISC OS…** |
| Quit | RoMac → **Quit RoMac** (⌘Q) | File → **Quit RoWin** (Alt+F4) |
| Full screen | View → **Enter Full Screen** | View → **Full Screen** (Alt+Enter) |
| Save a screenshot | View → **Save Screenshot** (⌘S) | |
| Screen scale | | View → **Screen Scale** |
| Status bar | Settings → **Show Status Bar** | View → **Show Status Bar** |
| Check for a new version | RoMac → **Check for a New Version…** | Help → **Check for a New Version…** |
| Report a problem | Help → **Report a Problem…** | Help → **Report a Problem…** |
| The log | Help → **Show RoMac's Log** | Help → **Show RoWin's Log** |
| Extended Logging | Help → **Extended Logging** | Help → **Extended Logging** |

The **About** box shows the version, the credits, and **This build**: the app's, Tarmac's and
RISC OS's versions, the RISC OS on Linux packages installed, and your computer. **Copy Build
Details** copies them, for a problem report.

## Settings

| Setting | Default | What it does | In |
|---|---|---|---|
| **RISC OS Mouse Button Order** | On | Middle button Menu, right button Adjust, as on RISC OS. Turn off for a mouse with no middle button: right becomes Menu | Both |
| **Confirm Before Quitting** | On | Closing the window or quitting asks first, as RISC OS stops at once and unsaved work in its programs is lost. The question's "Don't ask again" turns it off | Both |
| **Show Status Bar** | On | The bar under RISC OS's screen with its speed, load, mode and scale | Both (RoWin: View menu) |
| **High Resolution** | On | RISC OS draws with every pixel of a Retina or 4K-class screen: the same size, much sharper (see [High Resolution](using.md#high-resolution)) | Both |
| **Show Hidden Mac Files** / **Show Hidden Windows Files** | Off | Shows the files the Finder or Explorer hides in RISC OS's Filer windows | Both |
| **Drives on the Icon Bar** | Every drive ticked | A tick for each drive your computer has: untick one to take its icon off the icon bar, for good (see [Choosing which drives appear](files-and-discs.md#choosing-which-drives-appear)) | Both |
| **Drives on the Icon Bar → Show Network Shares** | On | Your computer's network shares as discs on RISC OS's icon bar | Both |
| **Drives on the Icon Bar → Show Local Drives** | On | The PC's own drives (C: and others) on the icon bar | RoWin |
| **Drives on the Icon Bar → Hide New Drives** | Off | A drive the app hasn't seen before starts hidden, until you tick it | Both |
| **Auto-Hide the Menu Bar** | Off | Hides the menu bar until the pointer reaches the top of the window | RoWin |
| **RiSH Shell** | PowerShell | Whether RiSH's terminal uses PowerShell or Command Prompt | RoWin |
| **Check for New Versions at Start** | On | Looks for a new version of the app each time it starts (see [Updates](updates.md)) | Both |
| **Allow Untested RISC OS Updates** | Off | Lets !Configure's Updates install RISC OS on Linux releases this version hasn't been tested with (see [Updates](updates.md)) | Both |
| **Strict Hardware Mode** | Off | Stops programs wherever a Raspberry Pi would, to find their bugs (see [Strict Hardware Mode](strict-hardware-mode.md)) | Both |
| **Exact Instruction Counting** | Off | Counts every instruction exactly, at some cost in speed. Only for a program that turns out to need exact counts | Both |

Strict Hardware Mode and Exact Instruction Counting take effect when RISC OS restarts; the app
offers to restart it straight away.
