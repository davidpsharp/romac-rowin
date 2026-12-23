/*
 * runway-headless.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/* runway-headless: a front end for RISC OS on Linux with no display, for tests.
 *
 *   runway-headless [-o DIR] [-i SECS] [-t SECS] [-W W -H H] [-e SCRIPT] -- COMMAND [ARGS...]
 *
 * Runs COMMAND (RISCOS.IMG, natively or under an emulator) with a SocketKVM
 * connection, as the port's front ends do: RISC OS's screen arrives as a
 * memfd, and every -i seconds (default 5) the screen is written to
 * DIR/shot-NNN.ppm (and DIR/last.ppm). After -t seconds (default 120)
 * COMMAND is killed. -W/-H set ROL$ScreenWidth/Height (default 1024x768).
 *
 * -S: live mode for a viewer. Frames go to stdout whenever the screen changes
 * (about 20 a second at most), each as a PPM image preceded by its length as a
 * 4-byte little-endian word. Lines on stdin are input: "m X Y" (pointer),
 * "d N" / "u N" (low-level key N down / up; 0x70-0x72 are the mouse buttons).
 * -t 0 means no time limit.
 *
 * -e SCRIPT: input events, one per line, "SECS key N" (a RISC OS low-level
 * key number, pressed and released), "SECS move X Y" (pointer, RISC OS pixels
 * from the top left), "SECS click X Y B" (B: 0x70 select, 0x71 menu, 0x72
 * adjust), "SECS shot NAME" (a screenshot to DIR/NAME.ppm), "SECS quit".
 *
 * The SocketKVM protocol is Timothy Baldwin's (Apache-2.0); the message
 * numbers here follow it. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { R_MOUSE = 0, R_KEYDOWN = 1, R_KEYUP = 2, R_MODE_SYNC = 3, R_VERSION = 6 };
enum { C_MODE_CHANGE = 0, C_SET_PALETTE = 1, C_VERSION = 6, C_ACTIVESCREEN = 7, C_STARTSCREEN = 8 };
struct report { int32_t reason; uint32_t a, b, c; };

#define SCREEN_MAX (1024 * 1024 * 100)
static int sock = -1, screen_fd = -1;
static unsigned char *pixels;
static int width, height, log2bpp = -1, row_bytes;
static uint32_t ncolour, modeflags, palette[256], start_addr, active_addr;
static int have_start, have_active;
static const char *outdir = ".";
static pid_t child;

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void send_report(int reason, uint32_t a, uint32_t b, uint32_t c)
{
	struct report r = { reason, a, b, c };
	if (write(sock, &r, sizeof r) < 0 && errno != EAGAIN && errno != EPIPE)
		perror("runway-headless: write");
}

static void read_messages(void)
{
	union { int32_t reason; uint32_t w[80]; } c;
	for (;;) {
		union { char buf[CMSG_SPACE(sizeof(int)) * 2]; struct cmsghdr align; } ctl;
		struct iovec iov = { &c, sizeof c };
		struct msghdr msg = { 0 };
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		msg.msg_control = ctl.buf;
		msg.msg_controllen = sizeof ctl.buf;
		ssize_t s = recvmsg(sock, &msg, MSG_DONTWAIT);
		if (s < 4)
			return;
		for (struct cmsghdr *m = CMSG_FIRSTHDR(&msg); m; m = CMSG_NXTHDR(&msg, m))
			if (m->cmsg_level == SOL_SOCKET && m->cmsg_type == SCM_RIGHTS) {
				if (screen_fd >= 0)
					close(screen_fd);
				memcpy(&screen_fd, CMSG_DATA(m), sizeof(int));
				if (mmap(pixels, SCREEN_MAX, PROT_READ, MAP_FIXED | MAP_SHARED, screen_fd, 0) == MAP_FAILED)
					perror("runway-headless: mmap screen");
			}
		switch (c.reason) {
		case C_MODE_CHANGE: {
			int extra = 0;
			log2bpp = c.w[2];
			width = c.w[6];
			height = c.w[12];
			ncolour = modeflags = 0;
			for (int k = 17; k + 1 < 80 && c.w[k] != 0xFFFFFFFFu; k += 2)
				switch (c.w[k]) {
				case 14: extra = c.w[k + 1]; break;
				case 15: ncolour = c.w[k + 1]; break;
				case 16: modeflags = c.w[k + 1]; break;
				}
			row_bytes = ((width << log2bpp) >> 3) + extra;
			fprintf(stderr, "runway-headless: mode %dx%d, %d bpp, flags &%x\n", width, height, 1 << log2bpp, modeflags);
			send_report(R_MODE_SYNC, 0, 0, 0);
			break;
		}
		case C_SET_PALETTE:
			if (c.w[3] == 0 && c.w[2] < 256)
				palette[c.w[2]] = c.w[1] >> 8;	/* 0x00BBGGRR */
			break;
		case C_VERSION:
			send_report(R_VERSION, 1, 0, 0);
			break;
		case C_ACTIVESCREEN:
			active_addr = c.w[1];
			have_active = 1;
			break;
		case C_STARTSCREEN:
			start_addr = c.w[1];
			have_start = 1;
			break;
		}
	}
}

