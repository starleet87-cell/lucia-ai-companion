/* Flip-buffer overlay planning. It turns the game's video-out state into the surface(s) to composite the
 * menu into. The video-out state is raw globals the runtime reads in process. This code is pure,
 * deterministic, and host-tested. The actual draw is runtime/draw.cpp's tiled rasterizer
 * (shvi_ps5_runtime_draw). See docs/superpowers/specs/2026-11-30-ps5-flip-overlay-design.md. */
#ifndef SHVI_PS5_FLIP_H
#define SHVI_PS5_FLIP_H

#include <stdint.h>

#include "runtime.h" /* shvi_ps5_surface, SHVI_PS5_FMT_*, SHVI_PS5_TILE_* */

#ifdef __cplusplus
extern "C" {
#endif

/* Raw video-out state read from the game's globals. payload/profile.c resolves the addresses. The
 * in-process runtime reads them live. buffers[0..count-1] are the registered scan-out buffer VAs. */
typedef struct shvi_ps5_flip_raw {
    uint32_t count;         /* registered buffer count */
    uint32_t current;       /* index of the buffer on screen now (front) */
    uint32_t width, height; /* output dimensions in pixels */
    uint64_t buffers[8];    /* buffer VAs */
} shvi_ps5_flip_raw;

/* Validate `raw` and fill `out` with the surface(s) to composite into. front_only != 0 picks only the
 * current (front) buffer. front_only == 0 picks every registered buffer with a nonzero VA. Returns the
 * number of surfaces written (0..maxOut). Returns 0 when `raw` is invalid: count outside [1,8], width
 * outside [1,7680], height outside [1,4320], or front_only with current >= count or a zero current VA.
 * Each surface is R8G8B8A8, GFX10 SW_64K_R_X tiled, pitch = width rounded up to 128. */
int shvi_ps5_flip_plan(const shvi_ps5_flip_raw* raw, int front_only,
                       shvi_ps5_surface* out, int maxOut);

#ifdef __cplusplus
}
#endif
#endif /* SHVI_PS5_FLIP_H */
