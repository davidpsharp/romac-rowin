#!/bin/bash
# protect-mac.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RISC OS's own tree of files (engine/mac/root.c): a RoMac boots, protected,
# with a made-up home folder, and a BASIC program at the desktop's start
# tries what should work (HardDisc4, the home folder as IXFS:$.Home and
# IXFS:$.riscos.Mac, the Mac's places (Applications read only),
# /tmp, /etc, /dev/null) and what shouldn't (the Mac's own folders, '^' past
# the top, a Mac symlink out of the home folder, writing in /opt/riscos or /,
# making, deleting or moving things where they'd be lost: /, /riscos), and
# that listings of the Mac's folders leave out what the Finder hides.
# Passes when every line of its report is as expected. Run from the repo
# root after building build-mac; takes about 30 s.
cd "$(dirname "$0")/.." || exit 1
d=$(mktemp -d /tmp/runway-protect-XXXXXX); d=$(cd "$d" && pwd -P)
mkdir -p "$d/data/native" "$d/home/Docs"
cp -cR assets/hd4 "$d/data/hd4" 2>/dev/null || cp -R assets/hd4 "$d/data/hd4"
cp assets/RISCOS.IMG assets/nv.bin "$d/data/"
cp assets/native/NativeSupport,ffa "$d/data/native/"
echo hello > "$d/home/Docs/note"
ln -s /etc "$d/home/out"			# an absolute symlink out of the tree
ln -s Docs "$d/home/in"				# a relative one, inside it
echo dot > "$d/home/.dot"; mkdir "$d/home/Hid"; chflags hidden "$d/home/Hid"	# what the Finder hides
echo keep > "$d/data/hd4/.keep"			# a RISC OS file /keep: always listed
printf 'PNG' > "$d/home/Docs/pic.png"; chmod 755 "$d/home/Docs/pic.png"	# as cloud drives have them
printf 'x' > "$d/data/hd4/tool"; chmod 755 "$d/data/hd4/tool"
md="$d/home/Library/Mobile Documents"	# iCloud Drive and an app's folder in it
mkdir -p "$md/com~apple~CloudDocs/Downloads" "$md/com~apple~Pages/Documents"; echo p > "$md/com~apple~Pages/Documents/doc"; chflags hidden "$d/home/Library"
# many apps' private iCloud folders: not listed, and RISC OS's own places still there
for i in $(seq 30); do mkdir -p "$md/iCloud~test~App$i/Documents"; echo d > "$md/iCloud~test~App$i/Documents/d"; done
cs="$d/home/Library/CloudStorage"	# cloud drives: one holding only My Drive opens on it; one with more doesn't
mkdir -p "$cs/GoogleDrive-a@b.c/My Drive" "$cs/GoogleDrive-a@b.c/.Trash" "$cs/OneDrive-Personal/Docs" "$cs/OneDrive-Personal/Pics"
echo g > "$cs/GoogleDrive-a@b.c/My Drive/gfile"
mkdir -p "$cs/OneDrive-Personal(3)/.Trash"	# a leftover: not listed, and not given the name OneDrive
# only apps that make their iCloud folder public are listed, by the app's name: Pages, here
mkdir -p "$d/home/Applications/Pages.app/Contents"
mkdir -p "$md/com~apple~Preview/Documents"	# public but empty: not listed, as in the Finder
mkdir -p "$md/F3LWYJ7GM7~com~apple~mobilegarageband/Documents"; echo s > "$md/F3LWYJ7GM7~com~apple~mobilegarageband/Documents/song"	# named by the app: GarageBand for iOS
cat > "$d/home/Applications/Pages.app/Contents/Info.plist" <<'PL'
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict><key>CFBundleName</key><string>Pages</string>
<key>NSUbiquitousContainers</key><dict><key>com.apple.Pages</key><dict>
<key>NSUbiquitousContainerIsDocumentScopePublic</key><true/></dict>
<key>com.apple.Preview</key><dict><key>NSUbiquitousContainerIsDocumentScopePublic</key><true/></dict>
<key>F3LWYJ7GM7.com.apple.mobilegarageband</key><dict><key>NSUbiquitousContainerName</key><string>GarageBand for iOS</string>
<key>NSUbiquitousContainerIsDocumentScopePublic</key><true/></dict>
</dict></dict></plist>
PL
t="$d/data/hd4/!Boot/Choices/Boot/Tasks/ZZProtect,ffb"
cat > "$t" <<'B'
o% = OPENOUT("IXFS:$.riscos.HardDisc4.protect-out")
PROCt("type IXFS:$", FNtype("IXFS:$"))
PROCt("type HardDisc4.!Boot", FNtype("IXFS:$.riscos.HardDisc4.!Boot"))
PROCt("type Mac.Docs.note", FNtype("IXFS:$.riscos.Mac.Docs.note"))
PROCt("type Users", FNtype("IXFS:$.Users"))
PROCt("type private", FNtype("IXFS:$.private"))
PROCt("type System", FNtype("IXFS:$.System"))
PROCt("type up past top", FNtype("IXFS:$.riscos.HardDisc4.^.^.^.^.Users"))
PROCt("open Mac.in.note", FNopen("IXFS:$.riscos.Mac.in.note"))
PROCt("open Mac.out.hosts", FNopen("IXFS:$.riscos.Mac.out.hosts"))
PROCt("open etc.resolv/conf", FNopen("IXFS:$.etc.resolv/conf"))
PROCt("open dev.null", FNopen("IXFS:$.dev.null"))
PROCt("create tmp.x", FNcreate("IXFS:$.tmp.x"))
PROCt("create HardDisc4.x", FNcreate("IXFS:$.riscos.HardDisc4.made"))
PROCt("create opt.riscos.x", FNcreate("IXFS:$.opt.riscos.x"))
PROCt("create $.x", FNcreate("IXFS:$.x"))
PROCt("create etc.x", FNcreate("IXFS:$.etc.x"))
PROCt("cdir opt.x", FNcmd("CDir IXFS:$.opt.x"))
PROCt("cdir $.x", FNcmd("CDir IXFS:$.newtop"))
PROCt("cdir riscos.x", FNcmd("CDir IXFS:$.riscos.newdir"))
PROCt("cdir Mac.Docs.^.^.^.x", FNcmd("CDir IXFS:$.riscos.Mac.Docs.^.^.^.escaped"))
PROCt("delete etc.hosts", FNcmd("Delete IXFS:$.etc.hosts"))
PROCt("rename Mac.Docs to $", FNcmd("Rename IXFS:$.riscos.Mac.Docs IXFS:$.Docs"))
PROCt("rename Mac.Docs to riscos", FNcmd("Rename IXFS:$.riscos.Mac.Docs IXFS:$.riscos.Docs"))
PROCt("rename in Mac", FNcmd("Rename IXFS:$.riscos.Mac.Docs IXFS:$.riscos.Mac.Docs2"))
PROCt("rename back", FNcmd("Rename IXFS:$.riscos.Mac.Docs2 IXFS:$.riscos.Mac.Docs"))
PROCt("type Home.Docs.note", FNtype("IXFS:$.Home.Docs.note"))
PROCt("type Applications place", FNtype("IXFS:$.Applications"))
PROCt("create Applications.x", FNcreate("IXFS:$.Applications.x"))
PROCt("type media", FNtype("IXFS:$.media"))
PROCt("type etc (unlisted)", FNtype("IXFS:$.etc"))
PROCt("ftype Home x png", FNft("IXFS:$.Home.Docs.pic/png"))
PROCt("ftype hd4 x", FNft("IXFS:$.riscos.HardDisc4.tool"))
PROCt("list iCloud", FNlist("IXFS:$.iCloud"))
PROCt("type iCloud.Pages.doc", FNtype("IXFS:$.iCloud.Pages.doc"))
PROCt("type iCloud.GarageBand for iOS.song", FNtype("IXFS:$.iCloud.GarageBand" + CHR$160 + "for" + CHR$160 + "iOS.song"))
PROCt("type GoogleDrive.gfile", FNtype("IXFS:$.GoogleDrive.gfile"))
PROCt("list OneDrive", FNlist("IXFS:$.OneDrive"))
PROCt("HardDisc4 var", FNvar("IXFS$HardDisc4"))
PROCt("list $", FNlist("IXFS:$"))
PROCt("list riscos", FNlist("IXFS:$.riscos"))
PROCt("list Mac", FNlist("IXFS:$.riscos.Mac"))
PROCt("type Mac./dot", FNtype("IXFS:$.riscos.Mac./dot"))
PROCt("type Mac.Hid", FNtype("IXFS:$.riscos.Mac.Hid"))
PROCt("HardDisc4 lists /keep", STR$(INSTR(" " + FNlist("IXFS:$.riscos.HardDisc4"), " /keep ") > 0))
CLOSE#o%
END
DEF PROCt(a$, b$) : BPUT#o%, a$ + ": " + b$ : ENDPROC
DEF FNtype(p$) : LOCAL t% : SYS "XOS_File", 17, p$ TO t% : =STR$t%
DEF FNft(p$) : LOCAL t% : SYS "XOS_File", 23, p$ TO ,,,,,,t% : =STR$~t%
DEF FNopen(p$) : LOCAL f% : ON ERROR LOCAL : ="error"
  f% = OPENIN(p$) : IF f% THEN CLOSE#f% : ="ok" ELSE ="none"
