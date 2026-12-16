/* ScriptHook VI PS5 loader (shvi_loader.elf): the payload sent to the console's ELF loader.
 *
 * Milestone 1 does these steps. It finds the running GTA VI process. It makes the
 * process write a line to /data/shvi/hello.log from inside its own address space.
 * It reports the pid and the fd by an on-screen notification and the kernel log.
 * It also lists the mod images in /data/shvi/mods/ (<mod>.elf, built by
 * shvi_add_mod for ps5). The next milestone maps them into the game (W^X code
 * mapping). For now it reports them. It does not start them. Send a mod image to
 * the ELF loader on its own for a dry run outside the game. Use story mode and
 * offline only.
 *
 * Usage (argv from the ELF loader): the optional argv[1] overrides the process
 * name to match (default "eboot.bin").
 */
#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include <ps5/klog.h>
#include <ps5/kernel.h>

#include "proc.h"
#include "inject.h"
#include "elfmap.h"
#include "dynsym.h"
#include "imgmap.h"
#include "hooks.h"
#include "notify.h"
#include "profile.h"
#include "target.h"
#include "detour.h"

#define LOG_DIR  "/data/shvi"
#define LOG_PATH LOG_DIR "/hello.log"
#define MODS_DIR LOG_DIR "/mods"
#define PREFLIGHT_PATH LOG_DIR "/preflight.txt"

/* Counts the <name>.elf files in MODS_DIR. Writes their names to out, comma separated. */
static int
list_mods(char *out, size_t n) {
    int count = 0;
    size_t used = 0;
    DIR *d = opendir(MODS_DIR);
    if (n) out[0] = 0;
    if (!d) return 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        size_t len = strlen(e->d_name);
        if (len < 5 || strcmp(e->d_name + len - 4, ".elf") != 0) continue;
        ++count;
        if (used + len + 2 < n) {
            if (used) out[used++] = ',';
            memcpy(out + used, e->d_name, len);
            used += len;
            out[used] = 0;
        }
    }
    closedir(d);
    return count;
}

/* Writes the path of the first <name>.elf in MODS_DIR into `out`. Returns 1 if it found one. */
static int
first_mod_path(char *out, size_t n) {
    DIR *d = opendir(MODS_DIR);
    if (!d) {
        return 0;
    }
    int found = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        size_t len = strlen(e->d_name);
        if (len < 5 || strcmp(e->d_name + len - 4, ".elf") != 0) {
            continue;
        }
        snprintf(out, n, "%s/%s", MODS_DIR, e->d_name);
        found = 1;
        break;
    }
    closedir(d);
    return found;
}

/* Reads a whole file into a malloc'd buffer. Returns the buffer and sets *len. The caller frees the buffer. Returns NULL on failure. */
static uint8_t *
read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (rd != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *len = (size_t)sz;
    return buf;
}

/* Read-only import preflight. It parses the first mod image. It proves that every undefined import the
 * image references resolves against the game's loaded modules. It does NOT map anything. It does NOT run
 * any code. It writes the full list to PREFLIGHT_PATH (each import's resolved address or UNRESOLVED). The
 * user reads the list over FTP. The loader has fs access there, but the game does not. Returns 0 if all
 * imports resolve. */
static int
run_preflight(pid_t pid) {
    char modpath[256];
    if (!first_mod_path(modpath, sizeof(modpath))) {
        shvi_notify("shvi: preflight: no mod image in %s", MODS_DIR);
        return 2;
    }

    size_t len = 0;
    uint8_t *elf = read_file(modpath, &len);
    if (!elf) {
        shvi_notify("shvi: preflight: cannot read %s", modpath);
        return 3;
    }

    shvi_elf_image img;
    int pr = shvi_elf_parse(elf, len, &img);
    if (pr != 0) {
        shvi_notify("shvi: preflight: %s is not a mappable mod image (parse %d)", modpath, pr);
        free(elf);
        return 4;
    }

    /* Walk the relocations. Collect each DISTINCT undefined import with its weak flag. A WEAK undefined
     * symbol can resolve to 0 (e.g. the optional shvi_plugin_unload callback). So the code reports it,
     * but it never counts as a blocking failure. Only a non-weak unresolved import blocks the mapping. */
    enum { MAXIMP = 256 };
    static const char *names[MAXIMP];
    static int weak[MAXIMP];
    int nimp = 0;
    int total = shvi_elf_reloc_count(&img);
    for (int i = 0; i < total; i++) {
        shvi_elf_reloc r;
        if (shvi_elf_reloc_at(&img, elf, i, &r) != 0 || !r.name) {
            continue;
        }
        int seen = 0;
        for (int k = 0; k < nimp; k++) {
            if (strcmp(names[k], r.name) == 0) {
                seen = 1;
                break;
            }
        }
        if (seen || nimp >= MAXIMP) {
            continue;
        }
        names[nimp] = r.name;
        weak[nimp] = r.weak;
        ++nimp;
    }

    FILE *rep = fopen(PREFLIGHT_PATH, "w");
    if (rep) {
        fprintf(rep, "preflight for %s\n%d distinct imports\n\n", modpath, nimp);
    }

    int unresolved = 0;   /* blocking (non-weak) only */
    int weak_missing = 0; /* weak + unresolved: optional, resolves to 0 */
    for (int i = 0; i < nimp; i++) {
        intptr_t a = shvi_dlsym_game(pid, names[i]);
        const char *tag;
        if (a) {
            tag = "OK  ";
        } else if (weak[i]) {
            tag = "WEAK";
            ++weak_missing;
        } else {
            tag = "UNRESOLVED";
            ++unresolved;
            klog_printf("shvi: preflight UNRESOLVED %s\n", names[i]);
        }
        if (rep) {
            if (a) {
                fprintf(rep, "  OK          %p  %s\n", (void *)a, names[i]);
            } else {
                fprintf(rep, "  %-10s            %s\n", tag, names[i]);
            }
        }
    }
    if (rep) {
        fprintf(rep, "\n%d imports, %d blocking unresolved, %d weak-optional (->0)\n",
                nimp, unresolved, weak_missing);
        fclose(rep);
    }
    free(elf);

    shvi_notify("shvi: preflight %d imports, %d unresolved, %d weak-optional (%s)", nimp, unresolved,
           weak_missing, unresolved ? "STOP, see preflight.txt" : "clean");
    return unresolved ? 5 : 0;
}

/* Map the first mod image into the game. Run its C++ static constructors (DT_INIT_ARRAY). Then call
 * shvi_ps5_runtime_start from inside the game. The image stays resident, and we detach. The runtime's own
 * klog banner proves its code ran inside GTA VI.
 *
 * With `install_hooks`, the code installs the in-game hooks after the runtime has started (the pad GOT
 * swap, the tick call-site detour) and the control page (platforms/ps5/payload/hooks.c). The game then
 * drives the mapped runtime instead of leaving it idle. The install happens AFTER the start call and the
 * detach. So the host exists before any thunk can fire. So the install's own attach does not nest inside
 * ours. */
static int
run_map_image(pid_t pid, int install_hooks) {
    char modpath[256];
    if (!first_mod_path(modpath, sizeof(modpath))) {
        shvi_notify("shvi: map-image: no mod image in %s", MODS_DIR);
        return 2;
    }
    size_t len = 0;
    uint8_t *elf = read_file(modpath, &len);
    if (!elf) {
        shvi_notify("shvi: map-image: cannot read %s", modpath);
        return 3;
    }
    shvi_elf_image img;
    if (shvi_elf_parse(elf, len, &img) != 0) {
        shvi_notify("shvi: map-image: %s is not a mappable image", modpath);
        free(elf);
        return 4;
    }

    shvi_mapped_image m;
    int rc = shvi_map_image(pid, elf, len, &m);
    if (rc != 0) {
        shvi_notify("shvi: map-image failed (rc %d, %d unresolved)", rc, m.nunresolved);
        free(elf);
        return 5;
    }

    uintptr_t start = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_start");
    if (!start) {
        shvi_notify("shvi: mapped at %#lx but no shvi_ps5_runtime_start export", (unsigned long)m.base);
        free(elf);
        return 6;
    }

    /* Run constructors + the runtime entry on one borrowed thread. */
    remote_ctx c;
    if (remote_begin(&c, pid)) {
        remote_end(&c);
        shvi_notify("shvi: map-image: attach for start failed");
        free(elf);
        return 7;
    }
    /* The constructors and shvi_ps5_runtime_start (host init, plugin load, the mod's setup) need far more
     * stack than the few KiB of scratch below the borrowed thread's saved rsp. The borrowed thread does
     * NOT have megabytes of spare stack below the capture point. Hardware proved this (2026-11-30): the
     * call at c.scratch - 0x20000 faulted on the first constructor's opening `push %rbp` (sig 11, rip at
     * the push, rsp == c.scratch - 0x20000, that is past the mapped stack). So give the call its own
     * mmap'd 256 KiB stack. GTA VI has only ~3-4 MiB of mmap budget free. So the code unmaps this stack
     * once the synchronous call returns. It also unmaps the image if the run failed. */
    const size_t kCallStack = 256u << 10;
    int sok = 0;
    int64_t stk = remote_mmap(&c, kCallStack, PROT_READ | PROT_WRITE, &sok);
    if (!sok) {
        remote_munmap(&c, (int64_t)m.base, m.span);
        remote_end(&c);
        shvi_notify("shvi: map-image: no stack for the start call");
        free(elf);
        return 8;
    }
    c.stack_top = (intptr_t)(stk + (int64_t)kCallStack - 64);

    /* This path never runs the ELF entry point (_start) that would initialize the SDK CRT's libc
     * dispatch. So bootstrap it here (seed ptr_syscall and the .bss libc dispatch pointers). Without this,
     * the first libc call inside a constructor or runtime_start faults through a null .bss pointer. */
    int crc = shvi_image_crt_init(pid, &m, elf, len, &c);
    if (crc != 0) {
        c.stack_top = 0; /* unmap off the scratch stack, not the call stack being freed (see below) */
        remote_munmap(&c, (int64_t)m.base, m.span);
        remote_munmap(&c, stk, kCallStack);
        remote_end(&c);
        shvi_notify("shvi: map-image: CRT libc bootstrap failed (%d)", crc);
        free(elf);
        return 9;
    }

    int irc = shvi_image_run_init(&c, &m, &img);
    int64_t rc_start = -1;
    int start_ok = 0;
    if (irc == 0) {
        /* A zeroed shvi_ps5_runtime_config (NULL paths keep the defaults, to_stdout = 0). It is staged at
         * c.scratch (the borrowed thread's own scratch), independent of the mmap'd call stack above. */
        uint8_t cfg[32];
        memset(cfg, 0, sizeof(cfg));
        if (!shvi_copyin(pid, cfg, (intptr_t)c.scratch, sizeof(cfg))) {
            rc_start = remote_call(&c, (intptr_t)start, (uint64_t)c.scratch, 0, 0, 0, 0, 0, &start_ok);
            if (!start_ok) {
                rc_start = -999;
            }
        }
    }

    /* The synchronous call has returned. So nothing references the call stack any more. Reclaim its
     * 256 KiB. Keep the image resident only when the runtime actually started. Otherwise unmap the whole
     * span (we are still attached). Then a failed run does not leak ~1 MiB of the game's scarce mmap
     * budget. Repeated debug sends would otherwise exhaust it, and even the image mmap would start to
     * fail.
     *
     * Run these munmaps on the borrowed thread's OWN scratch stack, not the mmap'd call stack. If munmap
     * frees stk while a remote_call uses it as its stack, the call faults on the callee's return (the call
     * pushes the int3 trampoline onto stk, and munmap then frees it). The image munmap after it would
     * never run, and the image would leak. A cleared stack_top makes remote_call fall back to
     * c.scratch - 0x200. */
    c.stack_top = 0;
    if (!start_ok) {
        remote_munmap(&c, (int64_t)m.base, m.span);
    }
    remote_munmap(&c, stk, kCallStack);
    remote_end(&c);

    /* Install the in-game hooks now that the runtime is up and we have detached (hooks.c re-attaches for
     * its own control-page mmap). Only when the runtime actually started; a failed start left nothing to
     * drive. */
    shvi_hooks_state hk;
    int hrc = 0;
    memset(&hk, 0, sizeof(hk));
    if (install_hooks && start_ok) {
        hrc = shvi_hooks_install(pid, &m, &img, elf, len, &hk);
    }
    free(elf);

    if (install_hooks) {
        shvi_notify("shvi: mapped %#lx, start -> %lld, %s; hooks rc %d, PAD %s TICK %s, ctrl@%#llx",
               (unsigned long)m.base, (long long)rc_start, start_ok ? "RESIDENT" : "unmapped",
               hrc, (hk.installed & SHVI_PROF_PAD) ? "on" : "off", hk.tick_hooked ? "on" : "off",
               (unsigned long long)hk.ctrl_addr);
    } else {
        shvi_notify("shvi: image mapped at %#lx, init %d, runtime_start -> %lld, %s (game alive?)",
               (unsigned long)m.base, irc, (long long)rc_start,
               start_ok ? "RESIDENT" : "unmapped (failed)");
    }
    /* 10 means the constructors or runtime_start faulted on the borrowed thread. The image was unmapped,
     * so a retry is clean. The fault is intermittent. During an early cutscene, the hijacked game thread's
     * state can make the first init_array call fault on its opening instruction, while an immediate re-map
     * runs through. So the dispatch retries on 10. Any other non-zero is a hard error that a retry does
     * not fix. */
    return start_ok ? 0 : 10;
}

/* Map and (optionally) hook. Retry the borrowed-thread start a few times if it faults (code 10). Each
 * run_map_image attempt cleans up its own mapping on failure. So a retry starts from a clean slate. */
static int
run_map_image_retry(pid_t pid, int install_hooks) {
    int rc = 10;
    for (int attempt = 1; attempt <= 3 && rc == 10; ++attempt) {
        if (attempt > 1) {
            shvi_notify("shvi: start faulted on the borrowed thread; retry %d/3", attempt);
        }
        rc = run_map_image(pid, install_hooks);
    }
    return rc;
}

/* Read-only reconnaissance for the tick trampoline. It answers two questions. Where does the kernel place
 * a hinted page relative to the game's low call-site? What does the address space look like? It maps
 * nothing resident. It calls no game code. It only attaches, mmaps scratch pages (freed at once), and
 * reads single bytes. So it is safe to run many times against a live game, even an already-injected one,
 * and it leaves no state behind. */
static int
run_probe_tramp(pid_t pid) {
    const uint64_t PAGE = 0x4000ull;
    const uint64_t REACH = 0x78000000ull;
    uint64_t base = shvi_game_base(pid);
    if (!base) {
        shvi_notify("shvi: probe: no game base");
        return 1;
    }
    uint64_t callsite = base + SHVI_PS5_RVA_TICK_ANCHOR + 0x2B; /* the resolved tick call-site */
    klog_printf("shvi: probe: game_base %#llx, tick callsite %#llx\n",
                (unsigned long long)base, (unsigned long long)callsite);

    /* 1) Layout and copyout-reliability sweep. Can a 1-byte kernel read tell mapped from unmapped? */
    static const uint64_t marks[] = {
        0x10000ull, 0x400000ull, 0x4000000ull, 0x10000000ull, 0x40000000ull, 0x80000000ull,
        0x100000000ull, 0x180000000ull, 0x200000000ull, 0x200100000ull, 0x208000000ull, 0x400000000ull,
    };
    for (size_t i = 0; i < sizeof(marks) / sizeof(marks[0]); ++i) {
        uint8_t b = 0;
        int rc = shvi_copyout(pid, (intptr_t)marks[i], &b, 1);
        klog_printf("shvi: probe: read %#llx -> %s\n", (unsigned long long)marks[i],
                    rc ? "UNMAPPED" : "mapped");
    }

    /* 2) Hint sweep. Ask the kernel for a free page at or above each hint. Log where it lands. */
    const uint64_t below2 = callsite > 0x40000000ull ? (callsite - 0x40000000ull) & ~(PAGE - 1) : PAGE;
    const uint64_t below1 = callsite > 0x04000000ull ? (callsite - 0x04000000ull) & ~(PAGE - 1) : PAGE;
    uint64_t hints[] = {
        below2, below1, (callsite + 0x01000000ull) & ~(PAGE - 1),
        0x10000000ull, 0x30000000ull, 0x50000000ull, 0x70000000ull, 0x100000000ull,
    };
    for (size_t i = 0; i < sizeof(hints) / sizeof(hints[0]); ++i) {
        remote_ctx c;
        if (remote_begin(&c, pid)) {
            remote_end(&c);
            continue;
        }
        int ok = 0;
        int64_t got = remote_mmap_hint(&c, (int64_t)hints[i], PAGE, PROT_READ | PROT_WRITE, &ok);
        if (ok) {
            uint64_t d = (uint64_t)got > callsite ? (uint64_t)got - callsite : callsite - (uint64_t)got;
            klog_printf("shvi: probe: hint %#llx -> %#llx (dist %#llx, %s)\n", (unsigned long long)hints[i],
                        (unsigned long long)got, (unsigned long long)d, d < REACH ? "IN RANGE" : "too far");
            remote_munmap(&c, got, PAGE);
        } else {
            klog_printf("shvi: probe: hint %#llx -> mmap failed\n", (unsigned long long)hints[i]);
        }
        remote_end(&c);
    }
    shvi_notify("shvi: probe-tramp done (see klog)");
    return 0;
}

/* lucia mod: memory experiment. /data/shvi/memprobe_cmd.txt holds "measure", "take <KB>" or "free". It
 * reports the game's free flexible memory before and after to /data/shvi/memprobe.txt (appended). "take"
 * maps that much anonymous RW memory in the game and keeps it (address in memprobe_state.txt); "free"
 * unmaps what an earlier take kept. It runs no game code besides mmap/munmap and the size query. */
static uint64_t
memprobe_avail(remote_ctx *c, intptr_t fn) {
    uint64_t v = 0, zero = 0;
    int ok = 0;
    if (!fn || shvi_copyin(c->pid, &zero, c->scratch, 8)) return 0;
    remote_call(c, fn, (uint64_t)c->scratch, 0, 0, 0, 0, 0, &ok);
    shvi_copyout(c->pid, c->scratch, &v, 8);
    return v;
}
/* ---- no-ptrace image loader (code-cave remote-call driven) ------------------------------------- *
 * The caverun/caveload cave stub exposes a remote-call primitive: write fn_args[0..5] + cmd_handler, bump
 * cmd_seq, and the stub runs that call on a game script thread once (at the clean script_call boundary),
 * storing rax in fn_ret. cavefn_call drives one such call and waits for it. This replaces the ptrace
 * remote_call / remote_mmap engine, so the runtime image loads with NO ptrace (which froze the menu). */
typedef struct { uint64_t cmd_seq, last_seq, cmd_handler, fn_args, fn_ret; } cave_rc;

