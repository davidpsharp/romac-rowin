/*
 * tarmac.h - the public interface to Tarmac.
 *
 * Part of Tarmac, the ARM emulation suite: https://davidsharp.com/tarmac
 * Copyright (c) 2001-2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 *
 * Tarmac emulates ARM processors: the 26-bit ARM1, ARM2, ARM250 and ARM3
 * (ARMv1 to ARMv2a), the ARM610 (ARMv3) and StrongARM SA-110 (ARMv4) with
 * their MMUs, and the 32-bit Arm (AArch32) state of the Cortex-A72 (ARMv8),
 * with Thumb, VFP and Advanced SIMD: see tarmac_model. It has interpreters,
 * and native code made as the program runs on 64-bit Arm (AArch64) and
 * x86-64 hosts: see tarmac_engine.
 *
 * What a library can do depends on how it was built. This header is the
 * same for every build, but a library may have only some of the processors:
 * tarmac_create() returns NULL for one it lacks. A prebuilt library's
 * BUILD-INFO file lists the processors it has.
 *
 * A host program supplies everything outside the processor through the
 * callbacks in tarmac_host: memory, coprocessors, and optionally SWIs it
 * wants to handle itself. The callbacks follow the processor's own pins
 * (address and data, nOPC, nTRANS, ABORT, the coprocessor handshake), so
 * they assume nothing about the machine around the processor. A host can
 * also lend Tarmac its page tables, so that ordinary memory needs no
 * callback; the engines that translate code need them.
 *
 * This interface is still subject to change at this early stage, before
 * version 1.0, but it will not be changed arbitrarily.
 *
 * Threads: tarmac_set_irq(), tarmac_set_fiq() and tarmac_stop() may be called
 * from any thread. Everything else must be called from the thread that calls
 * tarmac_run(), or while tarmac_run() is not running. Callbacks are made on
 * the thread that called tarmac_run().
 * On RISC OS, UnixLib's threads take turns on one processor, and it doesn't
 * switch them while TARMAC_ENGINE_NATIVE's code runs, so a thread of the
 * same program can't end a run there: give each run a limited count.
 */

#ifndef TARMAC_H
#define TARMAC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* exported even when the library is built with hidden visibility */
#if defined(__GNUC__)
#pragma GCC visibility push(default)
#endif

#define TARMAC_VERSION_MAJOR 0
#define TARMAC_VERSION_MINOR 3
#define TARMAC_VERSION_PATCH 3

typedef struct tarmac tarmac;

/* The processor to emulate. A library may be built with only some of them
   (CMake's TARMAC_EMULATED_SUPPORT); tarmac_create() returns NULL for the
   others. An instruction the model lacks is undefined.

   The 26-bit processors differ only in instructions: the ARM1 (ARMv1) has
   no MUL, MLA or coprocessor instructions, and banks only R10-R14 in FIQ
   mode; the ARM2 (ARMv2) adds those; the ARM3 and the ARM250 (ARMv2a) add
   SWP. */
typedef enum tarmac_model {
	TARMAC_ARM1 = 1,
	TARMAC_ARM2 = 2,
	TARMAC_ARM3 = 3,
	TARMAC_ARM250 = 250,
	/* The 32-bit processors of the Risc PC, with their MMU.
	   The ARM610 resets into its 26-bit configuration, as an ARM3 with MRS
	   and MSR, until the program sets P in CP15 register 1. The SA-110
	   always has P set, so it takes exceptions in 32-bit modes; it also has
	   the halfword and long multiply instructions, and needs read_half and
	   write_half. */
	TARMAC_ARM610 = 610,
	/* The ARM710 of later Risc PCs, and the processor in the ARM7500 of the
	   A7000 (the chip's video, sound and I/O are the host's): the ARM610,
	   but with late aborts only (L in CP15 register 1 always reads 1), the R
	   bit in that register, and no external coprocessors, so the cp_*
	   callbacks are never called and their instructions are undefined.
	   Checked against the data sheets only, not yet against a chip. The CP15
	   IDs are 0x41047100 (the ARM710a's; its data sheet also gives
	   0x41067100) and 0x41027100 (by which RISC OS knows the ARM7500; its
	   data sheet gives none). A write that the host aborts is
	   always a data abort, even where the program has made the memory
	   bufferable, when the ARM710 would ignore it. */
	TARMAC_ARM710 = 710,
	TARMAC_ARM7500 = 7500,
	TARMAC_SA110 = 110,
	/* The ARM7TDMI (ARMv4T: the SA-110's instructions with 16-bit Thumb and
	   BX), as in the Game Boy Advance. It has no MMU, no CP15 and no 26-bit
	   modes, resets into TARMAC_MODE_SVC32, and coprocessors are the cp_*
	   callbacks', number 15 too. Needs read_half and write_half. It runs on
	   the interpreter alone so far: tarmac_set_engine returns false for the
	   others, and the library has it only if built with it
	   (TARMAC_EMULATED_SUPPORT=arm7tdmi, or "all;arm7tdmi"). It counts
	   instructions, not cycles. Where the architecture says a result is
	   unpredictable and the chip's hasn't been measured (docs/ARM7.md, 4.4),
	   the run stops with TARMAC_EXIT_UNSUPPORTED at the instruction. One such
	   case doesn't stop: C after MULS and the other multiplies that set the
	   flags is left as it was, which the chip doesn't always do. As on the
	   chip, the two instructions after the one running have been fetched
	   already, and run as they were fetched even if it, or the host, then
	   writes over them; a branch, or tarmac_set_reg of R15, fetches afresh.
	   In ARM state R15 may have bit 1 set, after a branch to such an
	   address; the instructions are fetched from the word it is in. */
	TARMAC_ARM7TDMI = 7,
	/* The Cortex-A72's 32-bit Arm (AArch32) state, ARMv8.0
	   with Thumb, VFPv4 and Advanced SIMD, as on the Raspberry Pi 4 (CP15
	   ID 0x410FD083). Its 64-bit Arm (AArch64) state isn't emulated. It is
	   meant for running user-mode
	   code, with TARMAC_PROFILE_USER_ONLY; without that profile its other
	   modes run, but not its MMU, so it can't yet run a whole operating
	   system. With the profile, the engines that translate code translate
	   VFP and Advanced SIMD too; without it, and for some rarer
	   instructions, the interpreter runs them from inside the translated
	   code. What isn't built (big-endian data, the alternative
	   half-precision format and the MMU among it) stops the run with
	   TARMAC_EXIT_UNSUPPORTED. Needs read_half and write_half. It has no
	   external coprocessors: coprocessors other than 10, 11, 14 and 15 are
	   undefined, and the cp_* callbacks are never called. */
	TARMAC_CORTEX_A72 = 72
} tarmac_model;

/* Processor modes, as held in bits 0-1 of R15, and on the 32-bit
   processors in bits 0-4 of the CPSR, where 0-3 are the 26-bit modes. */
enum {
	TARMAC_MODE_USR = 0,
	TARMAC_MODE_FIQ = 1,
	TARMAC_MODE_IRQ = 2,
	TARMAC_MODE_SVC = 3,
	TARMAC_MODE_USR32 = 0x10,
	TARMAC_MODE_FIQ32 = 0x11,
	TARMAC_MODE_IRQ32 = 0x12,
	TARMAC_MODE_SVC32 = 0x13,
	TARMAC_MODE_ABT32 = 0x17,
	TARMAC_MODE_UND32 = 0x1B,
	TARMAC_MODE_SYS32 = 0x1F	/* ARMv4 */
};

/* Flags passed with every memory access, mirroring the processor's pins. */
enum {
	/* nOPC low: this access is an instruction fetch. */
	TARMAC_ACCESS_OPCODE     = 1u << 0,
	/* nTRANS high: a privileged access. Clear for accesses made in user
	   mode, and for LDRT, STRT and their coprocessor equivalents, which the
	   memory system should treat as user mode accesses. */
	TARMAC_ACCESS_PRIVILEGED = 1u << 1,
	/* The 32-bit processors with their MMU on: a read of a translation
	   table (a level one or level two descriptor). */
	TARMAC_ACCESS_TABLE_WALK = 1u << 2
};

/* The result of a coprocessor's LDC or STC (cp_load and cp_store). The
   first two have the values of false and true. */
