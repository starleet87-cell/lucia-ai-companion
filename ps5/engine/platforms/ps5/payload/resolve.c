/* Resolve the running game build — see resolve.h. Pure C, host-tested. */
#include "resolve.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the pass must carry the sweep's lookback/lookahead (a C89-style static assert: MSVC builds this too) */
typedef char shvi_resolve_pad_check[(SHVI_SCAN_PAD >= SHVI_VI_SWEEP_PAD) ? 1 : -1];

typedef struct ctx {
    const shvi_resolve_io *io;
    const shvi_ps5_native_row *rows;
    uint32_t n;
    uint8_t *state;
    uint32_t *off;
    int sweep_pending; /* natives the hints missed will be bound after the pass */
    shvi_vi_handler_loc *locs;
    uint64_t nlocs, cap;
    int oom;
} ctx;

static void logf_(const ctx *c, const char *fmt, ...) {
    char line[256];
    va_list ap;
    if (!c->io->log) return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    c->io->log(c->io->lctx, line);
}

/* Does the handler at text offset `o` embed `want`? Two small reads: the guard window, then the cold block
 * its js reaches (shvi_vi_handler_guard / shvi_vi_movabs_imm). */
static int handler_has_id(const ctx *c, uint64_t o, uint64_t want) {
    uint8_t win[SHVI_VI_GUARD_WINDOW + 18];
    uint8_t idw[SHVI_VI_ID_WINDOW + 10];
    int64_t t = 0;
    uint64_t id = 0, fn = c->io->base + o;
    return o != 0 && o < c->io->text_limit && c->io->rd(c->io->rctx, fn, win, sizeof win) == 0 &&
           shvi_vi_handler_guard(win, sizeof win, &t) &&
           c->io->rd(c->io->rctx, (uint64_t)((int64_t)fn + t), idw, sizeof idw) == 0 &&
           shvi_vi_movabs_imm(idw, sizeof idw, &id) && id == want;
}

/* "native:NAME" -> the handler bound for NAME's row. */
static int native_anchor(void *p, const char *name, uint64_t *addr) {
    const ctx *c = (const ctx *)p;
    uint32_t h, lo = 0, hi;
    if (strncmp(name, "native:", 7) != 0) return 0;
    h = shvi_vi_name_hash32(name + 7);
    hi = c->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (c->rows[mid].hash < h) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= c->n || c->rows[lo].hash != h) return 0;
    if (c->state[lo] == SHVI_NATIVE_BOUND && c->off[lo]) {
        *addr = c->io->base + c->off[lo];
        return 1;
    }
    return c->sweep_pending ? -1 : 0;
}

/* ---- the pass: sweep visitor ---- */

static int text_read(void *p, uint64_t o, void *buf, uint64_t n) {
    const ctx *c = (const ctx *)p;
    return c->io->rd(c->io->rctx, c->io->base + o, buf, (size_t)n);
}

static void loc_sink(void *p, uint64_t id, uint64_t o) {
    ctx *c = (ctx *)p;
    if (c->nlocs == c->cap) {
        uint64_t cap = c->cap ? c->cap * 2 : 8192;
        shvi_vi_handler_loc *v = realloc(c->locs, (size_t)cap * sizeof(*v));
        if (!v) {
            c->oom = 1;
            return;
        }
        c->locs = v;
        c->cap = cap;
    }
    c->locs[c->nlocs].id = id;
    c->locs[c->nlocs].off = o;
    ++c->nlocs;
}

typedef struct sweep_visit_ctx {
    ctx *c;
    long handlers;
} sweep_visit_ctx;

static void sweep_visit(void *p, const uint8_t *buf, uint64_t have, uint64_t buf0, uint64_t from, uint64_t to) {
    sweep_visit_ctx *s = (sweep_visit_ctx *)p;
    long r = shvi_vi_sweep_chunk(buf, have, buf0, from, to, s->c->io->text_limit, text_read, s->c, loc_sink, s->c);
    if (r > 0) s->handlers += r;
}

