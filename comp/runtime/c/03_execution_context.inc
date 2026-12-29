/* ================= execution context: locals tables, Ctx, call/loop stacks ================= */
/* v11: per-label local frame sizes. Indexed by instruction PC; zero means
   the label has no locals. Populated by the generated code's uf_init_locals(). */

/* per-task execution context: each weave task / spawn runs with its own stacks.
   loops: dynamic loop-frame stack for BREAK/CONT unwinding.
   locals: v11 flat array of local-variable cells; local_base is the start of
   the current call's frame. local_frames/local_fsp save/restore local_base
   across CALL/RET boundaries. */
typedef struct { const void* end; const void* cont; long cspl; } UfLoop;
typedef struct CtxS {
  Cell* ds; long sp; long dcap;
  const void** cs; long csp; long ccap;
  long* rsps; /* parallel to cs: the caller's data-stack sp saved per call */
  UfLoop loops[64]; long lsp;
  Cell* locals; long local_base; long local_cap;
  long* local_frames; long local_fsp; long local_fcap;
  long* call_pcs; long call_csp; long call_ccap; /* debug: callee PCs parallel to cs[] */
  struct CtxS* gc_prev;
  long site; /* error-site table index: the instruction currently executing */
} Ctx;

/* weave job: task array + scheduler entry. Defined early so op_shutdown can
   set the graceful-shutdown flag. */
typedef void(*UfRun)(Ctx*,long);
typedef struct WeaveTaskS WeaveTask;
typedef struct WeaveJobS { WeaveTask* ts; int n; UfRun run; _Atomic int shutdown; } WeaveJob;

/* never returns: unwinds to the nearest `try`, or exits after the site line */
static _Noreturn void die(const char*m);
static _Thread_local const char* uf_cur_op = "<startup>";
static void nk_run(Ctx*cx, long pc);
static _Thread_local const void* uf_entry_addr;
static void uf_call_addr(Ctx*cx, const void* a, long frame, long entry_pc, long nargs){
  if(cx->csp>=cx->ccap){char _b[128];snprintf(_b,sizeof(_b),"call stack overflow in %s (csp=%ld, cap=%ld)",uf_cur_op,cx->csp,cx->ccap);die(_b);}
  /* save the pre-argument data-stack pointer: the callee's param pops guard
     against it, and its RET drains back to it */
  long _sp0 = cx->sp - nargs; if(_sp0 < 0) _sp0 = 0;
  cx->rsps[cx->csp]=_sp0; cx->cs[cx->csp++]=0; cx->local_frames[cx->local_fsp++]=cx->local_base; cx->call_pcs[cx->call_csp++]=entry_pc; cx->local_base+=frame; uf_entry_addr=a; nk_run(cx,-1); cx->local_base=cx->local_frames[--cx->local_fsp]; cx->call_csp--; }
/* push a continuation with its saved caller-sp; checked against cs capacity */
static inline void uf_cspush(Ctx*cx, const void* k, long sp0){
  if(cx->csp>=cx->ccap){char _b[128];snprintf(_b,sizeof(_b),"call stack overflow in %s (csp=%ld, cap=%ld)",uf_cur_op,cx->csp,cx->ccap);die(_b);}
  cx->rsps[cx->csp]=sp0; cx->cs[cx->csp++]=k;
}

/* ---- v16 fn cells: a label reference is a value ----
   A bare label name lowers to a pushfn of {code address, declared arity,
   label name}. Records are interned by address (an inlined emission window
   has its own label copy, so the same label may register twice — same
   arity/name, harmless). The registry is static: no GC children, safe to
   share across threads; the append mutex only guards interning. */
