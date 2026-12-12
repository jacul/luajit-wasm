/*
** Portable C bytecode interpreter for LuaJIT.
** Clean-room implementation for non-assembly targets (including WebAssembly).
**
** Copyright (C) 2026 Contributors.
** Released under the MIT license (same as LuaJIT).
*/

#define lj_vm_c_c
#define LUA_CORE

#include <math.h>
#include <setjmp.h>
#include <string.h>

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_buf.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_func.h"
#include "lj_meta.h"
#include "lj_state.h"
#include "lj_frame.h"
#include "lj_bc.h"
#include "lj_ff.h"
#include "lj_dispatch.h"
#include "lj_strfmt.h"
#include "lj_vm.h"

LJ_FUNCA_NORET void LJ_FASTCALL lj_ffh_coroutine_wrap_err(lua_State *L,
							  lua_State *co);

/* -- Unwind frame structure ---------------------------------------------- */

enum {
  VM_UNWIND_NONE = 0,
  VM_UNWIND_C    = 1,
  VM_UNWIND_FF   = 2
};

typedef struct LJ_CFrame {
  LJ_CFrameHeader hdr;  /* Must be first: matches CFRAME_OFS_* in lj_frame.h. */
  jmp_buf jbuf;
  int unwind_mode;
  int errcode;
} LJ_CFrame;

LJ_STATIC_ASSERT(offsetof(LJ_CFrame, hdr) == 0);

/* -- Sentinel symbols required by lj_vm.h and lj_dispatch.c -------------- */

/* Dispatch address space: makeasmfunc(ofs) = lj_vm_asm_begin + ofs. */
char lj_vm_asm_begin[GG_LEN_DDISP];

/* Distinct non-mergeable sentinel functions (never invoked directly). */
static volatile int vm_sentinel_sink;

LJ_NOINLINE void lj_vm_record(void)      { vm_sentinel_sink = 1; }
LJ_NOINLINE void lj_vm_inshook(void)     { vm_sentinel_sink = 2; }
LJ_NOINLINE void lj_vm_rethook(void)     { vm_sentinel_sink = 3; }
LJ_NOINLINE void lj_vm_callhook(void)    { vm_sentinel_sink = 4; }
LJ_NOINLINE void lj_vm_profhook(void)    { vm_sentinel_sink = 5; }
LJ_NOINLINE void lj_vm_IITERN(void)      { vm_sentinel_sink = 6; }

LJ_NOINLINE void lj_cont_cat(void)       { vm_sentinel_sink = 10; }
LJ_NOINLINE void lj_cont_ra(void)        { vm_sentinel_sink = 11; }
LJ_NOINLINE void lj_cont_nop(void)       { vm_sentinel_sink = 12; }
LJ_NOINLINE void lj_cont_condt(void)     { vm_sentinel_sink = 13; }
LJ_NOINLINE void lj_cont_condf(void)     { vm_sentinel_sink = 14; }
LJ_NOINLINE void lj_cont_hook(void)      { vm_sentinel_sink = 15; }
LJ_NOINLINE void lj_cont_stitch(void)    { vm_sentinel_sink = 16; }

LJ_NOINLINE void lj_vm_unwind_c_eh(void)  { vm_sentinel_sink = 20; }
LJ_NOINLINE void lj_vm_unwind_ff_eh(void) { vm_sentinel_sink = 21; }

char lj_vm_exit_handler[1];
char lj_vm_exit_interp[1];

/* -- Number conversion and math helpers ---------------------------------- */

int64_t lj_vm_num2int_check(double x)
{
  if (x >= -2147483648.0 && x <= 2147483647.0) {
    int32_t i = (int32_t)x;
    if ((double)i == x)
      return (int64_t)(uint32_t)i;
  }
  return (int64_t)U64x(80000000,80000000);
}

int64_t lj_vm_num2i64(double x)
{
  if (x >= -9223372036854775808.0 && x < 9223372036854775808.0)
    return (int64_t)x;
  return (int64_t)U64x(80000000,00000000);
}

uint64_t lj_vm_num2u64(double x)
{
  if (x >= 0.0 && x < 18446744073709551616.0)
    return (uint64_t)x;
  if (x >= -9223372036854775808.0 && x < 0.0)
    return (uint64_t)(int64_t)x;
  return U64x(80000000,00000000);
}

int32_t lj_vm_tobit(double x)
{
  union { double d; uint64_t u; } v;
  v.d = x + 6755399441055744.0;  /* 2^52 + 2^51 */
  return (int32_t)(uint32_t)v.u;
}

int32_t LJ_FASTCALL lj_vm_modi(int32_t a, int32_t b)
{
  uint32_t y, ua, ub;
  ua = a < 0 ? ~(uint32_t)a + 1u : (uint32_t)a;
  ub = b < 0 ? ~(uint32_t)b + 1u : (uint32_t)b;
  y = ua % ub;
  if (y != 0 && (a ^ b) < 0) y = y - ub;
  if (((int32_t)y ^ b) < 0) y = ~y + 1u;
  return (int32_t)y;
}

/* Prevent FMA contraction in modulo, matching lj_vmmath.c. */
LJ_NOINLINE static double vm_mod(double x, double y)
{
  double q = floor(x / y) * y;
  return x - q;
}

static LJ_AINLINE double vm_ldexp(double x, double expd)
{
  if (expd != expd) return expd;  /* NaN */
  if (expd > 100000.0) return ldexp(x, 100000);
  if (expd < -100000.0) return ldexp(x, -100000);
  return ldexp(x, (int)expd);
}

/* -- Unwind functions called by lj_err.c and lj_api.c -------------------- */

void LJ_FASTCALL lj_vm_unwind_c(void *cframe, int errcode)
{
  LJ_CFrame *cf = (LJ_CFrame *)cframe_raw(cframe);
  cf->unwind_mode = VM_UNWIND_C;
  cf->errcode = errcode;
  longjmp(cf->jbuf, 1);
}

void LJ_FASTCALL lj_vm_unwind_ff(void *cframe)
{
  LJ_CFrame *cf = (LJ_CFrame *)cframe_raw(cframe);
  cf->unwind_mode = VM_UNWIND_FF;
  longjmp(cf->jbuf, 1);
}

/* -- Internal helpers for the interpreter loop --------------------------- */

/* Extract GCfunc* from frame slot at (base - 1). */
static LJ_AINLINE GCfunc *vm_frame_func(TValue *base)
{
  return frame_func(base - 1);
}

/* Reconstruct caller base from Lua frame base and caller PC. */
static LJ_AINLINE TValue *vm_caller_base_lua(TValue *base, const BCIns *pc)
{
  return base - (1 + LJ_FR2 + bc_a(pc[-1]));
}

/* Extract GCproto* from current Lua frame at base. */
static LJ_AINLINE GCproto *vm_frame_proto(TValue *base)
{
  return funcproto(vm_frame_func(base));
}

/* Store frame_ftsz (delta + flags) or Lua PC into frame slot (base - 1). */
static LJ_AINLINE void vm_setframe_link(TValue *base, intptr_t link)
{
#if LJ_FR2
  setframe_ftsz(base - 1, link);
#else
  setframe_ftsz(base - 1, (int32_t)link);
#endif
}

/* Read raw frame link (either Lua const BCIns* or delta+flags) from (base - 1). */
static LJ_AINLINE intptr_t vm_frame_link(TValue *base)
{
#if LJ_FR2
  return (intptr_t)frame_ftsz(base - 1);
#else
  return (intptr_t)(uint32_t)(base - 1)->fr.tp.ftsz;
#endif
}

/* Convert frame link to const BCIns* when (link & FRAME_TYPE) == FRAME_LUA. */
static LJ_AINLINE const BCIns *vm_link_pc(intptr_t link)
{
  return (const BCIns *)(uintptr_t)link;
}

/* Convert frame link to byte delta when (link & FRAME_TYPE) != FRAME_LUA. */
static LJ_AINLINE ptrdiff_t vm_link_delta(intptr_t link)
{
#if LJ_FR2
  return (ptrdiff_t)(link & ~(intptr_t)FRAME_TYPEP);
#else
  return (ptrdiff_t)((int32_t)link & ~FRAME_TYPEP);
#endif
}

/* Store continuation PC into continuation slot below mbase. */
static LJ_AINLINE void vm_setcont_pc(TValue *mbase, const BCIns *pc)
{
  /* In LJ_FR2: [mbase-4]=cont, [mbase-3]=PC, [mbase-2]=mo, [mbase-1]=delta.
  ** In !LJ_FR2: [mbase-2]=cont|PC, [mbase-1]=mo|delta. */
  setframe_pc(mbase - 2 - LJ_FR2, pc);
}

/* Read GCfunc* from TValue slot holding callable (for calls). */
static LJ_AINLINE int vm_isfunc_slot(const TValue *tv)
{
  return tvisfunc(tv);
}

/* Write back barrier for black table. */
static LJ_AINLINE void vm_barriert(global_State *g, GCtab *t)
{
  if (LJ_UNLIKELY(isblack(obj2gco(t))))
    lj_gc_barrierback(g, t);
}

/* Fast string lookup in table hash part. */
static LJ_AINLINE TValue *vm_tab_getstr(GCtab *t, GCstr *key)
{
  Node *n = hashstr(t, key);
  do {
    if (tvisstr(&n->key) && strV(&n->key) == key)
      return &n->val;
  } while ((n = nextnode(n)));
  return NULL;
}

/* Helper to check if a table has no __index or __newindex metamethod. */
static LJ_AINLINE int vm_tab_nomm(GCtab *t, MMS mm)
{
  GCtab *mt = tabref(t->metatable);
  return mt == NULL || (mt->nomm & (1u << mm));
}

/* Check GC threshold before fast function allocation. */
static LJ_AINLINE TValue *vm_ff_gccheck(lua_State *L, global_State *g,
					LJ_CFrame *cf, TValue *base,
					uint32_t *nargs1_p, const BCIns *pc)
{
  if (LJ_UNLIKELY(g->gc.total >= g->gc.threshold)) {
    setcframe_pc(cf, pc);
    L->base = base;
    L->top = base + (*nargs1_p - 1);
    lj_gc_step(L);
    base = L->base;
    *nargs1_p = (uint32_t)(L->top - base) + 1;
  }
  return base;
}

/* -- Core interpreter loop ----------------------------------------------- */

enum {
  VM_ENTRY_CALL   = 0,
  VM_ENTRY_RESUME = 1,
  VM_ENTRY_CPCALL = 2
};

typedef struct VMEntry {
  int kind;
  TValue *arg_base;
  intptr_t arg_ftype;
  lua_CFunction cp_func;
  void *cp_ud;
  lua_CPFunction cp_cb;
} VMEntry;

