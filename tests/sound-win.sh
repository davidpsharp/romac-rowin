#!/bin/sh
# sound-win.sh
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# RoWin stage 4: RISC OS's sound reaches RoWin. A boot-alias Obey file beeps
# (VDU 7) and plays a note (needs winroot/hd4), then waits a second; RoWin dumps the stream
# (RUNWAY_SOUND_DUMP) and plays nothing (RUNWAY_SOUND_SILENT, unless
# SOUND_OUT=1), keeping the pace by the clock. Passes if the dump holds real
# samples. Run in MSYS2 MINGW64 from the repo root after building build-win.
d=winroot/tmp/runway-sound
rm -rf $d; mkdir -p $d
printf '10 VDU 7\n20 SOUND 1,-15,100,20\n30 T%%=TIME+150:REPEAT UNTIL TIME>T%%\n40 PRINT 6*7\n' > $d/beep,fd1
# sound as HardDisc4's TestBed sets it up: LinuxAudio (the audio device),
# then SoundDMA and the ROM's sound modules started again to find it
M='IXFS:$.hd4.TestBed.Modules'
cat > $d/boot,feb <<OBEY
RMLoad IXFS:\$.opt.riscos.NativeSupport
RMLoad $M.LinuxAudio
RMLoad $M.SoundControl
RMReInit SoundDMA
RMReInit SoundChannels
RMReInit SoundScheduler
RMReInit WaveSynth
BASIC -quit IXFS:\$.tmp.runway-sound.beep
OBEY
cp assets/nv.bin $d/nv.bin
export RUNWAY_ROOT=$(cygpath -m "$PWD/winroot")
export RISC_OS_Alias_IXFSBoot='Obey IXFS:$.tmp.runway-sound.boot'
export MSYS2_ARG_CONV_EXCL='*'
export RUNWAY_SOUND_DUMP=$(cygpath -m "$PWD/$d/dump.raw") RUNWAY_SOUND_LOG=1
[ "$SOUND_OUT" = 1 ] || export RUNWAY_SOUND_SILENT=1
timeout 60 build-win/runway.exe assets/RISCOS.IMG --nvram /tmp/runway-sound/nv.bin \
	--abort-on-input </dev/null >$d/out 2>$d/err
st=$?
bytes=$(stat -c %s $d/dump.raw 2>/dev/null || echo 0)
# the loudest sample (signed 16-bit), from od
peak=$(od -An -v -td2 -w2 $d/dump.raw 2>/dev/null | tr -d ' -' | sort -n | tail -1)
grep "sound:" $d/err
if tr -d '\r' < $d/out | grep -q '^ *42$' && [ "${peak:-0}" -gt 100 ]; then
	echo "PASS sound: $bytes bytes from RISC OS, peak ${peak} (exit $st)"
else
	echo "FAIL sound: $bytes bytes, peak ${peak:-none}, exit $st"; tail -n 5 $d/out $d/err; exit 1
fi
