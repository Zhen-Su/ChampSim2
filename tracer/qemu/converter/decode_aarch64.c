/*
 * decode_aarch64.c — AArch64 (A64) instruction decode (Capstone) -> ChampSim
 * register sets.
 *
 * Register-ID scheme and branch semantics:
 *
 *   - Capstone's ARM64_REG_* enum is NOT contiguous: X29/X30 are aliases
 *     (FP/LR) placed near the start of the enum, below X0; SP/WSP/XZR/WZR/
 *     NZCV are individual values. map_arm64_register is therefore explicit
 *     for the aliases/singletons and only range-maps the sub-families that
 *     are genuinely contiguous in the installed header (verified against
 *     /usr/include/capstone/arm64.h, Capstone 4.0.2).
 *   - This backend is self-complete: it derives the *final* read/write
 *     register sets from Capstone (explicit operands + implicit regs),
 *     classifies branches, and adds the A64-correct branch touches
 *     (LR the call/return register, PC synthetic on branches, FLAGS only
 *     on conditional B/BC). Authenticated branches can read SP as a
 *     modifier. Plain calls and returns have no stack dependency.
 */

#include "decode.h"

#include <capstone/capstone.h>
#include <capstone/arm64.h>
#include <string.h>

/* ================================================================
 * arm64 register -> ChampSim register ID
 *
 * See decode.h for the shared CS_REG_* constants:
 *   0        = none (XZR/WZR)
 *   6        = SP/WSP
 *   25       = NZCV (FLAGS)
 *   26       = PC (synthetic only, never a real operand -- not mapped here)
 *   64-92    = X0-X28 / W0-W28
 *   93       = X29/W29 (FP)
 *   94       = X30/W30 (LR)
 *   96-127   = Z/V/Q/D/S/H/B 0-31 (one SIMD/FP reg per index, all views fold)
 *   128-143  = P0-P15
 *   144-145  = FFR and ZA (including all overlapping tiles and slices)
 *   200      = other/system register
 * ================================================================ */

static uint8_t map_arm64_register(unsigned reg)
{
  switch (reg) {
    case ARM64_REG_XZR: case ARM64_REG_WZR: return CS_REG_NONE; /* 0 */
    case ARM64_REG_SP:  case ARM64_REG_WSP: return CS_REG_SP;   /* 6 */
    case ARM64_REG_NZCV:                    return CS_REG_FLAGS; /* 25 */
    case ARM64_REG_FP:  /* == X29 */        return 93;
    case ARM64_REG_LR:  /* == X30 */        return 94;
    /* W29/W30 are distinct enum values from X29/X30 (not aliases) and are
     * NOT covered by the W0..W28 range below (verified: the installed
     * header lists W0..W30 contiguously, i.e. W29/W30 sit right after
     * W28 but before the W0-W28 range check's upper bound) -- special-case
     * them here so they fold to the same FP/LR IDs as their 64-bit views. */
    case ARM64_REG_W29:                     return 93;
    case ARM64_REG_W30:                     return 94;
    default: break;
  }
  if (reg >= ARM64_REG_X0  && reg <= ARM64_REG_X28) return (uint8_t)(64 + (reg - ARM64_REG_X0));
  if (reg >= ARM64_REG_W0  && reg <= ARM64_REG_W28) return (uint8_t)(64 + (reg - ARM64_REG_W0));
  if (reg >= ARM64_REG_V0  && reg <= ARM64_REG_V31) return (uint8_t)(96 + (reg - ARM64_REG_V0));
  if (reg >= ARM64_REG_Q0  && reg <= ARM64_REG_Q31) return (uint8_t)(96 + (reg - ARM64_REG_Q0));
  if (reg >= ARM64_REG_D0  && reg <= ARM64_REG_D31) return (uint8_t)(96 + (reg - ARM64_REG_D0));
  if (reg >= ARM64_REG_S0  && reg <= ARM64_REG_S31) return (uint8_t)(96 + (reg - ARM64_REG_S0));
  if (reg >= ARM64_REG_H0  && reg <= ARM64_REG_H31) return (uint8_t)(96 + (reg - ARM64_REG_H0));
  if (reg >= ARM64_REG_B0  && reg <= ARM64_REG_B31) return (uint8_t)(96 + (reg - ARM64_REG_B0));
#if CS_API_MAJOR >= 5
  if (reg >= ARM64_REG_Z0 && reg <= ARM64_REG_Z31) return (uint8_t)(CS_REG_V0 + (reg - ARM64_REG_Z0));
  if (reg >= ARM64_REG_P0 && reg <= ARM64_REG_P15) return (uint8_t)(CS_REG_P0 + (reg - ARM64_REG_P0));
  if (reg == ARM64_REG_FFR) return CS_REG_FFR;
  if (reg == ARM64_REG_ZA || (reg >= ARM64_REG_ZAB0 && reg <= ARM64_REG_ZAS3)) return CS_REG_ZA;
#endif
  if (reg == ARM64_REG_INVALID)                     return CS_REG_NONE;
  return 200; /* other/system */
}

