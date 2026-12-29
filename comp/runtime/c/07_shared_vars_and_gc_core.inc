/* ================= v14 shared variables =================
   Plain-name vars resolved shared by the compile-time scope pass are stored
   as SEQLOCKED Cells: every read is a consistent snapshot, every write is
   atomic, and `x++`/`x+=` compile to a writer-locked read-modify-write.
   Portable by construction: only C11 <stdatomic.h> atomics — no platform
   intrinsics, no torn 16-byte Cells, works anywhere the runtime already
   compiles (same dependency set as the GC's atomics).
   Memory model: writer lock acquire/release; reader retries on odd/changed
   sequence. Cross-thread visibility is sequentially consistent enough for
   the "transparent shared state" contract; racing RMWs serialize on the
   writer lock, so x+= under concurrency loses no updates. */
typedef struct UFShVar { _Atomic uint64_t seq; Cell v; } UFShVar;
static double uf_f(Cell c);
static Cell uf_mkf(double v);
static Cell uf_mki(int64_t v);
static Cell uf_sh_get(UFShVar*s){
  uint64_t a,b; Cell c;
  do{
    a=atomic_load_explicit(&s->seq,memory_order_acquire);
    if(a&1ULL) continue;                 /* writer in flight */
    c=s->v;                              /* may tear — validated below */
    b=atomic_load_explicit(&s->seq,memory_order_acquire);
  }while(a!=b);
  return c;
}
static void uf_sh_set(UFShVar*s,Cell c){
  uint64_t exp=atomic_load_explicit(&s->seq,memory_order_relaxed);
  for(;;){
    if(exp&1ULL){ exp=atomic_load_explicit(&s->seq,memory_order_relaxed); continue; }
    if(atomic_compare_exchange_weak_explicit(&s->seq,&exp,exp+1,memory_order_acq_rel,memory_order_acquire)) break;
  }
  s->v=c;
  atomic_store_explicit(&s->seq,exp+2,memory_order_release);
}
/* atomic read-modify-write: v = f(v, delta) under the writer lock;
   numeric add for int/float cells, falls back to overwrite for others */
static Cell uf_sh_add(UFShVar*s,Cell d){
  uint64_t exp=atomic_load_explicit(&s->seq,memory_order_relaxed);
  for(;;){
    if(exp&1ULL){ exp=atomic_load_explicit(&s->seq,memory_order_relaxed); continue; }
    if(atomic_compare_exchange_weak_explicit(&s->seq,&exp,exp+1,memory_order_acq_rel,memory_order_acquire)) break;
  }
  Cell c=s->v, r;
  if(c.tag==1||d.tag==1) r=uf_mkf(uf_f(c)+uf_f(d));
  else r=uf_mki(c.i+d.i);
  s->v=r;
  atomic_store_explicit(&s->seq,exp+2,memory_order_release);
  return r;
}
static Cell uf_sh_add1(UFShVar*s){ Cell d; d.tag=0; d.i=1; return uf_sh_add(s,d); }
/* GC roots for shared vars: snapshot each consistently (collect runs at a
   safepoint; concurrent writers are mid-seqlock and retry until even) */
static UFShVar* uf_shvars_tbl[1024]; static long uf_nshvars;
static void uf_gc_setshared(UFShVar** t, long n){ for(long i=0;i<n&&i<1024;i++) uf_shvars_tbl[i]=t[i]; uf_nshvars=n; }
/* tmp roots for builder ops (in-progress containers while they grow).
   v13.2: PER-THREAD stacks. The old shared counter broke two ways under
   weave workers: (a) a thread's publish window (counter bumped before the
   slot write) let a concurrent collect miss a just-protected operand and
   sweep it mid-loop; (b) cross-thread unprotects popped OTHER threads'
   entries (LIFO only holds per-thread). Each thread now owns a fixed slot
   array published with release stores; collectors acquire-load the count.
   Slots are zeroed on pop so a concurrent marker never marks stale values. */