typedef enum tarmac_cp_transfer {
	TARMAC_CP_ABSENT = 0,	/* no coprocessor responded: undefined instruction */
	TARMAC_CP_DONE = 1,	/* the transfer completed */
	TARMAC_CP_ABORT = 2	/* a memory access aborted: data abort */
} tarmac_cp_transfer;

struct tarmac_exit;

typedef struct tarmac_host {
	/* Passed back unchanged as the first argument of every callback. */
	void *ctx;

	/* Memory. Return true for a completed access and false to signal ABORT:
	   the processor then takes a data abort, or a prefetch abort for an
	   instruction fetch. `flags` is a combination of TARMAC_ACCESS_* values.

	   Addresses are always less than 2^26 on the 26-bit processors, which
	   have 26 address lines; they raise an address exception themselves,
	   without an access, for a data address above that. The 32-bit
	   processors give 32-bit addresses.
	   For word accesses the processor puts the whole address on the bus,
	   including bits 0 and 1, and expects the word at the address with those
	   bits cleared; it does the rotation an unaligned LDR needs itself.
	   All four are required. */
	bool (*read_word)(void *ctx, uint32_t address, uint32_t *value, unsigned flags);
	bool (*read_byte)(void *ctx, uint32_t address, uint8_t *value, unsigned flags);
	bool (*write_word)(void *ctx, uint32_t address, uint32_t value, unsigned flags);
	bool (*write_byte)(void *ctx, uint32_t address, uint8_t value, unsigned flags);

	/* Optional. Called for every SWI instruction that passes its condition
	   test, before the processor takes the SWI exception. `instruction` is
	   the whole SWI instruction. Return true if the host has handled the SWI
	   itself; execution then continues with the next instruction, or from
	   R15 as the hook sets it. Return false to take the exception as normal
	   (with TARMAC_PROFILE_USER_ONLY, to end the run with TARMAC_EXIT_SVC).
	   The host reads and writes registers with tarmac_get_reg(),
	   tarmac_set_reg() and tarmac_set_psr() on `cpu`, or on the user-mode
	   profile tarmac_get_user_state() and tarmac_set_user_state(). In the
	   hook R15 reads as the SWI's own address plus 8 (tarmac_get_reg), and
	   as the SWI's own address in tarmac_user_state's r[15], not the address
	   after it: so a hook that writes the user state back with r[15]
	   unchanged runs the SWI again. From Thumb, `instruction` is the 16-bit
	   SVC, 0xDF00 | its number (0-255), R15 reads as its address plus 4,
	   and the next instruction is at its address plus 2. */
	bool (*swi)(void *ctx, tarmac *cpu, uint32_t instruction);

	/* Optional coprocessors. Each callback receives the whole coprocessor
	   instruction; the coprocessor number is bits 8-11. Return true if a
	   coprocessor accepted the instruction. Returning false, or leaving the
	   callback NULL, means no coprocessor responded, and the processor takes
	   the undefined instruction exception.

	   cp_data_operation: CDP.
	   cp_read:  MRC, coprocessor register to ARM register. Store the value in
	             *value. If the ARM register is R15, only bits 28-31 are used.
	   cp_write: MCR, ARM register to coprocessor register.
	   cp_load:  LDC, memory to coprocessor, starting at `address`.
	   cp_store: STC, coprocessor to memory, starting at `address`.
	   For cp_load and cp_store the coprocessor makes the memory accesses
	   itself, with the privilege given by TARMAC_ACCESS_PRIVILEGED in
	   `flags`, and returns a tarmac_cp_transfer: TARMAC_CP_DONE,
	   TARMAC_CP_ABSENT if no coprocessor responded, or TARMAC_CP_ABORT if
	   one of its memory accesses aborted, which takes the data abort
	   exception. The processor works out the address and writes back the
	   base register when the transfer is done and, as the ARM2 and ARM3
	   do, when it aborts; it writes back nothing if no coprocessor
	   responded. */
	bool (*cp_data_operation)(void *ctx, tarmac *cpu, uint32_t instruction);
	bool (*cp_read)(void *ctx, tarmac *cpu, uint32_t instruction, uint32_t *value);
	bool (*cp_write)(void *ctx, tarmac *cpu, uint32_t instruction, uint32_t value);
	tarmac_cp_transfer (*cp_load)(void *ctx, tarmac *cpu, uint32_t instruction, uint32_t address, unsigned flags);
	tarmac_cp_transfer (*cp_store)(void *ctx, tarmac *cpu, uint32_t instruction, uint32_t address, unsigned flags);
	/* Halfword accesses, for LDRH, STRH and LDRSH: required for TARMAC_SA110
	   and TARMAC_CORTEX_A72, and unused by the other models. As for words, the whole address is
	   given, and the halfword at the address with bit 0 cleared is meant. */
	bool (*read_half)(void *ctx, uint32_t address, uint16_t *value, unsigned flags);
	bool (*write_half)(void *ctx, uint32_t address, uint16_t value, unsigned flags);

	/* Optional, with TARMAC_PROFILE_USER_ONLY: called for a
	   load or store that aborts or faults on alignment, before the run
	   would end with TARMAC_EXIT_DATA_ABORT, with that exit as
	   tarmac_get_exit() would give it (pc the instruction's address,
	   address the one that faulted, and the flags). The registers are as
	   before the instruction, and tarmac_user_state's r[15] is its
	   address. Return true if the host has dealt with the fault: the run
	   goes on from the state the hook leaves, so with r[15] unchanged the
	   instruction runs again (once the hook has filled a page map entry
	   that was NULL, say, or made the memory the flat map's block refused
	   accessible), or from where the hook sets r[15] (having made the
	   access itself). Return false to end the run with the exit, as with
	   no hook. The hook may change registers and memory and call
	   tarmac_invalidate_code(); a page map entry that was not NULL is
	   changed between runs, as tarmac_set_physical_map() says, so for
	   that it returns false. */
	bool (*data_abort)(void *ctx, tarmac *cpu, const struct tarmac_exit *fault);

	/* Optional, for the Cortex-A72: the generic timer's
	   registers as CP15 reads them, from the host, in any mode:
	   `counter` is TARMAC_COUNTER_PHYSICAL for CNTPCT (MRRC p15, 0, Rt,
	   Rt2, c14), TARMAC_COUNTER_VIRTUAL for CNTVCT (MRRC p15, 1, Rt, Rt2,
	   c14) and TARMAC_COUNTER_FREQUENCY for CNTFRQ (MRC p15, 0, Rt, c14,
	   c0, 0), whose value is the low 32 bits. Return true with *value, and
	   the instruction writes it to Rt (and Rt2, the high word) and the run
	   goes on; tarmac_run_progress() gives how far the run has got. Return
	   false, or leave it NULL, and the instruction is undefined, as without
	   the hook (TARMAC_EXIT_UNDEFINED with TARMAC_PROFILE_USER_ONLY). An
	   MRRC with Rt or Rt2 15, or Rt the same as Rt2, is undefined. */
	bool (*read_counter)(void *ctx, tarmac *cpu, unsigned counter, uint64_t *value);
} tarmac_host;

/* The generic timer registers for tarmac_host's read_counter. */
enum {
	TARMAC_COUNTER_PHYSICAL = 0,	/* CNTPCT */
	TARMAC_COUNTER_VIRTUAL = 1,		/* CNTVCT */
	TARMAC_COUNTER_FREQUENCY = 2	/* CNTFRQ */
};

/* Optional: the host's page tables, so that accesses to ordinary memory
   need no callback. There are four tables of 2^(26 - page_shift) entries,
   indexed by address >> page_shift: reads and writes, for user accesses
   (index 0: nTRANS low) and privileged ones (index 1: nTRANS high). An entry
   points to the first byte of that page in host memory, stored
   little-endian as the ARM3's memory is, or is NULL to send accesses to that
   page to the memory callbacks, which can then abort. Instruction fetches
   use the read tables.

   Tarmac keeps the table pointers, not a copy of the tables, so the host can
   change entries at any time from the processor's thread (in a callback, or
   between runs) and the next access sees the change. A page that needs the
   callbacks, such as I/O, ROM for writes, protected or not yet mapped
   memory, has a NULL entry. A host that fills entries the first time a page
   is touched simply does so in its callback. */
typedef struct tarmac_page_map {
	unsigned page_shift;			/* log2 of the page size: 12 to 25 */
	uint8_t *const *read[2];		/* [0] user, [1] privileged */
	uint8_t *const *write[2];
} tarmac_page_map;

