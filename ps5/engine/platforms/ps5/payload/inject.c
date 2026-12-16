/* Borrowed-thread remote execution for the injector. See inject.h.
 *
 * Technique (the known PS5/FreeBSD ptrace "pt_call" pattern):
 *   - Raise our own ucred (authid and all caps) only around each ptrace call.
 *     This uses the SDK's documented privilege-swap pattern. Restore the ucred after the call.
 *   - PT_ATTACH and waitpid stop the target.
 *   - Write a one-byte breakpoint (0xCC) at the target's ELF entry. That
 *     address is already executable, so it works as a return trampoline.
 *   - To call f(a0..a5): save the GPRs. Set rip = f. Put the args in rdi..r9. Push the
 *     trampoline as the return address on a 16-byte-aligned stack. Continue.
 *     Wait for the SIGTRAP when the call returns into the breakpoint.
 *     rax then holds the return value. Restore the saved GPRs after the call.
 *   - Stage the strings (the path and the line) in the target's own stack,
 *     well below rsp. That memory is already writable, so no new mapping is necessary.
 *
 * NOTE: not yet run on hardware. The structure follows known-good homebrew
 * tools. The first console run confirms the libkernel module basename and the
 * symbol names (see docs/CONSOLE.md).
 */
#include "inject.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include <sys/mman.h>
#include <stdio.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <machine/reg.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>

#include "dynsym.h"
#include "target.h"

/* ---- privilege-swapped ptrace (SDK privilege-swap pattern) --------------- */

static int
sys_ptrace(int request, pid_t pid, caddr_t addr, int data) {
    uint8_t privcaps[16];
    memset(privcaps, 0xff, sizeof(privcaps));
    pid_t mypid = getpid();
    uint8_t caps[16];
    uint64_t authid;
    int ret;

    if (!(authid = kernel_get_ucred_authid(mypid))) {
        return -1;
    }
    if (kernel_get_ucred_caps(mypid, caps)) {
        return -1;
    }
    if (kernel_set_ucred_authid(mypid, 0x4800000000010003l)) {
        return -1;
    }
    if (kernel_set_ucred_caps(mypid, privcaps)) {
        return -1;
    }

    ret = (int)__syscall(SYS_ptrace, request, pid, addr, data);

    kernel_set_ucred_authid(mypid, authid);
    kernel_set_ucred_caps(mypid, caps);
    return ret;
}

/* Target memory r/w is shared (target.h): shvi_target_read / shvi_target_write (the latter toggles
 * PROT_WRITE for a poke into a read-only page). */

/* ---- the remote-call engine ---------------------------------------------- */

static int fix_eintr_threads(pid_t pid, char *out, size_t n);

#define SHVI_SCRATCH_OFF 0x2000   /* stage strings this far below the saved rsp */

/* remote_ctx and the engine's prototypes live in inject.h. So imgmap.c can drive the same
 * attach / remote-call / detach pipeline. It does not re-implement ptrace. */

int
remote_begin(remote_ctx *c, pid_t pid) {
    memset(c, 0, sizeof(*c));
    c->pid = pid;

    if (sys_ptrace(PT_ATTACH, pid, 0, 0)) {
        klog_printf("shvi: PT_ATTACH failed (errno %d)\n", errno);
        return -1;
    }
    if (waitpid(pid, 0, 0) < 0) {
        klog_printf("shvi: waitpid after attach failed\n");
        sys_ptrace(PT_DETACH, pid, 0, 0);
        return -1;
    }
    c->attached = 1;
    if (0) { /* thread rewind disabled 2026-12-08: crashed the game twice */
        static char fx[8192];
        fx[0] = 0;
        int nf = fix_eintr_threads(pid, fx, sizeof fx);
        if (nf) klog_printf("shvi: attach: %d interrupted thread(s) rewound\n", nf);
        FILE *lf = fopen("/data/shvi/eintr_fix.txt", "a");
        if (lf) { fputs(fx, lf); fclose(lf); }
    }

    if (sys_ptrace(PT_GETREGS, pid, (caddr_t)&c->saved, 0)) {
        klog_printf("shvi: PT_GETREGS failed\n");
        return -1;
    }

    /* Trampoline: a byte at the ELF entry. We overwrite it with int3. */
    c->bp_addr = kernel_dynlib_entry_addr(pid, 0);
    if (!c->bp_addr) {
        klog_printf("shvi: no entry addr for pid %d\n", pid);
        return -1;
    }
    if (shvi_target_read(pid, (uint64_t)c->bp_addr, &c->bp_orig, 1)) {
        klog_printf("shvi: read trampoline byte failed\n");
        return -1;
    }
    uint8_t int3 = 0xCC;
    if (shvi_target_write(pid, (uint64_t)c->bp_addr, &int3, 1)) {
        klog_printf("shvi: set trampoline int3 failed\n");
        return -1;
    }
    c->bp_set = 1;

    c->scratch = (intptr_t)(c->saved.r_rsp - SHVI_SCRATCH_OFF);
    return 0;
}

