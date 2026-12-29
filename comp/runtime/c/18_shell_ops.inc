/* ================= shell ops ================= */
/* SH (merged SH+SHX): cmd -> out err status (always captures both streams
   as fresh strings; status on top: -1 spawn failure, 128+signal) */
/* SH result capture, shared by the string and argv forms: fork + exec with
   stdout on a pipe and stderr on a tmpfile, then [stdout, stderr, status].
   The result Dyn is protected BEFORE any cell is created — a collection
   during a large-output string alloc must never sweep a cell that is only
   reachable from this C frame (each cell is pushed the moment it exists,
   and the Dyn is pre-sized so the pushes themselves do not allocate). */
#ifndef _WIN32
static Dyn* uf_sh_capture_exec(const char* path, char*const argv[], int use_execvp){
  int pfd[2]; if(pipe(pfd))die("SH: pipe");
  FILE* ef=tmpfile(); if(!ef)die("SH: tmpfile");
  pid_t pid=fork();
  if(pid<0)die("SH: fork");
  if(pid==0){
    close(pfd[0]);
    if(dup2(pfd[1],1)<0)_exit(127);
    if(dup2(fileno(ef),2)<0)_exit(127);
    if(use_execvp) execvp(path,argv);
    else execl("/bin/sh","sh","-c",path,(char*)0);
    _exit(127);
  }
  close(pfd[1]);
  FILE* f=fdopen(pfd[0],"r"); if(!f)die("SH: fdopen");
  char*out=uf_read_all(f); fclose(f);
  int rs=0; waitpid(pid,&rs,0);
  int st=uf_wait_status(rs);
  rewind(ef); char*err=uf_read_all(ef); fclose(ef);
  Dyn* shd=uf_dyn_new(3); UF_PROTECT(&shd);
  uf_dyn_push(&shd,uf_str_new(out,strlen(out))); free(out);
  uf_dyn_push(&shd,uf_str_new(err,strlen(err))); free(err);
  uf_dyn_push(&shd,uf_mki((int64_t)st));
  UF_UNPROTECT(); return shd;
}
#endif
static void op_sh(Ctx*cx){ if(!uf_rt_cap(2))uf_rt_die(2,"op_sh");
  Cell c=pop(cx);
  /* list form: argv exec — no /bin/sh, no quoting */
  Hdr* ha=c.tag==T_PTR&&c.i?uf_gc_find((void*)c.i):0;
  if(ha&&ha->tag==HT_DYN){
#ifdef _WIN32
    die("SH: argv list form is not supported on this platform — pass a command string");
#else
    Dyn*d=(Dyn*)ha;
    if(d->len==0)die("SH: empty argv");
    char**av=(char**)malloc((size_t)(d->len+1)*sizeof(char*)); if(!av)die("out of memory");
    for(uint64_t k=0;k<d->len;k++){
      Hdr*e=d->data[k].tag==T_PTR&&d->data[k].i?uf_gc_find((void*)d->data[k].i):0;
      if(!e||e->tag!=HT_STR){ free(av); die("SH: argv list must contain only strings"); }
      av[k]=(char*)uf_sptr(d->data[k]);
    }
    av[d->len]=0;
    Dyn* r=uf_sh_capture_exec(av[0],av,1); free(av); pushp(cx,r); return;
#endif
  }
  const char*cmd=uf_sptr(c);
#ifdef _WIN32
  char tmp[256]; tmpnam(tmp);
  char*full=(char*)uf_alloc(strlen(cmd)+strlen(tmp)+8,0);
  sprintf(full,"%s 2>%s",cmd,tmp);
  FILE* f=_popen(full,"r"); if(!f){ Dyn* shd=uf_dyn_new(3); UF_PROTECT(&shd);
    uf_dyn_push(&shd,uf_str_new("",0)); uf_dyn_push(&shd,uf_str_new("",0)); uf_dyn_push(&shd,uf_mki(-1));
    UF_UNPROTECT(); pushp(cx,shd); return; }
  char*out=uf_read_all(f); int st=uf_wait_status(_pclose(f));
  FILE* ef=fopen(tmp,"r"); char*err;
  if(ef){ err=uf_read_all(ef); fclose(ef); remove(tmp); } else err=uf_alloc(1,0),err[0]=0;
  Dyn* shd=uf_dyn_new(3); UF_PROTECT(&shd);
  uf_dyn_push(&shd,uf_str_new(out,strlen(out)));
  uf_dyn_push(&shd,uf_str_new(err,strlen(err)));
  uf_dyn_push(&shd,uf_mki((int64_t)st));
  UF_UNPROTECT(); free(out); free(err); free(full); pushp(cx,shd);
#else
  pushp(cx,uf_sh_capture_exec(cmd,0,0));
#endif
}
/* SHP: cmd -> chan (worker thread streams stdout lines, closes chan at exit) */
typedef struct { Ring* r; char* cmd; } UfShp;
static void* uf_shp_worker(void*arg){
  UfShp* g=(UfShp*)arg;
#ifdef _WIN32
  FILE* f=_popen(g->cmd,"r");
#else
  FILE* f=popen(g->cmd,"r");
#endif
  if(f){
#ifdef _WIN32
    char line[16384];
    while(fgets(line,sizeof(line),f)){ size_t m=strlen(line); while(m>0&&(line[m-1]=='\n'||line[m-1]=='\r'))line[--m]=0; Cell v=uf_str_new(line,m); ring_enq(g->r,v); }
    _pclose(f);
#else
    char*line=0; size_t ncap=0; ssize_t m;
    while((m=getline(&line,&ncap,f))>=0){ while(m>0&&(line[m-1]=='\n'||line[m-1]=='\r'))line[--m]=0; Cell v=uf_str_new(line,(size_t)m); ring_enq(g->r,v); }
    free(line); pclose(f);
#endif
  }
  ring_close(g->r);
  free(g);
  uf_gc_worker_leave();
  return 0;
}
static void op_shp(Ctx*cx){ if(!uf_rt_cap(2))uf_rt_die(2,"op_shp");
  Cell c=pop(cx);
  Ring*r=uf_ring_new(64);
  UfShp* g=(UfShp*)malloc(sizeof(UfShp)); if(!g)die("out of memory"); g->r=r; g->cmd=strdup(uf_sptr(c));
  uf_gc_worker_enter();
  pthread_t th; if(pthread_create(&th,0,uf_shp_worker,g)){ ring_close(r); die("SHP: thread"); }
  pthread_detach(th);
  pushp(cx,r);
}
/* EXEC: list -> status (argv list, no shell) */
static void op_exec(Ctx*cx){ if(!uf_rt_cap(2))uf_rt_die(2,"op_exec");
  Cell h=pop(cx); Hdr*a=uf_handle(h,"EXEC"); if(a->tag!=HT_DYN)die("EXEC: not a list");
  Dyn*d=(Dyn*)a;
  if(d->len==0)die("EXEC: empty argv");
  char**argv=(char**)malloc((d->len+1)*sizeof(char*)); if(!argv)die("out of memory");
  for(uint64_t i=0;i<d->len;i++)argv[i]=(char*)uf_sptr(d->data[i]);
  argv[d->len]=0;
#ifdef _WIN32
  intptr_t r=_spawnvp(_P_WAIT,argv[0],(const char* const*)argv);
  int st=(r==-1)?-1:(int)r;
#else
  pid_t pid=fork();
  if(pid<0)die("EXEC: fork");
  if(pid==0){ execvp(argv[0],argv); _exit(127); }
  int rs=0; waitpid(pid,&rs,0); int st=uf_wait_status(rs);
#endif
  free(argv); pushi(cx,st);
}

