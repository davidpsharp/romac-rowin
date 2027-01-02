/*
 * main.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Runway [options] RISCOS.IMG [image arguments]
 *
 * Loads a statically linked 32-bit ARM Linux ELF into the guest's memory,
 * builds its initial stack (argv, envp and the auxiliary vector, as the ELF
 * ABI and getauxval(3) describe) and runs it on Tarmac.
 */
#include "runway.h"
#include "display.h"

#ifdef __linux__
#include <elf.h>
#else
/* The ELF structures and constants Runway uses, from the ELF specification
   (macOS has no <elf.h>). */
typedef struct {
	unsigned char e_ident[16];
	uint16_t e_type, e_machine;
	uint32_t e_version, e_entry, e_phoff, e_shoff, e_flags;
	uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} Elf32_Ehdr;
typedef struct {
	uint32_t p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align;
} Elf32_Phdr;
#define ELFMAG "\177ELF"
#define SELFMAG 4
#define EI_CLASS 4
#define EI_DATA 5
#define ELFCLASS32 1
#define ELFDATA2LSB 1
#define ET_EXEC 2
#define EM_ARM 40
#define PT_LOAD 1
#define PT_INTERP 3
#define PF_X 1
#define PF_W 2
#define PF_R 4
#define AT_NULL 0
#define AT_PHDR 3
#define AT_PHENT 4
#define AT_PHNUM 5
#define AT_PAGESZ 6
#define AT_BASE 7
#define AT_FLAGS 8
#define AT_ENTRY 9
#define AT_UID 11
#define AT_EUID 12
#define AT_GID 13
#define AT_EGID 14
#define AT_PLATFORM 15
#define AT_HWCAP 16
#define AT_SECURE 23
#define AT_RANDOM 25
#define AT_HWCAP2 26
#define AT_EXECFN 31
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <sys/random.h>
#endif
#include <unistd.h>
#include <pthread.h>

struct options opt = { .engine = TARMAC_ENGINE_NATIVE, .fast_swi = true, .flat_map = true };

const char *rw_getenv(const char *name)
{
	const char *v = getenv(name);
	if (v || strncmp(name, "RUNWAY_", 7))
		return v;
	char alt[128];
	snprintf(alt, sizeof alt, "ROMAC_%s", name + 7);
	return getenv(alt);
}

/* RISC OS on Linux's ROM is built with the kernel's debug terminal on: everything
   written through WrchV (OS_WriteC and friends) also goes to HAL_DebugTX, which writes
   it to fd 1. Besides the kernel's start-up messages and text printed at the command
   line, that is whatever else goes through WrchV while the desktop runs, which reached
   the log as megabytes of binary-looking characters. With RUNWAY_GUEST_STDOUT=text
   (the apps set it for their logs), Runway passes it on a line at a time and keeps only
   lines of text: printable ASCII after any leading non-ASCII characters, with at least 4
   letters or digits and mostly letters, digits and spaces. Otherwise (the engine on its
   own, tests, a terminal) everything passes through: a short line such as a test's "42"
   can't be told from a fragment of the rest. */
