/* ============ v15.1: uniform vector-op operand normalization ============
   The universal-coercion contract ("the rules are the same for every op")
   now holds for the vector family: a vector op's collection operand is
   normalized to a typed array at the op boundary. A list becomes a typed
   array — int elements stay int unless some element forces float (float
   tag, non-integral numeric form, or no numeric form, which coerces to NaN
   exactly as in scalar arithmetic) — a bitmap becomes the int array of its
   set-bit indices, and a scalar or string operand becomes a one-element
   array by the scalar numeric-coercion table. An element that is a dict,
   obj, chan, multi-element list, or raw pointer dies naming the index: a
   silent NaN from a whole-operand coercion is the failure mode this
   boundary exists to prevent. ARR/TENSOR/MAT pass through unchanged. The
   converted handle is written back into the caller's cell so the op's own
   UF_PROTECT — which registers the cell's address — roots it afterwards. */
static Hdr* uf_one_vec(int fl,double d){ Hdr*h=(Hdr*)uf_gc_alloc(sizeof(Hdr)+8,0); h->tag=HT_ARR; h->len=1; h->esz=8; h->ety=fl?1:0; if(fl)((double*)h->data)[0]=d; else ((int64_t*)h->data)[0]=(int64_t)d; return h; }
/* numeric class of string content: 0 = int (full base-10 parse), 1 = float
   (any other numeric form, or NaN when there is none); empty or
   whitespace-only content is int 0, mirroring the scalar coercion table */
static int uf_str_class(const char*s,double*out){
  const char*p=s; while(isspace((unsigned char)*p))p++;
  if(!*p){ *out=0; return 0; }
  errno=0; char*end; long long v=strtoll(p,&end,10);
  if(end!=p&&errno!=ERANGE){ const char*q=end; while(isspace((unsigned char)*q))q++; if(!*q){ *out=(double)v; return 0; } }
  double d=strtod(p,&end);
  const char*q=end; while(isspace((unsigned char)*q))q++;
  if(end==p||*q){ *out=NAN; return 1; }
  *out=d; return 1;
}
/* classify one element: 1 = float context, 0 = int context; dies when the
   element has no numeric form at all (mirrors uf_to_number, except that
   structural non-numbers die instead of coercing to NaN) */
