/* Signature resolution for the PS5 loader — see scan.h. Pure C, host-tested (tests/ps5/scan_tests.c). */
#include "scan.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- one pass over text -------------------------------------------------------------------------------- */

uint64_t shvi_scan_walk(shvi_scan_text_reader rd, void *rctx, uint64_t size, uint8_t *scratch, uint64_t chunk,
                        const shvi_scan_visitor *v, int nv) {
    uint64_t pos = 0;
    if (!rd || !scratch || chunk < SHVI_SCAN_PAD || (nv > 0 && !v)) return 0;
    while (pos < size) {
        uint64_t back = pos < SHVI_SCAN_PAD ? pos : SHVI_SCAN_PAD;
        uint64_t body = size - pos < chunk ? size - pos : chunk;
        uint64_t buf0 = pos - back, ahead, have;
        int i;
        for (;;) { /* a failed read is the end of what is readable: halve toward it, then stop */
            ahead = size - pos - body < SHVI_SCAN_PAD ? size - pos - body : SHVI_SCAN_PAD;
            have = back + body + ahead;
            if (rd(rctx, buf0, scratch, have) == 0) break;
            if (body <= SHVI_SCAN_PAD) return pos;
            body /= 2;
        }
        for (i = 0; i < nv; ++i) {
            if (v[i].fn) v[i].fn(v[i].ctx, scratch, have, buf0, back, back + body);
        }
        pos += body;
    }
    return pos;
}

/* ---- scanner state ------------------------------------------------------------------------------------- */

enum { ST_PENDING = 0, ST_DONE, ST_FAILED, ST_DEFERRED };

typedef struct scan_pat {
    uint8_t bytes[SHVI_SIG_MAX];
    uint8_t mask[SHVI_SIG_MAX];
    int len;
    int k;         /* the anchor pair is bytes[k], bytes[k + 1] (both fixed) */
    uint32_t next; /* bucket chain: index + 1, 0 = end */
    uint32_t nraw; /* matches seen in the pass (raw[] keeps the first SHVI_SCAN_MAX_RAW) */
    uint64_t raw[SHVI_SCAN_MAX_RAW];
} scan_pat;

struct shvi_scanner {
    const shvi_scan_target *t;
    int n;
    shvi_scan_config cfg;
    shvi_scan_hit *hit;
    uint8_t *st;
    int *pat_of; /* [target * SHVI_SCAN_MAX_CANDS + cand] -> pat index, -1 = not scanned / unparsable */
    scan_pat *pat;
    int npat;
    uint32_t *head; /* 65536 buckets keyed by the anchor pair (lo | hi << 8): pat index + 1 */
    int passed;     /* a pass has fed the visitor */
};

static void logf_(const shvi_scanner *sc, const char *fmt, ...) {
    char line[256];
    va_list ap;
    if (!sc->cfg.log) return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    sc->cfg.log(sc->cfg.lctx, line);
}

/* Bytes so common in x86-64 code that a pair of them anchors poorly (REX, mov/lea opcodes, ModRM of the
 * usual registers, padding, small immediates). */
static int common_byte(uint8_t b) {
    static const uint8_t common[] = {0x00, 0x01, 0x08, 0x0F, 0x10, 0x18, 0x20, 0x24, 0x41, 0x44, 0x45, 0x48,
                                     0x49, 0x4C, 0x4D, 0x55, 0x5D, 0x74, 0x75, 0x83, 0x85, 0x89, 0x8B, 0x8D,
                                     0x90, 0xC0, 0xC3, 0xC4, 0xC5, 0xCC, 0xE5, 0xE8, 0xE9, 0xEB, 0xF8, 0xFF};
    size_t i;
    for (i = 0; i < sizeof common; ++i) {
        if (common[i] == b) return 1;
    }
    return 0;
}

