/* Target-process memory access for the PS5 loader.
 *
 * Every payload step that touches the game's address space reads and writes it the same way: a kernel
 * copyout/copyin, and for a write into a read-only page (R-X text, RELRO GOT) a temporary PROT_WRITE that
 * is restored afterwards. The injector (the trampoline byte), the image mapper, and the hook installer
 * (the GOT swap, the call-site patch) all need exactly that. This is the one copy of it, so the
 * protect-toggle subtlety lives in a single place.
 *
 * These are plain kernel calls (no ptrace, no borrowed thread), so they are valid any time the payload
 * has the elevated ucred. Built against the ps5-payload-sdk (GPLv3).
 */
#ifndef SHVI_PS5_TARGET_H
#define SHVI_PS5_TARGET_H

#include <sys/types.h>
#include <stddef.h>
#include <stdint.h>

#include "profile.h" /* shvi_page_piece */

/* Drop-in replacements for the SDK's kernel_proc_copyin / kernel_proc_copyout (same argument order): the SDK
 * versions corrupt memory past the range when their fallback path spans a page (see target.c). Every payload
 * access to the game's memory goes through these. 0 = ok, -1 = failure. */
int shvi_copyin(pid_t pid, const void *buf, intptr_t addr, size_t len);
int shvi_copyout(pid_t pid, intptr_t addr, void *buf, size_t len);

/* Read `len` bytes at absolute `addr` in process `pid` into `buf`. Returns 0, or -1 on failure. */
int shvi_target_read(pid_t pid, uint64_t addr, void *buf, size_t len);

/* Write `len` bytes from `buf` to absolute `addr` in process `pid`. If the page lacks PROT_WRITE, it adds
 * it for the poke and restores the original protection after. Returns 0, or -1 on failure. */
int shvi_target_write(pid_t pid, uint64_t addr, const void *buf, size_t len);

/* Fixed-width reads (0 if the read fails, so a bad address reads as 0 rather than trapping). */
uint32_t shvi_target_rd32(pid_t pid, uint64_t addr);
uint64_t shvi_target_rd64(pid_t pid, uint64_t addr);

#endif /* SHVI_PS5_TARGET_H */
