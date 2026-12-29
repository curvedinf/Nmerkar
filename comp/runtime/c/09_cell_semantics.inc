/* ================= cell semantics: stack ops, constructors, coercion, equality, arithmetic ================= */
static inline void pushc(Ctx*cx,Cell c){ if(cx->sp>=cx->dcap){char _b[128];snprintf(_b,sizeof(_b),"stack overflow in %s (sp=%ld, cap=%ld)",uf_cur_op,cx->sp,cx->dcap);die(_b);} cx->ds[cx->sp++]=c; }
static inline Cell uf_mki(int64_t v){ Cell c; c.tag=T_INT; c.i=v; return c; }
static inline Cell uf_mkb(int v){ Cell c; c.tag=T_BOOL; c.i=v!=0; return c; }
static inline Cell uf_mkp(void* v){ Cell c; c.tag=T_PTR; c.i=(int64_t)v; return c; }
static inline double uf_fbits(int64_t i){ union{int64_t i;double f;}u;u.i=i;return u.f; }
static inline int64_t uf_ibits(double f){ union{int64_t i;double f;}u;u.f=f;return u.i; }
static inline double uf_f(Cell c){ if(c.tag==T_FLOAT)return uf_fbits(c.i); if(c.tag==T_PTR&&c.i&&uf_is_str(c)) return strtod(uf_sptr(c),0); return (double)c.i; }
static inline int64_t uf_i(Cell c){ if(c.tag==T_PTR&&c.i&&uf_is_str(c)) return strtoll(uf_sptr(c),0,10); return c.i; }
static inline Cell uf_mkf(double v){ Cell c; c.tag=T_FLOAT; c.i=uf_ibits(v); return c; }
static inline Cell uf_fromf(double v){ return uf_mkf(v); }
static inline int uf_zero(Cell c){ return c.tag==T_FLOAT?(int64_t)uf_fbits(c.i)==0:c.i==0; }
/* ---- universal numeric coercion (uf_to_number) ---- */
static inline double uf_to_number(Cell c){
  if(c.tag==T_INT)return (double)c.i;
  if(c.tag==T_FLOAT)return uf_fbits(c.i);
  if(c.tag==T_PTR && c.i){
    Hdr*h=uf_gc_find((void*)c.i);
    if(h){
      if(h->tag==HT_DYN){
        Dyn*d=(Dyn*)h;
        if(d->len==0)return 0.0;
        if(d->len==1)return uf_to_number(d->data[0]);
        return NAN;
      }
      if(h->tag==HT_STR){
        const char*s=uf_sptr(c);
        /* empty / whitespace-only -> 0 (SPEC numeric-context table) */
        const char*q=s; while(isspace((unsigned char)*q))q++;
        if(!*q)return 0.0;
        char*end; double v=strtod(s,&end);
        if(end==s)return NAN;
        while(isspace((unsigned char)*end))end++;
        if(*end)return NAN;
        return v;
      }
    }
  }
  /* a fn cell is never a number: NaN on both targets (SPEC numeric-context
     * table) — it used to expose the code address here and read as 0 on the
     * JavaScript target, so `1 sq add` printed a plausible-looking number */
  if(c.tag==T_FN)return NAN;
  return (double)c.i;
}
/* ---- truthiness + loose/strict equality ---- */
static inline int uf_truthy(Cell c){
  if(c.tag==T_FLOAT){ double d=uf_fbits(c.i); return d!=0.0 && !isnan(d); }
  if(c.tag==T_INT || c.tag==T_BYTE || c.tag==T_BOOL)return c.i!=0;
  if(c.tag==T_FN)return 1;
  if(c.tag==T_PTR && c.i){
    Hdr*h=uf_gc_find((void*)c.i);
    if(h){
      if(h->tag==HT_STR)return h->len!=0;
      if(h->tag==HT_DYN)return ((Dyn*)h)->len!=0;
      if(h->tag==HT_MAP)return ((Map*)h)->len!=0;
      if(h->tag==HT_ARR||h->tag==HT_TENSOR||h->tag==HT_BITMAP||h->tag==HT_BLOOM||h->tag==HT_MAT)return h->len!=0;
      return 1;
    }
    /* Untracked non-null pointer (raw FFI handle: FILE*, malloc'd, ...):
       truthy per SPEC — falsy is only 0/""/null/NaN/empty collections. */
    return 1;
  }
  return 0;
}
/* FOR (v16.1): count-or-collection bounds. Returns the iteration count;
   *h names the ordered collection (list/array/tensor/matrix — element loop
   via uf_cidx) or NULL for a count loop. Strings coerce to int counts by
   content; anything else (dict, bitmap, bloom, ...) dies. */
