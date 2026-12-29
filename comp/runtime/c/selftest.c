/* selftest.c — unit tests for the C runtime's own helpers.
 *
 * Not part of any generated program (prelude.rs embeds only the NN_*.inc
 * fragments). comp/tests/runtime_check.sh compiles this file together with
 * the whole runtime and runs it. Every CHECK must hold; a failing check
 * prints its line and the process exits non-zero. A runtime `die` inside a
 * check aborts the run with its message, which is a failure as well.
 */
#include "prelude.c"

/* generated code defines nk_run; the runtime alone only needs the symbol */
void nk_run(Ctx*cx,long pc){(void)cx;(void)pc;}

static int failures=0, checks=0;
#define CHECK(cond) do{ checks++; if(!(cond)){ failures++; \
  fprintf(stderr,"FAIL selftest.c:%d: %s\n",__LINE__,#cond); } }while(0)
#define S(lit) uf_str_new(lit,sizeof(lit)-1)

int main(void){
    uf_gc_init();
    Cell tmp[8];
    /* ---- cells ---- */
    CHECK(uf_mki(42).tag==T_INT && uf_mki(42).i==42);
    CHECK(uf_mkf(2.5).tag==T_FLOAT && uf_f(uf_mkf(2.5))==2.5);
    CHECK(strcmp(uf_sptr(uf_to_string(uf_mki(-42))),"-42")==0);

    /* ---- numeric context (SPEC "Numeric context") ---- */
    CHECK(uf_i(uf_cadd(uf_mki(2),uf_mki(3)))==5);
    CHECK(uf_f(uf_cadd(uf_mki(2),uf_mkf(0.5)))==2.5);
    CHECK(uf_i(uf_csub(uf_mki(10),uf_mki(4)))==6);
    CHECK(uf_i(uf_cmul(uf_mki(6),uf_mki(7)))==42);
    CHECK(uf_i(uf_cdiv(uf_mki(7),uf_mki(2)))==3);            /* int division truncates */
    CHECK(uf_f(uf_cdiv(uf_mkf(7),uf_mkf(2)))==3.5);
    CHECK(uf_f(uf_cadd(S("5"),uf_mki(3)))==8.0);             /* "5" → 5 */
    CHECK(uf_f(uf_cadd(S("5"),S("3")))==8.0);                /* strings coerce by content */
    CHECK(uf_to_number(S("0x1A"))==26.0);
    CHECK(uf_to_number(S("  \t"))==0.0);                     /* whitespace → 0 */
    CHECK(isnan(uf_to_number(S("hello"))));                  /* non-numeric → NaN */
    CHECK(isnan(uf_to_number((Cell){T_FN,1234})));           /* a fn cell is never a number */
    CHECK(uf_to_number((Cell){T_BOOL,1})==1.0);
    CHECK(uf_to_number((Cell){T_BOOL,0})==0.0);

    /* ---- equality (SPEC "Equality") ---- */
    CHECK(uf_loose_eq(S("ab"),S("ab"))==1);                  /* two distinct cells, same content */
    CHECK(uf_loose_eq(S("ab"),S("ac"))==0);
    CHECK(uf_loose_eq(S("3"),uf_mki(3))==1);                 /* loose */
    CHECK(uf_loose_eq((Cell){T_PTR,0},uf_mki(0))==1);        /* null eq 0 */
    CHECK(uf_loose_eq(uf_mki(1),uf_mkf(1))==1);
    CHECK(uf_strict_eq(uf_mki(1),uf_mkf(1))==0);             /* strict: types must match */
    CHECK(uf_strict_eq((Cell){T_BOOL,1},uf_mki(1))==0);
    CHECK(uf_strict_eq(S("ab"),S("ab"))==1);

    /* ---- truthiness (SPEC "Truthiness") ---- */
    CHECK(uf_truthy(uf_mki(0))==0 && uf_truthy(uf_mki(1))==1);
    CHECK(uf_truthy(S(""))==0 && uf_truthy(S("a"))==1);
    CHECK(uf_truthy((Cell){T_PTR,0})==0);

    /* ---- the string hash: FNV-1a's step with the project's own offset basis
     * (1469598103934665603, not the standard 14695981039346656037). The C
     * runtime, the compiler's `parse::fnv64`, and the JS runtime all use it;
     * it decides dict slot order and the method-table hashes, so these
     * vectors pin it. (The standard basis would give
     * 0xaf63dc4c8601ec8c for "a".) ---- */
    CHECK(uf_fnv("a",1)==0x44bd8ad473cd9906ULL);
    CHECK(uf_fnv("foobar",6)==0x88fad7c0a8ff07f2ULL);

    /* ---- bloom: the two hashes are deterministic and distinct ---- */
    { uint64_t h1,h2,h1b,h2b;
      uf_bloom_hashes(uf_mki(7),&h1,&h2); uf_bloom_hashes(uf_mki(7),&h1b,&h2b);
      CHECK(h1==h1b && h2==h2b && h1!=h2); }

    /* ---- lists and sort ---- */
    { Dyn*d=uf_dyn_new(4); UF_PROTECT(&d);
      uf_dyn_push(&d,uf_mki(3)); uf_dyn_push(&d,uf_mki(1)); uf_dyn_push(&d,uf_mki(2));
      CHECK(d->len==3);
      uf_msort(d->data,tmp,0,d->len);
      CHECK(d->data[0].i==1 && d->data[1].i==2 && d->data[2].i==3);
      UF_UNPROTECT(); }

    /* ---- split leaves its source intact (v16.2.1) ---- */
    { Hdr* src=(Hdr*)(void*)S("a,b,c").i; UF_PROTECT(&src);
      pushc(main_cx,uf_mkp(src)); pushc(main_cx,S(","));
      op_split(main_cx);
      Cell l=pop(main_cx);
      Dyn*d=(Dyn*)(void*)l.i;
      CHECK(l.tag==T_PTR && ((Hdr*)(void*)l.i)->tag==HT_DYN);
      CHECK(d->len==3);
      CHECK(strcmp(uf_sptr(d->data[0]),"a")==0 && strcmp(uf_sptr(d->data[1]),"b")==0 && strcmp(uf_sptr(d->data[2]),"c")==0);
      CHECK(strcmp(uf_sbytes((Str*)src),"a,b,c")==0);        /* the source still reads whole */
      UF_UNPROTECT(); }

    /* ---- maps: a missing key is a miss, not a crash ---- */
    { Map*m=uf_map_new(); Cell out; UF_PROTECT(&m);
      CHECK(map_get(m,S("k"),&out)==0);
      CHECK(map_get(m,uf_mki(1),&out)==0);
      UF_UNPROTECT(); }

    fprintf(stderr,"selftest: %d checks, %d failed\n",checks,failures);
    return failures?1:0;
}
