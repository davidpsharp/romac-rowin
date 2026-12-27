/*
 * manyfiles.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/* More memory files mapped, one after another, than Runway has room for at
   once (engine/mem_packed.c, files_collect), as a long session of RISC OS's
   has: manyfiles COUNT. Each holds code returning its own number, run through
   a mapping of it at one of four addresses, two of them out of step with
   16 KB host pages. Every tenth stays, by turns mapped or only open, for the
   next few hundred, and must be as it was at the end. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define KEEP 40
#define LEN 0x5000

static void die(const char *s, int i)
{
	printf("FAIL %s, file %d\n", s, i);
	exit(1);
}

static void *map(int fd, void *at, int i)
{
	void *p = mmap(at, LEN, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED | (at ? MAP_FIXED : 0), fd, 0);
	if (p == MAP_FAILED)
		die("mmap", i);
	return p;
}

static void check(uint32_t *p, int i, const char *when)
{
	int r = ((int (*)(void))(p + 1024))();
	if (r != (i & 0xFFFF))
		die(when, i);
	if (p[4000] != (uint32_t)i * 7)
		die("data", i);
}

int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 6000;
	static struct { int i, fd; uint32_t *p; } keep[KEEP];
	char *base = mmap(NULL, 0x100000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	base = (char *)(((uintptr_t)base + 0xFFFF) & ~(uintptr_t)0xFFFF);
	for (int i = 1; i <= n; i++) {
		int fd = syscall(SYS_memfd_create, "many", 0);
		if (fd < 0 || ftruncate(fd, LEN))
			die("memfd_create", i);
		static const int step[4] = { 0, 0x8000, 0x11000, 0x1A000 };
		uint32_t *p = map(fd, base + 0x20000 * (i % 3) + step[i % 4], i);
		p[1024] = 0xe3000000u | (i & 0xF000) << 4 | (i & 0xFFF);	/* movw r0, #i */
		p[1025] = 0xe12fff1eu;						/* bx lr */
		p[4000] = (uint32_t)i * 7;
		__builtin___clear_cache((char *)(p + 1024), (char *)(p + 1026));
		check(p, i, "code");
		if (i & 16)	/* as a program ends; else as RISC OS changes task */
			munmap(p, LEN);
		mmap(p, LEN, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
		if (i % 10 == 0) {
			int k = i / 10 % KEEP;
			if (keep[k].i) {	/* the one there before: still right */
				uint32_t *q = keep[k].p ? keep[k].p : map(keep[k].fd, NULL, keep[k].i);
				check(q, keep[k].i, "code of a file kept");
				munmap(q, LEN);
				if (!keep[k].p)
					close(keep[k].fd);
			}
			keep[k].i = i;
			keep[k].fd = fd;
			keep[k].p = k & 1 ? map(fd, NULL, i) : NULL;
			if (keep[k].p)
				close(fd);
			continue;
		}
		close(fd);
	}
	for (int k = 0; k < KEEP; k++)
		if (keep[k].i)
			check(keep[k].p ? keep[k].p : map(keep[k].fd, NULL, keep[k].i), keep[k].i, "at the end");
	printf("PASS %d files\n", n);
	return 0;
}
