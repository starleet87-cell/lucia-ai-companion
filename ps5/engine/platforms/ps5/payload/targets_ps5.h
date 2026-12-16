/* ScriptHook VI PS5 — the signature set for GTA VI on PS5 (the counterpart of the Xbox XboxTargets() in
 * src/games/gta6/gta6_profile.cpp; same target names where the two share a target).
 *
 * Every profile field the runtime uses resolves from the game's bytes, with no address table:
 *   - native handlers and code reached from one: a "native:NAME" anchor (the handler the loader bound by
 *     its embedded id) plus a pattern in a window after it;
 *   - everything else: a pattern that is unique in text. Its `hint` (the analysed build's RVA of the match,
 *     the SHVI_PS5_RVA_* macros of runtime/game_profile.h for function starts) is only the fast path.
 * tests/ps5/resolve_tests.cpp proves, against game_prospero_master.elf, that every target resolves to the
 * analysed build's value with every hint ignored, so a new build costs one pass over text, not a new table.
 *
 * Order matters: a candidate anchored on another target must come after it.
 */
#ifndef SHVI_PS5_TARGETS_H
#define SHVI_PS5_TARGETS_H

#include "../runtime/game_profile.h"
#include "scan.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const shvi_scan_target shvi_ps5_targets[];
extern const int shvi_ps5_target_count;

/* What the validators need (shvi_scan_config.vctx / shvi_resolve_io.vctx). All optional: 0 = unknown. */
typedef struct shvi_ps5_target_ctx {
    uint64_t base;           /* game_base */
    uint64_t text_limit;     /* how far text may reach (RVA) */
    uint64_t pad_read_state; /* scePadReadState in libScePad: the bound value of its GOT slot */
} shvi_ps5_target_ctx;

/* Write the resolved targets into the profile fields they own (0 when unresolved: that path stays off).
 * Fields the set does not own (hud_movie_root, txd_store, flip_hook_slot, hud_*, native_play_sound) are
 * left as they are. */
void shvi_ps5_targets_apply(const shvi_scanner *sc, shvi_ps5_game_profile *p);

#ifdef __cplusplus
}
#endif
#endif /* SHVI_PS5_TARGETS_H */