static int render(FILE *f);

static void shot(const char *name)
{
	if (screen_fd < 0 || log2bpp < 0 || width <= 0 || height <= 0)
		return;
	char path[512], tmp[520];
	snprintf(path, sizeof path, "%s/%s.ppm", outdir, name);
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f)
		return;
	int ok = render(f);
	fclose(f);
	if (ok)
		rename(tmp, path);
	else
		unlink(tmp);
}

/* -S: send the screen to stdout if it changed since the last frame. */
static char *lastframe;
static size_t lastlen;
static void stream_frame(void)
{
	if (screen_fd < 0 || log2bpp < 0 || width <= 0 || height <= 0)
		return;
	char *buf = NULL;
	size_t len = 0;
	FILE *f = open_memstream(&buf, &len);
	if (!f)
		return;
	int ok = render(f);
	fclose(f);
	if (ok && (len != lastlen || memcmp(buf, lastframe, len))) {
		uint32_t n = len;
		if (fwrite(&n, 4, 1, stdout) != 1 || fwrite(buf, 1, len, stdout) != len)
			exit(0);	/* the viewer has gone */
		fflush(stdout);
		free(lastframe);
		lastframe = buf;
		lastlen = len;
	} else
		free(buf);
}

/* -S: input lines from the viewer. */
static void read_input(void)
{
	static char line[4096];
	static size_t have;
	ssize_t r = read(0, line + have, sizeof line - 1 - have);
	if (r <= 0) {
		if (r == 0)
			exit(0);
		return;
	}
	have += r;
	char *start = line, *nl;
	while ((nl = memchr(start, '\n', line + have - start))) {
		*nl = 0;
		int a = 0, b = 0;
		char c = 0;
		if (sscanf(start, " %c %i %i", &c, &a, &b) >= 2) {
			if (c == 'm') send_report(R_MOUSE, a, b, 0);
			else if (c == 'd') send_report(R_KEYDOWN, a, 0, 0);
			else if (c == 'u') send_report(R_KEYUP, a, 0, 0);
		}
		start = nl + 1;
	}
	have = line + have - start;
	memmove(line, start, have);
}

static int render(FILE *f)
{
	const unsigned char *base = pixels;
	if (have_start && have_active && active_addr >= start_addr)
		base += active_addr - start_addr;
	struct stat st;
	if (fstat(screen_fd, &st) || (size_t) st.st_size < (size_t) (base - pixels) + (size_t) row_bytes * height)
		return 0;
	fprintf(f, "P6\n%d %d\n255\n", width, height);
	int rgb = modeflags & (1u << 14);	/* RGB, not BGR, order */
	for (int y = 0; y < height; y++) {
		const unsigned char *row = base + (size_t) y * row_bytes;
		for (int x = 0; x < width; x++) {
			uint32_t r, g, b, p;
			switch (log2bpp) {
			case 5:
				memcpy(&p, row + 4 * x, 4);
				r = p & 255; g = (p >> 8) & 255; b = (p >> 16) & 255;
				break;
			case 4:
				p = row[2 * x] | row[2 * x + 1] << 8;
				if (modeflags & (1u << 12)) {	/* 5-6-5 */
					r = (p & 31) << 3; g = ((p >> 5) & 63) << 2; b = ((p >> 11) & 31) << 3;
				} else {
					r = (p & 31) << 3; g = ((p >> 5) & 31) << 3; b = ((p >> 10) & 31) << 3;
				}
				break;
			default: {
				int bpp = 1 << log2bpp;
				p = (row[(x * bpp) >> 3] >> ((x * bpp) & 7)) & ((1u << bpp) - 1);
				p = palette[p];
				r = p & 255; g = (p >> 8) & 255; b = (p >> 16) & 255;
			}
			}
			if (rgb) {
				uint32_t t = r; r = b; b = t;
			}
			fputc(r, f); fputc(g, f); fputc(b, f);
		}
	}
	return 1;
}

struct ev { double t; char what[16]; int a, b, c; char name[64]; };

