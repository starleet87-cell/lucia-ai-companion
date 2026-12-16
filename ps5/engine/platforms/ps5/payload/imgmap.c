/* Remote image mapper — see imgmap.h. It runs an elfmap plan against the game.
 *
 * Built against the ps5-payload-sdk (GPLv3).
 */
#include "imgmap.h"

#include <string.h>

#include <sys/mman.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>

#include "dynsym.h"
#include "target.h"

#define SHVI_PAGE 0x4000ull /* PS5 uses 16 KiB pages (the mod image's PT_LOAD align is 0x4000) */

static uint64_t
round_up_page(uint64_t v) {
    return (v + (SHVI_PAGE - 1)) & ~(SHVI_PAGE - 1);
}

/* Compute the value a relocation writes into its slot. On a non-weak unresolved symbol it sets *fail=1,
 * and the caller refuses the whole map. A weak unresolved symbol resolves to 0 and does not fail. */
static uint64_t
reloc_value(pid_t pid, uintptr_t base, const shvi_elf_reloc *r, int *fail) {
    if (r->type == SHVI_R_X86_64_RELATIVE) {
        return (uint64_t)base + (uint64_t)r->addend;
    }
    /* symbolic: GLOB_DAT / JUMP_SLOT / 64 */
    intptr_t a = r->name ? shvi_dlsym_game(pid, r->name) : 0;
    if (a == 0) {
        if (!r->weak) {
            *fail = 1;
            klog_printf("shvi: imgmap unresolved symbol %s\n", r->name ? r->name : "(null)");
        }
        return 0; /* weak miss -> 0 (the consumer null-checks) */
    }
    return (uint64_t)a + (uint64_t)r->addend;
}