/* ================================================================
 * Preserve operand order. Duplicates and the zero register do not use
 * slots, even when the array is already full.
 * ================================================================ */

static void add_src(decoded_regs_t *o, uint8_t id)
{
  if (!id) return;
  for (uint8_t i = 0; i < o->n_src; i++)
    if (o->src_regs[i] == id) return;
  if (o->n_src < MAX_DECODED_SOURCES) o->src_regs[o->n_src++] = id;
  else o->reg_overflow = true;
}

static void add_dst(decoded_regs_t *o, uint8_t id)
{
  if (!id) return;
  for (uint8_t i = 0; i < o->n_dst; i++)
    if (o->dst_regs[i] == id) return;
  if (o->n_dst < MAX_DECODED_DESTINATIONS) o->dst_regs[o->n_dst++] = id;
  else o->reg_overflow = true;
}

#if CS_API_MAJOR >= 5
/* Capstone 5.0.7 supplies the operands for SVE/SME but commonly leaves
 * access, implicit registers and groups empty. Only assign roles to known
 * instructions. An unsupported form follows the normal decode failure path. */
static bool decode_scalable(decoded_regs_t *o, const cs_insn *insn, uint32_t op)
{
  const cs_arm64 *a = &insn->detail->arm64;
  unsigned outputs = 1;
  /* Capstone 5 exposes the merge/zero qualifier only in its operand text.
   * A merging destination preserves inactive lanes, even for MOV aliases. */
  bool merge = strstr(insn->op_str, "/m") != NULL;
  bool flags = false;

  switch (insn->id) {
    case ARM64_INS_ZERO: /* The tile mask is absent from Capstone's operands. */
      if ((op & 0xffu) != 0xffu) add_src(o, CS_REG_ZA);
      add_dst(o, CS_REG_ZA);
      return true;
    case ARM64_INS_SETFFR:
      add_dst(o, CS_REG_FFR);
      return true;
    case ARM64_INS_WRFFR:
      add_dst(o, CS_REG_FFR);
      outputs = 0;
      break;
    case ARM64_INS_RDFFR: case ARM64_INS_RDFFRS:
      add_src(o, CS_REG_FFR);
      flags = insn->id == ARM64_INS_RDFFRS;
      break;
    case ARM64_INS_LDFF1B: case ARM64_INS_LDFF1H: case ARM64_INS_LDFF1W: case ARM64_INS_LDFF1D:
    case ARM64_INS_LDFF1SB: case ARM64_INS_LDFF1SH: case ARM64_INS_LDFF1SW:
    case ARM64_INS_LDNF1B: case ARM64_INS_LDNF1H: case ARM64_INS_LDNF1W: case ARM64_INS_LDNF1D:
    case ARM64_INS_LDNF1SB: case ARM64_INS_LDNF1SH: case ARM64_INS_LDNF1SW:
      /* A suppressed fault may clear part of FFR. */
      add_src(o, CS_REG_FFR);
      add_dst(o, CS_REG_FFR);
      break;
    case ARM64_INS_LD2B: case ARM64_INS_LD2H: case ARM64_INS_LD2W: case ARM64_INS_LD2D:
      outputs = 2;
      break;
    case ARM64_INS_LD3B: case ARM64_INS_LD3H: case ARM64_INS_LD3W: case ARM64_INS_LD3D:
      outputs = 3;
      break;
    case ARM64_INS_LD4B: case ARM64_INS_LD4H: case ARM64_INS_LD4W: case ARM64_INS_LD4D:
      outputs = 4;
      break;
    case ARM64_INS_STR:
    case ARM64_INS_ST1B: case ARM64_INS_ST1H: case ARM64_INS_ST1W: case ARM64_INS_ST1D: case ARM64_INS_ST1Q:
    case ARM64_INS_ST2B: case ARM64_INS_ST2H: case ARM64_INS_ST2W: case ARM64_INS_ST2D:
    case ARM64_INS_ST3B: case ARM64_INS_ST3H: case ARM64_INS_ST3W: case ARM64_INS_ST3D:
    case ARM64_INS_ST4B: case ARM64_INS_ST4H: case ARM64_INS_ST4W: case ARM64_INS_ST4D:
    case ARM64_INS_STNT1B: case ARM64_INS_STNT1H: case ARM64_INS_STNT1W: case ARM64_INS_STNT1D:
    case ARM64_INS_PRFB: case ARM64_INS_PRFH: case ARM64_INS_PRFW: case ARM64_INS_PRFD:
      outputs = 0;
      break;
    case ARM64_INS_PTEST:
      outputs = 0;
      flags = true;
      break;
    case ARM64_INS_PTRUES: case ARM64_INS_ANDS: case ARM64_INS_ORRS: case ARM64_INS_EORS:
    case ARM64_INS_BICS: case ARM64_INS_MOVS:
    case ARM64_INS_WHILELT: case ARM64_INS_WHILELE: case ARM64_INS_WHILEGT: case ARM64_INS_WHILEGE:
    case ARM64_INS_WHILELO: case ARM64_INS_WHILELS: case ARM64_INS_WHILEHI: case ARM64_INS_WHILEHS:
    case ARM64_INS_CMPEQ: case ARM64_INS_CMPNE: case ARM64_INS_CMPGE: case ARM64_INS_CMPGT:
    case ARM64_INS_CMPHI: case ARM64_INS_CMPHS: case ARM64_INS_CMPLE: case ARM64_INS_CMPLO:
    case ARM64_INS_CMPLS: case ARM64_INS_CMPLT:
    case ARM64_INS_FCMEQ: case ARM64_INS_FCMNE: case ARM64_INS_FCMGE: case ARM64_INS_FCMGT:
    case ARM64_INS_FCMLE: case ARM64_INS_FCMLT: case ARM64_INS_FCMUO:
      flags = true;
      break;
    case ARM64_INS_INCB: case ARM64_INS_INCH: case ARM64_INS_INCW: case ARM64_INS_INCD: case ARM64_INS_INCP:
    case ARM64_INS_DECB: case ARM64_INS_DECH: case ARM64_INS_DECW: case ARM64_INS_DECD: case ARM64_INS_DECP:
    case ARM64_INS_MLA: case ARM64_INS_MLS: case ARM64_INS_FMLA: case ARM64_INS_FMLS: case ARM64_INS_FADDA:
    case ARM64_INS_SDOT: case ARM64_INS_UDOT: case ARM64_INS_FMMLA: case ARM64_INS_SMMLA: case ARM64_INS_UMMLA:
    case ARM64_INS_FMOPA: case ARM64_INS_FMOPS: case ARM64_INS_BFMOPA: case ARM64_INS_BFMOPS:
    case ARM64_INS_SMOPA: case ARM64_INS_SMOPS: case ARM64_INS_UMOPA: case ARM64_INS_UMOPS:
    case ARM64_INS_SUMOPA: case ARM64_INS_SUMOPS: case ARM64_INS_USMOPA: case ARM64_INS_USMOPS:
    case ARM64_INS_ADDHA: case ARM64_INS_ADDVA:
      merge = true; /* accumulator, even without an explicit destination input */
      break;
    case ARM64_INS_PTRUE: case ARM64_INS_PFALSE:
    case ARM64_INS_LDR:
    case ARM64_INS_LD1B: case ARM64_INS_LD1H: case ARM64_INS_LD1W: case ARM64_INS_LD1D: case ARM64_INS_LD1Q:
    case ARM64_INS_LD1SB: case ARM64_INS_LD1SH: case ARM64_INS_LD1SW:
    case ARM64_INS_LDNT1B: case ARM64_INS_LDNT1H: case ARM64_INS_LDNT1W: case ARM64_INS_LDNT1D:
    case ARM64_INS_LDNT1SB: case ARM64_INS_LDNT1SH: case ARM64_INS_LDNT1SW:
    case ARM64_INS_LD1RB: case ARM64_INS_LD1RH: case ARM64_INS_LD1RW: case ARM64_INS_LD1RD:
    case ARM64_INS_LD1RSB: case ARM64_INS_LD1RSH: case ARM64_INS_LD1RSW:
    case ARM64_INS_LD1RQB: case ARM64_INS_LD1RQH: case ARM64_INS_LD1RQW: case ARM64_INS_LD1RQD:
    case ARM64_INS_CNTB: case ARM64_INS_CNTH: case ARM64_INS_CNTW: case ARM64_INS_CNTD: case ARM64_INS_CNTP:
    case ARM64_INS_ADDVL: case ARM64_INS_ADDPL: case ARM64_INS_RDVL:
    case ARM64_INS_MOV: case ARM64_INS_MOVA: case ARM64_INS_MOVPRFX: case ARM64_INS_DUP: case ARM64_INS_SEL:
    case ARM64_INS_AND: case ARM64_INS_ORR: case ARM64_INS_BIC: case ARM64_INS_EOR: case ARM64_INS_EOR3:
    case ARM64_INS_ADD: case ARM64_INS_SUB: case ARM64_INS_SUBR: case ARM64_INS_MUL: case ARM64_INS_ABS:
    case ARM64_INS_ASR: case ARM64_INS_LSL: case ARM64_INS_LSR: case ARM64_INS_NEG: case ARM64_INS_NOT:
    case ARM64_INS_SDIV: case ARM64_INS_UDIV: case ARM64_INS_SMAX: case ARM64_INS_SMIN: case ARM64_INS_UMAX: case ARM64_INS_UMIN:
    case ARM64_INS_FADD: case ARM64_INS_FSUB: case ARM64_INS_FMUL: case ARM64_INS_FDIV: case ARM64_INS_FABS:
    case ARM64_INS_FNEG: case ARM64_INS_FSQRT: case ARM64_INS_FMAX: case ARM64_INS_FMIN: case ARM64_INS_FADDV:
    case ARM64_INS_SADDV: case ARM64_INS_UADDV: case ARM64_INS_SQADD: case ARM64_INS_UQADD:
    case ARM64_INS_SQSUB: case ARM64_INS_UQSUB: case ARM64_INS_SADDLB: case ARM64_INS_SADDLT:
    case ARM64_INS_UADDLB: case ARM64_INS_UADDLT: case ARM64_INS_SMULLB: case ARM64_INS_SMULLT:
    case ARM64_INS_UMULLB: case ARM64_INS_UMULLT:
    case ARM64_INS_ZIP1: case ARM64_INS_ZIP2: case ARM64_INS_UZP1: case ARM64_INS_UZP2:
    case ARM64_INS_TRN1: case ARM64_INS_TRN2:
      break;
    default:
      return false;
  }

  if (!a->op_count || a->op_count < outputs) return false;
  for (unsigned i = 0; i < a->op_count; ++i) {
    const cs_arm64_op *operand = &a->operands[i];
    const bool slice = operand->type == ARM64_OP_SME_INDEX;
    if (operand->type == ARM64_OP_REG || slice) {
      const uint8_t reg = map_arm64_register(slice ? operand->sme_index.reg : operand->reg);
      if (i < outputs) add_dst(o, reg);
      /* Updating just one ZA slice preserves the rest of the matrix. */
      if (i >= outputs || merge || slice) add_src(o, reg);
      if (slice) add_src(o, map_arm64_register(operand->sme_index.base));
    } else if (i < outputs) {
      return false;
    } else if (operand->type == ARM64_OP_MEM) {
      add_src(o, map_arm64_register(operand->mem.base));
      add_src(o, map_arm64_register(operand->mem.index));
    }
  }
  if (flags) add_dst(o, CS_REG_FLAGS);
  return true;
}
#endif

