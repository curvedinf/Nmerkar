/* ================= polymorphic matrices (v13.1) =================
   A matrix is HT_MAT with len=rows*cols (row-major flat), esz=rows,
   cols=len/rows; element size derives from ety (byte=1, else 8) like Str.
   `mul` on two matrices is matmul; matrix·vector is matvec; add/sub/div are
   elementwise (shape-checked) or scalar-broadcast. */
static int uf_numarr(Cell c){ if(c.tag!=T_PTR||!c.i)return 0; Hdr*h=uf_gc_find((void*)c.i); return h&&(h->tag==HT_ARR||h->tag==HT_TENSOR||h->tag==HT_MAT); }
static Hdr* uf_mat_new(uint64_t rows,uint64_t cols,uint64_t ety){
  if(!rows||!cols)die("matrix: zero dimension");
  uint64_t esz=(ety==3||ety==T_BOOL)?1:8;
  Hdr*h=(Hdr*)uf_gc_alloc(sizeof(Hdr)+(size_t)rows*cols*esz,0);
  h->tag=HT_MAT; h->len=rows*cols; h->esz=rows; h->ety=ety;
  memset(h->data,0,(size_t)rows*cols*esz);
  return h;
}
static void uf_dims(Hdr*m,char*buf,size_t cap){ snprintf(buf,cap,"%llux%llu",(unsigned long long)m->esz,(unsigned long long)(m->len/m->esz)); }
/* matmul: (ra x ca)·(ca x cb); float fast path, else int64 */
static Hdr* uf_matmul(Hdr*ha,Hdr*hb){
  uint64_t ra=ha->esz, ca=ha->len/ra, rb=hb->esz, cb=hb->len/rb;
  if(ca!=rb){ char da[32],db[32]; uf_dims(ha,da,sizeof da); uf_dims(hb,db,sizeof db); char m[128]; snprintf(m,sizeof m,"mul: matmul inner dims mismatch (%s · %s)",da,db); die(m); }
  uint64_t ety=(ha->ety==1||hb->ety==1)?1:((ha->ety==3&&hb->ety==3)?3:0);
  Hdr*r=uf_mat_new(ra,cb,ety); UF_PROTECT(&r);
  if(ety==1){
    const double*A=(const double*)uf_data(ha); const double*B=(const double*)uf_data(hb); double*C=(double*)uf_data(r);
    /* 64×64 tiles keep A/B/C panels in L1/L2; the old ikj loop is fine for
       N≤512 but thrashes L3 at the GPU-table N=2048 size. */
    const uint64_t BS=64;
    for(uint64_t i0=0;i0<ra;i0+=BS){
      uint64_t i1=i0+BS; if(i1>ra)i1=ra;
      for(uint64_t k0=0;k0<ca;k0+=BS){
        uint64_t k1=k0+BS; if(k1>ca)k1=ca;
        for(uint64_t j0=0;j0<cb;j0+=BS){
          uint64_t j1=j0+BS; if(j1>cb)j1=cb;
          for(uint64_t i=i0;i<i1;i++){
            double*Ci=C+i*cb;
            for(uint64_t k=k0;k<k1;k++){
              double aik=A[i*ca+k]; if(aik==0.0)continue;
              const double*Bk=B+k*cb;
              for(uint64_t j=j0;j<j1;j++) Ci[j]+=aik*Bk[j];
            }
          }
        }
      }
    }
  } else {
    const int64_t*A=(const int64_t*)uf_data(ha); const int64_t*B=(const int64_t*)uf_data(hb); int64_t*C=(int64_t*)uf_data(r);
    for(uint64_t i=0;i<ra;i++) for(uint64_t k=0;k<ca;k++){ int64_t aik=A[i*ca+k]; if(!aik)continue; const int64_t*Bk=B+k*cb; int64_t*Ci=C+i*cb; for(uint64_t j=0;j<cb;j++) Ci[j]+=aik*Bk[j]; }
  }
  UF_UNPROTECT(); return r;
}
/* matrix (ra x ca) · vector (ca) -> vector (ra) */
static Hdr* uf_matvec(Hdr*m,Hdr*v){
  uint64_t r=m->esz, c=m->len/r;
  if(v->len!=c){ char dm[32]; uf_dims(m,dm,sizeof dm); char msg[128]; snprintf(msg,sizeof msg,"mul: matvec dims mismatch (%s · len %llu)",dm,(unsigned long long)v->len); die(msg); }
  uint64_t ety=(m->ety==1||v->ety==1)?1:0;
  Hdr*res=uf_arr_like(ety==1?(m->ety==1?m:v):(m->ety==0?m:v), r);
  /* uf_arr_like copies esz from the prototype — for a MAT prototype esz is
     rows, wrong for a 1-D result; fix up */
  if(res->tag==HT_MAT){ res->tag=HT_ARR; res->esz=(ety==3)?1:8; }
  UF_PROTECT(&res);
  for(uint64_t i=0;i<r;i++){ double s=0; for(uint64_t k=0;k<c;k++) s+=uf_el(m,i*c+k)*uf_el(v,k); uf_put_el(res,i,s); }
  UF_UNPROTECT(); return res;
}
/* vector (ra) · matrix (ra x cb) -> vector (cb) */
static Hdr* uf_vecmat(Hdr*v,Hdr*m){
  uint64_t r=m->esz, c=m->len/r;
  if(v->len!=r){ char dm[32]; uf_dims(m,dm,sizeof dm); char msg[128]; snprintf(msg,sizeof msg,"mul: vecmat dims mismatch (len %llu · %s)",(unsigned long long)v->len,dm); die(msg); }
  uint64_t ety=(m->ety==1||v->ety==1)?1:0;
  Hdr*res=uf_arr_like(ety==1?(m->ety==1?m:v):(m->ety==0?m:v), c);
  if(res->tag==HT_MAT){ res->tag=HT_ARR; res->esz=(ety==3)?1:8; }
  UF_PROTECT(&res);
  for(uint64_t j=0;j<c;j++){ double s=0; for(uint64_t i=0;i<r;i++) s+=uf_el(v,i)*uf_el(m,i*c+j); uf_put_el(res,j,s); }
  UF_UNPROTECT(); return res;
}
/* polymorphic + - * / for array/matrix/scalar operand mixes */
static Cell uf_poly_arith(Cell a,Cell b,int op,const char*opn){
  /* v15.1: a list or bitmap operand normalizes to a typed array at the
     boundary, so the core arithmetic ops coerce collections exactly like the
     rest of the vector family */
  if(uf_veccand(a)&&!uf_numarr(a)){ uf_vec_norm(&a,opn); if(uf_veccand(b)&&!uf_numarr(b)){ UF_PROTECT((void**)(void*)&a.i); uf_vec_norm(&b,opn); UF_UNPROTECT(); } }
  else if(uf_veccand(b)&&!uf_numarr(b))uf_vec_norm(&b,opn);
  Hdr*ha=uf_numarr(a)?(Hdr*)(void*)a.i:0;
  Hdr*hb=uf_numarr(b)?(Hdr*)(void*)b.i:0;
  if((ha&&ha->ety==T_BOOL)||(hb&&hb->ety==T_BOOL))die("arithmetic on bool arrays requires numeric elements");
  /* operands are popped from the ds before we allocate the result — keep them
     rooted or a GC triggered by the result allocation would sweep them */
  UF_PROTECT((void**)(void*)&a.i); UF_PROTECT((void**)(void*)&b.i);
#ifdef NK_GPU
  if(ha&&hb&&ha->ety==1&&hb->ety==1){
    uint64_t work = (op==2&&ha->tag==HT_MAT&&hb->tag==HT_MAT) ? (ha->esz*(hb->len/hb->esz))
      : (op==2&&ha->tag==HT_MAT) ? ha->esz
      : (op==2&&hb->tag==HT_MAT) ? (hb->len/hb->esz)
      : (ha->len>hb->len?ha->len:hb->len);
    long _amin;
    if(op==2&&ha->tag==HT_MAT&&hb->tag==HT_MAT){
      if(uf_dev_is_auto()){
        uint64_t ra=ha->esz, ca=ha->len/ra, cb=hb->len/hb->esz;
        work = ra*ca*cb; /* static FLOP estimate — never a timed trial */
        _amin = uf_gpu_matmul_min();
      } else {
        _amin = uf_gpu_min(); /* --device vk<N>: honor the pin */
      }
    } else if(op==2&&(ha->tag==HT_MAT||hb->tag==HT_MAT)) {
      _amin = uf_gpu_min();
    } else {
      _amin = uf_gpu_arith_min();
    }
    if(work>=(uint64_t)_amin){
      Cell g=uf_gpu_arith(a,b,op);
      if(!(g.tag==T_INT&&g.i==0)){ UF_UNPROTECT(); UF_UNPROTECT(); return g; }
    }
  }
  if((ha&&!hb&&ha->ety==1&&ha->len>=(uint64_t)uf_gpu_arith_min())||(hb&&!ha&&hb->ety==1&&hb->len>=(uint64_t)uf_gpu_arith_min())){
    Cell g=uf_gpu_arith(a,b,op);
    if(!(g.tag==T_INT&&g.i==0)){ UF_UNPROTECT(); UF_UNPROTECT(); return g; }
  }
#endif
  if(ha&&hb){
    if(op==2&&ha->tag==HT_MAT&&hb->tag==HT_MAT){ Hdr*r=uf_matmul(ha,hb); UF_UNPROTECT(); UF_UNPROTECT(); return uf_mkp(r); }
    if(op==2&&ha->tag==HT_MAT&&hb->tag!=HT_MAT){ Hdr*r=uf_matvec(ha,hb); UF_UNPROTECT(); UF_UNPROTECT(); return uf_mkp(r); }
    if(op==2&&ha->tag!=HT_MAT&&hb->tag==HT_MAT){ Hdr*r=uf_vecmat(ha,hb); UF_UNPROTECT(); UF_UNPROTECT(); return uf_mkp(r); }
    /* elementwise (arrays, or matrices of identical shape) */
    if(ha->len!=hb->len){ char m[96]; snprintf(m,sizeof m,"%s: length mismatch (%llu vs %llu)",opn,(unsigned long long)ha->len,(unsigned long long)hb->len); die(m); }
    if(ha->tag==HT_MAT&&hb->tag==HT_MAT&&ha->esz!=hb->esz){ char da[32],db[32]; uf_dims(ha,da,sizeof da); uf_dims(hb,db,sizeof db); char m[128]; snprintf(m,sizeof m,"%s: matrix shape mismatch (%s vs %s)",opn,da,db); die(m); }
    uint64_t n=ha->len; Hdr*r=uf_arr_like(ha,n); UF_PROTECT(&r);
    /* v13.2 f64 fast path: raw typed loops, no per-element ety/tag dispatch
       (mirrors the matmul path) — vectorizable by cc at -O2 */
    if(ha->ety==1&&hb->ety==1){
      const double*A=(const double*)uf_data(ha); const double*B=(const double*)uf_data(hb); double*R=(double*)uf_data(r);
      if(op==0){ for(uint64_t i=0;i<n;i++)R[i]=A[i]+B[i]; }
      else if(op==1){ for(uint64_t i=0;i<n;i++)R[i]=A[i]-B[i]; }
      else if(op==2){ for(uint64_t i=0;i<n;i++)R[i]=A[i]*B[i]; }
      else { for(uint64_t i=0;i<n;i++){ double y=B[i]; if(y==0.0){ char m[64]; snprintf(m,sizeof m,"%s: zero divisor",opn); UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT(); die(m); } R[i]=A[i]/y; } }
      UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT(); return uf_mkp(r);
    }
    if(op==3) for(uint64_t i=0;i<n;i++) if(uf_el(hb,i)==0.0){ char m[64]; snprintf(m,sizeof m,"%s: zero divisor",opn); UF_UNPROTECT(); die(m); }
    for(uint64_t i=0;i<n;i++){
      double x=uf_el(ha,i),y=uf_el(hb,i);
      double v = op==0?x+y : op==1?x-y : op==2?x*y : x/y;
      uf_put_el(r,i,v);
    }
    UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT(); return uf_mkp(r);
  }
  /* scalar broadcast */
  if(ha&&!hb){
    uint64_t n=ha->len; Hdr*r=uf_arr_like(ha,n); UF_PROTECT(&r);
    if(ha->ety==1&&ha->tag!=HT_MAT){
      /* v13.2 f64 fast path (raw typed loop) */
      const double*A=(const double*)uf_data(ha); double*R=(double*)uf_data(r); double d=uf_f(b);
      if(op==3&&d==0.0){ UF_UNPROTECT(); UF_UNPROTECT(); die("div: zero divisor"); }
      if(op==0){ for(uint64_t i=0;i<n;i++)R[i]=A[i]+d; }
      else if(op==1){ for(uint64_t i=0;i<n;i++)R[i]=A[i]-d; }
      else if(op==2){ for(uint64_t i=0;i<n;i++)R[i]=A[i]*d; }
      else { for(uint64_t i=0;i<n;i++)R[i]=A[i]/d; }
      UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT(); return uf_mkp(r);
    }
    if(ha->ety==1||b.tag==T_FLOAT){ double d=uf_f(b); if(op==3&&d==0.0){ UF_UNPROTECT(); die("div: zero divisor"); } for(uint64_t i=0;i<n;i++){ double x=uf_el(ha,i); uf_put_el(r,i, op==0?x+d : op==1?x-d : op==2?x*d : x/d); } }
    else { int64_t d=b.i; if(op==3&&d==0){ UF_UNPROTECT(); die("div: zero divisor"); } for(uint64_t i=0;i<n;i++){ double x=uf_el(ha,i); uf_put_el(r,i, op==0?x+(double)d : op==1?x-(double)d : op==2?x*(double)d : x/(double)d); } }
    UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT(); return uf_mkp(r);
  }
  if(hb&&!ha){
    uint64_t n=hb->len; Hdr*r=uf_arr_like(hb,n); UF_PROTECT(&r);
    if(hb->ety==1&&hb->tag!=HT_MAT){
      /* v13.2 f64 fast path (raw typed loop, scalar on the left) */
      const double*B=(const double*)uf_data(hb); double*R=(double*)uf_data(r); double d=uf_f(a);
      if(op==3&&d==0.0){ UF_UNPROTECT(); UF_UNPROTECT(); die("div: zero divisor"); }
      if(op==0){ for(uint64_t i=0;i<n;i++)R[i]=d+B[i]; }
      else if(op==1){ for(uint64_t i=0;i<n;i++)R[i]=d-B[i]; }
      else if(op==2){ for(uint64_t i=0;i<n;i++)R[i]=d*B[i]; }
      else { for(uint64_t i=0;i<n;i++)R[i]=d/B[i]; }
      UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT(); return uf_mkp(r);
    }
    if(hb->ety==1||a.tag==T_FLOAT){ double d=uf_f(a); if(op==3&&d==0.0){ UF_UNPROTECT(); die("div: zero divisor"); } for(uint64_t i=0;i<n;i++){ double y=uf_el(hb,i); uf_put_el(r,i, op==0?d+y : op==1?d-y : op==2?d*y : d/y); } }
    else { int64_t d=a.i; if(op==3&&d==0){ UF_UNPROTECT(); die("div: zero divisor"); } for(uint64_t i=0;i<n;i++){ double y=uf_el(hb,i); uf_put_el(r,i, op==0?(double)d+y : op==1?(double)d-y : op==2?(double)d*y : (double)d/y); } }
    UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT(); return uf_mkp(r);
  }
  die("poly arith: no array operand");
}

