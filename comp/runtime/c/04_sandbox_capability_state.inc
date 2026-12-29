/* ================= sandbox capability state =================
   Defaults are unrestricted; the compiler bakes assignments into main()
   (see sandbox::c_bake). uf_sb_caps order mirrors CAP_NAMES in sandbox.rs:
   fs.read fs.write proc ffi.use ffi.import raw.syscall raw.mem host.argv */
long uf_sb_on=0;
const char* uf_sb_policy="none";
long uf_sb_caps[8]={1,1,1,1,1,1,1,1};
const char* uf_ws_roots[16]; long uf_ws_nroots=0;
const char* uf_device="auto";
const char* uf_mod_allow[32]; long uf_mod_allow_n=-1; /* -1 = all modules allowed */
const char* uf_mod_deny[32]; long uf_mod_deny_n=0;
static const char* uf_cap_names[8]={"fs.read","fs.write","proc","ffi.use","ffi.import","raw.syscall","raw.mem","host.argv"};
static long uf_cap_index(const char*n){ for(int i=0;i<8;i++) if(!strcmp(n,uf_cap_names[i]))return i; return -1; }

