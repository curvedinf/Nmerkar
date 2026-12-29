/* ================= zero-copy file access + streaming ================= */
/* MMAP: path -> str (read-only zero-copy; tag str, GC-registered, munmap'd
   when swept; falls back to an owned copy for page-aligned sizes so the
   NUL terminator never crosses the mapping) */
static void op_mmap(Ctx*cx){ if(!(uf_rt_cap(0)&&uf_rt_cap(1)))uf_rt_die(0,"op_mmap");
  Cell p=pop(cx);
  const char* path=uf_sptr(p);
  uf_fs_gate(path,0);
  int fd=open(path,O_RDONLY); if(fd<0)die("MMAP: cannot open file");
  struct stat sb; if(fstat(fd,&sb)<0){ close(fd); die("MMAP: stat failed"); }
  uint64_t n=(uint64_t)sb.st_size;
  if(n%4096==0){ /* no tail slack for the NUL: owned copy fallback */
    Str* s=(Str*)uf_gc_alloc(sizeof(Str)+n+1,0);
    s->tag=HT_STR; s->len=n; s->esz=1; s->mlen=0;
    ssize_t got=read(fd,s->data,n); close(fd);
    if(got<0)die("MMAP: read failed");
    s->len=(uint64_t)got; s->data[got]=0;
    pushp(cx,s); return;
  }
  /* last partial page zero-fills past EOF, so data[n]==0 for free */
  uint64_t flen=(n+4095)&~(uint64_t)4095;
  void* fm=mmap(0,flen,PROT_READ,MAP_PRIVATE,fd,0);
  close(fd);
  if(fm==MAP_FAILED)die("MMAP: map failed");
  Str* s=(Str*)uf_gc_alloc(sizeof(Str),0);
  s->tag=HT_STR; s->len=n; s->esz=1; s->mlen=flen; s->mdata=(const char*)fm;
  s->gc_flags|=GCF_MMAP;
  pushp(cx,s);
}
/* FEACH: path fn_addr ->  (fn: line -> cont; streamed; 0 stops early) */
static void op_feach(Ctx*cx){ if(!uf_rt_cap(0))uf_rt_die(0,"op_feach");
  Cell f=pop(cx),p=pop(cx);
  uf_fs_gate(uf_sptr(p),0);
  FILE* fp=fopen(uf_sptr(p),"r"); if(!fp)die("FEACH: cannot open file");
  char* line=0; size_t ncap=0; ssize_t m;
  while((m=getline(&line,&ncap,fp))>=0){
    while(m>0&&(line[m-1]=='\n'||line[m-1]=='\r'))line[--m]=0;
    Cell ls=uf_str_new(line,(size_t)m);
    pushc(cx,ls); uf_call_fn(cx,f,0,-1,1); Cell k=pop(cx);
    if(!uf_truthy(k))break;
  }
  free(line); fclose(fp);
}
/* FFOLD: path init fn_addr -> acc (fn: acc line -> acc) */
static void op_ffold(Ctx*cx){ if(!uf_rt_cap(0))uf_rt_die(0,"op_ffold");
  Cell f=pop(cx),acc=pop(cx),p=pop(cx);
  uf_fs_gate(uf_sptr(p),0);
  FILE* fp=fopen(uf_sptr(p),"r"); if(!fp)die("FFOLD: cannot open file");
  char* line=0; size_t ncap=0; ssize_t m;
  while((m=getline(&line,&ncap,fp))>=0){
    while(m>0&&(line[m-1]=='\n'||line[m-1]=='\r'))line[--m]=0;
    Cell ls=uf_str_new(line,(size_t)m);
    pushc(cx,acc); pushc(cx,ls); uf_call_fn(cx,f,0,-1,2); acc=pop(cx);
  }
  free(line); fclose(fp);
  pushc(cx,acc);
}
/* FSPLIT: path sep init fn_addr -> acc
   Streaming file read + split. Callback receives (acc, line_list) where
   line_list is a special field-list storing offsets into the line buffer.
   Access fields via FGET (field-list index -> str). Eliminates per-field
   GC allocations — only the line string and field-list are GC-managed. */