/* The rarest consecutive fixed pair, or -1 when the pattern has none. */
static int pick_anchor(const uint8_t *bytes, const uint8_t *mask, int len) {
    int k, best = -1, best_score = -1;
    for (k = 0; k + 1 < len; ++k) {
        int score;
        if (!mask[k] || !mask[k + 1]) continue;
        score = !common_byte(bytes[k]) + !common_byte(bytes[k + 1]);
        if (score > best_score) {
            best = k;
            best_score = score;
        }
    }
    return best;
}

static int bytes_match(const uint8_t *at, const uint8_t *bytes, const uint8_t *mask, int len) {
    int j;
    for (j = 0; j < len; ++j) {
        if (mask[j] && at[j] != bytes[j]) return 0;
    }
    return 1;
}

shvi_scanner *shvi_scanner_new(const shvi_scan_target *t, int n, const shvi_scan_config *cfg) {
    shvi_scanner *sc;
    int i, c, npat = 0;
    if (!t || n < 0 || !cfg || !cfg->rd) return NULL;
    sc = calloc(1, sizeof(*sc));
    if (!sc) return NULL;
    sc->t = t;
    sc->n = n;
    sc->cfg = *cfg;
    for (i = 0; i < n; ++i) {
        for (c = 0; c < SHVI_SCAN_MAX_CANDS && t[i].cands[c].pattern; ++c) {
            if (!t[i].cands[c].from) ++npat;
        }
    }
    sc->hit = calloc(n ? (size_t)n : 1, sizeof(*sc->hit));
    sc->st = calloc(n ? (size_t)n : 1, 1);
    sc->pat_of = malloc((size_t)(n ? n : 1) * SHVI_SCAN_MAX_CANDS * sizeof(int));
    sc->pat = calloc(npat ? (size_t)npat : 1, sizeof(*sc->pat));
    sc->head = calloc(65536, sizeof(*sc->head));
    if (!sc->hit || !sc->st || !sc->pat_of || !sc->pat || !sc->head) {
        shvi_scanner_free(sc);
        return NULL;
    }
    for (i = 0; i < n * SHVI_SCAN_MAX_CANDS; ++i) sc->pat_of[i] = -1;
    for (i = 0; i < n; ++i) {
        for (c = 0; c < SHVI_SCAN_MAX_CANDS && t[i].cands[c].pattern; ++c) {
            scan_pat *p;
            uint16_t key;
            if (t[i].cands[c].from) continue;
            p = &sc->pat[sc->npat];
            p->len = shvi_sig_parse(t[i].cands[c].pattern, p->bytes, p->mask, SHVI_SIG_MAX);
            p->k = p->len > 0 ? pick_anchor(p->bytes, p->mask, p->len) : -1;
            if (p->len <= 0 || p->k < 0) {
                logf_(sc, "[%s] candidate %d: unusable pattern (needs two consecutive fixed bytes)", t[i].name, c);
                continue;
            }
            key = (uint16_t)(p->bytes[p->k] | p->bytes[p->k + 1] << 8);
            p->next = sc->head[key];
            sc->head[key] = (uint32_t)sc->npat + 1;
            sc->pat_of[i * SHVI_SCAN_MAX_CANDS + c] = sc->npat;
            ++sc->npat;
        }
    }
    return sc;
}

void shvi_scanner_free(shvi_scanner *sc) {
    if (!sc) return;
    free(sc->hit);
    free(sc->st);
    free(sc->pat_of);
    free(sc->pat);
    free(sc->head);
    free(sc);
}

int shvi_scanner_patterns(const shvi_scanner *sc) { return sc ? sc->npat : 0; }

/* ---- the pass ------------------------------------------------------------------------------------------ */