#define UF_MAXTMP 1024
typedef struct UF_TR { struct UF_TR* next; void*** slots; _Atomic int n; } UF_TR;
static UF_TR* uf_trs; static pthread_mutex_t uf_tr_mu = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local UF_TR* uf_tr_mine;
static pthread_key_t uf_tr_key; static pthread_once_t uf_tr_key_once=PTHREAD_ONCE_INIT;
static void uf_tr_destroy(void* arg){
  UF_TR* t=(UF_TR*)arg;
  pthread_mutex_lock(&uf_tr_mu);
  UF_TR** pp=&uf_trs;
  while(*pp && *pp!=t) pp=&(*pp)->next;
  if(*pp) *pp=t->next;
  pthread_mutex_unlock(&uf_tr_mu);
  free(t->slots); free(t);
}
static void uf_tr_make_key(void){
  if(pthread_key_create(&uf_tr_key,uf_tr_destroy)) die("GC: thread key");
}
static void uf_tr_init(void){
  if(uf_tr_mine) return;
  pthread_once(&uf_tr_key_once,uf_tr_make_key);
  UF_TR* t=(UF_TR*)calloc(1,sizeof(UF_TR)); if(!t) die("out of memory");
  t->slots=(void***)calloc(UF_MAXTMP,sizeof(void**)); if(!t->slots) die("out of memory");
  if(pthread_setspecific(uf_tr_key,t)) die("GC: thread key value");
  pthread_mutex_lock(&uf_tr_mu); t->next=uf_trs; uf_trs=t; pthread_mutex_unlock(&uf_tr_mu);
  uf_tr_mine=t;
}
#define UF_PROTECT(pp) do{ uf_tr_init(); UF_TR* _t=uf_tr_mine; int _i=atomic_load_explicit(&_t->n,memory_order_relaxed); \
  if(_i<UF_MAXTMP){ _t->slots[_i]=(void**)(pp); atomic_store_explicit(&_t->n,_i+1,memory_order_release); } }while(0)
#define UF_UNPROTECT() do{ UF_TR* _t=uf_tr_mine; if(_t){ int _i=atomic_load_explicit(&_t->n,memory_order_relaxed); \
  if(_i>0){ atomic_store_explicit(&_t->n,_i-1,memory_order_release); _t->slots[_i-1]=0; } } }while(0)
