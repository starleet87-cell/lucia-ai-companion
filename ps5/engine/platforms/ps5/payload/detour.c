/* x86-64 inline detour engine. See detour.h. */
#include "detour.h"

#include <string.h>

/* ---- instruction length decode ------------------------------------------------------------------
 * A length-only decoder. It knows enough of the x86-64 encoding to walk a function prologue. It tells
 * whether an instruction carries a rip-relative displacement. It is not a full disassembler. It handles
 * the legacy prefixes, REX, one- and two-byte (0F) opcodes, ModRM/SIB/displacement, and immediates sized
 * from an opcode table. An unknown opcode returns 0, so the caller stops rather than miscount. */

enum { IMM_NONE = 0, IMM_1, IMM_2, IMM_4, IMM_Z /* 4, or 2 with 0x66 */, IMM_V /* 8 with REX.W, else IMM_Z */ };

/* The immediate size for a one-byte opcode that takes one. 0 means no immediate, or handled elsewhere. */
static int
imm_onebyte(uint8_t op) {
    switch (op) {
    case 0x04: case 0x0C: case 0x14: case 0x1C: case 0x24: case 0x2C: case 0x34: case 0x3C: /* alu al, ib */
    case 0xA8:                                                                               /* test al, ib */
    case 0x6A:                                                                               /* push ib */
    case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:  /* mov r8, ib */
    case 0xE4: case 0xE5: case 0xE6: case 0xE7: case 0xCD:
        return IMM_1;
    case 0x05: case 0x0D: case 0x15: case 0x1D: case 0x25: case 0x2D: case 0x35: case 0x3D: /* alu eax, iz */
    case 0xA9:                                                                               /* test eax, iz */
    case 0x68:                                                                               /* push iz */
    case 0xE8: case 0xE9:                                                                    /* call/jmp rel32 */
        return IMM_Z;
    case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF: /* mov r, iv */
        return IMM_V;
    case 0xC2:        /* ret iw */
        return IMM_2;
    case 0xEB:        /* jmp rel8 */
        return IMM_1;
    default:
        return IMM_NONE;
    }
}

/* Does a one-byte opcode use a ModRM byte? */
static int
has_modrm_onebyte(uint8_t op) {
    /* alu r/m groups 00..3D: the low 3 bits 0..3 use ModRM. */
    if (op <= 0x3D && (op & 0x07) <= 0x03) return 1;
    switch (op) {
    case 0x62: case 0x63:                                      /* movsxd */
    case 0x69: case 0x6B:                                      /* imul */
    case 0x80: case 0x81: case 0x82: case 0x83:                /* alu r/m, imm (group 1) */
    case 0x84: case 0x85: case 0x86: case 0x87:                /* test/xchg */
    case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8E: case 0x8F: /* mov/lea/pop */
    case 0xC0: case 0xC1:                                      /* shift r/m, imm8 (group 2) */
    case 0xC6: case 0xC7:                                      /* mov r/m, imm (group 11) */
    case 0xD0: case 0xD1: case 0xD2: case 0xD3:                /* shift group 2 */
    case 0xF6: case 0xF7:                                      /* group 3 (test/not/neg/mul/div) */
    case 0xFE: case 0xFF:                                      /* inc/dec, call/jmp/push group */
        return 1;
    default:
        return 0;
    }
}

/* group-1/3/11 immediate contributions (ModRM opcodes whose imm size depends on the opcode). */
static int
imm_for_modrm_onebyte(uint8_t op, int operand16, int rexw) {
    switch (op) {
    case 0x80: case 0x82: case 0x83: /* alu r/m, ib */
    case 0xC0: case 0xC1:            /* shift r/m, ib */
    case 0x6B:                       /* imul r, r/m, ib */
        return 1;
    case 0x81: /* alu r/m, iz */
    case 0x69: /* imul r, r/m, iz */
        return operand16 ? 2 : 4;
    case 0xC6:
        return 1;
    case 0xC7:
        return operand16 ? 2 : 4;
    default:
        (void)rexw;
        return 0;
    }
}

/* Two-byte (0F xx) opcodes that use ModRM. This covers the common data-movement and arithmetic range,
 * plus the ones a prologue might contain. Rare 0F opcodes without ModRM (e.g. 0F 05 syscall) are handled
 * below. */