/* thread-local current fsplit state */
static _Thread_local char* uf_fsplit_line = 0;
static _Thread_local Hdr* uf_fsplit_parent = 0; /* GC line string for view tracing */
static _Thread_local int64_t uf_fsplit_offsets[256];
static _Thread_local int uf_fsplit_nfields = 0;
static void op_fsplit(Ctx*cx){ if(!uf_rt_cap(0))uf_rt_die(0,"op_fsplit");
  Cell f=pop(cx),acc=pop(cx),sep=pop(cx),p=pop(cx);
  uf_fs_gate(uf_sptr(p),0);
  FILE* fp=fopen(uf_sptr(p),"r"); if(!fp)die("FSPLIT: cannot open file");
  const char* E=uf_sptr(sep);
  if(!*E)die("FSPLIT: empty separator");
  size_t el=strlen(E);
  char* line=0; size_t ncap=0; ssize_t m;
  while((m=getline(&line,&ncap,fp))>=0){
    while(m>0&&(line[m-1]=='\n'||line[m-1]=='\r'))line[--m]=0;
    /* create GC line string (owns the data, parent for fget views) */
    Cell lc=uf_str_new(line,(size_t)m);
    uf_fsplit_parent=uf_gc_find((void*)lc.i);
    uf_fsplit_line=(char*)uf_sptr(lc);
    /* record field offsets + NUL-terminate in place */
    uf_fsplit_nfields=0;
    char* cur=uf_fsplit_line;
    while(uf_fsplit_nfields<128){
      char* sp=el==1?(char*)memchr(cur,E[0],strlen(cur)):strstr(cur,E);
      if(!sp){
        uf_fsplit_offsets[uf_fsplit_nfields*2]=(int64_t)(cur-uf_fsplit_line);
        uf_fsplit_offsets[uf_fsplit_nfields*2+1]=(int64_t)strlen(cur);
        uf_fsplit_nfields++;
        break;
      }
      *sp=0;
      uf_fsplit_offsets[uf_fsplit_nfields*2]=(int64_t)(cur-uf_fsplit_line);
      uf_fsplit_offsets[uf_fsplit_nfields*2+1]=(int64_t)(sp-cur);
      uf_fsplit_nfields++;
      cur=sp+el;
    }
    pushc(cx,acc); pushi(cx,uf_fsplit_nfields); uf_call_fn(cx,f,0,-1,2); acc=pop(cx);
  }
  free(line); fclose(fp);
  uf_fsplit_line=0; uf_fsplit_parent=0;
  pushc(cx,acc);
}
/* FGET: field_index -> str (zero-copy view into current fsplit line) */
static void op_fget(Ctx*cx){
  int64_t idx=pop(cx).i;
  if(idx<0||idx>=uf_fsplit_nfields)die("FGET: index out of bounds");
  int64_t off=uf_fsplit_offsets[idx*2], len=uf_fsplit_offsets[idx*2+1];
  Str* v=(Str*)uf_gc_alloc(sizeof(Str),0);
  v->tag=HT_STR; v->esz=1; v->len=(uint64_t)len; v->mlen=0;
  v->mdata=uf_fsplit_line+off; v->gc_parent=uf_fsplit_parent;
  pushp(cx,v);
}
/* FATOI: field_index -> int (parse field directly from line buffer, no alloc) */
static void op_fatoi(Ctx*cx){
  int64_t idx=pop(cx).i;
  if(idx<0||idx>=uf_fsplit_nfields)die("FATOI: index out of bounds");
  pushi(cx,(int64_t)strtoll(uf_fsplit_line+uf_fsplit_offsets[idx*2],0,10));
}
/* FATOF: field_index -> float (parse field directly, no alloc) */
static void op_fatof(Ctx*cx){
  int64_t idx=pop(cx).i;
  if(idx<0||idx>=uf_fsplit_nfields)die("FATOF: index out of bounds");
  pushf(cx,strtod(uf_fsplit_line+uf_fsplit_offsets[idx*2],0));
}
/* FSGET: field_idx offset len -> str_view (zero-alloc substring of a field) */
static void op_fsget(Ctx*cx){
  int64_t len=pop(cx).i, off=pop(cx).i, idx=pop(cx).i;
  if(idx<0||idx>=uf_fsplit_nfields)die("FSGET: index out of bounds");
  int64_t base=uf_fsplit_offsets[idx*2], flen=uf_fsplit_offsets[idx*2+1];
  if(off<0||len<0||off+len>flen)die("FSGET: out of bounds");
  Str* v=(Str*)uf_gc_alloc(sizeof(Str),0);
  v->tag=HT_STR; v->esz=1; v->len=(uint64_t)len; v->mlen=0;
  v->mdata=uf_fsplit_line+base+off; v->gc_parent=uf_fsplit_parent;
  pushp(cx,v);
}
/* FBYTE: field_idx offset -> int (single byte from field, no alloc) */
static void op_fbyte(Ctx*cx){
  int64_t off=pop(cx).i, idx=pop(cx).i;
  if(idx<0||idx>=uf_fsplit_nfields)die("FBYTE: index out of bounds");
  int64_t base=uf_fsplit_offsets[idx*2], flen=uf_fsplit_offsets[idx*2+1];
  if(off<0||off>=flen)die("FBYTE: out of bounds");
  pushi(cx,(uint8_t)uf_fsplit_line[base+off]);
}
/* ADDTO: dict key amount -> (dict[key] += amount; missing starts at 0) */
static void op_addto(Ctx*cx){
  Cell v=pop(cx),k=pop(cx),h=pop(cx); Map*m=(Map*)uf_handle(h,"ADDTO");
  Cell cur; if(map_get(m,k,&cur)) cur=uf_cadd(cur,v); else cur=v;
  map_put(m,k,cur);
}
/* FADDTO: dict field_idx amount -> (dict[field] += amount, no Str alloc)
   Hashes the raw field from the fsplit line buffer directly against
   stored Str keys — bypasses Cell/gc_find/Str allocation entirely. */