static int64_t
cavefn_call(pid_t pid, const cave_rc *L, uint64_t fn,
            uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, int *ok) {
    uint64_t a[6] = { a0, a1, a2, a3, a4, a5 };
    uint32_t seq = 0;
    *ok = 0;
    if (shvi_target_write(pid, L->fn_args, a, sizeof a)) return -1;
    if (shvi_target_write(pid, L->cmd_handler, &fn, 8)) return -1;
    if (shvi_target_read(pid, L->cmd_seq, &seq, 4)) return -1;
    seq++;
    if (shvi_target_write(pid, L->cmd_seq, &seq, 4)) return -1; /* arm: the stub fires once next frame */
    for (int i = 0; i < 300; ++i) {          /* wait up to ~3 s for the stub to run the call */
        uint32_t ls = 0;
        if (!shvi_target_read(pid, L->last_seq, &ls, 4) && ls == seq) { *ok = 1; break; }
        usleep(10000);
    }
    uint64_t ret = 0;
    shvi_target_read(pid, L->fn_ret, &ret, 8);
    return (int64_t)ret;
}

/* Map the mod image into the game with the cavefn remote-call primitive instead of ptrace. Mirrors
 * imgmap.c shvi_map_image: cavefn mmap the span, kernel-copyin each segment + the relocations, then flip
 * protections -- kernel_mprotect for the exec segment (the no-split byte poke) and a real mprotect
 * syscall driven through cavefn for the data segments (so the vm_map entry splits and the exec R-X is not
 * overwritten). Returns 0, sets *out. */
#define CAVE_RP(...) do { if (*repat < repcap) *repat += (size_t)snprintf(rep + *repat, repcap - *repat, __VA_ARGS__); } while (0)
static int
cave_map_image(pid_t pid, const cave_rc *L, uint64_t mmap_fn, uint64_t mprotect_fn,
               const uint8_t *elf, size_t len, shvi_elf_image *img, shvi_mapped_image *out,
               char *rep, size_t repcap, size_t *repat) {
    memset(out, 0, sizeof(*out));
    if (shvi_elf_parse(elf, len, img) != 0) { CAVE_RP("map: elf parse failed\n"); return -2; }
    int ok = 0;
    int64_t base = cavefn_call(pid, L, mmap_fn, 0, img->span, PROT_READ | PROT_WRITE,
                               0x1002 /* MAP_ANON|MAP_PRIVATE */, (uint64_t)-1, 0, &ok);
    if (!ok || base <= 0 || base == -1) {
        CAVE_RP("map: cavefn mmap(span %#llx) failed ok=%d ret=%#llx\n",
                (unsigned long long)img->span, ok, (unsigned long long)base);
        return -4;
    }
    CAVE_RP("map: span %#llx -> base %#lx\n", (unsigned long long)img->span, (unsigned long)base);
    for (int i = 0; i < img->nseg; ++i) {
        const shvi_elf_seg *s = &img->segs[i];
        if (s->filesz && shvi_copyin(pid, elf + s->foff, (intptr_t)((uint64_t)base + s->vaddr), s->filesz)) {
            CAVE_RP("map: copyin seg %d failed\n", i); goto fail;
        }
    }
    int total = shvi_elf_reloc_count(img), nun = 0;
    for (int i = 0; i < total; ++i) {
        shvi_elf_reloc r;
        if (shvi_elf_reloc_at(img, elf, i, &r) != 0) { CAVE_RP("map: reloc %d rejected\n", i); goto fail; }
        uint64_t val;
        if (r.type == SHVI_R_X86_64_RELATIVE) {
            val = (uint64_t)base + (uint64_t)r.addend;
        } else {
            intptr_t a = r.name ? shvi_dlsym_game(pid, r.name) : 0;
            if (a == 0) { if (!r.weak) { ++nun; CAVE_RP("map: unresolved %s\n", r.name ? r.name : "?"); } val = 0; }
            else val = (uint64_t)a + (uint64_t)r.addend;
        }
        if (shvi_copyin(pid, &val, (intptr_t)((uint64_t)base + r.offset), 8)) {
            CAVE_RP("map: reloc write %d failed\n", i); goto fail;
        }
    }
    if (nun) { CAVE_RP("map: %d unresolved non-weak symbol(s); refusing\n", nun); out->nunresolved = nun; goto fail; }
    for (int i = 0; i < img->nseg; ++i) {
        const shvi_elf_seg *s = &img->segs[i];
        uint64_t plen = (s->memsz + 0x3FFFull) & ~0x3FFFull;
        int prot = s->prot, perr;
        if (prot & PROT_EXEC) {
            prot &= ~PROT_WRITE;
            perr = kernel_mprotect(pid, (intptr_t)((uint64_t)base + s->vaddr), plen, prot);
        } else {
            int mok = 0;
            int64_t mr = cavefn_call(pid, L, mprotect_fn, (uint64_t)base + s->vaddr, plen, (uint64_t)prot, 0, 0, 0, &mok);
            perr = (!mok || mr != 0);
        }
        int got = kernel_get_vmem_protection(pid, (intptr_t)((uint64_t)base + s->vaddr), plen);
        CAVE_RP("map: seg %d vaddr %#llx len %#llx prot %d -> readback %d (perr %d)\n", i,
                (unsigned long long)s->vaddr, (unsigned long long)plen, prot, got, perr);
        if (perr) { CAVE_RP("map: mprotect seg %d failed\n", i); goto fail; }
    }
    out->base = (uintptr_t)base; out->span = img->span; out->nunresolved = 0;
    return 0;
fail: {
        uint64_t munmap_fn = (uint64_t)remote_resolve(pid, "munmap");
        if (munmap_fn && base > 0) { int fok = 0; cavefn_call(pid, L, munmap_fn, (uint64_t)base, img->span, 0, 0, 0, 0, &fok); }
        return -5;
    }
}

/* Run the image's DT_INIT_ARRAY (C++ static constructors) via cavefn, in order. */
static int
cave_run_init(pid_t pid, const cave_rc *L, const shvi_mapped_image *m, const shvi_elf_image *img,
              char *rep, size_t repcap, size_t *repat) {
    uint64_t init_vaddr = 0; int count = 0;
    shvi_elf_init_array(img, &init_vaddr, &count);
    for (int i = 0; i < count; ++i) {
        uint64_t fn = 0;
        if (shvi_copyout(pid, (intptr_t)(m->base + init_vaddr + (uint64_t)i * 8), &fn, 8)) return -1;
        if (!fn) continue;
        int ok = 0;
        cavefn_call(pid, L, fn, 0, 0, 0, 0, 0, 0, &ok);
        if (!ok) { CAVE_RP("ctors: init[%d] call timed out\n", i); return -2; }
    }
    CAVE_RP("ctors: ran %d init fn(s)\n", count);
    return 0;
}
#undef CAVE_RP

/* GPU overlay memory, through the cave (no ptrace): CPU RW + GPU read flexible memory for the runtime's overlay
 * texture. With it the game's own renderer draws the overlay in sync with its frames (no flicker); without it
 * the runtime falls back to the CPU flip overlay, which races scan-out. GTA VI keeps only ~2 MB of flexible
 * memory spare, and taking ALL of it is suspected of breaking the pause menu/map, so always leave a reserve.
 * /data/shvi/gpu_mem.txt: "off" = none, "reserve <KB>" = keep that much free. Default 2048 KB = take nothing:
 * measured 2026-12-09, GTA VI has only 2048 KB spare before caverun and the runtime thread's stack then takes
 * ~1 MB, so even the smallest (1088 KB) texture would leave the game ~0. reserve_override_kb >= 0 replaces it. Scratch
 * qwords at cave+0x470/0x478 (inside the cave's zero run, in the RWX page). Logs one line into out/outsz. */
static uint64_t
cave_gpu_alloc(pid_t pid, const cave_rc *L, uint64_t cave, long reserve_override_kb, uint64_t *got,
               char *out, size_t outsz) {
    char gcfg[64] = {0};
    FILE *gf = fopen("/data/shvi/gpu_mem.txt", "r");
    if (gf) { if (!fgets(gcfg, sizeof gcfg, gf)) gcfg[0] = 0; fclose(gf); }
    gcfg[strcspn(gcfg, "\r\n")] = 0;
    unsigned long reserve_kb = 2048;
    if (!strncmp(gcfg, "reserve", 7)) sscanf(gcfg + 7, "%lu", &reserve_kb);
    if (reserve_override_kb >= 0) reserve_kb = (unsigned long)reserve_override_kb;
    uint64_t avail_fn = (uint64_t)remote_resolve(pid, "sceKernelAvailableFlexibleMemorySize");
    uint64_t flex_fn = (uint64_t)remote_resolve(pid, "sceKernelMapFlexibleMemory");
    uint64_t out_a = cave + 0x470, out_b = cave + 0x478, z = 0, avail = 0, after = 0, gva = 0, gsz = 0;
    int64_t last_rc = 0;
    *got = 0;
    if (strncmp(gcfg, "off", 3) && avail_fn && flex_fn) {
        int ao = 0;
        shvi_target_write(pid, out_a, &z, 8);
        cavefn_call(pid, L, avail_fn, out_a, 0, 0, 0, 0, 0, &ao);
        shvi_target_read(pid, out_a, &avail, 8);
        static const uint64_t gsizes[] = {0x10000ull + 2ull * 1024 * 512 * 4, 0x10000ull + 2ull * 1024 * 256 * 4,
                                          0x10000ull + 2ull * 1024 * 128 * 4};
        for (size_t gi = 0; gi < sizeof gsizes / sizeof gsizes[0] && !gva; ++gi) {
            if (gsizes[gi] + (uint64_t)reserve_kb * 1024 > avail) continue;
            int mo = 0;
            shvi_target_write(pid, out_b, &z, 8);
            last_rc = cavefn_call(pid, L, flex_fn, out_b, gsizes[gi], 0x13 /* CPU RW + GPU R */, 0, 0, 0, &mo);
            uint64_t va = 0; shvi_target_read(pid, out_b, &va, 8);
            if (mo && (int32_t)last_rc == 0 && va) gva = va, gsz = gsizes[gi];
        }
        shvi_target_write(pid, out_a, &z, 8);
        cavefn_call(pid, L, avail_fn, out_a, 0, 0, 0, 0, 0, &ao);
        shvi_target_read(pid, out_a, &after, 8);
    }
    *got = gsz;
    snprintf(out, outsz, "gpu-mem cfg '%s' reserve %luKB | free before %lluKB, took %lluKB at %#llx (last rc %#x), free after %lluKB\n",
             gcfg[0] ? gcfg : "(none)", reserve_kb, (unsigned long long)(avail / 1024), (unsigned long long)(gsz / 1024),
             (unsigned long long)gva, (unsigned)last_rc, (unsigned long long)(after / 1024));
    return gva;
}

static int
run_memprobe(pid_t pid) {
    char cmd[512] = {0};
    FILE *f = fopen(LOG_DIR "/memprobe_cmd.txt", "r");
    if (f) { if (!fgets(cmd, sizeof cmd, f)) cmd[0] = 0; fclose(f); }
    if (!strncmp(cmd, "peek", 4)) {
        /* NO ptrace: prove kernel r/w works on the running game, and scan .text for a code cave. */
        static char rep[16384]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        intptr_t base = kernel_dynlib_mapbase_addr(pid, 0);
        PK("peek: pid %d game base %#lx (NO ptrace attach)\n", pid, (unsigned long)base);
        uint8_t hdr[16];
        int rr = shvi_target_read(pid, (uint64_t)base, hdr, sizeof hdr);
        PK("kernel-read header rc=%d:", rr);
        for (int i = 0; i < 16; ++i) PK(" %02x", hdr[i]);
        PK("\n");
        /* scan for padding runs (0xCC / 0x00) = candidate code caves. Scan the FULL .text
         * (caves live in end-of-segment / inter-function padding, not the dense front). */
        static uint8_t buf[65536];
        uint64_t window = 0x8F692DCull; /* full .text size for PPSA38500 01.002.001 */
        int reads_ok = 0, reads_fail = 0, caves = 0;
        /* track top-3 runs unconditionally so we see what's available even below 32B */
        uint64_t top_addr[3] = {0,0,0}; size_t top_run[3] = {0,0,0};
        uint64_t run_start = 0; size_t run = 0;
        size_t b128 = 0, b256 = 0, b1k = 0; /* count of runs >=128 / >=256 / >=1024 */
#define CONSIDER(a,r) do { \
    if ((r) >= 32) caves++; \
    if ((r) >= 128) b128++; if ((r) >= 256) b256++; if ((r) >= 1024) b1k++; \
    if ((r) > top_run[0]) { top_run[2]=top_run[1]; top_addr[2]=top_addr[1]; top_run[1]=top_run[0]; top_addr[1]=top_addr[0]; top_run[0]=(r); top_addr[0]=(a); } \
    else if ((r) > top_run[1]) { top_run[2]=top_run[1]; top_addr[2]=top_addr[1]; top_run[1]=(r); top_addr[1]=(a); } \
    else if ((r) > top_run[2]) { top_run[2]=(r); top_addr[2]=(a); } \
} while (0)
        for (uint64_t off = 0; off < window; off += sizeof buf) {
            if (shvi_target_read(pid, (uint64_t)base + off, buf, sizeof buf)) { reads_fail++; if (run) CONSIDER(run_start, run); run = 0; continue; }
            reads_ok++;
            for (size_t i = 0; i < sizeof buf; ++i) {
                uint8_t b = buf[i];
                if (b == 0xCC || b == 0x00) { if (run == 0) run_start = (uint64_t)base + off + i; run++; }
                else { if (run) CONSIDER(run_start, run); run = 0; }
            }
        }
        if (run) CONSIDER(run_start, run);
        size_t best_run = top_run[0]; uint64_t best_addr = top_addr[0];
        PK("scan: %d chunks ok, %d failed; %d run(s) >=32B; runs>=128:%zu >=256:%zu >=1024:%zu\n",
           reads_ok, reads_fail, caves, b128, b256, b1k);
        PK("top3: %zuB@%#lx  %zuB@%#lx  %zuB@%#lx\n",
           top_run[0], (unsigned long)top_addr[0], top_run[1], (unsigned long)top_addr[1], top_run[2], (unsigned long)top_addr[2]);
#undef CONSIDER
        /* write+restore test on the biggest cave: proves kernel-WRITE works with no attach (hook install) */
        if (best_run >= 16 && best_addr) {
            uint8_t orig[16], test[16], rb[16];
            for (int i = 0; i < 16; ++i) test[i] = 0x90;
            int r1 = shvi_target_read(pid, best_addr, orig, 16);
            int w1 = shvi_target_write(pid, best_addr, test, 16);
            int r2 = shvi_target_read(pid, best_addr, rb, 16);
            int match = (r1 == 0 && w1 == 0 && r2 == 0);
            for (int i = 0; match && i < 16; ++i) if (rb[i] != 0x90) match = 0;
            PK("write test @ %#lx: r1=%d w1=%d r2=%d -> %s\n", (unsigned long)best_addr, r1, w1, r2, match ? "WRITE OK" : "write failed/mismatch");
            if (r1 == 0) { shvi_target_write(pid, best_addr, orig, 16); PK("restored original bytes\n"); }
        }
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "a");
        if (o) { fprintf(o, "--- peek\n%s", rep); fclose(o); }
        shvi_notify("shvi peek done");
        return 0;
#undef PK
    }
    if (!strncmp(cmd, "fndump", 6)) {
        /* Read-only: save the first 0x400 code bytes of named libSceAgc functions (as loaded in the game) to
         * /data/shvi/fndump_<name>.bin, for offline disassembly. "fndump" alone dumps the default set;
         * "fndump <hexaddr> <hexlen>" dumps raw game memory to /data/shvi/fndump_raw.bin. */
        static char rep[4096]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        static uint8_t fb[0x10000];
        unsigned long long ra = 0, rl = 0;
        if (sscanf(cmd + 6, "%llx %llx", &ra, &rl) == 2 && ra && rl) {
            if (rl > sizeof fb) rl = sizeof fb;
            int rc = shvi_target_read(pid, ra, fb, rl);
            FILE *f = rc ? NULL : fopen(LOG_DIR "/fndump_raw.bin", "wb");
            if (f) { fwrite(fb, 1, rl, f); fclose(f); }
            PK("fndump: raw %#llx len %#llx rc %d\n", ra, rl, rc);
        } else {
            static const char *fn[] = {"sceAgcDcbSetFlip", "sceAgcDcbWaitRegMem", "sceAgcDcbWriteData", "sceAgcDcbEventWrite",
                                       "sceAgcDcbAcquireMem", "sceAgcDcbMemSemaphore", "sceAgcDcbDmaData",
                                       "sceAgcDcbWriteDataGetSize", "sceAgcDcbWaitOnAddressGetSize", "sceAgcDriverSubmitDcb",
                                       "sceAgcDcbWaitUntilSafeForRendering"};
            for (size_t i = 0; i < sizeof fn / sizeof fn[0]; ++i) {
                uint64_t a = (uint64_t)remote_resolve(pid, fn[i]);
                int rc = a ? shvi_target_read(pid, a, fb, 0x400) : -1;
                if (!rc) {
                    char path[160]; snprintf(path, sizeof path, LOG_DIR "/fndump_%s.bin", fn[i]);
                    FILE *f = fopen(path, "wb");
                    if (f) { fwrite(fb, 1, 0x400, f); fclose(f); }
                }
                PK("fndump: %-36s %#llx rc %d\n", fn[i], (unsigned long long)a, rc);
            }
        }
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "w");
        if (o) { fprintf(o, "--- fndump\n%s", rep); fclose(o); }
        shvi_notify("shvi fndump done");
        return 0;
