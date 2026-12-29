/* ================= typed array / tensor / matrix constructors + clone ================= */
static void* uf_alloc(size_t sz,int align){ void*p=NULL; if(align>0){ if(posix_memalign(&p,(size_t)align,sz?sz:1))die("alloc failed"); } else { p=malloc(sz?sz:1); } if(!p)die("out of memory"); return p; }
static void op_arrn(Ctx*cx,uint64_t tag,int align){ int64_t ty=pop(cx).i; Cell top=pop(cx); int64_t esz=(ty==3||ty==T_BOOL)?1:8; if(top.tag==T_PTR && top.i && uf_gc_find((void*)top.i) && ((Hdr*)(void*)top.i)->tag==HT_DYN){
    /* v13: `list type array` — copy the list's elements into a typed array */
    Dyn* d=(Dyn*)(void*)top.i; uint64_t len=d->len;
    UF_PROTECT((void**)(void*)&top.i);
    Hdr*h=(Hdr*)uf_gc_alloc(sizeof(Hdr)+(size_t)len*(size_t)esz,align); h->tag=tag; h->len=len; h->esz=(uint64_t)esz; h->ety=(uint64_t)ty;
    for(uint64_t i=0;i<len;i++){
      Cell c=d->data[i];
      if(ty==T_BOOL) ((uint8_t*)h->data)[i]=(uint8_t)uf_truthy(c);
      else if(ty==3) ((uint8_t*)h->data)[i]=(uint8_t)uf_i(c);
      else if(ty==1) ((double*)h->data)[i]=uf_f(c);
      else ((int64_t*)h->data)[i]=uf_i(c);
    }
    UF_UNPROTECT(); pushp(cx,h); return;
  }
  int64_t len=top.i; if(len<0)die("negative length"); Hdr*h=(Hdr*)uf_gc_alloc(sizeof(Hdr)+(size_t)len*(size_t)esz,align); h->tag=tag; h->len=(uint64_t)len; h->esz=(uint64_t)esz; h->ety=(uint64_t)ty; memset(h->data,0,(size_t)len*(size_t)esz); pushp(cx,h); }
static void op_arr(Ctx*cx){ op_arrn(cx,HT_ARR,0); }
static Hdr* uf_mat_new(uint64_t rows,uint64_t cols,uint64_t ety);
static void op_tensor(Ctx*cx){
  /* v13.1 2-D form: [rows cols] type tensor -> matrix (HT_MAT; len=rows*cols,
     esz=rows, cols=len/rows). 1-D form is unchanged. */
  if(cx->sp>=2){
    Cell shp=cx->ds[cx->sp-2];
    if(shp.tag==T_PTR&&shp.i){
      Hdr*sh=uf_gc_find((void*)shp.i);
      if(sh&&sh->tag==HT_DYN&&sh->len==2){
        Cell tyc=pop(cx); (void)pop(cx);
        Dyn*d=(Dyn*)(void*)shp.i;
        int64_t rows=uf_i(d->data[0]),cols=uf_i(d->data[1]);
        if(rows<0||cols<0)die("tensor: negative shape");
        pushp(cx,uf_mat_new((uint64_t)rows,(uint64_t)cols,(uint64_t)tyc.i));
        return;
      }
      if(sh&&sh->tag==HT_DYN&&sh->len>=3){
        Dyn*d=(Dyn*)(void*)shp.i;
        int64_t rows=uf_i(d->data[0]),cols=uf_i(d->data[1]);
        if(rows<0||cols<0)die("tensor: negative shape");
        if(sh->len==(uint64_t)(rows*cols)+2){
          /* [rows cols v0 v1 ...] type tensor — matrix from flat row-major data */
          Cell tyc=pop(cx); (void)pop(cx);
          uint64_t ety=(uint64_t)tyc.i, eszb=(ety==3||ety==T_BOOL)?1:8;
          UF_PROTECT((void**)(void*)&shp.i);
          Hdr*h=uf_mat_new((uint64_t)rows,(uint64_t)cols,ety); UF_PROTECT(&h);
          for(uint64_t i=0;i<(uint64_t)(rows*cols);i++){
            Cell c=d->data[i+2];
            char*dt=uf_data(h);
            if(ety==T_BOOL)((uint8_t*)dt)[i]=(uint8_t)uf_truthy(c);
            else if(ety==3)((uint8_t*)dt)[i]=(uint8_t)uf_i(c);
            else if(ety==1)((double*)dt)[i]=uf_f(c);
            else ((int64_t*)dt)[i]=uf_i(c);
          }
          (void)eszb;
          UF_UNPROTECT(); UF_UNPROTECT(); pushp(cx,h); return;
        }
      }
    }
  }
  op_arrn(cx,HT_TENSOR,64);
}
static void op_clone(Ctx*cx){
  Cell h=pop(cx); Hdr*a=(Hdr*)uf_gc_find((void*)h.i);
  if(!a)die("CLONE: not a managed object");
  if(a->tag==HT_ITER)die("CLONE: iterators are single-use");
  if(a->tag!=HT_ARR&&a->tag!=HT_TENSOR&&a->tag!=HT_MAT)die("CLONE: only arr/tensor/matrix");
  size_t nb=(a->tag==HT_MAT)?((size_t)a->len*((a->ety==3||a->ety==T_BOOL)?1:8)):(size_t)a->len*a->esz;
  size_t sz=sizeof(Hdr)+nb; UF_PROTECT((void**)(void*)&h.i);
  Hdr*n=(Hdr*)uf_gc_alloc(sz,a->tag==HT_TENSOR?64:0);
  memcpy(n,a,sz); n->gc_next=0; n->gc_flags=((uint64_t)atomic_fetch_add(&uf_gc_seq,1))<<GCF_SEQSHIFT;
  UF_UNPROTECT(); pushp(cx,n);
}
/* CAST (_cast, static): C-style conversion, no value-content interpretation.
   [v type] -> v'.
   int (0): float truncates to i64, ptr reinterprets its address, byte widens.
   float (1): int/byte widen to double; float is identity; else dies.
   ptr (2): numeric payloads reinterpret as a handle; handles pass through.
   byte (3): truncate the i64 payload to its low 8 bits (byte cell).
   bool (21): convert scalar truthiness into a boolean cell.
   >=1000: checked struct downcast (struct id); dies on mismatch. */
