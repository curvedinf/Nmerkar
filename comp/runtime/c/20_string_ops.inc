/* ================= string ops ================= */
#ifdef _WIN32
static int uf_glob_match(const char* pat,const char* s){
  while(*pat){
    if(*pat=='*'){
      while(*pat=='*')pat++;
      if(!*pat)return 1;
      for(const char* t=s;;t++){ if(uf_glob_match(pat,t))return 1; if(!*t)break; }
      return 0;
    }
    if(*pat=='?'){ if(!*s)return 0; pat++; s++; continue; }
    if(*pat=='['){
      const char* cl; if(rx_cls_find(pat+1,&cl)){
        if(!*s)return 0;
        int neg=0; const char* p=pat+1;
        if(p<cl&&*p=='!'){ neg=1; p++; }
        int ok=0;
        while(p<cl){
          char lo=*p++;
          if(p<cl&&*p=='-'&&p+1<cl){ p++; char hi=*p++; if((unsigned char)*s>=(unsigned char)lo&&(unsigned char)*s<=(unsigned char)hi)ok=1; }
          else if(*s==lo)ok=1;
        }
        if(neg)ok=!ok;
        if(!ok)return 0;
        pat=cl+1; s++; continue;
      }
    }
    if(*pat=='\\'&&pat[1])pat++;
    if(*pat!=*s)return 0;
    if(!*s)return 0;
    pat++; s++;
  }
  return *s==0;
}
#endif
/* GLOB: str pat -> 0/1 */
static void op_glob(Ctx*cx){
  Cell pat=pop(cx),st=pop(cx);
#ifdef _WIN32
  pushi(cx,uf_glob_match(uf_sptr(pat),uf_sptr(st))?1:0);
#else
  pushi(cx,fnmatch(uf_sptr(pat),uf_sptr(st),0)==0?1:0);
#endif
}
/* SPLIT: str sep -> list (true zero-copy: NUL-terminate fields in-place) */
static void op_split(Ctx*cx){
  Cell sep=pop(cx),st=pop(cx);
  Hdr* parent = uf_gc_find((void*)st.i);
  const char* S; size_t slen;
  if(parent && parent->tag==HT_STR){
    Str* sp=(Str*)parent;
    S = (sp->mlen || sp->gc_parent) ? sp->mdata : sp->data;
    slen = sp->len;
  } else {
    S = uf_sptr(st); /* legacy raw char* */
    slen = S ? strlen(S) : 0;
  }
  const char* E=uf_sptr(sep);
  if(!S)die("SPLIT: not a string");
  if(!*E)die("SPLIT: empty separator");
  size_t el=strlen(E);
  /* The source string is left untouched. The pieces are still zero-copy
   * views, but into a private GC-managed copy of its bytes. (This used to
   * NUL-terminate each field in the caller's string, which the JavaScript
   * target never did, and which could not write into mmap'd file data.) */
  Hdr* own=(Hdr*)(void*)uf_str_new(S,slen).i; UF_PROTECT(&own);
  parent=own;
  char* cur=((Str*)own)->data;
  Dyn*d=uf_dyn_new(8); UF_PROTECT(&d);
  for(;;){
    char* m=strstr(cur,E);
    if(!m)break;
    *m=0; /* NUL-terminate the field in the private copy */
    Str* v=(Str*)uf_gc_alloc(sizeof(Str),0);
    v->tag=HT_STR; v->esz=1; v->len=(size_t)(m-cur); v->mlen=0;
    v->mdata=cur; v->gc_parent=parent; /* view: keep parent alive, own nothing */
    uf_dyn_push(&d,uf_mkp(v));
    cur=m+el;
  }
  size_t flen=strlen(cur);
  Str* v=(Str*)uf_gc_alloc(sizeof(Str),0);
  v->tag=HT_STR; v->esz=1; v->len=flen; v->mlen=0;
  v->mdata=cur; v->gc_parent=parent;
  uf_dyn_push(&d,uf_mkp(v));
  UF_UNPROTECT();
  pushp(cx,d);
}
/* JOIN: list sep -> str */
static void op_join(Ctx*cx){
  Cell sep=pop(cx),h=pop(cx);
  Hdr*a=uf_handle(h,"JOIN"); if(a->tag!=HT_DYN)die("JOIN: not a list");
  Dyn*d=(Dyn*)a;
  const char* E=uf_sptr(sep); size_t el=strlen(E);
  size_t cap=64; for(uint64_t i=0;i<d->len;i++)cap+=strlen(uf_sptr(d->data[i]))+el;
  char*out=(char*)uf_alloc(cap,0); size_t n=0;
  for(uint64_t i=0;i<d->len;i++){
    if(i){ memcpy(out+n,E,el); n+=el; }
    const char* s=uf_sptr(d->data[i]); size_t L=strlen(s); memcpy(out+n,s,L); n+=L;
  }
  out[n]=0; Cell r=uf_str_new(out,n); free(out); pushc(cx,r);
}
/* FIND: str sub -> idx (-1 on miss; byte index) */
static void op_find(Ctx*cx){
  Cell sub=pop(cx),st=pop(cx);
  const char* S=uf_sptr(st);
  const char* m=strstr(S,uf_sptr(sub));
  pushi(cx,m?m-S:-1);
}
/* REPL: str old new -> str' (literal, replace all) */
static void op_repl(Ctx*cx){
  Cell nw=pop(cx),old=pop(cx),st=pop(cx);
  const char* S=uf_sptr(st); const char* O=uf_sptr(old); const char* N=uf_sptr(nw);
  if(!*O)die("REPL: empty pattern");
  size_t ol=strlen(O),nl=strlen(N);
  size_t cap=strlen(S)+64,n=0; char*out=(char*)uf_alloc(cap,0);
  const char* cur=S;
  for(;;){
    const char* m=strstr(cur,O);
    if(!m)break;
    size_t pre=(size_t)(m-cur);
    while(n+pre+nl+1>cap){ cap*=2; out=(char*)realloc(out,cap); if(!out)die("out of memory"); }
    memcpy(out+n,cur,pre); n+=pre; memcpy(out+n,N,nl); n+=nl;
    cur=m+ol;
  }
  size_t tail=strlen(cur);
  while(n+tail+1>cap){ cap*=2; out=(char*)realloc(out,cap); if(!out)die("out of memory"); }
  memcpy(out+n,cur,tail); n+=tail;
  out[n]=0; Cell r=uf_str_new(out,n); free(out); pushc(cx,r);
}
/* TRIM: str -> str' */
static void op_trim(Ctx*cx){
  Cell st=pop(cx);
  const char* s=uf_sptr(st); size_t n=strlen(s);
  while(n>0&&isspace((unsigned char)s[0])){ s++; n--; }
  while(n>0&&isspace((unsigned char)s[n-1]))n--;
  pushc(cx,uf_str_new(s,n));
}
/* UP/DOWN: str -> str' (ASCII case) */
static void op_up(Ctx*cx){ Cell st=pop(cx); const char*s=uf_sptr(st); size_t n=strlen(s); char*r=(char*)uf_alloc(n+1,0); for(size_t i=0;i<n;i++)r[i]=(s[i]>='a'&&s[i]<='z')?(char)(s[i]-32):s[i]; r[n]=0; Cell c=uf_str_new(r,n); free(r); pushc(cx,c); }
static void op_down(Ctx*cx){ Cell st=pop(cx); const char*s=uf_sptr(st); size_t n=strlen(s); char*r=(char*)uf_alloc(n+1,0); for(size_t i=0;i<n;i++)r[i]=(s[i]>='A'&&s[i]<='Z')?(char)(s[i]+32):s[i]; r[n]=0; Cell c=uf_str_new(r,n); free(r); pushc(cx,c); }
/* STARTS/ENDS: str affix -> 0/1 */
static void op_starts(Ctx*cx){ Cell af=pop(cx),st=pop(cx); const char*s=uf_sptr(st); const char*a=uf_sptr(af); pushi(cx,strncmp(s,a,strlen(a))==0?1:0); }
static void op_ends(Ctx*cx){ Cell af=pop(cx),st=pop(cx); const char*s=uf_sptr(st); const char*a=uf_sptr(af); size_t ls=strlen(s),la=strlen(a); pushi(cx,(la<=ls&&strcmp(s+ls-la,a)==0)?1:0); }

/* ATOI/ATOF/ITOA/FTOA: explicit string<->number conversion */
static void op_atoi(Ctx*cx){ Cell s=pop(cx); pushi(cx,(int64_t)strtoll(uf_sptr(s),0,10)); }
static void op_atof(Ctx*cx){ Cell s=pop(cx); pushf(cx,strtod(uf_sptr(s),0)); }
static void op_itoa(Ctx*cx){ Cell n=pop(cx); char b[32]; snprintf(b,sizeof(b),"%lld",(long long)uf_i(n)); pushc(cx,uf_str_new(b,strlen(b))); }
static void op_ftoa(Ctx*cx){ Cell n=pop(cx); char b[32]; snprintf(b,sizeof(b),"%g",uf_f(n)); pushc(cx,uf_str_new(b,strlen(b))); }

