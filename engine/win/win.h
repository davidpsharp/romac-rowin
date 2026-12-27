/*
 * win.h
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Runway on Windows (RoWin): what the Windows files share. Free of
 * <windows.h> (handles are void *), so the shared core can include it.
 */
#ifndef WIN_H
#define WIN_H

#include <stddef.h>	/* wchar_t */
#include "runway.h"

/* ---- the guest's descriptors (win/syscall.c) ---- */
/* what fstat would give: a file's volume, index and length */
bool win_fd_ident(int fd, uint64_t *dev, uint64_t *ino, uint64_t *size, uint64_t *ver);
/* a lasting reference to fd's file for windows onto it (mem_packed.c's
   keep_fd): > 0, or 0 if it can't have one */
int win_fd_keep(int fd);
/* the whole file `keep` mapped readable and writable, at least size bytes,
   or NULL (only memfds, for now) */
void *win_fd_window(int keep, uint64_t size);
bool win_fd_keep_only(int keep);
void win_fd_unkeep(int keep);
/* file `keep`'s section (a memfd's), its byte o at the section's o + pad */
bool win_fd_section(int keep, void **sec, uint32_t *pad, uint64_t *secsize);
/* at file `keep`'s first shared mapping, at guest address offset + d: its
   place in its section chosen to match (win/syscall.c) */
void win_fd_align(int keep, uint32_t d);
void win_fd_name(int fd, char *name, size_t n);
ssize_t win_fd_pread(int fd, void *buf, size_t n, uint64_t off);

void win_fds_init(void);	/* the console as 0, 1 and 2, and the guest's / */

/* in-process SOCK_SEQPACKET pairs, for RoWin's own front end (win/kvm.c) */
struct seqend;
struct seqend *win_seq_pair(int min, int *fd);
int win_seq_send(struct seqend *e, const void *d, size_t n);
ssize_t win_seq_recv(struct seqend *e, void *d, size_t n, void **obj, int timeout_ms, bool *gone);
bool win_obj_view(void *obj, uint8_t **view, uint64_t *size);
void win_obj_put(void *obj);
int win_seq_send_obj(struct seqend *e, const void *d, size_t n, void *obj);
void win_seq_close(struct seqend *e);
/* (h: a HANDLE; a raw disc: its sector size and bytes, else 0, 0) */
void *win_file_obj(void *h, const char *gpath, bool ro, uint32_t secsize, uint64_t bytes);
/* win/media.c: a guest's connect to abstract name (len bytes); serves the
   disc services (FileCore discs for SCSILinux) on peer; false: not ours */
void filecore_win_init(const wchar_t *riscos);
bool filecore_eject(const char *dev);
bool win_disc_connect(const char *name, size_t len, struct seqend *peer);

/* RoWin's front end (win/kvm.c): the environment the guest starts with */
char **win_kvm_prepare(char **envp);

/* RISC OS's sound FIFO, /run/riscos-sound (win/sound.c) */
int win_sound_open(void);		/* 0, or -errno */
void win_sound_close(void);
ssize_t win_sound_write(const uint8_t *p, size_t n);	/* taken (0: full), or -EIO */
bool win_sound_room(void);
int win_sound_queued(void);

/* the guest's sockets (win/net.c), and what it needs of win/syscall.c */
int win_fd_new_sock(void *sk, bool cloexec, bool nonblock);
int64_t win_wait_for(struct gthread *t, uint64_t deadline, int64_t (*ready)(void *), void *arg);
/* something a waiting poll, epoll_wait or blocked call may be waiting on
   changed (a socket's event, room for sound, a message): they look again */
void win_ready_changed(void);
const char *win_host_text(void);	/* the PC: Windows, the machine, the keyboard (win/app.c) */
const char *win_root(void);
void net_status_init(const wchar_t *riscos);	/* win/net.c: riscos\\net\\status for Configure */
/* file names: a guest's (RISC OS's bytes, or UTF-8) as Windows's, and back
   (win/syscall.c, as RoMac's: £, é, Acorn's characters) */
