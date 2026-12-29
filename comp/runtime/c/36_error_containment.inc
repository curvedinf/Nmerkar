/* ================= error containment ================= */
/* Invoke a fn cell contained, with `nargs` arguments already on the stack
   and the label's own frame size (nk_spawn_frame): 1 and the result in
   *out, or 0 after a die — which restores the data stack (arguments
   included), the call stack and the frame, and leaves its message in
   uf_die_last(). The form a host uses to run a handler (SPEC
   "Extensions"). */
/* A contained call owns the protect stack it opens. An op that dies between
   its UF_PROTECT and its UF_UNPROTECT would otherwise leave its slot
   published: the next collection would read a frame that is gone. */
static int uf_tr_depth(void){ UF_TR* t=uf_tr_mine; return t ? atomic_load_explicit(&t->n,memory_order_relaxed) : 0; }
static void uf_tr_unwind(int depth){
  UF_TR* t=uf_tr_mine; if(!t) return;
  int n=atomic_load_explicit(&t->n,memory_order_relaxed);
  while(n>depth){ n--; t->slots[n]=0; }
  atomic_store_explicit(&t->n,n,memory_order_release);
}
static int uf_try_call(Ctx*cx, Cell c, long frame, long nargs, Cell* out){
  UfTry t; t.prev=uf_try_top; t.sp=cx->sp-nargs; if(t.sp<0)t.sp=0; t.csp=cx->csp; t.local_base=cx->local_base; t.local_fsp=cx->local_fsp; uf_try_top=&t;
  long ccsp0=cx->call_csp;
  int tr0=uf_tr_depth();
  uf_die_msg[0]=0;
  if(setjmp(t.jb)==0){
    uf_call_fn(cx,c,frame,-1,nargs);
    uf_try_top=t.prev;
    Cell r = cx->sp>t.sp ? pop(cx) : uf_mki(0);
    cx->sp=t.sp;
    *out=r;
    return 1;
  }
  uf_try_top=t.prev;
  cx->sp=t.sp;
  cx->csp=t.csp;
  cx->call_csp=ccsp0;
  cx->local_base=t.local_base;
  cx->local_fsp=t.local_fsp;
  uf_tr_unwind(tr0);
  if(uf_cur_task)((WeaveTask*)uf_cur_task)->tolerated++;
  return 0;
}
/* Run a host function contained: `fn(arg)` may call runtime ops and may
   die. 1 when it returned, 0 after a die (uf_die_last() has the message).
   `cx` is the thread's context when the function works on one, else 0; in
   both cases the stacks and the protect stack are as the call found them,
   so a result leaves the function through `arg`, never the data stack. The
   form a host uses for runtime work of its own between handlers — parsing
   a request body — where a die must not end the process (SPEC
   "Extensions"). */
static int uf_try_host(Ctx* cx, void (*fn)(void*), void* arg){
  UfTry t; memset(&t,0,sizeof(t));
  t.prev=uf_try_top;
  if(cx){ t.sp=cx->sp; t.csp=cx->csp; t.local_base=cx->local_base; t.local_fsp=cx->local_fsp; }
  uf_try_top=&t;
  long ccsp0 = cx ? cx->call_csp : 0;
  int tr0=uf_tr_depth();
  uf_die_msg[0]=0;
  if(setjmp(t.jb)==0){
    fn(arg);
    uf_try_top=t.prev;
    if(cx) cx->sp=t.sp;
    return 1;
  }
  uf_try_top=t.prev;
  if(cx){
    cx->sp=t.sp;
    cx->csp=t.csp;
    cx->call_csp=ccsp0;
    cx->local_base=t.local_base;
    cx->local_fsp=t.local_fsp;
  }
  uf_tr_unwind(tr0);
  return 0;
}
static int uf_try_once(Ctx*cx, Cell c, Cell* out){ return uf_try_call(cx,c,0,0,out); }
/* TRY: body_addr -> [result ok] */
static void op_try(Ctx*cx){
  Cell a=pop(cx); Cell r; Dyn*d=uf_dyn_new(2); UF_PROTECT(&d);
  if(uf_try_once(cx,a,&r)){ uf_dyn_push(&d,r); uf_dyn_push(&d,uf_mki(1)); }
  else { uf_dyn_push(&d,uf_mki(0)); uf_dyn_push(&d,uf_mki(0)); }
  UF_UNPROTECT(); pushp(cx,d);
}
/* RETRY: n body_addr -> [result ok] (up to n+1 attempts, first success stops) */
static void op_retry(Ctx*cx){
  Cell a=pop(cx); int64_t n=pop(cx).i; Cell r;
  for(int64_t k=0;;k++){
    if(uf_try_once(cx,a,&r)){
      if(k&&uf_cur_task)((WeaveTask*)uf_cur_task)->retries+=k;
      Dyn*d=uf_dyn_new(2); UF_PROTECT(&d); uf_dyn_push(&d,r); uf_dyn_push(&d,uf_mki(1)); UF_UNPROTECT(); pushp(cx,d); return;
    }
    if(k>=n){ Dyn*d=uf_dyn_new(2); UF_PROTECT(&d); uf_dyn_push(&d,uf_mki(0)); uf_dyn_push(&d,uf_mki(0)); UF_UNPROTECT(); pushp(cx,d); return; }
  }
}

