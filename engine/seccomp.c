/*
 * seccomp.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/*
 * Seccomp filters, as seccomp(2) and the UAPI headers (linux/seccomp.h,
 * linux/filter.h, linux/bpf_common.h) describe them: classic BPF over
 * struct seccomp_data, one list per thread, inherited by its new threads.
 *
 * A filter that reads nothing but instruction_pointer decides by the SVC's
 * address alone, so its decisions are cached by address.
 */
#include "runway.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* struct sock_filter and struct seccomp_data, from the UAPI headers */
struct bpf_insn {
	uint16_t code;
	uint8_t jt, jf;
	uint32_t k;
};

#define BPF_CLASS(c) ((c) & 0x07)
#define BPF_LD 0x00
#define BPF_LDX 0x01
#define BPF_ST 0x02
#define BPF_STX 0x03
#define BPF_ALU 0x04
#define BPF_JMP 0x05
#define BPF_RET 0x06
#define BPF_MISC 0x07
#define BPF_SIZE(c) ((c) & 0x18)
#define BPF_W 0x00
#define BPF_MODE(c) ((c) & 0xe0)
#define BPF_IMM 0x00
#define BPF_ABS 0x20
#define BPF_MEM 0x60
#define BPF_LEN 0x80
#define BPF_OP(c) ((c) & 0xf0)
#define BPF_SRC(c) ((c) & 0x08)
#define BPF_K 0x00
#define BPF_X 0x08
#define BPF_RVAL(c) ((c) & 0x18)
#define BPF_A 0x10

#define SECCOMP_DATA_SIZE 64	/* nr, arch, instruction_pointer, args[6] */
#define AUDIT_ARCH_ARM 0x40000028u
#define SECCOMP_RET_ALLOW 0x7fff0000u
#define SECCOMP_RET_ACTION_FULL 0xffff0000u
#define SECCOMP_RET_KILL_PROCESS 0x80000000u

#define CACHE_SIZE 256

struct sfilter {
	struct sfilter *prev;
	int refs;
	bool addr_only;		/* reads only instruction_pointer */
	unsigned len;
	struct bpf_insn insn[];
};

/* The cache of decisions by address, for a thread whose filters are all
   address only. One per thread list head; rebuilt when a filter is added. */
static __thread struct {
	struct sfilter *head;
	gaddr addr[CACHE_SIZE];
	uint32_t action[CACHE_SIZE];
	bool valid[CACHE_SIZE];
} cache;

struct sfilter *sfilter_ref(struct sfilter *f)
{
	if (f)
		__atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED);
	return f;
}

/* Linux's checks of a new filter (seccomp(2), EINVAL): every jump inside it,
   every load from inside seccomp_data, a return at the end. */
static bool validate(struct sfilter *f)
{
	f->addr_only = true;
	for (unsigned pc = 0; pc < f->len; pc++) {
		const struct bpf_insn *i = &f->insn[pc];
		switch (BPF_CLASS(i->code)) {
		case BPF_LD:
			if (BPF_MODE(i->code) == BPF_ABS) {
				if (BPF_SIZE(i->code) != BPF_W || (i->k & 3) || i->k >= SECCOMP_DATA_SIZE)
					return false;
				if (i->k != 8 && i->k != 12)
					f->addr_only = false;
			} else if (BPF_MODE(i->code) == BPF_LEN) {
				/* a constant */
			} else if (BPF_MODE(i->code) == BPF_MEM) {
				if (i->k >= 16)
					return false;
			} else if (BPF_MODE(i->code) != BPF_IMM)
				return false;
			break;
		case BPF_LDX:
			if (BPF_MODE(i->code) == BPF_MEM && i->k >= 16)
				return false;
			break;
		case BPF_ST:
		case BPF_STX:
			if (i->k >= 16)
				return false;
			break;
		case BPF_JMP:
			if (BPF_OP(i->code) == 0x00) {	/* JA */
				if (i->k >= f->len - pc - 1)
					return false;
			} else if ((unsigned)i->jt >= f->len - pc - 1 || (unsigned)i->jf >= f->len - pc - 1)
				return false;
			break;
		case BPF_ALU:
			if ((BPF_OP(i->code) == 0x30 || BPF_OP(i->code) == 0x90) && BPF_SRC(i->code) == BPF_K &&
			    i->k == 0)
				return false;	/* divide or modulo by zero */
			break;
		default:
			break;
		}
	}
	return f->len && BPF_CLASS(f->insn[f->len - 1].code) == BPF_RET;
}

