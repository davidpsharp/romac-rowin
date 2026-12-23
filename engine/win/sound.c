/*
 * sound.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * RISC OS's sound, played through WASAPI (Windows).
 *
 * RISC OS on Linux's LinuxAudio module (the audio device for RISC OS
 * Open's SoundDMA) opens /run/riscos-sound for writing and writes each
 * buffer as a 12-byte header (the word "RSND", the sample rate in Hz, the
 * byte count: little-endian words) and that many bytes of signed 16-bit
 * stereo, left first. On macOS (mac/sound.c) the path is a pipe a thread
 * drains; here it's one of RoWin's own descriptors (win/syscall.c's
 * K_SOUND), whose writes go straight into a ring that a WASAPI shared-mode
 * stream plays from. A write takes what fits; a full ring holds RISC OS back
 * (as a full FIFO does on Linux), so Windows's audio clock sets the pace.
 * Windows converts RISC OS's rate to the device's.
 *
 * RUNWAY_NO_SOUND=1 leaves the path absent (RISC OS then has no sound).
 * RUNWAY_SOUND_LOG=1 logs starts, stops and short buffers.
 * RUNWAY_SOUND_DUMP=FILE writes what RISC OS sends to FILE (raw 16-bit
 * stereo); RUNWAY_SOUND_SILENT=1 plays nothing, keeping the pace by the
 * clock instead (for tests on a machine someone is using).
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include "host.h"
#include "win.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RING 16384u		/* frames (64 KB, as a Linux pipe holds); a power of two */
#define RSND 0x444E5352u	/* "RSND" */