/* Optional, for the 32-bit processors: a page map over the whole 4 GB of
   physical address, in two levels as the MMU's own tables are. `read` and
   `write` are top tables of 4096 entries, one per megabyte, each either
   NULL, sending accesses to that megabyte to the callbacks, or a table of
   256 entries, one per 4 KB page, as tarmac_page_map's entries are.
   There is no user/privileged split: the MMU checks permissions, and with
   it off these processors have no protection. As with tarmac_page_map,
   Tarmac keeps the pointers, so the host can change entries at any time
   from the processor's thread.

   With the MMU on, though, the engines other than the interpreter keep
   their own tables of virtual pages, filled from these entries (and from
   tarmac_page_map's). Filling an entry that was NULL needs nothing more,
   but a host that changes or clears an entry that was not NULL must then
   call tarmac_set_physical_map (or tarmac_set_page_map) again, which
   empties them. */
typedef struct tarmac_physical_map {
	uint8_t *const *const *read;	/* [4096] of [256] */
	uint8_t *const *const *write;
} tarmac_physical_map;

/* Create a processor. The host structure is copied. The processor starts
   in the reset state: SVC mode, IRQ and FIQ disabled, executing from address
   0. Returns NULL if this build of the library doesn't have `model`, a
   callback the model requires is NULL, or memory runs out. */
tarmac *tarmac_create(tarmac_model model, const tarmac_host *host);
void    tarmac_destroy(tarmac *cpu);

/* As tarmac_create, with a profile, chosen when it is created: a way of
   running the model that leaves part of the processor to the host, or
   something fitted beside it.
   Returns NULL for a profile the model doesn't have; profile 0 is the
   model as tarmac_create makes it.

   TARMAC_PROFILE_USER_ONLY (TARMAC_CORTEX_A72): a user-mode processor, for a
       host that runs a program as an operating system would, providing
       system calls, memory and signals itself. Only User mode exists:
       there are no other modes, banked registers or SPSRs, MRS reads the
       mode as 0x10 and A, I and F as the host last set them, and MSR and
       CPS change none of them. Every exception stops the run instead
       (tarmac_get_exit): SVC (after the host's swi hook, if it has one,
       declines it), undefined instructions, BKPT, and aborts. The
       privileged instructions are undefined: MRS and MSR of an SPSR, LDM
       and STM with ^, exception returns, SRS and RFE, and CP15 but for
       the thread ID registers (MRC p15,0,Rd,c13,c0,3 reads TPIDRURO, and
       c13,c0,2 is TPIDRURW), the CP15 barriers, and MRC of PMUSERENR
       (c9,c14,0), which reads 0: no performance counters. So are MRS of the CPSR, MSR of its control,
       extension and status fields, and CPS, outside the regions given to
       tarmac_set_privileged_regions (MRS reads the host's byte there
       instead, with tarmac_set_virtual_mode_byte). The MMU is off, and
       alignment checking too unless tarmac_set_alignment_check turns it
       on; memory is the physical map, a page table
       (tarmac_set_page_table), the flat map or the callbacks.
   TARMAC_PROFILE_SWP (TARMAC_CORTEX_A72): SWP and SWPB run as on ARMv7.
       The Cortex-A72 doesn't have them (ARMv8 removed them).
   TARMAC_PROFILE_FPA (TARMAC_ARM2, TARMAC_ARM3, TARMAC_ARM610, TARMAC_ARM710,
       TARMAC_ARM7500 and TARMAC_SA110): Acorn's floating point coprocessor,
       the FPA10 or FPA11, as coprocessors 1 and 2, which the cp_* callbacks
       then never see; the other coprocessors are still the host's, but on the
       ARM710 and ARM7500, which have none, they are undefined as ever. It does
       what the chip does. The instructions the chip leaves to software (SQT,
       RMF, RND, SIN and its like, packed decimal), and those that raise a
       floating point exception whose trap is enabled, are undefined, for the
       support code in version 4 of RISC OS's FPEmulator module, which finds
       the FPA itself and turns it on: from reset it is off, and all its
       instructions but RFC and WFC are undefined. No Acorn machine had one
       beside an ARM610, ARM710 or StrongARM; an ARM7500 with one is nearly the
       A7000+'s ARM7500FE, but has the ARM7500's ID. Its registers are part of
       a saved state, which loads only into a processor that has it too. A
       library built without it (TARMAC_EMULATED_SUPPORT) doesn't have the
       profile. */
enum {
	TARMAC_PROFILE_USER_ONLY = 1u << 0,
	TARMAC_PROFILE_SWP = 1u << 1,
	TARMAC_PROFILE_FPA = 1u << 2
};
tarmac *tarmac_create_profile(tarmac_model model, const tarmac_host *host, unsigned profile);

/* Optional, with a SWI hook: the SWIs the hook is called for. A SWI is
   passed to the hook if, for any of the `count` matches, its 24-bit comment
   field ANDed with `mask` equals `value`; any other SWI is taken as the
   exception without calling the hook, which the translated engines then do
   without leaving their own code. RISC OS's X form of a SWI, bit 17, can be
   matched or left out of `mask`. With `matches` NULL (as before the first
   call) every SWI goes to the hook; with `count` 0 and `matches` not NULL,
   none does. Discards all translated code, so call it before running
   rather than as the hook's list changes from moment to moment, and never
   from a callback. Returns false, changing nothing, if a mask or value has
   bits above 23 set. */
typedef struct tarmac_swi_match {
	uint32_t value;
	uint32_t mask;
} tarmac_swi_match;
bool    tarmac_set_swi_filter(tarmac *cpu, const tarmac_swi_match *matches, size_t count);

/* As tarmac_set_swi_filter(), with R0 as well. A SWI is passed to
   the hook if, for any match, its comment field ANDed with `mask` equals
   `value` and R0 ANDed with `r0_mask` equals `r0_value`; an `r0_mask` of 0
   matches any R0, as tarmac_set_swi_filter()'s matches do. So OS_Byte
   (6, X form or not) only for reason 106 is { 6, 0xFDFFFF, 106,
   0xFFFFFFFF }. Native code tests R0 at the SWI, and takes the others as
   the exception without leaving its own code. NULL and a count of 0 are
   as for tarmac_set_swi_filter(). Returns false, changing nothing, if a
   mask or value has bits above 23 set, or an r0_value bits outside its
   r0_mask. */
typedef struct tarmac_swi_match_r0 {
	uint32_t value;
	uint32_t mask;
	uint32_t r0_value;
	uint32_t r0_mask;
} tarmac_swi_match_r0;
bool    tarmac_set_swi_filter_r0(tarmac *cpu, const tarmac_swi_match_r0 *matches, size_t count);

/* Reset the processor, as if its RESET pin had been taken high and low. */
void    tarmac_reset(tarmac *cpu);

/* Execute up to `count` instructions and return how many were executed.
   An instruction that fails its condition test, or one interrupted by an
   exception, still counts. Returns early if tarmac_stop() is called, or for
   one of the reasons tarmac_get_exit() gives. With tarmac_set_exact_count
   (cpu, false), it may run more than `count`, and not count them all. */
int     tarmac_run(tarmac *cpu, int count);

/* Make the current or next tarmac_run() return after the instruction it is
   executing. Safe to call from any thread, from callbacks, and from an
   asynchronous signal handler on the thread running tarmac_run().
   Each run clears the request as it ends, so one made just as a run ends
   anyway may do no more than that. A host that stops a run to have something
   done should set a flag of its own before it calls tarmac_stop(), and look
   at the flag after each tarmac_run(), before the next. Both should be
   sequentially consistent (the default for C++'s std::atomic and C's
   atomic_store() and atomic_load()) or under a lock: a relaxed or plain
   look may be made before the run's clearing is seen by other threads, and
   miss both the flag and the stop. */
void    tarmac_stop(tarmac *cpu);

/* For a 32-bit processor with native code: false lets native
   code's loops run without counting their passes, so that a pass costs
   only a look at the interrupt lines and tarmac_stop(). A run may then go
   on past its count, until it leaves the loop, an interrupt line it takes
   is raised or tarmac_stop() is called (from a timer, say), and
   tarmac_run()'s result and tarmac_run_progress() leave out the passes.
   A run of fewer than 64 instructions (a single step, say) still counts
   exactly. true (the default) counts exactly. Discards all translated code. Returns
   false, changing nothing, for a processor or host without native code. */
bool    tarmac_set_exact_count(tarmac *cpu, bool exact);