/* Attaching stops every game thread. Threads blocked in a syscall wait come back with EINTR (rax 4, CF set,
 * rip just past the `syscall`), and GTA VI does not cope with that: its pause menu and map never open again
 * (found 2026-12-08: about 25 of 60 threads). So right after the attach, rewind every such thread to re-run
 * its syscall when the game resumes, as the kernel's own ERESTART path does: rip -= 2, rax = the syscall
 * number (read from the libkernel stub before it), r10 = rcx (the kernel keeps the caller's r10 in rcx).
 * Returns the number of threads rewound; `out` (may be NULL) gets one line per thread. */
static int
fix_eintr_threads(pid_t pid, char *out, size_t n) {
    size_t at = 0;
#define FX(...) do { if (out && at < n) at += (size_t)snprintf(out + at, n - at, __VA_ARGS__); } while (0)
    int nl = sys_ptrace(PT_GETNUMLWPS, pid, 0, 0);
    if (nl <= 0) { FX("eintr-fix: no lwps (%d)\n", nl); return 0; }
    static lwpid_t ids[512];
    int got = sys_ptrace(PT_GETLWPLIST, pid, (caddr_t)ids, nl > 512 ? 512 : nl);
    int fixed = 0;
    for (int i = 0; i < got && i < 512; ++i) {
        struct reg r;
        if (sys_ptrace(PT_GETREGS, ids[i], (caddr_t)&r, 0)) continue;
        if (r.r_rax != 4 || !(r.r_rflags & 1)) continue;          /* not an EINTR error return */
        uint8_t b[16];
        if (shvi_target_read(pid, (uint64_t)r.r_rip - 16, b, 16)) continue;
        if (b[14] != 0x0f || b[15] != 0x05) continue;              /* not right after a `syscall` */
        long num = -1;
        for (int k = 13; k >= 0 && num < 0; --k) {                 /* the stub's `mov $NUM, %eax/%rax` */
            if (k + 5 <= 14 && b[k] == 0xb8)
                num = (long)((uint32_t)b[k + 1] | (uint32_t)b[k + 2] << 8 | (uint32_t)b[k + 3] << 16 | (uint32_t)b[k + 4] << 24);
            else if (k + 7 <= 14 && b[k] == 0x48 && b[k + 1] == 0xc7 && b[k + 2] == 0xc0)
                num = (long)((uint32_t)b[k + 3] | (uint32_t)b[k + 4] << 8 | (uint32_t)b[k + 5] << 16 | (uint32_t)b[k + 6] << 24);
        }
        /* Which interrupted syscalls to re-run. Default: only the Sony semaphore and event-flag waits
         * (553 osem_wait, 542 evf_wait), whose wait simply starts over. NEVER 454: those are all
         * UMTX_OP_CV_WAIT, where the kernel has already released the user mutex, so a re-run releases it
         * twice and corrupts it (the likely cause of both crashes on 2026-12-08); EINTR there is a normal
         * spurious wake-up for libthr. /data/shvi/eintr_set.txt (numbers separated by spaces) overrides. */
        static long allow[16];
        static int nallow = -1;
        if (nallow < 0) {
            nallow = 0;
            FILE *af = fopen("/data/shvi/eintr_set.txt", "r");
            if (af) { long v; while (nallow < 16 && fscanf(af, "%ld", &v) == 1) if (v != 454) allow[nallow++] = v; fclose(af); }
            else { allow[nallow++] = 553; allow[nallow++] = 542; }
        }
        int ok = 0;
        for (int a = 0; a < nallow; ++a) if (allow[a] == num) ok = 1;
        if (num > 0 && !ok) {
            FX("eintr-fix: lwp %d syscall %ld at %#lx: left alone\n", ids[i], num, (unsigned long)r.r_rip);
            continue;
        }
        if (num <= 0 || num > 0x400) {
            FX("eintr-fix: lwp %d rip %#lx: no syscall number found (bytes %02x %02x %02x %02x %02x %02x %02x %02x), left alone\n",
               ids[i], (unsigned long)r.r_rip, b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13]);
            continue;
        }
        r.r_rip -= 2;
        r.r_rax = num;
        r.r_r10 = r.r_rcx;
        r.r_rflags &= ~1L;
        if (sys_ptrace(PT_SETREGS, ids[i], (caddr_t)&r, 0) == 0) {
            ++fixed;
            FX("eintr-fix: lwp %d rewound to re-run syscall %ld at %#lx (rdi %#lx rsi %#lx rdx %#lx r10 %#lx)\n", ids[i], num,
               (unsigned long)r.r_rip, (unsigned long)r.r_rdi, (unsigned long)r.r_rsi, (unsigned long)r.r_rdx,
               (unsigned long)r.r_r10);
        }
    }
    FX("eintr-fix: %d of %d threads rewound\n", fixed, got);
