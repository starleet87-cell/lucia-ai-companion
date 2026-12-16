/* ScriptHook VI PS5 — patch-tolerant signature resolution (the C port of src/core/pattern.h).
 *
 * The same model as the Windows/Xbox scanner, so one target list per platform can be written the same way:
 * a TARGET ("script_call") has several CANDIDATES, tried in order. Each candidate is an IDA-style pattern
 * plus post-processing ops (Add / Rip / Deref / ReadI32). A candidate wins only if exactly one value
 * survives its ops and the target's validator; an empty or ambiguous candidate falls through to the next.
 *
 * What differs is how the bytes are reached. Game code is execute-only for the in-game runtime, so the
 * LOADER resolves over kernel reads (~180 MB of text), and a full read is the expensive part. So:
 *   - a candidate may carry a HINT: the RVA where its pattern matched in the analysed build. If the pattern
 *     still matches there, it wins with no scan (the uniqueness was proven offline, against the ELF, by
 *     tests/ps5/resolve_tests.cpp). On a hint miss the candidate needs the full pass.
 *   - a candidate may be ANCHORED (`from`): its pattern is searched in a small window after another
 *     address instead of all of text. The anchor is an earlier target of the list, or a name the caller
 *     resolves (the loader resolves "native:NAME" to the handler bound by id). Chaining from natives is
 *     what makes most targets build-independent without a scan.
 *   - everything that still needs a scan is matched in ONE pass over text (shvi_scan_walk), all patterns at
 *     once (a bucket table on each pattern's rarest fixed byte pair), shared with the native-handler sweep.
 *
 * Pure C, no PS5 headers; built and tested on the host (tests/ps5/scan_tests.c).
 */
#ifndef SHVI_PS5_SCAN_H
#define SHVI_PS5_SCAN_H

#include <stddef.h>
#include <stdint.h>

#include "profile.h" /* shvi_reader, shvi_sig_parse, SHVI_SIG_MAX */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- one pass over text -------------------------------------------------------------------------------- */

/* Reads `n` bytes at text offset `off` (RVA). 0 = ok. */
typedef int (*shvi_scan_text_reader)(void *ctx, uint64_t off, void *buf, uint64_t n);

/* A pass consumer. buf[0..have) holds text [buf0, buf0 + have). The visitor owns the positions
 * buf[from..to): each text position is handed to exactly one call as "owned". At least SHVI_SCAN_PAD bytes
 * of lookback precede `from` and of lookahead follow `to`, except at the ends of text. */
typedef void (*shvi_scan_visit)(void *ctx, const uint8_t *buf, uint64_t have, uint64_t buf0, uint64_t from,
                                uint64_t to);
typedef struct shvi_scan_visitor {
    shvi_scan_visit fn;
    void *ctx;
} shvi_scan_visitor;

#define SHVI_SCAN_PAD 0x80u /* >= SHVI_SIG_MAX and the native sweep's lookback/lookahead */

/* Read text [0, size) through `rd` in chunks of `chunk` bytes into `scratch` (at least
 * chunk + 2 * SHVI_SCAN_PAD bytes) and hand each chunk to every visitor. A failed read is taken as the end of
 * readable text (`size` may be an upper bound): the chunk is halved toward it, then the walk stops. Returns
 * the text bytes covered (0 on a bad argument). */
uint64_t shvi_scan_walk(shvi_scan_text_reader rd, void *rctx, uint64_t size, uint8_t *scratch, uint64_t chunk,
                        const shvi_scan_visitor *v, int nv);

/* ---- targets ------------------------------------------------------------------------------------------- */

enum { SHVI_OP_END = 0, SHVI_OP_ADD, SHVI_OP_RIP, SHVI_OP_DEREF, SHVI_OP_READ_I32 };
typedef struct shvi_scan_op {
    uint8_t kind;
    int32_t value;
} shvi_scan_op;
#define SHVI_ADD(n) {SHVI_OP_ADD, (n)}
/* cur points at a rel32: cur = cur + 4 + trailing + rel32. trailing = immediate bytes after the
 * displacement (1 for "cmp [rip+x], imm8"). */
#define SHVI_RIP(trailing) {SHVI_OP_RIP, (trailing)}
#define SHVI_DEREF {SHVI_OP_DEREF, 0}       /* cur = *(u64 *)cur */
#define SHVI_READ_I32 {SHVI_OP_READ_I32, 0} /* the result is a VALUE (a struct offset), not an address */

