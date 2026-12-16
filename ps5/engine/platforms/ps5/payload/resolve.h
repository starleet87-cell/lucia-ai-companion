/* ScriptHook VI PS5 — resolve the running game build: natives and profile targets, in at most one pass.
 *
 * The one place that decides how the loader learns game addresses, so the loader (over kernel reads) and the
 * host tests (over game_prospero_master.elf) run the same code:
 *   1. natives by hint: a row binds at its RVA hint when the handler there embeds the row's id.
 *   2. targets by hint / anchor (scan.h shvi_scanner_resolve_quick); "native:NAME" anchors resolve to the
 *      handler bound in step 1.
 *   3. if a native or a target is still open: ONE pass over text (scan.h shvi_scan_walk) feeds both the
 *      native-handler sweep (native_call.h) and the pattern scanner.
 *   4. natives the hints missed bind from the sweep (by id); deferred targets resolve from the pass.
 * On the analysed build every hint holds and nothing is read beyond a few small windows. On another build
 * the pass makes the same table work without any RVA.
 *
 * Pure C, no PS5 headers; host-tested (tests/ps5/resolve_tests.cpp).
 */
#ifndef SHVI_PS5_RESOLVE_H
#define SHVI_PS5_RESOLVE_H

#include <stdint.h>

#include "../runtime/native_call.h"
#include "scan.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct shvi_resolve_io {
    uint64_t base;       /* absolute address of RVA 0 (game_base) */
    uint64_t text_limit; /* how far a pass reads (RVA 0 .. this); an upper bound is fine */
    shvi_reader rd;      /* absolute reads */
    void *rctx;
    shvi_scan_log log;   /* optional, one line per call */
    void *lctx;
    uint64_t chunk;      /* pass chunk size; 0 = 1 MiB */
    int ignore_hints;    /* ignore every native and target hint: what a new build looks like (tests) */
    int force_pass;      /* pass even when the hints resolve everything, and cross-check them against it */
    void *vctx;          /* handed to the targets' validators (e.g. targets_ps5.h shvi_ps5_target_ctx) */
} shvi_resolve_io;

typedef struct shvi_resolve_stats {
    uint32_t by_hint, by_sweep, absent, ambiguous; /* natives */
    uint32_t disagree;                             /* force_pass: natives + targets whose hint != the pass */
    int walked;                                    /* a pass ran */
    uint64_t covered;                              /* text bytes it read */
    long handlers;                                 /* handlers the sweep saw */
    int targets_deferred;                          /* targets the hints/anchors left to the pass */
    int targets_missing;                           /* REQUIRED targets unresolved */
} shvi_resolve_stats;

/* Bind the native table `rows[0..n)` (sorted by hash) and resolve `targets`. Writes per row: state[i]
 * (SHVI_NATIVE_BOUND / _REFUSED) and off[i] (the handler's text offset, 0 when refused). Returns the
 * scanner holding the target results (shvi_scanner_find/value; free with shvi_scanner_free), or NULL on
 * out-of-memory (then natives are only what the hints bound). `st` may be NULL. */
shvi_scanner *shvi_resolve_game(const shvi_ps5_native_row *rows, uint32_t n, uint8_t *state, uint32_t *off,
                                const shvi_scan_target *targets, int ntargets, const shvi_resolve_io *io,
                                shvi_resolve_stats *st);

#ifdef __cplusplus
}
#endif
#endif /* SHVI_PS5_RESOLVE_H */