int
shvi_map_image(pid_t pid, const uint8_t *elf, size_t len, shvi_mapped_image *out) {
    if (!elf || !out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));

    shvi_elf_image img;
    int pr = shvi_elf_parse(elf, len, &img);
    if (pr != 0) {
        klog_printf("shvi: imgmap parse failed (%d)\n", pr);
        return -2;
    }

    /* 1. Reserve the whole span as anonymous RW in the target (attach only for this remote call). */
    remote_ctx c;
    if (remote_begin(&c, pid)) {
        remote_end(&c);
        return -3;
    }
    int ok = 0;
    int64_t base = remote_mmap(&c, img.span, PROT_READ | PROT_WRITE, &ok);
    remote_end(&c);
    if (!ok) {
        klog_printf("shvi: imgmap remote mmap failed\n");
        return -4;
    }

    /* 2. Copy each load segment's file bytes to base+vaddr (BSS tail is already zero from the mmap). */
    for (int i = 0; i < img.nseg; i++) {
        const shvi_elf_seg *s = &img.segs[i];
        if (s->filesz &&
            shvi_copyin(pid, elf + s->foff, (intptr_t)(base + s->vaddr), s->filesz)) {
            klog_printf("shvi: imgmap copyin seg %d failed\n", i);
            goto fail_unmap;
        }
    }

    /* 3. Apply every relocation (all still writable: before the protection flip). */
    int total = shvi_elf_reloc_count(&img);
    int nunresolved = 0;
    for (int i = 0; i < total; i++) {
        shvi_elf_reloc r;
        int rc = shvi_elf_reloc_at(&img, elf, i, &r);
        if (rc != 0) {
            klog_printf("shvi: imgmap reloc %d rejected (%d)\n", i, rc);
            goto fail_unmap;
        }
        int fail = 0;
        uint64_t val = reloc_value(pid, (uintptr_t)base, &r, &fail);
        if (fail) {
            ++nunresolved;
        }
        if (shvi_copyin(pid, &val, (intptr_t)(base + r.offset), sizeof(val))) {
            klog_printf("shvi: imgmap reloc write %d failed\n", i);
            goto fail_unmap;
        }
    }
    if (nunresolved) {
        out->nunresolved = nunresolved;
        klog_printf("shvi: imgmap %d unresolved non-weak symbol(s); refusing\n", nunresolved);
        goto fail_unmap;
    }

    /* 4. Change each segment to its final protection. The whole image is ONE mmap, so it is ONE
     *    vm_map_entry. kernel_mprotect only rewrites that entry's single protection byte. It NEVER splits
     *    the entry (the SDK's kernel_set_vmem_protection helper walks the entries and writes a per-entry
     *    protection byte). So if every segment went through kernel_mprotect, each call would target the
     *    same big entry. The last call (a data RW) would overwrite the text's R-X. The constructor's first
     *    instruction fetch would then fault (SIGSEGV, rip at the function entry). A readback taken right
     *    after the text poke would still show R-X. The known-good ELF loader avoids this. It uses the REAL
     *    mprotect syscall for the non-executable segments. That syscall clips and splits the entry at the
     *    segment boundary and runs pmap_protect. It uses kernel_mprotect only for the executable segment.
     *    The real syscall rejects +EXEC on anon memory under W^X. The kernel page-table write does not. The
     *    text PT_LOAD is first. So it pokes the text R-X before the data mprotects split it off. This
     *    leaves the text isolated at R-X (R-X != RW, so the entry never re-coalesces with its data
     *    neighbour). Executable code never needs to stay writable after the relocations (already applied
     *    above while the whole span was RW). So drop PROT_WRITE from any executable segment. remote_mprotect
     *    needs the thread borrowed, so attach here. */
    remote_ctx pc;
    if (remote_begin(&pc, pid)) {
        remote_end(&pc);
        klog_printf("shvi: imgmap attach for protect failed\n");
        goto fail_unmap;
    }
    for (int i = 0; i < img.nseg; i++) {
        const shvi_elf_seg *s = &img.segs[i];
        uint64_t plen = round_up_page(s->memsz);
        int prot = s->prot;
        int perr;
        if (prot & PROT_EXEC) {
            prot &= ~PROT_WRITE;
            perr = kernel_mprotect(pid, (intptr_t)(base + s->vaddr), plen, prot); /* byte-poke -> R-X */
        } else {
            perr = remote_mprotect(&pc, (int64_t)(base + s->vaddr), plen, prot); /* real syscall -> splits */
        }
        if (perr) {
            klog_printf("shvi: imgmap mprotect seg %d (prot %d) failed\n", i, prot);
            remote_end(&pc);
            goto fail_unmap;
        }
        int got = kernel_get_vmem_protection(pid, (intptr_t)(base + s->vaddr), plen);
        klog_printf("shvi: imgmap seg %d vaddr %#llx len %#llx want prot %d -> readback %d\n", i,
                    (unsigned long long)s->vaddr, (unsigned long long)plen, prot, got);
    }
    remote_end(&pc);

    /* Verify the exec segment's R-X survived the later data mprotects. This is the bug the fix addresses:
     * a non-splitting poke let a data RW overwrite the whole entry. Re-read every executable segment now. */
    for (int i = 0; i < img.nseg; i++) {
        const shvi_elf_seg *s = &img.segs[i];
        if (!(s->prot & PROT_EXEC)) {
            continue;
        }
        int got = kernel_get_vmem_protection(pid, (intptr_t)(base + s->vaddr), round_up_page(s->memsz));
        klog_printf("shvi: imgmap post-protect exec seg %d vaddr %#llx -> readback %d (want 5)\n", i,
                    (unsigned long long)s->vaddr, got);
    }

    out->base = (uintptr_t)base;
    out->span = img.span;
    out->nunresolved = 0;
    return 0;

fail_unmap: {
    remote_ctx cc;
    if (!remote_begin(&cc, pid)) {
        remote_munmap(&cc, base, img.span);
    }
    remote_end(&cc);
    return -5;
}
}

uintptr_t
shvi_image_export(const shvi_mapped_image *m, const shvi_elf_image *img,
                  const uint8_t *elf, const char *name) {
    uint64_t v = shvi_elf_find_export(img, elf, name);
    return v ? (uintptr_t)(m->base + v) : 0;
}

int
shvi_image_run_init(remote_ctx *c, const shvi_mapped_image *m, const shvi_elf_image *img) {
    uint64_t init_vaddr = 0;
    int count = 0;
    shvi_elf_init_array(img, &init_vaddr, &count);
    for (int i = 0; i < count; i++) {
        uint64_t fn = 0;
        if (shvi_copyout(c->pid, (intptr_t)(m->base + init_vaddr + (uint64_t)i * 8),
                                &fn, sizeof(fn))) {
            klog_printf("shvi: imgmap read init[%d] failed\n", i);
            return -1;
        }
        if (!fn) {
            continue;
        }
        int ok = 0;
        remote_call(c, (intptr_t)fn, 0, 0, 0, 0, 0, 0, &ok);
        if (!ok) {
            klog_printf("shvi: imgmap init[%d] call failed\n", i);
            return -2;
        }
    }
    return 0;
}