#undef PK
    }
    if (!strncmp(cmd, "hookwatch", 9)) {
        /* Find which game native shows mission objectives: hook up to 10 handlers (PS5 RVAs) at once with
         * counting stubs in the second code cave (0x9369b80, 2179 B zero run, same RWX page as the main cave).
         * Each stub stores ctx->args[0..2] + a call count, then continues into the untouched original.
         *   slot i @ cave2 + i*0xC0: stub +0x00 | trampoline +0x40 | count +0x90 | args +0x98/+0xA0/+0xA8
         * "hookwatch <rva> ..." installs, "hookwatch read" reports (deref'ing pointers), "hookwatch off" restores. */
        static char rep[32768]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        do {
            unsigned long long base = 0;
            FILE *lf = fopen(LOG_DIR "/cave_run_layout.txt", "r");
            if (lf) { char line[160]; while (fgets(line, sizeof line, lf)) sscanf(line, "base %llx", &base); fclose(lf); }
            if (!base) { PK("hookwatch: no layout\n"); break; }
            const uint64_t cave2 = base + (0x9369b80ull - 0x400000ull);
            struct { unsigned long long rva; unsigned ob[5]; } saved[10]; int ns = 0;
            { FILE *sf = fopen(LOG_DIR "/hookwatch.txt", "r");
              if (sf) { while (ns < 10 && fscanf(sf, "%llx %x %x %x %x %x", &saved[ns].rva, &saved[ns].ob[0], &saved[ns].ob[1], &saved[ns].ob[2], &saved[ns].ob[3], &saved[ns].ob[4]) == 6) ++ns; fclose(sf); } }
            if (!strncmp(cmd + 9, " read", 5)) {
                for (int i = 0; i < ns; ++i) {
                    const uint64_t d = cave2 + (uint64_t)i * 0xC0 + 0x90;
                    uint64_t v[4] = {0}; shvi_target_read(pid, d, v, sizeof v);
                    PK("hook %d rva %#llx: calls %llu  args %#llx %#llx %#llx\n", i, saved[i].rva, (unsigned long long)v[0],
                       (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)v[3]);
                    for (int a = 1; a <= 3; ++a) {
                        if (v[a] < 0x400000ull || v[a] > 0x7fffffffffull) continue;
                        uint8_t b[64]; if (shvi_target_read(pid, v[a], b, sizeof b)) continue;
                        char t[65]; int pr = 0; for (int k = 0; k < 64; ++k) { t[k] = (b[k] >= 32 && b[k] < 127) ? (char)b[k] : '.'; pr += b[k] >= 32 && b[k] < 127; } t[64] = 0;
                        PK("   arg%d -> %s%s\n", a - 1, t, pr < 6 ? "   (binary)" : "");
                    }
                }
                PK("hookwatch: DONE\n");
                break;
            }
            if (!strncmp(cmd + 9, " off", 4)) {
                int r = 0;
                for (int i = 0; i < ns; ++i) { uint8_t o[5]; for (int k = 0; k < 5; ++k) o[k] = (uint8_t)saved[i].ob[k];
                    uint8_t cur[1]; shvi_target_read(pid, base + saved[i].rva, cur, 1);
                    if (cur[0] == 0xE9) r |= shvi_target_write(pid, base + saved[i].rva, o, 5); }
                remove(LOG_DIR "/hookwatch.txt");
                PK("hookwatch: restored %d hook(s) rc=%d\nhookwatch: DONE\n", ns, r);
                break;
            }
            if (ns) { PK("hookwatch: already installed (%d hooks); 'hookwatch off' first\n", ns); break; }
            uint8_t chk[0x780];
            if (shvi_target_read(pid, cave2, chk, sizeof chk)) { PK("hookwatch: cannot read cave2\n"); break; }
            int dirty = 0; for (size_t k = 0; k < sizeof chk; ++k) dirty |= chk[k] != 0 && chk[k] != 0xCC;
            if (dirty) { PK("hookwatch: cave2 region is not empty; refusing\n"); break; }
            unsigned long long rv[10]; int nr = 0;
            { const char *q = cmd + 9; while (*q && nr < 10) { char *e; unsigned long long v = strtoull(q, &e, 16); if (e == q) break; rv[nr++] = v; q = e; } }
            FILE *sf = fopen(LOG_DIR "/hookwatch.txt", "w");
            if (!sf) { PK("hookwatch: cannot save state\n"); break; }
            int slot = 0;
            for (int i = 0; i < nr; ++i) {
                const uint64_t h = base + rv[i];
                const uint64_t stub = cave2 + (uint64_t)slot * 0xC0, tramp = stub + 0x40, cnt = stub + 0x90;
                uint8_t code[SHVI_DETOUR_MAX_TRAMP];
                if (shvi_target_read(pid, h, code, sizeof code)) { PK("hook rva %#llx: unreadable\n", rv[i]); continue; }
                if (code[0] == 0xE9) { PK("hook rva %#llx: already patched; skipped\n", rv[i]); continue; }
                shvi_detour d;
                int drc = shvi_detour_build(&d, h, code, stub, tramp);
                if (drc != 0 || d.patch_len != 5) { PK("hook rva %#llx: detour build failed rc=%d; skipped\n", rv[i], drc); continue; }
                uint8_t st[80]; int n = 0;
#define R32(t) do { int32_t _d = (int32_t)((int64_t)(t) - (int64_t)(stub + n + 4)); memcpy(st + n, &_d, 4); n += 4; } while (0)
                st[n++] = 0x50; st[n++] = 0x51;                                         /* push rax; push rcx */
                st[n++] = 0x48; st[n++] = 0x8B; st[n++] = 0x07;                         /* mov rax,[rdi] (ctx->args) */
                st[n++] = 0x48; st[n++] = 0x8B; st[n++] = 0x08;                         /* mov rcx,[rax] */
                st[n++] = 0x48; st[n++] = 0x89; st[n++] = 0x0D; R32(cnt + 0x08);       /* mov [rip+arg0],rcx */
                st[n++] = 0x48; st[n++] = 0x8B; st[n++] = 0x48; st[n++] = 0x08;         /* mov rcx,[rax+8] */
                st[n++] = 0x48; st[n++] = 0x89; st[n++] = 0x0D; R32(cnt + 0x10);       /* mov [rip+arg1],rcx */
                st[n++] = 0x48; st[n++] = 0x8B; st[n++] = 0x48; st[n++] = 0x10;         /* mov rcx,[rax+16] */
                st[n++] = 0x48; st[n++] = 0x89; st[n++] = 0x0D; R32(cnt + 0x18);       /* mov [rip+arg2],rcx */
                st[n++] = 0x48; st[n++] = 0xFF; st[n++] = 0x05; R32(cnt);               /* inc qword [rip+count] */
                st[n++] = 0x59; st[n++] = 0x58;                                         /* pop rcx; pop rax */
                st[n++] = 0xE9; R32(tramp);                                             /* jmp trampoline */
#undef R32
                uint8_t z[0x20]; memset(z, 0, sizeof z);
                int w = shvi_target_write(pid, cnt, z, sizeof z) | shvi_target_write(pid, tramp, d.tramp, (size_t)d.tramp_len)
                      | shvi_target_write(pid, stub, st, (size_t)n);
                if (w) { PK("hook rva %#llx: write failed\n", rv[i]); continue; }
                fprintf(sf, "%llx %x %x %x %x %x\n", rv[i], code[0], code[1], code[2], code[3], code[4]); fflush(sf);
                int pw = shvi_target_write(pid, h, d.patch, 5);
                PK("hook %d rva %#llx: stole %d, %s\n", slot, rv[i], d.stolen, pw ? "PATCH FAILED" : "installed");
                ++slot;
            }
            fclose(sf);
            PK("hookwatch: %d hook(s) installed\nhookwatch: DONE\n", slot);
        } while (0);
#undef PK
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "w");
        if (o) { fprintf(o, "--- hookwatch\n%s", rep); fclose(o); }
        return 0;
    }
    if (!strncmp(cmd, "objhook", 7) || !strncmp(cmd, "objread", 7)) {
        /* Lucia's live objective: hook GTA's "show objective" native (_SHOW_OBJECTIVE_TEXT, raw id
         * 0xBB8C275AF34A2E1E, PS5 handler RVA 0x6D62420). A 5-byte jmp at the handler entry goes to a stub in
         * the cave tail that copies ctx->args[0] (the objective argument) into an 8-slot ring + counter, restores
         * every register it touched and continues into the untouched original via the trampoline.
         *   cave+0x800 stub | +0x880 trampoline | +0x900 u64 count | +0x908 u64 ring[8]
         * "objhook" installs (idempotent), "objhook off" restores the original bytes, "objread" decodes the ring
         * (kernel reads, never faults), dereferencing pointer-looking values. */
        static char rep[16384]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        do {
            unsigned long long base = 0, cave = 0;
            FILE *lf = fopen(LOG_DIR "/cave_run_layout.txt", "r");
            if (lf) { char line[160]; while (fgets(line, sizeof line, lf)) { sscanf(line, "base %llx", &base); sscanf(line, "cave %llx", &cave); } fclose(lf); }
            if (!base || !cave) { PK("objhook: no layout (load Lucia first)\n"); break; }
            const uint64_t handler = base + 0x6D62420ull;
            const uint64_t stub = cave + 0x800, tramp = cave + 0x880, cnt = cave + 0x900, ring = cave + 0x908;
            if (!strncmp(cmd, "objread", 7)) {
                uint64_t count = 0, r[8] = {0};
                shvi_target_read(pid, cnt, &count, 8); shvi_target_read(pid, ring, r, sizeof r);
                PK("objread: %llu objective call(s) seen\n", (unsigned long long)count);
                const uint64_t first = count > 8 ? count - 8 : 0;
                for (uint64_t i = first; i < count; ++i) {
                    const uint64_t v = r[i & 7];
                    PK("obj %llu: %#llx\n", (unsigned long long)i, (unsigned long long)v);
                    if (v < 0x400000ull || v > 0x7fffffffffull) continue;
                    uint8_t b[96];
                    if (shvi_target_read(pid, v, b, sizeof b)) { PK("   (unreadable)\n"); continue; }
                    PK("   hex:"); for (int k = 0; k < 48; ++k) PK(" %02x", b[k]); PK("\n");
                    char t[97]; for (int k = 0; k < 96; ++k) t[k] = (b[k] >= 32 && b[k] < 127) ? (char)b[k] : '.'; t[96] = 0;
                    PK("   txt: %s\n", t);
                    for (int o = 0; o + 8 <= 32; o += 8) {  /* one level of indirection: text the struct points to */
                        uint64_t q; memcpy(&q, b + o, 8);
                        if (q < 0x400000ull || q > 0x7fffffffffull) continue;
                        uint8_t c[64]; if (shvi_target_read(pid, q, c, sizeof c)) continue;
                        char u[65]; int pr = 0; for (int k = 0; k < 64; ++k) { u[k] = (c[k] >= 32 && c[k] < 127) ? (char)c[k] : '.'; pr += c[k] >= 32 && c[k] < 127; } u[64] = 0;
                        if (pr >= 6) PK("   +%d -> %#llx: %s\n", o, (unsigned long long)q, u);
                    }
                }
                PK("objread: DONE\n");
                break;
            }
            uint8_t cur[5]; shvi_target_read(pid, handler, cur, 5);
            if (strstr(cmd, "off")) {
                FILE *rf = fopen(LOG_DIR "/objhook_orig.txt", "r");
                unsigned int ob[5]; unsigned long long a = 0; int nb = 0;
                if (rf) { nb = fscanf(rf, "%llx %x %x %x %x %x", &a, &ob[0], &ob[1], &ob[2], &ob[3], &ob[4]); fclose(rf); }
                if (nb != 6 || a != handler) { PK("objhook: no saved original bytes; nothing restored\n"); break; }
                if (cur[0] != 0xE9) { PK("objhook: not installed\n"); break; }
                uint8_t o[5]; for (int i = 0; i < 5; ++i) o[i] = (uint8_t)ob[i];
                int wr = shvi_target_write(pid, handler, o, 5);
                PK("objhook: restored original bytes rc=%d\nobjhook: DONE\n", wr);
                break;
            }
            if (cur[0] == 0xE9) {
                int32_t rel; memcpy(&rel, cur + 1, 4);
                if (handler + 5 + (int64_t)rel == stub) { PK("objhook: already installed\nobjhook: count_addr %#llx\nobjhook: DONE\n", (unsigned long long)cnt); break; }
                PK("objhook: handler already starts with a jmp elsewhere; refusing\n"); break;
            }
            uint8_t code[SHVI_DETOUR_MAX_TRAMP];
            if (shvi_target_read(pid, handler, code, sizeof code)) { PK("objhook: cannot read handler\n"); break; }
            PK("objhook: handler %#llx prologue:", (unsigned long long)handler); for (int i = 0; i < 16; ++i) PK(" %02x", code[i]); PK("\n");
            shvi_detour d;
            int drc = shvi_detour_build(&d, handler, code, stub, tramp);
            if (drc != 0 || d.patch_len != 5) { PK("objhook: detour build failed rc=%d len=%d\n", drc, d.patch_len); break; }
            uint8_t st[96]; int n = 0;
#define R32(t) do { int32_t _d = (int32_t)((int64_t)(t) - (int64_t)(stub + n + 4)); memcpy(st + n, &_d, 4); n += 4; } while (0)
            st[n++] = 0x50;                                                     /* push rax */
            st[n++] = 0x51;                                                     /* push rcx */
            st[n++] = 0x52;                                                     /* push rdx */
            st[n++] = 0x48; st[n++] = 0x8B; st[n++] = 0x07;                     /* mov rax,[rdi]   (ctx->args) */
            st[n++] = 0x48; st[n++] = 0x8B; st[n++] = 0x00;                     /* mov rax,[rax]   (args[0]) */
            st[n++] = 0x48; st[n++] = 0x8B; st[n++] = 0x0D; R32(cnt);           /* mov rcx,[rip+count] */
            st[n++] = 0x83; st[n++] = 0xE1; st[n++] = 0x07;                     /* and ecx,7 */
            st[n++] = 0x48; st[n++] = 0x8D; st[n++] = 0x15; R32(ring);          /* lea rdx,[rip+ring] */
            st[n++] = 0x48; st[n++] = 0x89; st[n++] = 0x04; st[n++] = 0xCA;     /* mov [rdx+rcx*8],rax */
            st[n++] = 0x48; st[n++] = 0xFF; st[n++] = 0x05; R32(cnt);           /* inc qword [rip+count] */
            st[n++] = 0x5A;                                                     /* pop rdx */
            st[n++] = 0x59;                                                     /* pop rcx */
            st[n++] = 0x58;                                                     /* pop rax */
            st[n++] = 0xE9; R32(tramp);                                         /* jmp trampoline */
#undef R32
            uint8_t zero[0x48]; memset(zero, 0, sizeof zero);
            int w1 = shvi_target_write(pid, cnt, zero, sizeof zero);
            int w2 = shvi_target_write(pid, tramp, d.tramp, (size_t)d.tramp_len);
            int w3 = shvi_target_write(pid, stub, st, (size_t)n);
            FILE *of = fopen(LOG_DIR "/objhook_orig.txt", "w");
            if (of) { fprintf(of, "%llx %x %x %x %x %x\n", (unsigned long long)handler, code[0], code[1], code[2], code[3], code[4]); fclose(of); }
            int w4 = (w1 || w2 || w3 || !of) ? -1 : shvi_target_write(pid, handler, d.patch, 5);  /* activate last */
            PK("objhook: stub %dB tramp %dB (stole %d) writes %d/%d/%d patch %d\n", n, d.tramp_len, d.stolen, w1, w2, w3, w4);
            PK("objhook: %s\n", w4 == 0 ? "INSTALLED" : "not installed");
            if (w4 == 0) PK("objhook: count_addr %#llx\n", (unsigned long long)cnt);
            PK("objhook: DONE\n");
        } while (0);
#undef PK
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "w");
        if (o) { fprintf(o, "--- objhook\n%s", rep); fclose(o); }
        return 0;
    }
    if (!strncmp(cmd, "progscan", 8)) {
        /* Read-only: name GTA's loaded script programs. Walk the ScriptStore (the runtime's resolved
         * profile.script_store, read from its published control page), and for each program look through its
         * first 0x100 bytes for pointers to text; keep a string only if joaat(string) == the program's own name
         * hash (+0x10), so every reported name is confirmed. "progscan <hex hash>..." only reports those. */
        static char rep[32768]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        do {
            unsigned long long imgbase = 0;
            FILE *lf = fopen(LOG_DIR "/cave_run_layout.txt", "r");
            if (lf) { char line[160]; while (fgets(line, sizeof line, lf)) sscanf(line, "image_base %llx", &imgbase); fclose(lf); }
            char modpath[256];
            if (!imgbase || !first_mod_path(modpath, sizeof modpath)) { PK("progscan: no layout/mod\n"); break; }
            size_t len = 0; uint8_t *elf = read_file(modpath, &len);
            shvi_elf_image img;
            if (!elf || shvi_elf_parse(elf, len, &img) != 0) { PK("progscan: cannot parse mod\n"); free(elf); break; }
            shvi_mapped_image m; memset(&m, 0, sizeof m); m.base = (uintptr_t)imgbase; m.span = 0x200000;
            uint64_t ctrl_glob = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_ctrl");
            free(elf);
            uint64_t ctrl = 0; if (ctrl_glob) shvi_target_read(pid, ctrl_glob, &ctrl, 8);
            uint64_t store = 0;
            if (ctrl) shvi_target_read(pid, ctrl + offsetof(shvi_ps5_control_page, profile) + offsetof(shvi_ps5_game_profile, script_store), &store, 8);
            PK("progscan: ctrl %#llx store %#llx\n", (unsigned long long)ctrl, (unsigned long long)store);
            if (!store) break;
            uint32_t count = 0, stride = 0; uint64_t slots = 0, bitmap = 0;
            shvi_target_read(pid, store + 0x10, &count, 4); shvi_target_read(pid, store + 0x38, &slots, 8);
            shvi_target_read(pid, store + 0x40, &stride, 4); shvi_target_read(pid, store + 0x58, &bitmap, 8);
            if (!slots || !bitmap || !stride || count > (1u << 20)) { PK("progscan: bad store\n"); break; }
            uint32_t want[64]; int nwant = 0;
            { const char *q = cmd + 8; while (*q && nwant < 64) { char *e; unsigned long h = strtoul(q, &e, 16); if (e == q) break; want[nwant++] = (uint32_t)h; q = e; } }
            static uint8_t bm[1 << 17];
            const uint32_t bmlen = (count + 7) / 8 < sizeof bm ? (count + 7) / 8 : sizeof bm;
            shvi_target_read(pid, bitmap, bm, bmlen);
            int progs = 0, named = 0;
            for (uint32_t idx = 0; idx < count && idx / 8 < bmlen; ++idx) {
                if (!(bm[idx >> 3] & (1u << (idx & 7)))) continue;
                uint64_t prog = 0; shvi_target_read(pid, slots + (uint64_t)stride * idx, &prog, 8);
                if (!prog) continue;
                uint8_t pb[0x100];
                if (shvi_target_read(pid, prog, pb, sizeof pb)) continue;
                uint16_t ver; memcpy(&ver, pb + 0x18, 2);
                if (ver != 111) continue;
                uint32_t hash; memcpy(&hash, pb + 0x10, 4);
                ++progs;
                if (nwant) { int hit = 0; for (int w = 0; w < nwant; ++w) hit |= want[w] == hash; if (!hit) continue; }
                const char *name = NULL; char sbuf[64]; int off = -1;
                for (int o = 0; o + 8 <= 0x100 && !name; o += 8) {
                    uint64_t q; memcpy(&q, pb + o, 8);
                    if (q < 0x400000ull || q > 0x7fffffffffull) continue;
                    if (shvi_target_read(pid, q, sbuf, sizeof sbuf - 1)) continue;
                    sbuf[sizeof sbuf - 1] = 0;
                    int k = 0; while (sbuf[k] && ((sbuf[k] >= 'a' && sbuf[k] <= 'z') || (sbuf[k] >= 'A' && sbuf[k] <= 'Z') || (sbuf[k] >= '0' && sbuf[k] <= '9') || sbuf[k] == '_' || sbuf[k] == '/' || sbuf[k] == '.' || sbuf[k] == '-')) ++k;
                    if (k < 3 || sbuf[k] != 0) continue;
                    uint32_t h = 0;
                    for (int c = 0; c < k; ++c) { unsigned char ch = (unsigned char)sbuf[c]; if (ch >= 'A' && ch <= 'Z') ch += 32; h += ch; h += h << 10; h ^= h >> 6; }
                    h += h << 3; h ^= h >> 11; h += h << 15;
                    if (h == hash) { name = sbuf; off = o; }
                }
                if (name) { ++named; PK("prog %08x %s (+0x%x)\n", hash, name, off); }
                else if (nwant) {
                    PK("prog %08x (no confirmed name) @%#llx\n", hash, (unsigned long long)prog);
                    if (strstr(cmd, "dump")) {  /* raw view of the program header + any pointed-to text */
                        for (int o = 0; o < 0x100; o += 16) {
                            PK("  +%02x:", o);
                            for (int b = 0; b < 16; ++b) PK(" %02x", pb[o + b]);
                            PK("\n");
                        }
                        for (int o = 0; o + 8 <= 0x100; o += 8) {
                            uint64_t q; memcpy(&q, pb + o, 8);
                            if (q < 0x400000ull || q > 0x7fffffffffull) continue;
                            char t[33]; if (shvi_target_read(pid, q, t, 32)) continue; t[32] = 0;
                            int pr = 0; for (int c = 0; c < 32 && t[c]; ++c) pr += (t[c] >= 32 && t[c] < 127);
                            if (pr >= 4) { for (int c = 0; c < 32; ++c) if (t[c] && (t[c] < 32 || t[c] > 126)) t[c] = '.'; PK("  +%02x -> %#llx '%s'\n", o, (unsigned long long)q, t); }
                        }
                    }
                }
            }
            PK("progscan: %d programs, %d named\nprogscan: DONE\n", progs, named);
        } while (0);
#undef PK
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "w");
        if (o) { fprintf(o, "--- progscan\n%s", rep); fclose(o); }
        return 0;
    }
    if (!strncmp(cmd, "tickprobe", 9)) {
        /* Read-only: does the game keep calling our script_call hook (cave heartbeat) and advancing its frame
         * counter (what gates the per-frame tick) right now? Samples both, 1.5 s apart. */
        static char rep[1024]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        unsigned long long cave = 0, fca = 0;
        FILE *lf = fopen(LOG_DIR "/cave_run_layout.txt", "r");
        if (lf) { char line[160]; while (fgets(line, sizeof line, lf)) { sscanf(line, "cave %llx", &cave); sscanf(line, "frame_cnt_addr %llx", &fca); } fclose(lf); }
        uint64_t fc_ptr = 0; if (fca) shvi_target_read(pid, fca, &fc_ptr, 8);
        uint64_t hb0 = 0, hb1 = 0; uint32_t f0 = 0, f1 = 0;
        if (cave) shvi_target_read(pid, cave + 0x180, &hb0, 8);
        if (fc_ptr) shvi_target_read(pid, fc_ptr, &f0, 4);
        usleep(1500000);
        if (cave) shvi_target_read(pid, cave + 0x180, &hb1, 8);
        if (fc_ptr) shvi_target_read(pid, fc_ptr, &f1, 4);
        PK("tickprobe: cave %#llx frame_cnt_addr %#llx -> %#llx\n", cave, fca, (unsigned long long)fc_ptr);
        PK("tickprobe: script_call calls in 1.5 s: %llu | game frame counter advanced: %u\n",
           (unsigned long long)(hb1 - hb0), f1 - f0);
        PK("tickprobe: DONE\n");
#undef PK
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "w");
        if (o) { fprintf(o, "--- tickprobe\n%s", rep); fclose(o); }
        return 0;
    }
    if (!strncmp(cmd, "vosnap", 6)) {
        /* Read-only screen snapshot for Lucia's vision: read GTA's current scan-out buffer (3840x2160 GFX10
         * SW_64K_R_X tiles, A2B10G10R10) tile by tile through kernel reads, keep every 4th pixel, and write a
         * 960x540 24-bit BMP to /data/shvi/lucia/snap.bmp. All work is in this payload's own memory. */
        static char rep[2048]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        do {
            /* "vosnap [2|4]": keep every 2nd (1920x1080, map-legible) or 4th (960x540) pixel; default 2 */
            enum { SW = 3840, SH = 2160, TPR = 30 };
            int S = 2; sscanf(cmd + 6, "%d", &S); if (S != 2 && S != 4) S = 2;
            const int OW = SW / S, OH = SH / S;
            static const uint32_t XB[7] = {1u << 2, 1u << 3, 1u << 7, 1u << 8, 1u << 9 | 1u << 13, 1u << 11, 1u << 10 | 1u << 15};
            static const uint32_t YB[7] = {1u << 4, 1u << 5, 1u << 6, 1u << 8 | 1u << 12, 1u << 9, 1u << 10, 1u << 11 | 1u << 14};
            static uint32_t tx_t[128], ty_t[128];
            for (int i = 0; i < 128; ++i) {
                tx_t[i] = ty_t[i] = 0;
                for (int b = 0; b < 7; ++b) { if (i >> b & 1) { tx_t[i] ^= XB[b]; ty_t[i] ^= YB[b]; } }
            }
            uint64_t wh = 0; uint32_t count = 0, cur = 0;
            shvi_target_read(pid, 0xebbba84ull, &wh, 8);
            shvi_target_read(pid, 0xebbbac4ull, &count, 4);
            shvi_target_read(pid, 0xebbb968ull, &cur, 4);
            if ((uint32_t)wh != SW || (uint32_t)(wh >> 32) != SH || !count || count > 8 || cur >= count) {
                PK("vosnap: unexpected video-out state %ux%u count %u cur %u\n", (unsigned)wh, (unsigned)(wh >> 32), count, cur);
                break;
            }
            uint64_t fbuf = 0; shvi_target_read(pid, 0xe7bee20ull + (uint64_t)cur * 32, &fbuf, 8);
            if (!fbuf) { PK("vosnap: no front buffer\n"); break; }
            static uint8_t img[(SW / 2) * (SH / 2) * 3];
            static uint32_t tile[0x10000 / 4];
            int fails = 0;
            for (int ty = 0; ty < 17; ++ty)
                for (int tx = 0; tx < TPR; ++tx) {
                    if (shvi_target_read(pid, fbuf + ((uint64_t)ty * TPR + tx) * 0x10000, tile, sizeof tile)) { ++fails; continue; }
                    for (int yy = 0; yy < 128; yy += S) {
                        const int y = ty * 128 + yy;
                        if (y >= SH) break;
                        for (int xx = 0; xx < 128; xx += S) {
                            const uint32_t v = tile[(tx_t[xx] ^ ty_t[yy]) >> 2];
                            uint8_t *o = img + ((size_t)(OH - 1 - y / S) * OW + (size_t)(tx * 128 + xx) / S) * 3;  /* BMP: bottom-up, BGR */
                            o[0] = (uint8_t)(((v >> 20) & 0x3FF) >> 2);
                            o[1] = (uint8_t)(((v >> 10) & 0x3FF) >> 2);
                            o[2] = (uint8_t)((v & 0x3FF) >> 2);
                        }
                    }
                }
            uint8_t hdr[54] = {'B', 'M'};
            const uint32_t data = (uint32_t)(OW * OH * 3), fsz = 54 + data;
            memcpy(hdr + 2, &fsz, 4); hdr[10] = 54; hdr[14] = 40;
            const int32_t w = OW, h = OH; memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4);
            hdr[26] = 1; hdr[28] = 24; memcpy(hdr + 34, &data, 4);
            FILE *bf = fopen("/data/shvi/lucia/snap.tmp", "wb");
            if (!bf) { PK("vosnap: cannot write snapshot\n"); break; }
            fwrite(hdr, 1, 54, bf); fwrite(img, 1, data, bf); fclose(bf);
            rename("/data/shvi/lucia/snap.tmp", "/data/shvi/lucia/snap.bmp");
            PK("vosnap: buffer %u @%#llx -> %dx%d BMP (%d tile reads failed)\n", cur, (unsigned long long)fbuf, OW, OH, fails);
            PK("vosnap: DONE\n");
        } while (0);
