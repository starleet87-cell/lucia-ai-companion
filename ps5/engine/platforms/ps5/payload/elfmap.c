/* Pure ELF image analyzer — see elfmap.h. No PS5 headers. It is deterministic and host-tested.
 *
 * It parses an ET_DYN x86-64 ELF64 (a PS5 mod image) into load segments, relocations, an export lookup,
 * and the undefined-import list. It bounds-checks every file offset against the buffer length. It checks
 * every relocation target against the page-rounded image span. So it refuses a malformed or hostile
 * image. It does not map it. Built against the ps5-payload-sdk (GPLv3).
 */
#include "elfmap.h"

#include <string.h>

/* ---- Elf64 constants ----------------------------------------------------- */
enum {
    ET_DYN = 3,
    EM_X86_64 = 62,
    PT_LOAD = 1,
    PT_DYNAMIC = 2,
    PF_X = 1,
    PF_W = 2,
    PF_R = 4,
    DT_NULL = 0,
    DT_PLTRELSZ = 2,
    DT_STRTAB = 5,
    DT_SYMTAB = 6,
    DT_RELA = 7,
    DT_RELASZ = 8,
    DT_RELAENT = 9,
    DT_STRSZ = 10,
    DT_SYMENT = 11,
    DT_JMPREL = 23,
    DT_INIT_ARRAY = 25,
    DT_INIT_ARRAYSZ = 27,
    SHN_UNDEF = 0,
    STB_WEAK = 2,
    ELF_PAGE = 0x1000
};

/* little-endian reads from a bounds-checked region */
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

/* true if [off, off+n) lies within [0, len) without overflow */
static int in_bounds(uint64_t off, uint64_t n, size_t len) {
    return n == 0 ? off <= len : (off <= len && n <= (uint64_t)len - off);
}

/* Map an image vaddr to a file offset via the PT_LOADs' file (filesz) ranges. Returns (uint64_t)-1 if
 * the vaddr is not backed by any segment's file content. */
static uint64_t vaddr_to_off(const shvi_elf_image *img, uint64_t vaddr) {
    for (int i = 0; i < img->nseg; i++) {
        const shvi_elf_seg *s = &img->segs[i];
        if (vaddr >= s->vaddr && vaddr < s->vaddr + s->filesz) {
            return s->foff + (vaddr - s->vaddr);
        }
    }
    return (uint64_t)-1;
}

