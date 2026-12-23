/*
 * sound.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * RISC OS's sound, played through CoreAudio (macOS).
 *
 * RISC OS on Linux's LinuxAudio module (the audio device for RISC OS
 * Open's SoundDMA) opens /run/riscos-sound for writing and writes each
 * buffer as a 12-byte header (the word "RSND", the sample rate in Hz, the
 * byte count: little-endian words) and that many bytes of signed 16-bit
 * stereo, left first. On Linux, the release's rol-snd reads the FIFO and
 * plays it. Here, opening that path gives RISC OS the write end of a pipe,
 * and a thread reads it into a short ring that a CoreAudio output unit plays
 * from. The thread reads only while the ring has room, so a full pipe holds
 * RISC OS back and the Mac's audio clock sets the pace, as the sound card's
 * does with rol-snd. macOS converts RISC OS's rate to the device's.
 *
 * RUNWAY_NO_SOUND=1 leaves the path absent (RISC OS then has no sound).
 * RUNWAY_SOUND_LOG=1 logs starts, stops and short buffers; RUNWAY_SOUND_DUMP=
 * FILE also writes what RISC OS sends to FILE (raw 16-bit stereo), for tests.
 */
#include <AudioToolbox/AudioToolbox.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "runway.h"

#define RING 16384u			/* frames; a power of two */
#define RSND 0x444E5352u		/* "RSND" */

static uint32_t ring[RING];		/* one stereo frame per word */
static _Atomic uint32_t head, tail;	/* written by the reader, read by CoreAudio */
static AudioUnit unit;
static unsigned unit_rate;
static bool unit_running;
static _Atomic int underruns;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int reading = -1;		/* the read end while a writer is open */
static struct stat wst;			/* the write end, to know it by */

static OSStatus render(void *ctx, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts,
		       UInt32 bus, UInt32 frames, AudioBufferList *io)
{
	(void)ctx; (void)ts; (void)bus;
	uint32_t *out = io->mBuffers[0].mData;
	uint32_t t = atomic_load_explicit(&tail, memory_order_relaxed);
	uint32_t h = atomic_load_explicit(&head, memory_order_acquire);
	uint32_t n = h - t;
	if (n > frames)
		n = frames;
	for (uint32_t i = 0; i < n; i++)
		out[i] = ring[(t + i) & (RING - 1)];
	if (n < frames) {
		memset(out + n, 0, (frames - n) * 4);
		if (h != t || n == 0)
			atomic_fetch_add(&underruns, 1);
		if (n == 0)
			*flags |= kAudioUnitRenderAction_OutputIsSilence;
	}
	atomic_store_explicit(&tail, t + n, memory_order_release);
	return noErr;
}

static void unit_stop(void)
{
	if (unit_running) {
		AudioOutputUnitStop(unit);
		unit_running = false;
	}
}

/* the output unit, playing 16-bit stereo at rate; false if macOS refuses */
static bool unit_start(unsigned rate)
{
	OSStatus e;
	if (!unit) {
		AudioComponentDescription d = {
			.componentType = kAudioUnitType_Output,
			.componentSubType = kAudioUnitSubType_DefaultOutput,
			.componentManufacturer = kAudioUnitManufacturer_Apple,
		};
		AudioComponent c = AudioComponentFindNext(NULL, &d);
		if (!c || (e = AudioComponentInstanceNew(c, &unit))) {
			rw_log("sound: no default output unit");
			unit = NULL;
			return false;
		}
		AURenderCallbackStruct cb = { .inputProc = render };
		AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb);
	}
	if (rate != unit_rate) {
		unit_stop();
		AudioUnitUninitialize(unit);
		AudioStreamBasicDescription f = {
			.mSampleRate = rate,
			.mFormatID = kAudioFormatLinearPCM,
			.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
			.mBytesPerPacket = 4, .mFramesPerPacket = 1, .mBytesPerFrame = 4,
			.mChannelsPerFrame = 2, .mBitsPerChannel = 16,
		};
		if ((e = AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f)) ||
		    (e = AudioUnitInitialize(unit))) {
			rw_log("sound: macOS won't play 16-bit stereo at %u Hz (%d)", rate, (int)e);
			unit_rate = 0;
			return false;
		}
		unit_rate = rate;
		if (rw_getenv("RUNWAY_SOUND_LOG"))
			rw_log("sound: playing at %u Hz", rate);
	}
	if (!unit_running) {
		if ((e = AudioOutputUnitStart(unit))) {
			rw_log("sound: can't start the output (%d)", (int)e);
			return false;
		}
		unit_running = true;
	}
	return true;
}

static bool read_all(int fd, void *buf, size_t n)
{
	size_t done = 0;
	while (done < n) {
		ssize_t r = read(fd, (char *)buf + done, n - done);
		if (r == 0)
			return false;
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		done += (size_t)r;
	}
	return true;
}

/* how much the ring holds before the reader waits: RISC OS keeps that much,
   plus the pipe's, ahead of what is heard */