/* ---- GC mark: per-tag reachability ---- */
static void uf_mark_cell(Cell c);
static void uf_mark_obj(Hdr* h);
static void uf_mark_ptr(void* p){
  Hdr* h = uf_gc_find(p);
  if(h) uf_mark_obj(h);
}
static void uf_mark_cell(Cell c){ if(c.tag==T_PTR && c.i) uf_mark_ptr((void*)c.i); }
static void uf_mark_obj(Hdr* h){
  if(h->gc_flags & GCF_MARK) return;
  h->gc_flags |= GCF_MARK;
  if(h->gc_parent) uf_mark_ptr(h->gc_parent);
  switch(h->tag){
    case HT_DYN: { Dyn* d=(Dyn*)h; for(uint64_t i=0;i<d->len;i++) uf_mark_cell(d->data[i]); break; }
    case HT_MAP: { Map* m=(Map*)h; for(uint64_t i=0;i<m->cap;i++) if(m->st[i]==1){ uf_mark_cell(m->keys[i]); uf_mark_cell(m->vals[i]); } break; }
    case HT_SET: { Map* m=(Map*)h; for(uint64_t i=0;i<m->cap;i++) if(m->st[i]==1) uf_mark_cell(m->keys[i]); break; }
    case HT_RING: { Ring* r=(Ring*)h; for(uint64_t j=0;j<r->len;j++) uf_mark_cell(r->buf[(r->head+j)%r->cap]); break; }
    case HT_OBJ: { uint64_t n=h->esz/sizeof(Cell); Cell* f=(Cell*)h->data; for(uint64_t i=0;i<n;i++) uf_mark_cell(f[i]); break; }
    case HT_ITER: { Iter* it=(Iter*)h; uf_mark_cell(it->src); uf_mark_cell(it->f); uf_mark_cell(it->g); break; }
    default: break; /* arr/tensor/str/bitmap/bloom/atom/buf: leaf bytes */
  }
}
struct WeaveJobS; static struct WeaveJobS* uf_active_job;
static void uf_weave_mark(struct WeaveJobS* j);
static void uf_gc_free_obj(Hdr* h){
  atomic_fetch_sub(&uf_gc_live, h->sz);
  /* v15: large ARR/TENSOR blocks are whole-block mmap'd (aligned VMA gets
     real THP; malloc's offset mmap does not) — munmap instead of free */
  if((h->gc_flags&GCF_MMAP)&&(h->tag==HT_TENSOR||h->tag==HT_ARR)){
    munmap(h,sizeof(Hdr)+(size_t)h->len*(size_t)h->esz); return;
  }
  switch(h->tag){
    case HT_DYN: { free(((Dyn*)h)->data); break; }
    case HT_MAP: case HT_SET: { Map* m=(Map*)h; free(m->keys); free(m->vals); free(m->st); break; }
    case HT_RING: { Ring* r=(Ring*)h; pthread_mutex_destroy(&r->mu); pthread_cond_destroy(&r->notfull); pthread_cond_destroy(&r->notempty); free(r->buf); break; }
    case HT_STR: { Str* s=(Str*)h; if(s->mlen) munmap((void*)s->mdata,(size_t)s->mlen); else if(s->gc_parent==(void*)1) free((void*)s->mdata); break; }
    default: break;
  }
  free(h);
}
/* ---- GC collect: mark roots, sweep, rebuild the address set ---- */
static void uf_gc_collect(void){
  pthread_mutex_lock(&uf_gc_mu);
  if(uf_gc_workers){ pthread_mutex_unlock(&uf_gc_mu); return; }
  atomic_fetch_add(&uf_gc_collections,1);
  uf_gc_marking=1;
  uint64_t start_seq = uf_gc_seq;
  /* mark all roots */
  for(long i=0;i<uf_nvar_roots;i++) uf_mark_cell(*uf_var_roots[i]);
  for(long i=0;i<uf_nshvars;i++) uf_mark_cell(uf_sh_get(uf_shvars_tbl[i]));
  int nc = uf_nctxs;
  for(int i=0;i<nc;i++){ Ctx* c=uf_ctxs[i]; for(long s=0;s<c->sp;s++) uf_mark_cell(c->ds[s]);
    /* v13.2: mark the full locals array, not just [0,local_base). local_base
       is the START of the innermost frame, so the old scan skipped every live
       local of the running frame (invisible only because runners pinned
       --gc-threshold above total allocation). Slots above the live frames
       hold stale Cells; marking them is safe (freed objects are absent from
       uf_gc_set) and only over-retains until the slot is reused. */
    for(long s=0;s<c->local_cap;s++) uf_mark_cell(c->locals[s]);
  }
  pthread_mutex_lock(&uf_tr_mu);
  for(UF_TR* t=uf_trs;t;t=t->next){
    int nt=atomic_load_explicit(&t->n,memory_order_acquire); if(nt>UF_MAXTMP)nt=UF_MAXTMP;
    for(int i=0;i<nt;i++){ void** pp=t->slots[i]; if(pp&&*pp) uf_mark_ptr(*pp); }
  }
  pthread_mutex_unlock(&uf_tr_mu);
  if(uf_active_job) uf_weave_mark(uf_active_job);
  /* sweep gc_list: free unmarked, unpinned objects with seq < start_seq */
  void** pp = &uf_gc_list;
  while(*pp){
    Hdr* h=(Hdr*)*pp;
    if(!(h->gc_flags&GCF_PINNED) && !(h->gc_flags&GCF_MARK) && ((h->gc_flags>>GCF_SEQSHIFT) < start_seq)){
      *pp = h->gc_next; uf_gc_free_obj(h);
    } else {
      h->gc_flags &= ~(uint64_t)GCF_MARK; pp = &h->gc_next;
    }
  }
  /* rebuild hash set from live objects (eliminates tombstones from freed slots) */
  uf_gc_setlen = 0;
  if(uf_gc_set) memset(uf_gc_set, 0, uf_gc_setcap * sizeof(void*));
  { void* q = uf_gc_list;
    while(q){ uf_gc_set_insert(q); q = ((Hdr*)q)->gc_next; }
  }
  atomic_store(&uf_gc_bytes_since,0);
  /* invalidate find cache — freed objects may still be cached */
  uf_gc_cache[0]=uf_gc_cache[1]=uf_gc_cache[2]=uf_gc_cache[3]=0;
  uf_gc_marking=0;
  pthread_mutex_unlock(&uf_gc_mu);
}
/* v15: large GC blocks (tensor/array data) opt into THP — the kernel is in
   madvise mode, so without this every multi-hundred-MB region output faults
   at 4K granularity and the copy-back streams under TLB pressure. */
