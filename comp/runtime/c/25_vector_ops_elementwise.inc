/* ================= vector ops: transpose, elementwise/scalar, bitmaps, reductions ================= */
/* TRANSPOSE: mat -> mat' (rows/cols swapped) */
static void op_transpose(Ctx*cx){
  Cell h=pop(cx); Hdr*a=uf_handle(h,"transpose");
  if(a->tag!=HT_MAT)die("transpose: not a matrix (build one with [rows cols] type tensor)");
  uint64_t r=a->esz,c=a->len/r;
  UF_PROTECT((void**)(void*)&h.i);
#ifdef NK_GPU
  if(a->ety==1&&(r*c)>=(uint64_t)uf_gpu_min()){
    Hdr*g=uf_mat_new(c,r,1); UF_PROTECT(&g);
    struct UFPC pc; memset(&pc,0,sizeof pc); pc.n1=(int64_t)r; pc.n2=(int64_t)c;
    int k=uf_spv_index("transpose");
    int ok=k>=0&&uf_vk_run(k,r*c,uf_data(a),(size_t)(r*c)*8,NULL,0,uf_data(g),(size_t)(r*c)*8,pc);
    UF_UNPROTECT();
    if(ok){ UF_UNPROTECT(); pushp(cx,g); return; }
    /* fall through to CPU */
  }
#endif
  Hdr*t=uf_mat_new(c,r,a->ety); UF_PROTECT(&t);
  for(uint64_t i=0;i<r;i++) for(uint64_t j=0;j<c;j++) uf_put_el(t,j*r+i,uf_el(a,i*c+j));
  UF_UNPROTECT(); UF_UNPROTECT(); pushp(cx,t);
}
static Hdr* uf_vec_norm(Cell*ph,const char*op);
/* (v15.1: the scalar- and array-prefixed arithmetic aliases were retired:
   they were parser aliases of the core add/sub/mul/div, which are
   themselves polymorphic over scalar, broadcast, and elementwise forms.) */
/* elementwise arr arr ops: length mismatch dies */
#define UF_VEOP(NAME,EXPR,RAWEXPR,ZERO_DIE) \
static void NAME(Ctx*cx){ Cell h2=pop(cx),h1=pop(cx); Hdr*a=uf_vec_norm(&h1,#NAME); UF_PROTECT((void**)(void*)&h1.i); Hdr*b=uf_vec_norm(&h2,#NAME); \
  if(a->len!=b->len)die(#NAME ": length mismatch"); \
  UF_PROTECT((void**)(void*)&h2.i); \
  uint64_t n=a->len; Hdr*r=uf_arr_like(a,n); UF_PROTECT(&r); \
  if(a->ety==1&&b->ety==1&&a->tag!=HT_MAT&&b->tag!=HT_MAT){ const double*A=(const double*)uf_data(a); const double*B=(const double*)uf_data(b); double*R=(double*)uf_data(r); for(uint64_t i=0;i<n;i++)R[i]=(RAWEXPR); } \
  else { \
  if(ZERO_DIE) for(uint64_t i=0;i<n;i++) if(uf_el(b,i)==0.0)die(#NAME ": zero divisor"); \
  for(uint64_t i=0;i<n;i++)uf_put_el(r,i,(EXPR)); } \
  UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT(); pushp(cx,r); }
UF_VEOP(op_vemax, uf_el(a,i)>uf_el(b,i)?uf_el(a,i):uf_el(b,i), A[i]>B[i]?A[i]:B[i], 0)
UF_VEOP(op_vemin, uf_el(a,i)<uf_el(b,i)?uf_el(a,i):uf_el(b,i), A[i]<B[i]?A[i]:B[i], 0)
/* comparisons: arr scalar -> bitmap */
static Bitmap* uf_bm_new(uint64_t nbits){ Bitmap*b=(Bitmap*)uf_gc_alloc(sizeof(Bitmap)+((nbits+63)/64)*8,0); b->tag=HT_BITMAP; b->len=nbits; b->esz=8; memset(b->words,0,((nbits+63)/64)*8); return b; }