/* Encoded Wn/Xn fields use 31 for the zero register unless the instruction
 * explicitly allows SP. W and X views share one architectural register. */
static uint8_t encoded_gpr(uint32_t field)
{
  unsigned reg = field & 31u;
  return reg == 31 ? CS_REG_NONE : (uint8_t)(64 + reg);
}

/* Capstone 4 misses LSE instructions. Capstone 5 expands the operands but
 * reports zero access flags for their data registers. Match only defined
 * encodings. Acquire/release variants have identical GPR dependencies. */
static bool decode_atomic(decoded_regs_t *o, uint32_t op)
{
  const uint32_t rs = (op >> 16) & 31u;
  const uint32_t rt = op & 31u;
  const bool cas = (op & 0x3fa07c00u) == 0x08a07c00u;
  const bool casp = (op & 0xbfa07c00u) == 0x08207c00u;
  if (cas || casp) {
    /* Compare operands supply expected values and receive old memory.
     * CASP encodes only the even register of each consecutive pair. */
    if (casp && ((rs | rt) & 1u)) return false;
    unsigned count = casp ? 2 : 1;
    for (unsigned i = 0; i < count; ++i) {
      add_src(o, encoded_gpr(rs + i));
      add_dst(o, encoded_gpr(rs + i));
    }
    for (unsigned i = 0; i < count; ++i) add_src(o, encoded_gpr(rt + i));
  } else if ((op & 0x3f200c00u) == 0x38200000u && ((op >> 12) & 15u) <= 8) {
    /* LDADD/CLR/EOR/SET/SMAX/SMIN/UMAX/UMIN, their store aliases, SWP. */
    add_src(o, encoded_gpr(rs));
    add_dst(o, encoded_gpr(rt));
  } else if ((op & 0x3ffffc00u) == 0x38bfc000u) {
    add_dst(o, encoded_gpr(rt)); /* LDAPR, LDAPRB, LDAPRH (RCpc) */
  } else {
    return false;
  }
  const uint8_t base = encoded_gpr(op >> 5);
  add_src(o, base ? base : CS_REG_SP);
  return true;
}

