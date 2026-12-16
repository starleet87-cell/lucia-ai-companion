/* x86-64 inline detour engine for the PS5 hooks (script tick, pad read, flip).
 *
 * The three hooks all work the same way. They overwrite a function's prologue with a jump to our code.
 * They keep a *trampoline* that runs the overwritten (stolen) instructions and then jumps back. So the
 * code can still call the game's own function. This file is the game-independent core. It length-decodes
 * the prologue. It copies whole instructions into the trampoline. It fixes up any rip-relative operand,
 * so the operand still points at the same absolute address from its new location. It emits the patch
 * bytes.
 *
 * It computes bytes only. It does not write process memory. The payload writes memory with ptrace or the
 * kernel copyin, under W^X. Pure C, no PS5 headers: built and host-tested (tests/ps5/detour_tests.c).
 */
#ifndef SHVI_PS5_DETOUR_H
#define SHVI_PS5_DETOUR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* An absolute jump is FF 25 00000000 <abs64> = 14 bytes. A relative jump is E9 <rel32> = 5. */
#define SHVI_DETOUR_MAX_PATCH 14
#define SHVI_DETOUR_MAX_TRAMP 64

typedef struct shvi_detour {
    uint8_t patch[SHVI_DETOUR_MAX_PATCH]; /* bytes to write at the target's entry */
    int patch_len;
    uint8_t tramp[SHVI_DETOUR_MAX_TRAMP]; /* the trampoline body, to place at tramp_addr */
    int tramp_len;
    int stolen; /* whole prologue bytes the patch overwrites (>= patch_len) */
} shvi_detour;

/* The length of the one x86-64 instruction at `p`, reading at most `max` bytes. Returns 0 if the
 * instruction is unsupported or truncated. If the instruction carries a rip-relative ModRM displacement,
 * *disp_off receives the byte offset of that 4-byte displacement within the instruction. Otherwise
 * *disp_off is -1. `disp_off` may be NULL. */
int shvi_x86_len(const uint8_t* p, int max, int* disp_off);

/* Build a detour. It makes the function jump to `hook_addr`. The function's first bytes are `code`, and
 * it sits at runtime address `target_addr`. A trampoline sits at `tramp_addr`. The trampoline runs the
 * stolen prologue and jumps back to target_addr + stolen.
 *
 * `code` must hold at least 32 readable bytes (the payload copies a whole page). Returns 0, or negative:
 *   -1 an argument is NULL
 *   -2 an unsupported or truncated instruction in the prologue
 *   -3 the prologue has a relative branch (rel8/rel32 call/jmp/jcc) in the stolen region, which this
 *      engine does not relocate
 *   -4 the trampoline would exceed SHVI_DETOUR_MAX_TRAMP
 * On -3 or -4 the caller can hook a different, simpler site. */
int shvi_detour_build(shvi_detour* d, uint64_t target_addr, const uint8_t* code, uint64_t hook_addr,
                      uint64_t tramp_addr);

/* ---- call-site redirect ------------------------------------------------------------------------- *
 * The tick hook does not steal a prologue. It rewrites an existing `call rel32` (E8) inside a
 * once-per-frame native, so the native calls our thunk instead of its original callee. That is a 5-byte,
 * in-place patch (the same E8 opcode, a new displacement), with no trampoline. The thunk tail-calls the
 * saved original callee itself. These two helpers are the exact inverse of each other. So the same code
 * installs the site and, with the saved callee, restores it. */

/* Emit the 5 bytes of a `call rel32`. Placed at `callsite_addr`, it transfers to `target`. It writes
 * E8 + rel32, where rel32 = target - (callsite_addr + 5). Returns 0, or -1 (NULL out), or -2 (`target`
 * is farther than +/-2 GiB from the call site, so a rel32 cannot reach it). */
int shvi_callsite_call(uint8_t out[5], uint64_t callsite_addr, uint64_t target);

/* Recover the absolute callee of a `call rel32`. Its 5 bytes are at `code`, and it lives at
 * `callsite_addr`. The callee is callsite_addr + 5 + rel32. Returns 0 and sets *callee. Returns -1 if
 * code[0] != 0xE8 (not a near call), or on a NULL argument. */
int shvi_callsite_target(const uint8_t code[5], uint64_t callsite_addr, uint64_t* callee);

/* Emit a 14-byte absolute jump to `dst`: FF 25 00 00 00 00 (jmp [rip+0]) followed by the 8-byte `dst`.
 * It is self-contained, because the target address is embedded. So it runs correctly at any address,
 * unlike a rel32. Use it as a reach-extending stub. When a 5-byte `call rel32` cannot span the >2 GiB gap
 * to a far-mapped thunk, the call points at this stub (placed within rel32 range), and the stub jumps the
 * rest of the way absolutely. Writes exactly 14 bytes. */
void shvi_emit_abs_jmp(uint8_t out[14], uint64_t dst);

#ifdef __cplusplus
}
#endif
#endif /* SHVI_PS5_DETOUR_H */