#undef PK
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "w");
        if (o) { fprintf(o, "--- vosnap\n%s", rep); fclose(o); }
        return 0;
    }
    if (!strncmp(cmd, "micaddrs", 8)) {
        /* Read-only: the in-process addresses of the mic functions + the initial user's id, for the mod's
         * mute-button talk thread (the SDK has no libSceAudioIn stub to link against). */
        static char rep[1024]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        const char *fn[] = {"sceUserServiceGetInitialUser", "sceAudioInOpen", "sceAudioInInput", "sceAudioInClose",
                            "sceAudioInGetSilentState"};
        uint64_t a[5]; int ok = 1;
        for (int i = 0; i < 5; ++i) { a[i] = (uint64_t)remote_resolve(pid, fn[i]); ok &= a[i] != 0; }
        PK("micaddrs: %s %llx %llx %llx %llx %llx\n", ok ? "OK" : "MISSING", (unsigned long long)a[0], (unsigned long long)a[1],
           (unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)a[4]);
        PK("micaddrs: DONE\n");
#undef PK
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "w");
        if (o) { fprintf(o, "--- micaddrs\n%s", rep); fclose(o); }
        return 0;
    }
    if (!strncmp(cmd, "mictest", 7)) {
        /* Controller-mic feasibility: open libSceAudioIn (loaded in GTA) as the initial user, VOICE type, 16 kHz
         * signed 16-bit mono, 256-sample grains; read grains through the cave remote call into cave+0x600 and
         * append each to /data/shvi/lucia/mic.wav; close. "mictest <seconds>" (default 4, max 8). */
        static char rep[4096]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        do {
            int secs = 4; sscanf(cmd + 7, "%d", &secs); if (secs < 1 || secs > 8) secs = 4;
            unsigned long long cave = 0, csq = 0, lsq = 0, chd = 0, fa = 0, fr = 0;
            FILE *lf = fopen(LOG_DIR "/cave_run_layout.txt", "r");
            if (lf) { char line[160]; while (fgets(line, sizeof line, lf)) {
                sscanf(line, "cave %llx", &cave); sscanf(line, "cmd_seq %llx", &csq); sscanf(line, "last_seq %llx", &lsq);
                sscanf(line, "cmd_handler %llx", &chd); sscanf(line, "fn_args %llx", &fa); sscanf(line, "fn_ret %llx", &fr); } fclose(lf); }
            if (!cave || !csq) { PK("mictest: no layout (load Lucia first)\n"); break; }
            cave_rc L = { csq, lsq, chd, fa, fr };
            uint64_t f_user = (uint64_t)remote_resolve(pid, "sceUserServiceGetInitialUser");
            uint64_t f_open = (uint64_t)remote_resolve(pid, "sceAudioInOpen");
            uint64_t f_in = (uint64_t)remote_resolve(pid, "sceAudioInInput");
            uint64_t f_close = (uint64_t)remote_resolve(pid, "sceAudioInClose");
            if (!f_user || !f_open || !f_in || !f_close) { PK("mictest: audio-in functions unresolved\n"); break; }
            const uint64_t uid_a = cave + 0x470, buf = cave + 0x600;
            int ok = 0; uint64_t z = 0; int32_t uid = 0;
            shvi_target_write(pid, uid_a, &z, 8);
            cavefn_call(pid, &L, f_user, uid_a, 0, 0, 0, 0, 0, &ok);
            shvi_target_read(pid, uid_a, &uid, 4);
            int64_t h = -1;
            /* type 0 = VOICE (16 kHz), 1 = GENERAL; param 0 = S16 mono */
            const uint32_t types[2] = {0, 1}; const uint32_t freqs[2] = {16000, 48000};
            uint32_t freq = 0;
            for (int t = 0; t < 2 && h < 0; ++t) {
                int o = 0;
                int64_t r = cavefn_call(pid, &L, f_open, (uint64_t)(uint32_t)uid, types[t], 0, 256, freqs[t], 0, &o);
                PK("mictest: sceAudioInOpen(user %d, type %u, 256, %u, S16 mono) ok %d -> %#x\n", uid, types[t], freqs[t], o, (unsigned)(int32_t)r);
                if (o && (int32_t)r >= 0) { h = (int32_t)r; freq = freqs[t]; }
            }
            if (h < 0) { PK("mictest: could not open the mic\n"); break; }
            FILE *wf = fopen("/data/shvi/lucia/mic.wav", "wb");
            if (!wf) { cavefn_call(pid, &L, f_close, (uint64_t)h, 0, 0, 0, 0, 0, &ok); PK("mictest: cannot write wav\n"); break; }
            uint8_t hdr[44] = {0}; fwrite(hdr, 1, 44, wf);
            const int grains = (int)(secs * freq / 256);
            int got = 0, bad = 0; int32_t first_bad = 0; long peak = 0;
            int16_t g[256];
            for (int i = 0; i < grains; ++i) {
                int o = 0;
                int64_t r = cavefn_call(pid, &L, f_in, (uint64_t)h, buf, 0, 0, 0, 0, &o);
                if (!o || (int32_t)r < 0) { if (!bad) first_bad = (int32_t)r; ++bad; continue; }
                if (shvi_target_read(pid, buf, g, sizeof g)) { ++bad; continue; }
                for (int k = 0; k < 256; ++k) { long a = g[k] < 0 ? -g[k] : g[k]; if (a > peak) peak = a; }
                fwrite(g, 2, 256, wf); ++got;
            }
            int oc = 0; int64_t crc = cavefn_call(pid, &L, f_close, (uint64_t)h, 0, 0, 0, 0, 0, &oc);
            /* WAV header */
            const uint32_t data = (uint32_t)got * 512, riff = 36 + data, sr = freq, br = freq * 2;
            const uint16_t one = 1, bits = 16, align = 2;
            memcpy(hdr, "RIFF", 4); memcpy(hdr + 4, &riff, 4); memcpy(hdr + 8, "WAVEfmt ", 8);
            const uint32_t fmtlen = 16; memcpy(hdr + 16, &fmtlen, 4); memcpy(hdr + 20, &one, 2); memcpy(hdr + 22, &one, 2);
            memcpy(hdr + 24, &sr, 4); memcpy(hdr + 28, &br, 4); memcpy(hdr + 32, &align, 2); memcpy(hdr + 34, &bits, 2);
            memcpy(hdr + 36, "data", 4); memcpy(hdr + 40, &data, 4);
            fseek(wf, 0, SEEK_SET); fwrite(hdr, 1, 44, wf); fclose(wf);
            PK("mictest: recorded %d/%d grains (%d failed, first error %#x), peak level %ld/32767, close %#x\n",
               got, grains, bad, (unsigned)first_bad, peak, (unsigned)(int32_t)crc);
            PK("mictest: DONE\n");
        } while (0);
#undef PK
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "w");
        if (o) { fprintf(o, "--- mictest\n%s", rep); fclose(o); }
        return 0;
    }
    if (!strncmp(cmd, "audiotest", 9)) {
        /* Feasibility test for Lucia's in-game voice: through the cave remote call, open a PS5 audio-out MAIN
         * port inside GTA, play ~0.5 s of a quiet 375 Hz tone (2 cycles per 256-frame buffer, so buffers join
         * seamlessly), flush, close. Buffer = 1 KiB at cave+0x600 (free, RWX). "audiotest <count>" sets the
         * buffer count (default 100 = 0.53 s). Reports every return code. */
        static char rep[4096]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        do {
            int count = 100; sscanf(cmd + 9, "%d", &count); if (count < 1 || count > 400) count = 100;
            unsigned long long cave = 0, csq = 0, lsq = 0, chd = 0, fa = 0, fr = 0;
            FILE *lf = fopen(LOG_DIR "/cave_run_layout.txt", "r");
            if (!lf) { PK("audiotest: no cave_run_layout.txt (run caveload first)\n"); break; }
            char line[160];
            while (fgets(line, sizeof line, lf)) {
                sscanf(line, "cave %llx", &cave);       sscanf(line, "cmd_seq %llx", &csq);
                sscanf(line, "last_seq %llx", &lsq);    sscanf(line, "cmd_handler %llx", &chd);
                sscanf(line, "fn_args %llx", &fa);      sscanf(line, "fn_ret %llx", &fr);
            }
            fclose(lf);
            if (!cave || !csq) { PK("audiotest: layout incomplete\n"); break; }
            cave_rc L = { csq, lsq, chd, fa, fr };
            uint64_t f_user = (uint64_t)remote_resolve(pid, "sceUserServiceGetInitialUser");
            uint64_t f_open = (uint64_t)remote_resolve(pid, "sceAudioOutOpen");
            uint64_t f_out = (uint64_t)remote_resolve(pid, "sceAudioOutOutput");
            uint64_t f_close = (uint64_t)remote_resolve(pid, "sceAudioOutClose");
            if (!f_user || !f_open || !f_out || !f_close) { PK("audiotest: unresolved audio functions\n"); break; }
            const uint64_t uid_a = cave + 0x470, buf = cave + 0x600;
            int ok = 0; uint64_t z = 0; int32_t uid = 0;
            shvi_target_write(pid, uid_a, &z, 8);
            int64_t urc = cavefn_call(pid, &L, f_user, uid_a, 0, 0, 0, 0, 0, &ok);
            shvi_target_read(pid, uid_a, &uid, 4);
            PK("audiotest: sceUserServiceGetInitialUser ok %d rc %#x uid %d\n", ok, (unsigned)urc, uid);
            /* 256 stereo frames of a 375 Hz sine (exactly 2 cycles), amplitude 2500/32767 */
            int16_t pcm[512];
            for (int i = 0; i < 256; ++i) {
                double v = 2500.0 * __builtin_sin(2.0 * 3.14159265358979 * 2.0 * i / 256.0);
                pcm[2 * i] = pcm[2 * i + 1] = (int16_t)v;
            }
            shvi_target_write(pid, buf, pcm, sizeof pcm);
            int64_t h = -1;
            const int32_t uids[2] = {uid, 255};
            for (int u = 0; u < 2 && h < 0; ++u) {
                int o2 = 0;
                int64_t r = cavefn_call(pid, &L, f_open, (uint64_t)(uint32_t)uids[u], 0 /* MAIN */, 0, 256, 48000,
                                        1 /* S16 stereo */, &o2);
                PK("audiotest: sceAudioOutOpen(user %d, MAIN, 256, 48000, S16_STEREO) ok %d -> %#x\n", uids[u], o2,
                   (unsigned)(int32_t)r);
                if (o2 && (int32_t)r > 0) h = (int32_t)r;
            }
            if (h < 0) { PK("audiotest: no audio port; in-game voice would need another route\n"); break; }
            int bad = 0; int32_t first_bad = 0;
            if (strstr(cmd, "chime")) {
                /* "audiotest chime": a rising 3-note chime (562.5 / 750 / 937.5 Hz = exactly 3/4/5 cycles per
                 * buffer, so notes loop seamlessly), each ~0.25 s with ~0.1 s gaps, 3 times (~3 s), louder. The
                 * one cave buffer is rewritten only when the note changes. */
                static const int cyc[4] = {0, 3, 4, 5};
                int16_t note[4][512];
                for (int n = 0; n < 4; ++n)
                    for (int i = 0; i < 256; ++i) {
                        double v = n ? 7000.0 * __builtin_sin(2.0 * 3.14159265358979 * cyc[n] * i / 256.0) : 0.0;
                        note[n][2 * i] = note[n][2 * i + 1] = (int16_t)v;
                    }
                int seq[24], ns = 0;
                for (int rep = 0; rep < 3; ++rep) { seq[ns++] = 1; seq[ns++] = 0; seq[ns++] = 2; seq[ns++] = 0; seq[ns++] = 3; seq[ns++] = 0; seq[ns++] = 0; }
                int cur = -1; count = 0;
                for (int k = 0; k < ns; ++k) {
                    const int n = seq[k], len = n ? 47 : 19;  /* ~0.25 s note, ~0.1 s gap */
                    if (n != cur) { shvi_target_write(pid, buf, note[n], sizeof note[n]); cur = n; }
                    for (int i = 0; i < len; ++i, ++count) {
                        int o3 = 0;
                        int64_t r = cavefn_call(pid, &L, f_out, (uint64_t)h, buf, 0, 0, 0, 0, &o3);
                        if (!o3 || (int32_t)r < 0) { if (!bad) first_bad = (int32_t)r; ++bad; }
                    }
                }
            } else
            for (int i = 0; i < count; ++i) {
                int o3 = 0;
                int64_t r = cavefn_call(pid, &L, f_out, (uint64_t)h, buf, 0, 0, 0, 0, &o3);
                if (!o3 || (int32_t)r < 0) { if (!bad) first_bad = (int32_t)r; ++bad; }
            }
            int o4 = 0, o5 = 0;
            cavefn_call(pid, &L, f_out, (uint64_t)h, 0, 0, 0, 0, 0, &o4);  /* flush */
            int64_t crc = cavefn_call(pid, &L, f_close, (uint64_t)h, 0, 0, 0, 0, 0, &o5);
            PK("audiotest: played %d buffers (%d failed, first error %#x), close -> %#x\n", count, bad,
               (unsigned)first_bad, (unsigned)(int32_t)crc);
            PK("audiotest: DONE\n");
        } while (0);
#undef PK
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "w");
        if (o) { fprintf(o, "--- audiotest\n%s", rep); fclose(o); }
        shvi_notify("shvi audiotest done");
        return 0;
    }
    if (!strncmp(cmd, "symscan", 7)) {
        /* Read-only: "symscan name1 name2 ...": resolve each function in the game process and list the eboot
         * qwords (GOT slots) pointing at it, i.e. whether GTA itself imports it. */
        static char rep[8192]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        char names[16][64]; int nn = 0;
        const char *q = cmd + 7;
        while (*q && nn < 16) {
            while (*q == ' ') ++q;
            int k = 0;
            while (*q && *q != ' ' && *q != '\n' && k < 63) names[nn][k++] = *q++;
            names[nn][k] = 0;
            if (k) ++nn;
            while (*q && *q != ' ') ++q;
        }
        uint64_t fa[16];
        for (int i = 0; i < nn; ++i) {
            fa[i] = (uint64_t)remote_resolve(pid, names[i]);
            PK("symscan: %-40s %#llx\n", names[i], (unsigned long long)fa[i]);
        }
        static uint64_t chunk[0x10000 / 8];
        int hits = 0;
        for (unsigned long long a = 0x9000000ull; a < 0xf000000ull && hits < 60; a += sizeof chunk) {
            if (shvi_target_read(pid, a, chunk, sizeof chunk)) continue;
            for (size_t k = 0; k < sizeof chunk / 8; ++k)
                for (int i = 0; i < nn; ++i)
                    if (fa[i] && chunk[k] == fa[i]) { PK("symscan: GTA imports %s (slot %#llx)\n", names[i], a + k * 8); ++hits; }
        }
        PK("symscan: %d import slot(s) found\n", hits);
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "w");
        if (o) { fprintf(o, "--- symscan\n%s", rep); fclose(o); }
        shvi_notify("shvi symscan done");
        return 0;