static void guest_line_out(char *line, size_t len)
{
	size_t s = 0, good = 0, alnum = 0;
	while (s < len && (line[s] & 0x80))
		s++;
	for (size_t i = s; i < len; i++) {
		unsigned char c = (unsigned char)line[i];
		if (c < 32 || c > 126)
			return;
		if ((c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z'))
			alnum++, good++;
		else if (c == ' ')
			good++;
	}
	if (alnum < 4 || good * 10 < (len - s) * 6)
		return;
	line[len] = '\n';
	ssize_t w = write(1, line + s, len - s + 1);
	(void)w;
}

bool guest_stdout(const void *p, size_t n)
{
	static int mode = -1;	/* 0: pass through; 1: keep the text lines */
	static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
	static char line[1024];
	static size_t len;
	static bool over;	/* the line is too long to be text */

	if (mode < 0) {
		const char *e = rw_getenv("RUNWAY_GUEST_STDOUT");
		mode = e && !strcmp(e, "text");
	}
	if (!mode)
		return false;
	const unsigned char *b = p;
	pthread_mutex_lock(&lk);
	for (size_t i = 0; i < n; i++) {
		unsigned char c = b[i];
		if (c == '\n') {
			if (!over)
				guest_line_out(line, len);
			len = 0;
			over = false;
		} else if (c == '\r') {
		} else if (c == '\b') {
			if (len)
				len--;
		} else if (len < sizeof line - 1) {
			line[len++] = (char)c;
		} else {
			over = true;
		}
	}
	pthread_mutex_unlock(&lk);
	return true;
}

void exit_profile_write(tarmac *cpu)
{
	const char *f = getenv("TARMAC_EXIT_PROFILE");
	if (f && *f && cpu)
		rw_log("exit profile %s %s", tarmac_write_exit_profile(cpu, f) ? "written to" : "not written (a Tarmac built without it?):", f);
}

void rw_log(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof buf - 2)
		n = sizeof buf - 2;
	buf[n++] = '\n';
	static const char prefix[] = "runway: ";
	struct iovec { const void *b; size_t l; };
	/* one write, so lines from threads don't mix */
	char line[sizeof prefix + 16 + sizeof buf];
	size_t at = sizeof prefix - 1;
	memcpy(line, prefix, at);
	/* RUNWAY_LOG_TIME: each line stamped with seconds since start */
	static int stamp = -1;
	static struct timespec t0;
	if (stamp < 0) {
		stamp = rw_getenv("RUNWAY_LOG_TIME") != NULL;
		clock_gettime(CLOCK_MONOTONIC, &t0);
	}
	if (stamp) {
		struct timespec t;
		clock_gettime(CLOCK_MONOTONIC, &t);
		at += (size_t)snprintf(line + at, 16, "%9.4f ",
				       (double)(t.tv_sec - t0.tv_sec) + (double)(t.tv_nsec - t0.tv_nsec) / 1e9);
	}
	memcpy(line + at, buf, (size_t)n);
	ssize_t w = write(2, line, at + (size_t)n);
	(void)w;
	/* Extended logging (--strace) stops by itself once it has written
	   RUNWAY_EXTENDED_LOG_MAX MB (1024 by default), so a long run can't fill
	   the disk; the rest of the run logs as normal */
	static uint64_t written, cap;
	if (opt.strace) {
		if (!cap) {
			const char *m = rw_getenv("RUNWAY_EXTENDED_LOG_MAX");
			long mb = m ? atol(m) : 0;
			cap = (uint64_t)(mb > 0 ? mb : 1024) << 20;
		}
		if (__atomic_add_fetch(&written, at + (size_t)n, __ATOMIC_RELAXED) > cap && opt.strace) {
			opt.strace = false;
			rw_log("extended logging stopped after %llu MB, to save disk space; the rest of this run logs "
			       "as normal", (unsigned long long)(cap >> 20));
		}
	}
}

void rw_fatal(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	rw_log("%s", buf);
	exit(127);
}

/* Tarmac's engine by name: --engine NAME, or RUNWAY_ENGINE=NAME (for
   tests run through the launcher); false for an unknown name */
static bool set_engine(const char *e)
{
	int en = !strcmp(e, "native") ? TARMAC_ENGINE_NATIVE :
		 !strcmp(e, "threaded") ? TARMAC_ENGINE_THREADED :
		 !strcmp(e, "interpreter") ? TARMAC_ENGINE_INTERPRETER : -1;
	if (en < 0)
		return false;
	opt.engine = en;
	return true;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: runway [options] IMAGE [image arguments]\n"
		"  --version        print the version and stop\n"
		"  --strace         log every system call on stderr\n"
		"  --engine NAME    Tarmac's engine: native (default), threaded, interpreter\n"
		"  --no-fast-swi    every RISC OS SWI leaves the run for a full signal frame\n"
		"  --stats          counts on stderr at exit\n"
		"  --log-faults     log each fault the guest takes, with its instruction\n");
	exit(2);
}