int shvi_elf_parse(const uint8_t *elf, size_t len, shvi_elf_image *out) {
    if (!elf || !out || len < 64) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->len = len;

    /* ELF identity: magic, ELFCLASS64, ELFDATA2LSB */
    if (!(elf[0] == 0x7F && elf[1] == 'E' && elf[2] == 'L' && elf[3] == 'F') ||
        elf[4] != 2 || elf[5] != 1) {
        return -2;
    }
    if (rd16(elf + 16) != ET_DYN || rd16(elf + 18) != EM_X86_64) {
        return -2;
    }

    uint64_t phoff = rd64(elf + 32);
    uint16_t phentsize = rd16(elf + 54);
    uint16_t phnum = rd16(elf + 56);
    if (phentsize < 56 || !in_bounds(phoff, (uint64_t)phnum * phentsize, len)) {
        return -3;
    }

    uint64_t dyn_off = 0, dyn_sz = 0;
    uint64_t maxend = 0;

    for (uint16_t i = 0; i < phnum; i++) {
        const uint8_t *ph = elf + phoff + (uint64_t)i * phentsize;
        uint32_t p_type = rd32(ph + 0);
        uint32_t p_flags = rd32(ph + 4);
        uint64_t p_offset = rd64(ph + 8);
        uint64_t p_vaddr = rd64(ph + 16);
        uint64_t p_filesz = rd64(ph + 32);
        uint64_t p_memsz = rd64(ph + 40);

        if (p_type == PT_LOAD) {
            if (!in_bounds(p_offset, p_filesz, len)) {
                return -3;
            }
            if (out->nseg >= 8) {
                return -4;
            }
            shvi_elf_seg *s = &out->segs[out->nseg++];
            s->vaddr = p_vaddr;
            s->foff = p_offset;
            s->filesz = p_filesz;
            s->memsz = p_memsz;
            s->prot = ((p_flags & PF_R) ? PROT_READ : 0) |
                      ((p_flags & PF_W) ? PROT_WRITE : 0) |
                      ((p_flags & PF_X) ? PROT_EXEC : 0);
            uint64_t end = p_vaddr + p_memsz;
            if (end > maxend) {
                maxend = end;
            }
        } else if (p_type == PT_DYNAMIC) {
            if (!in_bounds(p_offset, p_filesz, len)) {
                return -3;
            }
            dyn_off = p_offset;
            dyn_sz = p_filesz;
        }
    }

    out->span = (maxend + (ELF_PAGE - 1)) & ~(uint64_t)(ELF_PAGE - 1);

    /* Walk the dynamic array (tag,val pairs until DT_NULL). The table pointers are vaddrs. Convert
     * them to file offsets now and store those. */
    uint64_t relasz = 0, relaent = 24, pltrelsz = 0, init_arraysz = 0;
    for (uint64_t o = 0; o + 16 <= dyn_sz; o += 16) {
        uint64_t tag = rd64(elf + dyn_off + o);
        uint64_t val = rd64(elf + dyn_off + o + 8);
        if (tag == DT_NULL) {
            break;
        }
        switch (tag) {
            case DT_SYMTAB:  out->symtab_off = vaddr_to_off(out, val); break;
            case DT_SYMENT:  out->syment = val; break;
            case DT_STRTAB:  out->strtab_off = vaddr_to_off(out, val); break;
            case DT_STRSZ:   out->strtab_sz = val; break;
            case DT_RELA:    out->rela_off = vaddr_to_off(out, val); break;
            case DT_RELASZ:  relasz = val; break;
            case DT_RELAENT: relaent = val; break;
            case DT_JMPREL:  out->jmprel_off = vaddr_to_off(out, val); break;
            case DT_PLTRELSZ: pltrelsz = val; break;
            case DT_INIT_ARRAY: out->init_vaddr = val; break;       /* kept as an image-relative vaddr */
            case DT_INIT_ARRAYSZ: init_arraysz = val; break;
            default: break;
        }
    }
    out->init_cnt = (int)(init_arraysz / 8);
    if (out->syment == 0) {
        out->syment = 24;
    }
    if (relaent == 0) {
        relaent = 24;
    }
    out->rela_cnt = relasz / relaent;
    out->jmprel_cnt = pltrelsz / 24;

    /* A referenced dynamic table is a malformed image if its vaddr did not map, or if its entries run
     * past the buffer. Refuse it. */
    if ((out->rela_cnt && (out->rela_off == (uint64_t)-1 ||
                           !in_bounds(out->rela_off, out->rela_cnt * 24, len))) ||
        (out->jmprel_cnt && (out->jmprel_off == (uint64_t)-1 ||
                             !in_bounds(out->jmprel_off, out->jmprel_cnt * 24, len))) ||
        (out->symtab_off == (uint64_t)-1) || (out->strtab_off == (uint64_t)-1)) {
        return -3;
    }
    return 0;
}

int shvi_elf_reloc_count(const shvi_elf_image *img) {
    return (int)(img->rela_cnt + img->jmprel_cnt);
}

int shvi_elf_init_array(const shvi_elf_image *img, uint64_t *vaddr, int *count) {
    if (vaddr) {
        *vaddr = img->init_vaddr;
    }
    if (count) {
        *count = img->init_cnt;
    }
    return 0;
}

/* Read the symbol name for symbol index `sym` from dynsym/dynstr. Returns NULL on any bounds failure.
 * It sets `defined` (optional) to non-zero when st_shndx != SHN_UNDEF. */