/* For a 32-bit processor in the user-mode profile with native
   code: true is the host's promise that whenever it changes what its page
   tables (the physical map, or the flat map's block) give for memory code
   may have been translated from, it calls tarmac_invalidate_code() for the
   host memory they gave before (as it must for code it writes itself).
   Native code chained from one chunk to the next then skips the next's
   checks of its page and of its still being there, and the link is undone
   when that chunk is discarded. Discards all translated code. Returns false,
   changing nothing, for another profile or a host without native code. */
bool    tarmac_set_code_maps_said(tarmac *cpu, bool said);

/* For a 32-bit processor in the user-mode profile with native
   code: true is the host's promise that the guest's own stores never change
   memory code may have been translated from without the host saying so
   (its code pages are read-only to the guest, say), every change reaching
   Tarmac as tarmac_invalidate_code(), tarmac_invalidate_all_code(), their
   _shared forms, or a change of the physical map. Native code's stores
   then skip the check, made at every store, for translated code in the
   lines they write; a store into translated code the host doesn't report
   leaves that code running as it was. The interpreters still check. false
   (the default) checks. Discards all translated code. Returns false,
   changing nothing, for another profile or a host without native code. */
bool    tarmac_set_code_writes_said(tarmac *cpu, bool said);

/* For the Cortex-A72 in the user-mode profile: alignment
   checking, as SCTLR.A set (RISC OS 5 runs with it on). With `check` true,
   a load or store whose address isn't a multiple of its size (LDR, STR,
   LDRH, STRH, LDRSH and the rest, VLD1-4 and VST1-4 by their elements
   unless their alignment qualifier asks more) ends the run with
   TARMAC_EXIT_DATA_ABORT and TARMAC_EXIT_FLAG_ALIGNMENT, `address` the
   address and `pc` the instruction, before any of its accesses, the
   registers as before it. Byte accesses never fault. With it false, the
   default, only what faults with A clear does: LDM, STM, LDRD, STRD, the
   exclusives and VLDM, VSTM, VLDR and VSTR not word aligned, and VLD and
   VST against their alignment qualifier. Code runs translated with it
   on, each word or halfword access testing its address. It stays on
   through tarmac_reset. Discards all translated code. Returns false, changing nothing, for another model or profile. */
bool    tarmac_set_alignment_check(tarmac *cpu, bool check);

/* As tarmac_set_alignment_check(cpu, true), but only for the
   loads and stores of instructions in the given ranges, each [start, end)
   (an end of 0 is the top of the address space), multiples of 4 KB: a
   host holding one program to the check, not the code around it (a
   module written for an OS that runs user code with alignment checking
   off, say). What faults with the check off faults everywhere, as ever.
   Code runs translated in and out of the ranges; going from one to the
   other goes back through the dispatcher, never straight. The ranges are
   copied; a new call replaces them, and a count of 0 checks everywhere.
   tarmac_set_alignment_check(cpu, false) turns it all off. Discards all
   translated code. Returns false, changing nothing, for another model or
   profile, or a range that isn't 4 KB aligned or is empty. */
bool    tarmac_set_alignment_check_regions(tarmac *cpu, const uint32_t (*ranges)[2], unsigned count);

/* For the Cortex-A72 in the user-mode profile: execute
   permission, as a Pi's XN. Instructions in the given ranges, each
   [start, end) (an end of 0 is the top of the address space), multiples
   of 4 KB, don't run: reaching one, by a branch or running on into it,
   ends the run with TARMAC_EXIT_PREFETCH_ABORT and
   TARMAC_EXIT_FLAG_NOT_EXEC, `pc` and `address` the instruction's, before
   it runs, the registers as before it. The ranges are copied; a new call
   replaces them, and a count of 0 lets everything run, the default. Call
   again when a page's permission changes: it discards all translated
   code. While there are ranges, the interpreter looks at each
   instruction's page as it reaches it, which costs little; translated
   code never runs in a range. Returns false, changing nothing, for
   another model or profile, or a range that isn't 4 KB aligned or is
   empty. */
bool    tarmac_set_no_execute_regions(tarmac *cpu, const uint32_t (*ranges)[2], unsigned count);

/* Why the last tarmac_run() returned: TARMAC_EXIT_NONE when it
   ran its count or was stopped. The other reasons stop a run early, after
   the instruction that caused them, which is counted in tarmac_run()'s
   return value:
   TARMAC_EXIT_SVC             an SVC (SWI) the profile leaves to the host;
                               R15 is the address after it: + 4 in ARM
                               state, + 2 in Thumb.
   TARMAC_EXIT_UNDEFINED       an undefined instruction, with the profile.
   TARMAC_EXIT_UNSUPPORTED     an instruction the model has that Tarmac
                               doesn't run, or a change to a state it
                               doesn't run (big-endian data): the
                               host may run it some other way and resume
                               after it. Any model may stop with this.
   TARMAC_EXIT_PREFETCH_ABORT  a fetch aborted, with the profile.
   TARMAC_EXIT_DATA_ABORT      a load or store aborted, with the profile:
                               `address` is the address that faulted, and
                               `flags` says whether it was a write
                               (TARMAC_EXIT_FLAG_WRITE), misaligned
                               (TARMAC_EXIT_FLAG_ALIGNMENT) or refused by
                               the host (TARMAC_EXIT_FLAG_NOT_MAPPED).
                               Registers are as before the instruction;
                               an LDM or STM may have made some of its
                               accesses.
   TARMAC_EXIT_BKPT            BKPT, with the profile.
   TARMAC_EXIT_IDLE            WFI, without the profile and with neither
                               interrupt line asserted; `pc` is its address
                               and R15 is after it. The host may sleep until
                               it has an interrupt to assert, then run on.
   Except for SVC, R15 is left at the instruction, so running again runs
   it again unless the host changes R15, and the registers and PSR are as
   they were before it. Every return from tarmac_run() also closes the
   exclusive monitor, so an STREX after it fails.
   In Thumb state (TARMAC_EXIT_FLAG_THUMB), `pc` is the instruction's
   address, bit 0 clear, and `instruction` its Thumb encoding: the halfword
   for a 16-bit instruction, or the first halfword << 16 | the second for a
   32-bit one, so the instruction is 4 bytes if instruction >> 16 is not 0.
   The PSR has T and the IT bits as they were for the instruction, except
   after an SVC, where IT has moved on to the next. */
typedef enum tarmac_exit_reason {
	TARMAC_EXIT_NONE = 0,
	TARMAC_EXIT_SVC,
	TARMAC_EXIT_UNDEFINED,
	TARMAC_EXIT_UNSUPPORTED,
	TARMAC_EXIT_PREFETCH_ABORT,
	TARMAC_EXIT_DATA_ABORT,
	TARMAC_EXIT_BKPT,
	TARMAC_EXIT_BREAKPOINT,	/* reserved: host breakpoints, not built */
	TARMAC_EXIT_IDLE
} tarmac_exit_reason;

enum {
	TARMAC_EXIT_FLAG_WRITE = 1u << 0,
	TARMAC_EXIT_FLAG_ALIGNMENT = 1u << 1,
	TARMAC_EXIT_FLAG_NOT_MAPPED = 1u << 2,
	TARMAC_EXIT_FLAG_NOT_EXEC = 1u << 3,	/* tarmac_set_no_execute_regions */
	TARMAC_EXIT_FLAG_THUMB = 1u << 4		/* the instruction is a Thumb one */
};

typedef struct tarmac_exit {
	tarmac_exit_reason reason;
	uint32_t pc;			/* the instruction's address */
	uint32_t instruction;	/* its encoding (0 for a prefetch abort) */
	uint32_t address;		/* TARMAC_EXIT_DATA_ABORT: the address that faulted */
	unsigned flags;			/* TARMAC_EXIT_FLAG_* */
} tarmac_exit;
void    tarmac_get_exit(const tarmac *cpu, tarmac_exit *exit);

/* A user-mode processor's state in one call (the A72;
   TARMAC_PROFILE_USER_ONLY): r[15] is the address of the next instruction
   to run, not that + 8 (+ 4 in Thumb) as tarmac_get_reg reads it; cpsr is
   as MRS reads it, with T (bit 5) and the IT bits (26-25 and 15-10) as
   well, which MRS reads as 0. Setting it sets the registers, R15 included,
   N, Z, C, V, Q and GE, A, I and F as MRS will read them, and T and IT: with
   T set the run goes on in Thumb at r[15], bit 0 ignored. The mode stays
   User, and E must be clear. Call between runs or from a callback. */
