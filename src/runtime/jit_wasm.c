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
 *
 * The interface of a module.  Node bits are passed as i32.
 *   export f        (eng, node, base) -> node
 *       uintptr_t f(struct engine *eng, uintptr_t node, uintptr_t base).
 *       node is the D_JIT node, base the stack pointer of the evaluator at
 *       its entry (JR_BASE).  The evaluator has written its state to eng.  f
 *       returns the node to continue with at top, after it has written
 *       stack_ptr, bump_ptr, bump_end, and glob_slice to eng.
 *   import env.memory   the memory of the runtime
 *   import env.h0       tag_t jit_wasm_eval(struct engine *eng, tag_t n)
 *       JH_JIT_EVALA: evaluate n, and return the head of the result with
 *       its spine pushed on the evaluator stack, as L_evala does.
 *   import env.h1       tag_t jit_wasm_alloc1(struct engine *eng, tag_t r0)
 *       JH_ALLOC1_SLOW: return a new cell; it can collect garbage.  r0 is
 *       R0, which the native helper keeps; the module keeps it in a local.
 *   import env.h2       void jit_wasm_raise(struct engine *eng, int k)
 *       JH_STACKERR (k = 0), JH_DIV0 (1), JH_OVF (2).  It does not return.
 *   import env.t<i>     the function at index i of the table of the runtime:
 *       a C function that the module calls (JI_CCALL_CALL), of the type of
 *       ffi_sig (sqrt is f64.sqrt instead); or the f of another compiled
 *       function (JI_JMP_ABS -1, JI_CALL_JIT), of the type of f.
 * The host's loader resolves the imports when it instantiates the module.
 * Before each call of a helper and before each return, f writes those of
 * stack_ptr, bump_ptr, bump_end, and glob_slice that it changes to eng; after
 * a call it reads those that it uses again.  No other register is read
 * again: at a call that can collect garbage, only unboxed values live in
 * locals (the dump build of jit.c checks this, see jwd_gc_live).
 * The fields of eng that f reads and writes, by offsetof: stack_ptr,
 * bump_ptr, bump_end, glob_slice, stack_limit, doing_rnf, and for a direct
 * call (JI_CALL_JIT) jit_depth and num_jit_calls, with the depth guard
 * JIT_WASM_MAX_DEPTH of eval.c.
 */

/* Note [The WebAssembly JIT]
   ~~~~~~~~~~~~~~~~~~~~~~~~~~~
The JIT front end (jit.c through jc_expand) makes the same instructions as
for a native back end, with the shapes of a machine that is not x86-64,
except that the remainder stays one instruction (JI_SREM, JI_UREM).  This back
end translates the instructions of one function into one module.

A compiled function is f(eng, node, base) -> node, in the function table.
node is the D_JIT node at the head of the spine, which the function pushes
as its own slot (JB_PUSH_SELF_ENTRY); base is the stack pointer at the
entry of the C evaluator (stk), above which the arguments are (JR_BASE).
The C evaluator (the D_JIT case of evali) calls it:

  * only while a JavaScript callback runs (eng->in_js_callback), where no
    reschedule can happen: a yield renews the slice.  Elsewhere, and when
    jit_depth is at JIT_WASM_MAX_DEPTH, it continues with jd_orig.  So there
    is no frame chain, no checkpoint, and no resume;
  * only with all its arguments on the stack, so the underflow return of
    the native code (JB_UNDERFLOW_RET) is not used here;
  * after EV_SAVE, and with EV_LOAD after it.  It continues at top with
    the node that the function returns.

Every exit that does not come back returns R0 to the evaluator: JH_TOP,
JH_RET (a jump on this target, not the pop of the native frame), a tail
call of compiled code (JB_TAIL_JIT), and a stub (JB_FORWARD).  The front
end emits no native frame for a nested evaluation (JI_CSUB, JI_UNLINK_JF).  So a slice check
before such an exit (JB_TAIL_JIT) is not needed: top counts a reduction.

The nested evaluation (JH_JIT_EVALA) is jit_wasm_eval.  As L_evala does, it
leaves the spine of a constructor with fields or of a partial application
on the stack, and returns its head.  It calls compiled code directly.  A
value, a partial application of compiled code, and a constructor with none
or all of its arguments return without evali, except a saturated C_0_2 or
C_1_2, which evali compacts.  Everything else goes to evali.  The code
after it (JB_CASE_TAG, the fields of JB_ARM) needs that spine.

An exception, or an rnf abort, unwinds the WebAssembly frames with longjmp
(-sSUPPORT_LONGJMP=wasm, target emscripten_jit).  The handler, rnf_rec,
and run_callback restore jit_depth.

The registers are 64-bit locals.  A node pointer and an Int (32 bits on
wasm32) are in the low half, an Int sign extended, so that the comparisons
of 64 bits give the order of 32 bits, signed and unsigned.  A compare
keeps its operands in two locals; the branch after it computes the
condition.  The C stack (JI_CPUSH) is a local for each depth, so the depth
must be the same on every path to an instruction (ja_blocks checks it).
Control flow is a loop with a block for each basic block; see ja_assemble.
*/

/* Note [Tail calls of compiled code]
   ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
A tail call of a compiled function (JB_TAIL_JIT) does not return to the
evaluator.  It is a return_call of the f of that function, which the module
imports by its index in the table, as a C function (env.t<index>).  The
rules of the D_JIT case hold without its tests: compiled code runs only
inside a callback; the front end emits the tail call only with all the
arguments, which are on the stack above the same base; the instructions
have counted the reduction (JI_SUBSIW of the slice) and yield when the
slice is used up; and a tail call does not change the depth of nested
calls.  The callee returns to our caller, the evaluator or jit_wasm_eval,
with the node to continue with.  If the callee is still a forwarding stub,
it returns the function it forwards to, as before.  A tail call of the
function itself is a jump back to its start instead, see Note [Self loops on
WebAssembly] in jit.c; it is a return_call of the module's own f only where
the front end made no loop.  When the cells of the application do not fit
in the run of free cells, the slow path allocates them one at a time, which
can collect, and then makes the same tail call.  It finds the cells of the
spine by their function fields (JB_TAIL_JIT with l3), because they are not
in one block.  So a loop stays in compiled code across a collection. */

/* Note [Direct calls of compiled code]
   ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
A nested evaluation of an application of a compiled function with all its
arguments (JI_CALL_JIT) does in the module what jit_wasm_eval does for it,
without the call of the helper: it pushes the spine of the application,
counts the reduction, and calls the f of the function directly, with the
stack pointer before the spine as base.  The pushes have no stack check of
their own: the front end adds the arity to the depth of the site
(jc_note_depth in jc_direct_callee and jc_let_force), so the check at the
entry of the function (JB_CHECK_STACK) covers them.  It keeps the rules of
the D_JIT case: below the depth guard (jit_depth, JIT_WASM_MAX_DEPTH) and
with the slice not used up, else it calls the helper; compiled code runs
only inside a callback; and the front end emits it only with all the
arguments.  The
application is new (at JB_EVAL_UNBOX, or at JB_EVAL of a case scrutinee), or
it is the thunk of a lazy let, which the code examines first (see Note
[Direct calls at the force of a lazy let] in jit.c).  It increments
jit_depth and num_jit_calls, and decrements jit_depth after the call.

After the call the stack comes first: if the stack pointer is not the base,
something is left on the stack, and the code takes the root above the base,
resets the stack pointer, and goes to the helper.  Only then the value test
runs, so it runs with nothing left on the stack.  A value node is the value:
a data tag of D_INT to D_WEAK, a compact constructor, or a virtual
constructor, which then has no fields (the compare of its tag decides only
the kind of node; the test of the stack before it decides that no field is
on the stack).  Otherwise the evaluation goes on in the helper, from the
root of what is on the stack above base, as jit_wasm_eval does.
Only the registers of the evaluator and R0 live across a nested evaluation,
so the temporaries are free here.

Binding.  The callee is the function itself (a call of its own f), or a
compiled function that exists when this one is compiled: its f is an import
(env.t<index>) that the loader resolves at instantiation, so the callee's
module must be instantiated first.  A function of the same compilation that
is compiled later is still a forwarding stub that does not know its
function (jc_mkstub); the front end leaves a call of it to the helper, as
before (jc_direct_callee).  So in mutual recursion one direction is direct
and the other goes through the stub and the helper.  Nothing depends on how
a JavaScript host resolves an import beyond this order.

Lifetime.  The caller's module gets the f of the callee at its
instantiation and keeps it.  If the collector frees the callee's
descriptor, jit_code_free gives the table slot back, but the caller still
calls that f, and the callee reads its references from freed memory.  So
the callee's descriptor must live as long as the caller's.  The front end
puts the callee's D_JIT node in the references of the caller (jd_refs):
jc_direct_callee for a direct call, jc_let_force for the force of a lazy
let, and jc_tail_app (JTK_JIT) for a tail call.
The collector marks the references of each D_JIT node that it keeps, and
it frees a descriptor only with its node.  A D_JIT node is a value, so no
reduction overwrites it.  So while the caller's node lives, the callee's
node and descriptor live.  A tail call needs the reference also for the
callee's node, which its code holds as a constant (JB_TAIL_JIT), on both
targets.

Exceptions.  An exception, or an rnf abort, unwinds through direct calls
with longjmp, past the decrements of jit_depth; each place that catches
restores jit_depth (see Note [The WebAssembly JIT]).

Collections.  A direct call follows the allocation of its application by
the caller, and the callee can collect.  A direct call does not pass the
entry of jit_wasm_eval, where +RTS -jgc empties the run of free cells.
But under -jgc each allocation slow path of compiled code collects and
leaves the run empty.  So from the first slow path on, each allocation of
compiled code collects, also the allocation before a direct call, until C
code allocates again (see Note [Roots of a nested evaluation] in eval.c). */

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
  const char *op = i->op <= JI_CALL_JIT ? jc_iopname[i->op] : "?";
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

