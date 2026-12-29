/* ================= sequences: sort/filter/some/every ================= */
/* stable mergesort of a cell array with uf_cmp order; dies on incomparable */
static void uf_msort(Cell* v, Cell* tmp, uint64_t lo, uint64_t hi){
  if(hi-lo<2)return;
  uint64_t mid=(lo+hi)/2;
  uf_msort(v,tmp,lo,mid); uf_msort(v,tmp,mid,hi);
  uint64_t i=lo,j=mid,k=lo;
  while(i<mid&&j<hi){ int ok; int c=uf_cmp(v[i],v[j],&ok); if(!ok)die("SORT: incomparable element types"); if(c<=0)tmp[k++]=v[i++]; else tmp[k++]=v[j++]; }
  while(i<mid)tmp[k++]=v[i++];
  while(j<hi)tmp[k++]=v[j++];
  for(i=lo;i<hi;i++)v[i]=tmp[i];
}
/* SORT: seq -> seq' (fresh, stable; list -> list, arr -> arr by tag) */
static void op_sort(Ctx*cx){
  Cell h=pop(cx);
  Hdr* a=h.tag==T_PTR&&h.i?uf_gc_find((void*)h.i):0;
  Dyn* d=uf_materialize(cx,h); UF_PROTECT(&d);
  if(d->len){
    Cell* tmp=(Cell*)uf_alloc(d->len*sizeof(Cell),0);
    uf_msort(d->data,tmp,0,d->len);
    free(tmp);
  }
  if(a&&(a->tag==HT_ARR||a->tag==HT_TENSOR)){
    Hdr* r=(Hdr*)uf_gc_alloc(sizeof(Hdr)+d->len*a->esz,0);
    UF_PROTECT(&r);
    r->tag=a->tag; r->len=d->len; r->esz=a->esz; r->ety=a->ety;
    for(uint64_t i=0;i<d->len;i++) uf_cseti(uf_mkp(r),(int64_t)i,d->data[i]);
    UF_UNPROTECT(); UF_UNPROTECT();
    pushp(cx,r); return;
  }
  Dyn* r=uf_dyn_new(d->len); UF_PROTECT(&r);
  for(uint64_t i=0;i<d->len;i++)uf_dyn_push(&r,d->data[i]);
  UF_UNPROTECT(); UF_UNPROTECT();
  pushp(cx,r);
}
/* SORTKEYS: dict -> sorted key list (keys + sort fused) */
static void op_sortkeys(Ctx*cx){
  Cell h=pop(cx); Map*m=(Map*)uf_handle(h,"SORTKEYS");
  Dyn*d=uf_dyn_new(m->len?m->len:1); UF_PROTECT(&d);
  for(uint64_t i=0;i<m->cap;i++) if(m->st[i]==1) uf_dyn_push(&d,m->keys[i]);
  if(d->len){
    Cell* tmp=(Cell*)uf_alloc(d->len*sizeof(Cell),0);
    uf_msort(d->data,tmp,0,d->len);
    free(tmp);
  }
  UF_UNPROTECT(); pushp(cx,d);
}
/* TOPN: dict n -> list of [key value] pairs, top-n by value desc, ties by key asc */
static void op_topn(Ctx*cx){
  int64_t n=uf_i(pop(cx));
  Cell h=pop(cx); Hdr* _th=uf_handle(h,"TOPN");
  /* uf_handle only proves a managed handle: top_n indexes a map */
  if(_th->tag!=HT_MAP)die("TOPN: not a dict");
  Map*m=(Map*)_th;
  if(n<0) n=0;
  /* collect [key value] pairs */
  Dyn*pairs=uf_dyn_new(m->len?m->len:1); UF_PROTECT(&pairs);
  for(uint64_t i=0;i<m->cap;i++) if(m->st[i]==1){
    Dyn*p=uf_dyn_new(2); uf_dyn_push(&p,m->keys[i]); uf_dyn_push(&p,m->vals[i]);
    uf_dyn_push(&pairs,uf_mkp(p));
  }
  /* selection sort top-n: find max value (ties: min key) each pass */
  Dyn*result=uf_dyn_new((uint64_t)(n<(int64_t)pairs->len?(uint64_t)n:pairs->len)); UF_PROTECT(&result);
  uint64_t plen=pairs->len;
  for(int64_t rank=0; rank<n && plen>0; rank++){
    uint64_t best=0;
    Hdr*bp=(Hdr*)uf_gc_find((void*)pairs->data[0].i); Dyn*bpair=(Dyn*)bp;
    double bestv=uf_f(bpair->data[1]); Cell bestk=bpair->data[0];
    for(uint64_t j=1;j<plen;j++){
      Hdr*hp=(Hdr*)uf_gc_find((void*)pairs->data[j].i); Dyn*pair=(Dyn*)hp;
      double v=uf_f(pair->data[1]);
      int ok; int c=uf_cmp(pair->data[0],bestk,&ok);
      if(v>bestv || (v==bestv && ok && c<0)){ bestv=v; bestk=pair->data[0]; best=j; }
    }
    uf_dyn_push(&result,pairs->data[best]);
    pairs->data[best]=pairs->data[plen-1]; plen--;
  }
  UF_UNPROTECT(); UF_UNPROTECT();
  pushp(cx,result);
}
/* RANGEFOLD: count init fn_addr -> scalar
   Fold over range 0..count. Each iteration pushes (acc, k) and calls
   fn, which must leave one value (the new acc). */
static void op_rangefold(Ctx*cx){
  Cell f=pop(cx),acc=pop(cx); int64_t cnt=uf_i(pop(cx));
  long fr=cx->lsp++; if(cx->lsp>=64)die("loops nested too deep");
  cx->loops[fr].cspl=cx->csp;
  for(int64_t k=0;k<cnt;k++){
    pushc(cx,acc); pushi(cx,k);
    uf_call_fn(cx,f,0,-1,2); acc=pop(cx);
  }
  cx->lsp=fr;
  pushc(cx,acc);
}
/* FILTER: list pred_addr -> list' */
static void op_filter(Ctx*cx){
  Cell f=pop(cx),h=pop(cx);
  Dyn* s=uf_materialize(cx,h); UF_PROTECT(&s);
  Dyn* r=uf_dyn_new(8); UF_PROTECT(&r);
  for(uint64_t i=0;i<s->len;i++){
    pushc(cx,s->data[i]); uf_call_fn(cx,f,0,-1,1); Cell k=pop(cx);
    if(uf_truthy(k)) uf_dyn_push(&r,s->data[i]);
  }
  UF_UNPROTECT(); UF_UNPROTECT();
  pushp(cx,r);
}
/* SOME/EVERY: list pred_addr -> 0/1 (short-circuit) */
static void op_some(Ctx*cx){
  Cell f=pop(cx),h=pop(cx); Dyn* s=uf_materialize(cx,h); UF_PROTECT(&s);
  int r=0;
  for(uint64_t i=0;i<s->len;i++){ pushc(cx,s->data[i]); uf_call_fn(cx,f,0,-1,1); if(uf_truthy(pop(cx))){r=1;break;} }
  UF_UNPROTECT(); pushi(cx,r);
}
static void op_every(Ctx*cx){
  Cell f=pop(cx),h=pop(cx); Dyn* s=uf_materialize(cx,h); UF_PROTECT(&s);
  int r=1;
  for(uint64_t i=0;i<s->len;i++){ pushc(cx,s->data[i]); uf_call_fn(cx,f,0,-1,1); if(!uf_truthy(pop(cx))){r=0;break;} }
  UF_UNPROTECT(); pushi(cx,r);
}