static inline void pushc(Ctx*cx,Cell c);
typedef struct UfFn { const void* addr; int ar; const char* nm; } UfFn;
#define UF_MAXFN 4096
static UfFn uf_fns[UF_MAXFN]; static int uf_nfn;
static pthread_mutex_t uf_fn_mu = PTHREAD_MUTEX_INITIALIZER;
typedef int (*UfExtSend)(Ctx*, int64_t);
static UfExtSend uf_ext_send = 0;
static void uf_ext_send_register(UfExtSend f) { uf_ext_send = f; }
static Cell uf_mkfn(Ctx*cx, const void* a, int ar, const char* nm){
  UfFn* f = 0;
  pthread_mutex_lock(&uf_fn_mu);
  for(int k=0;k<uf_nfn;k++){ if(uf_fns[k].addr==a){ f=&uf_fns[k]; break; } }
  if(!f){
    if(uf_nfn>=UF_MAXFN){ pthread_mutex_unlock(&uf_fn_mu); die("too many distinct label references (>4096)"); }
    f=&uf_fns[uf_nfn++]; f->addr=a; f->ar=ar; f->nm=nm;
  }
  pthread_mutex_unlock(&uf_fn_mu);
  Cell c; c.tag=T_FN; c.i=(int64_t)f; pushc(cx,c); return c;
}
static void pushfn(Ctx*cx, const void* a, int ar, const char* nm){ (void)uf_mkfn(cx,a,ar,nm); }
static UfFn* uf_fn(Cell c){
  if(c.tag!=T_FN) die("expected a fn (a label reference) on the stack");
  return (UfFn*)c.i;
}
static const void* uf_fn_addr(Cell c){ return uf_fn(c)->addr; }
/* invoke a fn cell with the uf_call_addr frame contract; the declared
   arity is checked against what the caller provides (the static arity pass
   already covers name-resolved sites — this is the dynamic backstop) */
static void uf_call_fn(Ctx*cx, Cell c, long frame, long entry_pc, long nargs){
  UfFn* f = uf_fn(c);
  if(nargs < f->ar){
    char _b[192]; snprintf(_b,sizeof(_b),"label '%s' declares %d parameter(s) but the callback provides only %ld value(s) — provide all arguments or declare fewer bindings", f->nm, f->ar, nargs);
    die(_b);
  }
  uf_call_addr(cx, f->addr, frame, entry_pc, nargs);
}

/* ---- error containment (try/retry): die unwinds to the nearest setjmp
   checkpoint; with no checkpoint die is fatal, as before ---- */
typedef struct UfTry { jmp_buf jb; struct UfTry* prev; long sp; long csp; long local_base; long local_fsp; } UfTry;
static _Thread_local UfTry* uf_try_top = 0;
/* The message of the error a contained run died with, per thread: die
   stores it before it unwinds, and a host that runs code through
   uf_try_once reads it after a failure (SPEC "Extensions"). */
static _Thread_local char uf_die_msg[512];
static _Thread_local void* uf_cur_task; /* WeaveTask* for debug counters */
static _Thread_local Ctx* uf_current_ctx = 0;
static int uf_debug_mode = 0;
static const char** uf_labnames; static long uf_labnames_n;
static const char*** uf_ln_tab; static long* uf_ln_cnt;
static const char** uf_vnames;
/* error-site table (always on): one entry per instruction, published by the
   generated code before the run loop. die() and the dbg op format the
   current site as "L<line> [label]" (or "<file>.n:L<line> [label]" in a
   multi-TU program). */
typedef struct { const char* lab; int file; unsigned line; } UfSite;
static const UfSite* uf_sites = 0; static long uf_nsites = 0;
static const char* const* uf_files = 0; static long uf_nfiles = 0;
/* Build the site head for cx into buf: "<stem>:L<line> [label]" /
   "L<line> [label]"; empty when the site is unknown. */
static void uf_site(char*buf,size_t n,Ctx*cx){
  buf[0]=0;
  if(!cx||!uf_sites||(unsigned long)cx->site>=(unsigned long)uf_nsites)return;
  UfSite s=uf_sites[cx->site];
  if(!s.line)return;
  char lab[160];
  snprintf(lab,sizeof(lab),s.lab?" [%s]":"",s.lab);
  if(uf_nfiles>1&&s.file>=0&&s.file<uf_nfiles)
    snprintf(buf,n,"%s:L%u%s",uf_files[s.file],(unsigned)s.line,lab);
  else
    snprintf(buf,n,"L%u%s",(unsigned)s.line,lab);
}
/* Forward declarations for crash dump functions */
static Ctx* uf_ctxs[512]; static _Atomic int uf_nctxs; /* tentative defs; the real objects are defined with the GC section below */
static int uf_is_str(Cell c);
static const char* uf_sptr(Cell c);
static inline double uf_fbits(int64_t i);
static inline double uf_f(Cell c);
static Cell** uf_var_roots; static long uf_nvar_roots;