bool win_name_in(const char *g, wchar_t *out, size_t n);
size_t win_name_out(const wchar_t *w, char *out, size_t n);
extern bool win_show_hidden;	/* Show Hidden Windows Files (win/syscall.c's listings) */	/* the guest's /, as a Windows path (UTF-8) */
void net_init(void);
int64_t net_socket(uint32_t af, uint32_t type, uint32_t proto);
int64_t net_call(struct gthread *t, uint32_t nr, const uint32_t *a, void *sk, uint32_t oflags);
uint32_t net_ready(void *sk, uint32_t want);
void net_close(void *sk);
void net_set_async(void *sk, int fd);
int net_fionread(void *sk);
/* Linux's SIOCGIF* calls: net_ifconf fills up to max 32-byte ifreqs (out may
   be NULL) and gives how many there are; net_ifreq answers one, in place */
int net_ifconf(uint8_t *out, int max_entries);
int net_ifreq(uint32_t cmd, uint8_t q[32]);
/* RISC3D's player (win/risc3d.c): a connect to one of its abstract names,
   made to its socket file instead (*ctx: a context's connection); and its
   shared area's section, made a memfd for the guest (win/syscall.c: the
   descriptor, or -errno; the section's handle is the memfd's from then) */
struct sockaddr_un;
int64_t risc3d_win_connect(const char *name, size_t len, struct sockaddr_un *out, bool *ctx);
int win_memfd_adopt(void *sec, uint32_t size, bool cloexec);
void risc3d_stop(void);	/* its players ended (before a restart or an update) */
bool risc3d_player(wchar_t *p, size_t n);	/* the player's program, if there is one */
char **net_env(char **envp, const char *root);
void cmd_win_init(const char *root);	/* win/cmd.c: /riscos/cmd, *Linux and RiSH */
void media_win_init(const char *root);	/* win/media.c: the PC's drives on the icon bar */
void media_show_network(bool on);	/* network servers on the icon bar too */
void media_show_local(bool on);	/* the PC's fixed drives on the icon bar too */
void win_app_failed(int status);	/* win/app.c: RoWin stopped by itself: say so, with the log's end */
bool win_media_path(const char *g, wchar_t *out, size_t n);
bool win_host_path(const char *g, wchar_t *out, size_t n);	/* win/syscall.c: any guest path's Windows path */
bool win_media_name(wchar_t letter, char *out, size_t n);	/* a drive's name on the icon bar */
/* a network share's path: its server's /riscos/media/NAME, and the rest from \\SHARE on */
bool win_media_unc(const wchar_t *full, char *head, size_t hn, wchar_t *rest, size_t rn);

/* win/integ.c: RoWin's side of the !RoWin task (clipboard, drops, drags
   out), on the window's thread; win/kvm.c gives it the window's means */
#ifdef _WINDEF_
void integ_init(HWND h);
bool integ_timer(UINT_PTR id);
#endif
void integ_tick(void);
int integ_eigen(int *w, int *h);	/* the desktop's eigen factor and its mode's size; -1: not started */
void integ_write_mode(const char *m, size_t n);	/* "W H X Y": a mode with eigen factors */
void integ_write_flag(const char *name);	/* an empty file for the task: "refresh" */
void integ_pressed(void);
/* a move with a RISC OS button (key) held, outside the window or not: true
   while a drag out has the pointer (it isn't sent to RISC OS) */
bool integ_moved(int key, bool outside);
bool integ_released(void);
bool integ_paste(void);
void integ_event(int what, int a);
void win_kvm_report(int reason, uint32_t a, uint32_t b);
void win_kvm_key(int k, bool down);
void win_kvm_tap_v(void);
void win_kvm_pointer(int cx, int cy, int *rx, int *ry);
void win_kvm_last_pointer(int *x, int *y);
bool win_kvm_screen(uint8_t **buf, size_t *cap, int *w, int *h);	/* /riscos/media/NAME/... -> X:\... */

/* ---- memory (win/syscall.c) ---- */
void *win_reserve_block(size_t size);	/* the guest's 4 GB, readable and writable */

/* ---- threads (win/host.c) ---- */
/* the thread's wake-up event (auto-reset): set by host_wake_thread, waited
   on by every blocking call a guest signal should end */
void *win_thread_event(struct gthread *t);
/* the time on Linux's clocks, in nanoseconds: 0 REALTIME, else MONOTONIC */
uint64_t win_clock_ns(int clock);
/* sleep until woken or timeout_ms passes (-1: no limit); false if woken */
bool win_wait(struct gthread *t, int64_t timeout_ms);

#endif