/* Capstone's operand access flags vary across aliases and versions. CMP
 * can write its first input, ADDS can lose Rd, and SXTW/LSR can read the
 * old Rd. Use the common encoding of each family after Capstone validates
 * the instruction. This also covers CMN, NEGS, TST, BFI and BFXIL. */
static bool decode_integer_aliases(decoded_regs_t *o, uint32_t op)
{
  const uint8_t rd = encoded_gpr(op);
  const uint8_t rn = encoded_gpr(op >> 5);
  switch (op & 0x7f800000u) {
    case 0x12800000u: /* MOVN */
    case 0x52800000u: /* MOVZ */
      /* Unlike MOVK these overwrite Rd, even with a shifted immediate.
       * Capstone 4 marks all three as read-modify-write. */
      add_dst(o, rd);
      return true;
    case 0x33000000u: /* BFM merges into the previous Rd. */
      add_src(o, rd);
      /* fall through */
    case 0x13000000u: /* SBFM */
    case 0x53000000u: /* UBFM */
      add_src(o, rn);
      add_dst(o, rd);
      return true;
  }

  const bool add_imm = (op & 0x3f800000u) == 0x31000000u; /* ADDS/SUBS */
  const bool add_reg = (op & 0x3f000000u) == 0x2b000000u; /* shifted or extended */
  const bool and_imm = (op & 0x7f800000u) == 0x72000000u; /* ANDS */
  const bool and_reg = (op & 0x7f000000u) == 0x6a000000u; /* ANDS/BICS */
  if (!add_imm && !add_reg && !and_imm && !and_reg) return false;

  /* Only immediate and extended add/sub forms allow Rn=SP. Rd=31 always
   * discards the integer result here because all four forms set NZCV. */
  const bool allows_sp = add_imm || (add_reg && (op & (1u << 21)));
  add_src(o, allows_sp && !rn ? CS_REG_SP : rn);
  if (add_reg || and_reg) add_src(o, encoded_gpr(op >> 16));
  add_dst(o, rd);
  add_dst(o, CS_REG_FLAGS);
  return true;
}