static const GUID my_CLSID_MMDeviceEnumerator =
	{ 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID my_IID_IMMDeviceEnumerator =
	{ 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const GUID my_IID_IAudioClient =
	{ 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const GUID my_IID_IAudioRenderClient =
	{ 0xF294ACFC, 0x3146, 0x4483, { 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2 } };

static uint32_t ring[RING];		/* one stereo frame per word */
static volatile uint32_t head, tail;	/* head: the writer's (guest); tail: the player's */
static volatile unsigned ring_rate;	/* the rate of what's in the ring */
static volatile bool open_now, closing;
static volatile LONG underruns;
static SRWLOCK lock = SRWLOCK_INIT;	/* open and close */
static HANDLE data_ev;			/* the writer has put something in the ring */
static bool player_up;
static FILE *dump;
static volatile LONG in_peak, in_frames, out_frames;	/* for RUNWAY_SOUND_LOG's report each second */

/* the stream parser: the writer's state, between writes */
static uint8_t hdr[12];
static unsigned hdr_have;
static uint32_t body_left;		/* bytes of samples still to come in this buffer */
static unsigned body_rate;
static uint8_t part[4];			/* a frame split between writes */
static unsigned part_have;
static bool bad;

static uint32_t used(void) { return __atomic_load_n(&head, __ATOMIC_ACQUIRE) - __atomic_load_n(&tail, __ATOMIC_ACQUIRE); }

/* ---- the player ---- */

struct out {
	IMMDeviceEnumerator *en;
	IAudioClient *ac;
	IAudioRenderClient *rc;
	HANDLE ev;
	UINT32 frames;
	unsigned rate;
	bool running;
};

static void out_close(struct out *o)
{
	if (o->ac) {
		if (o->running)
			IAudioClient_Stop(o->ac);
		if (o->rc)
			IAudioRenderClient_Release(o->rc);
		IAudioClient_Release(o->ac);
	}
	o->ac = NULL;
	o->rc = NULL;
	o->running = false;
	o->rate = 0;
}

/* a shared-mode stream of 16-bit stereo at rate: false if Windows refuses */
static bool out_open(struct out *o, unsigned rate)
{
	out_close(o);
	if (rw_getenv("RUNWAY_SOUND_SILENT"))
		return false;
	HRESULT e;
	IMMDevice *dev = NULL;
	if (!o->en && FAILED(e = CoCreateInstance(&my_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
						  &my_IID_IMMDeviceEnumerator, (void **)&o->en))) {
		rw_log("sound: no audio devices (%08lx)", (unsigned long)e);
		return false;
	}
	if (FAILED(e = IMMDeviceEnumerator_GetDefaultAudioEndpoint(o->en, eRender, eConsole, &dev))) {
		rw_log("sound: no output device (%08lx)", (unsigned long)e);
		return false;
	}
	e = IMMDevice_Activate(dev, &my_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&o->ac);
	IMMDevice_Release(dev);
	if (FAILED(e)) {
		o->ac = NULL;
		rw_log("sound: can't use the output device (%08lx)", (unsigned long)e);
		return false;
	}
	WAVEFORMATEX wf = { .wFormatTag = WAVE_FORMAT_PCM, .nChannels = 2, .nSamplesPerSec = rate,
			    .nAvgBytesPerSec = rate * 4, .nBlockAlign = 4, .wBitsPerSample = 16 };
	/* 20 ms of buffer: Windows converts the rate and format to the device's */
	e = IAudioClient_Initialize(o->ac, AUDCLNT_SHAREMODE_SHARED,
				    AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
					    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
				    200000, 0, &wf, NULL);
	if (SUCCEEDED(e))
		e = IAudioClient_SetEventHandle(o->ac, o->ev);
	if (SUCCEEDED(e))
		e = IAudioClient_GetBufferSize(o->ac, &o->frames);
	if (SUCCEEDED(e))
		e = IAudioClient_GetService(o->ac, &my_IID_IAudioRenderClient, (void **)&o->rc);
	if (FAILED(e)) {
		rw_log("sound: can't play %u Hz (%08lx)", rate, (unsigned long)e);
		out_close(o);
		return false;
	}
	o->rate = rate;
	if (rw_getenv("RUNWAY_SOUND_LOG"))
		rw_log("sound: playing at %u Hz (%u frames of buffer)", rate, o->frames);
	return true;
}

/* frames from the ring into WASAPI's buffer: as many as it has room for */
static void out_fill(struct out *o)
{
	UINT32 pad = 0;
	if (FAILED(IAudioClient_GetCurrentPadding(o->ac, &pad)))
		return;
	uint32_t room = o->frames - pad, have = used();
	uint32_t n = have < room ? have : room;
	if (n) {
		BYTE *p;
		if (FAILED(IAudioRenderClient_GetBuffer(o->rc, n, &p)))
			return;
		uint32_t t = tail;
		for (uint32_t i = 0; i < n; i++)
			((uint32_t *)p)[i] = ring[(t + i) & (RING - 1)];
		__atomic_store_n(&tail, t + n, __ATOMIC_RELEASE);
		win_ready_changed();	/* room for RISC OS's next write */
		IAudioRenderClient_ReleaseBuffer(o->rc, n, 0);
		InterlockedAdd(&out_frames, (LONG)n);
	} else if (!pad && open_now)
		InterlockedIncrement(&underruns);
	if (!o->running && SUCCEEDED(IAudioClient_Start(o->ac)))
		o->running = true;
}

static void *player(void *arg)
{
	(void)arg;
	CoInitializeEx(NULL, COINIT_MULTITHREADED);
	struct out o = { .ev = CreateEventW(NULL, FALSE, FALSE, NULL) };
	uint64_t paced = 0;	/* with no output: when (monotonic ns) the next frames are due */
	bool log = rw_getenv("RUNWAY_SOUND_LOG") != NULL;
	uint64_t next_log = win_clock_ns(1) + 1000000000ull;
	for (;;) {
		if (log && win_clock_ns(1) >= next_log) {
			LONG fi = InterlockedExchange(&in_frames, 0), fo = InterlockedExchange(&out_frames, 0);
			LONG pk = InterlockedExchange(&in_peak, 0);
			if (fi || fo)
				rw_log("sound: %ld frames from RISC OS (peak %ld), %ld to Windows%s", fi, pk, fo,
				       o.ac ? (o.running ? "" : " (stopped)") : " (no output)");
			next_log += 1000000000ull;
		}
		if (!used()) {
			if (closing && !open_now) {
				/* RISC OS's sound stopped: let the device's buffer play out, then stop */
				for (int w = 0; w < 50 && o.running; w++) {
					UINT32 pad = 0;
					if (FAILED(IAudioClient_GetCurrentPadding(o.ac, &pad)) || !pad)
						break;
					Sleep(2);
				}
				if (o.running) {
					IAudioClient_Stop(o.ac);
					IAudioClient_Reset(o.ac);
					o.running = false;
				}
				closing = false;
				LONG u = InterlockedExchange(&underruns, 0);
				if (rw_getenv("RUNWAY_SOUND_LOG"))
					rw_log("sound: stopped (%ld short buffers)", u);
			}
			WaitForSingleObject(data_ev, o.running ? 10 : 200);
			if (o.running && used())
				out_fill(&o);
			continue;
		}
		unsigned rate = ring_rate;
		if (rate != o.rate) {
			if (!out_open(&o, rate))
				o.rate = 0;
			paced = win_clock_ns(1);
		}
		if (!o.ac) {
			/* no output: take the frames at the real pace */
			uint64_t now = win_clock_ns(1);
			if (now < paced) {
				Sleep(2);
				continue;
			}
			uint32_t n = used(), chunk = rate / 100 ? rate / 100 : 1;	/* 10 ms */
			if (n > chunk)
				n = chunk;
			__atomic_store_n(&tail, tail + n, __ATOMIC_RELEASE);
			win_ready_changed();
			paced = (now > paced + 100000000ull ? now : paced) + (uint64_t)n * 1000000000ull / rate;
			continue;
		}
		out_fill(&o);
		WaitForSingleObject(o.ev, 20);
	}
	return NULL;
}

/* ---- the guest's side ---- */

int win_sound_open(void)
{
	if (rw_getenv("RUNWAY_NO_SOUND"))
		return -ENOENT;
	AcquireSRWLockExclusive(&lock);
	if (open_now) {
		/* one writer at a time, as RISC OS has */
		ReleaseSRWLockExclusive(&lock);
		return -EBUSY;
	}
	/* wait for the last stream to play out (a new one may change the rate) */
	for (int w = 0; w < 100 && used(); w++)
		Sleep(2);
	hdr_have = 0;
	body_left = 0;
	part_have = 0;
	bad = false;
	open_now = true;
	if (!player_up) {
		data_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
		pthread_t th;
		pthread_create(&th, NULL, player, NULL);
		pthread_detach(th);
		player_up = true;
	}
	const char *dp = rw_getenv("RUNWAY_SOUND_DUMP");
	if (dp && !dump)
		dump = fopen(dp, "ab");
	ReleaseSRWLockExclusive(&lock);
	return 0;
}

void win_sound_close(void)
{
	AcquireSRWLockExclusive(&lock);
	open_now = false;
	closing = true;
	if (dump)
		fflush(dump);
	if (data_ev)
		SetEvent(data_ev);
	ReleaseSRWLockExclusive(&lock);
}

/* the bytes the guest has written that aren't yet played (FIONREAD, as
   Linux answers it on the FIFO): LinuxAudio keeps about 50 ms queued */
int win_sound_queued(void)
{
	return (int)(used() * 4 + part_have);
}

/* can a write take anything now? */
bool win_sound_room(void)
{
	if (bad)
		return true;
	if (hdr_have < 12 || !body_left)
		return true;	/* a header always goes in */
	if (body_rate != ring_rate && used())
		return false;	/* the old rate's frames play out first */
	return used() < RING;
}

/* RISC OS writes n bytes: how many were taken (0: the ring is full, try
   again when win_sound_room says), or -EIO for a broken stream */
ssize_t win_sound_write(const uint8_t *p, size_t n)
{
	if (bad)
		return -EIO;
	size_t done = 0;
	while (done < n) {
		if (!body_left) {
			/* the header */
			size_t k = 12 - hdr_have < n - done ? 12 - hdr_have : n - done;
			memcpy(hdr + hdr_have, p + done, k);
			hdr_have += (unsigned)k;
			done += k;
			if (hdr_have < 12)
				break;
			uint32_t h[3];
			memcpy(h, hdr, 12);
			if (h[0] != RSND || (h[2] & 3) || h[1] < 4000 || h[1] > 192000) {
				rw_log("sound: a bad stream from RISC OS (%08x, %u Hz, %u bytes)", h[0], h[1], h[2]);
				bad = true;
				return done ? (ssize_t)done : -EIO;
			}
			body_rate = h[1];
			body_left = h[2];
			hdr_have = body_left ? 12 : 0;
			continue;
		}
		/* samples: whole frames into the ring while it has room */
		if (body_rate != ring_rate) {
			if (used())
				break;
			ring_rate = body_rate;
		}
		uint32_t hd = head, free_frames = RING - used();
		size_t got = 0;
		while (done < n && body_left && (free_frames || part_have < 3)) {
			part[part_have++] = p[done++];
			body_left--;
			got++;
			if (part_have == 4) {
				uint32_t f;
				memcpy(&f, part, 4);
				ring[hd++ & (RING - 1)] = f;
				int16_t l = (int16_t)(f & 0xFFFF), r = (int16_t)(f >> 16);
				int pk = abs(l) > abs(r) ? abs(l) : abs(r);
				if (pk > in_peak)
					in_peak = pk;
				in_frames++;
				free_frames--;
				part_have = 0;
				if (dump)
					fwrite(&f, 4, 1, dump);
			}
		}
		__atomic_store_n(&head, hd, __ATOMIC_RELEASE);
		if (got && data_ev)
			SetEvent(data_ev);
		if (!body_left)
			hdr_have = 0;
		if (!got)
			break;
	}
	return (ssize_t)done;
}