#undef FX
    return fixed;
}

/* lucia mod experiment: attach, describe the stopped thread and every LWP's rip, then detach WITHOUT
 * touching registers or running code. detach_addr1 = resume with (caddr_t)1 ("where it stopped", the
 * FreeBSD convention); 0 = the (caddr_t)0 remote_end uses. Writes a report into `out`. */
int
remote_probe_attach(pid_t pid, int detach_addr1, char *out, size_t n) {
    size_t at = 0;
#define PR(...) do { if (at < n) at += (size_t)snprintf(out + at, n - at, __VA_ARGS__); } while (0)
    if (sys_ptrace(PT_ATTACH, pid, 0, 0)) { PR("PT_ATTACH failed errno %d\n", errno); return -1; }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) { PR("waitpid failed\n"); sys_ptrace(PT_DETACH, pid, (caddr_t)1, 0); return -1; }
    PR("attached, wait status %#x\n", status);
    if (detach_addr1 == 2) { fix_eintr_threads(pid, out + at, n > at ? n - at : 0); at = strlen(out); }
    struct ptrace_lwpinfo li;
    memset(&li, 0, sizeof li);
    if (sys_ptrace(PT_LWPINFO, pid, (caddr_t)&li, sizeof li) == 0)
        PR("stopped lwp %d name '%s' event %d flags %#x syscall %u\n", li.pl_lwpid, li.pl_tdname, li.pl_event,
           li.pl_flags, li.pl_syscall_code);
    else
        PR("PT_LWPINFO failed errno %d\n", errno);
    struct reg r;
    if (sys_ptrace(PT_GETREGS, pid, (caddr_t)&r, 0) == 0)
        PR("regs: rip %#lx rax %#lx rsp %#lx\n", (unsigned long)r.r_rip, (unsigned long)r.r_rax, (unsigned long)r.r_rsp);
    int nl = sys_ptrace(PT_GETNUMLWPS, pid, 0, 0);
    PR("lwps: %d\n", nl);
    lwpid_t ids[256];
    /* bare mode (4): mirror ChronicInjector's edges exactly -- attach, one PT_LWPINFO already done
     * above, detach. Do NOT read any other LWP's registers. Tests whether touching all 60 threads
     * is itself what breaks the game, vs. the attach alone. */
    if (nl > 0 && detach_addr1 != 4) {
        int got = sys_ptrace(PT_GETLWPLIST, pid, (caddr_t)ids, nl > 256 ? 256 : nl);
        for (int i = 0; i < got && i < 256; ++i) {
            struct reg t;
            if (sys_ptrace(PT_GETREGS, ids[i], (caddr_t)&t, 0) != 0) continue;
            if (detach_addr1 != 3) {
                PR("  lwp %d rip %#lx rax %#lx\n", ids[i], (unsigned long)t.r_rip, (unsigned long)t.r_rax);
                continue;
            }
            /* names mode (read-only): thread name, interrupted or not, and the syscall it is in */
            struct ptrace_lwpinfo tl;
            memset(&tl, 0, sizeof tl);
            const char *nm = "?";
            if (sys_ptrace(PT_LWPINFO, ids[i], (caddr_t)&tl, sizeof tl) == 0) nm = tl.pl_tdname;
            long num = -1;
            uint8_t b[16];
            if (shvi_target_read(pid, (uint64_t)t.r_rip - 16, b, 16) == 0 && b[14] == 0x0f && b[15] == 0x05) {
                for (int k = 13; k >= 0 && num < 0; --k) {
                    if (k + 5 <= 14 && b[k] == 0xb8)
                        num = (long)((uint32_t)b[k + 1] | (uint32_t)b[k + 2] << 8 | (uint32_t)b[k + 3] << 16 | (uint32_t)b[k + 4] << 24);
                    else if (k + 7 <= 14 && b[k] == 0x48 && b[k + 1] == 0xc7 && b[k + 2] == 0xc0)
                        num = (long)((uint32_t)b[k + 3] | (uint32_t)b[k + 4] << 8 | (uint32_t)b[k + 5] << 16 | (uint32_t)b[k + 6] << 24);
                }
            }
            int eintr = t.r_rax == 4 && (t.r_rflags & 1);
            PR("  %s lwp %d '%s' sys %ld rip %#lx rdi %#lx rsi %#lx rdx %#lx rcx %#lx r8 %#lx\n", eintr ? "EINTR" : "  -  ",
               ids[i], nm, num, (unsigned long)t.r_rip, (unsigned long)t.r_rdi, (unsigned long)t.r_rsi,
               (unsigned long)t.r_rdx, (unsigned long)t.r_rcx, (unsigned long)t.r_r8);
        }
    }
    int drc = sys_ptrace(PT_DETACH, pid, detach_addr1 ? (caddr_t)1 : (caddr_t)0, 0);
    PR("detach(%s) -> %d\n", detach_addr1 ? "addr 1" : "addr 0", drc);
