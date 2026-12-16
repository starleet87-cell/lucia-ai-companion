/* See target.h. The one copy of the payload's target-memory read/write. */
#include "target.h"

#include <sys/mman.h>

#include <ps5/kernel.h>
#include <ps5/mdbg.h>

/* The SDK's kernel_proc_copyin/copyout first try mdbg_copyin/mdbg_copyout. When that fails they fall back to a
 * per-page physical copy whose step is clamped to the TOTAL length instead of the remaining one
 * (`cmp r15, len; cmovae`), so a fallback call that spans pages copies a whole page on its last step: past the
 * end of the destination (copyin: it overwrote 764 published native offsets with loader heap bytes) or past
 * the end of our buffer (copyout). Proven on hardware 2026-12-02. These wrappers keep mdbg's one-call fast
 * path and never hand the fallback a range that crosses a page. */
int
shvi_copyin(pid_t pid, const void *buf, intptr_t addr, size_t len) {
    const uint8_t *s = (const uint8_t *)buf;
    if (len == 0) return 0;
    if (mdbg_copyin(pid, buf, addr, len) == 0) return 0;
    while (len) {
        size_t n = (size_t)shvi_page_piece((uint64_t)addr, len);
        if (kernel_proc_copyin(pid, s, addr, n)) return -1;
        s += n;
        addr += (intptr_t)n;
        len -= n;
    }
    return 0;
}

int
shvi_copyout(pid_t pid, intptr_t addr, void *buf, size_t len) {
    uint8_t *d = (uint8_t *)buf;
    if (len == 0) return 0;
    if (mdbg_copyout(pid, addr, buf, len) == 0) return 0;
    while (len) {
        size_t n = (size_t)shvi_page_piece((uint64_t)addr, len);
        if (kernel_proc_copyout(pid, addr, d, n)) return -1;
        d += n;
        addr += (intptr_t)n;
        len -= n;
    }
    return 0;
}

int
shvi_target_read(pid_t pid, uint64_t addr, void *buf, size_t len) {
    return shvi_copyout(pid, (intptr_t)addr, buf, len) ? -1 : 0;
}

int
shvi_target_write(pid_t pid, uint64_t addr, const void *buf, size_t len) {
    int prot = kernel_get_vmem_protection(pid, (intptr_t)addr, len);
    int added = 0;
    if (prot >= 0 && !(prot & PROT_WRITE)) {
        if (kernel_set_vmem_protection(pid, (intptr_t)addr, len, prot | PROT_WRITE)) {
            return -1;
        }
        added = 1;
    }
    int rc = shvi_copyin(pid, buf, (intptr_t)addr, len);
    if (added) {
        kernel_set_vmem_protection(pid, (intptr_t)addr, len, prot);
    }
    return rc ? -1 : 0;
}

uint32_t
shvi_target_rd32(pid_t pid, uint64_t addr) {
    uint32_t v = 0;
    shvi_copyout(pid, (intptr_t)addr, &v, sizeof(v));
    return v;
}

uint64_t
shvi_target_rd64(pid_t pid, uint64_t addr) {
    uint64_t v = 0;
    shvi_copyout(pid, (intptr_t)addr, &v, sizeof(v));
    return v;
}