static int
has_modrm_twobyte(uint8_t op) {
    switch (op) {
    case 0x05:  /* syscall */
    case 0x0B:  /* ud2 */
    case 0x77:  /* emms */
    case 0xA2:  /* cpuid */
        return 0;
    default:
        return 1; /* most of them take ModRM (mov, movzx/sx, cmov, setcc, arithmetic, SSE) */
    }
}

int
shvi_x86_len(const uint8_t* p, int max, int* disp_off) {
    if (disp_off) *disp_off = -1;
    int i = 0;
    int operand16 = 0, rex = 0, rexw = 0;

    /* legacy prefixes */
    for (; i < max; ++i) {
        uint8_t b = p[i];
        if (b == 0x66) { operand16 = 1; continue; }
        if (b == 0x67 || b == 0xF0 || b == 0xF2 || b == 0xF3 || b == 0x2E || b == 0x36 || b == 0x3E ||
            b == 0x26 || b == 0x64 || b == 0x65)
            continue;
        break;
    }
    if (i >= max) return 0;

    /* REX */
    if ((p[i] & 0xF0) == 0x40) {
        rex = p[i];
        rexw = (rex & 8) != 0;
        ++i;
        if (i >= max) return 0;
    }

    int twobyte = 0;
    uint8_t op = p[i++];
    if (op == 0x0F) {
        twobyte = 1;
        if (i >= max) return 0;
        op = p[i++];
        /* three-byte escapes 0F 38 / 0F 3A: one more opcode byte, then ModRM. */
        if (op == 0x38 || op == 0x3A) {
            if (i >= max) return 0;
            op = p[i++];
            goto modrm;  /* ModRM follows */
        }
    }

    {
        int uses_modrm = twobyte ? has_modrm_twobyte(op) : has_modrm_onebyte(op);
        if (!uses_modrm) {
            int imm = 0;
            if (!twobyte) {
                int code = imm_onebyte(op);
                if (code == IMM_1) imm = 1;
                else if (code == IMM_2) imm = 2;
                else if (code == IMM_4) imm = 4;
                else if (code == IMM_Z) imm = operand16 ? 2 : 4;
                else if (code == IMM_V) imm = rexw ? 8 : (operand16 ? 2 : 4);
            }
            i += imm;
            return (i <= max) ? i : 0;
        }
    }

modrm : {
    if (i >= max) return 0;
    uint8_t modrm = p[i++];
    int mod = modrm >> 6, rm = modrm & 7;
    int has_sib = 0, dispsz = 0, riprel = 0;

    if (mod != 3) {
        if (rm == 4) has_sib = 1;
        if (mod == 0) {
            if (rm == 5) { dispsz = 4; riprel = 1; }  /* [rip + disp32] */
            else if (has_sib) {
                if (i >= max) return 0;
                uint8_t sib = p[i];
                if ((sib & 7) == 5) dispsz = 4;  /* base = disp32 */
            }
        } else if (mod == 1) {
            dispsz = 1;
        } else if (mod == 2) {
            dispsz = 4;
        }
    }
    if (has_sib) ++i;  /* consume SIB */
    if (riprel && disp_off) *disp_off = i;
    i += dispsz;
    if (i > max) return 0;

    /* immediates for ModRM opcodes that carry one */
    int imm = 0;
    if (!twobyte) imm = imm_for_modrm_onebyte(op, operand16, rexw);
    i += imm;
    return (i <= max) ? i : 0;
}
}

/* ---- detour construction ------------------------------------------------------------------------ */

static int
is_rel_branch(const uint8_t* p, int len) {
    /* rel8/rel32 control transfers. We would have to recompute their target on relocation. */
    if (len >= 1) {
        uint8_t op = p[0];
        if (op == 0xE8 || op == 0xE9 || op == 0xEB) return 1;        /* call/jmp rel */
        if (op >= 0x70 && op <= 0x7F) return 1;                      /* jcc rel8 */
        if (op == 0x0F && len >= 2 && p[1] >= 0x80 && p[1] <= 0x8F)  /* jcc rel32 */
            return 1;
    }
    return 0;
}

/* Bytes of `code` the builder may read. The widest absolute patch steals up to 14 bytes. The instruction
 * that crosses that boundary can be up to 15 more. A caller passes a prologue copy at least this long
 * (the payload copies a whole page, so this is always satisfied). */
#define SHVI_DETOUR_READ 32

void
shvi_emit_abs_jmp(uint8_t out[14], uint64_t dst) {
    out[0] = 0xFF;
    out[1] = 0x25;
    out[2] = out[3] = out[4] = out[5] = 0;  /* [rip+0] */
    memcpy(&out[6], &dst, 8);
}

