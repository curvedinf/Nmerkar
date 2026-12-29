/* ================= garbage collector: malloc-based mark-sweep with hash set.
   Every allocation goes through malloc + linked list + address hash set.
   In single-threaded mode (default) no mutex is needed; when threads are
   spawned uf_gc_mt is set to 1 and the mutex is taken on the alloc path. */
static void* uf_gc_list; /* linked list of all allocations */
static _Atomic uint64_t uf_gc_seq = 1;
static _Atomic int uf_gc_mt = 0; /* set to 1 when threads are spawned */
static _Atomic uint64_t uf_gc_bytes_since;
static uint64_t uf_gc_threshold = 1<<20;
static _Atomic uint64_t uf_gc_live = 0, uf_gc_alloc_total = 0, uf_gc_collections = 0;
static int uf_gc_on = 1;
static pthread_mutex_t uf_gc_mu = PTHREAD_MUTEX_INITIALIZER;
/* The collector cannot scan another thread's mutable Ctx or its C locals.
   Hold off collections from before a worker is launched until after it exits. */
static int uf_gc_workers; /* guarded by uf_gc_mu */
static void uf_gc_worker_enter(void){
  atomic_store(&uf_gc_mt,1);
  pthread_mutex_lock(&uf_gc_mu); uf_gc_workers++; pthread_mutex_unlock(&uf_gc_mu);
}
static void uf_gc_worker_leave(void){
  pthread_mutex_lock(&uf_gc_mu); uf_gc_workers--; pthread_mutex_unlock(&uf_gc_mu);
}
/* address hash set for all allocated objects */
static void** uf_gc_set; static uint64_t uf_gc_setcap, uf_gc_setlen;
/* context registry: every Ctx's data stack is a precise root set */
#define UF_MAXCTX 512
static Ctx* uf_ctxs[UF_MAXCTX]; static _Atomic int uf_nctxs;
static void uf_gc_set_insert(void* p);
static void uf_gc_set_grow(void){
  uint64_t oc=uf_gc_setcap; void** os=uf_gc_set;
  uf_gc_setcap = oc? oc*2 : 256; uf_gc_setlen = 0;
  uf_gc_set = (void**)calloc(uf_gc_setcap, sizeof(void*)); if(!uf_gc_set)die("out of memory");
  for(uint64_t i=0;i<oc;i++) if(os[i]&&os[i]!=(void*)1) uf_gc_set_insert(os[i]);
  free(os);
}
/* fast inline hash for pointer → set slot */
static inline uint64_t uf_gc_hash(void* p){
  return (((uint64_t)p >> 4) * 11400714819323198485ULL >> 32) % uf_gc_setcap;
}
static void uf_gc_set_insert(void* p){
  if((uf_gc_setlen+1)*10 >= uf_gc_setcap*7) uf_gc_set_grow();
  uint64_t i = uf_gc_hash(p);
  while(uf_gc_set[i] && uf_gc_set[i]!=p) i=(i+1)%uf_gc_setcap;
  if(!uf_gc_set[i]){ uf_gc_set[i]=p; uf_gc_setlen++; }
}
/* fast-path insert for uf_gc_alloc: check load factor, then direct slot write */
static void uf_gc_set_insert_fast(void* p){
  if((uf_gc_setlen+1)*10 >= uf_gc_setcap*7) uf_gc_set_grow();
  uint64_t i = uf_gc_hash(p);
  if(__builtin_expect(!uf_gc_set[i],1)){ uf_gc_set[i]=p; uf_gc_setlen++; return; }
  if(uf_gc_set[i]==p) return;
  while(uf_gc_set[i] && uf_gc_set[i]!=p) i=(i+1)%uf_gc_setcap;
  if(!uf_gc_set[i]){ uf_gc_set[i]=p; uf_gc_setlen++; }
}
static Ctx main_cx_store; /* fwd: defined fully below */
/* uf_gc_find inline cache: 4-entry LRU of recently validated pointers.
   Hot loops access the same 1-3 dict handles millions of times;
   the cache eliminates the hash+probe for these repeat lookups. */
static _Thread_local void* uf_gc_cache[4] = {0,0,0,0};
static _Thread_local int uf_gc_marking;
static inline Hdr* uf_gc_find(void* p){
  if(!p || p==(void*)1) return 0;
  /* inline cache: check 4 recently-seen pointers */
  if(p==uf_gc_cache[0]||p==uf_gc_cache[1]||p==uf_gc_cache[2]||p==uf_gc_cache[3]) return (Hdr*)p;
  /* Concurrent allocations may grow and replace uf_gc_set. Cache misses
     must not inspect it while another thread is changing it. Marking already
     owns uf_gc_mu, so it uses the unlocked lookup. */
  int locked=atomic_load(&uf_gc_mt) && !uf_gc_marking;
  if(locked) pthread_mutex_lock(&uf_gc_mu);
  if(!uf_gc_setcap){ if(locked) pthread_mutex_unlock(&uf_gc_mu); return 0; }
  uint64_t i = ((uint64_t)p >> 4) * 11400714819323198485ULL >> 32; i %= uf_gc_setcap;
  while(uf_gc_set[i]){ if(uf_gc_set[i]==p){
    /* cache miss → insert: shift down, put new entry at slot 0 */
    uf_gc_cache[3]=uf_gc_cache[2]; uf_gc_cache[2]=uf_gc_cache[1]; uf_gc_cache[1]=uf_gc_cache[0]; uf_gc_cache[0]=p;
    if(locked) pthread_mutex_unlock(&uf_gc_mu);
    return (Hdr*)p;
  } i=(i+1)%uf_gc_setcap; }
  if(locked) pthread_mutex_unlock(&uf_gc_mu);
  return 0;
}
/* context registry: every Ctx's data stack is a precise root set */
static void ctx_register(Ctx*c){ pthread_mutex_lock(&uf_gc_mu); int i=uf_nctxs; if(i<UF_MAXCTX){ uf_ctxs[i]=c; uf_nctxs=i+1; } pthread_mutex_unlock(&uf_gc_mu); }
static void ctx_unregister(Ctx*c){ pthread_mutex_lock(&uf_gc_mu); for(int i=0;i<uf_nctxs;i++) if(uf_ctxs[i]==c){ uf_ctxs[i]=uf_ctxs[uf_nctxs-1]; uf_nctxs--; break; } pthread_mutex_unlock(&uf_gc_mu); }
/* variable roots, registered by generated code */
static void uf_gc_setroots(Cell** r, long n){ uf_var_roots=r; uf_nvar_roots=n; }

