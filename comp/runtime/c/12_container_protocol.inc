/* ================= uniform container protocol ================= */
/* ---- dict: open-addressing hash map (FNV keys, tombstone deletes) ---- */
/* FNV-1a step with the project offset basis 1469598103934665603 (not the standard
   14695981039346656037): shared with parse::fnv64 and the JS runtime; it fixes
   dict slot order and method-table hashes — do not "correct" it. */
static uint64_t uf_fnv(const void*p,size_t n){ const unsigned char*s=(const unsigned char*)p; uint64_t h=1469598103934665603ULL; for(size_t i=0;i<n;i++){ h^=s[i]; h*=1099511628211ULL; } return h; }
static uint64_t map_hash(Cell k){
  if(k.tag==T_INT) return (uint64_t)k.i; /* identity — dense 0..n-1 keys (bfs) */
  if(k.tag==T_PTR&&k.i){ Hdr*h=uf_gc_find((void*)k.i); if(h){ if(h->tag==HT_STR)return uf_fnv(uf_sbytes((Str*)h),h->len); return uf_fnv(&k.i,8); } return uf_fnv((void*)k.i,strlen((char*)k.i)); }
  return uf_fnv(&k.i,8);
}
static int map_keyeq(Cell a,Cell b){
  if(a.tag!=b.tag)return 0;
  if(a.tag==T_INT&&b.tag==T_INT) return a.i==b.i;
  if(a.tag==T_PTR&&b.tag==T_PTR&&a.i&&b.i){
    Hdr*ha=uf_gc_find((void*)a.i); Hdr*hb=uf_gc_find((void*)b.i);
    if(ha&&hb){ if(ha->tag==HT_STR&&hb->tag==HT_STR){ if(ha->len!=hb->len)return 0; return memcmp(uf_sbytes((Str*)ha),uf_sbytes((Str*)hb),ha->len)==0; } return a.i==b.i; }
    if((ha&&ha->tag==HT_STR)||(hb&&hb->tag==HT_STR)) return strcmp(uf_sptr(a),uf_sptr(b))==0;
    return strcmp((char*)a.i,(char*)b.i)==0;
  }
  return a.i==b.i;
}
static void map_put_raw(Map*m,Cell k,Cell v){
  uint64_t i=map_hash(k)%m->cap;
  for(;;){ if(m->st[i]!=1){ m->st[i]=1; m->keys[i]=k; m->vals[i]=v; m->len++; return; } if(map_keyeq(m->keys[i],k)){ m->vals[i]=v; return; } i=(i+1)%m->cap; }
}
static void map_grow(Map*m){
  uint64_t ncap=m->cap*4; Cell*ok=m->keys,*ov=m->vals; unsigned char*os=m->st; uint64_t ocap=m->cap;
  m->cap=ncap; m->keys=(Cell*)uf_alloc(ncap*sizeof(Cell),0); m->vals=(Cell*)uf_alloc(ncap*sizeof(Cell),0); m->st=(unsigned char*)calloc(ncap,1); m->len=0;
  for(uint64_t i=0;i<ocap;i++) if(os[i]==1) map_put_raw(m,ok[i],ov[i]);
  free(ok); free(ov); free(os);
}
static Map* uf_map_new(void){ Map*m=(Map*)uf_gc_alloc(sizeof(Map),0); m->tag=HT_MAP; m->len=0; m->cap=64; m->keys=(Cell*)uf_alloc(64*sizeof(Cell),0); m->vals=(Cell*)uf_alloc(64*sizeof(Cell),0); m->st=(unsigned char*)calloc(64,1); return m; }
static void map_put(Map*m,Cell k,Cell v){ if((m->len+1)*10>=m->cap*7) map_grow(m); map_put_raw(m,k,v); }
static inline int map_get(Map*m,Cell k,Cell*out){
  if(m->cap==0)return 0;
  uint64_t i=map_hash(k)%m->cap;
  for(;;){ if(m->st[i]==0)return 0; if(m->st[i]==1&&map_keyeq(m->keys[i],k)){ *out=m->vals[i]; return 1; } i=(i+1)%m->cap; }
}
static void map_del(Map*m,Cell k){
  if(m->cap==0)return;
  uint64_t i=map_hash(k)%m->cap;
  for(;;){ if(m->st[i]==0)return; if(m->st[i]==1&&map_keyeq(m->keys[i],k)){ m->st[i]=2; m->len--; return; } i=(i+1)%m->cap; }
}
/* ---- list: stable-handle cell vector (reference semantics) ---- */
static Dyn* uf_dyn_new(uint64_t cap){ if(!cap)cap=1; Dyn*d=(Dyn*)uf_gc_alloc(sizeof(Dyn),0); d->tag=HT_DYN; d->len=0; d->esz=sizeof(Cell); d->cap=cap; d->data=(Cell*)uf_alloc((size_t)cap*sizeof(Cell),0); return d; }
/* growth reallocs the external buffer; the handle (and every copy of it)
   stays valid — all names for the list see the append */