/* Capstone 4 and 5 expand a NEON register list into separate operands but
 * their access flags do not follow the expanded list. A lane load keeps
 * the other lanes, so every vector in the list is also a source. */
static void fix_neon_structure_access(cs_insn *insn)
{
  uint8_t access;
  switch (insn->id) {
    case ARM64_INS_LD1:  case ARM64_INS_LD2:  case ARM64_INS_LD3:  case ARM64_INS_LD4:
    case ARM64_INS_LD1R: case ARM64_INS_LD2R: case ARM64_INS_LD3R: case ARM64_INS_LD4R:
      access = CS_AC_WRITE;
      break;
    case ARM64_INS_ST1: case ARM64_INS_ST2: case ARM64_INS_ST3: case ARM64_INS_ST4:
      access = CS_AC_READ;
      break;
    default:
      return;
  }

  cs_arm64 *a = &insn->detail->arm64;
  if (!a->op_count || a->operands[0].type != ARM64_OP_REG ||
      a->operands[0].reg < ARM64_REG_V0 || a->operands[0].reg > ARM64_REG_V31)
    return; /* NEON lists only, never SVE Z registers. */
  unsigned count = 0;
  while (count < a->op_count && a->operands[count].type == ARM64_OP_REG) {
    if (a->operands[count].vector_index >= 0) access |= CS_AC_READ;
    ++count;
  }
  /* A register after the memory operand is the post-index increment. */
  for (unsigned i = 0; i < a->op_count; ++i)
    if (a->operands[i].type == ARM64_OP_REG)
      a->operands[i].access = i < count ? access : CS_AC_READ;
}