static inline int64_t uf_for_bounds(Cell c,Hdr**h){*h=0;
  if(c.tag==T_INT)return c.i;
  if(c.tag==T_PTR&&c.i){Hdr*a=uf_gc_find((void*)c.i);
    if(a){
      if(a->tag==HT_DYN){*h=a;return (int64_t)((Dyn*)a)->len;}
      if(a->tag==HT_ARR||a->tag==HT_TENSOR||a->tag==HT_MAT){*h=a;return (int64_t)a->len;}
    }}
  if(uf_is_str(c)||c.tag==T_FLOAT)return uf_i(c);
  die("FOR: expected a count or an ordered collection (list/array/tensor)");
  return 0;
}
static inline int uf_loose_eq(Cell a,Cell b){
  if(a.tag==T_PTR && b.tag==T_PTR && a.i && b.i){
    Hdr*ha=uf_gc_find((void*)a.i); Hdr*hb=uf_gc_find((void*)b.i);
    if(ha && hb && ha->tag==HT_STR && hb->tag==HT_STR){
      if(ha->len!=hb->len)return 0;
      return memcmp(uf_sptr(a),uf_sptr(b),ha->len)==0;
    }
  }
  double x=uf_to_number(a), y=uf_to_number(b);
  return x==y;
}
static inline int uf_strict_eq(Cell a,Cell b){
  if(a.tag!=b.tag)return 0;
  if(a.tag==T_FLOAT)return a.i==b.i;
  if(a.tag==T_PTR && a.i && b.i){
    Hdr*ha=uf_gc_find((void*)a.i); Hdr*hb=uf_gc_find((void*)b.i);
    if(ha && hb && ha->tag==HT_STR && hb->tag==HT_STR){
      if(ha->len!=hb->len)return 0;
      return memcmp(uf_sptr(a),uf_sptr(b),ha->len)==0;
    }
  }
  return a.i==b.i;
}
/* ---- arithmetic primitives: scalar, ptr/str, array dispatch ---- */
static int uf_numarr(Cell c);
static Cell uf_poly_arith(Cell a,Cell b,int op,const char*opn);
static int uf_veccand(Cell c);
static Hdr* uf_arr_like(Hdr*a,uint64_t n);
static double uf_el(Hdr*a,uint64_t i);
static void uf_put_el(Hdr*a,uint64_t i,double d);
static int uf_is_arrish(Hdr*a){ return a->tag==HT_ARR||a->tag==HT_TENSOR||a->tag==HT_MAT; }
#ifdef NK_GPU
struct UFPC { int64_t n0,n1,n2,n3; double s; int64_t rev; };
static long uf_gpu_min(void);
static int uf_spv_index(const char*name);
static int uf_vk_run(int k,uint64_t n,const void*A,size_t asz,const void*B,size_t bsz,void*R,size_t rsz,struct UFPC pc);
#endif
static inline int uf_rawptr(Cell c){ return c.tag==T_PTR&&c.i&&!uf_gc_find((void*)c.i); }
/* pointer arithmetic is raw-pointer only; tracked strings coerce by content */
static inline Cell uf_cadd(Cell a,Cell b){ if(a.tag==T_PTR||b.tag==T_PTR){ if(uf_veccand(a)||uf_veccand(b))return uf_poly_arith(a,b,0,"add"); if(a.tag==T_INT&&uf_rawptr(b))return uf_mkp((void*)(a.i+b.i)); if(uf_rawptr(a)&&b.tag==T_INT)return uf_mkp((void*)(a.i+b.i)); } double x=uf_to_number(a),y=uf_to_number(b); if(isnan(x)||isnan(y))return uf_mkf(NAN); if(a.tag==T_INT&&b.tag==T_INT)return uf_mki(a.i+b.i); return uf_mkf(x+y); }
static inline Cell uf_csub(Cell a,Cell b){ if(a.tag==T_PTR||b.tag==T_PTR){ if(uf_veccand(a)||uf_veccand(b))return uf_poly_arith(a,b,1,"sub"); if(uf_rawptr(a)&&b.tag==T_INT)return uf_mkp((void*)(a.i-b.i)); } double x=uf_to_number(a),y=uf_to_number(b); if(isnan(x)||isnan(y))return uf_mkf(NAN); if(a.tag==T_INT&&b.tag==T_INT)return uf_mki(a.i-b.i); return uf_mkf(x-y); }
static inline Cell uf_cmul(Cell a,Cell b){ if(a.tag==T_INT&&a.i==1&&b.tag!=T_FLOAT&&!uf_veccand(b))return b; if(b.tag==T_INT&&b.i==1&&a.tag!=T_FLOAT&&!uf_veccand(a))return a; if(a.tag==T_PTR||b.tag==T_PTR){ if(uf_veccand(a)||uf_veccand(b))return uf_poly_arith(a,b,2,"mul"); } double x=uf_to_number(a),y=uf_to_number(b); if(isnan(x)||isnan(y))return uf_mkf(NAN); if(a.tag==T_INT&&b.tag==T_INT)return uf_mki(a.i*b.i); return uf_mkf(x*y); }
static inline Cell uf_cand(Cell a,Cell b){ return uf_mki(uf_i(a)&uf_i(b)); }
static inline Cell uf_cshr(Cell a,Cell b){ if(a.tag==T_FLOAT||b.tag==T_FLOAT||a.tag==T_PTR||b.tag==T_PTR)die("SHR: ints only"); if(b.i<0||b.i>=64)die("SHR: shift out of range"); return uf_mki((int64_t)((uint64_t)a.i>>b.i)); }
static inline Cell uf_cinc(Cell a){ double x=uf_to_number(a); if(isnan(x))return uf_mkf(NAN); if(a.tag==T_INT)return uf_mki(a.i+1); return uf_mkf(x+1.0); }
static inline Cell uf_cdec(Cell a){ double x=uf_to_number(a); if(isnan(x))return uf_mkf(NAN); if(a.tag==T_INT)return uf_mki(a.i-1); return uf_mkf(x-1.0); }
/* Division and remainder are *not* inlined by the C compiler. If they were,
   literal `1 0 div` would be constant-folded to an undefined (1/0) expression
   and the runtime zero-check / longjmp into try/retry would be bypassed. */