#undef PK
    }
    if (!strncmp(cmd, "gotscan", 7)) {
        /* Read-only: resolve the flip / submit functions in the game process and find every eboot qword that
         * points at one (its GOT slots). Tells us which present path GTA VI uses and where to hook it. */
        static char rep[8192]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        static const char *names[] = {"sceVideoOutSubmitFlip", "sceVideoOutSubmitEopFlip", "sceAgcDriverSetFlip",
                                      "sceAgcDriverSysSubmitFlipHandleProxy", "sceAgcDcbSetFlip", "sceAgcAcbSetFlip",
                                      "sceAgcDriverSubmitDcb", "sceAgcDriverSubmitMultiDcbs", "sceAgcDriverSubmitAcb",
                                      "sceAgcDriverGetSetFlipPacketSizeInDwords", "sceVideoOutGetFlipStatus",
                                      "sceVideoOutIsFlipPending", "sceVideoOutWaitVblank", "sceVideoOutSetFlipRate",
                                      "sceGnmSubmitAndFlipCommandBuffers", "sceGnmSubmitCommandBuffers"};
        enum { NN = sizeof names / sizeof names[0] };
        uint64_t fa[NN];
        for (int i = 0; i < NN; ++i) {
            fa[i] = (uint64_t)remote_resolve(pid, names[i]);
            PK("gotscan: %-42s %#llx\n", names[i], (unsigned long long)fa[i]);
        }
        unsigned long long lo = 0x9000000ull, hi = 0xf000000ull;
        sscanf(cmd + 7, "%llx %llx", &lo, &hi);
        static uint64_t chunk[0x10000 / 8];
        int hits = 0;
        for (unsigned long long a = lo; a < hi && hits < 80; a += sizeof chunk) {
            if (shvi_target_read(pid, a, chunk, sizeof chunk)) continue;
            for (size_t k = 0; k < sizeof chunk / 8; ++k) {
                if (!chunk[k]) continue;
                for (int i = 0; i < NN; ++i)
                    if (fa[i] && chunk[k] == fa[i]) {
                        PK("gotscan: slot %#llx -> %s\n", a + k * 8, names[i]);
                        ++hits;
                    }
            }
        }
        PK("gotscan: scanned %#llx..%#llx, %d hit(s)\n", lo, hi, hits);
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "w");
        if (o) { fprintf(o, "--- gotscan\n%s", rep); fclose(o); }
        shvi_notify("shvi gotscan done");
        return 0;
#undef PK
    }
    if (!strncmp(cmd, "flipwatch", 9)) {
        /* Read-only flicker diagnosis: "flipwatch [x y ms]". For ~ms milliseconds, poll GTA's current-flip index
         * and one pixel inside Lucia's panel in EVERY scan-out buffer (kernel reads, no ptrace, no writes).
         * Logs each change of (cur, which buffers hold the panel colour) with a microsecond timestamp, so we
         * see when the game flips, how long a newly-current buffer goes without the panel, and whether the
         * panel is wiped from a buffer while it is current (the GPU still rendering into it). Panel colour =
         * the opaque bg {10,12,20} in A2B10G10R10 = 0xC500C028. */
        static char rep[16384]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        unsigned px = 2914, py = 1930, ms = 3000; unsigned long long stats_a = 0;
        sscanf(cmd + 9, "%u %u %u %llx", &px, &py, &ms, &stats_a);
        uint64_t st0[8] = {0}, st1[8] = {0};
        if (stats_a) shvi_target_read(pid, stats_a, st0, sizeof st0);
        uint32_t tlo, thi; __asm__ __volatile__("rdtsc" : "=a"(tlo), "=d"(thi));
        const uint64_t tsc0 = ((uint64_t)thi << 32) | tlo;
        static const uint32_t XB[7] = {1u << 2, 1u << 3, 1u << 7, 1u << 8, 1u << 9 | 1u << 13, 1u << 11, 1u << 10 | 1u << 15};
        static const uint32_t YB[7] = {1u << 4, 1u << 5, 1u << 6, 1u << 8 | 1u << 12, 1u << 9, 1u << 10, 1u << 11 | 1u << 14};
        uint32_t tx = 0, ty = 0;
        for (int b = 0; b < 7; ++b) { if ((px & 127u) >> b & 1) tx ^= XB[b]; if ((py & 127u) >> b & 1) ty ^= YB[b]; }
        const uint64_t poff = ((uint64_t)(py >> 7) * 30u + (px >> 7)) * 0x10000ull + (tx ^ ty);
        const uint64_t cur_a = 0xebbb968ull, count_a = 0xebbbac4ull, table_a = 0xe7bee20ull;
        uint32_t count = 0; shvi_target_read(pid, count_a, &count, 4);
        if (count > 4) count = 4;
        uint64_t bufs[4] = {0};
        for (uint32_t i = 0; i < count; ++i) shvi_target_read(pid, table_a + (uint64_t)i * 32, &bufs[i], 8);
        PK("flipwatch: pixel (%u,%u) off %#llx | count %u bufs %#llx %#llx %#llx\n", px, py, (unsigned long long)poff,
           count, (unsigned long long)bufs[0], (unsigned long long)bufs[1], (unsigned long long)bufs[2]);
        struct timespec t0, tn; clock_gettime(CLOCK_MONOTONIC, &t0);
        uint32_t last_cur = 99, last_mask = 99, samples = 0, events = 0, flips = 0;
        uint64_t cur_since = 0, max_gap = 0;  /* longest stretch a current buffer lacked the panel */
        uint64_t missing_since = 0; int missing = 0;
        uint64_t total_missing_us = 0;
        for (;;) {
            clock_gettime(CLOCK_MONOTONIC, &tn);
            uint64_t us = (uint64_t)(tn.tv_sec - t0.tv_sec) * 1000000ull + (uint64_t)((tn.tv_nsec - t0.tv_nsec) / 1000);
            if (us > (uint64_t)ms * 1000ull) break;
            uint32_t cur = 0; shvi_target_read(pid, cur_a, &cur, 4);
            uint32_t mask = 0, vals[4] = {0};
            for (uint32_t i = 0; i < count; ++i) {
                shvi_target_read(pid, bufs[i] + poff, &vals[i], 4);
                if (vals[i] == 0xC500C028u) mask |= 1u << i;
            }
            ++samples;
            int has = cur < count && (mask >> cur & 1);
            if (!has && !missing) { missing = 1; missing_since = us; }
            if (has && missing) { missing = 0; uint64_t g = us - missing_since; total_missing_us += g; if (g > max_gap) max_gap = g; }
            if (cur != last_cur) { ++flips; cur_since = us; }
            if ((cur != last_cur || mask != last_mask) && events < 260) {
                PK("%8llu us cur=%u panel[", (unsigned long long)us, cur);
                for (uint32_t i = 0; i < count; ++i) PK("%c", mask >> i & 1 ? 'P' : '.');
                PK("] cur_px=%#x\n", cur < count ? vals[cur] : 0);
                ++events;
            }
            last_cur = cur, last_mask = mask;
        }
        if (missing) total_missing_us += (uint64_t)ms * 1000ull - missing_since;
        if (stats_a) {
            __asm__ __volatile__("rdtsc" : "=a"(tlo), "=d"(thi));
            const uint64_t tsc1 = ((uint64_t)thi << 32) | tlo;
            clock_gettime(CLOCK_MONOTONIC, &tn);
            const double el_us = (double)(tn.tv_sec - t0.tv_sec) * 1e6 + (double)(tn.tv_nsec - t0.tv_nsec) / 1e3;
            const double tpu = el_us > 0 ? (double)(tsc1 - tsc0) / el_us : 1.0;  /* TSC ticks per microsecond */
            shvi_target_read(pid, stats_a, st1, sizeof st1);
            PK("stats: tsc %.1f MHz | in window: paints %llu swaps %llu loops %llu refreshes %llu\n", tpu,
               (unsigned long long)(st1[0] - st0[0]), (unsigned long long)(st1[1] - st0[1]),
               (unsigned long long)(st1[2] - st0[2]), (unsigned long long)(st1[7] - st0[7]));
            PK("stats: paint last %.0f us, max %.0f us | pump max %.0f us | swap->paint-done max %.0f us (since load)\n",
               st1[3] / tpu, st1[4] / tpu, st1[5] / tpu, st1[6] / tpu);
        }
        (void)cur_since;
        PK("flipwatch: %u samples over %u ms, %u flips (%.1f/s), current buffer lacked the panel %llu us total "
           "(%.1f%%), longest gap %llu us\n", samples, ms, flips, flips * 1000.0 / ms,
           (unsigned long long)total_missing_us, total_missing_us / (ms * 10.0), (unsigned long long)max_gap);
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "w");
        if (o) { fprintf(o, "--- flipwatch\n%s", rep); fclose(o); }
        shvi_notify("shvi flipwatch done");
        return 0;
#undef PK
    }
    if (!strncmp(cmd, "vodump", 6) && cmd[6] != 'b') {
        /* Read-only: dump the resolved video-out globals so we can see the REAL flip dims/pitch/buffers
         * the CPU compositor is using. Addresses are the game's fixed-base (0x400000) data globals the
         * loader resolved (stable across launches). This does not touch the running runtime. */
        static char rep[8192]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        intptr_t base = kernel_dynlib_mapbase_addr(pid, 0);
        PK("vodump: pid %d base %#lx\n", pid, (unsigned long)base);
        uint64_t dims_a = 0xebbba84ull, count_a = 0xebbbac4ull, cur_a = 0xebbb968ull, table_a = 0xe7bee20ull;
        uint64_t wh = 0; uint32_t count = 0, cur = 0;
        shvi_target_read(pid, dims_a, &wh, 8);
        shvi_target_read(pid, count_a, &count, 4);
        shvi_target_read(pid, cur_a, &cur, 4);
        uint32_t w = (uint32_t)wh, h = (uint32_t)(wh >> 32);
        uint32_t pitch = (w + 127u) & ~127u;
        PK("vodump: dims raw %#llx -> w=%u h=%u | count=%u cur=%u | pitch(rup128)=%u\n",
           (unsigned long long)wh, w, h, count, cur, pitch);
        uint64_t prev = 0;
        for (uint32_t i = 0; i < count && i < 8; ++i) {
            uint64_t bv = 0;
            shvi_target_read(pid, table_a + (uint64_t)i * 32, &bv, 8);
            PK("vodump: buffers[%u] = %#llx", i, (unsigned long long)bv);
            if (i && prev && bv) {
                uint64_t span = bv > prev ? bv - prev : prev - bv;
                PK("  (|span from prev| = %#llx)", (unsigned long long)span);
            }
            PK("\n");
            prev = bv;
        }
        uint64_t tw = ((uint64_t)((w + 127u) & ~127u)) / 128u, th = ((uint64_t)((h + 127u) & ~127u)) / 128u;
        PK("vodump: GFX10 64K_R_X needs %llu tiles (%llux%llu) * 0x10000 = %#llx bytes\n",
           (unsigned long long)(tw * th), (unsigned long long)tw, (unsigned long long)th,
           (unsigned long long)(tw * th * 0x10000ull));
        if (count && cur < count) {
            uint64_t bv = 0; shvi_target_read(pid, table_a + (uint64_t)cur * 32, &bv, 8);
            uint8_t s16[16]; int rc = bv ? shvi_target_read(pid, bv, s16, 16) : -1;
            PK("vodump: front buf[cur=%u]=%#llx read rc=%d:", cur, (unsigned long long)bv, rc);
            if (rc == 0) for (int i = 0; i < 16; i++) PK(" %02x", s16[i]);
            PK("\n");
        }
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "a");
        if (o) { fprintf(o, "--- vodump\n%s", rep); fclose(o); }
        shvi_notify("shvi vodump done");
        return 0;
