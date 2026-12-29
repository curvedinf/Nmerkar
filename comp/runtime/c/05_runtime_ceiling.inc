/* ================= runtime ceiling (packages, phase 3) =================
   uf_sb_caps is the compile-time ceiling (baked). NK_CAP_CEILING — a
   comma-separated list of capabilities to allow, or empty to allow none —
   restricts further at exec time and may only restrict. The effective
   runtime truth is uf_rt_cap(): gated ops check it and die loudly; `cap`
   and `caps` report it so packages can degrade deliberately. */
long uf_rt_mask[8]={1,1,1,1,1,1,1,1};
static int uf_rt_cap(long i){ return uf_sb_caps[i]&&uf_rt_mask[i]; }
static void uf_rt_die(long i,const char*op){
  char m[256]; snprintf(m,sizeof m,"cap denied: %s (runtime ceiling) in %s",uf_cap_names[i],op); die(m);
}
static void uf_rt_ceiling(void){
  const char*e=getenv("NK_CAP_CEILING");
  if(!e)return;
  { int i; for(i=0;i<8;i++)uf_rt_mask[i]=0; }
  if(!*e)return;
  {
    char buf[512]; snprintf(buf,sizeof buf,"%s",e);
    char*t=strtok(buf,",");
    while(t){ long i=uf_cap_index(t); if(i>=0)uf_rt_mask[i]=1; t=strtok(0,","); }
  }
}
/* startup validation: a package's required capability denied for this run
   dies before any work happens (baked into main by c_bake) */
static void uf_req_one(const char*pkg,long i){
  if(!uf_rt_cap(i)){
    char m[512];
    snprintf(m,sizeof m,"package %s requires capability %s — denied by the runtime ceiling (NK_CAP_CEILING)",pkg,uf_cap_names[i]);
    die(m);
  }
}
/* SEND miss: house-style die naming the method (when any implementation
   exists anywhere) and the receiver's type key */
static void uf_die_send(const char* nm, int64_t mid, int64_t tk){
  char m[256];
  if(nm) snprintf(m,sizeof m,"SEND: no method `%s` for this value's type (type key %lld)",nm,(long long)tk);
  else snprintf(m,sizeof m,"SEND: no method with selector hash %lld for this value's type (type key %lld)",(long long)mid,(long long)tk);
  die(m);
}

/* sandbox workspace gate: resolve the path (its parent for not-yet-existing
   write targets) and require it under a workspace root. No-op when the
   sandbox or workspace enforcement is off. */
static void uf_fs_gate(const char* path,int write){
  (void)write;
  if(!uf_sb_on||uf_ws_nroots<=0)return;
  char buf[4096],pbuf[4096],msg[8192];
  const char* r=realpath(path,buf);
  if(!r){
    snprintf(pbuf,sizeof(pbuf),"%s",path);
    char* slash=strrchr(pbuf,'/');
    if(slash&&slash!=pbuf)*slash=0;
    else if(!slash)snprintf(pbuf,sizeof(pbuf),".");
    r=realpath(pbuf,buf);
  }
  if(r){
    for(long i=0;i<uf_ws_nroots;i++){
      size_t rl=strlen(uf_ws_roots[i]);
      if(strncmp(r,uf_ws_roots[i],rl)==0&&(r[rl]=='/'||r[rl]==0))return;
    }
  }
  int n=snprintf(msg,sizeof(msg),"sandbox: path '%s' (resolved '%s') is outside the workspace roots (policy '%s'): ",
                 path,r?r:"?",uf_sb_policy);
  for(long i=0;i<uf_ws_nroots&&n>0&&n<(int)sizeof(msg)-256;i++)
    n+=snprintf(msg+n,sizeof(msg)-n,"%s%s",i?", ":"",uf_ws_roots[i]);
  die(msg);
}