static uint32_t ahead(unsigned rate)
{
	uint32_t n = rate / 25;			/* 40 ms */
	return n < RING ? n : RING;
}

static void *reader(void *arg)
{
	int fd = (int)(intptr_t)arg;
	static uint32_t buf[16384];
	pthread_setname_np("RoMac sound");
	const char *dp = rw_getenv("RUNWAY_SOUND_DUMP");
	FILE *dump = dp ? fopen(dp, "ab") : NULL;
	for (;;) {
		uint32_t h[3];
		if (!read_all(fd, h, sizeof h))
			break;
		if (h[0] != RSND || h[2] > sizeof buf || (h[2] & 3) || h[1] < 4000 || h[1] > 192000) {
			rw_log("sound: a bad stream from RISC OS (%08x, %u Hz, %u bytes)", h[0], h[1], h[2]);
			break;
		}
		if (!read_all(fd, buf, h[2]))
			break;
		uint32_t frames = h[2] / 4;
		if (dump)
			fwrite(buf, 4, frames, dump);
		if (h[1] != unit_rate || !unit_running) {
			/* a new rate: let what is queued play out first */
			while (atomic_load(&head) != atomic_load(&tail) && unit_running)
				usleep(2000);
			if (!unit_start(h[1])) {
				/* no output: keep RISC OS at its real pace */
				usleep((useconds_t)(frames * 1000000ull / h[1]));
				continue;
			}
		}
		uint32_t limit = ahead(h[1]);
		for (uint32_t i = 0; i < frames;) {
			uint32_t hd = atomic_load_explicit(&head, memory_order_relaxed);
			uint32_t used = hd - atomic_load_explicit(&tail, memory_order_acquire);
			if (used >= limit) {
				usleep(2000);
				continue;
			}
			uint32_t n = limit - used;
			if (n > frames - i)
				n = frames - i;
			for (uint32_t k = 0; k < n; k++)
				ring[(hd + k) & (RING - 1)] = buf[i + k];
			atomic_store_explicit(&head, hd + n, memory_order_release);
			i += n;
		}
	}
	/* RISC OS closed the FIFO (its sound stopped): play out, then stop */
	for (int w = 0; w < 50 && atomic_load(&head) != atomic_load(&tail) && unit_running; w++)
		usleep(2000);
	if (dump)
		fclose(dump);
	pthread_mutex_lock(&lock);
	unit_stop();
	close(fd);
	reading = -1;
	int u = atomic_exchange(&underruns, 0);
	pthread_mutex_unlock(&lock);
	if (u && rw_getenv("RUNWAY_SOUND_LOG"))
		rw_log("sound: stopped (%d short buffers)", u);
	return NULL;
}

/* FIONREAD on the FIFO's write end, as Linux answers it: the bytes RISC OS
   has written that aren't yet played (in the pipe, and in the ring). LinuxAudio
   keeps about 50 ms queued by it. */
bool sound_queued(int fd, int *bytes)
{
	struct stat st;
	if (reading < 0 || fstat(fd, &st) || st.st_dev != wst.st_dev || st.st_ino != wst.st_ino)
		return false;
	int inpipe = 0;
	ioctl(reading, FIONREAD, &inpipe);
	uint32_t inring = atomic_load(&head) - atomic_load(&tail);
	*bytes = inpipe + (int)inring * 4;
	return true;
}

int sound_open(const char *path, int host_flags)
{
	if (strcmp(path, "/run/riscos-sound"))
		return -ENOSYS;
	if (rw_getenv("RUNWAY_NO_SOUND"))
		return -ENOENT;
	if ((host_flags & O_ACCMODE) != O_WRONLY)
		return -ENXIO;
	pthread_mutex_lock(&lock);
	if (reading >= 0) {
		/* one writer at a time, as RISC OS has */
		pthread_mutex_unlock(&lock);
		return -EBUSY;
	}
	int p[2];
	if (pipe(p)) {
		pthread_mutex_unlock(&lock);
		return -errno;
	}
	fcntl(p[0], F_SETFD, FD_CLOEXEC);
	fcntl(p[1], F_SETFD, FD_CLOEXEC);
	/* the guest's fd: its own close-on-exec and non-blocking choice */
	if (!(host_flags & O_CLOEXEC))
		fcntl(p[1], F_SETFD, 0);
	if (host_flags & O_NONBLOCK)
		fcntl(p[1], F_SETFL, O_NONBLOCK);
	reading = p[0];
	fstat(p[1], &wst);
	atomic_store(&head, 0);
	atomic_store(&tail, 0);
	pthread_t th;
	if (pthread_create(&th, NULL, reader, (void *)(intptr_t)p[0])) {
		close(p[0]);
		close(p[1]);
		reading = -1;
		pthread_mutex_unlock(&lock);
		return -EAGAIN;
	}
	pthread_detach(th);
	pthread_mutex_unlock(&lock);
	return p[1];
}