static Dyn* uf_dyn_push2(Dyn*d,Cell c){ if(d->len>=d->cap){ Cell* nd=(Cell*)realloc(d->data,(size_t)d->cap*2*sizeof(Cell)); if(!nd)die("out of memory"); d->data=nd; d->cap*=2; } d->data[d->len++]=c; return d; }
static void uf_dyn_push(Dyn**pd,Cell c){ *pd=uf_dyn_push2(*pd,c); }
static void uf_dyn_push_str(Dyn**pd,const char*s,size_t n){ Cell c=uf_str_new(s,n); uf_dyn_push(pd,c); }

static Hdr* uf_handle(Cell h,const char* op){
  if(h.tag!=T_PTR||!h.i)die("handle is null");
  /* Non-moving GC: the object's tag is the type. uf_gc_find was a
     use-after-free check that dominated dict/list GET in bfs (~1M map
     probes + ~2.5M list indexes). A stale pointer now dies on a bad
     tag instead of a set lookup. */
  Hdr*a=(Hdr*)(void*)h.i;
  switch(a->tag){
    case HT_ARR: case HT_TENSOR: case HT_DYN: case HT_MAP: case HT_STR:
    case HT_RING: case HT_ATOM: case HT_BUF: case HT_OBJ: case HT_BITMAP:
    case HT_BLOOM: case HT_ITER: case HT_SET: case HT_MAT:
      (void)op; return a;
    default: die("not a managed handle");
  }
}
/* GET: h k -> v */
static inline void op_get(Ctx*cx){
  Cell k=pop(cx),h=pop(cx); Hdr*a=uf_handle(h,"GET");
  switch(a->tag){
    case HT_MAP: { Map*m=(Map*)a; Cell v; if(!map_get(m,k,&v))die("GET: missing key"); pushc(cx,v); return; }
    case HT_DYN: {
      Dyn*d=(Dyn*)a;
      if(k.i<0||(uint64_t)k.i>=d->len)die("GET: index out of bounds");
      pushc(cx,d->data[k.i]); return;
    }
    case HT_ARR: case HT_TENSOR: case HT_MAT: pushc(cx,uf_cidx(h,k.i)); return;
    case HT_STR: { Str*s=(Str*)a; if(k.i<0||k.i>=(int64_t)s->len)die("GET: index out of bounds"); pushi(cx,(uint8_t)uf_sbytes(s)[k.i]); return; }
    case HT_OBJ: { int64_t o=uf_obj_off(a,k); if(o<0||(uint64_t)o>=a->esz)die("GET: no such field"); pushc(cx,*(Cell*)(a->data+o)); return; }
    default: die("GET: unsupported handle");
  }
}
/* v13 container literals: consume n cells from the ds and build a list/dict.
   The cells are popped after the Dyn/Map allocation, so they stay rooted on
   the ds for the whole build (no GC hazard). */
