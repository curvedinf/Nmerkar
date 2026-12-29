/* ================= script I/O ================= */
/* SLURP: path -> str (whole file; not found/unreadable: dies) */
static void op_slurp(Ctx*cx){ if(!uf_rt_cap(0))uf_rt_die(0,"op_slurp");
  Cell p=pop(cx);
  uf_fs_gate(uf_sptr(p),0);
  FILE* f=fopen(uf_sptr(p),"rb"); if(!f)die("SLURP: cannot open file");
  char* b=uf_read_all(f); fclose(f);
  Cell r=uf_str_new(b,strlen(b)); free(b); pushc(cx,r);
}
/* WALK: path pattern -> list of file paths (recursive, sorted).
   Regular files whose basename matches the fnmatch pattern; directories
   are traversed but not returned; symlinked directories are not followed
   (find-like), so results never escape the root. The result Dyn is created
   and protected BEFORE any path string: a collection during a large walk
   must never sweep a cell reachable only from this C frame. Dyn growth
   reallocs outside the GC, so each string is rooted from the moment it is
   pushed — there is no unprotected window. */
#ifndef _WIN32
static int uf_walk_cmp(const void*a,const void*b){
  const char* x=uf_sptr(*(const Cell*)a); const char* y=uf_sptr(*(const Cell*)b);
  return strcmp(x,y);
}
static void uf_walk_rec(Dyn*d,const char*dir,const char*pat){
  DIR* dp=opendir(dir);
  if(!dp)return; /* unreadable subdirectory: skip, find-like (only the root dies) */
  struct dirent* de;
  while((de=readdir(dp))){
    if(!strcmp(de->d_name,".")||!strcmp(de->d_name,".."))continue;
    size_t ln=strlen(dir)+strlen(de->d_name)+2;
    char* full=(char*)malloc(ln); if(!full)die("out of memory");
    snprintf(full,ln,"%s/%s",dir,de->d_name);
    struct stat st;
    if(!lstat(full,&st)){
      if(S_ISDIR(st.st_mode)) uf_walk_rec(d,full,pat);
      else if(S_ISREG(st.st_mode)&&!fnmatch(pat,de->d_name,0)){
        uf_dyn_push(&d,uf_str_new(full,strlen(full)));
      }
    }
    free(full);
  }
  closedir(dp);
}
#endif
static void op_walk(Ctx*cx){ if(!uf_rt_cap(0))uf_rt_die(0,"op_walk");
#ifdef _WIN32
  (void)cx; die("WALK: not supported on this platform");
#else
  Cell pp=pop(cx), pc_=pop(cx); /* pattern on top, path below */
  const char* pat=uf_sptr(pp);
  if(!*pat)die("WALK: empty pattern — use * for all files");
  uf_fs_gate(uf_sptr(pc_),0);
  DIR* probe=opendir(uf_sptr(pc_)); if(!probe)die("WALK: cannot open directory"); closedir(probe);
  Dyn* d=uf_dyn_new(16); UF_PROTECT(&d);
  uf_walk_rec(d,uf_sptr(pc_),pat);
  if(d->len>1)qsort(d->data,(size_t)d->len,sizeof(Cell),uf_walk_cmp);
  UF_UNPROTECT(); pushp(cx,d);
#endif
}
/* SPIT: path str ->  (create/truncate; error: dies) */
static void op_spit(Ctx*cx){ if(!uf_rt_cap(1))uf_rt_die(1,"op_spit");
  Cell st=pop(cx),p=pop(cx);
  uf_fs_gate(uf_sptr(p),1);
  FILE* f=fopen(uf_sptr(p),"wb"); if(!f)die("SPIT: cannot open file");
  const char* s=uf_sptr(st); size_t n=strlen(s);
  if(n&&fwrite(s,1,n,f)!=n){ fclose(f); die("SPIT: write failed"); }
  fclose(f);
}
/* ARGV: -> list of strings */
static void op_argv(Ctx*cx){ if(!uf_rt_cap(7))uf_rt_die(7,"op_argv");
  Dyn* d=uf_dyn_new((uint64_t)nk_argc); UF_PROTECT(&d);
  char** av=(char**)nk_argv;
  for(int64_t i=0;i<nk_argc;i++){ Cell s=uf_str_new(av[i],strlen(av[i])); uf_dyn_push(&d,s); }
  UF_UNPROTECT(); pushp(cx,d);
}
/* HASARGS: -> int (1 if argv has >1 element, else 0) */
static void op_hasargs(Ctx*cx){ if(!uf_rt_cap(7))uf_rt_die(7,"op_hasargs");
  pushi(cx, nk_argc>1 ? 1 : 0);
}
/* ARGI: index -> int (argv[index] parsed as integer) */
static void op_argi(Ctx*cx){ if(!uf_rt_cap(7))uf_rt_die(7,"op_argi");
  int64_t idx=uf_i(pop(cx));
  if(idx<0||idx>=nk_argc) die("ARGI: index out of bounds");
  pushi(cx,(int64_t)strtoll(((char**)nk_argv)[idx],0,10));
}