/*****************************************************************************/
/* The module. */

/* A growing byte buffer, in the memory of the compilation (jc_alloc). */
struct ja_buf { uint8_t *p; int n, cap; };

static void
jb_need(struct ja_buf *b, int k)
{
  if (b->n + k <= b->cap)
    return;
  int cap = b->cap ? 2 * b->cap : 256;
  while (cap < b->n + k)
    cap *= 2;
  uint8_t *p = jc_alloc((size_t)cap);
  if (b->n)
    memcpy(p, b->p, (size_t)b->n);
  b->p = p;
  b->cap = cap;
}

static void
jb_byte(struct ja_buf *b, int x)
{
  jb_need(b, 1);
  b->p[b->n++] = (uint8_t)x;
}

static void
jb_bytes(struct ja_buf *b, const void *q, int k)
{
  jb_need(b, k);
  memcpy(b->p + b->n, q, (size_t)k);
  b->n += k;
}

static void
jb_u32(struct ja_buf *b, uint32_t v)
{
  do {
    uint8_t x = v & 0x7f;
    v >>= 7;
    jb_byte(b, v ? x | 0x80 : x);
  } while (v);
}

static void
jb_s64(struct ja_buf *b, int64_t v)
{
  for (;;) {
    uint8_t x = v & 0x7f;
    v >>= 7;                    /* arithmetic shift */
    if ((v == 0 && !(x & 0x40)) || (v == -1 && (x & 0x40))) {
      jb_byte(b, x);
      return;
    }
    jb_byte(b, x | 0x80);
  }
}

/* A section: its id, and its contents with their size first. */
static void
jb_section(struct ja_buf *m, int id, const struct ja_buf *c)
{
  jb_byte(m, id);
  jb_u32(m, (uint32_t)c->n);
  jb_bytes(m, c->p, c->n);
}

static void
jb_name(struct ja_buf *b, const char *s)
{
  jb_u32(b, (uint32_t)strlen(s));
  jb_bytes(b, s, (int)strlen(s));
}

/* Opcodes of WebAssembly. */
enum {
  W_UNREACHABLE = 0x00, W_BLOCK = 0x02, W_LOOP = 0x03, W_IF = 0x04, W_END = 0x0b,
  W_BR = 0x0c, W_BR_IF = 0x0d, W_BR_TABLE = 0x0e, W_RETURN = 0x0f, W_CALL = 0x10, W_RETURN_CALL = 0x12,
  W_LOCAL_GET = 0x20, W_LOCAL_SET = 0x21, W_LOCAL_TEE = 0x22,
  W_I32_LOAD = 0x28, W_I64_LOAD = 0x29,
  W_I64_LOAD8_S = 0x30, W_I64_LOAD8_U = 0x31, W_I64_LOAD16_S = 0x32, W_I64_LOAD16_U = 0x33,
  W_I64_LOAD32_S = 0x34, W_I64_LOAD32_U = 0x35,
  W_I32_STORE = 0x36, W_I64_STORE = 0x37, W_I64_STORE8 = 0x3c, W_I64_STORE16 = 0x3d, W_I64_STORE32 = 0x3e,
  W_I32_CONST = 0x41, W_I64_CONST = 0x42,
  W_I32_EQZ = 0x45, W_I32_AND = 0x71, W_I32_SHR_U = 0x76, W_I32_CLZ = 0x67, W_I32_CTZ = 0x68, W_I32_POPCNT = 0x69,
  W_I32_SHL = 0x74,
  W_I64_EQ = 0x51, W_I64_NE = 0x52, W_I64_LT_S = 0x53, W_I64_LT_U = 0x54, W_I64_GT_S = 0x55,
  W_I64_GT_U = 0x56, W_I64_LE_S = 0x57, W_I64_LE_U = 0x58, W_I64_GE_S = 0x59, W_I64_GE_U = 0x5a,
  W_F64_EQ = 0x61, W_F64_NE = 0x62, W_F64_LT = 0x63, W_F64_GT = 0x64, W_F64_LE = 0x65, W_F64_GE = 0x66,
  W_I64_CLZ = 0x79, W_I64_CTZ = 0x7a, W_I64_POPCNT = 0x7b,
  W_I64_ADD = 0x7c, W_I64_SUB = 0x7d, W_I64_MUL = 0x7e, W_I64_DIV_S = 0x7f, W_I64_DIV_U = 0x80,
  W_I64_REM_S = 0x81, W_I64_REM_U = 0x82, W_I64_AND = 0x83, W_I64_OR = 0x84, W_I64_XOR = 0x85,
  W_I64_SHL = 0x86, W_I64_SHR_S = 0x87, W_I64_SHR_U = 0x88,
  W_F32_NEG = 0x8c, W_F32_CEIL = 0x8d, W_F32_FLOOR = 0x8e, W_F32_TRUNC = 0x8f, W_F32_NEAREST = 0x90,
  W_F32_ADD = 0x92, W_F32_SUB = 0x93, W_F32_MUL = 0x94, W_F32_DIV = 0x95,
  W_F64_NEG = 0x9a, W_F64_CEIL = 0x9b, W_F64_FLOOR = 0x9c, W_F64_TRUNC = 0x9d, W_F64_NEAREST = 0x9e,
  W_F64_ADD = 0xa0, W_F64_SUB = 0xa1, W_F64_MUL = 0xa2, W_F64_DIV = 0xa3,
  W_I32_WRAP_I64 = 0xa7, W_I64_EXTEND_I32_S = 0xac, W_I64_EXTEND_I32_U = 0xad,
  W_F32_CONVERT_I32_S = 0xb2, W_F32_CONVERT_I32_U = 0xb3, W_F32_CONVERT_I64_S = 0xb4, W_F32_CONVERT_I64_U = 0xb5,
  W_F32_DEMOTE_F64 = 0xb6,
  W_F64_CONVERT_I32_S = 0xb7, W_F64_CONVERT_I32_U = 0xb8, W_F64_CONVERT_I64_S = 0xb9, W_F64_CONVERT_I64_U = 0xba,
  W_F64_PROMOTE_F32 = 0xbb, W_I32_REINTERPRET_F32 = 0xbc, W_I64_REINTERPRET_F64 = 0xbd,
  W_F32_REINTERPRET_I32 = 0xbe, W_F64_REINTERPRET_I64 = 0xbf, W_I64_EXTEND32_S = 0xc4,
  W_PREFIX_FC = 0xfc,
  WT_I32 = 0x7f, WT_I64 = 0x7e, WT_F32 = 0x7d, WT_F64 = 0x7c, WT_VOID = 0x40,
};

#define JW_MAX_ARGS 16          /* the most arguments of a C call, as JC_MAX_CCALL_ARGS */
#if !WANT_JIT_WASM
#define JIT_WASM_MAX_DEPTH 1000 /* JIT_WASM_DUMP: only the shape of the code */
#endif

/* The helpers that a module imports, in the order of eval.c (new_jit_raw_try). */
enum { JW_EVAL, JW_ALLOC1, JW_RAISE, JW_NHELPERS };

/* The locals of the function: the parameters, a 64-bit local for each register
 * (an Int and a node pointer are kept in the low 32 bits, an Int sign extended),
 * the operands of the last compare, a local for each depth of the C stack,
 * the number of the basic block to go to, and the floating point registers. */
enum {
  JL_ENG, JL_NODE, JL_BASE,     /* the parameters */
  JL_REG,                       /* + enum jc_reg */
  JL_CA = JL_REG + JR_NUM, JL_CB,
  JL_CSTK,                      /* + depth */
};