typedef struct tarmac_user_state {
	uint32_t r[16];
	uint32_t cpsr;
	uint32_t tpidruro;	/* CP15 c13,c0,3: read-only in User mode */
	uint32_t tpidrurw;	/* CP15 c13,c0,2 */
} tarmac_user_state;
void    tarmac_get_user_state(const tarmac *cpu, tarmac_user_state *state);
void    tarmac_set_user_state(tarmac *cpu, const tarmac_user_state *state);

/* The VFP and Advanced SIMD registers of a processor that has
   them (the A72): D0-D31, each S register being half of one of D0-D15
   (S2n the low half of Dn), and FPSCR and FPEXC. Return false, doing
   nothing, on the others. Call between runs or from a callback. */
typedef struct tarmac_vfp_state {
	uint64_t d[32];
	uint32_t fpscr;
	uint32_t fpexc;
} tarmac_vfp_state;
bool    tarmac_get_vfp_state(const tarmac *cpu, tarmac_vfp_state *state);
bool    tarmac_set_vfp_state(tarmac *cpu, const tarmac_vfp_state *state);

/* With TARMAC_PROFILE_USER_ONLY: the address ranges, each
   [start, end), where MRS of the CPSR, MSR of its control, extension and
   status fields, and CPS act, as the profile says, rather than being
   undefined. The ranges are copied; a new call replaces them. Returns
   false, changing nothing, for a processor without the profile. */
bool    tarmac_set_privileged_regions(tarmac *cpu, const uint32_t (*ranges)[2], unsigned count);

/* With TARMAC_PROFILE_USER_ONLY: outside the privileged
   regions, MRS of the CPSR reads the CPSR with bits 7-0 (the mode, T, F and
   I) replaced by *byte, read at the time of the MRS, rather than being
   undefined; so a host that keeps its guest's mode in memory need not
   stop the run for it. MSR and CPS stay undefined there. NULL turns it
   off (the default); the pointer is the host's, and isn't in a snapshot.
   Returns false, changing nothing, for a processor without the profile. */
bool    tarmac_set_virtual_mode_byte(tarmac *cpu, const volatile uint8_t *byte);

/* With TARMAC_PROFILE_USER_ONLY, on 64-bit Arm
   (AArch64) and x86-64 hosts: the guest's memory as one block of the
   host's, guest address a at base + a (the whole 4 GB), except the top
   `top_checked` bytes of the address space (0, or a power of two from 4 KB
   to 2 GB), which always go
   through the physical map, for pages whose contents the block doesn't
   hold. Native code then loads and stores in the block directly, with no
   page lookup and nothing checked first; the other engines, and the
   instructions native code leaves to them, still use the physical map and
   the callbacks, which must agree with the block: every page-map entry
   pointing at base + its address, or at a page the block refuses. A fault
   in the block is the host's (SIGSEGV or SIGBUS, or on Windows an access
   violation), and its handler passes it on with tarmac_host_fault: the
   access then goes the way it would without the block, through the physical
   map, then the callbacks, then a data abort as exact as ever. So the
   block's protections need only refuse what the map or the callbacks should
   see; an access that keeps faulting is made to go through the map without
   a fault after a few. Stores still check for translated code. NULL turns
   it off (the default). Discards all translated code. Returns false,
   changing nothing, for a processor without the profile, a host without
   native code, or another top_checked. */
bool    tarmac_set_flat_map(tarmac *cpu, uint8_t *base, uint32_t top_checked);

/* With tarmac_set_flat_map: true is the host's promise that
   the 64 KB after the block (from base + 4 GB) are never mapped, so that
   any access there faults. With top_checked 0, native code then needn't
   test that a transfer of more than one word (LDRD, STRD, VLDM, VSTM,
   VLD1-VLD4, VST1-VST4) wraps round past the top of the address space:
   one that does faults, and goes the way it would without the block.
   false (the default) withdraws it. Discards all translated code. Returns
   false, changing nothing, for a processor without the profile or a host
   without native code. */
bool    tarmac_set_flat_map_guarded(tarmac *cpu, bool guarded);

/* From the host's SIGSEGV or SIGBUS handler (on Windows, its vectored
   exception handler's EXCEPTION_ACCESS_VIOLATION, with ContextRecord->Rip),
   on the thread running tarmac_run(), with the PC of the faulting host
   instruction: if it is a
   flat-map access in native code (tarmac_set_flat_map), *resume is where to
   go on, and the result is true; the handler sets its context's PC to
   *resume and returns. Otherwise false, and the fault is the host's. It
   neither allocates nor locks, so is safe in a signal handler. */
bool    tarmac_host_fault(tarmac *cpu, uintptr_t pc, uintptr_t *resume);

/* From a callback, the number of instructions the current tarmac_run() has
   executed so far, counted as its return value is and including the
   instruction making the callback. A host that converts instructions to
   time can use it to time a device access within a batch. Returns 0 outside
   tarmac_run(). Call it only from the thread running the processor.
   With it a host can time devices exactly within long batches. */
int     tarmac_run_progress(const tarmac *cpu);

/* The interrupt request lines. true means the line is asserted (nIRQ or
   nFIQ low). The processor samples them after each instruction and takes the
   interrupt if it is not disabled in the PSR; the line stays asserted until
   the host releases it. Safe to call from any thread. */
void    tarmac_set_irq(tarmac *cpu, bool asserted);
void    tarmac_set_fiq(tarmac *cpu, bool asserted);

/* Registers of the current mode. reg is 0-15.
   R15 reads as the processor sees it: the program counter plus 8 in bits
   2-25, with the PSR in bits 0-1 and 26-31. Writing R15 sets the program
   counter from bits 2-25 and continues execution from there; the PSR is
   not changed (use tarmac_set_psr). */
uint32_t tarmac_get_reg(const tarmac *cpu, int reg);
void     tarmac_set_reg(tarmac *cpu, int reg, uint32_t value);

/* A register of a given mode, whether or not that mode is current. */
uint32_t tarmac_get_mode_reg(const tarmac *cpu, int mode, int reg);
void     tarmac_set_mode_reg(tarmac *cpu, int mode, int reg, uint32_t value);

/* The PSR, in the bit positions it has in R15 (N, Z, C, V in bits 31-28,
   I and F in bits 27-26, the mode in bits 1-0). tarmac_set_psr changes all
   of them, whatever the current mode; a mode change switches register
   banks.
   On the 32-bit processors these are the CPSR instead: N, Z, C, V in bits
   31-28, I and F in bits 7-6, the mode in bits 4-0. tarmac_set_psr ignores a
   mode the processor doesn't have. R15 reads with the PSR in it only in a
   26-bit mode. */
uint32_t tarmac_get_psr(const tarmac *cpu);
void     tarmac_set_psr(tarmac *cpu, uint32_t psr);
/* The SPSR of an exception mode, on the 32-bit processors. tarmac_get_spsr
   returns 0, and tarmac_set_spsr does nothing, for a mode without one. */
uint32_t tarmac_get_spsr(const tarmac *cpu, int mode);
void     tarmac_set_spsr(tarmac *cpu, int mode, uint32_t spsr);

/* The address of the next instruction to be executed. */
uint32_t tarmac_get_pc(const tarmac *cpu);

/* Use `map` for memory accesses from now on, or only the callbacks if map is
   NULL. The structure is copied but the tables are not; call again if the
   host switches to different tables. Returns false, changing nothing, if
   page_shift is out of range or a table is NULL. Call between runs or from
   a callback. On the 32-bit processors the map covers the first 64 MB, and
   accesses above that go to the callbacks. */
bool     tarmac_set_page_map(tarmac *cpu, const tarmac_page_map *map);
/* Use a physical map (on the 32-bit processors) in place of a page map, or
   neither if map is NULL. Returns false, changing nothing, on a 26-bit
   processor or if a table is NULL. */
bool     tarmac_set_physical_map(tarmac *cpu, const tarmac_physical_map *map);