static const char *sym_name(const shvi_elf_image *img, const uint8_t *elf, uint32_t sym, int *defined) {
    uint64_t soff = img->symtab_off + (uint64_t)sym * img->syment;
    if (!in_bounds(soff, 24, img->len)) {
        return NULL;
    }
    uint32_t st_name = rd32(elf + soff);
    uint16_t st_shndx = rd16(elf + soff + 6);
    if (defined) {
        *defined = (st_shndx != SHN_UNDEF);
    }
    uint64_t noff = img->strtab_off + st_name;
    if (noff >= img->len) {
        return NULL;
    }
    return (const char *)(elf + noff);
}

int shvi_elf_reloc_at(const shvi_elf_image *img, const uint8_t *elf, int i, shvi_elf_reloc *out) {
    int total = shvi_elf_reloc_count(img);
    if (i < 0 || i >= total) {
        return -1;
    }
    uint64_t entry_off;
    if ((uint64_t)i < img->rela_cnt) {
        entry_off = img->rela_off + (uint64_t)i * 24;
    } else {
        entry_off = img->jmprel_off + (uint64_t)(i - (int)img->rela_cnt) * 24;
    }
    if (!in_bounds(entry_off, 24, img->len)) {
        return -1;
    }
    uint64_t r_offset = rd64(elf + entry_off);
    uint64_t r_info = rd64(elf + entry_off + 8);
    int64_t r_addend = (int64_t)rd64(elf + entry_off + 16);
    uint32_t type = (uint32_t)(r_info & 0xffffffffu);
    uint32_t sym = (uint32_t)(r_info >> 32);

    out->offset = r_offset;
    out->type = type;
    out->addend = r_addend;
    out->name = NULL;
    out->weak = 0;

    switch (type) {
        case SHVI_R_X86_64_RELATIVE:
            break;
        case SHVI_R_X86_64_GLOB_DAT:
        case SHVI_R_X86_64_JUMP_SLOT:
        case SHVI_R_X86_64_64: {
            out->name = sym_name(img, elf, sym, NULL);
            uint64_t soff = img->symtab_off + (uint64_t)sym * img->syment;
            if (in_bounds(soff, 24, img->len)) {
                uint8_t st_info = elf[soff + 4];
                out->weak = ((st_info >> 4) == STB_WEAK) ? 1 : 0;
            }
            break;
        }
        default:
            return -3;
    }

    /* The slot must lie wholly inside the mapped image. Reject it. Do not map it. */
    if (r_offset + 8 > img->span) {
        return -2;
    }
    return 0;
}

uint64_t shvi_elf_find_export(const shvi_elf_image *img, const uint8_t *elf, const char *name) {
    if (img->symtab_off >= img->strtab_off || img->syment == 0) {
        return 0;
    }
    /* The GNU dynamic layout puts .gnu.hash between .dynsym and .dynstr. So (strtab_off - symtab_off)
     * over-estimates the symbol count: it would walk the hash bytes as phantom symbols. That is only an
     * upper bound. Each candidate is validated: st_name must point inside the string table (DT_STRSZ),
     * which the hash bytes do not. */
    uint64_t nsym = (img->strtab_off - img->symtab_off) / img->syment;
    for (uint64_t s = 0; s < nsym; s++) {
        uint64_t soff = img->symtab_off + s * img->syment;
        if (!in_bounds(soff, 24, img->len)) {
            break;
        }
        uint32_t st_name = rd32(elf + soff);
        uint16_t st_shndx = rd16(elf + soff + 6);
        uint64_t st_value = rd64(elf + soff + 8);
        if (st_shndx == SHN_UNDEF || st_value == 0 || st_name == 0) {
            continue;
        }
        if (img->strtab_sz && st_name >= img->strtab_sz) {
            continue; /* name out of the string table: not a real symbol (hash bytes) */
        }
        uint64_t noff = img->strtab_off + st_name;
        if (noff >= img->len) {
            continue;
        }
        if (strcmp((const char *)(elf + noff), name) == 0) {
            return st_value;
        }
    }
    return 0;
}