/* The state of the translation of a function. */
static struct {
  struct ja_buf code;           /* the body of the function */
  int nbb;                      /* the number of basic blocks */
  int *bb_of_label;             /* the basic block that starts at a label */
  int *bb_first;                /* the first instruction of a basic block */
  int *bb_depth;                /* the C-stack depth at the start of a basic block, or -1 if it cannot be reached */
  bool *bb_falls;               /* the end of the basic block can be reached: it falls through to the next */
  int *order, norder;           /* the basic blocks that can be reached, in the order of the code */
  int *pos;                     /* the place of a basic block in order, or -1 */
  bool loop;                    /* there is a jump back in that order: the code is in a dispatch loop */
  int maxdepth;                 /* the most entries on the C stack */
  int l_pc, l_fd, l_fs;         /* the locals after the C stack: the block to go to, F (f64 x 4), F (f32 x 2) */
  int cmpk;                     /* what the last compare compared: 0 nothing, 1 integers, 2 floating point */
  uint32_t used, written;       /* the registers that the function uses, and those that it writes */
  int ncarg;                    /* the most arguments of a C call: locals after the C stack */
  char argty[JW_MAX_ARGS];      /* the C types of the arguments of the next C call (ffi_sig) */
  int ncfun;                    /* the imported C functions: their index in the table, their ffi_sig */
  struct { uint32_t index; char sig[JW_MAX_ARGS + 2]; } cfun[64];
} jw;

static NORETURN void
ja_decline(const char *why)
{
  ja_why = why;
  MHS_LONGJMP(jc_failed, 2);
}

#define C(x)        jb_byte(&jw.code, (x))
#define GET(l)      do { C(W_LOCAL_GET); jb_u32(&jw.code, (uint32_t)(l)); } while (0)
#define SET(l)      do { C(W_LOCAL_SET); jb_u32(&jw.code, (uint32_t)(l)); } while (0)
#define TEE(l)      do { C(W_LOCAL_TEE); jb_u32(&jw.code, (uint32_t)(l)); } while (0)
#define GETR(r)     GET(JL_REG + (r))
#define SETR(r)     SET(JL_REG + (r))
#define I32(v)      do { C(W_I32_CONST); jb_s64(&jw.code, (int32_t)(v)); } while (0)
#define I64(v)      do { C(W_I64_CONST); jb_s64(&jw.code, (int64_t)(v)); } while (0)
#define MEMARG(off) do { jb_u32(&jw.code, 0); jb_u32(&jw.code, (uint32_t)(off)); } while (0)

/* Push the address [r + off] (an i32) and return the offset for the memarg. */
static int
ja_addr(int r, int off)
{
  GETR(r);
  C(W_I32_WRAP_I64);
  if (off < 0) {
    I32(off);
    C(0x6a);                    /* i32.add */
    return 0;
  }
  return off;
}

/* a := [b + off], of width w (negative: sign extend). */
static void
ja_load(int a, int b, int off, int w)
{
  int k;
  switch (w) {
  case 8: k = W_I64_LOAD; break;
  case 4: k = W_I64_LOAD32_U; break;
  case -4: k = W_I64_LOAD32_S; break;
  case 2: k = W_I64_LOAD16_U; break;
  case -2: k = W_I64_LOAD16_S; break;
  case 1: k = W_I64_LOAD8_U; break;
  case -1: k = W_I64_LOAD8_S; break;
  default: ja_decline("load width");
  }
  off = ja_addr(b, off);
  C(k);
  MEMARG(off);
  SETR(a);
}

/* [b + off] := a, of width w. */
static void
ja_store(int a, int b, int off, int w)
{
  int k;
  switch (w < 0 ? -w : w) {
  case 8: k = W_I64_STORE; break;
  case 4: k = W_I64_STORE32; break;
  case 2: k = W_I64_STORE16; break;
  case 1: k = W_I64_STORE8; break;
  default: ja_decline("store width");
  }
  off = ja_addr(b, off);
  GETR(a);
  C(k);
  MEMARG(off);
}

/* The 32-bit fields of the engine that compiled code keeps in registers. */
static void
ja_load32(int r, int off, bool sign)
{
  GET(JL_ENG);
  C(W_I32_LOAD);
  MEMARG(off);
  C(sign ? W_I64_EXTEND_I32_S : W_I64_EXTEND_I32_U);
  SETR(r);
}

static void
ja_store32(int r, int off)
{
  GET(JL_ENG);
  GETR(r);
  C(W_I32_WRAP_I64);
  C(W_I32_STORE);
  MEMARG(off);
}

/* Read the registers of the evaluator that the function uses from eng, at
 * entry and after a call of a helper. */
static void
ja_load_state(void)
{
  if (jw.used & (1u << JR_STK))
    ja_load32(JR_STK, (int)offsetof(struct engine, stack_ptr), false);
  if (jw.used & (1u << JR_BUMP))
    ja_load32(JR_BUMP, (int)offsetof(struct engine, bump_ptr), false);
  if (jw.used & (1u << JR_BEND))
    ja_load32(JR_BEND, (int)offsetof(struct engine, bump_end), false);
  if (jw.used & (1u << JR_SLICE))
    ja_load32(JR_SLICE, (int)offsetof(struct engine, glob_slice), true);
}

/* Write those that the function changes to eng, before a call of a helper
 * and before a return.  eng has the others already. */
static void
ja_save_state(void)
{
  if (jw.written & (1u << JR_STK))
    ja_store32(JR_STK, (int)offsetof(struct engine, stack_ptr));
  if (jw.written & (1u << JR_BUMP))
    ja_store32(JR_BUMP, (int)offsetof(struct engine, bump_ptr));
  if (jw.written & (1u << JR_BEND))
    ja_store32(JR_BEND, (int)offsetof(struct engine, bump_end));
  if (jw.written & (1u << JR_SLICE))
    ja_store32(JR_SLICE, (int)offsetof(struct engine, glob_slice));
}

/* The registers that instruction x writes, and those that it names. */
static uint32_t
ja_writes(const struct jc_insn *x)
{
  switch (x->op) {
  case JI_CALL_JIT:
    return (1u << JR_R0) | (1u << JR_STK) | (1u << JR_SLICE) | (1u << JR_T2) | (1u << JR_T3);
  case JI_PUSH: case JI_POP: case JI_ADDSTKW:
    return (1u << JR_STK) | (x->op == JI_POP ? 1u << x->a : 0);
  case JI_POP2:
    return (1u << JR_STK) | (1u << x->a) | (1u << x->b);
  case JI_LI: case JI_MOV: case JI_MOVW: case JI_ADD: case JI_SUB: case JI_MUL: case JI_SDIV: case JI_UDIV:
  case JI_SREM: case JI_UREM: case JI_AND: case JI_OR: case JI_XOR: case JI_SHL: case JI_SHR: case JI_SAR:
  case JI_MSUB: case JI_NEG: case JI_NOT: case JI_CLZ: case JI_CTZ: case JI_POPCNT: case JI_ADDI: case JI_SUBI:
  case JI_SHLI: case JI_SHRI: case JI_SARI: case JI_SUBSIW: case JI_LOAD: case JI_LOADU: case JI_LOADM:
  case JI_CPOP: case JI_UBFXW: case JI_ANDIW_BITS: case JI_ORI1: case JI_BIC1: case JI_SHRIW:
  case JI_FMOVFROM: case JI_FCVTZS:
    return 1u << x->a;
  default:
    return 0;
  }
}

static uint32_t
ja_names(const struct jc_insn *x)
{
  if (x->op == JI_LABEL || x->op == JI_LI || x->op == JI_B || x->op == JI_BCOND)
    return x->op == JI_LI ? 1u << x->a : 0;
  return (1u << x->a) | (1u << x->b) | (1u << x->c) | (1u << x->d) | ja_writes(x);
}

/* Return to the evaluator, which continues at top with R0. */
static void
ja_return(void)
{
  ja_save_state();
  GETR(JR_R0);
  C(W_I32_WRAP_I64);
  C(W_RETURN);
}

/* A jump, conditional if cond, from basic block j to the label l.  Forward to
 * a later block it is a br out of the blocks; to this block or an earlier one
 * it sets the block to go to, and goes round the dispatch loop. */
static void ja_goto(int j, int k, bool cond);

static void
ja_jump(int j, int l, bool cond)
{
  if (jw.bb_of_label[l] < 0)
    ja_decline("missing label");
  ja_goto(j, jw.pos[jw.bb_of_label[l]], cond);
}