#undef PR
    return 0;
}

/* Restore everything and detach. Safe to call after a partial begin. */
void
remote_end(remote_ctx *c) {
    if (c->bp_set) {
        shvi_target_write(c->pid, (uint64_t)c->bp_addr, &c->bp_orig, 1);
    }
    if (c->attached) {
        sys_ptrace(PT_SETREGS, c->pid, (caddr_t)&c->saved, 0);
        sys_ptrace(PT_DETACH, c->pid, 0, 0);
    }
}

/* Call the target function `fn` with up to 6 integer args. It returns rax.
 * It sets *ok = 0 on failure. */
int64_t
remote_call(remote_ctx *c, intptr_t fn,
            uint64_t a0, uint64_t a1, uint64_t a2,
            uint64_t a3, uint64_t a4, uint64_t a5, int *ok) {
    struct reg r = c->saved;
    r.r_rip = fn;
    r.r_rdi = a0;
    r.r_rsi = a1;
    r.r_rdx = a2;
    r.r_rcx = a3;
    r.r_r8  = a4;
    r.r_r9  = a5;

    /* Align to 16 bytes. Then push the trampoline as the return address. After
     * `fn` returns, the CPU lands on the int3 (SysV: rsp%16 == 8 on entry). */
    uint64_t sp = c->stack_top ? (uint64_t)c->stack_top : (uint64_t)(c->scratch - 0x200);
    sp &= ~(uint64_t)0xF;
    sp -= 8;
    if (shvi_target_write(c->pid, (uint64_t)sp, &c->bp_addr, 8)) {
        *ok = 0;
        return -1;
    }
    r.r_rsp = (int64_t)sp;

    if (sys_ptrace(PT_SETREGS, c->pid, (caddr_t)&r, 0)) {
        *ok = 0;
        return -1;
    }
    if (sys_ptrace(PT_CONTINUE, c->pid, (caddr_t)1, 0)) {
        *ok = 0;
        return -1;
    }
    int status = 0;
    if (waitpid(c->pid, &status, 0) < 0) {
        *ok = 0;
        return -1;
    }

    struct reg after;
    if (sys_ptrace(PT_GETREGS, c->pid, (caddr_t)&after, 0)) {
        *ok = 0;
        return -1;
    }
    /* A return lands on the int3 at bp_addr (rip = bp_addr + 1, SIGTRAP). Any other result is a failed
     * call: a fault in the callee, or another signal. rax is then garbage, not a return value. */
    if (!WIFSTOPPED(status) || WSTOPSIG(status) != SIGTRAP || after.r_rip != c->bp_addr + 1) {
        klog_printf("shvi: remote call %#lx did not return: status %#x sig %d rip %#lx rsp %#lx\n",
                    (unsigned long)fn, status, WIFSTOPPED(status) ? WSTOPSIG(status) : -1,
                    (unsigned long)after.r_rip, (unsigned long)after.r_rsp);
        /* On a fault through a null or bad function pointer, the CPU has already pushed the caller's return
         * address. So [rsp] is the call site. Read a few stack words to find it. Subtract the image base
         * from the first word that lands in the image. This gives the bad offset. */
        uint64_t frame[6] = {0};
        if (!shvi_target_read(c->pid, (uint64_t)after.r_rsp, frame, sizeof(frame))) {
            klog_printf("shvi: remote call fault stack @%#lx: %#lx %#lx %#lx %#lx %#lx %#lx\n",
                        (unsigned long)after.r_rsp, (unsigned long)frame[0], (unsigned long)frame[1],
                        (unsigned long)frame[2], (unsigned long)frame[3], (unsigned long)frame[4],
                        (unsigned long)frame[5]);
        }
        *ok = 0;
        return -1;
    }
    *ok = 1;
    return (int64_t)after.r_rax;
}