uint64_t shvi_elf_find_any_symbol(const uint8_t *elf, size_t len, const char *name) {
    /* shvi_elf_find_export only sees the dynamic symbol table (DT_SYMTAB = .dynsym). That table carries
     * just the mod's exported entry points. The SDK CRT's startup helpers (__klog_init) and its
     * libc-dispatch objects (ptr_syscall) are GLOBAL/LOCAL symbols. They live only in the full .symtab.
     * So resolve those by walking the section headers for SHT_SYMTAB (type 2) and its linked string
     * table. Returns the symbol's image-relative vaddr (st_value), or 0 if not found. */
    if (!elf || len < 0x40) {
        return 0;
    }
    uint64_t shoff = rd64(elf + 0x28);
    uint16_t shentsize = rd16(elf + 0x3a);
    uint16_t shnum = rd16(elf + 0x3c);
    if (shoff == 0 || shentsize < 64) {
        return 0;
    }
    for (uint16_t i = 0; i < shnum; i++) {
        uint64_t sh = shoff + (uint64_t)i * shentsize;
        if (!in_bounds(sh, 64, len)) {
            break;
        }
        if (rd32(elf + sh + 4) != 2 /* SHT_SYMTAB */) {
            continue;
        }
        uint64_t symoff = rd64(elf + sh + 0x18);
        uint64_t symsz = rd64(elf + sh + 0x20);
        uint32_t link = rd32(elf + sh + 0x28);
        uint64_t entsz = rd64(elf + sh + 0x38);
        if (entsz == 0) {
            entsz = 24;
        }
        uint64_t strsh = shoff + (uint64_t)link * shentsize;
        if (!in_bounds(strsh, 64, len)) {
            continue;
        }
        uint64_t stroff = rd64(elf + strsh + 0x18);
        uint64_t strsz = rd64(elf + strsh + 0x20);
        uint64_t n = symsz / entsz;
        for (uint64_t s = 0; s < n; s++) {
            uint64_t so = symoff + s * entsz;
            if (!in_bounds(so, 24, len)) {
                break;
            }
            uint32_t st_name = rd32(elf + so);
            uint64_t st_value = rd64(elf + so + 8);
            if (st_name == 0 || st_value == 0) {
                continue;
            }
            if (strsz && st_name >= strsz) {
                continue;
            }
            uint64_t noff = stroff + st_name;
            if (noff >= len) {
                continue;
            }
            if (strcmp((const char *)(elf + noff), name) == 0) {
                return st_value;
            }
        }
    }
    return 0;
}

int shvi_elf_imports(const shvi_elf_image *img, const uint8_t *elf, const char **names, int max) {
    int count = 0;
    int total = shvi_elf_reloc_count(img);
    for (int i = 0; i < total; i++) {
        shvi_elf_reloc r;
        if (shvi_elf_reloc_at(img, elf, i, &r) != 0 || r.type == SHVI_R_X86_64_RELATIVE || !r.name) {
            continue;
        }
        /* only undefined imports: re-read the symbol's defined flag */
        uint64_t entry_off = ((uint64_t)i < img->rela_cnt)
                                 ? img->rela_off + (uint64_t)i * 24
                                 : img->jmprel_off + (uint64_t)(i - (int)img->rela_cnt) * 24;
        uint32_t sym = (uint32_t)(rd64(elf + entry_off + 8) >> 32);
        int defined = 0;
        const char *nm = sym_name(img, elf, sym, &defined);
        if (!nm || defined) {
            continue;
        }
        /* distinct only */
        int seen = 0;
        for (int k = 0; k < count && k < max; k++) {
            if (strcmp(names[k], nm) == 0) {
                seen = 1;
                break;
            }
        }
        if (seen) {
            continue;
        }
        if (count < max) {
            names[count] = nm;
        }
        count++;
    }
    return count;
}