/* A jump, conditional if cond, from the basic block at place j of the order
 * to the one at place k.  Forward it is a br out of the blocks; to this block
 * or an earlier one it sets the place to go to, and goes round the dispatch
 * loop. */
static void
ja_goto(int j, int k, bool cond)
{
  if (k > j) {
    C(cond ? W_BR_IF : W_BR);
    jb_u32(&jw.code, (uint32_t)(k - j - 1));
    return;
  }
  if (!jw.loop)
    ja_decline("a jump back without a loop");
  int loop = jw.norder - 1 - j; /* the depth of the dispatch loop */
  if (cond) {
    C(W_IF);
    C(WT_VOID);
    loop++;
  }
  I32(k);
  SET(jw.l_pc);
  C(W_BR);
  jb_u32(&jw.code, (uint32_t)loop);
  if (cond)
    C(W_END);
}

/* Push the condition c of the last compare, an i32. */
static void
ja_cond_value(int c)
{
  static const uint8_t iops[] = {
    [JC_EQ] = W_I64_EQ, [JC_NE] = W_I64_NE, [JC_LT] = W_I64_LT_S, [JC_LE] = W_I64_LE_S,
    [JC_GT] = W_I64_GT_S, [JC_GE] = W_I64_GE_S, [JC_LO] = W_I64_LT_U, [JC_LS] = W_I64_LE_U,
    [JC_HI] = W_I64_GT_U, [JC_HS] = W_I64_GE_U,
  };
  static const uint8_t fops[] = {
    [JC_FEQ - JC_FEQ] = W_F64_EQ, [JC_FNE - JC_FEQ] = W_F64_NE, [JC_FLT - JC_FEQ] = W_F64_LT,
    [JC_FLE - JC_FEQ] = W_F64_LE, [JC_FGT - JC_FEQ] = W_F64_GT, [JC_FGE - JC_FEQ] = W_F64_GE,
  };
  if (c < JC_FEQ) {
    if (jw.cmpk != 1)
      ja_decline(jw.cmpk ? "an integer branch after a floating point compare" : "a branch on flags from before a label");
    GET(JL_CA);
    GET(JL_CB);
    C(iops[c]);
  } else {
    if (jw.cmpk != 2)
      ja_decline(jw.cmpk ? "a floating point branch after an integer compare" : "a branch on flags from before a label");
    GET(jw.l_fd + 2);
    GET(jw.l_fd + 3);
    C(fops[c - JC_FEQ]);
  }
}

/* After an integer operation on an Int that is smaller than a register, keep
 * the result sign extended. */
static void
ja_width(int w)
{
  if (w == 4)
    C(W_I64_EXTEND32_S);
}

/* Push register r; for an unsigned operation on a 32-bit Int, zero extended. */
static void
ja_getu(int r, int w)
{
  GETR(r);
  if (w == 4) {
    C(W_I32_WRAP_I64);
    C(W_I64_EXTEND_I32_U);
  }
}

/* The floating point register r of type ty. */
static int
ja_freg(int ty, int r)
{
  return ty == JT_FLT ? jw.l_fs + r : jw.l_fd + r;
}

/* The basic blocks, and the C-stack depth at the start of each.  The C stack
 * (JI_CPUSH, JI_CPOP) is a local for each depth, so the depth at an
 * instruction must be the same on every path to it. */
static bool
ja_falls_through(const struct jc_insn *i)
{
  return !(i->op == JI_B || i->op == JI_BR || i->op == JI_RET || i->op == JI_JMP_ABS);
}

static void
ja_blocks(const struct jc_insn *is, int n, int nlabels)
{
  jw.bb_of_label = jc_alloc((size_t)(nlabels + 1) * sizeof(int));
  for (int l = 0; l <= nlabels; l++)
    jw.bb_of_label[l] = -1;
  jw.nbb = 1;
  for (int i = 0; i < n; i++)
    if (is[i].op == JI_LABEL && i > 0)
      jw.nbb++;
  jw.bb_first = jc_alloc((size_t)(jw.nbb + 1) * sizeof(int));
  jw.bb_depth = jc_alloc((size_t)(jw.nbb + 1) * sizeof(int));
  jw.bb_falls = jc_alloc((size_t)(jw.nbb + 1) * sizeof(bool));
  int k = 0;
  jw.bb_first[0] = 0;
  for (int i = 0; i < n; i++) {
    if (is[i].op == JI_LABEL) {
      if (i > 0)
        jw.bb_first[++k] = i;
      if (is[i].imm < 0 || is[i].imm > nlabels)
        ja_decline("bad label");
      jw.bb_of_label[is[i].imm] = k;
    }
  }
  jw.bb_first[jw.nbb] = n;
  for (int b = 0; b < jw.nbb; b++)
    jw.bb_depth[b] = -1;
  jw.bb_depth[0] = 0;
  jw.maxdepth = 0;
  /* A worklist of blocks whose depth is known. */
  int *work = jc_alloc((size_t)(jw.nbb + 1) * sizeof(int));
  int nwork = 0;
  work[nwork++] = 0;
  while (nwork > 0) {
    int b = work[--nwork];
    int d = jw.bb_depth[b];
    bool falls = true;
    for (int i = jw.bb_first[b]; i < jw.bb_first[b + 1]; i++) {
      const struct jc_insn *x = &is[i];
      int t = -1;
      switch (x->op) {
      case JI_CPUSH: d++; break;
      case JI_CPOP: d--; break;
      case JI_CCALL_ARG: if (x->b == 1) d--; break;   /* an argument from the C stack */
      case JI_CCALL_CALL:
        if (x->imm2 > JW_MAX_ARGS)
          ja_decline("too many arguments");
        if (x->imm2 > jw.ncarg)
          jw.ncarg = x->imm2;
        break;
      case JI_B: case JI_BCOND: case JI_TBZW: case JI_TBNZW: case JI_CHECK_RNF:
        t = x->imm < 0 || x->imm > nlabels ? -1 : jw.bb_of_label[x->imm];
        if (t < 0)
          ja_decline("missing label");
        break;
      default: break;
      }
      if (d < 0)
        ja_decline("C stack underflow");
      if (d > jw.maxdepth)
        jw.maxdepth = d;
      if (t >= 0) {
        if (jw.bb_depth[t] < 0) {
          jw.bb_depth[t] = d;
          work[nwork++] = t;
        } else if (jw.bb_depth[t] != d) {
          ja_decline("the C-stack depth differs between two paths to a label");
        }
      }
      if (!ja_falls_through(x)) {
        falls = false;
        break;
      }
    }
    jw.bb_falls[b] = falls && b + 1 < jw.nbb;
    if (falls && b + 1 < jw.nbb) {
      if (jw.bb_depth[b + 1] < 0) {
        jw.bb_depth[b + 1] = d;
        work[nwork++] = b + 1;
      } else if (jw.bb_depth[b + 1] != d) {
        ja_decline("the C-stack depth differs between two paths to a label");
      }
    }
  }
}

/* The order of the code: the basic blocks that can be reached, in reverse
 * postorder from the first.  A jump in it goes forward unless it closes a
 * loop of the program, so most functions need no dispatch loop.  Each block
 * visits the targets of its jumps before the block that it falls through to,
 * which then comes right after it. */