#ifdef __GNUC__
#define UF_NOINLINE __attribute__((noinline))
#else
#define UF_NOINLINE
#endif
static Cell UF_NOINLINE uf_cdiv(Cell a,Cell b){ if(a.tag==T_PTR||b.tag==T_PTR){ if(uf_veccand(a)||uf_veccand(b))return uf_poly_arith(a,b,3,"div"); } double x=uf_to_number(a),y=uf_to_number(b); if(isnan(x)||isnan(y))return uf_mkf(NAN); if(y==0.0)die("DIV: division by zero"); if(a.tag==T_INT&&b.tag==T_INT)return uf_mki(a.i/b.i); return uf_mkf(x/y); }
static Cell UF_NOINLINE uf_crem(Cell a,Cell b){ double x=uf_to_number(a),y=uf_to_number(b); if(isnan(x)||isnan(y))return uf_mkf(NAN); if(y==0.0)die("REM: division by zero"); if(a.tag==T_INT&&b.tag==T_INT)return uf_mki(a.i%b.i); return uf_mkf(fmod(x,y)); }
static inline Cell uf_clt(Cell a,Cell b){ double x=uf_to_number(a),y=uf_to_number(b); return uf_mki(isnan(x)||isnan(y)?0:(x<y?1:0)); }
static inline Cell uf_cgt(Cell a,Cell b){ double x=uf_to_number(a),y=uf_to_number(b); return uf_mki(isnan(x)||isnan(y)?0:(x>y?1:0)); }
static inline Cell uf_clte(Cell a,Cell b){ double x=uf_to_number(a),y=uf_to_number(b); return uf_mki(isnan(x)||isnan(y)?0:(x<=y?1:0)); }
static inline Cell uf_cgte(Cell a,Cell b){ double x=uf_to_number(a),y=uf_to_number(b); return uf_mki(isnan(x)||isnan(y)?0:(x>=y?1:0)); }
static inline Cell uf_ceq(Cell a,Cell b){ return uf_mki(uf_loose_eq(a,b)?1:0); }
static inline Cell uf_cnot(Cell a){ return uf_mki(uf_truthy(a)?0:1); }
static inline Cell uf_cor(Cell a,Cell b){ return uf_mki(a.i|b.i); }
static inline Cell uf_cxor(Cell a,Cell b){ return uf_mki(a.i^b.i); }
static inline Cell uf_cvget(Cell h,int64_t idx){ Hdr*a=(Hdr*)h.i; char*dt=uf_data(a); if(a->ety==1)return uf_mkf(((double*)dt)[idx]); if(a->ety==T_BOOL)return uf_mkb(((uint8_t*)dt)[idx]); if(a->ety==3)return uf_mki((int64_t)((uint8_t*)dt)[idx]); return uf_mki(((int64_t*)dt)[idx]); }
static inline void uf_cvset(Cell h,int64_t idx,Cell v){ Hdr*a=(Hdr*)h.i; char*dt=uf_data(a); if(a->ety==1)((double*)dt)[idx]=uf_f(v); else if(a->ety==T_BOOL)((uint8_t*)dt)[idx]=(uint8_t)uf_truthy(v); else if(a->ety==3)((uint8_t*)dt)[idx]=(uint8_t)v.i; else ((int64_t*)dt)[idx]=v.i; }