static Cell uf_list_build(Ctx*cx, int64_t n){
  if(n<0)die("negative list literal length");
  Dyn* d=uf_dyn_new(n?(uint64_t)n:1); UF_PROTECT(&d);
  for(int64_t i=n-1;i>=0;i--) d->data[i]=pop(cx);
  d->len=(uint64_t)n; UF_UNPROTECT(); return uf_mkp(d);
}
static Cell uf_dict_build(Ctx*cx, int64_t n){
  if(n<0||(n&1))die("dict literal: element count must be even");
  Dyn* pairs=uf_dyn_new(n?n:2); UF_PROTECT(&pairs);
  for(int64_t i=n-1;i>=0;i--) pairs->data[i]=pop(cx);
  pairs->len=(uint64_t)n;
  Map* m=uf_map_new(); UF_PROTECT(&m);
  for(int64_t i=0;i<n;i+=2) map_put(m,pairs->data[i],pairs->data[i+1]);
  UF_UNPROTECT(); UF_UNPROTECT(); return uf_mkp(m);
}
/* GETQ: h k -> v_or_0 (never dies on absence; null handle -> 0) */
static inline void op_getq(Ctx*cx){
  Cell k=pop(cx),h=pop(cx);
  if(h.tag!=T_PTR||!h.i){ pushi(cx,0); return; }
  Hdr*a=uf_gc_find((void*)h.i); if(!a)die("GETQ: not a managed handle");
  switch(a->tag){
    case HT_MAP: { Map*m=(Map*)a; Cell v; if(map_get(m,k,&v))pushc(cx,v); else pushi(cx,0); return; }
    case HT_DYN: case HT_ARR: case HT_TENSOR: case HT_MAT: if(k.i<0||(uint64_t)k.i>=a->len)pushi(cx,0); else pushc(cx,uf_cidx(h,k.i)); return;
    case HT_STR: { Str*s=(Str*)a; if(k.i<0||k.i>=(int64_t)s->len)pushi(cx,0); else pushi(cx,(uint8_t)uf_sbytes(s)[k.i]); return; }
    case HT_OBJ: { int64_t o=uf_obj_off(a,k); if(o<0||(uint64_t)o>=a->esz)pushi(cx,0); else pushc(cx,*(Cell*)(a->data+o)); return; }
    default: die("GETQ: unsupported handle");
  }
}
/* SET: h k v -> v (v12 pass-through) */
static inline void op_set(Ctx*cx){
  Cell v=pop(cx),k=pop(cx),h=pop(cx); Hdr*a=uf_handle(h,"SET");
  switch(a->tag){
    case HT_MAP: map_put((Map*)a,k,v); break;
    case HT_DYN: case HT_ARR: case HT_TENSOR: case HT_MAT: uf_cseti(h,k.i,v); break;
    case HT_STR: { Str*s=(Str*)a; if(s->mlen)die("SET: mmap string is read-only"); if(k.i<0||k.i>=(int64_t)s->len)die("SET: index out of bounds"); s->data[k.i]=(char)v.i; break; }
    case HT_OBJ: { int64_t o=uf_obj_off(a,k); if(o<0||(uint64_t)o>=a->esz)die("SET: no such field"); *(Cell*)(a->data+o)=v; break; }
    default: die("SET: unsupported handle");
  }
  pushc(cx,v);
}
/* VGET: handle idx -> value (direct typed array read, no handle validation)
   Bypasses uf_handle/uf_gc_find/tag-switch. Assumes caller knows the handle
   is a valid arr/tensor. Uses the element type (ety) to do the right read. */