static void
ja_order(const struct jc_insn *is, int nlabels)
{
  int nbb = jw.nbb;
  jw.order = jc_alloc((size_t)(nbb + 1) * sizeof(int));
  jw.pos = jc_alloc((size_t)(nbb + 1) * sizeof(int));
  int *post = jc_alloc((size_t)(nbb + 1) * sizeof(int));
  int *stack = jc_alloc((size_t)(nbb + 1) * sizeof(int));
  int *next = jc_alloc((size_t)(nbb + 1) * sizeof(int));   /* the next instruction to look at, or -1 */
  int npost = 0, sp = 0;
  for (int b = 0; b < nbb; b++)
    jw.pos[b] = -1;
  /* pos marks a visited block with -2 during the walk. */
  jw.pos[0] = -2;
  stack[sp] = 0;
  next[sp++] = jw.bb_first[0];
  while (sp > 0) {
    int b = stack[sp - 1];
    int t = -1;
    int i = next[sp - 1];
    if (i >= 0) {
      /* The next successor of b: a jump target, then the fall through. */
      for (; i < jw.bb_first[b + 1]; i++) {
        const struct jc_insn *x = &is[i];
        if (x->op == JI_B || x->op == JI_BCOND || x->op == JI_TBZW || x->op == JI_TBNZW || x->op == JI_CHECK_RNF)
          if (x->imm >= 0 && x->imm <= nlabels && jw.bb_of_label[x->imm] >= 0) {
            t = jw.bb_of_label[x->imm];
            i = ja_falls_through(x) ? i + 1 : jw.bb_first[b + 1];
            break;
          }
        if (!ja_falls_through(x)) {
          i = jw.bb_first[b + 1];
          break;
        }
      }
      if (t < 0 && i >= jw.bb_first[b + 1]) {
        if (jw.bb_falls[b])
          t = b + 1;
        i = -1;
      }
      next[sp - 1] = i;
    }
    if (t >= 0) {
      if (jw.pos[t] == -1) {
        jw.pos[t] = -2;
        stack[sp] = t;
        next[sp++] = jw.bb_first[t];
      }
      continue;
    }
    if (i < 0) {
      post[npost++] = b;
      sp--;
    }
  }
  jw.norder = npost;
  for (int p = 0; p < npost; p++) {
    jw.order[p] = post[npost - 1 - p];
    jw.pos[jw.order[p]] = p;
  }
  /* A jump back, or a fall through to an earlier block, needs the loop. */
  jw.loop = false;
  for (int p = 0; p < npost; p++) {
    int b = jw.order[p];
    for (int i = jw.bb_first[b]; i < jw.bb_first[b + 1]; i++) {
      const struct jc_insn *x = &is[i];
      if (x->op == JI_B || x->op == JI_BCOND || x->op == JI_TBZW || x->op == JI_TBNZW || x->op == JI_CHECK_RNF)
        if (jw.pos[jw.bb_of_label[x->imm]] <= p)
          jw.loop = true;
      if (!ja_falls_through(x))
        break;
    }
    if (jw.bb_falls[b] && jw.pos[b + 1] <= p)
      jw.loop = true;
  }
}

/* The index of the imported function at index ix of the table of the
 * runtime: a C function of the type sig (ffi_sig), or compiled code (sig ""),
 * of the type of f. */
static uint32_t
ja_import(uint32_t ix, const char *sig)
{
  int k;
  for (k = 0; k < jw.ncfun && jw.cfun[k].index != ix; k++)
    ;
  if (k == jw.ncfun) {
    if (k >= (int)(sizeof jw.cfun / sizeof jw.cfun[0]))
      ja_decline("too many imported functions");
    jw.cfun[k].index = ix;
    strcpy(jw.cfun[k].sig, sig);
    jw.ncfun++;
  }
  return (uint32_t)(JW_NHELPERS + k);
}