static void op_cast(Ctx*cx){
  Cell id=pop(cx); Cell h=pop(cx); int64_t ty=id.i;
  if(ty>=1000){
    if(!h.i) die("CAST: null handle");
    Hdr*a=(Hdr*)((void*)h.i); int64_t tk=(a->tag==HT_OBJ)?1000+(int64_t)a->len:(int64_t)a->tag;
    if(tk!=ty){die("CAST: type mismatch");} pushc(cx,h); return;
  }
  switch(ty){
    case 0:
      if(h.tag==T_FLOAT) pushi(cx,(int64_t)uf_fbits(h.i));
      else pushi(cx,h.i);
      return;
    case 1:
      if(h.tag==T_FLOAT) pushc(cx,h);
      else if(h.tag==T_INT||h.tag==T_BYTE||h.tag==T_BOOL) pushf(cx,(double)h.i);
      else die("CAST float: not a scalar");
      return;
    case 2:
      if(h.tag==T_PTR) pushc(cx,h);
      else pushp(cx,(void*)h.i);
      return;
    case 3: {
      Cell b; b.tag=T_BYTE; b.i=h.i&0xff; pushc(cx,b); return;
    }
    case 21: pushc(cx,uf_mkb(h.tag==T_PTR?h.i!=0:uf_truthy(h))); return;
    default: { char _b[96]; snprintf(_b,sizeof(_b),"CAST: unsupported type id %lld",(long long)ty); die(_b); }
  }
}
/* DCAST (cast, dynamic): content-aware conversion — the explicit form of
   universal coercion. [v type] -> v'.
   int (0): universal numeric coercion (strings parsed, single-element lists
   unwrapped), then integer truncation; NaN dies.
   float (1): universal numeric coercion (NaN allowed).
   ptr (2): static reinterpret (no content inspection).
   byte (3): truncate the i64 payload to its low 8 bits.
   bool (21): parse "true"/"false" strings or use value truthiness.
   str (9, the tag): universal string coercion (rendered representation).
   >=1000: checked struct downcast, exactly as _cast. */
static void op_dcast(Ctx*cx){
  Cell id=pop(cx); Cell v=pop(cx); int64_t ty=id.i;
  if(ty>=1000){
    if(!v.i) die("cast: null handle");
    Hdr*a=(Hdr*)((void*)v.i); int64_t tk=(a->tag==HT_OBJ)?1000+(int64_t)a->len:(int64_t)a->tag;
    if(tk!=ty){die("cast: type mismatch");} pushc(cx,v); return;
  }
  switch(ty){
    case 0: { double d=uf_to_number(v); if(isnan(d))die("cast int: value has no numeric form"); pushi(cx,(int64_t)d); return; }
    case 1: pushf(cx,uf_to_number(v)); return;
    case 2:
      if(v.tag==T_PTR) pushc(cx,v);
      else pushp(cx,(void*)v.i);
      return;
    case 3: { Cell b; b.tag=T_BYTE; b.i=v.i&0xff; pushc(cx,b); return; }
    case 21:
      if(uf_is_str(v)){
        const char*s=uf_sptr(v);
        if(!strcmp(s,"true")){ pushc(cx,uf_mkb(1)); return; }
        if(!strcmp(s,"false")){ pushc(cx,uf_mkb(0)); return; }
        die("cast bool: expected true or false string");
      }
      pushc(cx,uf_mkb(uf_truthy(v))); return;
    case 9: pushc(cx,uf_to_string(v)); return;
    default: { char _b[96]; snprintf(_b,sizeof(_b),"cast: unsupported type id %lld",(long long)ty); die(_b); }
  }
}

/* OBJ: size in low 32 bits of the operand, struct id above; esz = byte size,
   len = struct id. Field access via the container protocol. */
static void op_obj(Ctx*cx){ int64_t v=pop(cx).i; int64_t sz=v&0xffffffffLL; int64_t sid=v>>32; if(sz<=0)sz=8; Hdr*h=(Hdr*)uf_gc_alloc(sizeof(Hdr)+(size_t)sz,0); h->tag=HT_OBJ; h->len=(uint64_t)sid; h->esz=(uint64_t)sz; memset(h->data,0,(size_t)sz); pushp(cx,h); }

/* reflection tables, populated by generated uf_init_reflection() */
static long uf_st_n=0; static const int64_t* uf_st_sids=0; static const int64_t* uf_st_nf=0; static const char*** uf_st_fields=0; static const int64_t** uf_st_offs=0;
/* obj field offset by key: int -> raw offset; str -> field name. -1 = missing */
static int64_t uf_obj_off(Hdr* a, Cell k){
  if(k.tag==T_INT) return k.i;
  if(uf_is_str(k)){
    int64_t sid=(int64_t)a->len;
    for(long q=0;q<uf_st_n;q++) if(uf_st_sids[q]==sid){
      for(int64_t f=0;f<uf_st_nf[q];f++) if(strcmp(uf_sptr(k),uf_st_fields[q][f])==0) return uf_st_offs[q][f];
      return -1;
    }
  }
  return -1;
}