#undef PK
    }
    if (!strncmp(cmd, "vodumpbuf", 9)) {
        /* Read-only: copy the top 2 MiB (full-width 128px strip, tile-row 0) of the current scan-out
         * buffer to a file, so we can de-tile GTA's own frame off-console and recover the real swizzle. */
        uint64_t table_a = 0xe7bee20ull, cur_a = 0xebbb968ull;
        uint32_t cur = 0; shvi_target_read(pid, cur_a, &cur, 4);
        uint64_t bv = 0; shvi_target_read(pid, table_a + (uint64_t)cur * 32, &bv, 8);
        FILE *r = fopen(LOG_DIR "/memprobe.txt", "a");
        FILE *o = bv ? fopen(LOG_DIR "/vo_dump.bin", "wb") : NULL;
        if (!o) { if (r) { fprintf(r, "--- vodumpbuf\nfail bv=%#llx\n", (unsigned long long)bv); fclose(r); } return 0; }
        static uint8_t cbuf[65536];
        uint64_t total = 0x1fe0000ull; int fails = 0;  /* full 4K scan-out buffer */
        for (uint64_t off = 0; off < total; off += sizeof cbuf) {
            if (shvi_target_read(pid, bv + off, cbuf, sizeof cbuf)) { fails++; memset(cbuf, 0, sizeof cbuf); }
            fwrite(cbuf, 1, sizeof cbuf, o);
        }
        fclose(o);
        if (r) { fprintf(r, "--- vodumpbuf\nbuf[cur=%u]=%#llx dumped %#llx bytes -> vo_dump.bin (read fails=%d)\n",
                         cur, (unsigned long long)bv, (unsigned long long)total, fails); fclose(r); }
        shvi_notify("shvi vodumpbuf done");
        return 0;
    }
    if (!strncmp(cmd, "caveload", 8)) {
        /* NO-PTRACE RUNTIME LOAD. Install a code-cave stub that is BOTH a per-frame tick source and a
         * remote-call primitive (the cmd_seq/cmd_handler/fn_args/fn_ret block, like cavefn). Then drive
         * the stub to: cavefn-mmap the mod image span, kernel-copyin its segments + relocations, flip the
         * protections, run the CRT libc bootstrap + the C++ constructors, and finally call
         * shvi_ps5_runtime_start -- all with NO ptrace. The tick (signal_fn) stays OFF here: the runtime
         * is loaded and idle (like the proven standalone dry run), so this step cannot stall a frame. A
         * follow-up (caverun) builds the control page, spawns the runtime thread, and arms the tick to
         * make the overlay composite. Leaves /data/shvi/cave_run_layout.txt for that step. */
        static char rep[8192]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        do {
            intptr_t base = kernel_dynlib_mapbase_addr(pid, 0);
            uint64_t sc_addr = (uint64_t)base + 0x124F2D0ull;       /* SHVI_PS5_RVA_SCRIPT_CALL */
            uint64_t frame_cnt = (uint64_t)base + 0xE799614ull;     /* SHVI_PS5_RVA_FRAME_COUNT */
            PK("caveload: pid %d base %#lx script_call %#lx frame_cnt %#lx\n",
               pid, (unsigned long)base, (unsigned long)sc_addr, (unsigned long)frame_cnt);

            /* read the mod image */
            char modpath[256];
            if (!first_mod_path(modpath, sizeof modpath)) { PK("caveload: no mod image in %s\n", MODS_DIR); break; }
            size_t len = 0; uint8_t *elf = read_file(modpath, &len);
            if (!elf) { PK("caveload: cannot read %s\n", modpath); break; }
            PK("caveload: mod %s (%zu bytes)\n", modpath, len);

            /* find the biggest 0x00/0xCC code cave in the exec segment tail (same scan as caveon) */
            static uint8_t buf[65536];
            uint64_t window = 0x8F692DCull + 0x4000ull;
            uint64_t best_addr = 0, run_start = 0; size_t best_run = 0, run = 0;
            for (uint64_t off = 0; off < window; off += sizeof buf) {
                if (shvi_target_read(pid, (uint64_t)base + off, buf, sizeof buf)) {
                    if (run > best_run) { best_run = run; best_addr = run_start; } run = 0; continue;
                }
                for (size_t i = 0; i < sizeof buf; ++i) {
                    if (buf[i] == 0xCC || buf[i] == 0x00) { if (run == 0) run_start = (uint64_t)base + off + i; run++; }
                    else { if (run > best_run) { best_run = run; best_addr = run_start; } run = 0; }
                }
            }
            if (run > best_run) { best_run = run; best_addr = run_start; }
            if (best_run < 0x480 || !best_addr) { PK("caveload: no cave >=0x480B (biggest %zu); free(elf)\n", best_run); free(elf); break; }
            uint64_t cave = (best_addr + 0xFull) & ~0xFull;
            uint64_t stub = cave + 0x000, tramp = cave + 0x100, counter = cave + 0x180;
            cave_rc L = { cave + 0x300, cave + 0x304, cave + 0x308, cave + 0x318, cave + 0x348 };
            uint64_t signal_fn = cave + 0x350, frame_cnt_addr = cave + 0x358, cfg_addr = cave + 0x400;
            if (!(kernel_get_vmem_protection(pid, (intptr_t)cave, 0x1000) & PROT_EXEC)) {
                PK("caveload: cave %#lx NOT executable; bail\n", (unsigned long)cave); free(elf); break;
            }
            PK("caveload: cave %#lx run %zuB | stub %#lx tramp %#lx cmd_seq %#lx fn_args %#lx\n",
               (unsigned long)cave, best_run, (unsigned long)stub, (unsigned long)tramp,
               (unsigned long)L.cmd_seq, (unsigned long)L.fn_args);

            /* pre-restore any live prior hook so we read the true prologue */
            {
                FILE *rf = fopen(LOG_DIR "/cave_sc_orig.txt", "r");
                unsigned long long a = 0; unsigned int b[5]; int nb = 0;
                if (rf) { nb = fscanf(rf, "%llx %x %x %x %x %x", &a, &b[0], &b[1], &b[2], &b[3], &b[4]); fclose(rf); }
                if (nb == 6 && a == sc_addr) { uint8_t o[5]; for (int i = 0; i < 5; ++i) o[i] = (uint8_t)b[i];
                    shvi_target_write(pid, sc_addr, o, 5); PK("caveload: pre-restored prior hook\n"); }
            }
            uint8_t code[SHVI_DETOUR_MAX_TRAMP];
            if (shvi_target_read(pid, sc_addr, code, sizeof code)) { PK("caveload: read prologue failed\n"); free(elf); break; }
            shvi_detour d;
            if (shvi_detour_build(&d, sc_addr, code, stub, tramp) != 0 || d.patch_len != 5) {
                PK("caveload: detour build failed\n"); free(elf); break;
            }

            /* build the combined stub: run original (tramp) + heartbeat; optional tick (signal_fn, OFF
             * now); remote-call once per new cmd_seq. Entry rsp == 8 mod 16 (reached via jmp). */
            uint8_t s[256]; int n = 0;
#define D32(t) do { int32_t _d = (int32_t)((int64_t)(t) - (int64_t)(stub + n + 4)); memcpy(s + n, &_d, 4); n += 4; } while (0)
            s[n++] = 0x48; s[n++] = 0x83; s[n++] = 0xEC; s[n++] = 0x08;                 /* sub rsp,8 */
            s[n++] = 0xE8; { int32_t r = (int32_t)((int64_t)tramp - (int64_t)(stub + n + 4)); memcpy(s + n, &r, 4); n += 4; } /* call tramp */
            s[n++] = 0x48; s[n++] = 0x83; s[n++] = 0xC4; s[n++] = 0x08;                 /* add rsp,8 */
            s[n++] = 0x48; s[n++] = 0xFF; s[n++] = 0x05; D32(counter);                  /* incq [rip+counter] */
            s[n++] = 0x50;                                                              /* push rax (save sc result; ->0 mod16) */
            s[n++] = 0x48; s[n++] = 0x8B; s[n++] = 0x05; D32(signal_fn);                /* mov rax,[rip+signal_fn] */
            s[n++] = 0x48; s[n++] = 0x85; s[n++] = 0xC0;                                /* test rax,rax */
            s[n++] = 0x74; int je_tick = n; s[n++] = 0x00;                              /* jz skip_tick */
            s[n++] = 0x48; s[n++] = 0x8B; s[n++] = 0x0D; D32(frame_cnt_addr);           /* mov rcx,[rip+frame_cnt_addr] */
            s[n++] = 0x48; s[n++] = 0x8B; s[n++] = 0x39;                                /* mov rdi,[rcx] (frame id) */
            s[n++] = 0xFF; s[n++] = 0xD0;                                               /* call rax (signal_fn) */
            s[je_tick] = (int8_t)(n - (je_tick + 1));
            /* remote-call gate, ATOMIC so concurrent script_call threads can't double-invoke the handler:
             * claim the new seq with lock cmpxchg; only the thread that wins runs the call. */
            s[n++] = 0x8B; s[n++] = 0x05; D32(L.last_seq);                              /* mov eax,[rip+last_seq] (expected) */
            s[n++] = 0x8B; s[n++] = 0x15; D32(L.cmd_seq);                               /* mov edx,[rip+cmd_seq] (new) */
            s[n++] = 0x39; s[n++] = 0xD0;                                               /* cmp eax,edx */
            s[n++] = 0x74; int je_done1 = n; s[n++] = 0x00;                             /* je done (already current) */
            s[n++] = 0xF0; s[n++] = 0x0F; s[n++] = 0xB1; s[n++] = 0x15; D32(L.last_seq);/* lock cmpxchg [rip+last_seq],edx */
            s[n++] = 0x75; int jne_done = n; s[n++] = 0x00;                             /* jne done (lost the claim) */
            s[n++] = 0x48; s[n++] = 0x8B; s[n++] = 0x3D; D32(L.fn_args + 0x00);         /* mov rdi,[a0] */
            s[n++] = 0x48; s[n++] = 0x8B; s[n++] = 0x35; D32(L.fn_args + 0x08);         /* mov rsi,[a1] */
            s[n++] = 0x48; s[n++] = 0x8B; s[n++] = 0x15; D32(L.fn_args + 0x10);         /* mov rdx,[a2] */
            s[n++] = 0x48; s[n++] = 0x8B; s[n++] = 0x0D; D32(L.fn_args + 0x18);         /* mov rcx,[a3] */
            s[n++] = 0x4C; s[n++] = 0x8B; s[n++] = 0x05; D32(L.fn_args + 0x20);         /* mov r8,[a4] */
            s[n++] = 0x4C; s[n++] = 0x8B; s[n++] = 0x0D; D32(L.fn_args + 0x28);         /* mov r9,[a5] */
            s[n++] = 0xFF; s[n++] = 0x15; D32(L.cmd_handler);                           /* call [rip+cmd_handler] */
            s[n++] = 0x48; s[n++] = 0x89; s[n++] = 0x05; D32(L.fn_ret);                 /* mov [rip+fn_ret],rax */
            s[je_done1] = (int8_t)(n - (je_done1 + 1));
            s[jne_done] = (int8_t)(n - (jne_done + 1));
            s[n++] = 0x58;                                                              /* pop rax */
            s[n++] = 0xC3;                                                              /* ret */
#undef D32
            if (n > 0x100) { PK("caveload: stub %dB overran 0x100\n", n); free(elf); break; }

            /* write the stub + trampoline, zero the command/tick block, make the cave page RWX */
            uint8_t zb[0x80]; memset(zb, 0, sizeof zb);
            int w1 = shvi_target_write(pid, stub, s, (size_t)n);
            int w2 = shvi_target_write(pid, tramp, d.tramp, (size_t)d.tramp_len);
            uint64_t zero = 0; int w3 = shvi_target_write(pid, counter, &zero, 8);
            int w4 = shvi_target_write(pid, L.cmd_seq, zb, 0x60);                        /* cmd_seq..frame_cnt_addr */
            PK("caveload: wrote stub(%dB) rc=%d tramp(%dB) rc=%d counter rc=%d block rc=%d\n",
               n, w1, d.tramp_len, w2, w3, w4);
            if (w1 || w2 || w3 || w4) { PK("caveload: cave write failed; not patching\n"); free(elf); break; }
            /* seed the frame-counter address now (so caverun only needs to set signal_fn to arm the tick) */
            shvi_target_write(pid, frame_cnt_addr, &frame_cnt, 8);

            uint64_t cpage = cave & ~0x3FFFull;
            uint64_t cspan = ((cave + 0x460) - cpage + 0x3FFFull) & ~0x3FFFull;
            int wprot = kernel_set_vmem_protection(pid, (intptr_t)cpage, cspan, PROT_READ | PROT_WRITE | PROT_EXEC);
            int gprot = kernel_get_vmem_protection(pid, (intptr_t)cpage, 0x4000);
            PK("caveload: cave page %#lx span %#lx -> RWX rc=%d prot %#x\n",
               (unsigned long)cpage, (unsigned long)cspan, wprot, gprot);
            if (wprot || !(gprot & PROT_READ)) { PK("caveload: cave not R/W; not patching\n"); free(elf); break; }

            FILE *sf = fopen(LOG_DIR "/cave_sc_orig.txt", "w");
            if (sf) { fprintf(sf, "%llx %x %x %x %x %x\n", (unsigned long long)sc_addr,
                              code[0], code[1], code[2], code[3], code[4]); fclose(sf); }
            if (shvi_target_write(pid, sc_addr, d.patch, (size_t)d.patch_len)) { PK("caveload: entry patch failed\n"); free(elf); break; }
            PK("caveload: script_call hooked -> stub (remote-call primitive LIVE, tick OFF)\n");

            /* resolve the libc calls the loader needs (kernel dlsym, no ptrace) */
            uint64_t mmap_fn = (uint64_t)remote_resolve(pid, "mmap");
            uint64_t mprot_fn = (uint64_t)remote_resolve(pid, "mprotect");
            PK("caveload: mmap=%#lx mprotect=%#lx\n", (unsigned long)mmap_fn, (unsigned long)mprot_fn);
            if (!mmap_fn || !mprot_fn) { PK("caveload: mmap/mprotect unresolved\n"); free(elf); break; }

            /* ---- MAP the image (cavefn mmap + kernel copyin/reloc + mprotect) ---- */
            shvi_elf_image img; shvi_mapped_image m;
            int mrc = cave_map_image(pid, &L, mmap_fn, mprot_fn, elf, len, &img, &m, rep, sizeof rep, &at);
            if (mrc != 0) { PK("caveload: cave_map_image failed (%d)\n", mrc); free(elf); break; }
            PK("caveload: image mapped at base %#lx span %#llx (NO ptrace)\n",
               (unsigned long)m.base, (unsigned long long)m.span);

            /* sanity readback: first 8 bytes at the image base should be the ELF magic/header we copied */
            uint8_t hb[8] = {0};
            shvi_target_read(pid, m.base, hb, 8);
            PK("caveload: base readback %02x %02x %02x %02x %02x %02x %02x %02x\n",
               hb[0], hb[1], hb[2], hb[3], hb[4], hb[5], hb[6], hb[7]);

            uint64_t rt_start = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_start");
            uint64_t rt_live = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_live");
            uint64_t rt_crashed = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_crashed");
            if (!rt_start) { PK("caveload: no shvi_ps5_runtime_start export\n"); free(elf); break; }

            /* ---- CRT libc bootstrap (kernel, no ptrace) then run the C++ constructors via cavefn ---- */
            remote_ctx dummy; memset(&dummy, 0, sizeof dummy); dummy.pid = pid;
            int crc = shvi_image_crt_init(pid, &m, elf, len, &dummy);
            PK("caveload: crt_init rc=%d\n", crc);
            if (crc != 0) { PK("caveload: CRT bootstrap failed; not running ctors/start\n"); free(elf); break; }
            if (cave_run_init(pid, &L, &m, &img, rep, sizeof rep, &at) != 0) { PK("caveload: ctors failed\n"); free(elf); break; }

            /* ---- shvi_ps5_runtime_start(cfg): a zeroed config keeps the defaults ---- */
            uint8_t cfg[32]; memset(cfg, 0, sizeof cfg);
            if (shvi_target_write(pid, cfg_addr, cfg, sizeof cfg)) { PK("caveload: stage cfg failed\n"); free(elf); break; }
            int sok = 0;
            int64_t src = cavefn_call(pid, &L, rt_start, cfg_addr, 0, 0, 0, 0, 0, &sok);
            PK("caveload: shvi_ps5_runtime_start -> ok=%d rc=%lld (0 = SHVI_OK)\n", sok, (long long)src);

            /* liveness: how many scripts loaded, how many crashed */
            if (rt_live)    { int ok2 = 0; int64_t lv = cavefn_call(pid, &L, rt_live, 0, 0, 0, 0, 0, 0, &ok2);    PK("caveload: runtime_live -> %lld\n", (long long)lv); }
            if (rt_crashed) { int ok3 = 0; int64_t cr = cavefn_call(pid, &L, rt_crashed, 0, 0, 0, 0, 0, 0, &ok3); PK("caveload: runtime_crashed -> %lld\n", (long long)cr); }

            /* save the layout caverun needs (same session; no restart) */
            FILE *lf = fopen(LOG_DIR "/cave_run_layout.txt", "w");
            if (lf) {
                fprintf(lf, "base %llx\ncave %llx\nsignal_fn_slot %llx\nframe_cnt_addr %llx\n"
                            "cmd_seq %llx\nlast_seq %llx\ncmd_handler %llx\nfn_args %llx\nfn_ret %llx\n"
                            "image_base %llx\nimage_span %llx\n",
                        (unsigned long long)base, (unsigned long long)cave, (unsigned long long)signal_fn,
                        (unsigned long long)frame_cnt_addr, (unsigned long long)L.cmd_seq,
                        (unsigned long long)L.last_seq, (unsigned long long)L.cmd_handler,
                        (unsigned long long)L.fn_args, (unsigned long long)L.fn_ret,
                        (unsigned long long)m.base, (unsigned long long)m.span);
                fclose(lf);
            }
            PK("caveload: DONE. runtime loaded + idle; script_call still playable (tick OFF).\n");
            free(elf);
        } while (0);
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "a");
        if (o) { fprintf(o, "--- caveload\n%s", rep); fclose(o); }
        shvi_notify("shvi caveload done");
        return 0;