void shvi_scanner_visit(void *ctx, const uint8_t *buf, uint64_t have, uint64_t buf0, uint64_t from,
                        uint64_t to) {
    shvi_scanner *sc = (shvi_scanner *)ctx;
    uint64_t g;
    if (!sc || !buf) return;
    sc->passed = 1;
    if (!sc->npat) return;
    /* Each match is seen once: at the position of its anchor pair, which exactly one chunk owns. */
    for (g = from; g < to && g + 1 < have; ++g) {
        uint32_t idx = sc->head[buf[g] | (uint32_t)buf[g + 1] << 8];
        while (idx) {
            scan_pat *p = &sc->pat[idx - 1];
            idx = p->next;
            if (g < (uint64_t)p->k) continue;
            {
                uint64_t s = g - (uint64_t)p->k;
                if (s + (uint64_t)p->len > have || !bytes_match(buf + s, p->bytes, p->mask, p->len)) continue;
                if (p->nraw < SHVI_SCAN_MAX_RAW) p->raw[p->nraw] = buf0 + s;
                ++p->nraw;
            }
        }
    }
}

/* ---- resolution ---------------------------------------------------------------------------------------- */

/* Apply `ops` from absolute address `at`. Returns 1 and *out, or 0 when a read fails or the result is 0. */
static int apply_ops(const shvi_scanner *sc, uint64_t at, const shvi_scan_op *ops, uint64_t *out,
                     uint8_t *is_value) {
    uint64_t cur = at;
    int i;
    *is_value = 0;
    for (i = 0; i < SHVI_SCAN_MAX_OPS && ops[i].kind != SHVI_OP_END; ++i) {
        switch (ops[i].kind) {
        case SHVI_OP_ADD:
            cur += (uint64_t)(int64_t)ops[i].value;
            break;
        case SHVI_OP_RIP: {
            int32_t rel;
            if (sc->cfg.rd(sc->cfg.rctx, cur, &rel, 4) != 0) return 0;
            cur = cur + 4 + (uint64_t)(int64_t)ops[i].value + (uint64_t)(int64_t)rel;
            break;
        }
        case SHVI_OP_DEREF:
            if (sc->cfg.rd(sc->cfg.rctx, cur, &cur, 8) != 0) return 0;
            break;
        case SHVI_OP_READ_I32: {
            int32_t v;
            if (sc->cfg.rd(sc->cfg.rctx, cur, &v, 4) != 0) return 0;
            *out = (uint64_t)(int64_t)v;
            *is_value = 1;
            return 1;
        }
        default:
            return 0;
        }
    }
    if (!cur) return 0;
    *out = cur;
    return 1;
}

static int finish(const shvi_scanner *sc, int ti, uint64_t at, const shvi_scan_cand *c, uint64_t *out,
                  uint8_t *is_value) {
    if (!apply_ops(sc, at, c->ops, out, is_value)) return 0;
    if (sc->t[ti].validate && !sc->t[ti].validate(sc->cfg.vctx, *out, sc->cfg.rd, sc->cfg.rctx)) return 0;
    return 1;
}

static int target_index(const shvi_scanner *sc, const char *name) {
    int i;
    for (i = 0; i < sc->n; ++i) {
        if (sc->t[i].name && strcmp(sc->t[i].name, name) == 0) return i;
    }
    return -1;
}

/* Unique survivor of a scanned candidate's pass matches. 1 = *out, 0 = none or ambiguous. */
static int from_pass(const shvi_scanner *sc, int ti, int ci, uint64_t *out, uint8_t *is_value, int quiet) {
    const shvi_scan_cand *c = &sc->t[ti].cands[ci];
    int pi = sc->pat_of[ti * SHVI_SCAN_MAX_CANDS + ci];
    const scan_pat *p;
    uint32_t i, kept, survivors = 0, distinct = 0;
    uint64_t first = 0;
    uint8_t first_iv = 0;
    if (pi < 0) return 0;
    p = &sc->pat[pi];
    kept = p->nraw < SHVI_SCAN_MAX_RAW ? p->nraw : SHVI_SCAN_MAX_RAW;
    for (i = 0; i < kept; ++i) {
        uint64_t v = 0;
        uint8_t iv = 0;
        if (!finish(sc, ti, sc->cfg.base + p->raw[i], c, &v, &iv)) continue;
        if (!survivors++) {
            first = v;
            first_iv = iv;
        } else if (v != first) {
            ++distinct;
        }
    }
    /* Several raw matches that all resolve to the same value are fine (many `lea rcx, [table]` sites). */
    if (survivors && !distinct) {
        if (!quiet) logf_(sc, "[%s] candidate %d matched (%u raw hits)", sc->t[ti].name, ci, p->nraw);
        *out = first;
        *is_value = first_iv;
        return 1;
    }
    if (!quiet)
        logf_(sc, "[%s] candidate %d: %u raw hits, %u valid%s", sc->t[ti].name, ci, p->nraw, survivors,
              survivors ? " but ambiguous -> next" : " -> next");
    return 0;
}