/* ---- the ELF ---- */

struct loaded {
	gaddr entry, phdr, end;
	uint32_t phnum;
};

static void load_elf(const char *path, struct loaded *l)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		rw_fatal("%s: %s", path, strerror(errno));
	struct stat st;
	fstat(fd, &st);
	Elf32_Ehdr eh;
	if (pread(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.e_ident, ELFMAG, SELFMAG) ||
	    eh.e_ident[EI_CLASS] != ELFCLASS32 || eh.e_ident[EI_DATA] != ELFDATA2LSB || eh.e_machine != EM_ARM)
		rw_fatal("%s: not a 32-bit little-endian ARM ELF", path);
	if (eh.e_type != ET_EXEC)
		rw_fatal("%s: only statically linked executables (ET_EXEC) are built", path);
	if (eh.e_phentsize != sizeof(Elf32_Phdr) || eh.e_phnum == 0 || eh.e_phnum > 64)
		rw_fatal("%s: bad program headers", path);
	Elf32_Phdr ph[64];
	size_t phsize = eh.e_phnum * sizeof(Elf32_Phdr);
	if (pread(fd, ph, phsize, eh.e_phoff) != (ssize_t)phsize)
		rw_fatal("%s: can't read program headers", path);

	l->entry = eh.e_entry;
	l->phnum = eh.e_phnum;
	l->phdr = 0;
	l->end = 0;
	for (int i = 0; i < eh.e_phnum; i++) {
		const Elf32_Phdr *p = &ph[i];
		if (p->p_type == PT_INTERP)
			rw_fatal("%s: dynamically linked programs aren't built", path);
		if (p->p_type != PT_LOAD || p->p_memsz == 0)
			continue;
		gaddr start = p->p_vaddr & ~(GPAGE - 1);
		uint32_t pad = p->p_vaddr - start;
		uint32_t size = (pad + p->p_memsz + GPAGE - 1) & ~(GPAGE - 1);
		int64_t r = mem_mmap(start, size, 3 /* RW */, 0x32 /* PRIVATE|FIXED|ANON */, -1, 0);
		if (r < 0)
			rw_fatal("%s: can't map %08x+%x: %s", path, start, size, strerror((int)-r));
		if (p->p_filesz && pread(fd, G(p->p_vaddr), p->p_filesz, p->p_offset) != (ssize_t)p->p_filesz)
			rw_fatal("%s: can't read segment %d", path, i);
		uint32_t prot = ((p->p_flags & PF_R) ? 1 : 0) | ((p->p_flags & PF_W) ? 2 : 0) | ((p->p_flags & PF_X) ? 4 : 0);
		mem_mprotect(start, size, prot);
		mem_note_file(start, size, image_path_abs ? image_path_abs : path, st.st_dev, st.st_ino,
			      p->p_offset - pad);
		if (eh.e_phoff >= p->p_offset && eh.e_phoff + phsize <= p->p_offset + p->p_filesz)
			l->phdr = p->p_vaddr + (eh.e_phoff - p->p_offset);
		if (start + size > l->end)
			l->end = start + size;
	}
	close(fd);
}

/* ---- the initial stack ---- */

/* The Cortex-A72's 32-bit hwcaps (arch/arm/include/uapi/asm/hwcap.h), as a
   64-bit kernel gives a 32-bit process on a Raspberry Pi 4. Left out: SWP
   (ARMv8 removed it). Thumb: Tarmac runs it (interpreted). */