static void
emit_abs_jmp(uint8_t* out, uint64_t dst) {
    shvi_emit_abs_jmp(out, dst);
}

int
shvi_detour_build(shvi_detour* d, uint64_t target_addr, const uint8_t* code, uint64_t hook_addr,
                  uint64_t tramp_addr) {
    if (!d || !code) return -1;
    memset(d, 0, sizeof(*d));

    /* Decide the patch width. A relative jump needs 5 stolen bytes. An absolute jump needs 14. Use the
     * relative jump when the hook is within +/-2 GiB of the end of a 5-byte patch. Otherwise use the
     * absolute jump. */
    int64_t rel = (int64_t)(hook_addr - (target_addr + 5));
    int use_rel = (rel >= -0x80000000LL && rel <= 0x7FFFFFFFLL);
    int need = use_rel ? 5 : 14;

    /* Walk whole instructions until we have covered `need` bytes. */
    int stolen = 0;
    int disp_offs[8];
    int insn_at[8];
    int ninsn = 0;
    while (stolen < need) {
        int disp_off;
        int len = shvi_x86_len(code + stolen, SHVI_DETOUR_READ - stolen, &disp_off);
        if (len <= 0) return -2;
        if (is_rel_branch(code + stolen, len)) return -3;
        if (ninsn < 8) {
            insn_at[ninsn] = stolen;
            disp_offs[ninsn] = disp_off >= 0 ? stolen + disp_off : -1;
            ++ninsn;
        }
        stolen += len;
    }
    if (stolen + 14 > SHVI_DETOUR_MAX_TRAMP) return -4;

    /* Trampoline: the stolen bytes, then an absolute jump back to target + stolen. */
    memcpy(d->tramp, code, (size_t)stolen);
    for (int k = 0; k < ninsn; ++k) {
        int doff = disp_offs[k];
        if (doff < 0) continue;
        /* Rewrite the rip-relative disp so it points at the same absolute byte from the trampoline. */
        int32_t old;
        memcpy(&old, code + doff, 4);
        /* The displacement is relative to the end of its own instruction. Find that end. */
        int next = (k + 1 < ninsn) ? insn_at[k + 1] : stolen;
        uint64_t insn_end_old = target_addr + (uint64_t)next;
        uint64_t absolute = insn_end_old + (uint64_t)(int64_t)old;
        uint64_t insn_end_new = tramp_addr + (uint64_t)next;
        int64_t newdisp = (int64_t)(absolute - insn_end_new);
        if (newdisp < -0x80000000LL || newdisp > 0x7FFFFFFFLL) return -4;  /* unreachable from trampoline */
        int32_t nd = (int32_t)newdisp;
        memcpy(d->tramp + doff, &nd, 4);
    }
    emit_abs_jmp(d->tramp + stolen, target_addr + (uint64_t)stolen);
    d->tramp_len = stolen + 14;

    /* Patch at the target entry. */
    if (use_rel) {
        d->patch[0] = 0xE9;
        int32_t r = (int32_t)rel;
        memcpy(&d->patch[1], &r, 4);
        d->patch_len = 5;
    } else {
        emit_abs_jmp(d->patch, hook_addr);
        d->patch_len = 14;
    }
    /* The caller pads the patch region out to the stolen length with NOPs, if it writes `stolen` bytes.
     * The patch itself is exactly patch_len, and never longer than stolen. */
    d->stolen = stolen;
    return 0;
}

/* ---- call-site redirect ------------------------------------------------------------------------- */

int
shvi_callsite_call(uint8_t out[5], uint64_t callsite_addr, uint64_t target) {
    if (!out) return -1;
    int64_t rel = (int64_t)(target - (callsite_addr + 5));
    if (rel < -0x80000000LL || rel > 0x7FFFFFFFLL) return -2;
    out[0] = 0xE8;
    int32_t r = (int32_t)rel;
    memcpy(&out[1], &r, 4);
    return 0;
}

int
shvi_callsite_target(const uint8_t code[5], uint64_t callsite_addr, uint64_t* callee) {
    if (!code || !callee) return -1;
    if (code[0] != 0xE8) return -1;
    int32_t rel;
    memcpy(&rel, &code[1], 4);
    *callee = callsite_addr + 5 + (uint64_t)(int64_t)rel;
    return 0;
}
