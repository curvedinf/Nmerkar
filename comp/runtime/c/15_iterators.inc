/* ================= iterators ================= */
static Iter* uf_iter_new(Cell src);
static int uf_iter_next(Ctx*cx, Iter* it, Cell* out){
  switch(it->kind){
    case IT_LIST: { Dyn*d=(Dyn*)uf_gc_find((void*)it->src.i); if(!d)return 0; if((uint64_t)it->idx>=d->len)return 0; *out=d->data[it->idx++]; return 1; }
    case IT_ARR: { Hdr*a=(Hdr*)uf_gc_find((void*)it->src.i); if(!a)return 0; if((uint64_t)it->idx>=a->len)return 0; *out=uf_cidx(it->src,it->idx++); return 1; }
    case IT_DICT: { Map*m=(Map*)uf_gc_find((void*)it->src.i); if(!m)return 0; while((uint64_t)it->idx<m->cap&&m->st[it->idx]!=1)it->idx++; if((uint64_t)it->idx>=m->cap)return 0; *out=m->keys[it->idx++]; return 1; }
    case IT_STR: { Str*s=(Str*)uf_gc_find((void*)it->src.i); if(!s)return 0; if((uint64_t)it->idx>=s->len)return 0; *out=uf_mki((uint8_t)uf_sbytes(s)[it->idx++]); return 1; }
    case IT_CHAN: { Ring*r=(Ring*)uf_gc_find((void*)it->src.i); if(!r)return 0; return ring_deq1(r,out)?0:1; }
    case IT_BITMAP: { Bitmap*b=(Bitmap*)uf_gc_find((void*)it->src.i); if(!b)return 0; uint64_t n=b->len; while((uint64_t)it->idx<n){ uint64_t w=(uint64_t)it->idx>>6, o=(uint64_t)it->idx&63; if((w<(n+63)/64)&&((b->words[w]>>o)&1)){ *out=uf_mki(it->idx++); return 1; } it->idx++; } return 0; }
    case IT_MAP: { Iter* in=(Iter*)uf_gc_find((void*)it->g.i); if(!in)return 0; Cell v; if(!uf_iter_next(cx,in,&v))return 0; pushc(cx,v); uf_call_fn(cx,it->f,0,-1,1); *out=pop(cx); return 1; }
    case IT_FILTER: { Iter* in=(Iter*)uf_gc_find((void*)it->g.i); if(!in)return 0; Cell v; while(uf_iter_next(cx,in,&v)){ pushc(cx,v); uf_call_fn(cx,it->f,0,-1,1); Cell r=pop(cx); if(uf_truthy(r)){ *out=v; return 1; } } return 0; }
  }
  return 0;
}
static Iter* uf_iter_new(Cell src){
  if(src.tag!=T_PTR||!src.i)die("ITER: not iterable");
  Hdr* h=uf_gc_find((void*)src.i); if(!h)die("ITER: not iterable");
  int kind;
  switch(h->tag){
    case HT_DYN: kind=IT_LIST; break;
    case HT_ARR: case HT_TENSOR: case HT_MAT: kind=IT_ARR; break;
    case HT_MAP: kind=IT_DICT; break;
    case HT_STR: kind=IT_STR; break;
    case HT_RING: kind=IT_CHAN; break;
    case HT_BITMAP: kind=IT_BITMAP; break;
    default: die("ITER: not iterable");
  }
  Iter* it=(Iter*)uf_gc_alloc(sizeof(Iter),0);
  it->tag=HT_ITER; it->len=1; it->src=src; it->kind=kind; it->idx=0; it->f=uf_mki(0); it->g=uf_mki(0);
  return it;
}
static void op_iter(Ctx*cx){ Cell h=pop(cx); Iter*it=uf_iter_new(h); pushp(cx,it); }
static void op_next(Ctx*cx){
  Cell h=pop(cx); Hdr*a=uf_handle(h,"NEXT"); if(a->tag!=HT_ITER)die("NEXT: not an iter");
  Cell v; Dyn*d=uf_dyn_new(2); UF_PROTECT(&d);
  if(uf_iter_next(cx,(Iter*)a,&v)){ uf_dyn_push(&d,v); uf_dyn_push(&d,uf_mki(1)); }
  else { uf_dyn_push(&d,uf_mki(0)); uf_dyn_push(&d,uf_mki(0)); }
  UF_UNPROTECT(); pushp(cx,d);
}
static Dyn* uf_collect_it(Ctx*cx, Iter* it){
  Dyn* d=uf_dyn_new(8); UF_PROTECT(&d); UF_PROTECT(&it);
  Cell v; while(uf_iter_next(cx,it,&v)) uf_dyn_push(&d,v);
  UF_UNPROTECT(); UF_UNPROTECT(); return d;
}
static void op_collect(Ctx*cx){ Cell h=pop(cx); Hdr*a=uf_handle(h,"COLLECT"); if(a->tag!=HT_ITER)die("COLLECT: not an iter"); pushp(cx,uf_collect_it(cx,(Iter*)a)); }
static void op_imap(Ctx*cx){
  Cell f=pop(cx),h=pop(cx); Hdr*a=uf_handle(h,"IMAP"); if(a->tag!=HT_ITER)die("IMAP: not an iter");
  Iter* it=(Iter*)uf_gc_alloc(sizeof(Iter),0);
  it->tag=HT_ITER; it->len=1; it->kind=IT_MAP; it->idx=0; it->src=uf_mki(0); it->f=f; it->g=h;
  pushp(cx,it);
}
static void op_ifilter(Ctx*cx){
  Cell f=pop(cx),h=pop(cx); Hdr*a=uf_handle(h,"IFILTER"); if(a->tag!=HT_ITER)die("IFILTER: not an iter");
  Iter* it=(Iter*)uf_gc_alloc(sizeof(Iter),0);
  it->tag=HT_ITER; it->len=1; it->kind=IT_FILTER; it->idx=0; it->src=uf_mki(0); it->f=f; it->g=h;
  pushp(cx,it);
}
/* materialize any iterable (or iter, drained) into a list; lists pass through */
static Dyn* uf_materialize(Ctx*cx, Cell h){
  if(h.tag==T_PTR&&h.i){
    Hdr* a=uf_gc_find((void*)h.i);
    if(a){
      if(a->tag==HT_DYN) return (Dyn*)a;
      if(a->tag==HT_ITER) return uf_collect_it(cx,(Iter*)a);
      if(a->tag==HT_ARR||a->tag==HT_TENSOR||a->tag==HT_MAT){
        Dyn* d=uf_dyn_new(a->len); UF_PROTECT(&d);
        for(uint64_t i=0;i<a->len;i++) uf_dyn_push(&d,uf_cidx(h,(int64_t)i));
        UF_UNPROTECT(); return d;
      }
      if(a->tag==HT_MAP||a->tag==HT_STR||a->tag==HT_RING||a->tag==HT_BITMAP){
        Iter* it=uf_iter_new(h); UF_PROTECT(&it); Dyn* d=uf_collect_it(cx,it); UF_UNPROTECT(); return d;
      }
    }
  }
  die("not a sequence");
  return 0;
}