/* For a 32-bit processor in the user-mode profile: a
   single-level page table in place of a physical map, which native code
   reaches with one load fewer. `read` and `write` each have an entry for
   every 4 KB page of the 32-bit address space (1 << 20 of them, page n
   covering addresses n << 12 to (n << 12) + 4095): the host memory holding
   it, or NULL for the callbacks. As with the physical map, the arrays are
   not copied, their entries are read live and may be shared between
   processors, and a host changing an entry that may have given code calls
   tarmac_invalidate_code() (or its _shared form) for the old memory, or
   tarmac_physical_map_changed_shared() from another thread. NULL goes back
   to the callbacks alone. Changing to or from a page table discards all
   translated code. Returns false, changing nothing, for another profile, a
   26-bit processor, or if an array is NULL. */
typedef struct tarmac_page_table {
	uint8_t *const *read;	/* [1 << 20] */
	uint8_t *const *write;
} tarmac_page_table;
bool     tarmac_set_page_table(tarmac *cpu, const tarmac_page_table *table);

/* The MMU and CP15 of the 32-bit processors, for a host's own use of guest
   addresses: SWIs it handles itself, and debuggers.

   tarmac_translate: the physical address the MMU would make of `address`
       now, in *physical. With the MMU off, or on a processor without one,
       the address unchanged. Returns false on a translation fault (an
       invalid descriptor, or an abort reading one). Permissions and
       domains are not checked, and the TLB, the fault registers and the
       processor's state are left alone. The table walk reads memory
       through the page or physical map, or read_word with
       TARMAC_ACCESS_TABLE_WALK, so a host calling this from a callback must
       allow read_word to be called from inside it.
   tarmac_get_cp15: a CP15 register as MRC reads it: 0 (the ID), 1 (the
       control register), 2 (the translation table base), 3 (domain
       access), 5 (the fault status) or 6 (the fault address). 0 for other
       registers and for processors without CP15. CP15 is part of a saved
       state, so snapshots need nothing more.
   Call these between runs or from a callback. */
bool     tarmac_translate(const tarmac *cpu, uint32_t address, uint32_t *physical);
uint32_t tarmac_get_cp15(const tarmac *cpu, int reg);

/* Snapshots. A saved state holds the registers of every mode, the PSR and
   the pipeline, in a fixed little-endian format, so it can be written to a
   file and loaded on another machine. It does not hold the IRQ and FIQ
   lines, which belong to the host: set them again after loading.
   Call these between runs, not from callbacks.

   tarmac_state_size: the most bytes a saved state takes, for any model.
   tarmac_save_state: write the state to `buffer` and return the number of
       bytes written, which depends on the model, or 0 if `size` is too
       small.
   tarmac_load_state: replace the processor's state with a saved one, of the
       size tarmac_save_state returned. Returns false, leaving the processor
       unchanged, if the buffer does not hold a state saved by this version
       of Tarmac for the same model. */
size_t   tarmac_state_size(void);
size_t   tarmac_save_state(const tarmac *cpu, void *buffer, size_t size);
bool     tarmac_load_state(tarmac *cpu, const void *buffer, size_t size);

/* Disassemble one instruction into `buffer`, as Tarmac's disassembler has
   done since 2001. `address` is where the instruction is, for branch
   targets. Writes at most `size` bytes including the terminating zero and
   returns the length of the full text. */
size_t   tarmac_disassemble(uint32_t address, uint32_t instruction, char *buffer, size_t size);

/* The same for a Thumb instruction, given as an exit gives it (a halfword,
   or the first halfword << 16 | the second): for now its encoding's name
   in angle brackets, e.g. "<t16ShiftImmediate>", as tarmac_disassemble
   gives instructions after ARMv4's, or "undefined". */
size_t   tarmac_disassemble_thumb(uint32_t address, uint32_t instruction, char *buffer, size_t size);

/* Execution engines. A host that wants speed uses
   TARMAC_ENGINE_NATIVE, or TARMAC_ENGINE_THREADED where that returns false;
   both need a page map, physical map or page table. The others are for
   testing. Armlets are Tarmac's intermediate code, which ARM code is
   translated to.

   TARMAC_ENGINE_INTERPRETER is the default, and the reference.
   TARMAC_ENGINE_ARMLETS translates each instruction in `classes` to armlets
   and runs those instead. TARMAC_ENGINE_CHECK runs each instruction in
   `classes` with the interpreter first, recording every memory access and
   callback, then runs its armlets against that record without touching
   memory or the host again, and compares the results. A difference is sent
   to the check report (tarmac_set_check_report), and the interpreter's
   result is kept, so a whole session can run in check mode. Instructions
   outside `classes` always use the interpreter.
   TARMAC_ENGINE_THREADED runs code that is reached often, where the
   pipeline refills (branch targets, returns and exception vectors), as
   translated chunks of up to 64 instructions, and
   everything else with the interpreter; `classes` is ignored. Only code in
   pages the page map maps for reading is translated, so a host without a
   page map runs as with the interpreter.
   TARMAC_ENGINE_NATIVE is TARMAC_ENGINE_THREADED with the chunks compiled
   to native code, on 64-bit Arm (AArch64) and x86-64 hosts, and on 32-bit
   Arm hosts (ARMv7 and later, Linux and RISC OS 5) for the ARM1 to the
   SA-110, but not the ARM7TDMI or Cortex-A72.
   Returns false if `engine` is not one of these, or is TARMAC_ENGINE_NATIVE
   on a host without native code for the processor, or for any but the interpreter on the
   ARM7TDMI. */
typedef enum tarmac_engine {
	TARMAC_ENGINE_INTERPRETER = 0,
	TARMAC_ENGINE_ARMLETS = 1,
	TARMAC_ENGINE_CHECK = 2,
	TARMAC_ENGINE_THREADED = 3,
	TARMAC_ENGINE_NATIVE = 4
} tarmac_engine;

/* instruction classes, for tarmac_set_engine */
#define TARMAC_CLASS_DATA_PROCESSING	0x001u	/* including the P forms */
#define TARMAC_CLASS_MULTIPLY			0x002u
#define TARMAC_CLASS_SWAP				0x004u
#define TARMAC_CLASS_SINGLE_TRANSFER	0x008u	/* LDR and STR */
#define TARMAC_CLASS_BLOCK_TRANSFER		0x010u	/* LDM and STM */
#define TARMAC_CLASS_BRANCH				0x020u
#define TARMAC_CLASS_OTHER				0x040u	/* SWI, coprocessor, undefined */
#define TARMAC_CLASS_ALL				0x07Fu

bool    tarmac_set_engine(tarmac *cpu, tarmac_engine engine, unsigned classes);

/* Check the selected engine against the interpreter, as TARMAC_ENGINE_CHECK
   does the armlet engine: TARMAC_ENGINE_ARMLETS a single instruction at a
   time, and TARMAC_ENGINE_THREADED a chunk at a time. The interpreter runs
   first against the real host, recorded, then the engine against the
   record; differences go to the check report, and the interpreter's result
   is kept. tarmac_set_engine turns checking off, except that
   TARMAC_ENGINE_CHECK is TARMAC_ENGINE_ARMLETS with checking on. Checking
   the interpreter does nothing. Turning checking on discards all
   translated code. */
void    tarmac_set_checking(tarmac *cpu, bool on);

/* Check mode results. `report` receives a description of each difference,
   in ARM terms: the instruction, its armlets, the state before, and both
   results. It is called on the thread running the processor, from inside
   tarmac_run(). */
typedef void (*tarmac_check_report)(void *ctx, const char *report);
void    tarmac_set_check_report(tarmac *cpu, tarmac_check_report report, void *ctx);

typedef struct tarmac_check_stats {
	uint64_t checked;		/* instructions compared, singly or in chunks */
	uint64_t unchecked;		/* instructions a host SWI handled, which cannot be replayed */
	uint64_t failed;		/* instructions, or chunks, that gave a different result */
	uint64_t skipped;		/* instructions run unchecked, by tarmac_set_check_rate() */
} tarmac_check_stats;
void    tarmac_get_check_stats(const tarmac *cpu, tarmac_check_stats *stats);

/* Check only one chunk run in `every` (with TARMAC_ENGINE_CHECK, one
   instruction in `every`); the others run as the engine would unchecked.
   1, the default, checks everything. A check costs a hundred times or more
   what the run itself does, so sampling lets a host run checked at near the
   engine's own speed, and still catch a chunk that goes wrong often. */
void    tarmac_set_check_rate(tarmac *cpu, unsigned every);