/* Translate instruction x, in basic block j, at C-stack depth *dp. */
static void
ja_insn(const struct jc_insn *x, int j, int *dp)
{
  int a = x->a, b = x->b, c = x->c, w = x->imm2;
  int d = *dp;
  switch (x->op) {
  case JI_LABEL:
    break;
  case JI_LI:
    I64((int64_t)x->imm64);
    SETR(a);
    break;
  case JI_B:
    ja_jump(j, x->imm, false);
    break;
  case JI_BCOND:
    ja_cond_value(a);
    ja_jump(j, x->imm, true);
    break;
  case JI_TBZW:
  case JI_TBNZW:
    GETR(a);
    C(W_I32_WRAP_I64);
    I32((uint32_t)1 << w);
    C(W_I32_AND);
    if (x->op == JI_TBZW)
      C(W_I32_EQZ);
    ja_jump(j, x->imm, true);
    break;
  case JI_BR:                   /* the code of a stub: go to the function in R0 */
    ja_return();
    break;
  case JI_JMP_ABS:
    switch (x->imm) {
    case -1:
      /* JB_TAIL_JIT: R0 is the D_JIT node of the compiled function at index
       * imm64 of the table.  The instructions have pushed its spine above the
       * same base and counted the reduction, so it is a tail call of its f,
       * which returns to our caller.  See Note [Tail calls of compiled code]. */
      ja_save_state();
      GET(JL_ENG);
      GETR(JR_R0);
      C(W_I32_WRAP_I64);
      GET(JL_BASE);
      C(W_RETURN_CALL);
      jb_u32(&jw.code, ja_import((uint32_t)x->imm64, ""));
      break;
    case -2:                    /* JTK_SELF: the same, of the function itself */
      ja_save_state();
      GET(JL_ENG);
      GETR(JR_R0);
      C(W_I32_WRAP_I64);
      GET(JL_BASE);
      C(W_RETURN_CALL);
      jb_u32(&jw.code, (uint32_t)(JW_NHELPERS + jw.ncfun));
      break;
    case JH_TOP: case JH_EVALA: case JH_RET: case JH_YIELD:
      ja_return();
      break;
    case JH_STACKERR: case JH_DIV0: case JH_OVF:
      ja_save_state();
      GET(JL_ENG);
      I32(x->imm == JH_STACKERR ? 0 : x->imm == JH_DIV0 ? 1 : 2);
      C(W_CALL);
      jb_u32(&jw.code, JW_RAISE);
      C(W_UNREACHABLE);
      break;
    default:
      ja_decline("a jump to an unknown helper");
    }
    break;
  case JI_CALL_JIT: {
    /* See Note [Direct calls of compiled code].  T3 is the base. */
#if WANT_JIT_WASM
    int depth_off = (int)offsetof(struct engine, jit_depth);
    int calls_off = (int)offsetof(struct engine, num_jit_calls);
#else
    int depth_off = 0, calls_off = 0;   /* JIT_WASM_DUMP: only the shape of the code */
#endif
    C(W_BLOCK); C(WT_VOID);     /* done */
    C(W_BLOCK); C(WT_VOID);     /* slow: evaluate R0 with the helper */
    /* The depth guard and the slice. */
    GET(JL_ENG);
    C(W_I32_LOAD); MEMARG(depth_off);
    I32(JIT_WASM_MAX_DEPTH);
    C(0x4e);                    /* i32.ge_s */
    C(W_BR_IF); jb_u32(&jw.code, 0);
    GETR(JR_SLICE);
    I64(1);
    C(W_I64_LE_S);
    C(W_BR_IF); jb_u32(&jw.code, 0);
    GETR(JR_STK);
    SETR(JR_T3);
    for (int k = 0; k < a; k++) {   /* push the spine; R0 := the function */
      GETR(JR_STK);
      I64(JC_PTR_SIZE);
      C(W_I64_SUB);
      SETR(JR_STK);
      ja_store(JR_R0, JR_STK, 0, JC_PTR_SIZE);
      ja_load(JR_R0, JR_R0, 0, JC_PTR_SIZE);
    }
    GETR(JR_SLICE);
    I64(1);
    C(W_I64_SUB);
    SETR(JR_SLICE);
    GET(JL_ENG);
    GET(JL_ENG);
    C(W_I32_LOAD); MEMARG(depth_off);
    I32(1);
    C(0x6a);                    /* i32.add */
    C(W_I32_STORE); MEMARG(depth_off);
    GET(JL_ENG);
    GET(JL_ENG);
    C(W_I32_LOAD); MEMARG(calls_off);
    I32(1);
    C(0x6a);
    C(W_I32_STORE); MEMARG(calls_off);
    ja_save_state();
    GET(JL_ENG);
    GETR(JR_R0);
    C(W_I32_WRAP_I64);
    GETR(JR_T3);
    C(W_I32_WRAP_I64);
    C(W_CALL);
    jb_u32(&jw.code, x->imm == -2 ? (uint32_t)(JW_NHELPERS + jw.ncfun) : ja_import((uint32_t)x->imm64, ""));
    C(W_I64_EXTEND_I32_U);
    SETR(JR_R0);
    GET(JL_ENG);
    GET(JL_ENG);
    C(W_I32_LOAD); MEMARG(depth_off);
    I32(1);
    C(0x6b);                    /* i32.sub */
    C(W_I32_STORE); MEMARG(depth_off);
    ja_load_state();
    /* Something left on the stack: the helper goes on from its root. */
    GETR(JR_STK);
    GETR(JR_T3);
    C(W_I64_NE);
    C(W_IF); C(WT_VOID);
    ja_load(JR_R0, JR_T3, -JC_PTR_SIZE, JC_PTR_SIZE);
    GETR(JR_T3);
    SETR(JR_STK);
    C(W_BR); jb_u32(&jw.code, 1);
    C(W_END);
    /* A value node is the value: a virtual constructor (a constructor
     * without fields), a data node (bit 0 of its tag) of D_INT to D_WEAK, or
     * a compact constructor (above D_JIT).  An application (a pointer in its
     * tag), an indirection, and anything else go to the helper, as in
     * jit_wasm_eval. */
    GETR(JR_R0);
    C(W_I32_WRAP_I64);
    I32(2);
    C(W_I32_AND);
    C(W_IF); C(WT_VOID);
    GETR(JR_R0);
    C(W_I32_WRAP_I64);
    I32((1 << (PTR_TAG_BITS + PTR_TAG_TAG_BITS)) - 1);
    C(W_I32_AND);
    I32(MK_TAG(V_CONSTR));
    C(0x46);                    /* i32.eq */
    C(W_BR_IF); jb_u32(&jw.code, 2);    /* done */
    C(W_BR); jb_u32(&jw.code, 1);       /* slow */
    C(W_END);
    ja_load(JR_T2, JR_R0, 0, JC_PTR_SIZE);
    GETR(JR_T2);
    C(W_I32_WRAP_I64);
    I32(1);
    C(W_I32_AND);
    C(W_I32_EQZ);
    C(W_BR_IF); jb_u32(&jw.code, 0);
    GETR(JR_T2);
    I64(MK_DATA_TAG(D_JIT));
    C(W_I64_GT_U);
    GETR(JR_T2);
    I64(MK_DATA_TAG(D_INT));
    C(W_I64_GE_U);
    GETR(JR_T2);
    I64(MK_DATA_TAG(D_WEAK));
    C(W_I64_LE_U);
    C(W_I32_AND);
    C(0x72);                    /* i32.or */
    C(W_BR_IF); jb_u32(&jw.code, 1);
    C(W_END);                   /* slow */
    ja_save_state();
    GET(JL_ENG);
    GETR(JR_R0);
    C(W_I32_WRAP_I64);
    C(W_CALL);
    jb_u32(&jw.code, JW_EVAL);
    C(W_I64_EXTEND_I32_U);
    SETR(JR_R0);
    ja_load_state();
    C(W_END);                   /* done */
    jw.cmpk = 0;
    break;
  }
  case JI_CALL_ABS:
    if (x->imm != JH_JIT_EVALA && x->imm != JH_ALLOC1_SLOW)
      ja_decline("a call of an unknown helper");
    ja_save_state();
    GET(JL_ENG);
    GETR(JR_R0);
    C(W_I32_WRAP_I64);
    C(W_CALL);
    jb_u32(&jw.code, x->imm == JH_JIT_EVALA ? JW_EVAL : JW_ALLOC1);
    C(W_I64_EXTEND_I32_U);
    SETR(x->imm == JH_JIT_EVALA ? JR_R0 : JR_R1);
    ja_load_state();
    jw.cmpk = 0;                /* the native helper changes the flags */
    break;
  case JI_MOV:
    GETR(b);
    SETR(a);
    break;
  case JI_MOVW:
    GETR(b);
    if (w == 4) {
      C(W_I64_EXTEND32_S);
    } else {
      C(W_I32_WRAP_I64);
      C(W_I64_EXTEND_I32_U);
    }
    SETR(a);
    break;
  case JI_SHL: case JI_SAR: case JI_SHR:
  case JI_SHLI: case JI_SARI: case JI_SHRI: {
    /* A shift of a 32-bit Int is an i32 shift, which takes the count modulo
     * 32, as the C evaluator does on wasm32.  The opcodes are in the order
     * shl, shr_s, shr_u. */
    bool w32 = w == 4;
    bool imm = x->op == JI_SHLI || x->op == JI_SARI || x->op == JI_SHRI;
    int k = x->op == JI_SHL || x->op == JI_SHLI ? 0 : x->op == JI_SAR || x->op == JI_SARI ? 1 : 2;
    GETR(b);
    if (w32)
      C(W_I32_WRAP_I64);
    if (imm && w32) {
      I32(x->imm);
    } else if (imm) {
      I64(x->imm);
    } else {
      GETR(c);
      if (w32)
        C(W_I32_WRAP_I64);
    }
    C((w32 ? W_I32_SHL : W_I64_SHL) + k);
    if (w32)
      C(W_I64_EXTEND_I32_S);
    SETR(a);
    break;
  }
  case JI_ADD: case JI_SUB: case JI_MUL: case JI_AND: case JI_OR: case JI_XOR:
  case JI_SDIV: case JI_SREM: {
    static const uint8_t ops[] = {
      [JI_ADD] = W_I64_ADD, [JI_SUB] = W_I64_SUB, [JI_MUL] = W_I64_MUL, [JI_AND] = W_I64_AND,
      [JI_OR] = W_I64_OR, [JI_XOR] = W_I64_XOR, [JI_SDIV] = W_I64_DIV_S, [JI_SREM] = W_I64_REM_S,
    };
    GETR(b);
    GETR(c);
    C(ops[x->op]);
    ja_width(w);
    SETR(a);
    break;
  }
  case JI_UDIV: case JI_UREM:
    ja_getu(b, w);
    ja_getu(c, w);
    C(x->op == JI_UDIV ? W_I64_DIV_U : W_I64_REM_U);
    ja_width(w);
    SETR(a);
    break;
  case JI_MSUB:
    GETR(x->d);
    GETR(b);
    GETR(c);
    C(W_I64_MUL);
    C(W_I64_SUB);
    ja_width(w);
    SETR(a);
    break;
  case JI_NEG:
    I64(0);
    GETR(b);
    C(W_I64_SUB);
    ja_width(w);
    SETR(a);
    break;
  case JI_NOT:
    GETR(b);
    I64(-1);
    C(W_I64_XOR);
    ja_width(w);
    SETR(a);
    break;
  case JI_CLZ: case JI_CTZ: case JI_POPCNT:
    GETR(b);
    if (w == 4) {
      C(W_I32_WRAP_I64);
      C(x->op == JI_CLZ ? W_I32_CLZ : x->op == JI_CTZ ? W_I32_CTZ : W_I32_POPCNT);
      C(W_I64_EXTEND_I32_U);
    } else {
      C(x->op == JI_CLZ ? W_I64_CLZ : x->op == JI_CTZ ? W_I64_CTZ : W_I64_POPCNT);
    }
    SETR(a);
    break;
  case JI_ADDI: case JI_SUBI:
    GETR(b);
    I64(x->imm);
    C(x->op == JI_ADDI ? W_I64_ADD : W_I64_SUB);
    ja_width(w);
    SETR(a);
    break;
  case JI_CMP:
    GETR(a);
    SET(JL_CA);
    GETR(b);
    SET(JL_CB);
    jw.cmpk = 1;
    break;
  case JI_CMPI:
  case JI_CMNI:
    GETR(a);
    SET(JL_CA);
    I64(x->op == JI_CMPI ? (int64_t)x->imm : -(int64_t)x->imm);
    SET(JL_CB);
    jw.cmpk = 1;
    break;
  case JI_CMPIW:
    GETR(a);
    C(W_I64_EXTEND32_S);
    SET(JL_CA);
    I64((int32_t)x->imm);
    SET(JL_CB);
    jw.cmpk = 1;
    break;
  case JI_SUBSIW:
    GETR(b);
    I64(x->imm);
    C(W_I64_SUB);
    C(W_I64_EXTEND32_S);
    TEE(JL_CA);
    SETR(a);
    I64(0);
    SET(JL_CB);
    jw.cmpk = 1;
    break;
  case JI_LOAD:
  case JI_LOADU:
    ja_load(a, b, x->imm, w);
    break;
  case JI_STORE:
    ja_store(a, b, x->imm, w);
    break;
  case JI_LOADM:
    ja_load(a, b, 0, x->imm);
    break;
  case JI_STOREM:
    ja_store(a, b, 0, x->imm);
    break;
  case JI_PUSH:
    GETR(JR_STK);
    I64(JC_PTR_SIZE);
    C(W_I64_SUB);
    SETR(JR_STK);
    ja_store(a, JR_STK, 0, JC_PTR_SIZE);
    break;
  case JI_POP:
    ja_load(a, JR_STK, 0, JC_PTR_SIZE);
    GETR(JR_STK);
    I64(JC_PTR_SIZE);
    C(W_I64_ADD);
    SETR(JR_STK);
    break;
  case JI_POP2:
    ja_load(a, JR_STK, 0, JC_PTR_SIZE);
    ja_load(b, JR_STK, JC_PTR_SIZE, JC_PTR_SIZE);
    GETR(JR_STK);
    I64(2 * JC_PTR_SIZE);
    C(W_I64_ADD);
    SETR(JR_STK);
    break;
  case JI_CPUSH:
    GETR(a);
    SET(JL_CSTK + d);
    d++;
    break;
  case JI_CPOP:
    d--;
    GET(JL_CSTK + d);
    SETR(a);
    break;
  case JI_UBFXW:
    GETR(b);
    C(W_I32_WRAP_I64);
    I32(x->imm);
    C(W_I32_SHR_U);
    I32(x->imm2 >= 32 ? -1 : (int32_t)(((uint32_t)1 << x->imm2) - 1));
    C(W_I32_AND);
    C(W_I64_EXTEND_I32_U);
    SETR(a);
    break;
  case JI_ANDIW_BITS:
    GETR(b);
    C(W_I32_WRAP_I64);
    I32((int32_t)(((uint32_t)1 << x->imm) - 1));
    C(W_I32_AND);
    C(W_I64_EXTEND_I32_U);
    SETR(a);
    break;
  case JI_SHRIW:
    GETR(b);
    C(W_I32_WRAP_I64);
    I32(x->imm);
    C(W_I32_SHR_U);
    C(W_I64_EXTEND_I32_U);
    SETR(a);
    break;
  case JI_ORI1:
    GETR(b);
    I64(1);
    C(W_I64_OR);
    SETR(a);
    break;
  case JI_BIC1:
    GETR(b);
    I64(~(int64_t)1);
    C(W_I64_AND);
    SETR(a);
    break;
  case JI_ADDSTKW:
    GETR(JR_STK);
    ja_getu(a, 4);
    I64(JC_PTR_SIZE);
    C(W_I64_MUL);
    C(W_I64_ADD);
    SETR(JR_STK);
    break;
  case JI_FMOVTO:
    GETR(b);
    if (x->ty == JT_FLT) {
      C(W_I32_WRAP_I64);
      C(W_F32_REINTERPRET_I32);
    } else {
      C(W_F64_REINTERPRET_I64);
    }
    SET(ja_freg(x->ty, a));
    break;
  case JI_FMOVFROM:
    GET(ja_freg(x->ty, b));
    if (x->ty == JT_FLT) {
      C(W_I32_REINTERPRET_F32);
      C(W_I64_EXTEND_I32_U);
    } else {
      C(W_I64_REINTERPRET_F64);
    }
    SETR(a);
    break;
  case JI_FADD: case JI_FSUB: case JI_FMUL: case JI_FDIV: {
    bool f32 = x->ty == JT_FLT;
    int k = x->op - JI_FADD;
    GET(ja_freg(x->ty, b));
    GET(ja_freg(x->ty, c));
    C((f32 ? W_F32_ADD : W_F64_ADD) + k);
    SET(ja_freg(x->ty, a));
    break;
  }
  case JI_FNEG: case JI_FRINTZ: case JI_FRINTM: case JI_FRINTP: case JI_FRINTN: {
    bool f32 = x->ty == JT_FLT;
    GET(ja_freg(x->ty, b));
    switch (x->op) {
    case JI_FNEG: C(f32 ? W_F32_NEG : W_F64_NEG); break;
    case JI_FRINTZ: C(f32 ? W_F32_TRUNC : W_F64_TRUNC); break;
    case JI_FRINTM: C(f32 ? W_F32_FLOOR : W_F64_FLOOR); break;
    case JI_FRINTP: C(f32 ? W_F32_CEIL : W_F64_CEIL); break;
    default: C(f32 ? W_F32_NEAREST : W_F64_NEAREST); break;
    }
    SET(ja_freg(x->ty, a));
    break;
  }
  case JI_SCVTF: case JI_UCVTF: {
    bool f32 = x->ty == JT_FLT, u = x->op == JI_UCVTF;
    GETR(b);
    if (w == 4) {
      C(W_I32_WRAP_I64);
      C(f32 ? (u ? W_F32_CONVERT_I32_U : W_F32_CONVERT_I32_S) : (u ? W_F64_CONVERT_I32_U : W_F64_CONVERT_I32_S));
    } else {
      C(f32 ? (u ? W_F32_CONVERT_I64_U : W_F32_CONVERT_I64_S) : (u ? W_F64_CONVERT_I64_U : W_F64_CONVERT_I64_S));
    }
    SET(ja_freg(x->ty, a));
    break;
  }
  case JI_FCVTZS:
    GET(ja_freg(x->ty, b));
    C(W_PREFIX_FC);
    jb_u32(&jw.code, x->ty == JT_FLT ? 4 : 6);   /* i64.trunc_sat_f32_s, i64.trunc_sat_f64_s */
    ja_width(w);
    SETR(a);
    break;
  case JI_FCVT:
    if (x->ty == JT_DBL) {
      GET(ja_freg(JT_FLT, b));
      C(W_F64_PROMOTE_F32);
    } else {
      GET(ja_freg(JT_DBL, b));
      C(W_F32_DEMOTE_F64);
    }
    SET(ja_freg(x->ty, a));
    break;
  case JI_FCMP:
    GET(ja_freg(x->ty, a));
    if (x->ty == JT_FLT)
      C(W_F64_PROMOTE_F32);
    SET(jw.l_fd + 2);
    GET(ja_freg(x->ty, b));
    if (x->ty == JT_FLT)
      C(W_F64_PROMOTE_F32);
    SET(jw.l_fd + 3);
    jw.cmpk = 2;
    break;
  case JI_BLR:
    ja_decline("a call through a register");
  case JI_CHECK_RNF:            /* no C call while rnf runs without errors */
    GET(JL_ENG);
    C(0x2d);                    /* i32.load8_u */
    MEMARG(offsetof(struct engine, doing_rnf));
    ja_jump(j, x->imm, true);
    break;
  case JI_CCALL_ARG:            /* argument imm2 of the next C call, of the C type imm */
    /* The arguments come last first: the last from R0, the others off the C stack. */
    if (x->imm2 < 0 || x->imm2 >= jw.ncarg)
      ja_decline("a C argument");
    if (b == 0) {
      GETR(JR_R0);
    } else {
      d--;
      GET(JL_CSTK + d);
    }
    SET(JL_CSTK + jw.maxdepth + x->imm2);
    jw.argty[x->imm2] = (char)x->imm;
    break;
  case JI_EV_SAVE:
    ja_save_state();
    break;
  case JI_EV_LOAD:
    ja_load_state();
    break;
  case JI_CCALL_CALL: {
    /* imm is the C type of the result, imm2 the number of arguments, and
     * imm64 the function, an index in the table of the runtime. */
    char sig[JW_MAX_ARGS + 2];
    int n = x->imm2;
    sig[0] = (char)x->imm;
    /* The arguments, in order, as their WebAssembly types (wasm32: an int, an
     * intptr_t and a pointer are i32, an int64_t i64). */
    for (int i = 0; i < n; i++) {
      sig[1 + i] = jw.argty[i];
      GET(JL_CSTK + jw.maxdepth + i);
      switch (sig[1 + i]) {
      case 'd': C(W_F64_REINTERPRET_I64); break;
      case 'f': C(W_I32_WRAP_I64); C(W_F32_REINTERPRET_I32); break;
      case 'L': break;
      default: C(W_I32_WRAP_I64); break;
      }
    }
    sig[1 + n] = 0;
    if (strcmp(x->cmt, "sqrt") == 0 && strcmp(sig, "dd") == 0) {
      C(0x9f);                  /* f64.sqrt, as C's sqrt: correctly rounded */
    } else {
      C(W_CALL);
      jb_u32(&jw.code, ja_import((uint32_t)x->imm64, sig));
    }
    switch (sig[0]) {
    case 'd': C(W_I64_REINTERPRET_F64); SETR(JR_R0); break;
    case 'f': C(W_I32_REINTERPRET_F32); C(W_I64_EXTEND_I32_U); SETR(JR_R0); break;
    case 'L': SETR(JR_R0); break;
    case 'v': break;
    case 'p': C(W_I64_EXTEND_I32_U); SETR(JR_R0); break;
    default: C(W_I64_EXTEND_I32_S); SETR(JR_R0); break;   /* an Int or a Word stays sign extended */
    }
    jw.cmpk = 0;                /* the native call changes the flags */
    break;
  }
  case JI_CCALL_RET:            /* JI_CCALL_CALL has put the value in R0 */
    break;
  default:
    ja_decline("an unknown instruction");
  }
  *dp = d;
}

