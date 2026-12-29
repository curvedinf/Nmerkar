/* ================= fmt / print / scan ================= */
static int uf_count(const char*f){ int c=0; for(;f&&*f;f++){ if(*f=='%'){ if(f[1]=='%'){ f++; } else { const char*q=f+1; while(*q&&strchr("-+ #0",*q))q++; c++; if(*q=='*')c++; } } } return c; }
static char* uf_fmt(const char*f,Cell*a,int n){
  size_t cap=256,bi=0; char*buf=(char*)uf_alloc(cap,0); int ai=0;
  for(const char*p=f;*p;){
    if(*p!='%'){ if(bi+2>cap){cap*=2;buf=(char*)realloc(buf,cap);} buf[bi++]=*p++; continue; }
    if(p[1]=='%'){ if(bi+2>cap){cap*=2;buf=(char*)realloc(buf,cap);} buf[bi++]='%'; p+=2; continue; }
    char d[48]; int di=0; d[di++]='%'; p++;
    while(*p&&strchr("-+ #0",*p)) d[di++]=*p++;
    if(*p=='*'){ p++; if(ai>=n) die("FMT: not enough args"); long w=(long)uf_i(a[ai++]); if(w<0){ d[di++]='-'; w=-w; } di+=snprintf(d+di,sizeof(d)-di-8,"%ld",w); }

    while(*p&&(isdigit((unsigned char)*p)||*p=='.')) d[di++]=*p++;
    while(*p&&strchr("hlLjzt",*p)) p++;
    char conv=*p?*p++:'d';
    if(ai>=n) die("FMT: not enough args");
    Cell ar=a[ai++];
    char tmp[128]; int tl=0;
    d[di]=0;
    switch(conv){
      case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': {
        { size_t l=strlen(d); d[l]='l'; d[l+1]='l'; d[l+2]=conv; d[l+3]=0; }
        tl=snprintf(tmp,sizeof(tmp),d,(unsigned long long)ar.i); break; }
      case 'c': { size_t l=strlen(d); d[l]=conv; d[l+1]=0; tl=snprintf(tmp,sizeof(tmp),d,(int)ar.i); break; }
      case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': {
        size_t l=strlen(d); d[l]=conv; d[l+1]=0;
        tl=snprintf(tmp,sizeof(tmp),d,uf_f(ar)); break; }
      case 's': { size_t l=strlen(d); d[l]=conv; d[l+1]=0;
        Cell str=uf_to_string(ar); const char* sv=uf_sptr(str);
        int need=snprintf(0,0,d,sv);
        while(bi+(size_t)need+1>cap){ cap*=2; buf=(char*)realloc(buf,cap); }
        snprintf(buf+bi,(size_t)need+1,d,sv);
        bi+=(size_t)need; continue; }
      case 'p': { size_t l=strlen(d); d[l]=conv; d[l+1]=0; tl=snprintf(tmp,sizeof(tmp),d,((void*)ar.i)); break; }
      default: die("FMT: unsupported directive");
    }
    if(tl<0) die("FMT failed");
    if((size_t)tl>sizeof(tmp)) tl=sizeof(tmp); /* clamp to actual bytes written */
    while(bi+(size_t)tl+1>cap){ cap*=2; buf=(char*)realloc(buf,cap); }
    memcpy(buf+bi,tmp,(size_t)tl); bi+=(size_t)tl;
  }
  buf[bi]=0; return buf;
}
static void op_fmt(Ctx*cx){ Cell f=pop(cx); int n=uf_count(uf_sptr(f)); Cell args[16]; if(n>16)die("FMT: too many args"); for(int k=n-1;k>=0;k--) args[k]=pop(cx); char*s=uf_fmt(uf_sptr(f),args,n); Cell r=uf_str_new(s,strlen(s)); free(s); pushc(cx,r); }
/* PRINT: v -> (smart recursive printer; top-level strings raw) */
static int uf_dbg_out = 0; /* 0 = stdout, 1 = stderr (the dbg op redirects) */
#define UFP(f,...) fprintf(uf_dbg_out?stderr:stdout,f,##__VA_ARGS__)
static void uf_print_cell(Cell c,int nested){
  if(c.tag==T_FLOAT){ double d=uf_fbits(c.i); if(isnan(d))UFP("NaN"); else UFP("%.17g",d); return; }
  if(c.tag==T_BOOL){ UFP(c.i?"true":"false"); return; }
  if(c.tag==T_INT){ UFP("%lld",(long long)c.i); return; }
  if(c.tag==T_FN){ UfFn*f=uf_fn(c); UFP("<fn %s/%d>",f->nm,f->ar); return; }
  if(c.tag==T_PTR && !c.i){ UFP("null"); return; }
  if(c.tag==T_PTR && c.i){
    Hdr*h=uf_gc_find((void*)c.i);
    if(!h){ UFP("<ptr %p>",(void*)c.i); return; }
    if(h->tag==HT_STR){
      const char*s=uf_sbytes((Str*)h);
      if(nested){
        UFP("\"");
        for(const char*p=s;*p;p++){
          if(*p=='"')UFP("\\\"");
          else if(*p=='\\')UFP("\\\\");
          else if(*p=='\n')UFP("\\n");
          else if(*p=='\t')UFP("\\t");
          else if(*p=='\r')UFP("\\r");
          else UFP("%c",*p);
        }
        UFP("\"");
      } else { UFP("%s",s); }
      return;
    }
    if(h->tag==HT_DYN){ Dyn*d=(Dyn*)h; UFP("["); for(uint64_t i=0;i<d->len;i++){ if(i)UFP(","); uf_print_cell(d->data[i],1); } UFP("]"); return; }
    if(h->tag==HT_ARR||h->tag==HT_TENSOR||h->tag==HT_MAT){ UFP("["); for(uint64_t i=0;i<h->len;i++){ if(i)UFP(","); uf_print_cell(uf_cidx(c,(int64_t)i),1); } UFP("]"); return; }
    if(h->tag==HT_MAP){ Map*m=(Map*)h; UFP("{"); int first=1; for(uint64_t i=0;i<m->cap;i++) if(m->st[i]==1){ if(!first)UFP(","); first=0; uf_print_cell(m->keys[i],1); UFP(":"); uf_print_cell(m->vals[i],1); } UFP("}"); return; }
    if(h->tag==HT_OBJ){ UFP("[object Object]"); return; }
    UFP("<%s>",h->tag==HT_BUF?"buf":h->tag==HT_RING?"chan":h->tag==HT_ATOM?"atom":h->tag==HT_ITER?"iter":h->tag==HT_BITMAP?"bitmap":h->tag==HT_BLOOM?"bloom":"object");
    return;
  }
  UFP("%lld",(long long)c.i);
}
static void op_print(Ctx*cx){ Cell v=pop(cx); uf_print_cell(v,0); printf("\n"); }
/* DBG: v -> v | peek-print the stack top to stderr: "dbg <site>: <value>" */
static void op_dbg(Ctx*cx){
  if(cx->sp<=0)die("dbg: empty stack");
  char buf[128]; uf_site(buf,sizeof buf,cx);
  uf_dbg_out=1;
  UFP("dbg %s: ",buf);
  uf_print_cell(cx->ds[cx->sp-1],0);
  UFP("\n");
  uf_dbg_out=0;
}
/* CHECK: v -> - | one-token assert: a falsy value dies "check failed" at this line */
static void op_check(Ctx*cx){ Cell v=pop(cx); if(!uf_truthy(v))die("check failed"); }
/* TIMER: - -> ns | monotonic clock, nanoseconds (int; only differences are meaningful) */
static void op_timer(Ctx*cx){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts); pushi(cx,(int64_t)ts.tv_sec*1000000000LL+(int64_t)ts.tv_nsec); }
/* MEMSTATS: - -> dict | GC stats {gc, objs, live, alloc} */
static void op_memstats(Ctx*cx){
  Map*m=uf_map_new(); UF_PROTECT((void**)(void*)&m);
  map_put(m,uf_str_new("gc",2),uf_mki((int64_t)atomic_load(&uf_gc_collections)));
  map_put(m,uf_str_new("objs",4),uf_mki((int64_t)uf_gc_setlen));
  map_put(m,uf_str_new("live",4),uf_mki((int64_t)atomic_load(&uf_gc_live)));
  map_put(m,uf_str_new("alloc",5),uf_mki((int64_t)atomic_load(&uf_gc_alloc_total)));
  pushp(cx,m);
}
/* SCAN: fmt -> list */
static void op_scan(Ctx*cx){
  Cell f=pop(cx); const char*p=uf_sptr(f); Dyn* dl=uf_dyn_new(8); UF_PROTECT(&dl); int n=0;
  for(;*p;p++){
    if(*p=='%'){
      if(p[1]=='%'){ p++; continue; }
      p++;
      while(*p&&strchr("-+ #0",*p)) p++;
      while(*p&&(isdigit((unsigned char)*p)||*p=='.')) p++;
      while(*p&&strchr("hlLjzt",*p)) p++;
      char conv=*p?*p:'\0';
      switch(conv){
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': {
          long long v; char dbuf[8]; dbuf[0]='%'; dbuf[1]='l'; dbuf[2]='l'; dbuf[3]=conv; dbuf[4]=0;
          if(fscanf(stdin,dbuf,&v)!=1){die("SCAN: input error");} uf_dyn_push(&dl,uf_mki((int64_t)v)); n++; break; }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': {
          double v; char dbuf[8]; dbuf[0]='%'; dbuf[1]='l'; dbuf[2]='f'; dbuf[3]=0;
          if(fscanf(stdin,dbuf,&v)!=1){die("SCAN: input error");} uf_dyn_push(&dl,uf_mkf(v)); n++; break; }
        case 's': {
          char*b=(char*)uf_alloc(1<<16,0);
          if(fscanf(stdin,"%65535s",b)!=1){die("SCAN: input error");} Cell r=uf_str_new(b,strlen(b)); free(b); uf_dyn_push(&dl,r); n++; break; }
        default: die("SCAN: unsupported directive");
      }
    } else if(isspace((unsigned char)*p)) {
      continue;
    } else {
      die("SCAN: literal text in format unsupported");
    }
  }
  uf_dyn_push(&dl,uf_mki((int64_t)n)); UF_UNPROTECT(); pushp(cx,dl);
}

