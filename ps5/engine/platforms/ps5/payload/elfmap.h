/* scripthook-vi-ps5: pure ELF image analyzer.
 *
 * It parses a relocatable PS5 mod ELF (ET_DYN, x86-64) into a mapping plan. The console-side mapper
 * (imgmap) runs that plan against the game. The plan has the load segments and their final protections,
 * the relocations (R_X86_64_RELATIVE plus the symbolic GLOB_DAT/JUMP_SLOT/64 imports), an export lookup,
 * and the list of undefined imports to resolve against the game's modules.
 *
 * Pure C, with no PS5 headers (the detour.c model). It is deterministic and host-tested. It bounds-checks
 * every file offset against `len`. It checks every reloc offset against the computed span. It rejects an
 * offset that lies outside the image. So it refuses a malformed or hostile ELF. It does not map it.
 *
 * Built against the ps5-payload-sdk (GPLv3). No Sony SDK material.
 */
#ifndef SHVI_PS5_ELFMAP_H
#define SHVI_PS5_ELFMAP_H

#include <stdint.h>
#include <stddef.h>

/* Page-protection bits. They match the BSD/PS5 PROT_* values (imgmap passes seg.prot straight to
 * kernel_mprotect). They are defined here so the analyzer stays free of <sys/mman.h> and builds on the
 * host. */
#ifndef PROT_READ
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#endif

/* Relocation types this analyzer understands (x86-64). */
enum {
    SHVI_R_X86_64_64 = 1,
    SHVI_R_X86_64_GLOB_DAT = 6,
    SHVI_R_X86_64_JUMP_SLOT = 7,
    SHVI_R_X86_64_RELATIVE = 8
};

/* One PT_LOAD segment. `prot` is PROT_* derived from p_flags. */
typedef struct {
    uint64_t vaddr, foff, filesz, memsz;
    int prot;
} shvi_elf_seg;

/* A parsed image. It keeps the RELA/JMPREL/dynsym/dynstr locations as private file offsets for the
 * accessors below. Read them only through this header's functions. */
typedef struct {
    uint64_t span;          /* page-rounded max(vaddr+memsz) across PT_LOADs */
    shvi_elf_seg segs[8];
    int nseg;

    /* private: file offsets/counts of the dynamic tables (0 if absent) */
    uint64_t rela_off, rela_cnt;     /* DT_RELA / (DT_RELASZ / DT_RELAENT) */
    uint64_t jmprel_off, jmprel_cnt; /* DT_JMPREL / (DT_PLTRELSZ / entsize) */
    uint64_t symtab_off;             /* DT_SYMTAB (file offset) */
    uint64_t strtab_off, strtab_sz;  /* DT_STRTAB / DT_STRSZ */
    uint64_t syment;                 /* DT_SYMENT */
    uint64_t init_vaddr;             /* DT_INIT_ARRAY (image-relative vaddr; 0 if none) */
    int init_cnt;                    /* DT_INIT_ARRAYSZ / 8 */
    size_t len;                      /* the backing buffer length, for bounds checks */
} shvi_elf_image;

/* One decoded relocation. `name` is NULL for R_X86_64_RELATIVE, else points into `elf` (the dynstr
 * entry) for the symbolic types. */
typedef struct {
    uint64_t offset;
    uint32_t type;
    int64_t addend;
    const char *name;
    int weak;           /* 1 if `name`'s symbol has WEAK binding: unresolved is allowed (resolves to 0) */
} shvi_elf_reloc;

/* Parse `elf` (`len` bytes) into `out`. Returns 0, or negative:
 *   -1 bad args
 *   -2 not an ET_DYN x86-64 ELF64
 *   -3 a PT_LOAD / dynamic range lies outside `len`
 *   -4 more than 8 PT_LOADs
 * `out->span` is the page-rounded end of the highest PT_LOAD (lowest vaddr is 0 for a PIE). */
int shvi_elf_parse(const uint8_t *elf, size_t len, shvi_elf_image *out);

/* Total RELA + JMPREL entries. */
int shvi_elf_reloc_count(const shvi_elf_image *img);

/* Decode reloc `i` (0-based, RELA entries first then JMPREL) into `out`. Returns 0, or:
 *   -1 i out of range
 *   -2 out->offset lies outside img->span (reject, do not map)
 *   -3 unsupported reloc type */
int shvi_elf_reloc_at(const shvi_elf_image *img, const uint8_t *elf, int i, shvi_elf_reloc *out);

/* The image-relative vaddr (st_value) of the defined export `name`, or 0 if absent/undefined. */
uint64_t shvi_elf_find_export(const shvi_elf_image *img, const uint8_t *elf, const char *name);

/* Resolve `name` to its image-relative vaddr with the full section-header symbol table (.symtab). That
 * table includes the GLOBAL and LOCAL symbols the dynamic table omits. Returns 0 if `name` is absent.
 * This reaches the SDK CRT startup helpers and the libc-dispatch objects that _start would normally
 * initialize. */
uint64_t shvi_elf_find_any_symbol(const uint8_t *elf, size_t len, const char *name);

/* The image's DT_INIT_ARRAY (C++ static constructors). It sets *vaddr (image-relative) and *count (0 if
 * none). The mapper runs these in order, after the relocations and before the runtime entry point. Each
 * entry is an 8-byte function pointer. The RELATIVE relocations patch it to an absolute address at the
 * chosen base. Returns 0 (a count of 0 means there is nothing to run). */
int shvi_elf_init_array(const shvi_elf_image *img, uint64_t *vaddr, int *count);

/* Fill `names` with each distinct undefined-symbol name that a symbolic reloc references. Returns the
 * count. The count may exceed `max`, but it writes only `max` entries. */
int shvi_elf_imports(const shvi_elf_image *img, const uint8_t *elf, const char **names, int max);

#endif /* SHVI_PS5_ELFMAP_H */
