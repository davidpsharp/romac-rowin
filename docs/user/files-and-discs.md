# Files and discs

## RISC OS's own hard disc

HardDisc4 is RISC OS's own disc, kept in your RISC OS folder (see
[Getting started](getting-started.md#where-your-risc-os-files-are-kept)). Its icon is on the
icon bar. In paths it's `IXFS:$.riscos.HardDisc4` in both apps, as on RISC OS on Linux.

## Your computer's files

Open the **IXFS** drive and you see your computer's useful places, not its whole disc:

| In RISC OS | RoMac | RoWin |
|---|---|---|
| `IXFS:$.Home` | Your home folder | Your user folder (`C:\Users\you`) |
| `IXFS:$.Shared` / `IXFS:$.Public` | `/Users/Shared` | The Public folder |
| `IXFS:$.Applications` | `/Applications` (read only) | |
| Cloud drives | `iCloud`, and `GoogleDrive`, `OneDrive`, `Dropbox`... as the Finder has them | `OneDrive` (and a work OneDrive), `GoogleDrive`, `Dropbox`, `iCloudDrive`, `Box` |

- **Cloud files** that are only in the cloud are downloaded when RISC OS opens them. If the
  provider refuses (it may need you to sign in again), RISC OS reports an error.
- **Hidden files** (names starting with a dot, and folders your system hides) are left out of
  Filer windows, as the Finder and Explorer leave them out. They can still be opened by name,
  or shown with **Settings → Show Hidden Mac Files** (RoMac) or **Show Hidden Windows Files**
  (RoWin).
- **Files you drop or paste** from anywhere else on your computer appear under
  `IXFS:$.riscos.drops`.
- RISC OS programs can't see or change the rest of your computer (the system, other users'
  files). This is a view, not a security sandbox: `*macOS` and `*Windows` commands still run as
  you.

## Drives on the icon bar

| | RoMac | RoWin |
|---|---|---|
| USB sticks and SD cards | Yes, as the Finder mounts them | Yes |
| Disc images | Images the Finder opens | |
| Network shares | Shares the Mac is connected to (**Settings → Drives on the Icon Bar → Show Network Shares**) | Shares Windows is connected to, lettered or not, with a folder for each share (**Settings → Drives on the Icon Bar → Show Network Shares**) |
| Your computer's own drives | | C: and the PC's other fixed drives (**Settings → Drives on the Icon Bar → Show Local Drives**), except any that Windows's Explorer is set to hide |

Each icon's menu has **Open**, **Free** and **Eject**.

### Choosing which drives appear

**Settings → Drives on the Icon Bar** lists every drive the app can see (discs, cards, disc images and network shares), with a tick by each one
on the icon bar. Untick a drive to take its icon away; tick it to bring the icon back. The app
remembers your choice, so a drive you've hidden stays hidden when you start again or plug it
back in. A hidden drive keeps working in Filer windows that are already open on it.

**Hide New Drives** in the same menu starts every drive the app hasn't seen before as hidden.

Eject is different. On RoMac it ejects the drive from the Mac, and on RoWin it takes the icon
away only until RoWin starts again (a USB stick or card is ejected from Windows).

RISC OS programs and Obey files can do the same through files in `IXFS:$.riscos.mediactl`:

| | |
|---|---|
| `*Create IXFS:$.riscos.mediactl.hide-NAME` | Hides the drive whose icon is called NAME |
| `*Create IXFS:$.riscos.mediactl.show-NAME` | Shows it again |
| `IXFS:$.riscos.mediactl.all` | Lists every drive, a line each: its RISC OS name, `shown` or `hidden`, its kind (`hard`, `removable`, `cd`, `image` or `network`) and its name on the computer, separated by tabs |

## Shared discs (ShareFS)

The **Discs** icon shows discs shared by other RISC OS computers on your network. If you run
two copies of RoMac or RoWin on one computer, only the first can use ShareFS. In the second,
clicking **Discs** or sharing a folder tells you so. To use shared discs there, quit the first
copy, then choose **Restart RISC OS** in the second.

## RISC OS-format discs (FileCore)

A disc in RISC OS's own format, such as a RISC OS Raspberry Pi card or a USB stick formatted by
RISC OS, can be given to RISC OS directly, so it reads and writes it as on a real RISC OS
machine. Your system asks for permission first: your password or Touch ID on a Mac, an
administrator's permission on Windows. Mac and Windows formatted discs are never taken: they
stay your computer's.

This is new: it has been tested on a Mac, and on Windows less so. If a RISC OS disc doesn't
appear, or doesn't read or write properly, please [report it](troubleshooting.md).

Disc image files in RISC OS's format (and any `.hdf` image) can also go in the `FileCore`
folder in your RISC OS folder; RISC OS sees each as a disc.

## File types

RISC OS keeps a file's type separately from its name; your computer uses the name's ending.
When a RISC OS file is saved on your computer, its type goes on the end of its name as `,xxx`
(for example `Notes,fff` for a Text file), and comes back as the type when RISC OS reads it.
Dots and slashes swap over: RISC OS's `photo/jpg` is your computer's `photo.jpg`.

## File names with accents and symbols

Names such as `Price£List` or `Café` work on both sides: RISC OS's characters are saved as their
Unicode equivalents, so the Finder and Explorer show them properly, and RISC OS gets exactly its
own back.

- RISC OS allows `?`, `<`, `>` and `"` in names, and Windows doesn't. RoWin saves such a file
  with another character in their place, which Explorer may show as a box or a dot. RISC OS
  still shows the name you gave.
- Names with characters RISC OS has no font for (emoji, Chinese, Greek) look garbled in RISC
  OS, but the files still open, copy and save.
