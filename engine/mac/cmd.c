/*
 * cmd.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Mac commands for RISC OS (*Linux, *LinuxUser, *IXRun, RiSH's terminal)
 * (macOS).
 *
 * RISC OS on Linux's rol-cmd runs Linux commands for RISC OS through files
 * in /riscos/cmd: RISC OS writes NAME.req (the command line, after header
 * lines), and gets the output in NAME.out and the exit status in NAME.rc
 * (128 + the signal if killed); NAME.kill stops it. A request starting
 * "@tty COLUMNS ROWS [TERM]" gets a terminal (a pty): NAME.in is typed into
 * it, what it shows goes on the end of NAME.out, NAME.size resizes it and
 * NAME.trim says how much of NAME.out RISC OS has read (that much disc
 * space is given back). With no command a terminal job is an interactive
 * shell. "@user" runs as RISC OS's own user; otherwise rol-cmd runs the
 * command as root, after the root password ("@password", "@token",
 * "@newpassword"; answers 77 to 79 ask for one). "@info" alone describes
 * the installed packages.
 *
 * Here every command runs as the Mac's own user, the one running Runway
 * (there is no root to ask for): no password is asked for, and one given
 * is ignored (a token is still given back, so RISC OS's side is content).
 * Commands run through /bin/sh -c in their own session, in the user's home
 * folder, with the user's environment (less Runway's own RISC_OS_ and
 * ROMAC_ variables); a terminal job's shell is the user's ($SHELL). The
 * requests are looked for every 100 ms, a terminal's traffic carried every
 * 10 ms while there is one, as rol-cmd does.
 *
 * Configure's Updates asks for apt-get (check, install, roll RISC OS back)
 * and "@info" (rol-info). With RUNWAY_UPDATER (tools/runway-update) and
 * RUNWAY_DATA (its folder) set, as tools/romac sets them, those run the
 * updater instead, which gets RISC OS on Linux's packages from the same
 * repository; without them "@info" says the Mac has no packages.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "runway.h"

/* the folder the next terminal's shell starts in, once (RoMac's Alt+Menu
   "Open RiSH here" on a Filer window), if asked for in the last 15 s;
   else the home folder */
static pthread_mutex_t tty_dir_lock = PTHREAD_MUTEX_INITIALIZER;
static char tty_dir[MAXPATHLEN];
static time_t tty_dir_at;

void cmd_tty_dir(const char *host_dir)
{
	pthread_mutex_lock(&tty_dir_lock);
	snprintf(tty_dir, sizeof tty_dir, "%s", host_dir ? host_dir : "");
	tty_dir_at = time(NULL);
	pthread_mutex_unlock(&tty_dir_lock);
}

static void tty_dir_take(char *out, size_t n)
{
	pthread_mutex_lock(&tty_dir_lock);
	snprintf(out, n, "%s", tty_dir[0] && time(NULL) - tty_dir_at <= 15 ? tty_dir : "");
	tty_dir[0] = 0;
	pthread_mutex_unlock(&tty_dir_lock);
}

extern char **environ;

#define MAXJOBS 16

static char dir[MAXPATHLEN];
static struct job {
	pid_t pid;
	char name[64];
	int master, out;	/* a terminal job's pty and output file */
	off_t inpos;		/* how much of NAME.in has been typed */
} jobs[MAXJOBS];
static char **child_env;	/* the commands' environment, made once */
static char updater[MAXPATHLEN], data_dir[MAXPATHLEN];	/* tools/runway-update and its folder */

/* s in single quotes for sh, into out */
static bool quote(char *out, size_t n, const char *s)
{
	size_t k = 0;
	if (k + 1 >= n)
		return false;
	out[k++] = '\'';
	for (; *s; s++) {
		const char *piece = *s == '\'' ? "'\\''" : NULL;
		size_t l = piece ? strlen(piece) : 1;
		if (k + l + 2 >= n)
			return false;
		if (piece)
			memcpy(out + k, piece, l);
		else
			out[k] = *s;
		k += l;
	}
	out[k++] = '\'';
	out[k] = 0;
	return true;
}

/* Updates' command (apt-get through stdbuf, or "" for "@info") as the
   updater's: false if it isn't one of Updates' or there's no updater. */