static int uf_vecclass(Cell c,double*out,uint64_t idx){
  for(;;){
    if(c.tag==T_FLOAT){ *out=uf_fbits(c.i); return 1; }
    if(c.tag==T_INT||c.tag==T_BYTE||c.tag==T_BOOL||c.tag==T_TIME||c.tag==T_DUR){ *out=(double)c.i; return 0; }
    if(c.tag==T_PTR){
      if(!c.i){ *out=0; return 0; }
      Hdr*h=uf_gc_find((void*)c.i);
      if(h){
        if(h->tag==HT_STR)return uf_str_class(uf_sptr(c),out);
        if(h->tag==HT_DYN){ Dyn*d=(Dyn*)h; if(d->len==0){ *out=0; return 0; } if(d->len==1){ c=d->data[0]; continue; } }
      }
    }
    break;
  }
  { char m[128]; snprintf(m,sizeof m,"vector op: element %llu of the list has no numeric form (convert explicitly, e.g. `list type array`)",(unsigned long long)idx); die(m); }
  return 0;
}
static Hdr* uf_dyn_to_vec(Cell*ph){
  Dyn*d=(Dyn*)(void*)ph->i; uint64_t n=d->len; int fl=0; double dv;
  for(uint64_t i=0;i<n;i++){ if(uf_vecclass(d->data[i],&dv,i))fl=1; }
  UF_PROTECT((void**)(void*)&ph->i);
  Hdr*h=(Hdr*)uf_gc_alloc(sizeof(Hdr)+(size_t)n*8,0);
  h->tag=HT_ARR; h->len=n; h->esz=8; h->ety=fl?1:0;
  if(fl){ double*A=(double*)h->data; for(uint64_t i=0;i<n;i++){ uf_vecclass(d->data[i],&dv,i); A[i]=dv; } }
  else { int64_t*A=(int64_t*)h->data; for(uint64_t i=0;i<n;i++){ uf_vecclass(d->data[i],&dv,i); A[i]=(int64_t)dv; } }
  *ph=uf_mkp(h);
  UF_UNPROTECT();
  return h;
}
static Hdr* uf_bm_to_vec(Bitmap*b){
  uint64_t n=0; for(uint64_t i=0;i<b->len;i++) if((b->words[i>>6]>>(i&63))&1)n++;
  Hdr*h=(Hdr*)uf_gc_alloc(sizeof(Hdr)+(size_t)n*8,0);
  h->tag=HT_ARR; h->len=n; h->esz=8; h->ety=0;
  uint64_t k=0; int64_t*A=(int64_t*)h->data;
  for(uint64_t i=0;i<b->len;i++) if((b->words[i>>6]>>(i&63))&1)A[k++]=(int64_t)i;
  return h;
}
static int uf_veccand(Cell c){ if(uf_numarr(c))return 1; if(c.tag!=T_PTR||!c.i)return 0; Hdr*h=uf_gc_find((void*)c.i); return h&&(h->tag==HT_DYN||h->tag==HT_BITMAP); }
static Hdr* uf_vec_norm(Cell*ph,const char*op){
  (void)op;
  Cell c=*ph;
  if(c.tag==T_PTR&&c.i){
    Hdr*h=uf_gc_find((void*)c.i);
    if(h){
      if(h->tag==HT_ARR||h->tag==HT_TENSOR||h->tag==HT_MAT)return h;
      if(h->tag==HT_DYN)return uf_dyn_to_vec(ph);
      if(h->tag==HT_BITMAP){ UF_PROTECT((void**)(void*)&ph->i); Hdr*r=uf_bm_to_vec((Bitmap*)h); *ph=uf_mkp(r); UF_UNPROTECT(); return r; }
      if(h->tag==HT_STR){ double d; int fl=uf_str_class(uf_sptr(c),&d); Hdr*r=uf_one_vec(fl,d); *ph=uf_mkp(r); return r; }
      die("vector op: not an arr (operand has no numeric form; convert explicitly, e.g. `x float array`)");
    }
  }
  if(c.tag==T_FLOAT){ Hdr*r=uf_one_vec(1,uf_fbits(c.i)); *ph=uf_mkp(r); return r; }
  if(c.tag==T_INT||c.tag==T_BYTE||c.tag==T_BOOL||c.tag==T_TIME||c.tag==T_DUR){ Hdr*r=uf_one_vec(0,(double)c.i); *ph=uf_mkp(r); return r; }
  if(c.tag==T_PTR&&!c.i){ Hdr*r=uf_one_vec(0,0); *ph=uf_mkp(r); return r; }
  die("vector op: not an arr");
  return 0;
}
/* v15.1: bitmap ops coerce list/arr/tensor operands to bitmaps via element
   truthiness; anything else still dies */