/*
** Main interpreter execution loop.
** L, cf, and entry are never modified after setjmp(), so they remain valid
** across longjmp() per C99/C11 7.13.2.1.
*/
static int vm_exec(lua_State *L, LJ_CFrame *cf, const VMEntry *entry)
{
  global_State *g;
  GG_State *gg;
  TValue *base;
  TValue *old_base;
  TValue *res;
  const BCIns *pc;
  intptr_t link;
  GCproto *pt;
  TValue *kbase;
  BCIns ins;
  BCOp op;
  uint32_t nargs1;
  uint32_t nres1;
  int is_tailcall;

  if (setjmp(cf->jbuf) != 0) {
    g = G(L);
    if (cf->unwind_mode == VM_UNWIND_C) {
      setvmstate(g, C);
      return cf->errcode;
    }
    /* VM_UNWIND_FF: unwind into fast-function pcall/xpcall frame. */
    cf->unwind_mode = VM_UNWIND_NONE;
    gg = G2GG(g);
    base = L->base;
    link = vm_frame_link(base);
    setboolV(base - 1 - LJ_FR2, 0);
#if LJ_FR2
    copyTV(L, base - 1, base);
#endif
    res = base - 1 - LJ_FR2;
    nres1 = 1 + 2;
    setvmstate(g, INTERP);
    goto vm_returnc_have_nres1;
  }

  g = G(L);
  gg = G2GG(g);

  if (entry->kind == VM_ENTRY_CPCALL) {
    TValue *new_base = entry->cp_cb(L, entry->cp_func, entry->cp_ud);
    if (new_base == NULL) {
      L->cframe = cf->hdr.prev;
      return LUA_OK;
    }
    setgcref(g->cur_L, obj2gco(L));
    setvmstate(g, INTERP);
    old_base = L->base;
    base = new_base;
    link = ((char *)base - (char *)old_base) + FRAME_CP;
    nargs1 = (uint32_t)(L->top - base) + 1;
    is_tailcall = 0;
    goto vm_call_dispatch;
  }

  if (entry->kind == VM_ENTRY_RESUME && L->status != LUA_OK) {
    /* Resume after yield (acts like a return). */
    setgcref(g->cur_L, obj2gco(L));
    setvmstate(g, INTERP);
    L->status = LUA_OK;
    base = L->base;
    res = entry->arg_base;
    nres1 = (uint32_t)(L->top - res) + 1;
    link = vm_frame_link(base);
    cf->hdr.multres = nres1;
    if ((link & FRAME_TYPE) == FRAME_LUA)
      goto ret_to_lua;
    goto vm_return;
  }

  /* Initial call (vm_call, vm_pcall, or initial vm_resume). */
  setgcref(g->cur_L, obj2gco(L));
  setvmstate(g, INTERP);
  old_base = L->base;
  base = entry->arg_base;
  link = ((char *)base - (char *)old_base) + entry->arg_ftype;
  nargs1 = (uint32_t)(L->top - base) + 1;
  is_tailcall = 0;

  /* ======================================================================
  ** Call dispatch
  ** Inputs:
  **   old_base    = caller base (used if __call metamethod triggers)
  **   base        = callee base (callable is at base - 1 - LJ_FR2)
  **   link        = frame link to store at (base - 1) (PC or delta+type)
  **   nargs1      = nargs + 1
  **   is_tailcall = 1 if coming from BC_CALLT/BC_CALLMT
  ** ====================================================================== */
vm_call_dispatch: {
  TValue *func_slot = base - 1 - LJ_FR2;
  if (LJ_UNLIKELY(!vm_isfunc_slot(func_slot))) {
    /* Resolve __call metamethod. */
    L->base = old_base;
    setcframe_pc(cf, (link & FRAME_TYPE) == FRAME_LUA ? vm_link_pc(link) : NULL);
    lj_meta_call(L, func_slot, base + (nargs1 - 1));
    old_base = L->base;
    nargs1++;
    if (is_tailcall) {
      TValue *src = base;
      GCfunc *fn = funcV(func_slot);
      base = old_base;
      is_tailcall = 0;
      link = vm_frame_link(base);
      if ((link & FRAME_TYPEP) == FRAME_VARG) {
	base = (TValue *)((char *)base - vm_link_delta(link));
	link = vm_frame_link(base);
      }
      setframe_gc(base - 1 - LJ_FR2, obj2gco(fn), LJ_TFUNC);
      if (nargs1 > 1) {
	uint32_t k;
	for (k = 0; k < nargs1 - 1; k++)
	  copyTV(L, base + k, src + k);
      }
      goto vm_call_enter_fn;
    }
  }
  is_tailcall = 0;
  vm_setframe_link(base, link);
  goto vm_call_enter_fn;
}

  /* ======================================================================
  ** Enter function at base: frame link is already stored in (base - 1).
  ** Inputs: base, nargs1.
  ** ====================================================================== */
vm_call_enter_fn: {
  GCfunc *fn = vm_frame_func(base);
  pc = mref(fn->c.pc, const BCIns);
  ins = *pc++;
  op = bc_op(ins);

  if (LJ_UNLIKELY(g->dispatchmode != 0)) {
    ASMFunction target = gg->dispatch[op];
    if (target == lj_vm_callhook) {
      setcframe_pc(cf, pc);
      L->base = base;
      L->top = base + (nargs1 - 1);
      target = lj_dispatch_call(L, pc);
      setcframe_pc(cf, NULL);
      base = L->base;
      nargs1 = (uint32_t)(L->top - base) + 1;
      ins = pc[-1];
      op = (BCOp)((uintptr_t)target - (uintptr_t)lj_vm_asm_begin);
      fn = vm_frame_func(base);
    }
  }

  if (op < BC__MAX) {
    switch (op) {
    case BC_FUNCF:
    case BC_IFUNCF: {
      BCReg framesize = bc_a(ins);
      pt = (GCproto *)((char *)(pc - 1) - sizeof(GCproto));
      if (LJ_UNLIKELY(base + framesize > tvref(L->maxstack))) {
	L->base = base;
	L->top = base + (nargs1 - 1);
	setcframe_pc(cf, pc);
	lj_state_growstack(L, framesize);
	base = L->base;
	nargs1 = (uint32_t)(L->top - base) + 1;
	goto vm_call_enter_fn;
      }
      {
	uint32_t np = pt->numparams;
	uint32_t got = nargs1 - 1;
	while (got < np) {
	  setnilV(&base[got]);
	  got++;
	}
      }
      kbase = mref(pt->k, TValue);
      goto ins_next;
    }

    case BC_FUNCV:
    case BC_IFUNCV: {
      BCReg framesize = bc_a(ins);
      TValue *new_base = base + (nargs1 - 1) + 1 + LJ_FR2;
      intptr_t vdelta = ((char *)new_base - (char *)base) + FRAME_VARG;
      pt = (GCproto *)((char *)(pc - 1) - sizeof(GCproto));
      setframe_gc(new_base - 1 - LJ_FR2, obj2gco(fn), LJ_TFUNC);
      vm_setframe_link(new_base, vdelta);
      if (LJ_UNLIKELY(new_base + framesize > tvref(L->maxstack))) {
	L->base = base;
	L->top = base + (nargs1 - 1);
	setcframe_pc(cf, pc);
	lj_state_growstack(L, (MSize)(nargs1 - 1 + 1 + LJ_FR2 + framesize));
	base = L->base;
	nargs1 = (uint32_t)(L->top - base) + 1;
	goto vm_call_enter_fn;
      }
      {
	uint32_t np = pt->numparams;
	uint32_t got = nargs1 - 1;
	uint32_t i;
	for (i = 0; i < np; i++) {
	  if (i < got) {
	    copyTV(L, &new_base[i], &base[i]);
	    setnilV(&base[i]);
	  } else {
	    setnilV(&new_base[i]);
	  }
	}
      }
      base = new_base;
      kbase = mref(pt->k, TValue);
      goto ins_next;
    }

    case BC_FUNCC:
    case BC_FUNCCW: {
      lua_CFunction cfunc = fn->c.f;
      TValue *top = base + (nargs1 - 1);
      int nres;
      L->base = base;
      L->top = top;
      if (LJ_UNLIKELY(top + LUA_MINSTACK > tvref(L->maxstack))) {
	setcframe_pc(cf, pc);
	lj_state_growstack(L, LUA_MINSTACK);
	base = L->base;
	nargs1 = (uint32_t)(L->top - base) + 1;
	goto vm_call_enter_fn;
      }
      setvmstate(g, C);
      if (op == BC_FUNCC)
	nres = cfunc(L);
      else
	nres = ((int (*)(lua_State *, lua_CFunction))g->wrapf)(L, cfunc);
      base = L->base;
      setgcref(g->cur_L, obj2gco(L));
      setvmstate(g, INTERP);
      if (LJ_UNLIKELY(nres < 0)) {
	/* Yield from C function (lua_yield returned -1). */
	setvmstate(g, C);
	return LUA_YIELD;
      }
      res = L->top - nres;
      nres1 = (uint32_t)nres + 1;
      link = vm_frame_link(base);
      goto vm_returnc_have_nres1;
    }

    default:
      lj_assertL(0, "unexpected call header op %d", op);
      return LUA_ERRRUN;
    }
  }

  /* ======================================================================
  ** Fast functions (op >= BC__MAX)
  ** ====================================================================== */
  {
    intptr_t ff_link = vm_frame_link(base);
    switch (fn->c.ffid) {

    case FF_assert: {
      if (nargs1 < 2 || !tvistruecond(&base[0])) goto fff_fallback;
      {
	uint32_t k;
	for (k = 0; k < nargs1 - 1; k++)
	  copyTV(L, base - 1 - LJ_FR2 + k, &base[k]);
      }
      nres1 = nargs1;
      link = ff_link;
      goto fff_res_done;
    }

    case FF_type: {
      if (nargs1 < 2) goto fff_fallback;
      {
	uint32_t it = itype(&base[0]);
	uint32_t idx;
#if LJ_64 && !LJ_GC64
	if (tvislightud(&base[0]))
	  idx = ~LJ_TLIGHTUD;
	else
#endif
	  idx = (it <= LJ_TISNUM) ? ~LJ_TNUMX : ~it;
	copyTV(L, base - 1 - LJ_FR2, &fn->c.upvalue[idx]);
      }
      nres1 = 2;
      link = ff_link;
      goto fff_res_done;
    }

    case FF_getmetatable: {
      GCtab *mt;
      if (nargs1 < 2) goto fff_fallback;
      if (tvistab(&base[0]))
	mt = tabref(tabV(&base[0])->metatable);
      else if (tvisudata(&base[0]))
	mt = tabref(udataV(&base[0])->metatable);
      else
	mt = tabref(basemt_obj(g, &base[0]));
      if (mt == NULL) {
	setnilV(base - 1 - LJ_FR2);
      } else {
	cTValue *mo = lj_tab_getstr(mt, mmname_str(g, MM_metatable));
	if (mo && !tvisnil(mo))
	  copyTV(L, base - 1 - LJ_FR2, mo);
	else
	  settabV(L, base - 1 - LJ_FR2, mt);
      }
      nres1 = 2;
      link = ff_link;
      goto fff_res_done;
    }

    case FF_setmetatable: {
      if (nargs1 < 3 || !tvistab(&base[0]) || !tvistab(&base[1]))
	goto fff_fallback;
      {
	GCtab *t = tabV(&base[0]);
	GCtab *mt = tabV(&base[1]);
	if (tabref(t->metatable) != NULL) goto fff_fallback;
	setgcref(t->metatable, obj2gco(mt));
	vm_barriert(g, t);
	settabV(L, base - 1 - LJ_FR2, t);
      }
      nres1 = 2;
      link = ff_link;
      goto fff_res_done;
    }

    case FF_rawget: {
      if (nargs1 < 3 || !tvistab(&base[0])) goto fff_fallback;
      {
	cTValue *tv = lj_tab_get(L, tabV(&base[0]), &base[1]);
	copyTV(L, base - 1 - LJ_FR2, tv);
      }
      nres1 = 2;
      link = ff_link;
      goto fff_res_done;
    }

    case FF_tonumber: {
      if (nargs1 != 2 || !tvisnumber(&base[0])) goto fff_fallback;
      copyTV(L, base - 1 - LJ_FR2, &base[0]);
      nres1 = 2;
      link = ff_link;
      goto fff_res_done;
    }

    case FF_tostring: {
      if (nargs1 < 2) goto fff_fallback;
      if (tvisstr(&base[0])) {
	copyTV(L, base - 1 - LJ_FR2, &base[0]);
      } else if (tvisnumber(&base[0])) {
	if (tabref(g->gcroot[GCROOT_BASEMT_NUM]) != NULL) goto fff_fallback;
	base = vm_ff_gccheck(L, g, cf, base, &nargs1,
			     (ff_link & FRAME_TYPE) == FRAME_LUA ? vm_link_pc(ff_link) : NULL);
	L->base = base;
	setcframe_pc(cf, (ff_link & FRAME_TYPE) == FRAME_LUA ? vm_link_pc(ff_link) : NULL);
	{
	  GCstr *s = lj_strfmt_number(L, &base[0]);
	  base = L->base;
	  setstrV(L, base - 1 - LJ_FR2, s);
	}
      } else {
	goto fff_fallback;
      }
      nres1 = 2;
      link = ff_link;
      goto fff_res_done;
    }

    case FF_next: {
      TValue key_tmp;
      cTValue *key;
      int found;
      if (nargs1 < 2 || !tvistab(&base[0])) goto fff_fallback;
      if (nargs1 == 2) {
	setnilV(&key_tmp);
	key = &key_tmp;
      } else {
	key = &base[1];
      }
      found = lj_tab_next(tabV(&base[0]), key, base - 1 - LJ_FR2);
      if (found > 0) {
	nres1 = 3;
      } else if (found == 0) {
	setnilV(base - 1 - LJ_FR2);
	nres1 = 2;
      } else {
	goto fff_fallback;
      }
      link = ff_link;
      goto fff_res_done;
    }

    case FF_pairs: {
      GCtab *t;
      if (nargs1 < 2 || !tvistab(&base[0])) goto fff_fallback;
      t = tabV(&base[0]);
#if LJ_52
      if (tabref(t->metatable) != NULL) goto fff_fallback;
#endif
      setfuncV(L, base - 1 - LJ_FR2, funcV(&fn->c.upvalue[0]));
      settabV(L, base - LJ_FR2, t);
      setnilV(base + 1 - LJ_FR2);
      nres1 = 4;
      link = ff_link;
      goto fff_res_done;
    }

    case FF_ipairs_aux: {
      GCtab *t;
      int32_t idx;
      cTValue *tv;
      if (nargs1 < 3 || !tvistab(&base[0]) || !tvisnum(&base[1]))
	goto fff_fallback;
      t = tabV(&base[0]);
      idx = lj_num2int(numV(&base[1])) + 1;
      setnumV(base - 1 - LJ_FR2, (lua_Number)idx);
      tv = lj_tab_getint(t, idx);
      if (tv && !tvisnil(tv)) {
	copyTV(L, base - LJ_FR2, tv);
	nres1 = 3;
      } else {
	nres1 = 1;
      }
      link = ff_link;
      goto fff_res_done;
    }

    case FF_ipairs: {
      GCtab *t;
      if (nargs1 < 2 || !tvistab(&base[0])) goto fff_fallback;
      t = tabV(&base[0]);
#if LJ_52
      if (tabref(t->metatable) != NULL) goto fff_fallback;
#endif
      setfuncV(L, base - 1 - LJ_FR2, funcV(&fn->c.upvalue[0]));
      settabV(L, base - LJ_FR2, t);
      setintV(base + 1 - LJ_FR2, 0);
      nres1 = 4;
      link = ff_link;
      goto fff_res_done;
    }

    case FF_pcall: {
      if (nargs1 < 2) goto fff_fallback;
      if (LJ_UNLIKELY(base + nargs1 > tvref(L->maxstack))) goto fff_fallback;
      old_base = base;
      {
	intptr_t hbit = (g->hookmask >> HOOK_ACTIVE_SHIFT) & 1;
#if LJ_FR2
	/* Shift func + args up by 1 slot to leave 2-slot frame. */
	uint32_t k;
	for (k = nargs1 - 1; k > 0; k--)
	  copyTV(L, base + k, base + k - 1);
	base = old_base + 2;
	link = (2 * (intptr_t)sizeof(TValue)) + FRAME_PCALL + hbit;
#else
	base = old_base + 1;
	link = (1 * (intptr_t)sizeof(TValue)) + FRAME_PCALL + hbit;
#endif
	nargs1--;
	is_tailcall = 0;
	goto vm_call_dispatch;
      }
    }

    case FF_xpcall: {
      if (nargs1 < 3) goto fff_fallback;
      if (LJ_UNLIKELY(base + nargs1 > tvref(L->maxstack))) goto fff_fallback;
      if (!tvisfunc(&base[1])) goto fff_fallback;
      old_base = base;
      {
	TValue tmp = base[0];
	intptr_t hbit = (g->hookmask >> HOOK_ACTIVE_SHIFT) & 1;
	base[0] = base[1];  /* Error handler at old_base[0]. */
	base[1] = tmp;      /* Callable at old_base[1]. */
#if LJ_FR2
	{
	  uint32_t k;
	  for (k = nargs1 - 1; k > 1; k--)
	    copyTV(L, base + k, base + k - 1);
	}
	base = old_base + 3;
	link = (3 * (intptr_t)sizeof(TValue)) + FRAME_PCALL + hbit;
#else
	base = old_base + 2;
	link = (2 * (intptr_t)sizeof(TValue)) + FRAME_PCALL + hbit;
#endif
	nargs1 -= 2;
	is_tailcall = 0;
	goto vm_call_dispatch;
      }
    }

    case FF_coroutine_yield: {
      if (!cframe_canyield(L->cframe)) goto fff_fallback;
      L->base = base;
      L->top = base + (nargs1 - 1);
      L->cframe = NULL;
      L->status = LUA_YIELD;
      setvmstate(g, C);
      return LUA_YIELD;
    }

    case FF_coroutine_resume:
    case FF_coroutine_wrap_aux: {
      int is_resume = (fn->c.ffid == FF_coroutine_resume);
      lua_State *co;
      TValue *co_base;
      uint32_t pass_args;
      int status;
      if (is_resume) {
	if (nargs1 < 2 || !tvisthread(&base[0])) goto fff_fallback;
	co = threadV(&base[0]);
	pass_args = nargs1 - 2;
      } else {
	co = threadV(&fn->c.upvalue[0]);
	pass_args = nargs1 - 1;
      }
      setcframe_pc(cf, (ff_link & FRAME_TYPE) == FRAME_LUA ? vm_link_pc(ff_link) : NULL);
      if (co->cframe != NULL || co->status > LUA_YIELD) goto fff_fallback;
      co_base = co->top;
      if (co->status == LUA_OK) {
	if (co_base == co->base) goto fff_fallback;
#if LJ_FR2
	/* Leave 2nd frame slot above initial function (co->top-1). */
	if (co_base + 1 + pass_args > tvref(co->maxstack)) goto fff_fallback;
	setnilV(co_base);
	co_base++;
#endif
      }
      if (co_base + pass_args > tvref(co->maxstack)) goto fff_fallback;
      {
	TValue *src = is_resume ? base + 1 : base;
	uint32_t k;
	for (k = 0; k < pass_args; k++)
	  copyTV(co, co_base + k, src + k);
      }
      co->top = co_base + pass_args;
      L->base = base;
      L->top = is_resume ? base + 1 : base;  /* Keep resumed thread on stack for GC. */

      status = lj_vm_resume(co, co_base, 0, 0);

      base = L->base;
      setgcref(g->cur_L, obj2gco(L));
      setvmstate(g, INTERP);

      if (status <= LUA_YIELD) {
	uint32_t nco = (uint32_t)(co->top - co->base);
	if (nco > 0) {
	  if (LJ_UNLIKELY(base + nco > tvref(L->maxstack))) {
	    lj_state_growstack(L, nco);
	    base = L->base;
	  }
	  {
	    uint32_t k;
	    for (k = 0; k < nco; k++)
	      copyTV(L, base + k, co->base + k);
	  }
	}
	co->top = co->base;
	if (is_resume) {
	  setboolV(base - 1, 1);
	  res = base - 1;
	  nres1 = nco + 2;
	} else {
	  res = base;
	  nres1 = nco + 1;
	}
	link = ff_link;
	goto vm_returnc_have_nres1;
      } else {
	if (is_resume) {
	  setboolV(base - 1, 0);
	  co->top--;
	  copyTV(L, base, co->top);
	  res = base - 1;
	  nres1 = 3;
	  link = ff_link;
	  goto vm_returnc_have_nres1;
	} else {
	  lj_ffh_coroutine_wrap_err(L, co);
	  /* unreachable */
	}
      }
    }

    /* -- Math fast functions -- */

    case FF_math_abs: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      {
	TValue tv = base[0];
	tv.u64 &= U64x(7fffffff,ffffffff);
	*(base - 1 - LJ_FR2) = tv;
      }
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_floor: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, floor(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_ceil: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, ceil(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_sqrt: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, sqrt(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_log: {
      if (nargs1 != 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, log(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_log10: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, log10(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_exp: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, exp(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_sin: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, sin(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_cos: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, cos(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_tan: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, tan(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_asin: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, asin(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_acos: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, acos(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_atan: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, atan(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_sinh: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, sinh(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_cosh: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, cosh(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_tanh: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, tanh(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_frexp: {
      int e;
      double m;
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      m = frexp(numV(&base[0]), &e);
      setnumV(base - 1 - LJ_FR2, m);
      setnumV(base - LJ_FR2, (lua_Number)e);
      nres1 = 3; link = ff_link; goto fff_res_done;
    }
    case FF_math_modf: {
      double ip, fp;
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      fp = modf(numV(&base[0]), &ip);
      setnumV(base - 1 - LJ_FR2, ip);
      setnumV(base - LJ_FR2, fp);
      nres1 = 3; link = ff_link; goto fff_res_done;
    }
    case FF_math_atan2: {
      if (nargs1 < 3 || !tvisnum(&base[0]) || !tvisnum(&base[1]))
	goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, atan2(numV(&base[0]), numV(&base[1])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_pow: {
      if (nargs1 < 3 || !tvisnum(&base[0]) || !tvisnum(&base[1]))
	goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, pow(numV(&base[0]), numV(&base[1])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_fmod: {
      if (nargs1 < 3 || !tvisnum(&base[0]) || !tvisnum(&base[1]))
	goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, fmod(numV(&base[0]), numV(&base[1])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_ldexp: {
      if (nargs1 < 3 || !tvisnum(&base[0]) || !tvisnum(&base[1]))
	goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, vm_ldexp(numV(&base[0]), numV(&base[1])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_min: {
      double acc;
      uint32_t k;
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      acc = numV(&base[0]);
      for (k = 1; k < nargs1 - 1; k++) {
	double v;
	if (!tvisnum(&base[k])) goto fff_fallback;
	v = numV(&base[k]);
	/* Matches x64 minsd(acc, v): keep acc only if acc < v. */
	if (!(acc < v)) acc = v;
      }
      setnumV(base - 1 - LJ_FR2, acc);
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_math_max: {
      double acc;
      uint32_t k;
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      acc = numV(&base[0]);
      for (k = 1; k < nargs1 - 1; k++) {
	double v;
	if (!tvisnum(&base[k])) goto fff_fallback;
	v = numV(&base[k]);
	/* Matches x64 maxsd(acc, v): keep acc only if acc > v. */
	if (!(acc > v)) acc = v;
      }
      setnumV(base - 1 - LJ_FR2, acc);
      nres1 = 2; link = ff_link; goto fff_res_done;
    }

    /* -- String fast functions -- */

    case FF_string_byte: {
      GCstr *s;
      if (nargs1 != 2 || !tvisstr(&base[0])) goto fff_fallback;
      s = strV(&base[0]);
      if (s->len < 1) {
	nres1 = 1;
      } else {
	setnumV(base - 1 - LJ_FR2, (lua_Number)(uint8_t)strdata(s)[0]);
	nres1 = 2;
      }
      link = ff_link;
      goto fff_res_done;
    }

    case FF_string_char: {
      int32_t c;
      char ch;
      GCstr *s;
      base = vm_ff_gccheck(L, g, cf, base, &nargs1,
			   (ff_link & FRAME_TYPE) == FRAME_LUA ? vm_link_pc(ff_link) : NULL);
      if (nargs1 != 2 || !tvisnum(&base[0])) goto fff_fallback;
      c = lj_num2int(numV(&base[0]));
      if ((uint32_t)c > 255u) goto fff_fallback;
      ch = (char)c;
      L->base = base;
      setcframe_pc(cf, (ff_link & FRAME_TYPE) == FRAME_LUA ? vm_link_pc(ff_link) : NULL);
      s = lj_str_new(L, &ch, 1);
      base = L->base;
      setstrV(L, base - 1 - LJ_FR2, s);
      nres1 = 2; link = ff_link; goto fff_res_done;
    }

    case FF_string_sub: {
      GCstr *s, *out;
      int32_t len, start, stop;
      base = vm_ff_gccheck(L, g, cf, base, &nargs1,
			   (ff_link & FRAME_TYPE) == FRAME_LUA ? vm_link_pc(ff_link) : NULL);
      if (nargs1 < 3 || !tvisstr(&base[0]) || !tvisnum(&base[1]))
	goto fff_fallback;
      if (nargs1 > 3) {
	if (!tvisnum(&base[2])) goto fff_fallback;
	stop = lj_num2int(numV(&base[2]));
      } else {
	stop = -1;
      }
      s = strV(&base[0]);
      start = lj_num2int(numV(&base[1]));
      len = (int32_t)s->len;
      if (stop < 0) stop += len + 1;
      if (stop > len) stop = len;
      if (start < 0) start += len + 1;
      if (start <= 0) start = 1;
      L->base = base;
      setcframe_pc(cf, (ff_link & FRAME_TYPE) == FRAME_LUA ? vm_link_pc(ff_link) : NULL);
      if (start > stop)
	out = &g->strempty;
      else
	out = lj_str_new(L, strdata(s) + (start - 1), (size_t)(stop - start + 1));
      base = L->base;
      setstrV(L, base - 1 - LJ_FR2, out);
      nres1 = 2; link = ff_link; goto fff_res_done;
    }

    case FF_string_reverse:
    case FF_string_lower:
    case FF_string_upper: {
      GCstr *s, *out;
      SBuf *sb;
      if (nargs1 < 2 || !tvisstr(&base[0])) goto fff_fallback;
      base = vm_ff_gccheck(L, g, cf, base, &nargs1,
			   (ff_link & FRAME_TYPE) == FRAME_LUA ? vm_link_pc(ff_link) : NULL);
      s = strV(&base[0]);
      L->base = base;
      setcframe_pc(cf, (ff_link & FRAME_TYPE) == FRAME_LUA ? vm_link_pc(ff_link) : NULL);
      sb = lj_buf_tmp_(L);
      if (fn->c.ffid == FF_string_reverse)
	sb = lj_buf_putstr_reverse(sb, s);
      else if (fn->c.ffid == FF_string_lower)
	sb = lj_buf_putstr_lower(sb, s);
      else
	sb = lj_buf_putstr_upper(sb, s);
      out = lj_buf_tostr(sb);
      base = L->base;
      setstrV(L, base - 1 - LJ_FR2, out);
      nres1 = 2; link = ff_link; goto fff_res_done;
    }

    /* -- Bit library fast functions -- */

    case FF_bit_tobit: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, (lua_Number)lj_vm_tobit(numV(&base[0])));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_bit_bnot: {
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      setnumV(base - 1 - LJ_FR2, (lua_Number)(int32_t)(~(uint32_t)lj_vm_tobit(numV(&base[0]))));
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_bit_bswap: {
      uint32_t x;
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      x = (uint32_t)lj_vm_tobit(numV(&base[0]));
      x = ((x & 0x000000ffu) << 24) | ((x & 0x0000ff00u) << 8) |
	  ((x & 0x00ff0000u) >> 8)  | ((x & 0xff000000u) >> 24);
      setnumV(base - 1 - LJ_FR2, (lua_Number)(int32_t)x);
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_bit_band:
    case FF_bit_bor:
    case FF_bit_bxor: {
      uint32_t acc;
      uint32_t k;
      if (nargs1 < 2 || !tvisnum(&base[0])) goto fff_fallback;
      acc = (uint32_t)lj_vm_tobit(numV(&base[0]));
      for (k = 1; k < nargs1 - 1; k++) {
	uint32_t v;
	if (!tvisnum(&base[k])) goto fff_fallback;
	v = (uint32_t)lj_vm_tobit(numV(&base[k]));
	if (fn->c.ffid == FF_bit_band) acc &= v;
	else if (fn->c.ffid == FF_bit_bor) acc |= v;
	else acc ^= v;
      }
      setnumV(base - 1 - LJ_FR2, (lua_Number)(int32_t)acc);
      nres1 = 2; link = ff_link; goto fff_res_done;
    }
    case FF_bit_lshift:
    case FF_bit_rshift:
    case FF_bit_arshift:
    case FF_bit_rol:
    case FF_bit_ror: {
      uint32_t x, sh, out;
      if (nargs1 < 3 || !tvisnum(&base[0]) || !tvisnum(&base[1]))
	goto fff_fallback;
      x = (uint32_t)lj_vm_tobit(numV(&base[0]));
      sh = (uint32_t)lj_vm_tobit(numV(&base[1])) & 31u;
      switch (fn->c.ffid) {
      case FF_bit_lshift:  out = x << sh; break;
      case FF_bit_rshift:  out = x >> sh; break;
      case FF_bit_arshift: out = (uint32_t)((int32_t)x >> sh); break;
      case FF_bit_rol:     out = sh ? ((x << sh) | (x >> (32u - sh))) : x; break;
      default:             out = sh ? ((x >> sh) | (x << (32u - sh))) : x; break;
      }
      setnumV(base - 1 - LJ_FR2, (lua_Number)(int32_t)out);
      nres1 = 2; link = ff_link; goto fff_res_done;
    }

    default:
      goto fff_fallback;
    }

  fff_fallback: {
    int ff_ret;
    setcframe_pc(cf, (ff_link & FRAME_TYPE) == FRAME_LUA ? vm_link_pc(ff_link) : NULL);
    L->base = base;
    L->top = base + (nargs1 - 1);
    if (LJ_UNLIKELY(L->top + LUA_MINSTACK > tvref(L->maxstack))) {
      lj_state_growstack(L, LUA_MINSTACK);
      base = L->base;
      nargs1 = (uint32_t)(L->top - base) + 1;
      goto vm_call_enter_fn;
    }
    ff_ret = fn->c.f(L);
    base = L->base;
    if (ff_ret > 0) {
      nres1 = (uint32_t)ff_ret;
      link = ff_link;
      goto fff_res_done;
    }
    nargs1 = (uint32_t)(L->top - base) + 1;
    if (ff_ret < 0) {
      /* FFH_TAILCALL: callable replaced at base - 1 - LJ_FR2. */
      link = ff_link;
      if ((link & FRAME_TYPE) == FRAME_LUA)
	old_base = vm_caller_base_lua(base, vm_link_pc(link));
      else
	old_base = (TValue *)((char *)base - vm_link_delta(link));
      is_tailcall = 0;
      goto vm_call_dispatch;
    }
    /* FFH_RETRY (0): retry fast path. */
    goto vm_call_enter_fn;
  }

  fff_res_done:
    cf->hdr.multres = nres1;
    if ((link & FRAME_TYPE) == FRAME_LUA) {
      const BCIns *caller_pc = vm_link_pc(link);
      uint32_t wanted = bc_b(caller_pc[-1]);
      TValue *dst = base - 1 - LJ_FR2;
      while (nres1 < wanted) {
	setnilV(&dst[nres1 - 1]);
	nres1++;
      }
      base = vm_caller_base_lua(base, caller_pc);
      pt = vm_frame_proto(base);
      kbase = mref(pt->k, TValue);
      pc = caller_pc;
      goto ins_next;
    } else {
      res = base - 1 - LJ_FR2;
      goto vm_return;
    }
  }
}

  /* ======================================================================
  ** Return handling
  ** ====================================================================== */
vm_returnc_have_nres1:
  cf->hdr.multres = nres1;
  if ((link & FRAME_TYPE) == FRAME_LUA)
    goto ret_to_lua;

vm_return: {
  intptr_t ftype = link & FRAME_TYPE;
  if (ftype == FRAME_C) {
    /* Return to C caller (vm_call, vm_pcall, vm_cpcall, vm_resume). */
    TValue *dst = base - 1 - LJ_FR2;
    TValue *prev_base = (TValue *)((char *)base - vm_link_delta(link));
    uint32_t nres = nres1 - 1;
    uint32_t k;
    setvmstate(g, C);
    for (k = 0; k < nres; k++)
      copyTV(L, dst + k, res + k);
    L->base = prev_base;
    {
      int32_t wanted1 = cf->hdr.nres;
      TValue *top = dst + nres;
      if (wanted1 != 0) {  /* 0 = LUA_MULTRET + 1 */
	if ((uint32_t)wanted1 > nres1) {
	  uint32_t extra = (uint32_t)wanted1 - nres1;
	  if (LJ_UNLIKELY(top + extra > tvref(L->maxstack))) {
	    L->top = top;
	    lj_state_growstack(L, extra);
	    top = L->top;
	  }
	  while (extra-- > 0)
	    setnilV(top++);
	} else if ((uint32_t)wanted1 < nres1) {
	  top -= (nres1 - (uint32_t)wanted1);
	}
      }
      L->top = top;
      L->cframe = cf->hdr.prev;
      return LUA_OK;
    }
  }

  if ((link & FRAME_P) != 0) {
    /* Return from pcall / xpcall fast function (FRAME_PCALL / FRAME_PCALLH). */
    ptrdiff_t delta = vm_link_delta(link);
    TValue *pcall_base = (TValue *)((char *)base - delta);
    intptr_t prev_link = vm_frame_link(pcall_base);
    TValue *prep_slot = res - 1;
    /* Move results if prep_slot would collide with frame? Wait:
    ** res is inside callee's frame (>= base - 1 - LJ_FR2 >= pcall_base).
    ** Prepending true at res - 1 writes below res (safe: at most pcall_base - 1,
    ** whose link we already saved in prev_link!). */
    setboolV(prep_slot, 1);
    base = pcall_base;
    res = prep_slot;
    nres1++;
    link = prev_link;
    goto vm_returnc_have_nres1;
  }

  /* Continuation frame (FRAME_CONT). */
  {
    TValue *mbase = base;
    TValue *cframe_slot = mbase - 1;
    ASMFunction contf = frame_contf(cframe_slot);
    const BCIns *contpc = frame_contpc(cframe_slot);
    base = (TValue *)((char *)mbase - vm_link_delta(link));
    /* Ensure at least one valid result slot at res[0]. */
    setnilV(res + (nres1 - 1));
    pc = contpc;
    pt = vm_frame_proto(base);
    kbase = mref(pt->k, TValue);

    if (contf == lj_cont_ra) {
      copyTV(L, &base[bc_a(pc[-1])], res);
      goto ins_next;
    } else if (contf == lj_cont_nop) {
      goto ins_next;
    } else if (contf == lj_cont_condt) {
      BCIns jmp_ins = *pc++;
      if (tvistruecond(res))
	pc += bc_j(jmp_ins);
      goto ins_next;
    } else if (contf == lj_cont_condf) {
      BCIns jmp_ins = *pc++;
      if (!tvistruecond(res))
	pc += bc_j(jmp_ins);
      goto ins_next;
    } else if (contf == lj_cont_cat) {
      TValue *cat_top = mbase - 2 * (1 + LJ_FR2);
      TValue *cat_start = &base[bc_b(pc[-1])];
      if (cat_top == cat_start) {
	copyTV(L, &base[bc_a(pc[-1])], res);
	goto ins_next;
      }
      copyTV(L, cat_top, res);
      L->base = base;
      setcframe_pc(cf, pc);
      {
	TValue *mm = lj_meta_cat(L, cat_top, (int)(cat_top - cat_start));
	base = L->base;
	if (mm != NULL) {
	  old_base = base;
	  base = mm;
	  vm_setcont_pc(base, pc);
	  link = ((char *)base - (char *)old_base) + FRAME_CONT;
	  nargs1 = 3;
	  is_tailcall = 0;
	  goto vm_call_dispatch;
	}
	copyTV(L, &base[bc_a(pc[-1])], &base[bc_b(pc[-1])]);
	goto ins_next;
      }
    } else if (contf == lj_cont_hook) {
      /* Continue from hook yield (see lj_api.c:lua_yield). */
      pc++;
      cf->hdr.multres = (uint32_t)mbase[-3 - 2 * LJ_FR2].u64;
      ins = pc[-1];
      op = bc_op(ins);
      goto dispatch_static;
    } else {
      lj_assertL(0, "unknown continuation");
      return LUA_ERRRUN;
    }
  }
}

ret_to_lua: {
  const BCIns *caller_pc = vm_link_pc(link);
  TValue *dst = base - 1 - LJ_FR2;
  uint32_t nres = nres1 - 1;
  uint32_t wanted = bc_b(caller_pc[-1]);
  uint32_t k;
  if (res != dst) {
    for (k = 0; k < nres; k++)
      copyTV(L, dst + k, res + k);
  }
  while (nres1 < wanted) {
    setnilV(&dst[nres1 - 1]);
    nres1++;
  }
  base = vm_caller_base_lua(base, caller_pc);
  pt = vm_frame_proto(base);
  kbase = mref(pt->k, TValue);
  pc = caller_pc;
  goto ins_next;
}

  /* ======================================================================
  ** Main bytecode instruction dispatch loop
  ** ====================================================================== */
ins_next:
  ins = *pc++;
  op = bc_op(ins);

  if (LJ_UNLIKELY(g->dispatchmode != 0)) {
    ASMFunction target = gg->dispatch[op];
    if (target == lj_vm_inshook) {
      uint8_t hm = g->hookmask;
      if (!(hm & HOOK_ACTIVE) && (hm & (LUA_MASKLINE | LUA_MASKCOUNT))) {
	int32_t hc = --g->hookcount;
	if (hc == 0 || (hm & LUA_MASKLINE)) {
	  L->base = base;
	  lj_dispatch_ins(L, pc);
	  base = L->base;
	  pt = vm_frame_proto(base);
	  kbase = mref(pt->k, TValue);
	}
      }
    } else if (target == lj_vm_rethook) {
      if (!(g->hookmask & HOOK_ACTIVE)) {
	L->base = base;
	lj_dispatch_ins(L, pc);
	base = L->base;
	pt = vm_frame_proto(base);
	kbase = mref(pt->k, TValue);
      }
    }
  }

dispatch_static:
  switch (op) {

  /* -- Comparison ops ---------------------------------------------------- */

  case BC_ISLT:
  case BC_ISGE:
  case BC_ISLE:
  case BC_ISGT: {
    TValue *o1 = &base[bc_a(ins)];
    TValue *o2 = &base[bc_d(ins)];
    if (LJ_LIKELY(tvisnum(o1) && tvisnum(o2))) {
      double a = numV(o1), b = numV(o2);
      BCIns jmp_ins = *pc++;
      int cond;
      if (op == BC_ISLT) cond = (a < b);
      else if (op == BC_ISGE) cond = !(a < b);
      else if (op == BC_ISLE) cond = (a <= b);
      else cond = !(a <= b);
      if (cond) pc += bc_j(jmp_ins);
      goto ins_next;
    } else {
      TValue *mm;
      L->base = base;
      setcframe_pc(cf, pc);
      mm = lj_meta_comp(L, o1, o2, (int)op);
      base = L->base;
      if ((uintptr_t)mm <= 1u) {
	BCIns jmp_ins = *pc++;
	if (mm != NULL) pc += bc_j(jmp_ins);
	goto ins_next;
      }
      old_base = base;
      base = mm;
      vm_setcont_pc(base, pc);
      link = ((char *)base - (char *)old_base) + FRAME_CONT;
      nargs1 = 3;
      is_tailcall = 0;
      goto vm_call_dispatch;
    }
  }

  case BC_ISEQV:
  case BC_ISNEV: {
    TValue *o1 = &base[bc_a(ins)];
    TValue *o2 = &base[bc_d(ins)];
    int eq;
    if (tvisnum(o1) && tvisnum(o2)) {
      eq = (numV(o1) == numV(o2));
    } else if (itype(o1) != itype(o2)) {
      eq = 0;
    } else if (tvispri(o1)) {
      eq = 1;
    } else if (o1->u64 == o2->u64) {
      eq = 1;
    } else if (tvistabud(o1)) {
      GCobj *g1 = gcV(o1), *g2 = gcV(o2);
      GCtab *mt = tabref(g1->gch.metatable);
      if (mt != NULL && !(mt->nomm & (1u << MM_eq))) {
	TValue *mm;
	int ne = (op == BC_ISNEV);
	L->base = base;
	setcframe_pc(cf, pc);
	mm = lj_meta_equal(L, g1, g2, ne);
	base = L->base;
	if ((uintptr_t)mm <= 1u) {
	  BCIns jmp_ins = *pc++;
	  if (mm != NULL) pc += bc_j(jmp_ins);
	  goto ins_next;
	}
	old_base = base;
	base = mm;
	vm_setcont_pc(base, pc);
	link = ((char *)base - (char *)old_base) + FRAME_CONT;
	nargs1 = 3;
	is_tailcall = 0;
	goto vm_call_dispatch;
      }
      eq = 0;
    } else {
      eq = 0;
    }
    {
      BCIns jmp_ins = *pc++;
      if (eq == (op == BC_ISEQV))
	pc += bc_j(jmp_ins);
    }
    goto ins_next;
  }

  case BC_ISEQS:
  case BC_ISNES: {
    TValue *o = &base[bc_a(ins)];
    GCstr *s = gco2str(proto_kgc(pt, ~(ptrdiff_t)bc_d(ins)));
    int eq = tvisstr(o) && strV(o) == s;
    BCIns jmp_ins = *pc++;
    if (eq == (op == BC_ISEQS))
      pc += bc_j(jmp_ins);
    goto ins_next;
  }

  case BC_ISEQN:
  case BC_ISNEN: {
    TValue *o = &base[bc_a(ins)];
    double kn = numV(&kbase[bc_d(ins)]);
    int eq = tvisnum(o) && (numV(o) == kn);
    BCIns jmp_ins = *pc++;
    if (eq == (op == BC_ISEQN))
      pc += bc_j(jmp_ins);
    goto ins_next;
  }

  case BC_ISEQP:
  case BC_ISNEP: {
    TValue *o = &base[bc_a(ins)];
    uint32_t pri = ~bc_d(ins);
    int eq = (itype(o) == pri);
    BCIns jmp_ins = *pc++;
    if (eq == (op == BC_ISEQP))
      pc += bc_j(jmp_ins);
    goto ins_next;
  }

  /* -- Unary test and copy ops ------------------------------------------- */

  case BC_ISTC: {
    TValue *o = &base[bc_d(ins)];
    BCIns jmp_ins = *pc++;
    if (tvistruecond(o)) {
      copyTV(L, &base[bc_a(ins)], o);
      pc += bc_j(jmp_ins);
    }
    goto ins_next;
  }

  case BC_ISFC: {
    TValue *o = &base[bc_d(ins)];
    BCIns jmp_ins = *pc++;
    if (!tvistruecond(o)) {
      copyTV(L, &base[bc_a(ins)], o);
      pc += bc_j(jmp_ins);
    }
    goto ins_next;
  }

  case BC_IST: {
    TValue *o = &base[bc_d(ins)];
    BCIns jmp_ins = *pc++;
    if (tvistruecond(o))
      pc += bc_j(jmp_ins);
    goto ins_next;
  }

  case BC_ISF: {
    TValue *o = &base[bc_d(ins)];
    BCIns jmp_ins = *pc++;
    if (!tvistruecond(o))
      pc += bc_j(jmp_ins);
    goto ins_next;
  }

  case BC_ISTYPE: {
    BCReg ra = bc_a(ins), rd = bc_d(ins);
    if (LJ_UNLIKELY(itype(&base[ra]) + rd != 0)) {
      L->base = base;
      setcframe_pc(cf, pc);
      lj_meta_istype(L, ra, rd);
      base = L->base;
    }
    goto ins_next;
  }

  case BC_ISNUM: {
    BCReg ra = bc_a(ins), rd = bc_d(ins);
    if (LJ_UNLIKELY(!tvisnum(&base[ra]))) {
      L->base = base;
      setcframe_pc(cf, pc);
      lj_meta_istype(L, ra, rd);
      base = L->base;
    }
    goto ins_next;
  }

  /* -- Unary ops --------------------------------------------------------- */

  case BC_MOV:
    copyTV(L, &base[bc_a(ins)], &base[bc_d(ins)]);
    goto ins_next;

  case BC_NOT:
    setboolV(&base[bc_a(ins)], !tvistruecond(&base[bc_d(ins)]));
    goto ins_next;

  case BC_UNM: {
    TValue *src = &base[bc_d(ins)];
    if (LJ_LIKELY(tvisnum(src))) {
      TValue tv = *src;
      tv.u64 ^= U64x(80000000,00000000);
      base[bc_a(ins)] = tv;
      goto ins_next;
    } else {
      TValue *mm;
      L->base = base;
      setcframe_pc(cf, pc);
      mm = lj_meta_arith(L, &base[bc_a(ins)], src, src, BC_UNM);
      base = L->base;
      if (mm != NULL) {
	old_base = base;
	base = mm;
	vm_setcont_pc(base, pc);
	link = ((char *)base - (char *)old_base) + FRAME_CONT;
	nargs1 = 3;
	is_tailcall = 0;
	goto vm_call_dispatch;
      }
      goto ins_next;
    }
  }

  case BC_LEN: {
    TValue *src = &base[bc_d(ins)];
    if (tvisstr(src)) {
      setnumV(&base[bc_a(ins)], (lua_Number)strV(src)->len);
      goto ins_next;
    } else if (tvistab(src)) {
      GCtab *t = tabV(src);
#if LJ_52
      if (!vm_tab_nomm(t, MM_len)) {
	TValue *mm;
	L->base = base;
	setcframe_pc(cf, pc);
	mm = lj_meta_len(L, src);
	base = L->base;
	if (mm != NULL) {
	  old_base = base;
	  base = mm;
	  vm_setcont_pc(base, pc);
	  link = ((char *)base - (char *)old_base) + FRAME_CONT;
	  nargs1 = 3;
	  is_tailcall = 0;
	  goto vm_call_dispatch;
	}
	t = tabV(&base[bc_d(ins)]);
      }
#endif
      setnumV(&base[bc_a(ins)], (lua_Number)lj_tab_len(t));
      goto ins_next;
    } else {
      TValue *mm;
      L->base = base;
      setcframe_pc(cf, pc);
      mm = lj_meta_len(L, src);
      base = L->base;
      if (mm != NULL) {
	old_base = base;
	base = mm;
	vm_setcont_pc(base, pc);
	link = ((char *)base - (char *)old_base) + FRAME_CONT;
	nargs1 = 3;
	is_tailcall = 0;
	goto vm_call_dispatch;
      }
      goto ins_next;
    }
  }

  /* -- Binary arithmetic ops --------------------------------------------- */

#define VM_ARITH_VN(OP_EXPR) \
  { \
    TValue *rb = &base[bc_b(ins)]; \
    TValue *rc = &kbase[bc_c(ins)]; \
    if (LJ_LIKELY(tvisnum(rb))) { \
      double a = numV(rb), b = numV(rc); \
      setnumV(&base[bc_a(ins)], (OP_EXPR)); \
      goto ins_next; \
    } \
    goto vmeta_arith_vn; \
  }

#define VM_ARITH_NV(OP_EXPR) \
  { \
    TValue *rb = &kbase[bc_c(ins)]; \
    TValue *rc = &base[bc_b(ins)]; \
    if (LJ_LIKELY(tvisnum(rc))) { \
      double a = numV(rb), b = numV(rc); \
      setnumV(&base[bc_a(ins)], (OP_EXPR)); \
      goto ins_next; \
    } \
    goto vmeta_arith_nv; \
  }

#define VM_ARITH_VV(OP_EXPR) \
  { \
    TValue *rb = &base[bc_b(ins)]; \
    TValue *rc = &base[bc_c(ins)]; \
    if (LJ_LIKELY(tvisnum(rb) && tvisnum(rc))) { \
      double a = numV(rb), b = numV(rc); \
      setnumV(&base[bc_a(ins)], (OP_EXPR)); \
      goto ins_next; \
    } \
    goto vmeta_arith_vv; \
  }

  case BC_ADDVN: VM_ARITH_VN(a + b);
  case BC_SUBVN: VM_ARITH_VN(a - b);
  case BC_MULVN: VM_ARITH_VN(a * b);
  case BC_DIVVN: VM_ARITH_VN(a / b);
  case BC_MODVN: VM_ARITH_VN(vm_mod(a, b));

  case BC_ADDNV: VM_ARITH_NV(a + b);
  case BC_SUBNV: VM_ARITH_NV(a - b);
  case BC_MULNV: VM_ARITH_NV(a * b);
  case BC_DIVNV: VM_ARITH_NV(a / b);
  case BC_MODNV: VM_ARITH_NV(vm_mod(a, b));

  case BC_ADDVV: VM_ARITH_VV(a + b);
  case BC_SUBVV: VM_ARITH_VV(a - b);
  case BC_MULVV: VM_ARITH_VV(a * b);
  case BC_DIVVV: VM_ARITH_VV(a / b);
  case BC_MODVV: VM_ARITH_VV(vm_mod(a, b));
  case BC_POW:   VM_ARITH_VV(pow(a, b));

#undef VM_ARITH_VN
#undef VM_ARITH_NV
#undef VM_ARITH_VV

  vmeta_arith_vn: {
    TValue *mm;
    L->base = base;
    setcframe_pc(cf, pc);
    mm = lj_meta_arith(L, &base[bc_a(ins)], &base[bc_b(ins)], &kbase[bc_c(ins)], op);
    base = L->base;
    if (mm != NULL) {
      old_base = base; base = mm; vm_setcont_pc(base, pc);
      link = ((char *)base - (char *)old_base) + FRAME_CONT;
      nargs1 = 3; is_tailcall = 0; goto vm_call_dispatch;
    }
    goto ins_next;
  }
  vmeta_arith_nv: {
    TValue *mm;
    L->base = base;
    setcframe_pc(cf, pc);
    mm = lj_meta_arith(L, &base[bc_a(ins)], &kbase[bc_c(ins)], &base[bc_b(ins)], op);
    base = L->base;
    if (mm != NULL) {
      old_base = base; base = mm; vm_setcont_pc(base, pc);
      link = ((char *)base - (char *)old_base) + FRAME_CONT;
      nargs1 = 3; is_tailcall = 0; goto vm_call_dispatch;
    }
    goto ins_next;
  }
  vmeta_arith_vv: {
    TValue *mm;
    L->base = base;
    setcframe_pc(cf, pc);
    mm = lj_meta_arith(L, &base[bc_a(ins)], &base[bc_b(ins)], &base[bc_c(ins)], op);
    base = L->base;
    if (mm != NULL) {
      old_base = base; base = mm; vm_setcont_pc(base, pc);
      link = ((char *)base - (char *)old_base) + FRAME_CONT;
      nargs1 = 3; is_tailcall = 0; goto vm_call_dispatch;
    }
    goto ins_next;
  }

  case BC_CAT: {
    BCReg ra = bc_a(ins), rb = bc_b(ins), rc = bc_c(ins);
    TValue *mm;
    L->base = base;
    setcframe_pc(cf, pc);
    mm = lj_meta_cat(L, &base[rc], (int)(rc - rb));
    base = L->base;
    if (mm != NULL) {
      old_base = base;
      base = mm;
      vm_setcont_pc(base, pc);
      link = ((char *)base - (char *)old_base) + FRAME_CONT;
      nargs1 = 3;
      is_tailcall = 0;
      goto vm_call_dispatch;
    }
    copyTV(L, &base[ra], &base[rb]);
    goto ins_next;
  }

  /* -- Bitwise ops (LuaJIT 3.0 backport) --------------------------------- */

  case BC_BNOT: {
    TValue *rd = &base[bc_d(ins)];
    if (LJ_LIKELY(tvisnum(rd))) {
      int32_t x = lj_vm_tobit(numV(rd));
      setnumV(&base[bc_a(ins)], (lua_Number)(int32_t)(~(uint32_t)x));
      goto ins_next;
    }
    L->base = base;
    setcframe_pc(cf, pc);
    lj_meta_bitop(L, &base[bc_a(ins)], rd, rd, BC_BNOT);
    base = L->base;
    goto ins_next;
  }

  case BC_BAND:
  case BC_BOR:
  case BC_BXOR:
  case BC_BSHL:
  case BC_BSHR:
  case BC_BSAR: {
    TValue *rb = &base[bc_b(ins)];
    TValue *rc = &base[bc_c(ins)];
    if (LJ_LIKELY(tvisnum(rb) && tvisnum(rc))) {
      uint32_t x = (uint32_t)lj_vm_tobit(numV(rb));
      uint32_t y = (uint32_t)lj_vm_tobit(numV(rc));
      uint32_t out;
      switch (op) {
      case BC_BAND: out = x & y; break;
      case BC_BOR:  out = x | y; break;
      case BC_BXOR: out = x ^ y; break;
      case BC_BSHL: out = x << (y & 31u); break;
      case BC_BSHR: out = x >> (y & 31u); break;
      default:      out = (uint32_t)((int32_t)x >> (y & 31u)); break;
      }
      setnumV(&base[bc_a(ins)], (lua_Number)(int32_t)out);
      goto ins_next;
    }
    L->base = base;
    setcframe_pc(cf, pc);
    lj_meta_bitop(L, &base[bc_a(ins)], rb, rc, op);
    base = L->base;
    goto ins_next;
  }

  /* -- Constant ops ------------------------------------------------------ */

  case BC_KSTR:
    setstrV(L, &base[bc_a(ins)], gco2str(proto_kgc(pt, ~(ptrdiff_t)bc_d(ins))));
    goto ins_next;

  case BC_KSHORT:
    setnumV(&base[bc_a(ins)], (lua_Number)(int16_t)bc_d(ins));
    goto ins_next;

  case BC_KNUM:
    base[bc_a(ins)] = kbase[bc_d(ins)];
    goto ins_next;

  case BC_KPRI:
    setpriV(&base[bc_a(ins)], ~bc_d(ins));
    goto ins_next;

  case BC_KNIL: {
    BCReg i = bc_a(ins), e = bc_d(ins);
    do {
      setnilV(&base[i]);
    } while (++i <= e);
    goto ins_next;
  }

  /* -- Upvalue and function ops ------------------------------------------ */

  case BC_UGET: {
    GCfuncL *fl = &vm_frame_func(base)->l;
    GCupval *uv = gco2uv(gcref(fl->uvptr[bc_d(ins)]));
    copyTV(L, &base[bc_a(ins)], uvval(uv));
    goto ins_next;
  }

  case BC_USETV: {
    GCfuncL *fl = &vm_frame_func(base)->l;
    GCupval *uv = gco2uv(gcref(fl->uvptr[bc_a(ins)]));
    TValue *val = &base[bc_d(ins)];
    TValue *dst = uvval(uv);
    copyTV(L, dst, val);
    if (uv->closed && LJ_UNLIKELY(isblack(obj2gco(uv))) &&
	tvisgcv(val) && iswhite(gcV(val))) {
      lj_gc_barrieruv(g, dst);
    }
    goto ins_next;
  }

  case BC_USETS: {
    GCfuncL *fl = &vm_frame_func(base)->l;
    GCupval *uv = gco2uv(gcref(fl->uvptr[bc_a(ins)]));
    GCstr *s = gco2str(proto_kgc(pt, ~(ptrdiff_t)bc_d(ins)));
    TValue *dst = uvval(uv);
    setstrV(L, dst, s);
    if (uv->closed && LJ_UNLIKELY(isblack(obj2gco(uv))) && iswhite(obj2gco(s))) {
      lj_gc_barrieruv(g, dst);
    }
    goto ins_next;
  }

  case BC_USETN: {
    GCfuncL *fl = &vm_frame_func(base)->l;
    GCupval *uv = gco2uv(gcref(fl->uvptr[bc_a(ins)]));
    *uvval(uv) = kbase[bc_d(ins)];
    goto ins_next;
  }

  case BC_USETP: {
    GCfuncL *fl = &vm_frame_func(base)->l;
    GCupval *uv = gco2uv(gcref(fl->uvptr[bc_a(ins)]));
    setpriV(uvval(uv), ~bc_d(ins));
    goto ins_next;
  }

  case BC_UCLO: {
    BCReg ra = bc_a(ins);
    pc += bc_j(ins);
    if (gcref(L->openupval) != NULL) {
      L->base = base;
      lj_func_closeuv(L, &base[ra]);
      base = L->base;
    }
    goto ins_next;
  }

  case BC_FNEW: {
    GCproto *child = gco2pt(proto_kgc(pt, ~(ptrdiff_t)bc_d(ins)));
    GCfunc *nfn;
    L->base = base;
    setcframe_pc(cf, pc);
    nfn = lj_func_newL_gc(L, child, &vm_frame_func(base)->l);
    base = L->base;
    setfuncV(L, &base[bc_a(ins)], nfn);
    goto ins_next;
  }

  /* -- Table ops --------------------------------------------------------- */

  case BC_TNEW: {
    uint32_t rd = bc_d(ins);
    int32_t asize;
    uint32_t hbits;
    GCtab *t;
    L->base = base;
    setcframe_pc(cf, pc);
    if (LJ_UNLIKELY(g->gc.total >= g->gc.threshold))
      lj_gc_step_fixtop(L);
    asize = (int32_t)(rd & 0x7ff);
    hbits = rd >> 11;
    if (asize == 0x7ff) asize = 0x801;
    t = lj_tab_new(L, asize, hbits);
    base = L->base;
    settabV(L, &base[bc_a(ins)], t);
    goto ins_next;
  }

  case BC_TDUP: {
    GCtab *kt = gco2tab(proto_kgc(pt, ~(ptrdiff_t)bc_d(ins)));
    GCtab *t;
    L->base = base;
    setcframe_pc(cf, pc);
    if (LJ_UNLIKELY(g->gc.total >= g->gc.threshold))
      lj_gc_step_fixtop(L);
    t = lj_tab_dup(L, kt);
    base = L->base;
    settabV(L, &base[bc_a(ins)], t);
    goto ins_next;
  }

  case BC_GGET: {
    GCtab *t = tabref(vm_frame_func(base)->l.env);
    GCstr *key = gco2str(proto_kgc(pt, ~(ptrdiff_t)bc_d(ins)));
    TValue *tv = vm_tab_getstr(t, key);
    if (tv != NULL && !tvisnil(tv)) {
      copyTV(L, &base[bc_a(ins)], tv);
      goto ins_next;
    }
    if (vm_tab_nomm(t, MM_index)) {
      setnilV(&base[bc_a(ins)]);
      goto ins_next;
    }
    {
      TValue ktv;
      cTValue *res_tv;
      settabV(L, &g->tmptv, t);
      setstrV(L, &ktv, key);
      L->base = base;
      setcframe_pc(cf, pc);
      res_tv = lj_meta_tget(L, &g->tmptv, &ktv);
      base = L->base;
      if (res_tv != NULL) {
	copyTV(L, &base[bc_a(ins)], res_tv);
	goto ins_next;
      }
      goto vmeta_tget_call;
    }
  }

  case BC_GSET: {
    GCtab *t = tabref(vm_frame_func(base)->l.env);
    GCstr *key = gco2str(proto_kgc(pt, ~(ptrdiff_t)bc_d(ins)));
    TValue *tv;
    t->nomm = 0;
    tv = vm_tab_getstr(t, key);
    if (tv != NULL && !tvisnil(tv)) {
      vm_barriert(g, t);
      copyTV(L, tv, &base[bc_a(ins)]);
      goto ins_next;
    }
    if (vm_tab_nomm(t, MM_newindex)) {
      if (tv == NULL) {
	TValue ktv;
	setstrV(L, &ktv, key);
	L->base = base;
	setcframe_pc(cf, pc);
	tv = lj_tab_newkey(L, t, &ktv);
	base = L->base;
      }
      vm_barriert(g, t);
      copyTV(L, tv, &base[bc_a(ins)]);
      goto ins_next;
    }
    {
      TValue ktv;
      TValue *dst_tv;
      settabV(L, &g->tmptv, t);
      setstrV(L, &ktv, key);
      L->base = base;
      setcframe_pc(cf, pc);
      dst_tv = lj_meta_tset(L, &g->tmptv, &ktv);
      base = L->base;
      if (dst_tv != NULL) {
	copyTV(L, dst_tv, &base[bc_a(ins)]);
	goto ins_next;
      }
      goto vmeta_tset_call;
    }
  }

  case BC_TGETV: {
    TValue *to = &base[bc_b(ins)];
    TValue *ko = &base[bc_c(ins)];
    if (LJ_LIKELY(tvistab(to))) {
      GCtab *t = tabV(to);
      if (tvisnum(ko)) {
	int64_t i64;
	int32_t k;
	if (lj_num2int_check(numV(ko), i64, k) && (uint32_t)k < t->asize) {
	  TValue *tv = &tvref(t->array)[k];
	  if (!tvisnil(tv)) {
	    copyTV(L, &base[bc_a(ins)], tv);
	    goto ins_next;
	  }
	  if (vm_tab_nomm(t, MM_index)) {
	    setnilV(&base[bc_a(ins)]);
	    goto ins_next;
	  }
	}
      } else if (tvisstr(ko)) {
	TValue *tv = vm_tab_getstr(t, strV(ko));
	if (tv != NULL && !tvisnil(tv)) {
	  copyTV(L, &base[bc_a(ins)], tv);
	  goto ins_next;
	}
	if (vm_tab_nomm(t, MM_index)) {
	  setnilV(&base[bc_a(ins)]);
	  goto ins_next;
	}
      }
    }
    {
      cTValue *res_tv;
      L->base = base;
      setcframe_pc(cf, pc);
      res_tv = lj_meta_tget(L, to, ko);
      base = L->base;
      if (res_tv != NULL) {
	copyTV(L, &base[bc_a(ins)], res_tv);
	goto ins_next;
      }
      goto vmeta_tget_call;
    }
  }

  case BC_TGETS: {
    TValue *to = &base[bc_b(ins)];
    GCstr *key = gco2str(proto_kgc(pt, ~(ptrdiff_t)bc_c(ins)));
    if (LJ_LIKELY(tvistab(to))) {
      GCtab *t = tabV(to);
      TValue *tv = vm_tab_getstr(t, key);
      if (tv != NULL && !tvisnil(tv)) {
	copyTV(L, &base[bc_a(ins)], tv);
	goto ins_next;
      }
      if (vm_tab_nomm(t, MM_index)) {
	setnilV(&base[bc_a(ins)]);
	goto ins_next;
      }
    }
    {
      TValue ktv;
      cTValue *res_tv;
      setstrV(L, &ktv, key);
      L->base = base;
      setcframe_pc(cf, pc);
      res_tv = lj_meta_tget(L, to, &ktv);
      base = L->base;
      if (res_tv != NULL) {
	copyTV(L, &base[bc_a(ins)], res_tv);
	goto ins_next;
      }
      goto vmeta_tget_call;
    }
  }

  case BC_TGETB: {
    TValue *to = &base[bc_b(ins)];
    uint32_t k = bc_c(ins);
    if (LJ_LIKELY(tvistab(to))) {
      GCtab *t = tabV(to);
      if (k < t->asize) {
	TValue *tv = &tvref(t->array)[k];
	if (!tvisnil(tv)) {
	  copyTV(L, &base[bc_a(ins)], tv);
	  goto ins_next;
	}
	if (vm_tab_nomm(t, MM_index)) {
	  setnilV(&base[bc_a(ins)]);
	  goto ins_next;
	}
      }
    }
    {
      TValue ktv;
      cTValue *res_tv;
      setnumV(&ktv, (lua_Number)k);
      L->base = base;
      setcframe_pc(cf, pc);
      res_tv = lj_meta_tget(L, to, &ktv);
      base = L->base;
      if (res_tv != NULL) {
	copyTV(L, &base[bc_a(ins)], res_tv);
	goto ins_next;
      }
      goto vmeta_tget_call;
    }
  }

  case BC_TGETR: {
    GCtab *t = tabV(&base[bc_b(ins)]);
    int32_t k = lj_num2int(numV(&base[bc_c(ins)]));
    cTValue *tv = lj_tab_getint(t, k);
    if (tv != NULL)
      copyTV(L, &base[bc_a(ins)], tv);
    else
      setnilV(&base[bc_a(ins)]);
    goto ins_next;
  }

  vmeta_tget_call: {
    old_base = base;
    base = L->top;
    vm_setcont_pc(base, pc);
    link = ((char *)base - (char *)old_base) + FRAME_CONT;
    nargs1 = 3;
    is_tailcall = 0;
    vm_setframe_link(base, link);
    goto vm_call_enter_fn;
  }

  case BC_TSETV: {
    TValue *to = &base[bc_b(ins)];
    TValue *ko = &base[bc_c(ins)];
    if (LJ_LIKELY(tvistab(to))) {
      GCtab *t = tabV(to);
      if (tvisnum(ko)) {
	int64_t i64;
	int32_t k;
	if (lj_num2int_check(numV(ko), i64, k) && (uint32_t)k < t->asize) {
	  TValue *tv = &tvref(t->array)[k];
	  if (!tvisnil(tv) || vm_tab_nomm(t, MM_newindex)) {
	    vm_barriert(g, t);
	    copyTV(L, tv, &base[bc_a(ins)]);
	    goto ins_next;
	  }
	}
      } else if (tvisstr(ko)) {
	GCstr *key = strV(ko);
	TValue *tv;
	t->nomm = 0;
	tv = vm_tab_getstr(t, key);
	if (tv != NULL && !tvisnil(tv)) {
	  vm_barriert(g, t);
	  copyTV(L, tv, &base[bc_a(ins)]);
	  goto ins_next;
	}
	if (vm_tab_nomm(t, MM_newindex)) {
	  if (tv == NULL) {
	    L->base = base;
	    setcframe_pc(cf, pc);
	    tv = lj_tab_newkey(L, t, ko);
	    base = L->base;
	  }
	  vm_barriert(g, t);
	  copyTV(L, tv, &base[bc_a(ins)]);
	  goto ins_next;
	}
      }
    }
    {
      TValue *dst_tv;
      L->base = base;
      setcframe_pc(cf, pc);
      dst_tv = lj_meta_tset(L, to, ko);
      base = L->base;
      if (dst_tv != NULL) {
	copyTV(L, dst_tv, &base[bc_a(ins)]);
	goto ins_next;
      }
      goto vmeta_tset_call;
    }
  }

  case BC_TSETS: {
    TValue *to = &base[bc_b(ins)];
    GCstr *key = gco2str(proto_kgc(pt, ~(ptrdiff_t)bc_c(ins)));
    if (LJ_LIKELY(tvistab(to))) {
      GCtab *t = tabV(to);
      TValue *tv;
      t->nomm = 0;
      tv = vm_tab_getstr(t, key);
      if (tv != NULL && !tvisnil(tv)) {
	vm_barriert(g, t);
	copyTV(L, tv, &base[bc_a(ins)]);
	goto ins_next;
      }
      if (vm_tab_nomm(t, MM_newindex)) {
	if (tv == NULL) {
	  TValue ktv;
	  setstrV(L, &ktv, key);
	  L->base = base;
	  setcframe_pc(cf, pc);
	  tv = lj_tab_newkey(L, t, &ktv);
	  base = L->base;
	}
	vm_barriert(g, t);
	copyTV(L, tv, &base[bc_a(ins)]);
	goto ins_next;
      }
    }
    {
      TValue ktv;
      TValue *dst_tv;
      setstrV(L, &ktv, key);
      L->base = base;
      setcframe_pc(cf, pc);
      dst_tv = lj_meta_tset(L, to, &ktv);
      base = L->base;
      if (dst_tv != NULL) {
	copyTV(L, dst_tv, &base[bc_a(ins)]);
	goto ins_next;
      }
      goto vmeta_tset_call;
    }
  }

  case BC_TSETB: {
    TValue *to = &base[bc_b(ins)];
    uint32_t k = bc_c(ins);
    if (LJ_LIKELY(tvistab(to))) {
      GCtab *t = tabV(to);
      if (k < t->asize) {
	TValue *tv = &tvref(t->array)[k];
	if (!tvisnil(tv) || vm_tab_nomm(t, MM_newindex)) {
	  vm_barriert(g, t);
	  copyTV(L, tv, &base[bc_a(ins)]);
	  goto ins_next;
	}
      }
    }
    {
      TValue ktv;
      TValue *dst_tv;
      setnumV(&ktv, (lua_Number)k);
      L->base = base;
      setcframe_pc(cf, pc);
      dst_tv = lj_meta_tset(L, to, &ktv);
      base = L->base;
      if (dst_tv != NULL) {
	copyTV(L, dst_tv, &base[bc_a(ins)]);
	goto ins_next;
      }
      goto vmeta_tset_call;
    }
  }

  case BC_TSETR: {
    GCtab *t = tabV(&base[bc_b(ins)]);
    int32_t k = lj_num2int(numV(&base[bc_c(ins)]));
    TValue *tv;
    vm_barriert(g, t);
    if ((uint32_t)k < t->asize) {
      tv = &tvref(t->array)[k];
    } else {
      L->base = base;
      setcframe_pc(cf, pc);
      tv = lj_tab_setinth(L, t, k);
      base = L->base;
    }
    copyTV(L, tv, &base[bc_a(ins)]);
    goto ins_next;
  }

  case BC_TSETM: {
    BCReg ra = bc_a(ins), rd = bc_d(ins);
    uint32_t start = kbase[rd].u32.lo;
    GCtab *t = tabV(&base[ra - 1]);
    uint32_t n = cf->hdr.multres - 1;
    vm_barriert(g, t);
    if (n > 0) {
      if (start + n > t->asize) {
	L->base = base;
	setcframe_pc(cf, pc);
	lj_tab_reasize(L, t, (uint32_t)(start + n));
	base = L->base;
	t = tabV(&base[ra - 1]);
	vm_barriert(g, t);
      }
      {
	TValue *arr = tvref(t->array) + start;
	TValue *src = &base[ra];
	uint32_t k;
	for (k = 0; k < n; k++)
	  copyTV(L, &arr[k], &src[k]);
      }
    }
    goto ins_next;
  }

  vmeta_tset_call: {
    old_base = base;
    base = L->top;
    vm_setcont_pc(base, pc);
    copyTV(L, &base[2], &old_base[bc_a(ins)]);  /* 3rd arg = value. */
    link = ((char *)base - (char *)old_base) + FRAME_CONT;
    nargs1 = 4;
    is_tailcall = 0;
    vm_setframe_link(base, link);
    goto vm_call_enter_fn;
  }

  /* -- Calls and vararg handling ----------------------------------------- */

  case BC_CALLM:
    nargs1 = bc_c(ins) + cf->hdr.multres;
    goto do_call;
  case BC_CALL:
    nargs1 = bc_c(ins);
  do_call:
    old_base = base;
    base = &base[bc_a(ins)] + 1 + LJ_FR2;
    link = (intptr_t)pc;
    is_tailcall = 0;
    goto vm_call_dispatch;

  case BC_CALLMT:
    nargs1 = bc_d(ins) + cf->hdr.multres;
    goto do_callt;
  case BC_CALLT:
    nargs1 = bc_d(ins);
  do_callt: {
    TValue *src = &base[bc_a(ins)] + 1 + LJ_FR2;
    TValue *func_slot = src - 1 - LJ_FR2;
    old_base = base;
    if (LJ_UNLIKELY(!vm_isfunc_slot(func_slot))) {
      base = src;
      link = (intptr_t)pc;
      is_tailcall = 1;
      goto vm_call_dispatch;
    }
    {
      GCfunc *fn = funcV(func_slot);
      link = vm_frame_link(base);
      if ((link & FRAME_TYPEP) == FRAME_VARG) {
	base = (TValue *)((char *)base - vm_link_delta(link));
	link = vm_frame_link(base);
      }
      setframe_gc(base - 1 - LJ_FR2, obj2gco(fn), LJ_TFUNC);
      if (nargs1 > 1) {
	uint32_t k;
	for (k = 0; k < nargs1 - 1; k++)
	  copyTV(L, &base[k], &src[k]);
      }
      goto vm_call_enter_fn;
    }
  }

  case BC_ITERC: {
    TValue *fb = &base[bc_a(ins)] + 1 + LJ_FR2;
    /* Copy callable, state, control var from below fb. */
    copyTV(L, fb - 1 - LJ_FR2, fb - 4 - LJ_FR2);
    copyTV(L, fb, fb - 3 - LJ_FR2);
    copyTV(L, fb + 1, fb - 2 - LJ_FR2);
    old_base = base;
    base = fb;
    link = (intptr_t)pc;
    nargs1 = 3;
    is_tailcall = 0;
    goto vm_call_dispatch;
  }

  case BC_ITERN: {
    BCReg ra = bc_a(ins);
    GCtab *t = tabV(&base[ra - 2]);
    uint32_t idx = base[ra - 1].u32.lo;
    uint32_t asize = t->asize;
    BCIns iterl_ins = *pc++;
    TValue *arr = tvref(t->array);
    while (idx < asize) {
      if (!tvisnil(&arr[idx])) {
	setnumV(&base[ra], (lua_Number)idx);
	copyTV(L, &base[ra + 1], &arr[idx]);
	base[ra - 1].u32.lo = idx + 1;
	pc += bc_j(iterl_ins);
	goto ins_next;
      }
      idx++;
    }
    {
      uint32_t hidx = idx - asize;
      uint32_t hmask = t->hmask;
      Node *nodes = noderef(t->node);
      while (hidx <= hmask) {
	if (!tvisnil(&nodes[hidx].val)) {
	  copyTV(L, &base[ra], &nodes[hidx].key);
	  copyTV(L, &base[ra + 1], &nodes[hidx].val);
	  base[ra - 1].u32.lo = asize + hidx + 1;
	  pc += bc_j(iterl_ins);
	  goto ins_next;
	}
	hidx++;
      }
    }
    goto ins_next;
  }

  case BC_ISNEXT: {
    BCReg ra = bc_a(ins);
    TValue *fn_tv = &base[ra - 3];
    if (tvisfunc(fn_tv) && funcV(fn_tv)->c.ffid == FF_next_N &&
	tvistab(&base[ra - 2]) && tvisnil(&base[ra - 1])) {
      pc += bc_j(ins);
      base[ra - 1].u32.lo = 0;
      base[ra - 1].u32.hi = LJ_KEYINDEX;
      goto ins_next;
    }
    /* Despecialize ISNEXT -> JMP and target ITERN -> ITERC. */
    setbc_op((BCIns *)(pc - 1), BC_JMP);
    pc += bc_j(ins);
    setbc_op((BCIns *)pc, BC_ITERC);
    goto ins_next;
  }

  case BC_VARG: {
    BCReg ra = bc_a(ins), rb = bc_b(ins), rc = bc_c(ins);
    ptrdiff_t delta = vm_link_delta(vm_frame_link(base));
    TValue *vstart = (TValue *)((char *)base - delta) + rc;
    TValue *vend = base - 1 - LJ_FR2;
    ptrdiff_t nvarg = (vstart < vend) ? (vend - vstart) : 0;
    if (rb != 0) {
      uint32_t want = rb - 1;
      uint32_t i;
      for (i = 0; i < want; i++) {
	if ((ptrdiff_t)i < nvarg)
	  copyTV(L, &base[ra + i], &vstart[i]);
	else
	  setnilV(&base[ra + i]);
      }
    } else {
      cf->hdr.multres = (uint32_t)nvarg + 1;
      if (nvarg > 0) {
	if (LJ_UNLIKELY(&base[ra] + nvarg > tvref(L->maxstack))) {
	  ptrdiff_t vofs = vstart - base;
	  L->base = base;
	  L->top = &base[ra];
	  setcframe_pc(cf, pc);
	  lj_state_growstack(L, (MSize)nvarg);
	  base = L->base;
	  vstart = base + vofs;
	}
	{
	  ptrdiff_t i;
	  for (i = 0; i < nvarg; i++)
	    copyTV(L, &base[ra + i], &vstart[i]);
	}
      }
    }
    goto ins_next;
  }

  /* -- Returns ----------------------------------------------------------- */

  case BC_RETM:
    nres1 = bc_d(ins) + cf->hdr.multres;
    res = &base[bc_a(ins)];
    goto do_ret;

  case BC_RET:
  case BC_RET0:
  case BC_RET1:
    nres1 = bc_d(ins);
    res = &base[bc_a(ins)];
  do_ret:
    link = vm_frame_link(base);
    if ((link & FRAME_TYPEP) == FRAME_VARG) {
      base = (TValue *)((char *)base - vm_link_delta(link));
      link = vm_frame_link(base);
    }
    goto vm_returnc_have_nres1;

  /* -- Loops and branches ------------------------------------------------ */

  case BC_FORI:
  case BC_JFORI: {
    TValue *ra = &base[bc_a(ins)];
    if (LJ_UNLIKELY(!tvisnum(&ra[FORL_IDX]) || !tvisnum(&ra[FORL_STOP]) ||
		    !tvisnum(&ra[FORL_STEP]))) {
      L->base = base;
      setcframe_pc(cf, pc);
      lj_meta_for(L, ra);
      base = L->base;
      ra = &base[bc_a(ins)];
    }
    {
      double idx = numV(&ra[FORL_IDX]);
      double stop = numV(&ra[FORL_STOP]);
      int neg_step = (ra[FORL_STEP].u64 >> 63) != 0;
      setnumV(&ra[FORL_EXT], idx);
      if (neg_step ? !(idx >= stop) : !(idx <= stop))
	pc += bc_j(ins);
    }
    goto ins_next;
  }

  case BC_FORL:
  case BC_IFORL:
  case BC_JFORL: {
    TValue *ra = &base[bc_a(ins)];
    double idx = numV(&ra[FORL_IDX]) + numV(&ra[FORL_STEP]);
    double stop = numV(&ra[FORL_STOP]);
    int neg_step = (ra[FORL_STEP].u64 >> 63) != 0;
    setnumV(&ra[FORL_IDX], idx);
    setnumV(&ra[FORL_EXT], idx);
    if (neg_step ? (idx >= stop) : (idx <= stop))
      pc += bc_j(ins);
    goto ins_next;
  }

  case BC_ITERL:
  case BC_IITERL:
  case BC_JITERL: {
    TValue *ra = &base[bc_a(ins)];
    if (!tvisnil(ra)) {
      copyTV(L, ra - 1, ra);
      pc += bc_j(ins);
    }
    goto ins_next;
  }

  case BC_LOOP:
  case BC_ILOOP:
  case BC_JLOOP:
    goto ins_next;

  case BC_JMP:
    pc += bc_j(ins);
    goto ins_next;

  default:
    lj_assertL(0, "unhandled bytecode op %d", op);
    return LUA_ERRRUN;
  }
}

/* -- Public VM entry points (declared in lj_vm.h) ------------------------ */

void lj_vm_call(lua_State *L, TValue *base, int nres1)
{
  LJ_CFrame cf;
  VMEntry entry;
  cf.hdr.prev = L->cframe;
  setcframe_L(&cf, L);
  setcframe_pc(&cf, (const BCIns *)L);
  cf.hdr.errfunc = -1;
  cf.hdr.nres = nres1;
  cf.hdr.multres = 0;
  cf.unwind_mode = VM_UNWIND_NONE;
  cf.errcode = 0;
  L->cframe = &cf;

  entry.kind = VM_ENTRY_CALL;
  entry.arg_base = base;
  entry.arg_ftype = FRAME_C;
  (void)vm_exec(L, &cf, &entry);
}

int lj_vm_pcall(lua_State *L, TValue *base, int nres1, ptrdiff_t ef)
{
  LJ_CFrame cf;
  VMEntry entry;
  cf.hdr.prev = L->cframe;
  setcframe_L(&cf, L);
  setcframe_pc(&cf, (const BCIns *)L);
  cf.hdr.errfunc = (int32_t)ef;
  cf.hdr.nres = nres1;
  cf.hdr.multres = 0;
  cf.unwind_mode = VM_UNWIND_NONE;
  cf.errcode = 0;
  L->cframe = &cf;

  entry.kind = VM_ENTRY_CALL;
  entry.arg_base = base;
  entry.arg_ftype = FRAME_CP;
  return vm_exec(L, &cf, &entry);
}

int lj_vm_cpcall(lua_State *L, lua_CFunction func, void *ud, lua_CPFunction cp)
{
  LJ_CFrame cf;
  VMEntry entry;
  cf.hdr.prev = L->cframe;
  setcframe_L(&cf, L);
  setcframe_pc(&cf, (const BCIns *)L);
  cf.hdr.errfunc = 0;
  cf.hdr.nres = (int32_t)(-savestack(L, L->top));
  cf.hdr.multres = 0;
  cf.unwind_mode = VM_UNWIND_NONE;
  cf.errcode = 0;
  L->cframe = &cf;
  setgcref(G(L)->cur_L, obj2gco(L));

  entry.kind = VM_ENTRY_CPCALL;
  entry.cp_func = func;
  entry.cp_ud = ud;
  entry.cp_cb = cp;
  return vm_exec(L, &cf, &entry);
}

int lj_vm_resume(lua_State *L, TValue *base, int nres1, ptrdiff_t ef)
{
  LJ_CFrame cf;
  VMEntry entry;
  UNUSED(nres1);
  UNUSED(ef);
  cf.hdr.prev = NULL;
  setcframe_L(&cf, L);
  setcframe_pc(&cf, NULL);
  cf.hdr.errfunc = 0;
  cf.hdr.nres = 0;
  cf.hdr.multres = 0;
  cf.unwind_mode = VM_UNWIND_NONE;
  cf.errcode = 0;
  L->cframe = (void *)((intptr_t)&cf | CFRAME_RESUME);

  entry.kind = VM_ENTRY_RESUME;
  entry.arg_base = base;
  entry.arg_ftype = FRAME_CP;
  return vm_exec(L, &cf, &entry);
}