static bool updates_command(const char *req, char *out, size_t n)
{
	static const char apt[] = "stdbuf -oL -eL apt-get -o APT::Status-Fd=1 ";
	char what[96];
	if (!updater[0])
		return false;
	if (!*req)
		strcpy(what, "info");
	else if (strncmp(req, apt, sizeof apt - 1))
		return false;
	else if (strstr(req, "full-upgrade"))
		strcpy(what, "install");
	else if (!strncmp(req + sizeof apt - 1, "update", 6))
		strcpy(what, "check");
	else {
		const char *v = strstr(req, " riscos-rom=");
		if (!v)
			return false;
		v += 12;
		size_t l = strcspn(v, " \t\r\n&;|");
		if (!l || l > 64 || strspn(v, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.+~:-") < l)
			return false;
		snprintf(what, sizeof what, "rollback %.*s", (int)l, v);
	}
	char qu[MAXPATHLEN * 4 + 2], qd[MAXPATHLEN * 4 + 2];
	if (!quote(qu, sizeof qu, updater) || !quote(qd, sizeof qd, data_dir))
		return false;
	return snprintf(out, n, "%s %s %s", qu, qd, what) < (int)n;
}

static void path(char *p, size_t n, const char *name, const char *ext)
{
	snprintf(p, n, "%s/%s.%s", dir, name, ext);
}

static void write_file(const char *p, const char *text)
{
	char tmp[MAXPATHLEN + 8];
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	unlink(tmp);
	int f = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (f < 0)
		return;
	ssize_t w = write(f, text, strlen(text));
	(void)w;
	close(f);
	rename(tmp, p);
}

/* "NAME.EXT" or "NAME.EXT,xxx" (RISC OS's file type) -> NAME */
static bool job_name(const char *f, const char *ext, char *name, size_t n)
{
	const char *e = strrchr(f, '.');
	size_t el = strlen(ext);
	if (!e || strncmp(e + 1, ext, el) || (e[1 + el] && e[1 + el] != ','))
		return false;
	size_t l = (size_t)(e - f);
	if (!l || l >= n || strchr(f, '/'))
		return false;
	memcpy(name, f, l);
	name[l] = 0;
	return true;
}

/* the commands' environment: the user's, without Runway's own variables,
   with the usual places for programs on the PATH */
static void make_env(void)
{
	int n = 0;
	for (char **e = environ; *e; e++)
		n++;
	child_env = calloc((size_t)n + 4, sizeof *child_env);
	int k = 0;
	bool path_set = false;
	for (char **e = environ; *e; e++) {
		if (!strncmp(*e, "RISC_OS_", 8) || !strncmp(*e, "RUNWAY_", 7) || !strncmp(*e, "ROMAC_", 6) || !strncmp(*e, "ROL_", 4) ||
		    !strncmp(*e, "TERM=", 5))
			continue;
		if (!strncmp(*e, "PATH=", 5)) {
			char *p;
			if (asprintf(&p, "PATH=/opt/homebrew/bin:/usr/local/bin:%s", *e + 5) > 0) {
				child_env[k++] = p;
				path_set = true;
			}
			continue;
		}
		child_env[k++] = *e;
	}
	if (!path_set)
		child_env[k++] = "PATH=/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin";
	child_env[k] = NULL;
}

/* the environment with TERM set (made before fork: the child may only
   make async-signal-safe calls) */
static char **env_with_term(const char *term, char *buf, size_t n)
{
	int k = 0;
	while (child_env[k])
		k++;
	char **e = calloc((size_t)k + 2, sizeof *e);
	memcpy(e, child_env, (size_t)k * sizeof *e);
	snprintf(buf, n, "TERM=%s", term);
	e[k] = buf;
	return e;
}

/* a terminal job's traffic: what its terminal shows goes on the end of
   NAME.out, what RISC OS has added to NAME.in is typed into it */
static void pump(struct job *j)
{
	char buf[4096];
	ssize_t n;
	if (j->master < 0)
		return;
	while ((n = read(j->master, buf, sizeof buf)) > 0)
		if (j->out >= 0) {
			ssize_t w = write(j->out, buf, (size_t)n);
			(void)w;
		}
	char ip[MAXPATHLEN];
	path(ip, sizeof ip, j->name, "in");
	int f = open(ip, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (f < 0)
		return;
	struct stat st;
	if (fstat(f, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > j->inpos) {
		n = pread(f, buf, sizeof buf, j->inpos);
		if (n > 0) {
			ssize_t w = write(j->master, buf, (size_t)n);
			if (w > 0)
				j->inpos += w;
		}
	}
	close(f);
}

static void answer(const char *name, int rc)
{
	char rcp[MAXPATHLEN], t[16];
	path(rcp, sizeof rcp, name, "rc");
	snprintf(t, sizeof t, "%d\n", rc);
	write_file(rcp, t);
}

static void start(const char *file, const char *name)
{
	int slot = -1;
	for (int i = 0; i < MAXJOBS && slot < 0; i++)
		if (!jobs[i].pid)
			slot = i;
	if (slot < 0)
		return;		/* (taken later, when one ends) */
	char rp[MAXPATHLEN], cmd[8192];
	snprintf(rp, sizeof rp, "%s/%s", dir, file);
	int f = open(rp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (f < 0)
		return;
	ssize_t n = read(f, cmd, sizeof cmd - 1);
	close(f);
	unlink(rp);
	cmd[n > 0 ? n : 0] = 0;

	char *req = cmd, term[32] = "";
	bool tty = false;
	unsigned cols = 80, rows = 25;
	if (!strncmp(req, "@tty", 4) && (req[4] == ' ' || req[4] == '\n' || req[4] == '\r')) {
		tty = true;
		sscanf(req + 4, "%u %u %31[A-Za-z0-9+-]", &cols, &rows, term);
		if (cols < 20 || cols > 500)
			cols = 80;
		if (rows < 5 || rows > 300)
			rows = 25;
		char *nl = strchr(req, '\n');
		req = nl ? nl + 1 : req + strlen(req);
	}
	/* "@info": what's installed: the updater's, or nothing of Linux's */
	static char ucmd[MAXPATHLEN * 8 + 128];
	bool info = !strncmp(req, "@info", 5) && (!req[5] || req[5] == '\n' || req[5] == '\r');
	if (info && updates_command("", ucmd, sizeof ucmd))
		req = ucmd;
	else if (info) {
		char op[MAXPATHLEN];
		path(op, sizeof op, name, "out");
		write_file(op, "RoMac: RISC OS on Linux's packages aren't used here.\n"
			       "RISC OS and its disc come with the app; macOS keeps the Mac up to date.\n");
		answer(name, 0);
		return;
	}
	/* the headers: as RISC OS's user or as root, it's the Mac's user;
	   a password is given a token, so RISC OS doesn't ask again */
	bool gave_password = false;
	while (*req == '@') {
		char *e = strchr(req, '\n');
		if (!strncmp(req, "@password ", 10) || !strncmp(req, "@newpassword ", 13))
			gave_password = true;
		req = e ? e + 1 : req + strlen(req);
	}
	if (gave_password) {
		char tp[MAXPATHLEN];
		path(tp, sizeof tp, name, "tok");
		write_file(tp, "romac\n");
	}
	char *run = req;
	size_t rl = strlen(run);
	while (rl > 0 && (run[rl - 1] == '\n' || run[rl - 1] == '\r'))
		run[--rl] = 0;
	if (!tty && run != ucmd && updates_command(run, ucmd, sizeof ucmd))
		run = ucmd;
	if (!*run && !tty) {
		answer(name, 0);
		return;
	}

	char op[MAXPATHLEN];
	path(op, sizeof op, name, "out");
	unlink(op);
	int master = -1, out = -1;
	char slave[128] = "";
	if (tty) {
		master = posix_openpt(O_RDWR | O_NOCTTY);
		if (master < 0 || grantpt(master) || unlockpt(master) || ptsname_r(master, slave, sizeof slave)) {
			if (master >= 0)
				close(master);
			answer(name, 127);
			return;
		}
		fcntl(master, F_SETFD, FD_CLOEXEC);
		fcntl(master, F_SETFL, O_NONBLOCK);
		struct winsize ws = { (unsigned short)rows, (unsigned short)cols, 0, 0 };
		ioctl(master, TIOCSWINSZ, &ws);
		out = open(op, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_APPEND | O_CLOEXEC, 0644);
	} else
		out = open(op, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_APPEND, 0644);

	/* all the child needs, made before fork */
	char tbuf[64];
	char **env = env_with_term(tty && term[0] ? term : "dumb", tbuf, sizeof tbuf);
	const char *home = getenv("HOME");
	char here[MAXPATHLEN] = "";
	if (tty)
		tty_dir_take(here, sizeof here);
	const char *shell = getenv("SHELL");
	if (!shell || access(shell, X_OK))
		shell = "/bin/zsh";
	const char *sh_base = strrchr(shell, '/') ? strrchr(shell, '/') + 1 : shell;
	int null = open("/dev/null", O_RDONLY | O_CLOEXEC);

	pid_t p = fork();
	if (p == 0) {
		setsid();
		struct sigaction dfl = { .sa_handler = SIG_DFL };
		for (int s = 1; s < NSIG; s++)
			sigaction(s, &dfl, NULL);
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		if (tty) {
			int t = open(slave, O_RDWR);
			if (t < 0)
				_exit(126);
			ioctl(t, TIOCSCTTY, 0);
			/* (the size set on the master is lost when the terminal is
			   first opened, on macOS) */
			struct winsize ws = { (unsigned short)rows, (unsigned short)cols, 0, 0 };
			ioctl(t, TIOCSWINSZ, &ws);
			dup2(t, 0);
			dup2(t, 1);
			dup2(t, 2);
			if (t > 2)
				close(t);
		} else {
			dup2(null, 0);
			dup2(out, 1);
			dup2(out, 2);
		}
		/* nothing else of Runway's (the guest's files, the window's
		   socket) goes to the command */
		for (int fd = 3; fd < 1024; fd++)
			close(fd);
		if ((!here[0] || chdir(here)) && (!home || chdir(home)))
			chdir("/");
		if (*run) {
			char *argv[] = { "sh", "-c", run, NULL };
			execve("/bin/sh", argv, env);
		} else {
			char *argv[] = { (char *)sh_base, "-i", NULL };
			execve(shell, argv, env);
		}
		_exit(127);
	}
	free(env);
	if (null >= 0)
		close(null);
	if (p < 0) {
		if (master >= 0)
			close(master);
		if (out >= 0)
			close(out);
		answer(name, 127);
		return;
	}
	if (!tty && out >= 0) {
		close(out);
		out = -1;
	}
	jobs[slot] = (struct job){ .pid = p, .master = master, .out = out, .inpos = 0 };
	snprintf(jobs[slot].name, sizeof jobs[slot].name, "%s", name);
}

/* the jobs that have ended (each by its own pid: Runway has other
   children, diskutil's, that aren't these) */
static void reap(void)
{
	for (int i = 0; i < MAXJOBS; i++) {
		int st;
		if (!jobs[i].pid || waitpid(jobs[i].pid, &st, WNOHANG) != jobs[i].pid)
			continue;
		int rc = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
		if (jobs[i].master >= 0) {
			pump(&jobs[i]);
			close(jobs[i].master);
			if (jobs[i].out >= 0)
				close(jobs[i].out);
			char ip[MAXPATHLEN];
			path(ip, sizeof ip, jobs[i].name, "in");
			unlink(ip);
		}
		jobs[i].master = jobs[i].out = -1;
		answer(jobs[i].name, rc);
		jobs[i].pid = 0;
	}
}

static void kill_job(const char *file, const char *name)
{
	char p[MAXPATHLEN];
	snprintf(p, sizeof p, "%s/%s", dir, file);
	unlink(p);
	for (int i = 0; i < MAXJOBS; i++)
		if (jobs[i].pid && !strcmp(jobs[i].name, name)) {
			if (jobs[i].master >= 0) {
				/* an interactive shell ignores SIGTERM, and what it runs
				   is in a process group of its own */
				pid_t fg = tcgetpgrp(jobs[i].master);
				if (fg > 0 && fg != jobs[i].pid) {
					kill(-fg, SIGHUP);
					kill(-fg, SIGKILL);
				}
				kill(-jobs[i].pid, SIGHUP);
				kill(-jobs[i].pid, SIGKILL);
			} else
				kill(-jobs[i].pid, SIGTERM);
		}
}

/* NAME.size ("COLUMNS ROWS") and NAME.trim ("BYTES") */
static void tty_request(const char *file, const char *name, bool trim)
{
	char p[MAXPATHLEN], t[64];
	snprintf(p, sizeof p, "%s/%s", dir, file);
	int f = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	ssize_t n = -1;
	struct stat st;
	if (f >= 0) {
		if (fstat(f, &st) == 0 && S_ISREG(st.st_mode))
			n = read(f, t, sizeof t - 1);
		close(f);
	}
	unlink(p);
	if (n <= 0)
		return;
	t[n] = 0;
	for (int i = 0; i < MAXJOBS; i++) {
		if (!jobs[i].pid || jobs[i].master < 0 || strcmp(jobs[i].name, name))
			continue;
		if (trim) {
			long long to = atoll(t);
			off_t len = jobs[i].out >= 0 ? lseek(jobs[i].out, 0, SEEK_END) : 0;
			if (to > len)
				to = len;
			to &= ~4095LL;
			if (to > 0) {
				/* APFS gives the space back; the file keeps its length */
				struct fpunchhole h = { .fp_offset = 0, .fp_length = to };
				fcntl(jobs[i].out, F_PUNCHHOLE, &h);
			}
		} else {
			unsigned cols = 0, rows = 0;
			if (sscanf(t, "%u %u", &cols, &rows) == 2 && cols >= 20 && cols <= 500 && rows >= 5 && rows <= 300) {
				struct winsize ws = { (unsigned short)rows, (unsigned short)cols, 0, 0 };
				ioctl(jobs[i].master, TIOCSWINSZ, &ws);
			}
		}
	}
}

static void sweep(void)
{
	DIR *d = opendir(dir);
	if (!d)
		return;
	struct dirent *e;
	time_t now = time(NULL);
	while ((e = readdir(d))) {
		char name[64];
		if (e->d_name[0] == '.')
			continue;
		if (job_name(e->d_name, "req", name, sizeof name))
			start(e->d_name, name);
		else if (job_name(e->d_name, "kill", name, sizeof name))
			kill_job(e->d_name, name);
		else if (job_name(e->d_name, "size", name, sizeof name))
			tty_request(e->d_name, name, false);
		else if (job_name(e->d_name, "trim", name, sizeof name))
			tty_request(e->d_name, name, true);
		else {
			char p[MAXPATHLEN];
			struct stat s;
			snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
			if (stat(p, &s) == 0 && S_ISREG(s.st_mode) && now - s.st_mtime > 86400)
				unlink(p);
		}
	}
	closedir(d);
}

static void *watch(void *arg)
{
	(void)arg;
	pthread_setname_np("RoMac commands");
	/* signals are Runway's (the guest's): not this thread's */
	sigset_t all;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, NULL);
	for (unsigned tick = 0;; tick++) {
		int ttys = 0;
		for (int i = 0; i < MAXJOBS; i++)
			if (jobs[i].pid && jobs[i].master >= 0) {
				pump(&jobs[i]);
				ttys++;
			}
		reap();
		if (!ttys || tick % 10 == 0)
			sweep();
		struct timespec t = { 0, (ttys ? 10 : 100) * 1000 * 1000 };
		nanosleep(&t, NULL);
	}
	return NULL;
}

void cmd_init(const char *riscos_dir)
{
	if (rw_getenv("RUNWAY_NO_COMMANDS"))
		return;
	snprintf(dir, sizeof dir, "%s/cmd", riscos_dir);
	mkdir(dir, 0700);
	for (int i = 0; i < MAXJOBS; i++)
		jobs[i].master = jobs[i].out = -1;
	make_env();
	const char *u = rw_getenv("RUNWAY_UPDATER"), *d = rw_getenv("RUNWAY_DATA");
	if (u && d && !access(u, X_OK)) {
		snprintf(updater, sizeof updater, "%s", u);
		snprintf(data_dir, sizeof data_dir, "%s", d);
	}
	pthread_t th;
	if (pthread_create(&th, NULL, watch, NULL) == 0)
		pthread_detach(th);
}