static Bitmap* uf_bm_norm(Cell*ph,const char*op){
  (void)op;
  Cell c=*ph;
  if(c.tag==T_PTR&&c.i){
    Hdr*h=uf_gc_find((void*)c.i);
    if(h){
      if(h->tag==HT_BITMAP)return (Bitmap*)h;
      if(h->tag==HT_DYN||h->tag==HT_ARR||h->tag==HT_TENSOR){
        UF_PROTECT((void**)(void*)&ph->i);
        uint64_t n=h->len; Bitmap*b=uf_bm_new(n);
        if(h->tag==HT_DYN){ Dyn*d=(Dyn*)h; for(uint64_t i=0;i<n;i++) if(uf_truthy(d->data[i])) b->words[i>>6]|=(1ULL<<(i&63)); }
        else { for(uint64_t i=0;i<n;i++){ double e=uf_el(h,i); if(e!=0.0&&!isnan(e)) b->words[i>>6]|=(1ULL<<(i&63)); } }
        *ph=uf_mkp(b);
        UF_UNPROTECT();
        return b;
      }
    }
  }
  die("bitmap op: not a bitmap");
  return 0;
}
#define UF_VCOP(NAME,EXPR) \
static void NAME(Ctx*cx){ Cell s=pop(cx),h=pop(cx); Hdr*a=uf_vec_norm(&h,#NAME); \
  UF_PROTECT((void**)(void*)&h.i); \
  uint64_t n=a->len; Bitmap*r=uf_bm_new(n); UF_PROTECT(&r); \
  double d=uf_f(s); \
  for(uint64_t i=0;i<n;i++) if(EXPR) r->words[i>>6]|=(1ULL<<(i&63)); \
  UF_UNPROTECT(); UF_UNPROTECT(); pushp(cx,r); }
UF_VCOP(op_veq, uf_el(a,i)==d)
UF_VCOP(op_vlt, uf_el(a,i)<d)
UF_VCOP(op_vgt, uf_el(a,i)>d)
UF_VCOP(op_vge, uf_el(a,i)>=d)
UF_VCOP(op_vle, uf_el(a,i)<=d)
/* bitmap logic */
static void op_vand(Ctx*cx){ Cell h2=pop(cx),h1=pop(cx); Bitmap*a=uf_bm_norm(&h1,"VAND"); Bitmap*b=uf_bm_norm(&h2,"VAND"); if(a->len!=b->len)die("VAND: length mismatch"); uint64_t w=(a->len+63)/64; Bitmap*r=uf_bm_new(a->len); UF_PROTECT(&r); for(uint64_t i=0;i<w;i++)r->words[i]=a->words[i]&b->words[i]; UF_UNPROTECT(); pushp(cx,r); }
static void op_vor(Ctx*cx){ Cell h2=pop(cx),h1=pop(cx); Bitmap*a=uf_bm_norm(&h1,"VOR"); Bitmap*b=uf_bm_norm(&h2,"VOR"); if(a->len!=b->len)die("VOR: length mismatch"); uint64_t w=(a->len+63)/64; Bitmap*r=uf_bm_new(a->len); UF_PROTECT(&r); for(uint64_t i=0;i<w;i++)r->words[i]=a->words[i]|b->words[i]; UF_UNPROTECT(); pushp(cx,r); }
static void op_vnot(Ctx*cx){ Cell h=pop(cx); Bitmap*a=uf_bm_norm(&h,"VNOT"); uint64_t w=(a->len+63)/64; Bitmap*r=uf_bm_new(a->len); UF_PROTECT(&r); for(uint64_t i=0;i<w;i++)r->words[i]=~a->words[i]; if(a->len&63)r->words[w-1]&=(1ULL<<(a->len&63))-1; UF_UNPROTECT(); pushp(cx,r); }
static void op_vcount(Ctx*cx){ Cell h=pop(cx); Bitmap*a=uf_bm_norm(&h,"VCOUNT"); uint64_t w=(a->len+63)/64,n=0; for(uint64_t i=0;i<w;i++)n+=(uint64_t)__builtin_popcountll(a->words[i]); pushi(cx,(int64_t)n); }
/* VGATHER: arr bm -> arr' (keep set-bit elements) */
static void op_vgather(Ctx*cx){
  Cell h2=pop(cx),h1=pop(cx); Hdr*a=uf_vec_norm(&h1,"VGATHER"); UF_PROTECT((void**)(void*)&h1.i); Bitmap*b=uf_bm_norm(&h2,"VGATHER"); UF_PROTECT((void**)(void*)&h2.i);
  if(a->len!=b->len)die("VGATHER: length mismatch");
  uint64_t n=0; for(uint64_t i=0;i<a->len;i++) if((b->words[i>>6]>>(i&63))&1)n++;
  Hdr*r=uf_arr_like(a,n); UF_PROTECT(&r);
  uint64_t k=0; for(uint64_t i=0;i<a->len;i++) if((b->words[i>>6]>>(i&63))&1)uf_put_el(r,k++,uf_el(a,i));
  UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT(); pushp(cx,r);
}
/* reductions */
static void op_vsum(Ctx*cx){ Cell h=pop(cx); Hdr*a=uf_vec_norm(&h,"VSUM");
#ifdef NK_GPU
  if(a->ety==1&&a->len>=(uint64_t)uf_gpu_min()
     &&!(uf_dev_is_auto()&&!uf_vk_ready&&a->len<(uint64_t)uf_gpu_arith_min())){
    double _r; if(uf_gpu_reduce((const double*)uf_data(a),a->len,"rsum",&_r)){ pushf(cx,_r); return; } }
#endif
 if(a->ety==1){ const double*A=(const double*)uf_data(a); double s=0; for(uint64_t i=0;i<a->len;i++)s+=A[i]; pushf(cx,s); return; }
 double s=0; for(uint64_t i=0;i<a->len;i++)s+=uf_el(a,i); if(a->ety==1)pushf(cx,s); else pushi(cx,(int64_t)s); }
static void op_vmean(Ctx*cx){ Cell h=pop(cx); Hdr*a=uf_vec_norm(&h,"VMEAN"); if(!a->len)die("VMEAN: empty arr");
#ifdef NK_GPU
  if(a->ety==1&&a->len>=(uint64_t)uf_gpu_min()
     &&!(uf_dev_is_auto()&&!uf_vk_ready&&a->len<(uint64_t)uf_gpu_arith_min())){
    double _r; if(uf_gpu_reduce((const double*)uf_data(a),a->len,"rsum",&_r)){ pushf(cx,_r/(double)a->len); return; } }
#endif
 double s=0; for(uint64_t i=0;i<a->len;i++)s+=uf_el(a,i); pushf(cx,s/(double)a->len); }
static void op_vmin(Ctx*cx){ Cell h=pop(cx); Hdr*a=uf_vec_norm(&h,"VMIN"); if(!a->len)die("VMIN: empty arr");
#ifdef NK_GPU
  if(a->ety==1&&a->len>=(uint64_t)uf_gpu_min()
     &&!(uf_dev_is_auto()&&!uf_vk_ready&&a->len<(uint64_t)uf_gpu_arith_min())){
    double _r; if(uf_gpu_reduce((const double*)uf_data(a),a->len,"rmin",&_r)){ pushf(cx,_r); return; } }
#endif
 double s=uf_el(a,0); for(uint64_t i=1;i<a->len;i++){double d=uf_el(a,i);if(d<s)s=d;} if(a->ety==1)pushf(cx,s); else pushi(cx,(int64_t)s); }
static void op_vmax(Ctx*cx){ Cell h=pop(cx); Hdr*a=uf_vec_norm(&h,"VMAX"); if(!a->len)die("VMAX: empty arr");
#ifdef NK_GPU
  if(a->ety==1&&a->len>=(uint64_t)uf_gpu_min()
     &&!(uf_dev_is_auto()&&!uf_vk_ready&&a->len<(uint64_t)uf_gpu_arith_min())){
    double _r; if(uf_gpu_reduce((const double*)uf_data(a),a->len,"rmax",&_r)){ pushf(cx,_r); return; } }
#endif
 double s=uf_el(a,0); for(uint64_t i=1;i<a->len;i++){double d=uf_el(a,i);if(d>s)s=d;} if(a->ety==1)pushf(cx,s); else pushi(cx,(int64_t)s); }
/* VMAP: arr fn_addr -> arr' ; VFOLD: arr init fn_addr -> acc */
static void op_vmap(Ctx*cx){
  Cell f=pop(cx),h=pop(cx); Hdr*a=uf_vec_norm(&h,"VMAP");
  UF_PROTECT((void**)(void*)&h.i);
  Hdr*r=uf_arr_like(a,a->len); UF_PROTECT(&r);
  for(uint64_t i=0;i<a->len;i++){
    if(a->ety==1)pushf(cx,uf_el(a,i)); else pushi(cx,(int64_t)uf_el(a,i));
    uf_call_fn(cx,f,0,-1,1);
    uf_put_el(r,i,uf_f(pop(cx)));
  }
  UF_UNPROTECT(); UF_UNPROTECT(); pushp(cx,r);
}
static void op_vfold(Ctx*cx){
  Cell f=pop(cx),acc=pop(cx),h=pop(cx);
  Hdr*a=uf_vec_norm(&h,"VFOLD");
  UF_PROTECT((void**)(void*)&h.i);
  for(uint64_t i=0;i<a->len;i++){
    pushc(cx,acc);
    if(a->ety==1)pushf(cx,uf_el(a,i)); else pushi(cx,(int64_t)uf_el(a,i));
    uf_call_fn(cx,f,0,-1,2);
    acc=pop(cx);
  }
  UF_UNPROTECT();
  pushc(cx,acc);
}
/* VARGSORT: arr -> idx_arr (stable) */
static void op_vargsort(Ctx*cx){
  Cell h=pop(cx); Hdr*a=uf_vec_norm(&h,"VARGSORT");
  uint64_t n=a->len;
  int64_t* idx=(int64_t*)uf_alloc((n?n:1)*8,0); int64_t* tmp=(int64_t*)uf_alloc((n?n:1)*8,0);
  for(uint64_t i=0;i<n;i++)idx[i]=(int64_t)i;
  /* stable mergesort of indices by element value */
  for(uint64_t w=1;w<n;w*=2){
    for(uint64_t lo=0;lo<n;lo+=2*w){
      uint64_t mid=lo+w<n?lo+w:n, hi=lo+2*w<n?lo+2*w:n;
      uint64_t i=lo,j=mid,k=lo;
      while(i<mid&&j<hi){ if(uf_el(a,(uint64_t)idx[i])<=uf_el(a,(uint64_t)idx[j]))tmp[k++]=idx[i++]; else tmp[k++]=idx[j++]; }
      while(i<mid)tmp[k++]=idx[i++];
      while(j<hi)tmp[k++]=idx[j++];
    }
    int64_t* t=idx; idx=tmp; tmp=t;
  }
  Hdr*r=(Hdr*)uf_gc_alloc(sizeof(Hdr)+n*8,0); r->tag=HT_ARR; r->len=n; r->esz=8; r->ety=0;
  memcpy(r->data,idx,n*8); free(idx); free(tmp);
  pushp(cx,r);
}
/* VSEARCHSORTED: sorted_arr val -> idx (insertion point) */
static void op_vsearchsorted(Ctx*cx){
  Cell v=pop(cx),h=pop(cx); Hdr*a=uf_vec_norm(&h,"VSEARCHSORTED");
  double d=uf_f(v); uint64_t lo=0,hi=a->len;
  while(lo<hi){ uint64_t mid=(lo+hi)/2; if(uf_el(a,mid)<d)lo=mid+1; else hi=mid; }
  pushi(cx,(int64_t)lo);
}
/* VWHERE: arr arr bm -> arr' (bit set -> first arr, else second) */
static void op_vwhere(Ctx*cx){
  Cell h3=pop(cx),h2=pop(cx),h1=pop(cx);
  Hdr*a=uf_vec_norm(&h1,"VWHERE"); UF_PROTECT((void**)(void*)&h1.i);
  Hdr*b=uf_vec_norm(&h2,"VWHERE"); UF_PROTECT((void**)(void*)&h2.i);
  Bitmap*m=uf_bm_norm(&h3,"VWHERE"); UF_PROTECT((void**)(void*)&h3.i);
  if(a->len!=b->len||a->len!=m->len)die("VWHERE: length mismatch");
  Hdr*r=uf_arr_like(a,a->len); UF_PROTECT(&r);
  for(uint64_t i=0;i<a->len;i++) uf_put_el(r,i, ((m->words[i>>6]>>(i&63))&1)?uf_el(a,i):uf_el(b,i));
  UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT(); pushp(cx,r);
}