#define HWCAP_THUMB (1 << 2)
#define HWCAP_HALF (1 << 1)
#define HWCAP_FAST_MULT (1 << 4)
#define HWCAP_VFP (1 << 6)
#define HWCAP_EDSP (1 << 7)
#define HWCAP_NEON (1 << 12)
#define HWCAP_VFPv3 (1 << 13)
#define HWCAP_TLS (1 << 15)
#define HWCAP_VFPv4 (1 << 16)
#define HWCAP_IDIVA (1 << 17)
#define HWCAP_IDIVT (1 << 18)
#define HWCAP_VFPD32 (1 << 19)
#define HWCAP_LPAE (1 << 20)
#define HWCAP_EVTSTRM (1 << 21)
#define HWCAP2_CRC32 (1 << 4)
#define A72_HWCAP (HWCAP_HALF | HWCAP_THUMB | HWCAP_FAST_MULT | HWCAP_VFP | HWCAP_EDSP | HWCAP_NEON | HWCAP_VFPv3 | \
		   HWCAP_TLS | HWCAP_VFPv4 | HWCAP_IDIVA | HWCAP_IDIVT | HWCAP_VFPD32 | HWCAP_LPAE | HWCAP_EVTSTRM)
#define A72_HWCAP2 HWCAP2_CRC32

static gaddr push_bytes(gaddr *sp, const void *p, size_t n)
{
	*sp -= (uint32_t)n;
	memcpy(G(*sp), p, n);
	return *sp;
}

static gaddr build_stack(const struct loaded *l, int argc, char **argv, char **envp)
{
	gaddr sp = mem_stack_top;
	int envc = 0;
	while (envp[envc])
		envc++;
	gaddr *argp = calloc((size_t)argc + 1, sizeof *argp), *envpp = calloc((size_t)envc + 1, sizeof *envpp);
	static const char platform[] = "v8l";
	gaddr plat = push_bytes(&sp, platform, sizeof platform);
	gaddr execfn = push_bytes(&sp, argv[0], strlen(argv[0]) + 1);
	for (int i = envc; i-- > 0;)
		envpp[i] = push_bytes(&sp, envp[i], strlen(envp[i]) + 1);
	for (int i = argc; i-- > 0;)
		argp[i] = push_bytes(&sp, argv[i], strlen(argv[i]) + 1);
	uint8_t rnd[16];
	if (getentropy(rnd, sizeof rnd))
		memset(rnd, 0x5a, sizeof rnd);
	gaddr random = push_bytes(&sp, rnd, sizeof rnd);
	sp &= ~15u;

	uint32_t auxv[] = {
		AT_HWCAP, A72_HWCAP,
		AT_PAGESZ, GPAGE,
		AT_PHDR, l->phdr,
		AT_PHENT, sizeof(Elf32_Phdr),
		AT_PHNUM, l->phnum,
		AT_BASE, 0,
		AT_FLAGS, 0,
		AT_ENTRY, l->entry,
		AT_UID, (uint32_t)getuid(),
		AT_EUID, (uint32_t)geteuid(),
		AT_GID, (uint32_t)getgid(),
		AT_EGID, (uint32_t)getegid(),
		AT_SECURE, 0,
		AT_RANDOM, random,
		AT_HWCAP2, A72_HWCAP2,
		AT_EXECFN, execfn,
		AT_PLATFORM, plat,
		AT_NULL, 0,
	};
	uint32_t words = 1 + (uint32_t)argc + 1 + (uint32_t)envc + 1 + (uint32_t)(sizeof auxv / 4);
	sp = (sp - words * 4) & ~15u;
	uint32_t *w = G(sp);
	*w++ = (uint32_t)argc;
	for (int i = 0; i < argc; i++)
		*w++ = argp[i];
	*w++ = 0;
	for (int i = 0; i < envc; i++)
		*w++ = envpp[i];
	*w++ = 0;
	memcpy(w, auxv, sizeof auxv);
	free(argp);
	free(envpp);
	return sp;
}

#ifdef __APPLE__
#include <sys/resource.h>
#include "macwin.h"
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

/* The local network's interface: the one traffic for elsewhere leaves by, or
   if that has no broadcasts (a VPN), the first that has. Nothing is sent. */