/* ---- string access: every core string is a tag-9 Str object; raw char*
   from IMPORTed C functions is still accepted (legacy ptr) ---- */
static int uf_is_str(Cell c){ if(c.tag!=T_PTR||!c.i)return 0; Hdr*h=uf_gc_find((void*)c.i); return h&&h->tag==HT_STR; }
static const char* uf_sbytes(Str*s){ return (s->mlen||s->gc_parent)?s->mdata:s->data; }
static const char* uf_sptr(Cell c){ if(c.tag==T_PTR&&c.i){ Hdr*h=uf_gc_find((void*)c.i); if(h&&h->tag==HT_STR){ Str*s=(Str*)h; return (s->mlen||s->gc_parent)?s->mdata:s->data; } if(h&&h->tag==HT_BUF){ return h->data; } return (const char*)c.i; /* raw ptr from malloc/FFI */ } if(c.tag==T_INT&&c.i>(int64_t)65536) return (const char*)c.i; if(c.tag==T_INT&&!c.i) return (const char*)0; die("expected string, got non-pointer cell"); }
static int64_t uf_slen(Cell c){ if(c.tag==T_PTR&&c.i){ Hdr*h=uf_gc_find((void*)c.i); if(h&&h->tag==HT_STR)return (int64_t)h->len; } return (int64_t)strlen((const char*)c.i); }
static Cell uf_str_new(const char* s, size_t n){
  Str* r=(Str*)uf_gc_alloc(sizeof(Str)+n+1,0);
  r->tag=HT_STR; r->len=n; r->esz=1; r->mlen=0;
  memcpy(r->data,s,n); r->data[n]=0;
  return uf_mkp(r);
}
static Cell uf_str_dup(Cell c){ const char* s=uf_sptr(c); return uf_str_new(s,strlen(s)); }
static void* uf_alloc(size_t sz,int align); /* forward decl for string coercion */
/* universal string coercion */
static Cell uf_to_string(Cell c){
  char tmp[64];
  if(c.tag==T_FLOAT){ double d=uf_fbits(c.i); if(isnan(d)) return uf_str_new("NaN",3); snprintf(tmp,sizeof(tmp),"%.17g",d); return uf_str_new(tmp,strlen(tmp)); }
  if(c.tag==T_BOOL){ return c.i?uf_str_new("true",4):uf_str_new("false",5); }
  if(c.tag==T_INT){ snprintf(tmp,sizeof(tmp),"%lld",(long long)c.i); return uf_str_new(tmp,strlen(tmp)); }
  if(c.tag==T_PTR && !c.i) return uf_str_new("null",4);
  if(c.tag==T_PTR && c.i){
    Hdr*h=uf_gc_find((void*)c.i);
    if(h){
      if(h->tag==HT_STR){ return uf_str_new(uf_sbytes((Str*)h),h->len); }
      if(h->tag==HT_DYN){
        Dyn*d=(Dyn*)h; size_t cap=16,n=0; char*b=(char*)uf_alloc(cap,0);
        for(uint64_t i=0;i<d->len;i++){
          if(i){ while(n+1>=cap){cap*=2;b=(char*)realloc(b,cap);} b[n++]=','; }
          Cell cs=uf_to_string(d->data[i]); const char*p=uf_sptr(cs); size_t l=strlen(p);
          while(n+l+1>cap){ cap*=2; b=(char*)realloc(b,cap); }
          memcpy(b+n,p,l); n+=l;
        }
        b[n]=0; Cell r=uf_str_new(b,n); free(b); return r;
      }
      if(h->tag==HT_MAP||h->tag==HT_OBJ) return uf_str_new("[object Object]",15);
    }
  }
  snprintf(tmp,sizeof(tmp),"%lld",(long long)c.i); return uf_str_new(tmp,strlen(tmp));
}

