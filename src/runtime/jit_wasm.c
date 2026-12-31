/* Copyright 2026 Lennart Augustsson
 * See LICENSE file for full license.
 */
/*
 * The WebAssembly backend of the JIT (WANT_JIT_WASM, emscripten only).
 * This file is included by jit.c, which has the instructions (struct jc_insn).
 * It turns the instructions of one function into a WebAssembly module, which
 * eval.c loads (jit_wasm_load).  The C evaluator calls the function when it
 * finds the D_JIT node at the head of a spine.  See Note [The WebAssembly JIT].
 *
 * A function that the backend cannot translate yet makes the compilation fail
 * (ja_why), so its node stays interpreted.
 */

/* The names of the instructions, for the listing (+RTS -dj). */
static const char *const ja_opname[] = {
  "LABEL", "LI", "B", "BCOND", "TBZW", "TBNZW", "BR", "BLR", "RET", "JMP_ABS", "CALL_ABS", "MOV", "MOVW",
  "ADD", "SUB", "MUL", "SDIV", "UDIV", "SREM", "UREM", "AND", "OR", "XOR", "SHL", "SHR", "SAR", "MSUB",
  "NEG", "NOT", "CLZ", "CTZ", "POPCNT", "ADDI", "SUBI", "SHLI", "SHRI", "SARI", "CMP", "CMPI", "CMNI",
  "CMPIW", "SUBSIW", "LOAD", "LOADU", "STORE", "LOADM", "STOREM", "PUSH", "POP", "POP2", "CPUSH", "CPOP",
  "CPOP2", "CSUB", "UNLINK_JF", "UBFXW", "ANDIW_BITS", "ORI1", "BIC1", "SHRIW", "ADDSTKW", "FMOVTO",
  "FMOVFROM", "FADD", "FSUB", "FMUL", "FDIV", "FNEG", "FRINTZ", "FRINTM", "FRINTP", "FRINTN", "SCVTF",
  "UCVTF", "FCVTZS", "FCVT", "FCMP", "CHECK_RNF", "EV_SAVE", "EV_LOAD", "CCALL_ARG", "CCALL_CALL",
  "CCALL_RET",
};
_Static_assert(sizeof ja_opname / sizeof ja_opname[0] == JI_CCALL_RET + 1, "ja_opname");

static const char *const ja_rname[JR_NUM] = {
  [JR_R0] = "R0", [JR_R1] = "R1", [JR_R2] = "R2",
  [JR_T0] = "T0", [JR_T1] = "T1", [JR_T2] = "T2", [JR_T3] = "T3",
  [JR_BASE] = "BASE", [JR_STK] = "STK", [JR_LIMIT] = "LIMIT", [JR_SLICE] = "SLICE",
  [JR_BUMP] = "BUMP", [JR_BEND] = "BEND", [JR_DINT] = "DINT", [JR_DIND] = "DIND", [JR_LR] = "LR",
};

/* The name of a register, for the listing of the blocks. */
static const char *
ja_regname(int r)
{
  return r >= 0 && r < JR_NUM ? ja_rname[r] : "?";
}

static const struct { const char *name; } ja_cond[JC_NUMCOND] = {
  [JC_EQ] = { "eq" }, [JC_NE] = { "ne" }, [JC_LT] = { "lt" }, [JC_LE] = { "le" },
  [JC_GT] = { "gt" }, [JC_GE] = { "ge" }, [JC_LO] = { "lo" }, [JC_LS] = { "ls" },
  [JC_HI] = { "hi" }, [JC_HS] = { "hs" },
  [JC_FEQ] = { "feq" }, [JC_FNE] = { "fne" }, [JC_FLT] = { "flt" }, [JC_FLE] = { "fle" },
  [JC_FGT] = { "fgt" }, [JC_FGE] = { "fge" },
};

static int *ja_offs;            /* the offset of each instruction in the code of the function */
static const char *ja_why;      /* why the backend declined the function */