#undef PK
    }
    if (!strncmp(cmd, "cavegpu", 7)) {
        /* "cavegpu <ctrl_page> <next_try_addr> [reserve_kb]": hand GPU overlay memory to a runtime that is
         * ALREADY running (caverun ran without it), no restart. Allocates via cave_gpu_alloc, writes
         * gpu_mem_size then gpu_mem into the live control page, then zeroes the runtime's
         * g_gpuOverlayNextTry (the address comes from the mod's symtab) so its next tick retries the GPU
         * overlay init. Guarded: refuses unless next_try reads ~0 (the runtime's "gave up" value) and the
         * page's gpu_mem is still 0, so a wrong address is never written. */
        static char rep[2048]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        do {
            unsigned long long ctrl = 0, nt = 0; long rkb = -1;
            if (sscanf(cmd + 7, "%llx %llx %ld", &ctrl, &nt, &rkb) < 2 || !ctrl || !nt) { PK("cavegpu: usage cavegpu <ctrl> <next_try> [reserve_kb]\n"); break; }
            unsigned long long cave = 0, csq = 0, lsq = 0, chd = 0, fa = 0, fr = 0;
            FILE *lf = fopen(LOG_DIR "/cave_run_layout.txt", "r");
            if (!lf) { PK("cavegpu: no cave_run_layout.txt\n"); break; }
            char line[160];
            while (fgets(line, sizeof line, lf)) {
                sscanf(line, "cave %llx", &cave);       sscanf(line, "cmd_seq %llx", &csq);
                sscanf(line, "last_seq %llx", &lsq);    sscanf(line, "cmd_handler %llx", &chd);
                sscanf(line, "fn_args %llx", &fa);      sscanf(line, "fn_ret %llx", &fr);
            }
            fclose(lf);
            if (!cave || !csq) { PK("cavegpu: layout incomplete\n"); break; }
            cave_rc L = { csq, lsq, chd, fa, fr };
            const uint64_t off_mem = offsetof(shvi_ps5_control_page, gpu_mem), off_sz = offsetof(shvi_ps5_control_page, gpu_mem_size);
            uint64_t cur_mem = 1, cur_nt = 0;
            shvi_target_read(pid, ctrl + off_mem, &cur_mem, 8);
            shvi_target_read(pid, nt, &cur_nt, 8);
            PK("cavegpu: ctrl %#llx (+%#llx gpu_mem=%#llx) next_try %#llx = %#llx\n", ctrl, (unsigned long long)off_mem,
               (unsigned long long)cur_mem, nt, (unsigned long long)cur_nt);
            if (cur_mem != 0) { PK("cavegpu: ctrl already has gpu_mem; nothing to do\n"); break; }
            if (cur_nt != ~0ull) { PK("cavegpu: next_try is not ~0 (wrong address or runtime still retrying); refusing\n"); break; }
            char gl[256]; uint64_t gsz = 0, gva = 0;
            if (strstr(cmd, " mmap")) {
                /* Anonymous mmap (the pool the mod image itself came from: mapping it did NOT reduce the game's
                 * 2 MB flexible budget), then sceKernelMprotect to CPU RW + GPU R. Measures the flexible budget
                 * before/after and backs out (munmap) if the mapping turns out to come from that budget. */
                uint64_t avail_fn = (uint64_t)remote_resolve(pid, "sceKernelAvailableFlexibleMemorySize");
                uint64_t mmap_fn = (uint64_t)remote_resolve(pid, "mmap");
                uint64_t munmap_fn = (uint64_t)remote_resolve(pid, "munmap");
                uint64_t smp_fn = (uint64_t)remote_resolve(pid, "sceKernelMprotect");
                const uint64_t size = 0x10000ull + 2ull * 1024 * 256 * 4, out_a = cave + 0x470;
                uint64_t z = 0, before = 0, after = 0; int o1 = 0;
                shvi_target_write(pid, out_a, &z, 8); cavefn_call(pid, &L, avail_fn, out_a, 0, 0, 0, 0, 0, &o1);
                shvi_target_read(pid, out_a, &before, 8);
                int o2 = 0;
                int64_t va = cavefn_call(pid, &L, mmap_fn, 0, size, PROT_READ | PROT_WRITE, 0x1002, (uint64_t)-1, 0, &o2);
                PK("cavegpu: mmap %#llx -> ok %d va %#llx\n", (unsigned long long)size, o2, (unsigned long long)va);
                if (o2 && va > 0 && va != -1) {
                    int o3 = 0;
                    int64_t prc = smp_fn ? cavefn_call(pid, &L, smp_fn, (uint64_t)va, size, 0x13, 0, 0, 0, &o3) : -1;
                    int vprot = kernel_get_vmem_protection(pid, (intptr_t)va, 0x4000);
                    shvi_target_write(pid, out_a, &z, 8); cavefn_call(pid, &L, avail_fn, out_a, 0, 0, 0, 0, 0, &o1);
                    shvi_target_read(pid, out_a, &after, 8);
                    PK("cavegpu: sceKernelMprotect(CPU RW|GPU R) ok %d rc %#x | vmem prot %#x | flexible free %lluKB -> %lluKB\n",
                       o3, (unsigned)prc, vprot, (unsigned long long)(before / 1024), (unsigned long long)(after / 1024));
                    if (!o3 || (int32_t)prc != 0 || after + 0x10000 < before) {
                        int o4 = 0; cavefn_call(pid, &L, munmap_fn, (uint64_t)va, size, 0, 0, 0, 0, &o4);
                        PK("cavegpu: backing out (mprotect failed or it ate the game's budget); munmapped\n");
                    } else {
                        gva = (uint64_t)va, gsz = size;
                    }
                }
            } else {
                gva = cave_gpu_alloc(pid, &L, cave, rkb, &gsz, gl, sizeof gl);
                PK("cavegpu: %s", gl);
            }
            if (!gva) { PK("cavegpu: no memory taken; overlay stays on the CPU path\n"); break; }
            shvi_target_write(pid, ctrl + off_sz, &gsz, 8);
            shvi_target_write(pid, ctrl + off_mem, &gva, 8);
            uint64_t zero = 0;
            shvi_target_write(pid, nt, &zero, 8);
            PK("cavegpu: published gpu_mem %#llx size %#llx; runtime retry armed\n", (unsigned long long)gva, (unsigned long long)gsz);
        } while (0);
#undef PK
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "w");
        if (o) { fprintf(o, "--- cavegpu\n%s", rep); fclose(o); }
        shvi_notify("shvi cavegpu done");
        return 0;
    }
    if (!strncmp(cmd, "caverun", 7)) {
        /* ARM the runtime that caveload left resident+idle (same game session). Build the control page
         * (resolve this build's flip-buffer globals etc.), cavefn-mmap it into the game, publish it to the
         * runtime's ctrl global, spawn the decoupled compositor thread (scePthreadCreate ->
         * shvi_ps5_runtime_thread, which composites the overlay onto the live flip buffer each loop), and
         * finally point the cave tick slot at shvi_ps5_runtime_tick so every script_call frame runs the
         * engine frame on THIS game script thread (natives callable) once per frame id. The mod then ticks
         * and draws its dialogue; with no bridge it shows "(No bridge connected...)" -- visible proof. */
        static char rep[8192]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        do {
            unsigned long long base = 0, cave = 0, sig_slot = 0, fca = 0, csq = 0, lsq = 0, chd = 0,
                               fa = 0, fr = 0, imgbase = 0, imgspan = 0;
            FILE *lf = fopen(LOG_DIR "/cave_run_layout.txt", "r");
            if (!lf) { PK("caverun: no cave_run_layout.txt; run caveload first\n"); break; }
            char line[160];
            while (fgets(line, sizeof line, lf)) {
                sscanf(line, "base %llx", &base);                 sscanf(line, "cave %llx", &cave);
                sscanf(line, "signal_fn_slot %llx", &sig_slot);   sscanf(line, "frame_cnt_addr %llx", &fca);
                sscanf(line, "cmd_seq %llx", &csq);               sscanf(line, "last_seq %llx", &lsq);
                sscanf(line, "cmd_handler %llx", &chd);           sscanf(line, "fn_args %llx", &fa);
                sscanf(line, "fn_ret %llx", &fr);                 sscanf(line, "image_base %llx", &imgbase);
                sscanf(line, "image_span %llx", &imgspan);
            }
            fclose(lf);
            if (!base || !cave || !imgbase || !sig_slot || !csq) { PK("caverun: layout incomplete\n"); break; }
            cave_rc L = { csq, lsq, chd, fa, fr };
            PK("caverun: base %#llx cave %#llx image_base %#llx span %#llx sig_slot %#llx\n",
               base, cave, imgbase, imgspan, sig_slot);

            char modpath[256];
            if (!first_mod_path(modpath, sizeof modpath)) { PK("caverun: no mod image\n"); break; }
            size_t len = 0; uint8_t *elf = read_file(modpath, &len);
            if (!elf) { PK("caverun: cannot read mod\n"); break; }
            shvi_elf_image img;
            if (shvi_elf_parse(elf, len, &img) != 0) { PK("caverun: parse failed\n"); free(elf); break; }
            shvi_mapped_image m; memset(&m, 0, sizeof m); m.base = (uintptr_t)imgbase; m.span = imgspan;

            uint64_t rt_start  = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_start");
            uint64_t rt_frame  = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_frame");
            uint64_t rt_pad    = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_pad");
            uint64_t rt_draw   = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_draw_scaleform");
            uint64_t rt_thread = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_thread");
            uint64_t rt_tick   = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_tick");
            uint64_t ctrl_glob = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_ctrl");
            PK("caverun: rt_tick %#lx rt_thread %#lx ctrl_global %#lx\n",
               (unsigned long)rt_tick, (unsigned long)rt_thread, (unsigned long)ctrl_glob);
            if (!rt_start || !rt_frame || !rt_pad || !rt_draw || !rt_thread || !rt_tick || !ctrl_glob) {
                PK("caverun: a required runtime export is missing\n"); free(elf); break;
            }

            /* build + publish the control page */
            shvi_ps5_control_page cp;
            shvi_control_page_init(&cp, m.base, rt_start, rt_frame, rt_pad, rt_draw, base);
            resolve_game(pid, &m, &img, elf, base, &cp.profile);
            cp.usleep_fn = (uint64_t)remote_resolve(pid, "sceKernelUsleep");
            { intptr_t gp = remote_resolve(pid, "getpid"); uint8_t ins[2] = {0, 0};
              if (gp && !shvi_target_read(pid, (uint64_t)gp + 0xa, ins, 2) && ins[0] == 0x0f && ins[1] == 0x05)
                  cp.syscall_gate = (uint64_t)gp + 0xa; }
            PK("caverun: profile flip_table %#llx count %#llx cur %#llx dims %#llx | usleep %#llx gate %#llx\n",
               (unsigned long long)cp.profile.flip_buffer_table, (unsigned long long)cp.profile.flip_buffer_count,
               (unsigned long long)cp.profile.flip_current_index, (unsigned long long)cp.profile.flip_dims,
               (unsigned long long)cp.usleep_fn, (unsigned long long)cp.syscall_gate);

            /* GPU overlay memory (cave_gpu_alloc): lets the game's renderer draw the overlay, flicker-free. */
            PK("caverun: gfx_list %#llx idx %#llx lock %#llx acq %#llx rel %#llx txd %#llx\n",
               (unsigned long long)cp.profile.gfx_list, (unsigned long long)cp.profile.gfx_list_index,
               (unsigned long long)cp.profile.native_lock, (unsigned long long)cp.profile.native_lock_acquire,
               (unsigned long long)cp.profile.native_lock_release, (unsigned long long)cp.profile.txd_lookup);
            if (cp.profile.gfx_list && cp.profile.gfx_list_index && cp.profile.native_lock_acquire &&
                cp.profile.native_lock_release && cp.profile.txd_lookup) {
                char gl[256]; uint64_t gsz = 0;
                cp.gpu_mem = cave_gpu_alloc(pid, &L, cave, -1, &gsz, gl, sizeof gl);
                cp.gpu_mem_size = cp.gpu_mem ? gsz : 0;
                PK("caverun: %s", gl);
            }

            uint64_t mmap_fn = (uint64_t)remote_resolve(pid, "mmap");
            int ok = 0;
            int64_t ctrl = cavefn_call(pid, &L, mmap_fn, 0, 0x4000, PROT_READ | PROT_WRITE, 0x1002, (uint64_t)-1, 0, &ok);
            if (!ok || ctrl <= 0 || ctrl == -1) { PK("caverun: ctrl mmap failed ok=%d ret=%#llx\n", ok, (unsigned long long)ctrl); free(elf); break; }
            if (shvi_copyin(pid, &cp, (intptr_t)ctrl, sizeof cp)) { PK("caverun: copyin ctrl failed\n"); free(elf); break; }
            if (shvi_target_write(pid, ctrl_glob, &ctrl, 8)) { PK("caverun: publish ctrl_global failed\n"); free(elf); break; }
            PK("caverun: control page @%#lx published (%zu bytes)\n", (unsigned long)ctrl, sizeof cp);

            /* spawn the decoupled compositor thread (handle + name staged in the RWX cave tail) */
            uint64_t create = (uint64_t)remote_resolve(pid, "scePthreadCreate");
            uint64_t handle_addr = cave + 0x430, name_addr = cave + 0x440;
            uint64_t hz = 0; shvi_target_write(pid, handle_addr, &hz, 8);
            const char nm_rt[] = "lucia_rt"; shvi_target_write(pid, name_addr, nm_rt, sizeof nm_rt);
            int tok = 0;
            int64_t trc = cavefn_call(pid, &L, create, handle_addr, 0, rt_thread, (uint64_t)ctrl, name_addr, 0, &tok);
            uint64_t hv = 0; shvi_target_read(pid, handle_addr, &hv, 8);
            PK("caverun: scePthreadCreate(runtime_thread) ok=%d rc=%lld handle=%#llx\n",
               tok, (long long)trc, (unsigned long long)hv);

            /* ARM the tick: point the per-frame slot at shvi_ps5_runtime_tick. From now every script_call
             * frame runs the engine frame on this game script thread (natives callable) once per frame id. */
            if (shvi_target_write(pid, (uint64_t)sig_slot, &rt_tick, 8)) { PK("caverun: arm tick failed\n"); free(elf); break; }
            PK("caverun: TICK ARMED -> runtime_tick %#lx. Engine frame now runs per-frame (natives live).\n",
               (unsigned long)rt_tick);

            sleep(3); /* let it tick + composite a few seconds */
            uint64_t rt_live = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_live");
            uint64_t rt_crashed = shvi_image_export(&m, &img, elf, "shvi_ps5_runtime_crashed");
            if (rt_live)    { int o2 = 0; int64_t v = cavefn_call(pid, &L, rt_live, 0,0,0,0,0,0,&o2);    PK("caverun: runtime_live -> %lld\n", (long long)v); }
            if (rt_crashed) { int o3 = 0; int64_t v = cavefn_call(pid, &L, rt_crashed, 0,0,0,0,0,0,&o3); PK("caverun: runtime_crashed -> %lld\n", (long long)v); }
            uint64_t ctr = 0; shvi_target_read(pid, cave + 0x180, &ctr, 8);
            PK("caverun: heartbeat counter=%llu (stub alive)\n", (unsigned long long)ctr);
            PK("caverun: DONE. Overlay should show the mod dialogue (bridge offline message) in gameplay.\n");
            free(elf);
        } while (0);
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "a");
        if (o) { fprintf(o, "--- caverun\n%s", rep); fclose(o); }
        shvi_notify("shvi caverun done");
        return 0;