/* Translated code, for TARMAC_ENGINE_THREADED and TARMAC_ENGINE_NATIVE.

   tarmac_set_chunk_threshold: translate code once it has been reached this
       many times (default 16; 1 translates everything it reaches).
   tarmac_invalidate_code: the host has changed `length` bytes of its own
       memory from `host_memory`, other than through the processor: loading
       a file into guest memory, say, or a DMA transfer. Translations of
       code there are discarded. Stores the processor makes, directly or
       through the callbacks, need no call, and nor do a coprocessor's
       stores of up to 64 bytes from the address it was given. Make one
       call for each run of memory the host writes, once it is written and
       before the guest runs code from it, not one for each byte or word:
       a call costs about as much for a whole file as for a byte, and a
       file loaded a byte at a time with a call for each spent 6% of a C
       compiler's time in them.
   tarmac_invalidate_all_code: discard every translation, as after
       replacing the whole of memory. tarmac_load_state does this itself. */
void    tarmac_set_chunk_threshold(tarmac *cpu, int threshold);

/* With `armlets` true, chunks run one armlet at a time on the armlet
   interpreter, instead of as threaded ops or native code. Much slower; for
   testing the armlets and the optimiser on their own. */
void    tarmac_set_armlet_chunks(tarmac *cpu, bool armlets);

/* The size of the code cache: how many chunks it holds, the armlets they
   share, and the native code they share (TARMAC_ENGINE_NATIVE). When it
   fills, the oldest code is discarded to make room, an eighth of the cache
   at a time, so a program whose code in use is bigger than the cache keeps
   translating code again, and runs slower.
   The default suits the model and the host: native code of the host's
   RAM / 32, at least 16 MB (32 MB for the ARM610, ARM710 and ARM7500), and at most
   32 MB for the ARM2, ARM250 and ARM3, 64 MB for those three and the
   SA-110 and 128 MB for the Cortex-A72 (the most AArch64's branches reach); a
   chunk for every 3 KB of that, rounded down to a power of two (8,192 for
   32 MB); 64 armlets a chunk. Each chunk holds about 1.8 KB besides,
   its memory touched only once the chunk is first used, so a cache bigger
   than its code costs address space and little memory. On x86-64 the
   native code is twice that, as its code is 1.4 to 1.9 times AArch64's
   for the same chunks.

   tarmac_set_code_cache_size: a field of 0 keeps its default. Chunks are
       rounded down to a power of two, from 1,024 to 1,048,576; armlets
       are at least 65,536, at most 2^26; native code is rounded down to
       64 KB, from 4 MB to the back end's most (128 MB on AArch64, or
       1 GB split, tarmac_set_split_native_code; 1 GB on x86-64). Discards every translation. Call between runs, not from a
       callback. False if the processor has no code cache (the ARM1).
   tarmac_get_code_cache_size: the size now. */
typedef struct tarmac_code_cache_size {
	uint32_t chunks;
	uint32_t armlets;
	uint64_t native_bytes;
} tarmac_code_cache_size;
bool    tarmac_set_code_cache_size(tarmac *cpu, const tarmac_code_cache_size *size);
void    tarmac_get_code_cache_size(const tarmac *cpu, tarmac_code_cache_size *size);

/* Native code past 128 MB on 64-bit Arm (AArch64) hosts. With
   `split` true, tarmac_set_code_cache_size takes native code up to 1 GB,
   in regions of up to 128 MB, each with its own copy of the runtime that
   its chunks call; the code memory is used in turn across them as across
   one. A link from one chunk to another more than 128 MB away (in another
   region) isn't made: that exit goes back through the run loop, as with
   chaining off. Off by default, the code memory one region of at most
   128 MB. Applies the size last asked for again, so discards every
   translation; call between runs, before or after
   tarmac_set_code_cache_size. False where it changes nothing: x86-64,
   whose code reaches across its whole 1 GB, a host without native code,
   or a processor without a code cache (the ARM1). */
bool    tarmac_set_split_native_code(tarmac *cpu, bool split);

/* How native code calls the C++ helpers that do its slow paths (memory
   the page map misses, exceptions, PSR writes and the like). In full at
   each call site is fastest; through a shared stub of the runtime's makes
   the code about a third smaller (AArch64 29%, x86-64 34%, on the
   Cortex-A72 tests), and costs those slow paths 1.5-3%.
     TARMAC_HELPER_CALLS_ADAPTIVE: in full until the code memory has had
       to drop code to make room, then through the stubs (the default).
     TARMAC_HELPER_CALLS_FULL: always in full: for a host whose code fits.
     TARMAC_HELPER_CALLS_SHARED: always through the stubs: for a host
       short of code memory from the start.
   Code already translated keeps its calls; new code takes the choice.
   The TARMAC_HELPER_STUBS environment variable, when set (1 shared, 0
   full), overrides it, for comparison. False for a value it doesn't
   know. */
typedef enum tarmac_helper_calls {
	TARMAC_HELPER_CALLS_ADAPTIVE = 0,
	TARMAC_HELPER_CALLS_FULL = 1,
	TARMAC_HELPER_CALLS_SHARED = 2
} tarmac_helper_calls;
bool    tarmac_set_helper_calls(tarmac *cpu, tarmac_helper_calls calls);

/* A chunk that runs to its end, or leaves through B or BL, goes straight on
   to the chunk it reaches, if there is one, without coming back to the run
   loop. On by default; off, for comparison in tests and
   benchmarks. */
void    tarmac_set_chaining(tarmac *cpu, bool chaining);