static void op_faddto(Ctx*cx){
  Cell v=pop(cx); int64_t idx=pop(cx).i; Cell h=pop(cx);
  Map*m=(Map*)uf_handle(h,"FADDTO");
  if(idx<0||idx>=uf_fsplit_nfields)die("FADDTO: field index out of bounds");
  const char* fk=uf_fsplit_line+uf_fsplit_offsets[idx*2];
  int64_t flen=uf_fsplit_offsets[idx*2+1];
  uint64_t fh=uf_fnv(fk,(uint64_t)flen);
  /* probe: compare raw bytes against stored Str keys */
  uint64_t i=fh%m->cap;
  for(;;){
    if(m->st[i]==0) break; /* not found */
    if(m->st[i]==1){
      Cell ek=m->keys[i];
      Hdr*eh=ek.tag==T_PTR?(Hdr*)(void*)ek.i:0;
      if(eh&&eh->tag==HT_STR&&eh->len==(uint64_t)flen&&
         memcmp(uf_sbytes((Str*)eh),fk,(size_t)flen)==0){
        if(m->vals[i].tag==T_INT&&v.tag==T_INT) m->vals[i].i+=v.i;
        else if(m->vals[i].tag==T_FLOAT&&v.tag==T_FLOAT) m->vals[i]=uf_mkf(uf_f(m->vals[i])+uf_f(v));
        else m->vals[i]=uf_cadd(m->vals[i],v);
        return; /* found: add */
      }
    }
    i=(i+1)%m->cap;
  }
  /* not found: copy the key so it survives beyond the callback */
  Str* sk2=(Str*)uf_gc_alloc(sizeof(Str)+flen+1,0);
  sk2->tag=HT_STR; sk2->esz=1; sk2->len=(uint64_t)flen; sk2->mlen=0;
  memcpy(sk2->data,fk,(size_t)flen); sk2->data[flen]=0;
  map_put(m,uf_mkp(sk2),v);
}
/* FINC: dict field_idx -> (dict[field] += 1, no Str alloc on repeat keys) */
static void op_finc(Ctx*cx){
  int64_t idx=pop(cx).i; Cell h=pop(cx);
  Map*m=(Map*)uf_handle(h,"FINC");
  if(idx<0||idx>=uf_fsplit_nfields)die("FINC: field index out of bounds");
  const char* fk=uf_fsplit_line+uf_fsplit_offsets[idx*2];
  int64_t flen=uf_fsplit_offsets[idx*2+1];
  uint64_t fh=uf_fnv(fk,(uint64_t)flen);
  uint64_t i=fh%m->cap;
  for(;;){
    if(m->st[i]==0) break;
    if(m->st[i]==1){
      Cell ek=m->keys[i];
      Hdr*eh=ek.tag==T_PTR?(Hdr*)(void*)ek.i:0;
      if(eh&&eh->tag==HT_STR&&eh->len==(uint64_t)flen&&
         memcmp(uf_sbytes((Str*)eh),fk,(size_t)flen)==0){
        if(m->vals[i].tag==T_INT) m->vals[i].i++;
        else m->vals[i]=uf_cadd(m->vals[i],uf_mki(1));
        return;
      }
    }
    i=(i+1)%m->cap;
  }
  Str* sk2=(Str*)uf_gc_alloc(sizeof(Str)+flen+1,0);
  sk2->tag=HT_STR; sk2->esz=1; sk2->len=(uint64_t)flen; sk2->mlen=0;
  memcpy(sk2->data,fk,(size_t)flen); sk2->data[flen]=0;
  map_put(m,uf_mkp(sk2),uf_mki(1));
}
/* FMATCH: path pat -> chan (producer thread streams matching lines, cap 64) */
typedef struct { Ring* r; char* path; char* pat; } UfFm;
static void* uf_fmatch_worker(void* arg){
  UfFm* g=(UfFm*)arg;
  FILE* fp=fopen(g->path,"r");
  if(fp){
    char* line=0; size_t ncap=0; ssize_t m; RxCap caps[10];
    while((m=getline(&line,&ncap,fp))>=0){
      while(m>0&&(line[m-1]=='\n'||line[m-1]=='\r'))line[--m]=0;
      if(rx_exec(g->pat,line,caps)){ Cell v=uf_str_new(line,(size_t)m); ring_enq(g->r,v); }
    }
    free(line); fclose(fp);
  }
  ring_close(g->r);
  free(g->path); free(g->pat); free(g);
  uf_gc_worker_leave();
  return 0;
}
static void op_fmatch(Ctx*cx){ if(!uf_rt_cap(0))uf_rt_die(0,"op_fmatch");
  Cell pat=pop(cx),p=pop(cx);
  uf_fs_gate(uf_sptr(p),0);
  Ring* r=uf_ring_new(64);
  UfFm* g=(UfFm*)malloc(sizeof(UfFm)); if(!g)die("out of memory");
  g->r=r; g->path=strdup(uf_sptr(p)); g->pat=strdup(uf_sptr(pat));
  uf_gc_worker_enter();
  pthread_t th; if(pthread_create(&th,0,uf_fmatch_worker,g)){ ring_close(r); die("FMATCH: thread"); }
  pthread_detach(th);
  pushp(cx,r);
}

