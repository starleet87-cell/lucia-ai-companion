/* Pure process-selection policy for the injector. It has no PS5 dependencies.
 * So it compiles both into the PS5 payload (via proc.c) and into the host unit
 * tests (tests/test_proc.c). Keep it that way: no sysctl, no kinfo_proc, and no
 * libc beyond <string.h>. */
#include "proc.h"

#include <string.h>

/* One selection pass over a single field (0 = title, 1 = comm, 2 = tdname).
 * Returns the unique matching pid, or -1 if none matched. If two DISTINCT pids
 * match, it sets *ambiguous to 1 and returns -1. */
static pid_t
select_by_field(const shvi_proc_ent *ents, size_t n, const char *name,
                pid_t self_pid, int field, int *ambiguous) {
    pid_t found = -1;
    for (size_t i = 0; i < n; i++) {
        const shvi_proc_ent *e = &ents[i];
        if (e->pid == self_pid) {
            continue;
        }
        const char *v = field == 0 ? e->title : field == 1 ? e->comm : e->tdname;
        if (v[0] == '\0' || strcmp(v, name) != 0) {
            continue;
        }
        if (found == -1) {
            found = e->pid;       /* first match */
        } else if (e->pid != found) {
            *ambiguous = 1;       /* a second, distinct match: unsafe to guess */
            return -1;
        }
    }
    return found;
}

pid_t shvi_select_game_pid(const shvi_proc_ent *ents, size_t n,
                           const char *name, pid_t self_pid,
                           int *ambiguous) {
    *ambiguous = 0;

    /* Try the fields strongest-first. The app title id is unique to the game.
     * comm is the executable name. tdname is only a fallback, because on
     * hardware unrelated system processes (e.g. SceMediaCoreServer) borrow the
     * game's "eboot.bin" main-thread name. The first field that matches anyone
     * decides. If that match is itself ambiguous, refuse. Do not fall through
     * to a weaker, wronger guess. */
    for (int field = 0; field <= 2; field++) {
        int amb = 0;
        pid_t pid = select_by_field(ents, n, name, self_pid, field, &amb);
        if (amb) {
            *ambiguous = 1;
            return -1;
        }
        if (pid != -1) {
            return pid;
        }
    }
    return -1;
}
