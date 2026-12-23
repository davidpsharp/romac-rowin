/*
 * mac_compat.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/* mac_compat.h: what Andy's rol-3d.c takes from Linux, on macOS (included
   before it by the build). The overlay's DRM calls compile against the
   stand-in headers in compat/drm and never run: a Mac has no /dev/dri. */
#ifndef ROMAC_MAC_COMPAT_H
#define ROMAC_MAC_COMPAT_H
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <stdlib.h>
#include <unistd.h>
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0		/* SIGPIPE is ignored (main) */
#endif
#define MFD_CLOEXEC 1u
/* an anonymous shared file: an ordinary file, its name gone at once, in
   ROMAC_3D_DIR (or TMPDIR). Not POSIX shared memory: macOS refuses a
   mapping of one past its end, and RoMac maps shared files through larger
   windows, as Linux allows. */
static inline int memfd_create(const char *name, unsigned flags)
{
	char n[1024];
	const char *d = getenv("ROMAC_3D_DIR");
	if (!d || !*d)
		d = getenv("TMPDIR");
	(void)name;
	snprintf(n, sizeof n, "%s/area.XXXXXX", d && *d ? d : "/tmp");
	int fd = mkstemp(n);
	if (fd >= 0) {
		unlink(n);
		if (flags & MFD_CLOEXEC)
			fcntl(fd, F_SETFD, FD_CLOEXEC);
	}
	return fd;
}
static inline int accept4(int s, struct sockaddr *a, socklen_t *l, int flags)
{
	(void)flags;
	int c = accept(s, a, l);
	if (c >= 0) {
		fcntl(c, F_SETFD, FD_CLOEXEC);
		int one = 1;
		setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	}
	return c;
}
/* the Mac's OpenGL through EGL's few calls (egl_cgl.c) */
void romac_egl_table(void **fns);
const char *romac_es_shader(const char *src, int len, int *outlen);
/* rol-3d.c's own (its __APPLE__ parts): fresh processes, not forks */
int romac_spawn_serve(int c);
pid_t romac_spawn_kind(int *p);
#endif