/* Translate the instructions is[0..n-1] of a function, with labels 0..nlabels-1.
 * Returns the number of bytes of the module, and the module in *code, or -1
 * when the backend declines the function (ja_why says why). */
static int
ja_assemble(const struct jc_insn *is, int n, int nlabels, uint8_t **code)
{
  ja_offs = jc_alloc((size_t)(n + 1) * sizeof(int));
  *code = 0;
  memset(&jw, 0, sizeof jw);
  ja_why = NULL;
  jmp_buf saved;
  memcpy(&saved, &jc_failed, sizeof(jmp_buf));
  if (MHS_SETJMP(jc_failed)) {
    /* The backend declined (or ran out of memory): the caller lists the
     * function, then fails. */
    memcpy(&jc_failed, &saved, sizeof(jmp_buf));
    if (!ja_why)
      ja_why = jc_why;
    return -1;
  }

  ja_blocks(is, n, nlabels);
  ja_order(is, nlabels);
  /* The imported functions first, so that the index of f is known. */
  for (int i = 0; i < n; i++) {
    const struct jc_insn *x = &is[i];
    if (x->op == JI_CCALL_ARG && x->imm2 >= 0 && x->imm2 < JW_MAX_ARGS) {
      jw.argty[x->imm2] = (char)x->imm;
    } else if (x->op == JI_CCALL_CALL && x->imm2 <= JW_MAX_ARGS) {
      char sig[JW_MAX_ARGS + 2];
      sig[0] = (char)x->imm;
      memcpy(sig + 1, jw.argty, (size_t)x->imm2);
      sig[1 + x->imm2] = 0;
      if (!(strcmp(x->cmt, "sqrt") == 0 && strcmp(sig, "dd") == 0))
        (void)ja_import((uint32_t)x->imm64, sig);
    } else if ((x->op == JI_JMP_ABS || x->op == JI_CALL_JIT) && x->imm == -1) {
      (void)ja_import((uint32_t)x->imm64, "");
    }
  }
  int nimports = jw.ncfun;
  for (int i = 0; i < n; i++) {
    jw.used |= ja_names(&is[i]);
    jw.written |= ja_writes(&is[i]);
  }
  jw.l_pc = JL_CSTK + jw.maxdepth + jw.ncarg;   /* the C stack, then the arguments of a C call */
  jw.l_fd = jw.l_pc + 1;
  jw.l_fs = jw.l_fd + 4;

  /* The body: the locals, the prologue, then the dispatch loop with a block
   * for each basic block.  The code of basic block j follows the end of
   * block j, so a br to block k from inside basic block j < k goes to k. */
  struct ja_buf *f = &jw.code;
  jb_u32(f, 4);                                   /* groups of locals */
  jb_u32(f, (uint32_t)(JR_NUM + 2 + jw.maxdepth + jw.ncarg)); C(WT_I64);
  jb_u32(f, 1); C(WT_I32);
  jb_u32(f, 4); C(WT_F64);
  jb_u32(f, 2); C(WT_F32);
  GET(JL_NODE);
  C(W_I64_EXTEND_I32_U);
  SETR(JR_R0);
  ja_load(JR_R1, JR_R0, (int)offsetof(struct node, uarg), JC_PTR_SIZE);  /* the struct jit_desc */
  GET(JL_BASE);
  C(W_I64_EXTEND_I32_U);
  SETR(JR_BASE);
  if (jw.used & (1u << JR_LIMIT))
    ja_load32(JR_LIMIT, (int)offsetof(struct engine, stack_limit), false);
  ja_load_state();
  I64(MK_DATA_TAG(D_INT));
  SETR(JR_DINT);
  I64(MK_DATA_TAG(D_IND));
  SETR(JR_DIND);
  if (jw.loop) {
    C(W_LOOP);
    C(WT_VOID);
  }
  for (int p = 0; p < jw.norder; p++) {
    C(W_BLOCK);
    C(WT_VOID);
  }
  if (jw.loop) {
    GET(jw.l_pc);
    C(W_BR_TABLE);
    jb_u32(f, (uint32_t)jw.norder);
    for (int p = 0; p < jw.norder; p++)
      jb_u32(f, (uint32_t)p);
    jb_u32(f, (uint32_t)(jw.norder - 1));
  }
  for (int i = 0; i <= n; i++)
    ja_offs[i] = 0;
  for (int p = 0; p < jw.norder; p++) {
    int b = jw.order[p];
    C(W_END);
    int dep = jw.bb_depth[b];
    jw.cmpk = 0;
    for (int i = jw.bb_first[b]; i < jw.bb_first[b + 1]; i++) {
      ja_offs[i] = f->n;
      ja_insn(&is[i], p, &dep);
      if (!ja_falls_through(&is[i]))
        break;                  /* the rest cannot be reached */
    }
    /* The basic block after it in the instructions need not be next here. */
    if (jw.bb_falls[b] && jw.pos[b + 1] != p + 1)
      ja_goto(p, jw.pos[b + 1], false);
  }
  ja_offs[n] = f->n;
  C(W_UNREACHABLE);             /* the end of the last block */
  if (jw.loop) {
    C(W_END);                   /* the loop */
    C(W_UNREACHABLE);
  }
  C(W_END);                     /* the function */
  if (jw.ncfun != nimports)
    ja_decline("an import that the scan did not find");
  memcpy(&jc_failed, &saved, sizeof(jmp_buf));

  /* The module. */
  struct ja_buf m = { 0, 0, 0 }, s = { 0, 0, 0 };
  static const uint8_t header[] = { 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00 };
  jb_bytes(&m, header, sizeof header);
  /* Types: 0 the function, (eng, node, base) -> node; 1 eval and alloc1, (eng, node) -> node; 2 raise, (eng, k);
   * then one for each C function. */
  jb_u32(&s, (uint32_t)(3 + jw.ncfun));
  jb_byte(&s, 0x60); jb_u32(&s, 3); jb_byte(&s, WT_I32); jb_byte(&s, WT_I32); jb_byte(&s, WT_I32);
  jb_u32(&s, 1); jb_byte(&s, WT_I32);
  jb_byte(&s, 0x60); jb_u32(&s, 2); jb_byte(&s, WT_I32); jb_byte(&s, WT_I32); jb_u32(&s, 1); jb_byte(&s, WT_I32);
  jb_byte(&s, 0x60); jb_u32(&s, 2); jb_byte(&s, WT_I32); jb_byte(&s, WT_I32); jb_u32(&s, 0);
  for (int k = 0; k < jw.ncfun; k++) {
    const char *sig = jw.cfun[k].sig;
    int n = (int)strlen(sig) - 1;
    if (!sig[0]) {              /* compiled code: the type of f */
      jb_byte(&s, 0x60); jb_u32(&s, 3); jb_byte(&s, WT_I32); jb_byte(&s, WT_I32); jb_byte(&s, WT_I32);
      jb_u32(&s, 1); jb_byte(&s, WT_I32);
      continue;
    }
    jb_byte(&s, 0x60);
    jb_u32(&s, (uint32_t)n);
    for (int i = 0; i < n; i++)
      jb_byte(&s, sig[1 + i] == 'd' ? WT_F64 : sig[1 + i] == 'f' ? WT_F32 : sig[1 + i] == 'L' ? WT_I64 : WT_I32);
    if (sig[0] == 'v') {
      jb_u32(&s, 0);
    } else {
      jb_u32(&s, 1);
      jb_byte(&s, sig[0] == 'd' ? WT_F64 : sig[0] == 'f' ? WT_F32 : sig[0] == 'L' ? WT_I64 : WT_I32);
    }
  }
  jb_section(&m, 1, &s);
  /* Imports: the memory, the helpers h0.. (eval.c gives them in this order), and
   * the C functions, by their index in the table (t<index>, see jit_wasm_load). */
  s.n = 0;
  jb_u32(&s, (uint32_t)(1 + JW_NHELPERS + jw.ncfun));
  jb_name(&s, "env"); jb_name(&s, "memory"); jb_byte(&s, 0x02); jb_byte(&s, 0x00); jb_u32(&s, 0);
  jb_name(&s, "env"); jb_name(&s, "h0"); jb_byte(&s, 0x00); jb_u32(&s, 1);
  jb_name(&s, "env"); jb_name(&s, "h1"); jb_byte(&s, 0x00); jb_u32(&s, 1);
  jb_name(&s, "env"); jb_name(&s, "h2"); jb_byte(&s, 0x00); jb_u32(&s, 2);
  for (int k = 0; k < jw.ncfun; k++) {
    char name[24];
    snprintf(name, sizeof name, "t%u", jw.cfun[k].index);
    jb_name(&s, "env"); jb_name(&s, name); jb_byte(&s, 0x00); jb_u32(&s, (uint32_t)(3 + k));
  }
  jb_section(&m, 2, &s);
  /* The function, of type 0, after the imported helpers. */
  s.n = 0;
  jb_u32(&s, 1); jb_u32(&s, 0);
  jb_section(&m, 3, &s);
  s.n = 0;
  jb_u32(&s, 1); jb_name(&s, "f"); jb_byte(&s, 0x00); jb_u32(&s, (uint32_t)(JW_NHELPERS + jw.ncfun));
  jb_section(&m, 7, &s);
  s.n = 0;
  jb_u32(&s, 1); jb_u32(&s, (uint32_t)f->n); jb_bytes(&s, f->p, f->n);
  jb_section(&m, 10, &s);
  *code = m.p;
  return m.n;
}

#undef C
#undef GET
#undef SET
#undef TEE
#undef GETR
#undef SETR
#undef I32
#undef I64
#undef MEMARG

#if WANT_JIT_WASM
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
#endif
