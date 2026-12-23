#!/bin/sh
# risc3d-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin's RISC3D (engine/win/risc3d.c, rowin-3d.exe): Andy Youll's
# command-line tests through Linux3D and RoWin's player, booted headless
# from an Obey file. Run in MSYS2 MINGW64 from the repo root after building
# build-win, with R3DKIT a folder holding !RISC3D (0.05 on: RISC3D,ffa and
# GPU/Linux3D,ffa; not in git, as its GPU folder has GPL code) and Andy's
# test programs built for RISC OS (r3dinfo,ff8 r3dtest,ff8 gl1test,ff8
# targettest,ff8 gl3test,ff8, and TargetExpected,fff from his kit).
#
# Over SSH Windows gives only its software OpenGL 1.1 (GDI Generic), which
# can't draw for RISC3D: then the test checks the plumbing (the player
# starts, the shared area arrives as a memfd and maps, the info player
# answers) and that RISC3D says why there's no context. In a desktop
# session with a GPU (GPU=1) it checks the tests' results too.
cd "$(dirname "$0")/.." || exit 2
k=${R3DKIT:?set R3DKIT to the folder with !RISC3D and the test programs}
root=${ROOT:-winroot-r3d}
d=$root/tmp/r3d
rm -rf "$d"; mkdir -p "$d" "$root/opt/riscos"
cp -r "$k/." "$d/"
# what the test programs (built with GCC for RISC OS) need: HardDisc4's
h=${HD4:-assets/hd4}
mkdir -p "$d/Modules"
for f in VFPSupport ARMEABISupport SharedULib; do
	for m in "$h/!Boot/Resources/!System/400/Modules" "$h/TestBed/Modules"; do
		[ -f "$d/Modules/$f,ffa" ] || cp "$m/$f,ffa" "$d/Modules/" 2>/dev/null
	done
	[ -f "$d/Modules/$f,ffa" ] || { echo "no $f module (HD4=$h)"; exit 2; }
done
cp assets/nv.bin "$d/"
cp assets/native/NativeSupport,ffa "$root/opt/riscos/"
# Linux3D starts only where /opt/riscos/rol-3d exists (win/app.c writes it)
printf '#!/bin/sh\nexit 0\n' > "$root/opt/riscos/rol-3d"
cat > "$d/boot,feb" <<'OBEY'
RMLoad IXFS:$.opt.riscos.NativeSupport
RMEnsure VFPSupport 0.02 RMLoad IXFS:$.tmp.r3d.Modules.VFPSupport
RMEnsure ARMEABISupport 0 RMLoad IXFS:$.tmp.r3d.Modules.ARMEABISupport
RMEnsure SharedUnixLibrary 0 RMLoad IXFS:$.tmp.r3d.Modules.SharedULib
Set RISC3D$Dir IXFS:$.tmp.r3d.!RISC3D
Set RISC3D$Path <RISC3D$Dir>.
RMLoad <RISC3D$Dir>.RISC3D
Echo R3D info
Run IXFS:$.tmp.r3d.r3dinfo
RISC3D
Echo R3D test
Run IXFS:$.tmp.r3d.r3dtest 300
Run IXFS:$.tmp.r3d.r3dtest 300 vbo
Echo R3D gl1
Run IXFS:$.tmp.r3d.gl1test IXFS:$.tmp.r3d.GLPicture
Run IXFS:$.tmp.r3d.gl1test bench
Echo R3D target
Run IXFS:$.tmp.r3d.targettest { > IXFS:$.tmp.r3d.TargetResults }
Echo R3D gl3
Run IXFS:$.tmp.r3d.gl3test all IXFS:$.tmp.r3d.GL3
Echo R3D end
OBEY
export RUNWAY_ROOT=$(cygpath -m "$PWD/$root") MSYS2_ARG_CONV_EXCL='*'
export RISC_OS_Alias_IXFSBoot='Obey IXFS:$.tmp.r3d.boot'
export RUNWAY_3D_PLAYER=${RUNWAY_3D_PLAYER:-$(cygpath -m "$PWD/build-win/rowin-3d.exe")}
timeout ${SECS:-120} build-win/runway.exe assets/RISCOS.IMG --nvram /tmp/r3d/nv.bin --abort-on-input \
	</dev/null >"$d/out" 2>"$d/err"
st=$?
tr -d '\r' < "$d/out" | sed -n '/^R3D info/,/^R3D end/p' > "$d/results"
cat "$d/results"
grep -a '3d\|rol-3d' "$d/err" | head -20
fail=0
check() {	# check NAME CONDITION...
	n=$1; shift
	if "$@"; then echo "PASS $n"; else echo "FAIL $n"; fail=1; fi
}
check "the run ends (exit $st)" grep -q '^R3D end' "$d/results"
check "the info player answers" grep -aq 'rol-3d: draws with' "$d/err"
check "a context's player started" grep -aq '3d: drawing with the PC' "$d/err"
check "no player left running" sh -c '! tasklist | grep -qi rowin-3d'
if grep -aq 'rol-3d: draws with: GPU' "$d/err"; then
	check "r3dinfo: on the GPU" grep -q 'Linux3D.*drawing on a GPU' "$d/results"
	check "r3dtest: both ways" sh -c "[ \$(grep -c '^r3dtest ok' '$d/results') = 2 ]"
	check "gl1test: no GL errors" grep -q '^glGetError: &0' "$d/results"
	# (after the first line, which names who drew)
	tr -d '\r' < "$d/TargetResults" | tail -n +2 > "$d/t.got"
	tr -d '\r' < "$d/TargetExpected,fff" | tail -n +2 > "$d/t.want"
	check "targettest: as OSMesa draws" sh -c "[ \"\$(cat '$d/t.got')\" = \"\$(cat '$d/t.want')\" ]"
	check "gl3test: OpenGL 3.1" sh -c "sed -n '/^gl3 (RISC3D)/,/^picture/p' '$d/results' | grep -q '^error: &0'"
	grep '^[0-9]* frames in\|^bench:' "$d/results"
else
	echo "(no GPU: Windows's OpenGL here can't draw for RISC3D; the contexts' errors say why)"
	check "r3dtest says why" grep -q '^RISC3D:' "$d/results"
fi
exit $fail