#ifdef __linux__
#include <sys/mman.h>
static void uf_gc_thp(void* p, size_t sz){
  if(sz >= (size_t)2<<20) madvise(p, sz, MADV_HUGEPAGE);
}
#else
static void uf_gc_thp(void* p, size_t sz){ (void)p; (void)sz; }
#endif
/* ---- GC alloc paths: zeroed / no-zero / large mmap'd blocks + static literals ---- */
static void* uf_gc_alloc(size_t sz, int align){
  sz = sz ? sz : 1;
  if(uf_gc_on && atomic_load(&uf_gc_bytes_since) + sz > uf_gc_threshold) uf_gc_collect();
  void* p = NULL;
  if(align>0){ if(posix_memalign(&p,(size_t)align,sz))die("alloc failed"); }
  else { p=malloc(sz); }
  if(!p)die("out of memory");
  uf_gc_thp(p,sz);
  memset(p,0,sz);
  Hdr* h=(Hdr*)p;
  h->gc_flags = ((uint64_t)atomic_fetch_add(&uf_gc_seq,1))<<GCF_SEQSHIFT;
  h->sz = sz; atomic_fetch_add(&uf_gc_alloc_total,sz); atomic_fetch_add(&uf_gc_live,sz);
  atomic_fetch_add(&uf_gc_bytes_since,sz);
  if(atomic_load(&uf_gc_mt)){ pthread_mutex_lock(&uf_gc_mu); h->gc_next=uf_gc_list; uf_gc_list=p; uf_gc_set_insert_fast(p); pthread_mutex_unlock(&uf_gc_mu); }
  else { h->gc_next=uf_gc_list; uf_gc_list=p; uf_gc_set_insert_fast(p); }
  return p;
}
/* v13.2: allocation whose data region the caller fully overwrites (e.g.
   elementwise tensor results). Skips the whole-block memset — for a 16MB
   tensor result that halves write traffic and the faults it causes. The
   Hdr itself is still zeroed (gc_parent etc.). */
