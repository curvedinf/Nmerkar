/* ================= capability discovery ================= */
/* CAP: name -> 0/1. Pseudo-caps: fs.workspace (a workspace restriction is
   active), compute (GPU offload permitted). Never sandbox-gated itself. */
static void op_cap(Ctx*cx){
  Cell n=pop(cx);
  const char* s=uf_sptr(n);
  if(!strcmp(s,"fs.workspace")){ pushi(cx,(uf_sb_on&&uf_ws_nroots>0)?1:0); return; }
  if(!strcmp(s,"compute")){ pushi(cx,1); return; }
  long i=uf_cap_index(s);
  if(i<0)die("CAP: unknown capability (valid: fs.read fs.write proc ffi.use ffi.import raw.syscall raw.mem host.argv fs.workspace compute)");
  pushi(cx,uf_rt_cap(i));
}
/* CAPS: -> dict {policy, <each capability>, fs.workspace, workspace, modules, device} */
static void op_caps(Ctx*cx){
  Map* d=uf_map_new(); UF_PROTECT(&d);
  map_put(d,uf_str_new("policy",6),uf_str_new(uf_sb_policy,strlen(uf_sb_policy)));
  for(int i=0;i<8;i++)
    map_put(d,uf_str_new(uf_cap_names[i],strlen(uf_cap_names[i])),uf_mki(uf_rt_cap(i)));
  map_put(d,uf_str_new("fs.workspace",12),uf_mki((uf_sb_on&&uf_ws_nroots>0)?1:0));
  map_put(d,uf_str_new("device",6),uf_str_new(uf_device,strlen(uf_device)));
  {
    Dyn* ws=uf_dyn_new((uint64_t)(uf_ws_nroots>0?(uint64_t)uf_ws_nroots:1)); UF_PROTECT(&ws);
    for(long i=0;i<uf_ws_nroots;i++)
      uf_dyn_push(&ws,uf_str_new(uf_ws_roots[i],strlen(uf_ws_roots[i])));
    Cell wc; wc.tag=T_PTR; wc.i=(int64_t)(void*)ws;
    map_put(d,uf_str_new("workspace",9),wc);
    UF_UNPROTECT();
  }
  {
    Dyn* ms=uf_dyn_new(8); UF_PROTECT(&ms);
    if(uf_mod_allow_n<0){
      Cell sc=uf_str_new("*",1);
      uf_dyn_push(&ms,sc);
    } else {
      for(long i=0;i<uf_mod_allow_n;i++)
        uf_dyn_push(&ms,uf_str_new(uf_mod_allow[i],strlen(uf_mod_allow[i])));
    }
    Cell mc; mc.tag=T_PTR; mc.i=(int64_t)(void*)ms;
    map_put(d,uf_str_new("modules",7),mc);
    UF_UNPROTECT();
  }
  UF_UNPROTECT();
  Cell rc; rc.tag=T_PTR; rc.i=(int64_t)(void*)d;
  pushc(cx,rc);
}