/* arr element access honors ety: 0 int (8B), 1 float (8B), 3 byte (1B), 21 bool (1B) */
static inline Cell uf_cidx(Cell h,int64_t ix){ Hdr*a=(Hdr*)h.i; if(ix<0||(uint64_t)ix>=a->len)die("index out of bounds"); char*dt=uf_data(a); if(a->tag==HT_DYN)return ((Cell*)dt)[ix]; if(a->ety==T_BOOL)return uf_mkb(((uint8_t*)dt)[ix]); if(a->ety==3)return uf_mki((int64_t)((uint8_t*)dt)[ix]); if(a->ety==1)return uf_mkf(((double*)dt)[ix]); return uf_mki(((int64_t*)dt)[ix]); }
static inline void uf_cseti(Cell h,int64_t ix,Cell v){ Hdr*a=(Hdr*)h.i; if(ix<0||(uint64_t)ix>=a->len)die("index out of bounds"); char*dt=uf_data(a); if(a->tag==HT_DYN){((Cell*)dt)[ix]=v;return;} if(a->ety==T_BOOL){((uint8_t*)dt)[ix]=(uint8_t)uf_truthy(v);return;} if(a->ety==3){((uint8_t*)dt)[ix]=(uint8_t)v.i;return;} if(a->ety==1){((double*)dt)[ix]=uf_f(v);return;} ((int64_t*)dt)[ix]=v.i; }
static inline void pushi(Ctx*cx,int64_t v){ pushc(cx,uf_mki(v)); }
static inline void pushf(Ctx*cx,double v){ pushc(cx,uf_mkf(v)); }
static inline void pushp(Ctx*cx,void* v){ pushc(cx,uf_mkp(v)); }
static inline Cell pop(Ctx*cx){ if(cx->sp<=0){char _b[128];snprintf(_b,sizeof(_b),"stack underflow in %s (sp=%ld)",uf_cur_op,cx->sp);die(_b);} return cx->ds[--cx->sp]; }