/* Write the game address of `func` into the image's .bss dispatch pointer named `slot_sym`. It resolves
 * the slot's image-relative vaddr from .symtab. It resolves the function with the payload-side resolver
 * (shvi_dlsym_game, the same one that already filled the GOT). Then it pokes the address in with the
 * kernel. Returns 0, or negative. */
static int
seed_dispatch_ptr(pid_t pid, uintptr_t base, const uint8_t *elf, size_t len, const char *slot_sym,
                  const char *func) {
    uint64_t slot_v = shvi_elf_find_any_symbol(elf, len, slot_sym);
    if (!slot_v) {
        klog_printf("shvi: imgmap crt_init: dispatch slot %s not in .symtab\n", slot_sym);
        return -1;
    }
    intptr_t fn = shvi_dlsym_game(pid, func);
    if (!fn) {
        klog_printf("shvi: imgmap crt_init: resolve %s in game failed\n", func);
        return -1;
    }
    uint64_t v = (uint64_t)fn;
    if (shvi_copyin(pid, &v, (intptr_t)(base + slot_v), sizeof(v))) {
        klog_printf("shvi: imgmap crt_init: write %s slot failed\n", slot_sym);
        return -1;
    }
    return 0;
}

int
shvi_image_crt_init(pid_t pid, const shvi_mapped_image *m, const uint8_t *elf, size_t len,
                    remote_ctx *c) {
    (void)c;
    uint64_t ptr_syscall_v = shvi_elf_find_any_symbol(elf, len, "ptr_syscall");
    if (!ptr_syscall_v) {
        klog_printf("shvi: imgmap crt_init: ptr_syscall not in .symtab\n");
        return -1;
    }
    /* __crt_syscall_init sets ptr_syscall to (getpid + 0xa). That is the `syscall` instruction inside
     * libkernel's getpid wrapper. The image's kernel_dynlib_resolve `call`s it with a syscall number in
     * rax. Seed the same gate, so any SDK code that issues a raw syscall works without the elfldr
     * payload_args. */
    intptr_t getpid_addr = shvi_dlsym_game(pid, "getpid");
    if (!getpid_addr) {
        klog_printf("shvi: imgmap crt_init: getpid not found in game\n");
        return -2;
    }
    uint64_t gate = (uint64_t)getpid_addr + 0xa;
    uint8_t ins[2] = {0, 0};
    if (shvi_copyout(pid, (intptr_t)gate, ins, sizeof(ins)) || ins[0] != 0x0f || ins[1] != 0x05) {
        klog_printf("shvi: imgmap crt_init: gate getpid+0xa=%#llx not `syscall` (%02x %02x)\n",
                    (unsigned long long)gate, ins[0], ins[1]);
        return -2;
    }
    if (shvi_copyin(pid, &gate, (intptr_t)(m->base + ptr_syscall_v), sizeof(gate))) {
        klog_printf("shvi: imgmap crt_init: seed ptr_syscall failed\n");
        return -3;
    }
    /* __klog_init would fill the libc dispatch pointers by resolving them through the in-game
     * sys_dynlib_dlsym syscall. But that resolver fails for some names inside GTA VI. It stored 0 for
     * vsnprintf and bailed, so klog_printf still null-called. Seed the dispatch directly instead. Reuse
     * the payload-side resolver that already resolved every GOT import of this image. These are the symbols
     * __klog_init resolves (klog_printf and klog_perror use vsnprintf; snprintf, strerror, and __error
     * round it out). */
    if (seed_dispatch_ptr(pid, m->base, elf, len, "vsnprintf", "vsnprintf") ||
        seed_dispatch_ptr(pid, m->base, elf, len, "snprintf", "snprintf") ||
        seed_dispatch_ptr(pid, m->base, elf, len, "strerror", "strerror") ||
        seed_dispatch_ptr(pid, m->base, elf, len, "__error", "__error")) {
        return -4;
    }
    klog_printf("shvi: imgmap crt_init ok: ptr_syscall@%#llx = gate %#llx, libc dispatch seeded\n",
                (unsigned long long)(m->base + ptr_syscall_v), (unsigned long long)gate);
    return 0;
}