static bool mac_lan_interface(char *name, size_t size)
{
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(9) }, me = { 0 };
	socklen_t len = sizeof me;
	inet_pton(AF_INET, "192.0.2.1", &to.sin_addr);	/* (an address for documentation) */
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	bool out = s >= 0 && !connect(s, (struct sockaddr *)&to, sizeof to) && !getsockname(s, (struct sockaddr *)&me, &len);
	if (s >= 0)
		close(s);
	struct ifaddrs *ifs, *best = NULL;
	if (getifaddrs(&ifs))
		return false;
	for (struct ifaddrs *i = ifs; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_BROADCAST) ||
		    (i->ifa_flags & IFF_LOOPBACK))
			continue;
		if (out && ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr == me.sin_addr.s_addr) {
			best = i;
			break;
		}
		if (!best)
			best = i;
	}
	if (best)
		snprintf(name, size, "%s", best->ifa_name);
	freeifaddrs(ifs);
	return best != NULL;
}
extern char **environ;
static void *guest_main(void *arg) { thread_run(arg); }
#endif

int main(int argc, char **argv, char **envp)
{
	int i = 1;
#ifdef _WIN32
	/* Configure's Updates' updater (engine/win/update.c), which RoWin
	   runs as a command for it */
	extern int win_update(int argc, char **argv);
	if (argc >= 2 && !strcmp(argv[1], "--rowin-update"))
		return win_update(argc - 2, argv + 2);
	/* the administrator's copy that opens a FileCore disc (win/filecore.c) */
	extern int filecore_helper(int argc, char **argv);
	if (argc >= 2 && !strcmp(argv[1], "--rowin-disc-open"))
		return filecore_helper(argc - 2, argv + 2);
	/* RoWin started as an app (no arguments): its data folder and RISC OS
	   set up, as RoMac's launcher does (engine/win/app.c) */
	extern bool win_app(int *argc, char ***argv);
	if (win_app(&argc, &argv))
		envp = _environ;
#endif
	const char *env_engine = rw_getenv("RUNWAY_ENGINE");
	if (env_engine && !set_engine(env_engine))
		rw_fatal("RUNWAY_ENGINE=%s: not native, threaded or interpreter", env_engine);
	/* RUNWAY_FLAT_MAP=0, as --no-flat-map, for apps started without
	   arguments (RoWin.exe): for measuring */
	const char *env_flat = rw_getenv("RUNWAY_FLAT_MAP");
	if (env_flat && !strcmp(env_flat, "0"))
		opt.flat_map = false;
	for (; i < argc && argv[i][0] == '-'; i++) {
		if (!strcmp(argv[i], "--")) {
			i++;
			break;
		} else if (!strcmp(argv[i], "--version")) {
			printf("%s (commit %s, Tarmac %s)\n", display_version(), display_commit(), display_tarmac());
			return 0;
		} else if (!strcmp(argv[i], "--strace"))
			opt.strace = true;
		else if (!strcmp(argv[i], "--no-fast-swi"))
			opt.fast_swi = false;
		else if (!strcmp(argv[i], "--log-faults"))
			opt.log_faults = true;
		else if (!strcmp(argv[i], "--no-flat-map"))
			opt.flat_map = false;
		else if (!strcmp(argv[i], "--inexact"))
			opt.inexact = true;
		else if (!strcmp(argv[i], "--stats"))
			opt.stats = true;
		else if (!strcmp(argv[i], "--engine") && i + 1 < argc) {
			if (!set_engine(argv[++i]))
				usage();
		} else
			usage();
	}
	if (i >= argc)
		usage();

#ifdef __APPLE__
	{
		struct rlimit rl;
		if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
			rl.rlim_cur = rl.rlim_max < 4096 ? rl.rlim_max : 4096;
			setrlimit(RLIMIT_NOFILE, &rl);
		}
		const char *en = opt.engine == TARMAC_ENGINE_THREADED ? "threaded" :
				 opt.engine == TARMAC_ENGINE_INTERPRETER ? "interpreter" : "native JIT";
		if (!rw_getenv("RUNWAY_NO_WINDOW") && macwin_prepare(en))
			rw_fatal("can't make the window's socket");
		/* without a window, a reset (status 100) restarts RISC OS too, as
		   the window's Restart does (macwin_run sets its own) */
		if (rw_getenv("RUNWAY_NO_WINDOW")) {
			extern void (*host_restart_hook)(void);
			host_restart_hook = macwin_restart_headless;
		}
		/* The name servers: on Linux, RISC OS's network applet sets
		   Inet$Resolvers from the network helper's status; here, from the
		   Mac's own (/etc/resolv.conf, which macOS keeps current), as an
		   environment variable RISC OS makes a system variable at start */
		if (!getenv("RISC_OS_Inet_Resolvers")) {
			FILE *f = fopen("/etc/resolv.conf", "r");
			char line[256], list[256] = "";
			while (f && fgets(line, sizeof line, f)) {
				char ns[64];
				if (sscanf(line, " nameserver %63s", ns) == 1 && !strchr(ns, ':') &&
				    strlen(list) + strlen(ns) + 2 < sizeof list) {
					if (*list)
						strcat(list, " ");
					strcat(list, ns);
				}
			}
			if (f)
				fclose(f);
			if (*list)
				setenv("RISC_OS_Inet_Resolvers", list, 0);
		}
		/* Inet$EtherType, which RISC OS on Linux sets too: the interface
		   LanManFS takes its address from */
		char lan[32];
		if (!getenv("RISC_OS_Inet_EtherType") && mac_lan_interface(lan, sizeof lan))
			setenv("RISC_OS_Inet_EtherType", lan, 0);
		/* strict hardware mode: StrictHW$On for !Boot's StrictHW (stricthw.c) */
		if (stricthw_on())
			setenv("RISC_OS_StrictHW_On", "1", 1);
		envp = environ;
	}
	/* the Mac's discs as RISC OS on Linux's /riscos/media (mac/media.c) */
	media_init();
	/* game controllers, as USB devices in Linux's /dev/bus/usb (mac/hid.c):
	   after media_init, whose root_init names that folder (usbfs_dir); a pad
	   matched before then was refused ("can't be given to RISC OS") */
	hid_start();
	/* protected (mac/root.c): HOME and TMPDIR in RISC OS's own tree */
	envp = root_env(envp);