static uint32_t run_filter(const struct sfilter *f, const uint32_t *data)
{
	uint32_t A = 0, X = 0, M[16] = { 0 };
	for (unsigned pc = 0; pc < f->len; pc++) {
		const struct bpf_insn *i = &f->insn[pc];
		uint32_t src = BPF_SRC(i->code) == BPF_X ? X : i->k;
		switch (BPF_CLASS(i->code)) {
		case BPF_LD:
			switch (BPF_MODE(i->code)) {
			case BPF_ABS: A = data[i->k / 4]; break;
			case BPF_IMM: A = i->k; break;
			case BPF_MEM: A = M[i->k]; break;
			case BPF_LEN: A = SECCOMP_DATA_SIZE; break;
			}
			break;
		case BPF_LDX:
			X = BPF_MODE(i->code) == BPF_MEM ? M[i->k & 15] :
			    BPF_MODE(i->code) == BPF_LEN ? SECCOMP_DATA_SIZE : i->k;
			break;
		case BPF_ST: M[i->k & 15] = A; break;
		case BPF_STX: M[i->k & 15] = X; break;
		case BPF_ALU:
			switch (BPF_OP(i->code)) {
			case 0x00: A += src; break;
			case 0x10: A -= src; break;
			case 0x20: A *= src; break;
			case 0x30: if (!src) return 0; A /= src; break;
			case 0x40: A |= src; break;
			case 0x50: A &= src; break;
			case 0x60: A = src < 32 ? A << src : 0; break;
			case 0x70: A = src < 32 ? A >> src : 0; break;
			case 0x80: A = -A; break;
			case 0x90: if (!src) return 0; A %= src; break;
			case 0xa0: A ^= src; break;
			}
			break;
		case BPF_JMP:
			switch (BPF_OP(i->code)) {
			case 0x00: pc += i->k; break;
			case 0x10: pc += A == src ? i->jt : i->jf; break;
			case 0x20: pc += A > src ? i->jt : i->jf; break;
			case 0x30: pc += A >= src ? i->jt : i->jf; break;
			case 0x40: pc += (A & src) ? i->jt : i->jf; break;
			}
			break;
		case BPF_RET:
			return BPF_RVAL(i->code) == BPF_A ? A : i->k;
		case BPF_MISC:
			if (i->code & 0x80)
				A = X;	/* TXA */
			else
				X = A;	/* TAX */
			break;
		}
	}
	return 0;	/* SECCOMP_RET_KILL_THREAD; validate() makes this unreachable */
}

/* Linux takes the most restrictive action: the lowest, as signed. */
static uint32_t more_restrictive(uint32_t a, uint32_t b)
{
	return (int32_t)(a & SECCOMP_RET_ACTION_FULL) < (int32_t)(b & SECCOMP_RET_ACTION_FULL) ? a : b;
}

uint32_t seccomp_check(struct gthread *t, const tarmac_user_state *s, gaddr pc_after)
{
	struct sfilter *f = t->filters;
	if (!f)
		return SECCOMP_RET_ALLOW;
	bool addr_only = true;
	for (struct sfilter *g = f; g; g = g->prev)
		addr_only &= g->addr_only;
	unsigned slot = (pc_after >> 2) & (CACHE_SIZE - 1);
	if (addr_only) {
		if (cache.head != f) {
			memset(cache.valid, 0, sizeof cache.valid);
			cache.head = f;
		}
		if (cache.valid[slot] && cache.addr[slot] == pc_after)
			return cache.action[slot];
	}
	uint32_t data[SECCOMP_DATA_SIZE / 4] = {
		s->r[7], AUDIT_ARCH_ARM, pc_after, 0,
		s->r[0], 0, s->r[1], 0, s->r[2], 0, s->r[3], 0, s->r[4], 0, s->r[5], 0,
	};
	uint32_t action = SECCOMP_RET_ALLOW;
	for (struct sfilter *g = f; g; g = g->prev)
		action = more_restrictive(action, run_filter(g, data));
	if (addr_only) {
		cache.addr[slot] = pc_after;
		cache.action[slot] = action;
		cache.valid[slot] = true;
	}
	return action;
}

/* prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, fprog) and seccomp(2)'s
   SECCOMP_SET_MODE_FILTER. fprog is the ARM struct sock_fprog: a 16-bit
   length, then (at +4) a pointer to the instructions. */
int seccomp_install(struct gthread *t, gaddr fprog)
{
	if (!t->no_new_privs)
		return -EACCES;	/* we are not CAP_SYS_ADMIN */
	if (!fprog || !mem_ok(fprog, 8, false))
		return -EFAULT;
	uint16_t len;
	uint32_t insns;
	memcpy(&len, G(fprog), 2);
	memcpy(&insns, G(fprog + 4), 4);
	if (len == 0 || len > 4096)
		return -EINVAL;
	if (!mem_ok(insns, len * 8u, false))
		return -EFAULT;
	struct sfilter *f = malloc(sizeof *f + len * sizeof(struct bpf_insn));
	f->len = len;
	f->refs = 1;
	memcpy(f->insn, G(insns), len * 8u);
	if (!validate(f)) {
		free(f);
		return -EINVAL;
	}
	f->prev = t->filters;	/* the thread's reference passes to the new filter */
	t->filters = f;
	return 0;
}