int main(int argc, char **argv)
{
	double interval = 5, total = 120;
	int w = 1024, h = 768, opt;
	const char *script = NULL;
	int live = 0;
	while ((opt = getopt(argc, argv, "o:i:t:W:H:e:S")) != -1)
		switch (opt) {
		case 'o': outdir = optarg; break;
		case 'i': interval = atof(optarg); break;
		case 't': total = atof(optarg); break;
		case 'W': w = atoi(optarg); break;
		case 'H': h = atoi(optarg); break;
		case 'e': script = optarg; break;
		case 'S': live = 1; break;
		default: fprintf(stderr, "usage: runway-headless [-o DIR] [-i SECS] [-t SECS] [-W W -H H] [-e SCRIPT] -- COMMAND...\n"); return 2;
		}
	if (optind >= argc)
		return 2;
	struct ev evs[256];
	int nev = 0, next = 0;
	if (script) {
		FILE *f = fopen(script, "r");
		char line[256];
		while (f && nev < 256 && fgets(line, sizeof line, f)) {
			struct ev *e = &evs[nev];
			memset(e, 0, sizeof *e);
			if (sscanf(line, "%lf %15s", &e->t, e->what) < 2 || line[0] == '#')
				continue;
			char *p = strstr(line, e->what) + strlen(e->what);
			if (!strcmp(e->what, "shot"))
				sscanf(p, "%63s", e->name);
			else
				sscanf(p, "%i %i %i", &e->a, &e->b, &e->c);
			nev++;
		}
		if (f)
			fclose(f);
	}
	pixels = mmap(NULL, SCREEN_MAX, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) {
		perror("runway-headless: socketpair");
		return 1;
	}
	child = fork();
	if (child == 0) {
		prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0);
		if (live)
			dup2(2, 1);	/* stdout carries the frames */
		int s = fcntl(sv[1], F_DUPFD, 31);
		char v[32];
		snprintf(v, sizeof v, "%d", s);
		setenv("RISC_OS_SocketKVM_Socket", v, 1);
		snprintf(v, sizeof v, "%d", w);
		setenv("RISC_OS_ROL_ScreenWidth", v, 1);
		snprintf(v, sizeof v, "%d", h);
		setenv("RISC_OS_ROL_ScreenHeight", v, 1);
		execvp(argv[optind], argv + optind);
		perror("runway-headless: exec");
		_exit(126);
	}
	close(sv[1]);
	sock = sv[0];
	double t0 = now(), last = t0, lastframe_t = 0;
	if (live)
		fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);
	int n = 0, status = 0;
	for (;;) {
		struct pollfd pp[2] = { { sock, POLLIN, 0 }, { 0, POLLIN, 0 } };
		struct pollfd *p = pp;
		poll(pp, live ? 2 : 1, live ? 20 : 100);
		if (p->revents & POLLIN)
			read_messages();
		if (p->revents & (POLLHUP | POLLERR))
			break;
		if (live && (pp[1].revents & (POLLIN | POLLHUP)))
			read_input();
		double t = now();
		if (live && t - lastframe_t >= 0.05) {
			stream_frame();
			lastframe_t = t;
		}
		while (next < nev && t - t0 >= evs[next].t) {
			struct ev *e = &evs[next++];
			if (!strcmp(e->what, "key")) {
				send_report(R_KEYDOWN, e->a, 0, 0);
				send_report(R_KEYUP, e->a, 0, 0);
			} else if (!strcmp(e->what, "move")) {
				send_report(R_MOUSE, e->a, e->b, 0);
			} else if (!strcmp(e->what, "click")) {
				send_report(R_MOUSE, e->a, e->b, 0);
				send_report(R_KEYDOWN, e->c, 0, 0);
				send_report(R_KEYUP, e->c, 0, 0);
			} else if (!strcmp(e->what, "shot")) {
				shot(e->name);
			} else if (!strcmp(e->what, "quit")) {
				total = 1e-9;	/* stop now */
			}
			fprintf(stderr, "runway-headless: %.1fs %s\n", t - t0, e->what);
		}
		if (interval > 0 && t - last >= interval) {
			char name[32];
			snprintf(name, sizeof name, "shot-%03d", n++);
			shot(name);
			shot("last");
			last = t;
		}
		if (waitpid(child, &status, WNOHANG) == child) {
			child = 0;
			break;
		}
		if (total > 0 && t - t0 >= total)
			break;
	}
	shot("last");
	if (child) {
		kill(child, SIGTERM);
		usleep(500000);
		kill(child, SIGKILL);
		waitpid(child, &status, 0);
	}
	fprintf(stderr, "runway-headless: done after %.1fs\n", now() - t0);
	return 0;
}
