/* Game-profile resolver — see profile.h. Pure C, with no PS5 headers. It is deterministic and host-tested. */
#include "profile.h"

#include <string.h>

/* ---- signature matching -------------------------------------------------------------------------- */

/* hex digit value, or -1 if `c` is not one */
static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int shvi_sig_parse(const char *pat, uint8_t *bytes, uint8_t *mask, int max) {
    if (!pat || !bytes || !mask || max <= 0) return -1;
    int n = 0;
    const char *p = pat;
    while (*p) {
        /* skip separators */
        if (*p == ' ' || *p == '\t') { ++p; continue; }
        if (n >= max) return -1;
        if (*p == '?') {
            bytes[n] = 0;
            mask[n] = 0;
            ++n;
            ++p;
            if (*p == '?') ++p; /* accept "?" or "??" */
            continue;
        }
        int hi = hexval(p[0]);
        if (hi < 0) return -1;
        int lo = hexval(p[1]);
        if (lo < 0) return -1; /* a single hex nibble is malformed. A byte is two nibbles "xx". */
        bytes[n] = (uint8_t)((hi << 4) | lo);
        mask[n] = 0xFF;
        ++n;
        p += 2;
    }
    return n ? n : -1;
}

long shvi_sig_find(const uint8_t *buf, size_t len, const uint8_t *bytes, const uint8_t *mask, int n) {
    if (!buf || !bytes || !mask || n <= 0 || (size_t)n > len) return -1;
    size_t last = len - (size_t)n;
    for (size_t i = 0; i <= last; ++i) {
        int j = 0;
        for (; j < n; ++j) {
            if (mask[j] && buf[i + (size_t)j] != bytes[j]) break;
        }
        if (j == n) return (long)i;
    }
    return -1;
}

long shvi_sig_scan(const uint8_t *buf, size_t len, const char *pat) {
    uint8_t bytes[SHVI_SIG_MAX], mask[SHVI_SIG_MAX];
    int n = shvi_sig_parse(pat, bytes, mask, SHVI_SIG_MAX);
    if (n < 0) return -2;
    return shvi_sig_find(buf, len, bytes, mask, n);
}

/* ---- profile fill -------------------------------------------------------------------------------- */

void shvi_profile_fill(shvi_ps5_game_profile *p, uint64_t game_base) {
    (void)game_base; /* the addresses come from the signature set (resolve.h), not from RVA arithmetic */
    if (!p) return;
    memset(p, 0, sizeof(*p));
    p->abi = SHVI_PS5_PROFILE_ABI;
    p->build = SHVI_PS5_BUILD_SUBSTORY;
}

unsigned shvi_profile_ready(const shvi_ps5_game_profile *p) {
    unsigned f = 0;
    if (!p) return 0;
    if (p->gfx_create_object && p->gfx_set_member && p->gfx_get_member && p->gfx_invoke && p->hud_movie_root)
        f |= SHVI_PROF_DRAW;
    if (p->pad_got_slot && p->native_disable_control) f |= SHVI_PROF_PAD;
    if (p->tick_callsite && p->tick_return) f |= SHVI_PROF_TICK;
    if (p->hud_manager_ptr && (p->hud_help || p->hud_feed || p->hud_big_message)) f |= SHVI_PROF_NOTIFY;
    return f;
}

int shvi_profile_check(const shvi_ps5_game_profile *p, uint32_t expect_build) {
    if (!p || p->abi != SHVI_PS5_PROFILE_ABI) return -1;
    if (p->build && expect_build && p->build != expect_build) return -2;
    return 0;
}

/* ---- call-site decoding ---------------------------------------------------------------------------- */

/* little-endian read of a signed 32-bit displacement */
static int32_t rd_i32(const uint8_t *p) {
    return (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
}

int shvi_profile_find_callsite(uint64_t anchor, uint32_t win, uint64_t expected_callee, shvi_reader rd,
                               void *ctx, uint64_t *out_callsite, uint64_t *out_return,
                               uint64_t *out_callee) {
    if (!rd || win < 5 || !out_callsite || !out_return || !out_callee) return -3;
    /* Read the window in one go into a scratch buffer, in bounded chunks. */
    enum { CHUNK = 256 };
    uint8_t buf[CHUNK + 4]; /* +4 so a call's rel32 near a chunk end is fully available */
    uint32_t pos = 0;
    while (pos + 5 <= win) {
        uint32_t want = win - pos;
        if (want > CHUNK + 4) want = CHUNK + 4;
        if (rd(ctx, anchor + pos, buf, want) != 0) return -1;
        uint32_t scan = want >= 5 ? want - 4 : 0; /* leave room for a full E8+rel32 */
        for (uint32_t i = 0; i < scan; ++i) {
            if (buf[i] != 0xE8) continue;
            uint64_t callsite = anchor + pos + i;
            uint64_t ret = callsite + 5;
            uint64_t callee = ret + (uint64_t)(int64_t)rd_i32(&buf[i + 1]);
            if (expected_callee && callee != expected_callee) continue;
            *out_callsite = callsite;
            *out_return = ret;
            *out_callee = callee;
            return 0;
        }
        if (want < CHUNK + 4) break; /* consumed the tail */
        pos += CHUNK;                /* overlap by 4 so a call spanning the boundary is not missed */
    }
    return -2;
}

/* ---- control page -------------------------------------------------------------------------------- */

void shvi_control_page_init(shvi_ps5_control_page *cp, uint64_t image_base, uint64_t runtime_start,
                            uint64_t runtime_frame, uint64_t runtime_pad, uint64_t runtime_draw_scaleform,
                            uint64_t game_base) {
    if (!cp) return;
    memset(cp, 0, sizeof(*cp));
    cp->magic = SHVI_PS5_CTRL_MAGIC;
    cp->image_base = image_base;
    cp->runtime_start = runtime_start;
    cp->runtime_frame = runtime_frame;
    cp->runtime_pad = runtime_pad;
    cp->runtime_draw_scaleform = runtime_draw_scaleform;
    cp->game_base = game_base;
    shvi_profile_fill(&cp->profile, game_base);
}