/* 1 resolved, 0 failed (try the next candidate), -1 deferred (needs the pass / an anchor not known yet). */
static int try_cand(shvi_scanner *sc, int ti, int ci, int final) {
    const shvi_scan_cand *c = &sc->t[ti].cands[ci];
    shvi_scan_hit *h = &sc->hit[ti];
    uint64_t v = 0;
    uint8_t iv = 0;

    if (c->from) { /* anchored: search a window after the anchor */
        uint64_t a = 0;
        int ai = target_index(sc, c->from), r;
        uint8_t bytes[SHVI_SIG_MAX], mask[SHVI_SIG_MAX];
        uint8_t win[SHVI_SCAN_MAX_WINDOW + SHVI_SIG_MAX];
        int len;
        uint64_t off;
        if (ai >= 0 && ai < ti) {
            r = sc->st[ai] == ST_DONE ? 1 : sc->st[ai] == ST_DEFERRED && !final ? -1 : 0;
            a = sc->hit[ai].value;
        } else if (ai < 0 && sc->cfg.anchor) {
            r = sc->cfg.anchor(sc->cfg.actx, c->from, &a);
            if (r < 0 && final) r = 0;
        } else {
            r = 0; /* unknown, or a later target of the list: order the list by dependency */
        }
        if (r < 0) return -1;
        if (r == 0 || !a) {
            logf_(sc, "[%s] candidate %d: anchor %s unresolved -> next", sc->t[ti].name, ci, c->from);
            return 0;
        }
        len = shvi_sig_parse(c->pattern, bytes, mask, SHVI_SIG_MAX);
        if (len <= 0 || c->window > SHVI_SCAN_MAX_WINDOW) {
            logf_(sc, "[%s] candidate %d: unusable pattern or window", sc->t[ti].name, ci);
            return 0;
        }
        if (sc->cfg.rd(sc->cfg.rctx, a, win, (size_t)c->window + (size_t)len) != 0) {
            logf_(sc, "[%s] candidate %d: anchor %s window unreadable -> next", sc->t[ti].name, ci, c->from);
            return 0;
        }
        for (off = 0; off <= c->window; ++off) {
            if (!bytes_match(win + off, bytes, mask, len)) continue;
            if (!finish(sc, ti, a + off, c, &v, &iv)) continue; /* e.g. a `call` whose target fails the validator */
            h->value = v;
            h->cand = (int8_t)ci;
            h->how = SHVI_SCAN_BY_ANCHOR;
            h->is_value = iv;
            logf_(sc, "[%s] candidate %d matched at %s+%#llx", sc->t[ti].name, ci, c->from, (unsigned long long)off);
            return 1;
        }
        logf_(sc, "[%s] candidate %d: no match within %#x of %s -> next", sc->t[ti].name, ci, c->window, c->from);
        return 0;
    }

    /* scanned: the hint first, then the pass */
    if (sc->pat_of[ti * SHVI_SCAN_MAX_CANDS + ci] < 0) return 0; /* unusable pattern (logged at creation) */
    if (c->hint && !sc->cfg.ignore_hints) {
        int pi = sc->pat_of[ti * SHVI_SCAN_MAX_CANDS + ci];
        uint8_t at[SHVI_SIG_MAX];
        if (pi >= 0 && sc->cfg.rd(sc->cfg.rctx, sc->cfg.base + c->hint, at, (size_t)sc->pat[pi].len) == 0 &&
            bytes_match(at, sc->pat[pi].bytes, sc->pat[pi].mask, sc->pat[pi].len) &&
            finish(sc, ti, sc->cfg.base + c->hint, c, &v, &iv)) {
            h->value = v;
            h->cand = (int8_t)ci;
            h->how = SHVI_SCAN_BY_HINT;
            h->is_value = iv;
            logf_(sc, "[%s] candidate %d matched at its hint %#llx", sc->t[ti].name, ci, (unsigned long long)c->hint);
            return 1;
        }
        if (!sc->passed) logf_(sc, "[%s] candidate %d: hint %#llx missed", sc->t[ti].name, ci, (unsigned long long)c->hint);
    }
    if (!sc->passed) return final ? 0 : -1;
    if (!from_pass(sc, ti, ci, &v, &iv, 0)) return 0;
    h->value = v;
    h->cand = (int8_t)ci;
    h->how = SHVI_SCAN_BY_SCAN;
    h->is_value = iv;
    return 1;
}

