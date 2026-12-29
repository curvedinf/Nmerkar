/* ================= vector ops + bitmap masks ================= */
static double uf_el(Hdr*a,uint64_t i){ char*dt=uf_data(a); if(a->ety==1)return ((double*)dt)[i]; if(a->ety==3||a->ety==T_BOOL)return (double)((uint8_t*)dt)[i]; return (double)((int64_t*)dt)[i]; }
static void uf_put_el(Hdr*a,uint64_t i,double d){ char*dt=uf_data(a); if(a->ety==1)((double*)dt)[i]=d; else if(a->ety==T_BOOL)((uint8_t*)dt)[i]=(uint8_t)(d!=0.0&&!isnan(d)); else if(a->ety==3)((uint8_t*)dt)[i]=(uint8_t)d; else ((int64_t*)dt)[i]=(int64_t)d; }
static Hdr* uf_gc_tensor_new(uint64_t n){ Hdr*r=(Hdr*)uf_gc_arr_block_t((size_t)n*8,HT_TENSOR); r->tag=HT_TENSOR; r->len=n; r->esz=8; r->ety=1; return r; }
static Hdr* uf_arr_like(Hdr*a,uint64_t n){
  /* HT_MAT: esz is rows, not element bytes — derive byte size from ety */
  uint64_t nb=(a->tag==HT_MAT)?(n*((a->ety==3||a->ety==T_BOOL)?1:8)):(n*a->esz);
  /* data is fully overwritten by every caller (elementwise ops, memcpy) — no zero-fill */
  Hdr*r=(Hdr*)uf_gc_arr_block_t(nb,a->tag); r->tag=a->tag; r->len=n; r->esz=a->esz; r->ety=a->ety; return r;
}