/* ---- symbol resolution in the target ------------------------------------- *
 * The remote-call engine resolves libkernel functions (mmap, mprotect, open, ...). It uses the shared
 * game-module resolver (dynsym.h), which searches libkernel first, so these names resolve exactly as the
 * old libkernel-only table did, without a second copy of the module list. */

static intptr_t
resolve(pid_t pid, const char *sym) {
    return shvi_dlsym_game(pid, sym);
}

intptr_t
remote_resolve(pid_t pid, const char *sym) {
    return resolve(pid, sym);
}

/* ---- remote mmap/munmap convenience (resolve in libkernel, remote-call) --- */

int64_t
remote_mmap(remote_ctx *c, size_t len, int prot, int *ok) {
    *ok = 0;
    intptr_t fn = resolve(c->pid, "mmap");
    if (!fn) {
        return -1;
    }
    int rok = 0;
    int64_t addr = remote_call(c, fn, 0, len, (uint64_t)prot,
                               MAP_ANONYMOUS | MAP_PRIVATE, (uint64_t)-1, 0, &rok);
    if (!rok || addr == -1 || addr == 0) {
        klog_printf("shvi: remote mmap(len %#zx, prot %d) -> call ok %d, addr %#llx\n", len, prot, rok,
                    (unsigned long long)addr);
        return -1;
    }
    *ok = 1;
    return addr;
}

int64_t
remote_mmap_hint(remote_ctx *c, int64_t addr, size_t len, int prot, int *ok) {
    *ok = 0;
    intptr_t fn = resolve(c->pid, "mmap");
    if (!fn) {
        return -1;
    }
    /* A non-zero `addr` with no MAP_FIXED is an advisory hint. The kernel returns a free region at or
     * above it. It never overwrites anything. So this asks for memory NEAR a target address in a safe way.
     * It lands a reach-extending trampoline within +/-2 GiB of a game call-site. The caller checks the
     * returned address. It gives the region back (remote_munmap) if the region landed out of range. */
    int rok = 0;
    int64_t got = remote_call(c, fn, (uint64_t)addr, len, (uint64_t)prot,
                              MAP_ANONYMOUS | MAP_PRIVATE, (uint64_t)-1, 0, &rok);
    if (!rok || got == -1 || got == 0) {
        return -1;
    }
    *ok = 1;
    return got;
}