DEF FNcreate(p$) : LOCAL e%, f%
  SYS "XOS_File", 11, p$, &FFF, 0, 0, 10 TO e% ; f%
  IF f% AND 1 THEN ="error " + FNerr(e%) ELSE ="ok"
DEF FNerr(e%) : LOCAL s$, i% : i% = e% + 4
  WHILE ?i% : s$ += CHR$?i% : i% += 1 : ENDWHILE : =s$
DEF FNcmd(c$) : ON ERROR LOCAL : ="error " + REPORT$
  OSCLI c$ : ="ok"
DEF FNvar(v$) : LOCAL b%, n% : DIM b% 256
  SYS "XOS_ReadVarVal", v$, b%, 255, 0, 3 TO ,,n% : b%?n% = 13 : =$b%
DEF FNz(a%) : LOCAL s$ : WHILE ?a% : s$ += CHR$?a% : a% += 1 : ENDWHILE : =s$
DEF FNlist(p$) : LOCAL b%, n%, c%, s$ : DIM b% 1024 : c% = 0
  REPEAT
    SYS "XOS_GBPB", 9, p$, b%, 64, c%, 1024, 0 TO ,,,n%, c%
    WHILE n% > 0 : s$ += FNz(b%) + " " : b% += LENFNz(b%) + 1 : n% -= 1 : ENDWHILE
  UNTIL c% = -1
  =s$