/* ---- crash dump (debug mode): call stacks, locals, shared vars, other threads ---- */
static void uf_dump_cell(Cell c){
  if(c.tag==T_FLOAT) fprintf(stderr,"%g",uf_f(c));
  else if(c.tag==T_BOOL) fprintf(stderr,c.i?"true":"false");
  else if(c.tag==T_FN){ UfFn*f=uf_fn(c); fprintf(stderr,"<fn %s/%d>",f->nm,f->ar); }
  else if(c.tag==T_PTR && !c.i) fprintf(stderr,"null");
  else if(c.tag==T_PTR && c.i && uf_is_str(c)) { const char*s=uf_sptr(c); fprintf(stderr,"\"%s\"",s?s:"<null>"); }
  else if(c.tag==T_PTR && c.i) fprintf(stderr,"<ptr %p>",(void*)c.i);
  else fprintf(stderr,"%lld",(long long)c.i);
}

static void uf_crash_dump(Ctx*cx){
  fprintf(stderr,"\n--- nk crash dump ---\n");
  fprintf(stderr,"  call stack:\n");
  for(long i=cx->call_csp-1;i>=0;i--){
    long pc=cx->call_pcs[i];
    const char* nm = (pc>=0&&pc<uf_labnames_n)?uf_labnames[pc]:0;
    fprintf(stderr,"    #%ld  %s (pc=%ld)\n", cx->call_csp-1-i, nm?nm:"<unknown>", pc);
  }
  fprintf(stderr,"  locals:\n");
  for(long i=cx->call_csp-1;i>=0;i--){
    long pc=cx->call_pcs[i];
    /* local_frames has one extra entry (the nk_run entry frame) that
       has no corresponding call_pcs entry, so call_pcs[i] maps to
       local_frames[i+1] as the saved local_base before this frame's bump.
       The frame's actual locals start at saved_base + frame_size. */
    long fi = i+1;
    long fsize = (pc>=0&&pc<uf_labnames_n)?uf_ln_cnt[pc]:0;
    long base = (fi < cx->local_fsp) ? (cx->local_frames[fi] + fsize) : cx->local_base;
    long cnt = fsize;
    for(long s=0;s<cnt;s++){
      fprintf(stderr,"    #%ld %s = ", cx->call_csp-1-i, uf_ln_tab[pc][s]);
      uf_dump_cell(cx->locals[base+s]);
      fprintf(stderr,"\n");
    }
  }
  fprintf(stderr,"  shared:\n");
  for(long i=0;i<uf_nvar_roots;i++){
    fprintf(stderr,"    %s = ", uf_vnames?uf_vnames[i]:"<?>");
    uf_dump_cell(*uf_var_roots[i]);
    fprintf(stderr,"\n");
  }
  /* other live threads (Go all-goroutine-style): snapshot each worker's
     call stack. Best effort — the workers run concurrently and their stacks
     are read without their locks, so a frame can look stale or torn. */
  int nctx=atomic_load_explicit(&uf_nctxs,memory_order_relaxed);
  int nthreads=0;
  for(int k=0;k<nctx;k++){ Ctx* c=uf_ctxs[k]; if(c&&c!=cx)nthreads++; }
  if(nthreads){
    fprintf(stderr,"  other threads (best effort):\n");
    for(int k=0;k<nctx;k++){
      Ctx* c=uf_ctxs[k];
      if(!c||c==cx)continue;
      if(c->call_csp<=0){ fprintf(stderr,"  thread #%d: (no call frames)\n",k); continue; }
      fprintf(stderr,"  thread #%d:\n",k);
      for(long i=c->call_csp-1;i>=0;i--){
        long pc=c->call_pcs[i];
        const char* nm=(pc<0)?"(body entry)":((pc>=0&&pc<uf_labnames_n)?uf_labnames[pc]:0);
        fprintf(stderr,"    #%ld  %s (pc=%ld)\n", c->call_csp-1-i, nm?nm:"<unknown>", pc);
      }
    }
  }
  fprintf(stderr,"--- end crash dump ---\n\n");
}

static _Noreturn void die(const char*m){
  if(uf_try_top){ snprintf(uf_die_msg,sizeof(uf_die_msg),"%s",m); UfTry*t=uf_try_top; longjmp(t->jb,1); }
  if(uf_debug_mode && uf_current_ctx) uf_crash_dump(uf_current_ctx);
  char sh[320];
  uf_site(sh,sizeof(sh),uf_current_ctx);
  if(sh[0])fprintf(stderr,"nk: %s %s\n",sh,m);
  else fprintf(stderr,"nk: %s\n",m);
  exit(1);
}
/* The message die stored for the last contained failure on this thread
   ("" when the last contained run succeeded). */
