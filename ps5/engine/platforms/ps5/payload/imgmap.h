/* scripthook-vi-ps5: remote image mapper.
 *
 * It runs an elfmap mapping plan against the running game. It remote-mmaps one RW region for the whole
 * image span. It copies each load segment in with kernel_proc_copyin. It applies the relocations at the
 * chosen base (RELATIVE -> base+addend; symbolic -> the game's resolved symbol, or 0 for a weak miss).
 * Then it changes each segment to its final protection. The executable segment uses kernel_mprotect.
 * This is the W^X primitive: a kernel page-table write that the mprotect syscall's PROT_EXEC veto cannot
 * block. The non-executable segments use the real mprotect syscall (remote_mprotect). So the kernel
 * splits the single vm_map entry, and nothing overwrites the exec protection (kernel_mprotect never
 * splits). The image stays resident.
 *
 * The C++ mod image carries static constructors (DT_INIT_ARRAY). shvi_image_run_init runs them on a
 * borrowed thread, after mapping and before the runtime entry point. Without this the runtime's globals
 * stay unconstructed. shvi_image_crt_init first bootstraps the SDK CRT's libc dispatch that the ELF entry
 * point would normally set up (imgmap never runs _start). Built against the ps5-payload-sdk (GPLv3).
 */
#ifndef SHVI_PS5_IMGMAP_H
#define SHVI_PS5_IMGMAP_H

#include <sys/types.h>
#include <stdint.h>
#include <stddef.h>

#include "elfmap.h"
#include "inject.h"

typedef struct {
    uintptr_t base;    /* where the image was mapped (remote mmap result) */
    uint64_t span;     /* page-rounded image span */
    int nunresolved;   /* non-weak symbolic relocations that did not resolve (0 on success) */
} shvi_mapped_image;

/* Map `elf` (`len` bytes) into process `pid` and leave it resident. It attaches only for the remote
 * mmap. The segment copy, the relocations, and the protection changes are kernel helpers that need no
 * ptrace. Returns 0. Returns negative on any failed step (a bad reloc, a non-weak unresolved symbol, or
 * a copyin or mprotect failure). On failure it unmaps the region, so nothing stays half-mapped. */
int shvi_map_image(pid_t pid, const uint8_t *elf, size_t len, shvi_mapped_image *out);

/* The absolute address of the image's exported symbol `name` (m->base + its image-relative vaddr), or
 * 0 if the image does not export it. For remote-calling entry points like shvi_ps5_runtime_start. */
uintptr_t shvi_image_export(const shvi_mapped_image *m, const shvi_elf_image *img,
                            const uint8_t *elf, const char *name);

/* Run the image's DT_INIT_ARRAY constructors in the target, on the already-open borrowed thread `c`, in
 * order. It reads each relocated function pointer from base+init_vaddr+i*8. Returns 0, or negative. */
int shvi_image_run_init(remote_ctx *c, const shvi_mapped_image *m, const shvi_elf_image *img);

/* Bootstrap the ps5-payload-sdk CRT's libc dispatch. The ELF entry point (_start) would set it up, but
 * imgmap skips it (imgmap runs only the init_array and the runtime entry, never _start). The SDK's libc
 * resolves functions at runtime into .bss pointers (ptr_syscall, vsnprintf, snprintf, ...). Without them
 * the first libc call inside runtime_start faults through a null pointer. This seeds `ptr_syscall` with
 * the game's own syscall gate (&sceKernelDlsym + 0xa, exactly as __crt_syscall_init computes it). Then it
 * remote-calls `__klog_init` to fill the klog/libc dispatch through that gate. It does NOT run
 * __kernel_init. That only wires up kernel read/write (rwpipe/kdata base from the elfldr payload_args),
 * which the mod runtime does not use. Returns 0, or negative if a symbol is missing or the call faults. */
int shvi_image_crt_init(pid_t pid, const shvi_mapped_image *m, const uint8_t *elf, size_t len,
                        remote_ctx *c);

#endif /* SHVI_PS5_IMGMAP_H */