typedef struct tarmac_chunk_stats {
	uint64_t translated;	/* chunks translated */
	uint64_t entered;		/* times a chunk was run */
	uint64_t instructions;	/* instructions executed in chunks */
	uint64_t invalidated;	/* chunks discarded because their code changed */
	uint64_t flushes;		/* times every chunk was discarded */

	/* where the time goes, for tuning */
	uint64_t executed;		/* all instructions executed, in chunks or not */
	uint64_t refills;		/* pipeline refills, where a chunk may start */
	uint64_t unmapped;		/* ... not started: the code's page isn't mapped for reading */
	uint64_t cold;			/* ... not started: no chunk yet, and not yet reached `threshold` times */
	uint64_t short_runs;	/* ... not started: a chunk, but the run had fewer instructions left than
							   it has, or an interrupt was pending; the interpreter ran them */
	uint64_t short_new;		/* ... of which no chunk had been translated yet: one is translated
							   only when it can run straight away */
	uint64_t chained;		/* chunks run straight after another, through a link or ... */
	uint64_t looked_up;		/* ... found in the code cache after a write to R15 */
	uint64_t on_armlets;	/* chunks run one armlet at a time, with
							   tarmac_set_armlet_chunks(cpu, true) */
	/* why chunks stopped */
	uint64_t exit_end;		/* ran to their last instruction */
	uint64_t exit_branch;	/* a branch, write to R15 or exception refilled the pipeline */
	uint64_t exit_budget;	/* the run's instruction count was used up */
	uint64_t exit_invalidated;	/* a store changed the chunk's code */
	uint64_t exit_page;		/* the page map changed for the chunk's page */
	uint64_t exit_mode;		/* the mode changed (not I or F) */
	uint64_t exit_interrupt;	/* an interrupt became pending */
	uint64_t exit_stop;		/* tarmac_stop() */
	/* exit_branch, by where the branch went */
	uint64_t branch_near;	/* B or BL to the same 4 KB page */
	uint64_t branch_far;	/* B or BL to another page */
	uint64_t branch_register;	/* a write to R15 from a register or memory (MOV PC, LDM, ...) */
	uint64_t branch_exception;	/* to an exception vector (below 0x20), SWI included */
	/* chunks run in more than one processor mode, for deciding whether
	   native chunks can be compiled for one mode */
	uint64_t mode_other;		/* times a chunk was run in a mode other than its first */
	uint64_t multi_mode;		/* chunks run in more than one mode */
	/* the 32-bit processors with the MMU on: the virtual page tables the
	   engines use in place of the host's */
	uint64_t page_fills;		/* entries filled: a page now read or written inline */
	uint64_t page_flushes;		/* times they were emptied: a TLB flush, a domain or control write */
	/* branch_register, for designing how chunks go straight on through
	   them: returns, and how often two simple predictions would be right.
	   Exits through native code's links skip these counts, so they are for
	   the threaded engine, or the native one with TARMAC_NO_LINKS set */
	uint64_t register_returns;		/* MOV PC,R14, LDM with PC, or LDR PC,[R13],#4 */
	uint64_t return_predicted;		/* ... going where a 16-entry stack of BL return addresses said */
	uint64_t register_same_target;	/* register branches going where that instruction last went */
	uint64_t register_linked;		/* register branches native code took straight to the chunk it went to last time */
	/* B and BL exits, for designing longer chunks; like the register_*
	   counts, only for exits through C++ */
	uint64_t branch_inside;		/* taken forward to a later instruction of the same chunk (none since such branches stay inside) */
	uint64_t branch_unconditional;	/* an unconditional B or BL, which ended the chunk */
	uint64_t branch_inside_page;	/* ... of those, to the same 4 KB page */
	uint64_t branch_beyond;		/* taken forward past the end of a chunk that ends with an unconditional B
					   forward, to where the chunk could have reached had it gone on past that B */
	uint64_t forward_b[6];		/* unconditional B (not BL) forward, by how far in words: 1-8, 9-16, 17-32,
					   33-64, further in the same 4 KB page, another page */
	/* why every chunk was discarded (flushes): the host or an engine change
	   asked (flush_requested), or, rarely, a cache too small to hold one
	   chunk of each: a full cache evicts its oldest chunks instead (evicted,
	   below) */
	uint64_t flush_chunks_full;
	uint64_t flush_armlets_full;
	uint64_t flush_code_full;
	uint64_t flush_requested;
	/* how full the cache is now: chunks and armlets held (discarded chunks'
	   included until they are evicted or the cache flushed), and native
	   code bytes */
	uint64_t chunks_held;
	uint64_t armlets_held;
	uint64_t native_code_bytes;
	/* stores into translated code, by 64-byte line, for deciding whether
	   the host could say when code changes: lines
	   a store changed, dropping chunks; of those, lines the host then
	   passed to tarmac_invalidate_code() or tarmac_invalidate_all_code()
	   before code was translated from them again, and lines translated
	   again with no such call, which would have run their old code had
	   only the host's calls been believed. A line neither translated again
	   nor passed, or dropped as the cache filled, is in neither of those */
	uint64_t code_stores;
	uint64_t code_said;
	uint64_t code_unsaid;
	/* chunks put back as they were, not translated again, when code they
	   were discarded for was found unchanged (loaded again over itself, or
	   a store of the value already there); not counted in translated */
	uint64_t revived;
	/* the cache full: times
	   its oldest chunks were evicted, an eighth of it at a time, and the
	   chunks evicted (discarded ones included); times the native code
	   memory dropped its oldest code, and the chunks whose code it dropped,
	   which stay in the cache and are compiled again if they run */
	uint64_t evictions;
	uint64_t evicted;
	uint64_t native_reclaims;
	uint64_t native_dropped;
	/* of code_unsaid, the lines with an instruction cache flush (the
	   SA-110's CP15 register 7, c5 or c7) between the store and their being
	   translated again, as RISC OS's OS_SynchroniseCodeAreas makes on a
	   StrongARM: whether native code could take changes to code from those
	   flushes rather than from its stores. Only on the SA-110: the earlier
	   processors' caches, unified, needed no flush for changed code */
	uint64_t code_unsaid_flushed;
} tarmac_chunk_stats;
void    tarmac_get_chunk_stats(const tarmac *cpu, tarmac_chunk_stats *stats);
/* The guest addresses of the first 256 lines counted in
   code_unsaid, each its 64-byte line's first byte as the chunk translated
   over it saw it, in the order counted. Copies up to `max` and returns how
   many there are. */
size_t  tarmac_get_unsaid_code(const tarmac *cpu, uint32_t *addresses, size_t max);
void    tarmac_invalidate_code(tarmac *cpu, const void *host_memory, size_t length);
void    tarmac_invalidate_all_code(tarmac *cpu);

/* Several processors (the A72) run on several host threads,
   one each, as a host emulating a multi-core machine does. Without these,
   each processor is as on its own: its own exclusive monitor, closed on
   every return from tarmac_run(), and its translated code and page tables
   its own, changed only from its own thread.

   tarmac_monitor_create: an exclusive monitor processors can share, for
       LDREX, STREX and their byte, halfword, doubleword and acquire-release
       forms. It is value-based: a load-exclusive records the address, size
       and value it loads; a store-exclusive of the same address and size
       stores by an atomic compare-and-swap of the page map's host memory,
       succeeding only if the memory still holds that value (a value
       changed and changed back lets it succeed where hardware wouldn't).
       So another processor's store, or the host's own atomic
       compare-and-swap on guest memory, makes a pending store-exclusive
       fail with no callback. A page the page map doesn't give goes
       through the read and write callbacks with the monitor's lock held.
       CLREX, and every return from tarmac_run(), drop the reservation.
       Processors sharing one also order their accesses as each other sees
       them where the guest asks: DMB, DSB, ISB and CP15's barriers, and
       the load-acquires and store-releases, are the host's own fences;
       SWP and SWPB are atomic; and LDREXD, and LDRD and STRD at a multiple
       of 8, are one access. All of this is so only of memory in the page
       map: through the callbacks a plain store takes no lock, and may
       come between another processor's STREX's or SWP's read and write.
       So a host gives the memory processors share in the map, the
       interpreter's too. With a flat map, STREX, STLEX and SWP still use
       the physical map's write entries.
       Returns NULL if memory runs out.
   tarmac_monitor_destroy: once no processor uses it.
   tarmac_set_monitor: use `monitor` (NULL: the processor's own again),
       between runs. The translated code goes. A processor given none pays
       nothing for the above. Returns false, changing nothing, for a
       processor other than the A72.
   tarmac_invalidate_code_shared, tarmac_invalidate_all_code_shared: as
       tarmac_invalidate_code and tarmac_invalidate_all_code, but callable
       from any thread, whether `cpu` is running or not: the request is
       noted, and `cpu` discards the code before it runs another chunk,
       staying in its run (a chunk already running finishes, as with
       tarmac_stop()). Call it for each processor that may hold the code,
       as a processor's stores discard only its own. It is a full fence, so
       that a processor sharing a monitor that sees what the caller stores
       after it, and then makes an ISB, runs the new code. It doesn't wait:
       host memory about to be freed or used again must wait until each
       processor has left its run or run another chunk. So must a page taken
       out of the map and put back with other code in it: take it out,
       discard its code on each processor, wait for each (tarmac_stop() and
       its run's return), and only then write it and put it back. Without
       the wait a processor may run what the page held before.
   tarmac_physical_map_changed_shared: the host has changed or cleared
       entries of the physical map `cpu` uses (tarmac_set_physical_map),
       which processors may share, from any thread: `cpu` sets the same map
       again before it runs another chunk, as a host on its own thread
       would with tarmac_set_physical_map, emptying what it keeps from the
       map (its virtual page tables and the pages it knows it can't write).
       Code from pages whose host memory changed still needs
       tarmac_invalidate_code_shared, as it would. Filling an entry that
       was NULL needs neither. The host memory behind an entry it clears
       must stay readable until then.
   These three return false for a processor other than the A72. */
typedef struct tarmac_monitor tarmac_monitor;
tarmac_monitor *tarmac_monitor_create(void);
void    tarmac_monitor_destroy(tarmac_monitor *monitor);
bool    tarmac_set_monitor(tarmac *cpu, tarmac_monitor *monitor);
bool    tarmac_invalidate_code_shared(tarmac *cpu, const void *host_memory, size_t length);
bool    tarmac_invalidate_all_code_shared(tarmac *cpu);
bool    tarmac_physical_map_changed_shared(tarmac *cpu);

/* Exit profiling, in a library built with the CMake option
   TARMAC_EXIT_PROFILE: every time the
   native engine's code leaves its generated code for the library (each
   helper call, and each chunk left) is counted by why, with up to ten
   example sites of each reason from different parts of the guest's code,
   and the trips within four ARM instructions of the one before. Turning it
   on clears the counts. tarmac_write_exit_profile() writes the report, as
   Markdown, to a file. Both return false in a library built without it.
   With the environment variable TARMAC_EXIT_PROFILE set to a file name when
   the processor is created, it is on from the start and the report is
   written there when the processor is destroyed. Profiling slows the
   helpers, not the generated code between them. */
bool    tarmac_set_exit_profile(tarmac *cpu, bool on);
bool    tarmac_write_exit_profile(const tarmac *cpu, const char *path);

/* The library version, for example "0.3.0". */
const char *tarmac_version(void);

#if defined(__GNUC__)
#pragma GCC visibility pop
#endif

#ifdef __cplusplus
}
#endif

#endif /* TARMAC_H */