/* ================================================================
 * Branch classification
 * ================================================================ */

static bool is_bcond(const cs_insn *insn)
{
  arm64_cc cc = insn->detail->arm64.cc;
  bool b = insn->id == ARM64_INS_B;
#if CS_API_MAJOR >= 5
  b = b || insn->id == ARM64_INS_BC;
#endif
  return b && cc != ARM64_CC_INVALID && cc != ARM64_CC_AL && cc != ARM64_CC_NV;
}

static uint8_t classify_arm64_branch(cs_insn *insn)
{
  switch (insn->id) {
#if CS_API_MAJOR >= 5
    case ARM64_INS_BRAA: case ARM64_INS_BRAAZ:
    case ARM64_INS_BRAB: case ARM64_INS_BRABZ: return 2;
    case ARM64_INS_BLRAA: case ARM64_INS_BLRAAZ:
    case ARM64_INS_BLRAB: case ARM64_INS_BLRABZ: return 5;
    case ARM64_INS_RETAA: case ARM64_INS_RETAB: return 6;
    case ARM64_INS_ERETAA: case ARM64_INS_ERETAB: return 7;
    case ARM64_INS_BC: return is_bcond(insn) ? 3 : 1;
#endif
    case ARM64_INS_BR:  return 2; /* BRANCH_INDIRECT */
    case ARM64_INS_BL:  return 4; /* BRANCH_DIRECT_CALL */
    case ARM64_INS_BLR: return 5; /* BRANCH_INDIRECT_CALL */
    case ARM64_INS_RET: return 6; /* BRANCH_RETURN */
    case ARM64_INS_CBZ: case ARM64_INS_CBNZ:
    case ARM64_INS_TBZ: case ARM64_INS_TBNZ: return 3; /* BRANCH_CONDITIONAL */
    case ARM64_INS_B: return is_bcond(insn) ? 3 : 1;
    case ARM64_INS_SVC: case ARM64_INS_HVC: case ARM64_INS_SMC:
    case ARM64_INS_BRK: case ARM64_INS_ERET:
    case ARM64_INS_HLT: case ARM64_INS_DCPS1: case ARM64_INS_DCPS2:
    case ARM64_INS_DCPS3: case ARM64_INS_DRPS: return 7; /* BRANCH_OTHER */
    default: return 0; /* NOT_BRANCH */
  }
}

/* ================================================================
 * Capstone handle: opened once, lazily, on first use.
 * ================================================================ */

static csh cs_handle;
static bool cs_inited = false;

bool decode_aarch64_init(void)
{
  if (cs_inited) return true;
  if (cs_open(CS_ARCH_ARM64, CS_MODE_ARM, &cs_handle) != CS_ERR_OK) return false;
  if (cs_option(cs_handle, CS_OPT_DETAIL, CS_OPT_ON) != CS_ERR_OK) {
    cs_close(&cs_handle);
    return false;
  }
  cs_inited = true;
  return true;
}

/* ================================================================
 * decode_aarch64 — public entry point
 * ================================================================ */