static void* uf_gc_alloc_nz(size_t sz, int align){
  sz = sz ? sz : 1;
  if(uf_gc_on && atomic_load(&uf_gc_bytes_since) + sz > uf_gc_threshold) uf_gc_collect();
  void* p = NULL;
  if(align>0){ if(posix_memalign(&p,(size_t)align,sz))die("alloc failed"); }
  else { p=malloc(sz); }
  if(!p)die("out of memory");
  uf_gc_thp(p,sz);
  memset(p,0,sizeof(Hdr));
  Hdr* h=(Hdr*)p;
  h->gc_flags = ((uint64_t)atomic_fetch_add(&uf_gc_seq,1))<<GCF_SEQSHIFT;
  h->sz = sz; atomic_fetch_add(&uf_gc_alloc_total,sz); atomic_fetch_add(&uf_gc_live,sz);
  atomic_fetch_add(&uf_gc_bytes_since,sz);
  if(atomic_load(&uf_gc_mt)){ pthread_mutex_lock(&uf_gc_mu); h->gc_next=uf_gc_list; uf_gc_list=p; uf_gc_set_insert_fast(p); pthread_mutex_unlock(&uf_gc_mu); }
  else { h->gc_next=uf_gc_list; uf_gc_list=p; uf_gc_set_insert_fast(p); }
  return p;
}
/* v15: allocate the block for a large tensor/array result. >=2MB blocks use
   a fresh page-aligned mmap with MADV_HUGEPAGE — the aligned VMA is the
   case where madvise-mode THP actually delivers 2MB pages, removing the
   4K fault storm on region copy-outs. Small blocks stay on malloc. The
   caller MUST set tag/len/esz/ety (arr semantics) and not realloc. */
static void* uf_gc_arr_block_t(size_t nb, uint64_t tag){
  size_t sz=sizeof(Hdr)+nb;
  if(uf_gc_on && atomic_load(&uf_gc_bytes_since) + sz > uf_gc_threshold) uf_gc_collect();
  /* NULL unless the mmap below succeeds: every other path must fall through
     to malloc. (Left uninitialized, `if(!p)` below read a stale stack slot —
     a non-null leftover made the allocator write the header into whatever
     block that pointer used to name. Hidden by the generated-code `-w`.) */
  void* p=NULL;
  int mapped=0;
  /* only tags whose byte size reconstructs as len*esz (see free path);
     HT_MAT's esz is a row count, so it stays on malloc */
  if(sz>=(size_t)2<<20&&(tag==HT_TENSOR||tag==HT_ARR)){
    p=mmap(NULL,sz,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(p!=MAP_FAILED){
#ifdef MADV_HUGEPAGE
      madvise(p,sz,MADV_HUGEPAGE);
#endif
      mapped=1;
    }
    else p=NULL;
  }
  if(!p){ p=malloc(sz); if(!p)die("out of memory"); }
  memset(p,0,sizeof(Hdr));
  Hdr* h=(Hdr*)p;
  h->gc_flags = ((uint64_t)atomic_fetch_add(&uf_gc_seq,1))<<GCF_SEQSHIFT;
  if(mapped) h->gc_flags|=GCF_MMAP;
  h->sz = sz; atomic_fetch_add(&uf_gc_alloc_total,sz); atomic_fetch_add(&uf_gc_live,sz);
  atomic_fetch_add(&uf_gc_bytes_since,sz);
  if(atomic_load(&uf_gc_mt)){ pthread_mutex_lock(&uf_gc_mu); h->gc_next=uf_gc_list; uf_gc_list=p; uf_gc_set_insert_fast(p); pthread_mutex_unlock(&uf_gc_mu); }
  else { h->gc_next=uf_gc_list; uf_gc_list=p; uf_gc_set_insert_fast(p); }
  return p;
}
/* register a static object (string literal): linked, pinned, never swept */
static void uf_gc_register_static(void* p){
  pthread_mutex_lock(&uf_gc_mu);
  Hdr* h=(Hdr*)p; h->gc_next=uf_gc_list; uf_gc_list=p;
  h->gc_flags = GCF_PINNED;
  uf_gc_set_insert(p);
  pthread_mutex_unlock(&uf_gc_mu);
}
static void uf_init_lits(void** lits, long n){ for(long i=0;i<n;i++) uf_gc_register_static(lits[i]); }
static void uf_gc_init(void){
  const char* e=getenv("NK_GC_THRESHOLD");
  if(e&&*e){ uint64_t v=strtoull(e,0,0); if(v) uf_gc_threshold=v; }
  (void)UF_MAXTMP;
  ctx_register(&main_cx_store);
}
static void op_gc(Ctx*cx){ (void)cx; uf_gc_collect(); }