static void op_vget(Ctx*cx){
  int64_t idx=pop(cx).i; Cell h=pop(cx);
  Hdr*a=(Hdr*)h.i;
  if(idx<0||(uint64_t)idx>=a->len)die("VGET: index out of bounds");
  char*dt=uf_data(a);
  if(a->ety==1)pushf(cx,((double*)dt)[idx]);
  else if(a->ety==T_BOOL)pushc(cx,uf_mkb(((uint8_t*)dt)[idx]));
  else if(a->ety==3)pushi(cx,(int64_t)((uint8_t*)dt)[idx]);
  else pushi(cx,((int64_t*)dt)[idx]);
}
/* VSET: handle idx value -> (direct typed array write, no handle validation) */
static void op_vset(Ctx*cx){
  Cell v=pop(cx); int64_t idx=pop(cx).i; Cell h=pop(cx);
  Hdr*a=(Hdr*)h.i;
  if(idx<0||(uint64_t)idx>=a->len)die("VSET: index out of bounds");
  char*dt=uf_data(a);
  if(a->ety==1)((double*)dt)[idx]=uf_f(v);
  else if(a->ety==T_BOOL)((uint8_t*)dt)[idx]=(uint8_t)uf_truthy(v);
  else if(a->ety==3)((uint8_t*)dt)[idx]=(uint8_t)v.i;
  else ((int64_t*)dt)[idx]=v.i;
}
/* DEL: h k -> (dict only) */
static void op_del(Ctx*cx){
  Cell k=pop(cx),h=pop(cx); Hdr*a=uf_handle(h,"DEL");
  if(a->tag!=HT_MAP)die("DEL: only dict supports del");
  map_del((Map*)a,k);
}
/* HAS: h k -> 0/1 (null handle -> 0) */
static void op_has(Ctx*cx){
  Cell k=pop(cx),h=pop(cx);
  if(h.tag!=T_PTR||!h.i){ pushi(cx,0); return; }
  Hdr*a=uf_gc_find((void*)h.i); if(!a)die("HAS: not a managed handle");
  switch(a->tag){
    case HT_MAP: { Cell v; pushi(cx,map_get((Map*)a,k,&v)?1:0); return; }
    case HT_DYN: case HT_ARR: case HT_TENSOR: case HT_MAT: pushi(cx,(k.i>=0&&(uint64_t)k.i<a->len)?1:0); return;
    case HT_STR: { const char* s=uf_sptr(h); const char* n=uf_sptr(k); pushi(cx,(*n==0||strstr(s,n))?1:0); return; }
    case HT_OBJ: { int64_t o=uf_obj_off(a,k); pushi(cx,(o>=0&&(uint64_t)o<a->esz)?1:0); return; }
    default: die("HAS: unsupported handle");
  }
}
/* KEYS: h -> list (dict keys / obj field names) */
static void op_keys(Ctx*cx){
  Cell h=pop(cx); Hdr*a=uf_handle(h,"KEYS");
  if(a->tag==HT_MAP){
    Map*m=(Map*)a; Dyn*d=uf_dyn_new(m->len?m->len:1); UF_PROTECT(&d);
    for(uint64_t i=0;i<m->cap;i++) if(m->st[i]==1) uf_dyn_push(&d,m->keys[i]);
    UF_UNPROTECT(); pushp(cx,d); return;
  }
  if(a->tag==HT_OBJ){
    int64_t sid=(int64_t)a->len; Dyn*d=0;
    for(long q=0;q<uf_st_n;q++) if(uf_st_sids[q]==sid){
      d=uf_dyn_new((uint64_t)uf_st_nf[q]); UF_PROTECT(&d);
      for(int64_t f=0;f<uf_st_nf[q];f++){ Cell c=uf_str_new(uf_st_fields[q][f],strlen(uf_st_fields[q][f])); uf_dyn_push(&d,c); }
      UF_UNPROTECT(); pushp(cx,d); return;
    }
    die("KEYS: unknown struct id");
  }
  die("KEYS: unsupported handle");
}
/* TYPEOF: h -> tag (v10 numbering) */
static void op_typeof(Ctx*cx){
  Cell h=pop(cx);
  if(h.tag==T_PTR){ if(!h.i){pushi(cx,2);return;} Hdr*a=uf_gc_find((void*)h.i); pushi(cx,a?(int64_t)a->tag:2); return; }
  pushi(cx,(int64_t)h.tag);
}
/* LEN: h -> n */
static void op_len(Ctx*cx){
  Cell h=pop(cx); Hdr*a=uf_handle(h,"LEN");
  switch(a->tag){
    case HT_ARR: case HT_TENSOR: case HT_MAT: case HT_DYN: case HT_MAP: case HT_RING: pushi(cx,(int64_t)a->len); return;
    case HT_STR: pushi(cx,(int64_t)a->len); return;
    case HT_BITMAP: pushi(cx,(int64_t)a->len); return;
    case HT_ATOM: pushi(cx,1); return;
    case HT_BLOOM: pushi(cx,(int64_t)a->len); return;
    default: die("LEN: handle has no length");
  }
}
/* CAT: a b -> h' (str concat / arr concat / list concat) */
static void op_cat(Ctx*cx){
  Cell b=pop(cx),a=pop(cx);
  Hdr*ha=a.tag==T_PTR&&a.i?uf_gc_find((void*)a.i):0;
  Hdr*hb=b.tag==T_PTR&&b.i?uf_gc_find((void*)b.i):0;
  uint64_t ta=ha?ha->tag:0, tb=hb?hb->tag:0;
  UF_PROTECT((void**)(void*)&a.i); UF_PROTECT((void**)(void*)&b.i);
  if(ta==HT_DYN||tb==HT_DYN){
    if(ta!=HT_DYN||tb!=HT_DYN)die("CAT: list/str mismatch");
    Dyn*x=(Dyn*)ha,*y=(Dyn*)hb; Dyn*r=uf_dyn_new(x->len+y->len); UF_PROTECT(&r);
    for(uint64_t i=0;i<x->len;i++)uf_dyn_push(&r,x->data[i]);
    for(uint64_t i=0;i<y->len;i++)uf_dyn_push(&r,y->data[i]);
    UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT(); pushp(cx,r); return;
  }
  if((ta==HT_ARR||ta==HT_TENSOR)||(tb==HT_ARR||tb==HT_TENSOR)){
    if((ta!=HT_ARR&&ta!=HT_TENSOR)||(tb!=HT_ARR&&tb!=HT_TENSOR))die("CAT: arr/str mismatch");
    if(ha->ety!=hb->ety)die("CAT: arr element-type mismatch");
    uint64_t n=ha->len+hb->len; Hdr*r=(Hdr*)uf_gc_alloc(sizeof(Hdr)+n*ha->esz,0);
    UF_PROTECT(&r);
    r->tag=HT_ARR; r->len=n; r->esz=ha->esz; r->ety=ha->ety;
    memcpy(r->data,ha->data,ha->len*ha->esz); memcpy(r->data+ha->len*ha->esz,hb->data,hb->len*hb->esz);
    UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT(); pushp(cx,r); return;
  }
  { const char* x=uf_sptr(a),*y=uf_sptr(b); size_t la=strlen(x),lb=strlen(y);
    Str* r=(Str*)uf_gc_alloc(sizeof(Str)+la+lb+1,0); r->tag=HT_STR; r->esz=1; r->len=la+lb; r->mlen=0;
    memcpy(r->data,x,la); memcpy(r->data+la,y,lb+1); UF_UNPROTECT(); UF_UNPROTECT(); pushp(cx,r); }
}
/* SLICE: seq a b -> seq' (tag-dispatched; Python slice semantics) */
static void op_slice(Ctx*cx){
  Cell b=pop(cx),a=pop(cx),st=pop(cx);
  Hdr*h=st.tag==T_PTR&&st.i?uf_gc_find((void*)st.i):0;
  UF_PROTECT((void**)(void*)&st.i);
  if(!h){ /* legacy raw char* */
    const char* S=(const char*)st.i; int64_t n=(int64_t)strlen(S);
    int64_t i=a.i,j=b.i; if(i<0)i+=n; if(j<0)j+=n; if(i<0)i=0; if(j<0)j=0; if(i>n)i=n; if(j>n)j=n; if(j<i)j=i;
    UF_UNPROTECT(); pushc(cx,uf_str_new(S+i,(size_t)(j-i))); return;
  }
  int64_t n=(int64_t)h->len;
  int64_t i=a.i,j=b.i; if(i<0)i+=n; if(j<0)j+=n; if(i<0)i=0; if(j<0)j=0; if(i>n)i=n; if(j>n)j=n; if(j<i)j=i;
  if(h->tag==HT_STR){ Str*s=(Str*)h; UF_UNPROTECT(); pushc(cx,uf_str_new(uf_sbytes(s)+i,(size_t)(j-i))); return; }
  if(h->tag==HT_BUF){ UF_UNPROTECT(); pushc(cx,uf_str_new(h->data+i,(size_t)(j-i))); return; }
  if(h->tag==HT_DYN){
    Dyn*d=(Dyn*)h; Dyn*r=uf_dyn_new((uint64_t)(j-i)); UF_PROTECT(&r);
    for(int64_t q=i;q<j;q++)uf_dyn_push(&r,d->data[q]);
    UF_UNPROTECT(); UF_UNPROTECT(); pushp(cx,r); return;
  }
  if(h->tag==HT_ARR||h->tag==HT_TENSOR){
    Hdr*r=(Hdr*)uf_gc_alloc(sizeof(Hdr)+(size_t)(j-i)*h->esz,0);
    r->tag=h->tag; r->len=(uint64_t)(j-i); r->esz=h->esz; r->ety=h->ety;
    memcpy(r->data,uf_data(h)+i*h->esz,(size_t)(j-i)*h->esz);
    UF_UNPROTECT(); pushp(cx,r); return;
  }
  die("SLICE: unsupported handle");
}