static const char* uf_die_last(void){ return uf_die_msg; }

/* ---- profiling / coverage (baked in with --profile / --coverage) ----
   uf_prof_init(n, mode): n = instruction count (array size), mode bit 1 =
   profile table, bit 2 = coverage table. uf_prof_t(i) ticks cost center i
   (a label body head); relaxed atomics so spawned threads share the same
   counters. Per-thread `last` timestamps keep deltas honest when workers
   interleave on the same label. The report at main exit therefore reflects
   workers only as far as they had run. */
static int uf_prof_on = 0, uf_prof_mode = 0;
static long uf_profn = 0;
static _Atomic long* uf_prof_cnt;
static _Atomic long long* uf_prof_ns;
static __thread long long* uf_prof_last;
static void uf_prof_init(long n, int mode){
  if(!mode)return;
  uf_profn=n; uf_prof_mode=mode;
  uf_prof_cnt=calloc((size_t)n,sizeof(long));
  uf_prof_ns=calloc((size_t)n,sizeof(long long));
  uf_prof_on=1;
}
static void uf_prof_t(int i){
  if(!uf_prof_on)return;
  long long* lp=uf_prof_last;
  if(!lp){ lp=(long long*)calloc((size_t)uf_profn,2*sizeof(long long)); memset(lp,0xff,(size_t)uf_profn*sizeof(long long)); uf_prof_last=lp; }
  struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts);
  long long now=(long long)ts.tv_sec*1000000000LL+(long long)ts.tv_nsec;
  long long l=lp[i];
  if(l>=0){
    long long d=now-l; if(d<0)d=0;
    atomic_fetch_add_explicit(&uf_prof_ns[i],d,memory_order_relaxed);
  }
  lp[i]=now;
  atomic_fetch_add_explicit(&uf_prof_cnt[i],1,memory_order_relaxed);
}
static int uf_prof_cmp(const void*a, const void*b){
  long long na=atomic_load_explicit(&uf_prof_ns[*(const long*)a],memory_order_relaxed);
  long long nb=atomic_load_explicit(&uf_prof_ns[*(const long*)b],memory_order_relaxed);
  return (nb>na)-(nb<na);
}
static void uf_prof_report(const long* lbls, const char* const* labs, const unsigned* lines, long nl){
  if(!uf_prof_on)return;
  if(uf_prof_mode&1){
    long* idx=(long*)malloc((size_t)nl*sizeof(long));
    long long tns=0;
    for(long i=0;i<nl;i++){ idx[i]=lbls[i]; tns+=atomic_load_explicit(&uf_prof_ns[lbls[i]],memory_order_relaxed); }
    qsort(idx,(size_t)nl,sizeof(long),uf_prof_cmp);
    fprintf(stderr,"--- nk profile ---\n");
    fprintf(stderr,"%-12s %5s %7s %13s %5s\n","label","line","calls","ns","%");
    for(long i=0;i<nl;i++){
      long pc=idx[i];
      long r=0; while(r<nl&&lbls[r]!=pc)r++; /* row in the name/line tables */
      long c=atomic_load_explicit(&uf_prof_cnt[pc],memory_order_relaxed);
      long long ns=atomic_load_explicit(&uf_prof_ns[pc],memory_order_relaxed);
      double pct=tns?100.0*(double)ns/(double)tns:0.0;
      fprintf(stderr,"%-12s %5u %7ld %13lld %5.1f\n",labs[r],lines[r],c,ns,pct);
    }
    fprintf(stderr,"%-12s %5s %7s %13lld %5.1f\n","total","","",tns,tns?100.0:0.0);
    free(idx);
  }
  if(uf_prof_mode&2){
    long unc=0;
    for(long i=0;i<nl;i++) if(!atomic_load_explicit(&uf_prof_cnt[lbls[i]],memory_order_relaxed))unc++;
    fprintf(stderr,"--- nk coverage ---\n");
    fprintf(stderr,"%-12s %5s %5s\n","label","line","hits");
    for(long i=0;i<nl;i++)
      fprintf(stderr,"%-12s %5u %5ld\n",labs[i],lines[i],(long)atomic_load_explicit(&uf_prof_cnt[lbls[i]],memory_order_relaxed));
    fprintf(stderr,"%ld of %ld labels uncovered\n",unc,nl);
  }
}