decoded_regs_t decode_aarch64(const uint8_t *bytes, uint8_t size)
{
  decoded_regs_t o = {0};
  o.instr_type = INSTR_TYPE_INT;

  if (size != 4 || !decode_aarch64_init()) {
    o.ok = false;
    return o;
  }

  const uint32_t op = bytes[0] | ((uint32_t)bytes[1] << 8) |
                      ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
  if (decode_atomic(&o, op)) {
    o.ok = true;
    return o;
  }

  cs_insn *insn = NULL;
  size_t n = cs_disasm(cs_handle, bytes, 4, 0x0, 1, &insn);
  if (n < 1) {
    o.ok = false;
    if (insn) cs_free(insn, n);
    return o;
  }
#if CS_API_MAJOR >= 5
  /* A64 major encoding groups 0010 (SVE/SVE2) and 1xx0000 (SME).
   * Match only after successful disassembly, before shared mnemonic aliases
   * such as MOV or ADD can be confused with scalar and NEON operations. */
  if ((op & 0x1e000000u) == 0x04000000u || (op & 0x9e000000u) == 0x80000000u) {
    o.ok = decode_scalable(&o, insn, op);
    if (o.ok) o.instr_type = INSTR_TYPE_SIMD;
    cs_free(insn, n);
    return o;
  }
#endif
  if (decode_integer_aliases(&o, op)) {
    o.ok = true;
    cs_free(insn, n);
    return o;
  }
  cs_arm64 *a = &insn->detail->arm64;
  o.is_branch = classify_arm64_branch(insn);

  /* 1. explicit operands */
  fix_neon_structure_access(insn);
  for (int i = 0; i < a->op_count; i++) {
    cs_arm64_op *op = &a->operands[i];
    if (op->type == ARM64_OP_REG) {
      uint8_t id = map_arm64_register(op->reg);
      if (op->access & CS_AC_WRITE) add_dst(&o, id);
      if (op->access & CS_AC_READ)  add_src(&o, id);
    } else if (op->type == ARM64_OP_MEM) {
      add_src(&o, map_arm64_register(op->mem.base));
      add_src(&o, map_arm64_register(op->mem.index));
      /* Writeback addressing (e.g. STP [SP,#16]!, LDR [X1],#8) also WRITES
       * the base register -- Capstone 4.0.2 does not report this in
       * regs_write, so it must be derived from insn->detail->arm64.writeback
       * (confirmed field: `bool writeback` in struct cs_arm64,
       * /usr/include/capstone/arm64.h). Only the base is updated, never the
       * index. */
      if (a->writeback)
        add_dst(&o, map_arm64_register(op->mem.base));
    }
  }

  /* 2. implicit regs (LR write of BL/BLR, NZCV read of B.cond, etc.) */
  for (uint8_t i = 0; i < insn->detail->regs_read_count; i++) {
    uint8_t id = map_arm64_register(insn->detail->regs_read[i]);
    /* Some Capstone versions attribute NZCV to CBZ/CBNZ. Derive the
     * dependency for direct jumps and conditional branches below. */
    if (id == CS_REG_FLAGS && (o.is_branch == 1 || o.is_branch == 3)) continue;
    add_src(&o, id);
  }
  for (uint8_t i = 0; i < insn->detail->regs_write_count; i++)
    add_dst(&o, map_arm64_register(insn->detail->regs_write[i]));

  /* 3. Branch dependencies */
  if (o.is_branch == 4 || o.is_branch == 5) add_dst(&o, 94); /* BL/BLR write LR */
  if (insn->id == ARM64_INS_RET) {
    /* RET defaults to X30. An explicit RET Xn reads only that register,
     * even when Capstone also lists an implicit LR dependency. */
    o.n_src = 0;
    add_src(&o, a->op_count ? map_arm64_register(a->operands[0].reg) : 94);
  }
  if (is_bcond(insn)) add_src(&o, CS_REG_FLAGS);
  if (o.is_branch) add_dst(&o, CS_REG_PC);

  /* 4. instr_type: SIMD iff any mapped reg in [96,127] */
  o.instr_type = INSTR_TYPE_INT;
  for (uint8_t i = 0; i < o.n_src; i++)
    if (o.src_regs[i] >= 96 && o.src_regs[i] <= 127) o.instr_type = INSTR_TYPE_SIMD;
  for (uint8_t i = 0; i < o.n_dst; i++)
    if (o.dst_regs[i] >= 96 && o.dst_regs[i] <= 127) o.instr_type = INSTR_TYPE_SIMD;

  o.ok = true;
  cs_free(insn, n);
  return o;
}