/* ---- raw memory: buf, load/store, malloc/free, sizeof ---- */
static void op_buf(Ctx*cx){ if(!uf_rt_cap(6))uf_rt_die(6,"op_buf"); int64_t sz=pop(cx).i; if(sz<0)die("negative BUF size"); Hdr*h=(Hdr*)uf_gc_alloc(sizeof(Hdr)+(size_t)sz,0); h->tag=HT_BUF; h->len=(uint64_t)sz; h->esz=1; h->gc_flags|=GCF_PINNED; memset(h->data,0,(size_t)sz); pushp(cx,h); }
static void op_bufcopy(Ctx*cx){ if(!uf_rt_cap(6))uf_rt_die(6,"op_bufcopy"); int64_t n=pop(cx).i; Cell s=pop(cx),d=pop(cx); if(n>0)memmove(((void*)d.i),((void*)s.i),(size_t)n); }
static void op_loadx(Ctx*cx){ if(!uf_rt_cap(6))uf_rt_die(6,"op_loadx"); Cell a=pop(cx); if(a.tag==T_PTR&&a.i){ Hdr*h=uf_gc_find((void*)a.i); if(h&&h->tag==HT_STR){ pushi(cx,(int64_t)(unsigned char)uf_sptr(a)[0]); return; } } pushi(cx,*(int64_t*)((void*)a.i)); }
static void op_storex(Ctx*cx){ if(!uf_rt_cap(6))uf_rt_die(6,"op_storex"); Cell a=pop(cx); Cell v=pop(cx); *(int64_t*)((void*)a.i)=v.i; }
static void op_malloc(Ctx*cx){ if(!uf_rt_cap(6))uf_rt_die(6,"op_malloc"); int64_t sz=pop(cx).i; if(sz<0)die("negative MALLOC size"); void*p=malloc((size_t)sz?sz:1); if(!p)die("out of memory"); pushp(cx,p); }
static void op_free(Ctx*cx){ if(!uf_rt_cap(6))uf_rt_die(6,"op_free"); Cell p=pop(cx); free(((void*)p.i)); }
static void op_sizeof(Ctx*cx){ int64_t ty=pop(cx).i; pushi(cx,(ty==3||ty==T_BOOL)?1:8); }