int64_t
remote_mmap_fixed(remote_ctx *c, int64_t addr, size_t len, int prot, int *ok) {
    *ok = 0;
    intptr_t fn = resolve(c->pid, "mmap");
    if (!fn) {
        return -1;
    }
    /* MAP_FIXED puts the mapping exactly at `addr`. It replaces anything already there. So the caller
     * MUST first confirm the range is unmapped (kernel_get_vmem_protection < 0). This lands a
     * reach-extending trampoline within +/-2 GiB of a game call-site. An addr of 0 (kernel-chosen, placed
     * high) cannot guarantee that range. */
    int rok = 0;
    int64_t got = remote_call(c, fn, (uint64_t)addr, len, (uint64_t)prot,
                              MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, (uint64_t)-1, 0, &rok);
    if (!rok || got == -1 || got == 0) {
        klog_printf("shvi: remote mmap_fixed(%#llx, len %#zx, prot %d) -> call ok %d, addr %#llx\n",
                    (unsigned long long)addr, len, prot, rok, (unsigned long long)got);
        return -1;
    }
    *ok = 1;
    return got;
}

void
remote_munmap(remote_ctx *c, int64_t addr, size_t len) {
    intptr_t fn = resolve(c->pid, "munmap");
    if (!fn) {
        return;
    }
    int rok = 0;
    remote_call(c, fn, (uint64_t)addr, len, 0, 0, 0, 0, &rok);
}

/* abs distance between two addresses */
static uint64_t
udist(uint64_t a, uint64_t b) {
    return a > b ? a - b : b - a;
}

/* Give a page back on its own attach/detach (an out-of-range hint, or a caller's failed stub write). */
static void
drop_near(pid_t pid, uint64_t addr, size_t len) {
    remote_ctx c;
    if (remote_begin(&c, pid) == 0) {
        remote_munmap(&c, (int64_t)addr, len);
    }
    remote_end(&c);
}

int64_t
shvi_remote_mmap_near(pid_t pid, uint64_t near, uint64_t reach, size_t len, int *ok) {
    *ok = 0;
    /* Clean mid-range hints, all within a rel32's span of a low call-site. They ascend, so the first free
     * one sits just above the game's own mappings. One hint is call-site-relative, for generality. */
    const uint64_t align = (uint64_t)len - 1;
    uint64_t hints[] = {
        0x10000000ull, 0x20000000ull, 0x08000000ull,
        (near + 0x01000000ull) & ~align,
        0x30000000ull, 0x48000000ull, 0x60000000ull,
    };
    for (size_t i = 0; i < sizeof(hints) / sizeof(hints[0]); ++i) {
        remote_ctx c;
        if (remote_begin(&c, pid)) {
            remote_end(&c);
            return -1;
        }
        int rok = 0;
        int64_t got = remote_mmap_hint(&c, (int64_t)hints[i], len, PROT_READ | PROT_WRITE, &rok);
        remote_end(&c);
        if (!rok) {
            klog_printf("shvi: mmap-near hint %#llx -> mmap failed\n", (unsigned long long)hints[i]);
            continue;
        }
        uint64_t d = udist((uint64_t)got, near);
        klog_printf("shvi: mmap-near hint %#llx -> %#llx (dist %#llx, %s)\n", (unsigned long long)hints[i],
                    (unsigned long long)got, (unsigned long long)d, d < reach ? "IN RANGE" : "too far");
        if (d >= reach) {
            drop_near(pid, (uint64_t)got, len);
            continue;
        }
        *ok = 1;
        return got;
    }
    klog_printf("shvi: mmap-near: kernel placed no page within %#llx of %#llx\n",
                (unsigned long long)reach, (unsigned long long)near);
    return -1;
}

int
remote_mprotect(remote_ctx *c, int64_t addr, size_t len, int prot) {
    intptr_t fn = resolve(c->pid, "mprotect");
    if (!fn) {
        klog_printf("shvi: resolve mprotect failed\n");
        return -1;
    }
    int rok = 0;
    int64_t rc = remote_call(c, fn, (uint64_t)addr, len, (uint64_t)prot, 0, 0, 0, &rok);
    if (!rok || rc != 0) {
        klog_printf("shvi: remote mprotect(%#llx, %#zx, %d) -> call ok %d, ret %lld\n",
                    (unsigned long long)addr, len, prot, rok, (long long)rc);
        return -1;
    }
    return 0;
}

/* ---- the milestone: write a line from inside the target ------------------ */