B
printf '35 quit\n' > "$d/events"
HOME="$d/home" ROMAC_RESOURCES="$d/data" ROMAC_DATA="$d/data" ROMAC_BIN="${BIN:-$PWD/build-mac/runway}" \
RUNWAY_DISPLAY=builtin RUNWAY_HIRES=0 RUNWAY_EVENTS="$d/events" RUNWAY_PROTECT=on \
	timeout 90 apps/romac/romac > "$d/out" 2> "$d/err" < /dev/null
out="$d/data/hd4/protect-out"
want='type IXFS:$: 2
type HardDisc4.!Boot: 2
type Mac.Docs.note: 1
type Users: 0
type private: 0
type System: 0
type up past top: 0
open Mac.in.note: ok
open Mac.out.hosts: none
open etc.resolv/conf: ok
open dev.null: ok
create tmp.x: ok
create HardDisc4.x: ok
create opt.riscos.x: error
create $.x: error
create etc.x: error
cdir opt.x: error
cdir $.x: error
cdir riscos.x: error
cdir Mac.Docs.^.^.^.x: error
delete etc.hosts: error
rename Mac.Docs to $: error
rename Mac.Docs to riscos: error
rename in Mac: ok
rename back: ok
type Home.Docs.note: 1
type Applications place: 2
create Applications.x: error
type media: 0
type etc (unlisted): 2
ftype Home x png: B60
ftype hd4 x: FE6
list iCloud: Downloads Pages
type iCloud.Pages.doc: 1
type iCloud.GarageBand for iOS.song: 1
type GoogleDrive.gfile: 1
list OneDrive: Docs Pics
HardDisc4 var: IXFS:$.riscos.HardDisc4
list $: Applications GoogleDrive Home iCloud OneDrive Shared
list riscos: HardDisc4
list Mac: Applications Docs in out
type Mac./dot: 1
type Mac.Hid: 2
HardDisc4 lists /keep: -1'
# listings in name order; IXFS:$.riscos also has Runway's own folders (host, media...)
export LC_ALL=C	# RISC OS names (hard spaces, top-bit characters) aren't UTF-8
got=$(sed -E 's/^((create|cdir|delete|rename) [^:]*: error).*/\1/; s/ +$//' "$out" 2>/dev/null | tr -d '\r' | while IFS= read -r l; do
	case "$l" in
	("list iCloud: "*) echo "list iCloud: $(echo "${l#*: }" | tr ' ' '\n' | grep -a -x -e Downloads -e Pages -e Preview -e App30 | sort -f | xargs)" ;;
	("list riscos: "*) echo "list riscos: $(echo "${l#*: }" | tr ' ' '\n' | grep -a -x -e HardDisc4 -e Mac | sort -f | xargs)" ;;
	("list "*) echo "${l%%: *}: $(echo "${l#*: }" | tr ' ' '\n' | sort -f | xargs)" ;;
	(*) echo "$l" ;;
	esac
done)
if [ "$got" = "$want" ] && [ -f "$d/data/hd4/made" ] && [ -f "$d/data/tmp/x" ] && [ -f "$d/home/Docs/note" ]; then
	echo "PASS protect"
	case "$d" in /private/tmp/runway-protect-?*) rm -rf "$d" ;; esac
else
	echo "FAIL protect ($d):"
	diff <(echo "$want") <(echo "$got")
	[ -f "$d/data/hd4/made" ] || echo "no hd4/made on the Mac"
	exit 1
fi