/* The text of an instruction, for the listing. */
static void
ja_text(const struct jc_insn *i, char *buf, size_t size)
{
  const char *op = i->op <= JI_CCALL_RET ? ja_opname[i->op] : "?";
  switch (i->op) {
  case JI_LABEL:
    snprintf(buf, size, "L%d:", i->imm);
    break;
  case JI_LI:
    snprintf(buf, size, "LI %s, 0x%"PRIx64"%s%s", ja_regname(i->a), i->imm64, i->cmt && i->cmt[0] ? " ; " : "",
             i->cmt ? i->cmt : "");
    break;
  case JI_B:
    snprintf(buf, size, "B L%d", i->imm);
    break;
  case JI_BCOND:
    snprintf(buf, size, "BCOND %s L%d", ja_cond[i->a].name, i->imm);
    break;
  case JI_TBZW: case JI_TBNZW:
    snprintf(buf, size, "%s %s, bit %d, L%d", op, ja_regname(i->a), i->imm2, i->imm);
    break;
  case JI_JMP_ABS: case JI_CALL_ABS:
    snprintf(buf, size, "%s %s", op, i->imm >= 0 ? jc_hname[i->imm] : (i->cmt ? i->cmt : "code"));
    break;
  case JI_ADD: case JI_SUB: case JI_MUL: case JI_SDIV: case JI_UDIV: case JI_SREM: case JI_UREM:
  case JI_AND: case JI_OR: case JI_XOR: case JI_SHL: case JI_SHR: case JI_SAR:
    snprintf(buf, size, "%s %s, %s, %s%s", op, ja_regname(i->a), ja_regname(i->b), ja_regname(i->c),
             i->imm2 == 4 ? " (32)" : "");
    break;
  case JI_MSUB:
    snprintf(buf, size, "MSUB %s, %s, %s, %s", ja_regname(i->a), ja_regname(i->b), ja_regname(i->c), ja_regname(i->d));
    break;
  case JI_MOV: case JI_MOVW: case JI_NEG: case JI_NOT: case JI_CLZ: case JI_CTZ: case JI_POPCNT:
  case JI_ORI1: case JI_BIC1:
    snprintf(buf, size, "%s %s, %s%s", op, ja_regname(i->a), ja_regname(i->b), i->imm2 == 4 ? " (32)" : "");
    break;
  case JI_ADDI: case JI_SUBI: case JI_SHLI: case JI_SHRI: case JI_SARI: case JI_SUBSIW: case JI_SHRIW:
  case JI_ANDIW_BITS:
    snprintf(buf, size, "%s %s, %s, #%d%s", op, ja_regname(i->a), ja_regname(i->b), i->imm, i->imm2 == 4 ? " (32)" : "");
    break;
  case JI_UBFXW:
    snprintf(buf, size, "UBFXW %s, %s, #%d, #%d", ja_regname(i->a), ja_regname(i->b), i->imm, i->imm2);
    break;
  case JI_CMP:
    snprintf(buf, size, "CMP %s, %s", ja_regname(i->a), ja_regname(i->b));
    break;
  case JI_CMPI: case JI_CMNI: case JI_CMPIW:
    snprintf(buf, size, "%s %s, #%d", op, ja_regname(i->a), i->imm);
    break;
  case JI_LOAD: case JI_LOADU:
    snprintf(buf, size, "%s %s, [%s %+d] (%d)", op, ja_regname(i->a), ja_regname(i->b), i->imm, i->imm2);
    break;
  case JI_STORE:
    snprintf(buf, size, "STORE %s, [%s %+d] (%d)", ja_regname(i->a), ja_regname(i->b), i->imm, i->imm2);
    break;
  case JI_LOADM: case JI_STOREM:
    snprintf(buf, size, "%s %s, [%s] (%d)", op, ja_regname(i->a), ja_regname(i->b), i->imm);
    break;
  case JI_PUSH: case JI_POP: case JI_CPUSH: case JI_CPOP: case JI_BR: case JI_BLR: case JI_ADDSTKW:
    snprintf(buf, size, "%s %s", op, ja_regname(i->a));
    break;
  case JI_POP2: case JI_CPOP2:
    snprintf(buf, size, "%s %s, %s", op, ja_regname(i->a), ja_regname(i->b));
    break;
  case JI_RET: case JI_UNLINK_JF: case JI_EV_SAVE: case JI_EV_LOAD:
    snprintf(buf, size, "%s", op);
    break;
  case JI_CSUB:
    snprintf(buf, size, "CSUB #%d", i->imm);
    break;
  default:
    snprintf(buf, size, "%s %s, %s, %s ty=%s imm=%d imm2=%d", op, ja_regname(i->a), ja_regname(i->b),
             ja_regname(i->c), i->ty < 8 ? jc_tyname[i->ty] : "?", i->imm, i->imm2);
    break;
  }
}