int
inject_write_line(pid_t pid, const char *path, const char *line,
                  int64_t *out_fd) {
    remote_ctx c;
    if (remote_begin(&c, pid)) {
        remote_end(&c);
        return -1;
    }

    intptr_t fn_open  = resolve(pid, "open");
    intptr_t fn_write = resolve(pid, "write");
    intptr_t fn_close = resolve(pid, "close");
    if (!fn_open || !fn_write || !fn_close) {
        klog_printf("shvi: resolve open/write/close failed (%p/%p/%p)\n",
                    (void *)fn_open, (void *)fn_write, (void *)fn_close);
        remote_end(&c);
        return -2;
    }

    /* Stage path and line in the target stack scratch area. */
    size_t path_len = strlen(path) + 1;
    size_t line_len = strlen(line);
    intptr_t path_addr = c.scratch;
    intptr_t line_addr = c.scratch + (intptr_t)path_len + 8;
    if (shvi_target_write(pid, (uint64_t)path_addr, path, path_len) ||
        shvi_target_write(pid, (uint64_t)line_addr, line, line_len)) {
        klog_printf("shvi: staging strings failed\n");
        remote_end(&c);
        return -3;
    }

    int ok = 0;
    int64_t fd = remote_call(&c, fn_open, (uint64_t)path_addr,
                             O_WRONLY | O_CREAT | O_APPEND, 0666, 0, 0, 0, &ok);
    if (!ok || fd < 0) {
        klog_printf("shvi: remote open failed (ok=%d fd=%lld)\n", ok,
                    (long long)fd);
        remote_end(&c);
        return -4;
    }

    int64_t wr = remote_call(&c, fn_write, (uint64_t)fd, (uint64_t)line_addr,
                             line_len, 0, 0, 0, &ok);
    (void)wr;
    remote_call(&c, fn_close, (uint64_t)fd, 0, 0, 0, 0, 0, &ok);

    if (out_fd) {
        *out_fd = fd;
    }
    remote_end(&c);
    return 0;
}

/* ---- W^X JIT self-test: map a page, make it executable via the kernel, run a stub --------------- */

int
inject_jit_selftest(pid_t pid, int64_t *out_val) {
    remote_ctx c;
    if (remote_begin(&c, pid)) {
        remote_end(&c);
        return -1;
    }

    intptr_t fn_mmap = resolve(pid, "mmap");
    intptr_t fn_munmap = resolve(pid, "munmap");
    if (!fn_mmap) {
        klog_printf("shvi: resolve mmap failed\n");
        remote_end(&c);
        return -2;
    }

    const size_t len = 0x4000;
    int ok = 0;
    int64_t addr = remote_call(&c, fn_mmap, 0, len, PROT_READ | PROT_WRITE,
                               MAP_ANONYMOUS | MAP_PRIVATE, (uint64_t)-1, 0, &ok);
    if (!ok || addr == -1 || addr == 0) {
        klog_printf("shvi: remote mmap failed (ok=%d addr=%#llx)\n", ok, (long long)addr);
        remote_end(&c);
        return -3;
    }

    /* mov eax, 0x5176 ; ret */
    static const uint8_t stub[] = {0xB8, 0x76, 0x51, 0x00, 0x00, 0xC3};
    if (shvi_copyin(pid, stub, (intptr_t)addr, sizeof(stub))) {
        klog_printf("shvi: copyin stub failed\n");
        remote_call(&c, fn_munmap, (uint64_t)addr, len, 0, 0, 0, 0, &ok);
        remote_end(&c);
        return -4;
    }

    /* Change the page to R-X through the kernel. The W^X syscall (mprotect) rejects PROT_EXEC on an
     * anonymous page. A kernel write of the page-table protection does not go through that check. */
    if (kernel_mprotect(pid, (intptr_t)addr, len, PROT_READ | PROT_EXEC)) {
        klog_printf("shvi: kernel_mprotect R-X failed\n");
        remote_call(&c, fn_munmap, (uint64_t)addr, len, 0, 0, 0, 0, &ok);
        remote_end(&c);
        return -5;
    }

    int64_t val = remote_call(&c, (intptr_t)addr, 0, 0, 0, 0, 0, 0, &ok);
    if (out_val) *out_val = val;

    if (fn_munmap) remote_call(&c, fn_munmap, (uint64_t)addr, len, 0, 0, 0, 0, &ok);
    remote_end(&c);
    return ok ? 0 : -6;
}