static void resolve_target(shvi_scanner *sc, int ti, int final) {
    int ci;
    for (ci = 0; ci < SHVI_SCAN_MAX_CANDS && sc->t[ti].cands[ci].pattern; ++ci) {
        int r = try_cand(sc, ti, ci, final);
        if (r == 1) {
            sc->st[ti] = ST_DONE;
            return;
        }
        if (r < 0) { /* keep candidate order: a later candidate must not win before this one is decided */
            sc->st[ti] = ST_DEFERRED;
            return;
        }
    }
    sc->st[ti] = ST_FAILED;
    logf_(sc, "[%s] unresolved%s", sc->t[ti].name, sc->t[ti].required ? " (REQUIRED)" : "");
}

int shvi_scanner_resolve_quick(shvi_scanner *sc) {
    int i, deferred = 0;
    if (!sc) return 0;
    for (i = 0; i < sc->n; ++i) {
        if (sc->st[i] == ST_PENDING) resolve_target(sc, i, 0);
        deferred += sc->st[i] == ST_DEFERRED;
    }
    return deferred;
}

int shvi_scanner_resolve_final(shvi_scanner *sc) {
    int i, missing = 0;
    if (!sc) return 0;
    for (i = 0; i < sc->n; ++i) {
        if (sc->st[i] == ST_PENDING || sc->st[i] == ST_DEFERRED) resolve_target(sc, i, 1);
        missing += sc->st[i] != ST_DONE && sc->t[i].required;
    }
    return missing;
}

int shvi_scanner_recheck(shvi_scanner *sc) {
    int i, bad = 0;
    if (!sc || !sc->passed) return 0;
    for (i = 0; i < sc->n; ++i) {
        uint64_t v = 0;
        uint8_t iv = 0;
        if (sc->st[i] != ST_DONE || sc->hit[i].how != SHVI_SCAN_BY_HINT) continue;
        if (!from_pass(sc, i, sc->hit[i].cand, &v, &iv, 1) || v != sc->hit[i].value) {
            ++bad;
            logf_(sc, "[%s] hint result %#llx is not the pass's unique result (%#llx)", sc->t[i].name,
                  (unsigned long long)sc->hit[i].value, (unsigned long long)v);
        }
    }
    return bad;
}

const shvi_scan_hit *shvi_scanner_find(const shvi_scanner *sc, const char *name) {
    int i;
    if (!sc || !name) return NULL;
    i = target_index(sc, name);
    return i >= 0 && sc->st[i] == ST_DONE ? &sc->hit[i] : NULL;
}

uint64_t shvi_scanner_value(const shvi_scanner *sc, const char *name) {
    const shvi_scan_hit *h = shvi_scanner_find(sc, name);
    return h ? h->value : 0;
}
