/* ScriptHook VI PS5 — game-profile basics (loader side).
 *
 * The pieces the signature resolver (scan.h / resolve.h) and the loader build on. Each is pure and
 * host-tested:
 *
 *   1. Signature matching (shvi_sig_*): IDA-style byte patterns over a buffer (scan.h parses with it).
 *   2. Profile and control-page setup (shvi_profile_fill, shvi_control_page_init): the empty profile the
 *      resolver fills from the game's bytes (no RVA arithmetic here any more).
 *   3. Call-site decoding (shvi_profile_find_callsite): find a `call rel32` in a window and its callee.
 *      A reader callback lets the same code run against the ELF (tests) and game memory.
 *
 * A `shvi_reader` abstracts "give me `n` bytes at absolute address `addr`". It reads over a flat buffer
 * in the host tests. It reads over kernel_proc_copyout on the console. There are no PS5 headers here. It
 * is built and tested on the host (tests/ps5/profile_tests.c), like the elfmap.c / detour.c model.
 */
#ifndef SHVI_PS5_PROFILE_H
#define SHVI_PS5_PROFILE_H

#include <stddef.h>
#include <stdint.h>

#include "../runtime/game_profile.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- signature matching -------------------------------------------------------------------------- *
 * Patterns are IDA-style: space-separated hex byte pairs. Use "??" (or "?") for a don't-care byte,
 * e.g. "48 8B 05 ?? ?? ?? ?? E8". The match is case-insensitive. */

#define SHVI_SIG_MAX 64 /* most patterns this resolver needs are a handful of bytes */

/* Parse `pat` into parallel `bytes`/`mask` arrays (mask byte 0xFF = must match, 0x00 = wildcard).
 * Returns the number of pattern bytes. Returns -1 on a malformed pattern or an overflow of `max`. */
int shvi_sig_parse(const char *pat, uint8_t *bytes, uint8_t *mask, int max);

/* First offset in [0, len) where the `n`-byte parsed pattern matches, or -1. */
long shvi_sig_find(const uint8_t *buf, size_t len, const uint8_t *bytes, const uint8_t *mask, int n);

/* Convenience: parse `pat` then search `buf`. Returns the match offset, -1 for no match, or -2 for a
 * malformed pattern. */
long shvi_sig_scan(const uint8_t *buf, size_t len, const char *pat);

/* ---- page-safe copies ---------------------------------------------------------------------------- *
 * Bytes from `addr` to the end of its 4 KiB page, capped at `len`: the largest piece target.c's shvi_copyin/
 * shvi_copyout hand the SDK's page-by-page fallback in one call (that fallback overruns when a call spans
 * pages; see target.c). */
#define SHVI_TARGET_PAGE 0x1000ull
static inline uint64_t shvi_page_piece(uint64_t addr, uint64_t len) {
    uint64_t n = SHVI_TARGET_PAGE - (addr & (SHVI_TARGET_PAGE - 1));
    return n < len ? n : len;
}

/* ---- byte reader --------------------------------------------------------------------------------- *
 * Copies `n` bytes at absolute address `addr` into `buf`. Returns 0 on success. Returns non-zero on
 * failure (out of range or unreadable). On the console this wraps kernel_proc_copyout(pid, ...). In the
 * tests it indexes a flat buffer (game_base is 0, so addr is the buffer offset). */
typedef int (*shvi_reader)(void *ctx, uint64_t addr, void *buf, size_t n);

/* ---- profile fill -------------------------------------------------------------------------------- */

/* Start an empty profile: every address 0, `abi` and `build` from the header. The addresses come from the
 * game's bytes, not from here: the loader resolves them with the signature set (payload/resolve.h,
 * payload/targets_ps5.h shvi_ps5_targets_apply). `game_base` is unused (kept for the call shape). Pure. */
void shvi_profile_fill(shvi_ps5_game_profile *p, uint64_t game_base);

/* Which subsystems the profile has every address for. This is an OR of the flags below. The runtime
 * leaves a path with a missing address inert. It does not crash. */
enum {
    SHVI_PROF_DRAW   = 1u << 0, /* the four GFx entries + a HUD movie root */
    SHVI_PROF_PAD    = 1u << 1, /* the pad GOT slot + DISABLE_CONTROL_ACTION handler */
    SHVI_PROF_TICK   = 1u << 2, /* a resolved tick call-site + its return */
    SHVI_PROF_NOTIFY = 1u << 3, /* the HUD manager pointer + at least one notify method */
    SHVI_PROF_SCRIPTCALL = 1u << 4 /* the script_call entry detour (the tick source when installed) */
};
unsigned shvi_profile_ready(const shvi_ps5_game_profile *p);

/* ABI and build sanity. Returns 0 if `p->abi == SHVI_PS5_PROFILE_ABI` and the build matches
 * (`p->build == expect_build`, or either is 0 = "unknown, do not gate"). On a mismatch it returns
 * non-zero: -1 for an ABI mismatch, -2 for a build mismatch. */
int shvi_profile_check(const shvi_ps5_game_profile *p, uint32_t expect_build);

/* ---- call-site decoding -------------------------------------------------------------------------- *
 * Locate the `call rel32` (opcode E8) that the tick detour patches. It sits inside the once-per-frame
 * anchor native at `anchor`. Scan up to `win` bytes. If `expected_callee` is non-zero, a call matches
 * only when its computed absolute target equals that value. This is robust against other calls in the
 * prologue. If `expected_callee` is 0, take the first E8. Read game bytes through `rd`.
 *
 * On success it returns 0. It sets *out_callsite (the E8's address), *out_return (callsite + 5), and
 * *out_callee (the absolute call target = callsite + 5 + rel32). Returns -1 on a read failure. Returns
 * -2 if no matching call is in the window. Returns -3 on a bad argument. */
int shvi_profile_find_callsite(uint64_t anchor, uint32_t win, uint64_t expected_callee, shvi_reader rd,
                               void *ctx, uint64_t *out_callsite, uint64_t *out_return,
                               uint64_t *out_callee);

/* ---- control page -------------------------------------------------------------------------------- */

/* Fill the shared control page that the loader hands the runtime. It sets the magic guard, the mod image
 * base, the four runtime entry-point addresses, and the game profile (shvi_profile_fill at `game_base`).
 * The loader's export lookup has already resolved those four addresses to absolute game addresses. This
 * does NOT resolve the tick call-site or the data globals. The loader does that with a reader after this
 * call. It then writes those fields in directly. */
void shvi_control_page_init(shvi_ps5_control_page *cp, uint64_t image_base, uint64_t runtime_start,
                            uint64_t runtime_frame, uint64_t runtime_pad, uint64_t runtime_draw_scaleform,
                            uint64_t game_base);

#ifdef __cplusplus
}
#endif
#endif /* SHVI_PS5_PROFILE_H */