shvi_scanner *shvi_resolve_game(const shvi_ps5_native_row *rows, uint32_t n, uint8_t *state, uint32_t *off,
                                const shvi_scan_target *targets, int ntargets, const shvi_resolve_io *io,
                                shvi_resolve_stats *st) {
    shvi_resolve_stats local;
    ctx c;
    shvi_scanner *sc;
    shvi_scan_config cfg;
    uint32_t i, missed = 0;
    int deferred;
    if (!st) st = &local;
    memset(st, 0, sizeof(*st));
    if (!io || !io->rd || (n && (!rows || !state || !off))) return NULL;
    memset(&c, 0, sizeof c);
    c.io = io;
    c.rows = rows;
    c.n = n;
    c.state = state;
    c.off = off;

    /* 1. natives by hint */
    for (i = 0; i < n; ++i) {
        if (!io->ignore_hints && handler_has_id(&c, rows[i].rva, rows[i].id)) {
            off[i] = rows[i].rva;
            state[i] = SHVI_NATIVE_BOUND;
            ++st->by_hint;
        } else {
            off[i] = 0;
            state[i] = SHVI_NATIVE_REFUSED;
            ++missed;
        }
    }
    c.sweep_pending = missed > 0;

    /* 2. targets by hint / anchor */
    memset(&cfg, 0, sizeof cfg);
    cfg.base = io->base;
    cfg.rd = io->rd;
    cfg.rctx = io->rctx;
    cfg.anchor = native_anchor;
    cfg.actx = &c;
    cfg.log = io->log;
    cfg.lctx = io->lctx;
    cfg.ignore_hints = io->ignore_hints;
    cfg.vctx = io->vctx;
    sc = shvi_scanner_new(targets, ntargets, &cfg);
    if (!sc) {
        logf_(&c, "scanner: out of memory; targets unresolved");
        c.sweep_pending = 0;
    }
    deferred = sc ? shvi_scanner_resolve_quick(sc) : 0;
    st->targets_deferred = deferred;

    /* 3. one pass for whatever is still open */
    if (missed || deferred || io->force_pass) {
        uint64_t chunk = io->chunk ? io->chunk : (1u << 20);
        uint8_t *scratch = malloc((size_t)(chunk + 2 * SHVI_SCAN_PAD));
        sweep_visit_ctx sv = {&c, 0};
        shvi_scan_visitor v[2];
        int nv = 0;
        if (missed || io->force_pass) {
            v[nv].fn = sweep_visit;
            v[nv].ctx = &sv;
            ++nv;
        }
        if (sc && (deferred || io->force_pass)) {
            v[nv].fn = shvi_scanner_visit;
            v[nv].ctx = sc;
            ++nv;
        }
        if (!scratch) {
            logf_(&c, "pass: out of memory; %u natives and %d targets stay open", missed, deferred);
        } else {
            st->covered = shvi_scan_walk(text_read, &c, io->text_limit, scratch, chunk, v, nv);
            st->walked = 1;
            st->handlers = sv.handlers;
            free(scratch);
            logf_(&c, "pass: %#llx bytes of text, %ld native handlers, %d patterns%s", (unsigned long long)st->covered,
                  sv.handlers, sc ? shvi_scanner_patterns(sc) : 0, c.oom ? " (out of memory: partial)" : "");
        }
    }

    /* 4. natives from the sweep, then the deferred targets (whose native anchors are now bound) */
    if (st->walked && !c.oom && c.nlocs) {
        shvi_vi_locs_sort(c.locs, c.nlocs);
        for (i = 0; i < n; ++i) {
            uint64_t o = 0;
            int r = shvi_vi_locs_find(c.locs, c.nlocs, rows[i].id, &o);
            if (state[i] == SHVI_NATIVE_BOUND) {
                if (r != 1 || o != off[i]) {
                    if (++st->disagree <= 8)
                        logf_(&c, "native %016llx: hint %#x, sweep %#llx (r %d)", (unsigned long long)rows[i].id,
                              rows[i].rva, (unsigned long long)o, r);
                }
                continue; /* a verified hint stays bound */
            }
            if (r == 1 && o && o < 0xFFFFFFFFull) {
                off[i] = (uint32_t)o;
                state[i] = SHVI_NATIVE_BOUND;
                ++st->by_sweep;
            } else if (r < 0) {
                ++st->ambiguous;
            } else if (++st->absent <= 8) {
                logf_(&c, "native %016llx (hint %#x) not found in text; refused", (unsigned long long)rows[i].id,
                      rows[i].rva);
            }
        }
    } else {
        st->absent = missed; /* no sweep result: every row the hints missed stays refused */
    }
    c.sweep_pending = 0;
    if (sc) {
        st->targets_missing = shvi_scanner_resolve_final(sc);
        if (io->force_pass && st->walked) st->disagree += (uint32_t)shvi_scanner_recheck(sc);
    }
    free(c.locs);
    return sc;
}