#undef PK
    }
    if (!strncmp(cmd, "caveon", 6) || !strncmp(cmd, "caveoff", 7) || !strncmp(cmd, "caveped", 7) ||
        !strncmp(cmd, "cavecmd", 7) || !strncmp(cmd, "cavefn", 6)) {
        /* Code-cave Lucia. Milestone 1 (caveon): a 21-byte heartbeat stub in an end-of-.text code cave,
         * hooked to the script_call entry with a 5-byte E9 rel32 (NO ptrace, NO mmap); it runs the original
         * script_call via a trampoline then bumps a counter. Milestone 2 (caveped): the stub ALSO calls the
         * PLAYER_PED_ID native handler each frame with a rage::ViNativeContext (on the game script thread,
         * which carries GtaThread TLS) and writes the result into the cave; if a sane ped handle comes back
         * and the game stays playable, native dispatch from the cave works. caveoff restores script_call. */
        static char rep[8192]; size_t at = 0;
#define PK(...) do { if (at < sizeof rep) at += (size_t)snprintf(rep + at, sizeof rep - at, __VA_ARGS__); } while (0)
        intptr_t base = kernel_dynlib_mapbase_addr(pid, 0);
        uint64_t sc_addr = (uint64_t)base + 0x124F2D0ull; /* SHVI_PS5_RVA_SCRIPT_CALL (01.002.001) */
        PK("cave: pid %d base %#lx script_call %#lx\n", pid, (unsigned long)base, (unsigned long)sc_addr);
        int is_off = !strncmp(cmd, "caveoff", 7);
        int want_native = !strncmp(cmd, "caveped", 7);
        int want_cmd = !strncmp(cmd, "cavecmd", 7);
        int want_fn = !strncmp(cmd, "cavefn", 6);
        const char *nm = is_off ? "caveoff" : want_fn ? "cavefn" : want_cmd ? "cavecmd" : want_native ? "caveped" : "caveon";
        do {
            if (is_off) {
                FILE *sf = fopen(LOG_DIR "/cave_sc_orig.txt", "r");
                unsigned long long a = 0; unsigned int b[5]; int nb = 0;
                if (sf) { nb = fscanf(sf, "%llx %x %x %x %x %x", &a, &b[0], &b[1], &b[2], &b[3], &b[4]); fclose(sf); }
                if (nb == 6 && a) {
                    uint8_t orig[5]; for (int i = 0; i < 5; ++i) orig[i] = (uint8_t)b[i];
                    int w = shvi_target_write(pid, (uint64_t)a, orig, 5);
                    PK("caveoff: restored 5 bytes @ %#llx rc=%d\n", a, w);
                } else {
                    PK("caveoff: no saved original (cave_sc_orig.txt)\n");
                }
                break;
            }
            /* caveon: find the biggest 0x00/0xCC padding run in the EXECUTABLE segment, including the
             * page-alignment tail just past SHVI_PS5_TEXT_SIZE (where the big caves live). Cap the window
             * a little past the text size so we stay in the exec segment's last page and don't wander
             * into RW zero regions. */
            static uint8_t buf[65536];
            uint64_t window = 0x8F692DCull + 0x4000ull; /* SHVI_PS5_TEXT_SIZE + one page of tail padding */
            uint64_t best_addr = 0, run_start = 0; size_t best_run = 0, run = 0;
            for (uint64_t off = 0; off < window; off += sizeof buf) {
                if (shvi_target_read(pid, (uint64_t)base + off, buf, sizeof buf)) {
                    if (run > best_run) { best_run = run; best_addr = run_start; } run = 0; continue;
                }
                for (size_t i = 0; i < sizeof buf; ++i) {
                    if (buf[i] == 0xCC || buf[i] == 0x00) { if (run == 0) run_start = (uint64_t)base + off + i; run++; }
                    else { if (run > best_run) { best_run = run; best_addr = run_start; } run = 0; }
                }
            }
            if (run > best_run) { best_run = run; best_addr = run_start; }
            if (best_run < 256 || !best_addr) { PK("caveon: no cave >=256B (biggest %zu)\n", best_run); break; }
            uint64_t cave = (best_addr + 0xFull) & ~0xFull; /* 16-align */
            uint64_t stub = cave + 0x00, tramp = cave + 0x80, counter = cave + 0x100;
            /* ViNativeContext in the cave: header {args*, ret*, argc, pad} at ctx+0, a[8] at +0x18,
             * r[4] at +0x58 (exactly native_call.h's shvi_vi_call layout). */
            uint64_t ctx = cave + 0x180;
            uint64_t ctx_args = ctx + 0x18, ctx_ret = ctx + 0x58; /* ret[0] = native result */
            uint64_t ped_handler = (uint64_t)base + 0x6C7C1D0ull; /* SHVI_PS5_RVA_PLAYER_PED_ID */
            /* Command ABI (cavecmd/cavefn): the Mac writes cmd_handler + (ctx.a[] for cavecmd, or
             * fn_args[] for cavefn), then bumps cmd_seq; the stub fires once per new seq. cavefn is the
             * no-ptrace remote-call: load rdi..r9 from fn_args, call [cmd_handler], store rax to fn_ret. */
            uint64_t cmd_seq = cave + 0x300, last_seq = cave + 0x304, cmd_handler = cave + 0x308;
            uint64_t fn_args = cave + 0x318, fn_ret = cave + 0x348; /* fn_args[6] then rax result */
            int cprot = kernel_get_vmem_protection(pid, (intptr_t)cave, 0x1000);
            PK("caveon: cave %#lx run %zu B prot %#x (need PROT_EXEC=%d)\n",
               (unsigned long)cave, best_run, cprot, PROT_EXEC);
            if (!(cprot & PROT_EXEC)) { PK("caveon: cave NOT executable; bail (would not run as code)\n"); break; }
            PK("caveon: cave %#lx run %zu B | stub %#lx tramp %#lx counter %#lx\n",
               (unsigned long)cave, best_run, (unsigned long)stub, (unsigned long)tramp, (unsigned long)counter);

            /* If a prior cave hook is live, script_call already holds the E9 patch. Restore the saved
             * original first, so we read the real prologue (and don't save patched bytes as "original"). */
            {
                FILE *rf = fopen(LOG_DIR "/cave_sc_orig.txt", "r");
                unsigned long long a = 0; unsigned int b[5]; int nb = 0;
                if (rf) { nb = fscanf(rf, "%llx %x %x %x %x %x", &a, &b[0], &b[1], &b[2], &b[3], &b[4]); fclose(rf); }
                if (nb == 6 && a == sc_addr) {
                    uint8_t o[5]; for (int i = 0; i < 5; ++i) o[i] = (uint8_t)b[i];
                    shvi_target_write(pid, sc_addr, o, 5);
                    PK("%s: pre-restored prior hook at %#lx\n", nm, (unsigned long)sc_addr);
                }
            }

            uint8_t code[SHVI_DETOUR_MAX_TRAMP];
            if (shvi_target_read(pid, sc_addr, code, sizeof code)) { PK("%s: read sc prologue failed\n", nm); break; }

            shvi_detour d;
            int rc = shvi_detour_build(&d, sc_addr, code, stub, tramp);
            if (rc != 0 || d.patch_len != 5) { PK("caveon: detour build rc=%d patch_len=%d\n", rc, d.patch_len); break; }

            /* hand-build the stub (mirrors shvi_ps5_scriptcall_thunk's stack phase). Heartbeat = 21 B;
             * caveped appends a PLAYER_PED_ID native call (push/pop rax saves script_call's result). */
            uint8_t s[128]; int n = 0;
            s[n++] = 0x48; s[n++] = 0x83; s[n++] = 0xEC; s[n++] = 0x08;      /* sub rsp,8 */
            { int32_t rel = (int32_t)((int64_t)tramp - (int64_t)(stub + n + 5)); /* call tramp */
              s[n++] = 0xE8; memcpy(s + n, &rel, 4); n += 4; }
            s[n++] = 0x48; s[n++] = 0x83; s[n++] = 0xC4; s[n++] = 0x08;      /* add rsp,8 */
            { int32_t disp = (int32_t)((int64_t)counter - (int64_t)(stub + n + 7)); /* incq [rip+counter] */
              s[n++] = 0x48; s[n++] = 0xFF; s[n++] = 0x05; memcpy(s + n, &disp, 4); n += 4; }
            if (want_fn) {
                /* No-ptrace remote call: once per new cmd_seq, load rdi..r9 from fn_args[0..5], call
                 * [cmd_handler], store rax to fn_ret. rip-disp32 = target - (stub + n_after_disp). */
                s[n++] = 0x50;                                              /* push rax (save sc result; 16-align) */
                s[n++] = 0x8B; s[n++] = 0x05; { int32_t d = (int32_t)((int64_t)cmd_seq  - (int64_t)(stub + n + 4)); memcpy(s + n, &d, 4); n += 4; } /* mov eax,[rip+cmd_seq] */
                s[n++] = 0x3B; s[n++] = 0x05; { int32_t d = (int32_t)((int64_t)last_seq - (int64_t)(stub + n + 4)); memcpy(s + n, &d, 4); n += 4; } /* cmp eax,[rip+last_seq] */
                s[n++] = 0x74; int je_at = n; s[n++] = 0x00;               /* je done */
                s[n++] = 0x89; s[n++] = 0x05; { int32_t d = (int32_t)((int64_t)last_seq - (int64_t)(stub + n + 4)); memcpy(s + n, &d, 4); n += 4; } /* mov [rip+last_seq],eax */
                s[n++] = 0x48; s[n++] = 0x8B; s[n++] = 0x3D; { int32_t d = (int32_t)((int64_t)(fn_args+0x00) - (int64_t)(stub + n + 4)); memcpy(s + n, &d, 4); n += 4; } /* mov rdi,[rip+a0] */
                s[n++] = 0x48; s[n++] = 0x8B; s[n++] = 0x35; { int32_t d = (int32_t)((int64_t)(fn_args+0x08) - (int64_t)(stub + n + 4)); memcpy(s + n, &d, 4); n += 4; } /* mov rsi,[rip+a1] */
                s[n++] = 0x48; s[n++] = 0x8B; s[n++] = 0x15; { int32_t d = (int32_t)((int64_t)(fn_args+0x10) - (int64_t)(stub + n + 4)); memcpy(s + n, &d, 4); n += 4; } /* mov rdx,[rip+a2] */
                s[n++] = 0x48; s[n++] = 0x8B; s[n++] = 0x0D; { int32_t d = (int32_t)((int64_t)(fn_args+0x18) - (int64_t)(stub + n + 4)); memcpy(s + n, &d, 4); n += 4; } /* mov rcx,[rip+a3] */
                s[n++] = 0x4C; s[n++] = 0x8B; s[n++] = 0x05; { int32_t d = (int32_t)((int64_t)(fn_args+0x20) - (int64_t)(stub + n + 4)); memcpy(s + n, &d, 4); n += 4; } /* mov r8,[rip+a4] */
                s[n++] = 0x4C; s[n++] = 0x8B; s[n++] = 0x0D; { int32_t d = (int32_t)((int64_t)(fn_args+0x28) - (int64_t)(stub + n + 4)); memcpy(s + n, &d, 4); n += 4; } /* mov r9,[rip+a5] */
                s[n++] = 0xFF; s[n++] = 0x15; { int32_t d = (int32_t)((int64_t)cmd_handler - (int64_t)(stub + n + 4)); memcpy(s + n, &d, 4); n += 4; } /* call [rip+cmd_handler] */
                s[n++] = 0x48; s[n++] = 0x89; s[n++] = 0x05; { int32_t d = (int32_t)((int64_t)fn_ret - (int64_t)(stub + n + 4)); memcpy(s + n, &d, 4); n += 4; } /* mov [rip+fn_ret],rax */
                int done_off = n;
                s[n++] = 0x58;                                              /* done: pop rax */
                s[je_at] = (int8_t)(done_off - (je_at + 1));
            } else if (want_cmd) {
                /* Command dispatch: fire the posted native once per new cmd_seq. rip-relative disp32 =
                 * target - (stub + n_after_disp). push/pop rax saves script_call's result + 16-aligns. */
                s[n++] = 0x50;                                              /* push rax */
                s[n++] = 0x8B; s[n++] = 0x05; { int32_t d1 = (int32_t)((int64_t)cmd_seq - (int64_t)(stub + n + 4)); memcpy(s + n, &d1, 4); n += 4; } /* mov eax,[rip+cmd_seq] */
                s[n++] = 0x3B; s[n++] = 0x05; { int32_t d2 = (int32_t)((int64_t)last_seq - (int64_t)(stub + n + 4)); memcpy(s + n, &d2, 4); n += 4; } /* cmp eax,[rip+last_seq] */
                s[n++] = 0x74; int je_at = n; s[n++] = 0x00;               /* je done (rel8, patched below) */
                s[n++] = 0x89; s[n++] = 0x05; { int32_t d3 = (int32_t)((int64_t)last_seq - (int64_t)(stub + n + 4)); memcpy(s + n, &d3, 4); n += 4; } /* mov [rip+last_seq],eax */
                s[n++] = 0x48; s[n++] = 0xBF; memcpy(s + n, &ctx, 8); n += 8; /* mov rdi, imm64(&ctx) */
                s[n++] = 0xFF; s[n++] = 0x15; { int32_t d4 = (int32_t)((int64_t)cmd_handler - (int64_t)(stub + n + 4)); memcpy(s + n, &d4, 4); n += 4; } /* call [rip+cmd_handler] */
                int done_off = n;
                s[n++] = 0x58;                                              /* done: pop rax */
                s[je_at] = (int8_t)(done_off - (je_at + 1));               /* patch je rel8 */
            } else if (want_native) {
                s[n++] = 0x50;                                              /* push rax (save sc result; 16-align) */
                s[n++] = 0x48; s[n++] = 0xBF; memcpy(s + n, &ctx, 8); n += 8; /* mov rdi, imm64(&ctx) */
                { int32_t rel = (int32_t)((int64_t)ped_handler - (int64_t)(stub + n + 5)); /* call PLAYER_PED_ID */
                  s[n++] = 0xE8; memcpy(s + n, &rel, 4); n += 4; }
                s[n++] = 0x58;                                              /* pop rax (restore sc result) */
            }
            s[n++] = 0xC3;                                                   /* ret */

            uint64_t zero = 0;
            int w1 = shvi_target_write(pid, stub, s, (size_t)n);
            int w2 = shvi_target_write(pid, tramp, d.tramp, (size_t)d.tramp_len);
            int w3 = shvi_target_write(pid, counter, &zero, 8);
            int w4 = 0, w5 = 0;
            if (want_native || want_cmd) {
                /* ViNativeContext: args=ctx_args, ret=ctx_ret, argc=0; arg/ret arrays zeroed. */
                uint8_t cb[0x78]; memset(cb, 0, sizeof cb);
                memcpy(cb + 0x00, &ctx_args, 8);
                memcpy(cb + 0x08, &ctx_ret, 8);
                /* argc (u32) at +0x10 stays 0 */
                w4 = shvi_target_write(pid, ctx, cb, sizeof cb);
            }
            if (want_cmd || want_fn) {
                /* zero the command block: cmd_seq,last_seq,cmd_handler,fn_args[6],fn_ret (cave+0x300..+0x350) */
                uint8_t zb[0x50]; memset(zb, 0, sizeof zb);
                w5 = shvi_target_write(pid, cmd_seq, zb, sizeof zb);
            }
            PK("%s: wrote stub(%d B) rc=%d, tramp(%d B) rc=%d, counter rc=%d, ctx rc=%d, cmd rc=%d\n",
               nm, n, w1, d.tramp_len, w2, w3, w4, w5);
            if (w1 || w2 || w3 || w4 || w5) { PK("%s: cave write failed; NOT patching entry\n", nm); break; }

            /* The cave page is execute-only (prot 0x4). The stub does DATA accesses into it -- the
             * trampoline's `jmp [rip+0]` reads its 8-byte target, the counter incq reads+writes, and the
             * native path reads/writes the ViNativeContext -- which fault on an X-only page. Make the cave
             * page R+W+X permanently so those succeed. */
            uint64_t hi = (want_cmd || want_fn) ? (cave + 0x360) : want_native ? (ctx + 0x80) : (counter + 8);
            uint64_t cpage = cave & ~0x3FFFull; /* 16 KiB PS5 page */
            uint64_t cspan = (hi - cpage + 0x3FFFull) & ~0x3FFFull;
            int wprot = kernel_set_vmem_protection(pid, (intptr_t)cpage, cspan, PROT_READ | PROT_WRITE | PROT_EXEC);
            int gprot = kernel_get_vmem_protection(pid, (intptr_t)cpage, 0x4000);
            PK("caveon: set cave page %#lx span %#lx RWX rc=%d -> prot now %#x\n",
               (unsigned long)cpage, (unsigned long)cspan, wprot, gprot);
            if (wprot || !(gprot & PROT_READ)) { PK("caveon: could not make cave readable; NOT patching entry\n"); break; }

            FILE *sf = fopen(LOG_DIR "/cave_sc_orig.txt", "w");
            if (sf) { fprintf(sf, "%llx %x %x %x %x %x\n", (unsigned long long)sc_addr,
                              code[0], code[1], code[2], code[3], code[4]); fclose(sf); }

            int wp = shvi_target_write(pid, sc_addr, d.patch, (size_t)d.patch_len); /* LIVE hot-patch */
            PK("caveon: patched entry %#lx -> stub rc=%d\n", (unsigned long)sc_addr, wp);
            if (wp) { PK("caveon: entry patch failed\n"); break; }

            if (want_fn || want_cmd) {
                /* Resolve a few libkernel functions (kernel reads, no ptrace) and write the cave layout so
                 * the Mac can post commands: write cmd_handler + args, then bump cmd_seq. */
                uint64_t mmap_fn = (uint64_t)remote_resolve(pid, "mmap");
                uint64_t mprot_fn = (uint64_t)remote_resolve(pid, "mprotect");
                PK("%s: layout cave=%#lx cmd_seq=%#lx cmd_handler=%#lx fn_args=%#lx fn_ret=%#lx ctx=%#lx\n",
                   nm, (unsigned long)cave, (unsigned long)cmd_seq, (unsigned long)cmd_handler,
                   (unsigned long)fn_args, (unsigned long)fn_ret, (unsigned long)ctx);
                PK("%s: resolved mmap=%#lx mprotect=%#lx\n", nm, (unsigned long)mmap_fn, (unsigned long)mprot_fn);
                FILE *lf = fopen(LOG_DIR "/cave_layout.txt", "w");
                if (lf) {
                    fprintf(lf, "cave %llx\ncmd_seq %llx\nlast_seq %llx\ncmd_handler %llx\nfn_args %llx\n"
                                "fn_ret %llx\nctx %llx\nctx_argc %llx\nctx_a %llx\nctx_ret %llx\n"
                                "mmap %llx\nmprotect %llx\nbase %llx\n",
                            (unsigned long long)cave, (unsigned long long)cmd_seq, (unsigned long long)last_seq,
                            (unsigned long long)cmd_handler, (unsigned long long)fn_args, (unsigned long long)fn_ret,
                            (unsigned long long)ctx, (unsigned long long)(ctx + 0x10), (unsigned long long)(ctx + 0x18),
                            (unsigned long long)ctx_ret, (unsigned long long)mmap_fn, (unsigned long long)mprot_fn,
                            (unsigned long long)base);
                    fclose(lf);
                }
            }

            if (want_fn) {
                /* Self-test the no-ptrace remote call: drive the stub to call mmap for a 1 MiB RW region,
                 * then prove the region is usable with a kernel write+readback. This is the primitive that
                 * replaces the ptrace remote-call engine (and thus unblocks loading the runtime image). */
                sleep(1); /* let the stub tick at least once first */
                uint64_t mmap_fn = (uint64_t)remote_resolve(pid, "mmap");
                uint64_t a[6] = { 0, 0x100000ull, 3 /* PROT_READ|WRITE */,
                                  0x1002ull /* MAP_ANON|MAP_PRIVATE (FreeBSD) */, (uint64_t)-1, 0 };
                int pa = shvi_target_write(pid, cmd_handler, &mmap_fn, 8);
                int pb = shvi_target_write(pid, fn_args, a, sizeof a);
                uint32_t one = 1;
                int pc = shvi_target_write(pid, cmd_seq, &one, 4); /* bump seq -> stub fires mmap once */
                PK("cavefn: posted mmap(1MiB,RW) handler=%#lx (writes rc %d/%d/%d); waiting...\n",
                   (unsigned long)mmap_fn, pa, pb, pc);
                sleep(2);
                uint64_t got = 0, lseq = 0; shvi_target_read(pid, fn_ret, &got, 8);
                shvi_target_read(pid, last_seq, &lseq, 4);
                PK("cavefn: last_seq=%llu, mmap -> %#lx\n", (unsigned long long)lseq, (unsigned long)got);
                if (got && got != (uint64_t)-1) {
                    uint64_t mark = 0x4C55434941303031ull /* 'LUCIA001' */, rb = 0;
                    int ww = shvi_target_write(pid, got, &mark, 8);
                    int rr2 = shvi_target_read(pid, got, &rb, 8);
                    PK("cavefn: region usable? wrote marker rc=%d readback %#llx rr=%d -> %s\n",
                       ww, (unsigned long long)rb, rr2, rb == mark ? "ALLOC OK (no ptrace!)" : "mismatch");
                }
            }
            for (int k = 0; k < 6; ++k) {
                sleep(1);
                uint64_t v = 0; shvi_target_read(pid, counter, &v, 8);
                if (want_native) {
                    uint64_t ped = 0; shvi_target_read(pid, ctx_ret, &ped, 8);
                    PK("  tick[%d] counter=%llu player_ped=%llu (%#llx)\n", k,
                       (unsigned long long)v, (unsigned long long)ped, (unsigned long long)ped);
                } else {
                    PK("  heartbeat[%d] counter=%llu\n", k, (unsigned long long)v);
                }
                FILE *cf = fopen(LOG_DIR "/cave_counter.txt", "w");
                if (cf) { fprintf(cf, "%llu\n", (unsigned long long)v); fclose(cf); }
            }
        } while (0);
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "a");
        if (o) { fprintf(o, "--- %s\n%s", nm, rep); fclose(o); }
        shvi_notify("shvi %s done", nm);
        return 0;
#undef PK
    }
    if (!strncmp(cmd, "attach", 6)) {
        static char rep[16384];
        remote_probe_attach(pid, !strncmp(cmd, "attachbare", 10) ? 4 : !strncmp(cmd, "attachfix", 9) ? 2 : !strncmp(cmd, "attachnames", 11) ? 3 : cmd[6] == '1', rep, sizeof rep);
        FILE *o = fopen(LOG_DIR "/memprobe.txt", "a");
        if (o) { fprintf(o, "--- %s", cmd); fputs(rep, o); fclose(o); }
        shvi_notify("shvi memprobe: %s done", cmd);
        return 0;
    }
    intptr_t avail_fn = remote_resolve(pid, "sceKernelAvailableFlexibleMemorySize");
    FILE *out = fopen(LOG_DIR "/memprobe.txt", "a");
    remote_ctx c;
    memset(&c, 0, sizeof c);
    if (remote_begin(&c, pid)) {
        remote_end(&c);
        if (out) { fprintf(out, "attach failed\n"); fclose(out); }
        return 1;
    }
    uint64_t before = memprobe_avail(&c, avail_fn);
    char what[96] = "measure";
    unsigned long kb = 0;
    if (!strncmp(cmd, "take", 4) && sscanf(cmd + 4, "%lu", &kb) == 1 && kb) {
        size_t len = ((size_t)kb * 1024 + 0x3FFF) & ~(size_t)0x3FFF;
        int ok = 0;
        int64_t a = remote_mmap(&c, len, PROT_READ | PROT_WRITE, &ok);
        if (ok && a) {
            FILE *sf = fopen(LOG_DIR "/memprobe_state.txt", "a");
            if (sf) { fprintf(sf, "%llx %zx\n", (unsigned long long)a, len); fclose(sf); }
            snprintf(what, sizeof what, "took %zu KB at %llx", len / 1024, (unsigned long long)a);
        } else {
            snprintf(what, sizeof what, "take %zu KB FAILED", len / 1024);
        }
    } else if (!strncmp(cmd, "free", 4)) {
        FILE *sf = fopen(LOG_DIR "/memprobe_state.txt", "r");
        unsigned long long a = 0;
        size_t len = 0, total = 0;
        int n = 0;
        while (sf && fscanf(sf, "%llx %zx", &a, &len) == 2) { remote_munmap(&c, (int64_t)a, len); total += len; ++n; }
        if (sf) fclose(sf);
        sf = fopen(LOG_DIR "/memprobe_state.txt", "w");
        if (sf) fclose(sf);
        snprintf(what, sizeof what, "freed %d block(s), %zu KB", n, total / 1024);
    }
    uint64_t after = memprobe_avail(&c, avail_fn);
    remote_end(&c);
    if (out) {
        fprintf(out, "%s | free flexible before %llu KB, after %llu KB\n", what, (unsigned long long)(before / 1024),
                (unsigned long long)(after / 1024));
        fclose(out);
    }
    shvi_notify("shvi memprobe: %s", what);
    return 0;
}

int
main(int argc, char *argv[]) {
    /* argv[1] may be a mode flag (--jit-selftest), else the process-name override. */
    const char *mode = NULL;
    int ai = 1;
    if (argc >= 2 && argv[1] && argv[1][0] == '-' && argv[1][1] == '-') {
        mode = argv[1];
        ai = 2;
    }
    const char *name = (argc > ai && argv[ai] && argv[ai][0]) ? argv[ai] : "eboot.bin";

    /* The ELF loader this payload is sent to (and Padpilot) streams the ELF with no argv. So the mode flag
     * above is unreachable that way. Build with -DSHVI_FORCE_JIT_SELFTEST for an image that always runs
     * the W^X self-test (shvi_jit_selftest.elf). */
#ifdef SHVI_FORCE_JIT_SELFTEST
    mode = "--jit-selftest";
#endif
#ifdef SHVI_FORCE_PREFLIGHT
    mode = "--preflight";
#endif
#ifdef SHVI_FORCE_MAP_IMAGE
    mode = "--map-image";
#endif
#ifdef SHVI_FORCE_RUN
    mode = "--run";
#endif
#ifdef SHVI_FORCE_MEMPROBE
    mode = "--memprobe";
#endif
#ifdef SHVI_FORCE_PROBETRAMP
    mode = "--probe-tramp";
#endif

    pid_t pid = find_game(name);
    if (pid < 0) {
        shvi_notify("shvi: game process not found");
        return 1;
    }

    if (mode && !strcmp(mode, "--memprobe")) return run_memprobe(pid);
    if (mode && !strcmp(mode, "--preflight")) {
        /* Read-only: prove the mod image's imports resolve against the game before any mapping. */
        return run_preflight(pid);
    }

    if (mode && !strcmp(mode, "--probe-tramp")) {
        /* Read-only: where can a tick trampoline land relative to the game's call-site? Leaves no state. */
        return run_probe_tramp(pid);
    }

    if (mode && !strcmp(mode, "--map-image")) {
        /* Map the mod image and run shvi_ps5_runtime_start inside the game (no hooks). */
        return run_map_image_retry(pid, 0);
    }

    if (mode && !strcmp(mode, "--run")) {
        /* Map and start the runtime. Also install the in-game hooks (pad, tick) and the control page. The
         * game then drives the menu. */
        return run_map_image_retry(pid, 1);
    }

    if (mode && !strcmp(mode, "--jit-selftest")) {
        /* Prove the W^X code-mapping primitive in the game, touching no game code. */
        int64_t val = 0;
        int rc = inject_jit_selftest(pid, &val);
        if (rc)
            shvi_notify("shvi: jit selftest failed (pid %d, rc %d)", pid, rc);
        else
            shvi_notify("shvi: jit selftest OK, stub returned %#llx (expect 0x5176), game alive",
                   (long long)(unsigned long long)val);
        return rc ? 3 : 0;
    }

    /* The payload creates the directory (it has fs access). The target only
     * opens the file. */
    mkdir("/data", 0777);
    if (mkdir(LOG_DIR, 0777) && errno != EEXIST) {
        shvi_notify("shvi: cannot create %s (errno %d)", LOG_DIR, errno);
        return 2;
    }

    char line[160];
    snprintf(line, sizeof(line), "hello from inside GTA VI pid=%d\n", pid);

    int64_t fd = -1;
    int rc = inject_write_line(pid, LOG_PATH, line, &fd);
    if (rc) {
        shvi_notify("shvi: injection failed (pid %d, rc %d)", pid, rc);
        return 3;
    }

    shvi_notify("shvi: injected into pid %d, wrote %s (fd %lld)", pid, LOG_PATH,
           (long long)fd);

    char mods[512];
    int nmods = list_mods(mods, sizeof(mods));
    if (nmods)
        shvi_notify("shvi: %d mod image(s) in %s: %s (mapping into the game: next milestone)",
               nmods, MODS_DIR, mods);
    else
        shvi_notify("shvi: no mod images in %s", MODS_DIR);
    return 0;
}