#endif
	events_init();
	mem_init();
	mem_map_kuser_page();
	image_path_abs = realpath(argv[i], NULL);
	struct loaded l;
	load_elf(argv[i], &l);
	mem_set_brk_start(l.end);

	struct gthread *t = thread_new();
	strncpy(t->name, "RISCOS.IMG", sizeof t->name - 1);
	tarmac_user_state s;
	memset(&s, 0, sizeof s);
#ifdef __APPLE__
	s.r[13] = build_stack(&l, argc - i, root_args(argc - i, argv + i), envp);
#else
#ifdef _WIN32
	/* RoWin's front end: the SocketKVM descriptor and screen size */
	extern char **win_kvm_prepare(char **envp);
	extern const char *win_engine;	/* (for the status bar) */
	win_engine = opt.engine == TARMAC_ENGINE_THREADED ? "threaded" :
		     opt.engine == TARMAC_ENGINE_INTERPRETER ? "interpreter" : "native JIT";
	envp = win_kvm_prepare(envp);
	/* game controllers, as USB devices in Linux's /dev/bus/usb (win/hid.c) */
	extern void hid_start(void);
	hid_start();
#endif
	s.r[13] = build_stack(&l, argc - i, argv + i, envp);
#endif
	s.r[15] = l.entry & ~1u;	/* bit 0: it starts in Thumb code */
	s.cpsr = 0x10 | (l.entry & 1u) << 5;
	tarmac_set_user_state(t->cpu, &s);
#ifdef __APPLE__
	/* the window needs the main thread: the guest runs on another */
	if (!rw_getenv("RUNWAY_NO_WINDOW")) {
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 8u << 20);
		pthread_t th;
		if (pthread_create(&th, &attr, guest_main, t))
			rw_fatal("can't start the guest's thread");
		macwin_run();
	}
#endif
	thread_run(t);
}