/* Translate the instructions is[0..n-1] of a function, with labels 0..nlabels-1.
 * Returns the number of bytes of the module, and the module in *code, or -1
 * when the backend declines the function (ja_why says why). */
static int
ja_assemble(const struct jc_insn *is, int n, int nlabels, uint8_t **code)
{
  (void)is;
  (void)nlabels;
  ja_offs = jc_alloc((size_t)(n + 1) * sizeof(int));
  *code = 0;
  ja_why = "the WebAssembly back end declines everything";
  return -1;
}

/* List instruction i, after ja_assemble. */
static void
ja_list_insn(FILE *f, const struct jc_insn *is, int i)
{
  char buf[160];
  if (is[i].op == JI_LABEL) {
    fprintf(f, "L%d:\n", is[i].imm);
    return;
  }
  ja_text(&is[i], buf, sizeof buf);
  fprintf(f, "  %04x: %s\n", (unsigned)ja_offs[i], buf);
}

static void
ja_list_pool(FILE *f)
{
  (void)f;
}

/*****************************************************************************/
/* The helpers, which a module imports.  Compiled code writes its state (the
 * stack pointer, the slice, and the run of free cells) to eng before it calls
 * one, and reads it again after the call. */

/* JH_JIT_EVALA: evaluate n.  As L_evala does, return the head of the spine of
 * the value, with the spine pushed: a constructor with fields, or a partial
 * application, is its head, and its applications are on the stack. */
static tag_t
jit_wasm_eval(struct engine *eng, tag_t t)
{
  NODEPTR n;
  n.node_bits = t;
  n = evali(eng, n);
  for (;;) {
    if (is_VIRT(n))
      break;
    NODEPTR f = FUN(n);
    if (is_AP(f)) {
      PUSH(n);
      n = f;
    } else if (f.node_bits == MK_DATA_TAG(D_IND)) {
      n = ARG(n);
    } else {
      break;
    }
  }
  return n.node_bits;
}

/* JH_ALLOC1_SLOW: a new cell, when the run of free cells is used up.  It can
 * collect garbage.  r0 is the register R0, which the native helper keeps. */
static tag_t
jit_wasm_alloc1(struct engine *eng, tag_t r0)
{
  (void)r0;
  if (eng->num_free <= 1 || (!eng->gc_depth && eng->num_free < eng->gc_free_floor)) {
    eng->bump_ptr = eng->bump_end = 0;
    gc_for(eng, 1);
  }
  bump_refill_body(eng);
  return (tag_t)(uintptr_t)eng->bump_ptr++;
}

/* JH_STACKERR (0), JH_DIV0 (1), JH_OVF (2): raise the exception. */
static void
jit_wasm_raise(struct engine *eng, int k)
{
  if (k == 0)
    stackerr();
  raise_rts(eng, k == 1 ? exn_dividebyzero : exn_overflow);
}