#define SHVI_SCAN_MAX_OPS   4
#define SHVI_SCAN_MAX_CANDS 4
#define SHVI_SCAN_MAX_RAW   16 /* raw matches kept per candidate (as pattern.cpp's FindAll) */
#define SHVI_SCAN_MAX_WINDOW 1024 /* most bytes an anchored candidate searches after its anchor */

typedef struct shvi_scan_cand {
    const char *pattern;                    /* IDA-style; NULL ends the candidate list */
    shvi_scan_op ops[SHVI_SCAN_MAX_OPS];    /* applied to the match address; SHVI_OP_END terminates */
    const char *from;                       /* NULL: scan all of text. Else the anchor (see above) */
    uint32_t window;                        /* anchored: bytes after the anchor where a match may start (<= SHVI_SCAN_MAX_WINDOW);
                                             * the first match whose ops and validator pass wins */
    uint64_t hint;                          /* scanned: RVA of the match in the analysed build (0 = none) */
    const char *note;                       /* where it came from / which builds it is known for */
} shvi_scan_cand;

/* Optional sanity check on a candidate's result; `rd` reads absolute addresses. Non-zero = keep. */
typedef int (*shvi_scan_validate)(void *ctx, uint64_t value, shvi_reader rd, void *rctx);

typedef struct shvi_scan_target {
    const char *name;
    shvi_scan_cand cands[SHVI_SCAN_MAX_CANDS];
    int required;
    shvi_scan_validate validate;
} shvi_scan_target;

enum { SHVI_SCAN_BY_HINT = 1, SHVI_SCAN_BY_ANCHOR, SHVI_SCAN_BY_SCAN };
typedef struct shvi_scan_hit {
    uint64_t value; /* absolute address, or the value for a ReadI32 target */
    int8_t cand;    /* index of the winning candidate */
    uint8_t how;    /* SHVI_SCAN_BY_* */
    uint8_t is_value;
} shvi_scan_hit;

/* Resolves an anchor name that is not a target of the list (e.g. "native:PLAYER_PED_ID"): 1 and *addr when
 * known, 0 when it does not exist, -1 when it is not known YET (it will be after the pass). */
typedef int (*shvi_scan_anchor)(void *ctx, const char *name, uint64_t *addr);
typedef void (*shvi_scan_log)(void *ctx, const char *line);

typedef struct shvi_scan_config {
    uint64_t base;               /* absolute address of RVA 0 */
    shvi_reader rd;              /* absolute reads (hint checks, anchored windows, ops, validators) */
    void *rctx;
    shvi_scan_anchor anchor;     /* optional */
    void *actx;
    void *vctx;                  /* handed to validators */
    shvi_scan_log log;           /* optional, one line per call */
    void *lctx;
    int ignore_hints;            /* behave as on an unknown build (tests) */
} shvi_scan_config;

typedef struct shvi_scanner shvi_scanner;

/* Parse every pattern and index the scanned ones. NULL on out-of-memory. `t` must outlive the scanner. */
shvi_scanner *shvi_scanner_new(const shvi_scan_target *t, int n, const shvi_scan_config *cfg);
void shvi_scanner_free(shvi_scanner *sc);

/* Resolve what needs no pass: hints and anchors. A target whose next candidate needs the pass (a hint
 * miss, a scan without hint, an anchor not known yet) is deferred, keeping candidate order. Returns the
 * number of deferred targets: 0 means no pass is needed. */
int shvi_scanner_resolve_quick(shvi_scanner *sc);
/* The pass visitor (ctx = the scanner): records the raw matches of every scanned candidate. */
void shvi_scanner_visit(void *ctx, const uint8_t *buf, uint64_t have, uint64_t buf0, uint64_t from,
                        uint64_t to);
/* Resolve the deferred targets with the pass results (a scan candidate with no pass has no matches).
 * Returns the number of REQUIRED targets left unresolved. */
int shvi_scanner_resolve_final(shvi_scanner *sc);
/* After a pass: re-resolve every hint-won target from its pass matches and count disagreements (the check
 * that a hint is still unique and still right). Logs each. */
int shvi_scanner_recheck(shvi_scanner *sc);

const shvi_scan_hit *shvi_scanner_find(const shvi_scanner *sc, const char *name); /* NULL = unresolved */
uint64_t shvi_scanner_value(const shvi_scanner *sc, const char *name);           /* 0 = unresolved */
int shvi_scanner_patterns(const shvi_scanner *sc);                                /* scanned patterns */

#ifdef __cplusplus
}
#endif
#endif /* SHVI_PS5_SCAN_H */
