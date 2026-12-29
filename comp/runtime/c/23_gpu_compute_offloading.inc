/* ================= GPU compute offloading (Vulkan, v13.1) =================
   Enabled when the compiler embedded the SPIR-V blobs and defined NK_GPU
   (automatic when glslc is present and device mode != cpu). The shims below
   lazily initialize Vulkan, pick the device (auto = most free VRAM via
   VK_EXT_memory_budget, discrete preferred; or the pinned --device bake),
   and LAUNCH prebuilt kernels for eligible ops when the element count clears
   NK_GPU_MIN (env, default 65536). Any failure or too-small workload falls
   back to the CPU implementation — the GPU is a fast path, never a
   correctness dependency. Kernels are float64; other element types stay CPU.
   NOTE: `div` on the GPU yields inf/nan for zero divisors where the CPU dies
   (documented divergence). */
#ifdef NK_GPU
#include <vulkan/vulkan.h>
/* ---- Vulkan device init + pipeline cache ---- */
static VkInstance uf_vk_inst;
static VkPhysicalDevice uf_vk_pd;
static VkDevice uf_vk_dev;
static VkQueue uf_vk_q;
static uint32_t uf_vk_qf;
static VkCommandPool uf_vk_pool;
static VkCommandBuffer uf_vk_cb;
static VkPipelineLayout uf_vk_playout;
static VkDescriptorSetLayout uf_vk_dsl;
static VkDescriptorPool uf_vk_dpool;
static VkBuffer uf_vk_dummy;
static VkDeviceMemory uf_vk_dummy_mem;
static VkPipeline uf_vk_pipe[sizeof(uf_spv_all)/sizeof(uf_spv_all[0])];
static int uf_vk_ready, uf_vk_broken;
static long uf_gpu_min(void){ const char*e=getenv("NK_GPU_MIN"); long v=e?atol(e):65536; return v>0?v:65536; }
/* v13.2: per-op arith offload floor. A fused region does O(ops) work per
   element for ONE transfer — worth it on the GPU at any size. A single
   per-op add/mul moves ~3×n×8 bytes for one op — on host-visible staging
   (~2GB/s) that loses to the CPU fast path until n is large. Fused-region
   and reduce paths keep the plain uf_gpu_min(). */
static long uf_gpu_arith_min(void){ const char*e=getenv("NK_GPU_ARITH_MIN"); long v=e?atol(e):(8L<<20); return v>0?v:(8L<<20); }
/* Static first-run matmul floor (no timing / no calibration): offload only
   when ra*ca*cb FLOPs clear this. 512³=134M loses to the CPU even after
   Vulkan is up (transfer+init); 1024³=1.07B wins. Default 400M sits between
   512³ and 768³. Env NK_GPU_MATMUL_MIN overrides. */
static long uf_gpu_matmul_min(void){ const char*e=getenv("NK_GPU_MATMUL_MIN"); long v=e?atol(e):(400L<<20); return v>0?v:(400L<<20); }
/* auto = pick CPU when the static estimate says so; vk<N> pins GPU. */
static int uf_dev_is_auto(void){ return !(uf_device[0]=='v' && uf_device[1]=='k'); }
static pthread_mutex_t uf_gpu_mu = PTHREAD_MUTEX_INITIALIZER;
static int uf_spv_index(const char*name){ for(size_t i=0;i<sizeof(uf_spv_all)/sizeof(uf_spv_all[0]);i++) if(!strcmp(uf_spv_all[i].name,name))return (int)i; return -1; }

static uint64_t uf_vk_free_mem(VkPhysicalDevice pd, int have_budget, int*discrete){
  VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd,&props);
  *discrete = (props.deviceType==VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
  if(have_budget){
    VkPhysicalDeviceMemoryProperties2 mp; memset(&mp,0,sizeof mp); mp.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT bp; memset(&bp,0,sizeof bp); bp.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
    mp.pNext=&bp;
    vkGetPhysicalDeviceMemoryProperties2(pd,&mp);
    uint64_t free=0;
    for(uint32_t i=0;i<mp.memoryProperties.memoryHeapCount;i++)
      if(mp.memoryProperties.memoryHeaps[i].flags&VK_MEMORY_HEAP_DEVICE_LOCAL_BIT){
        uint64_t b=bp.heapBudget[i],u=bp.heapUsage[i];
        free += (b>u)?(b-u):0;
      }
    if(free) return free;
  }
  vkGetPhysicalDeviceProperties2;
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd,&mp);
  uint64_t tot=0;
  for(uint32_t i=0;i<mp.memoryHeapCount;i++) if(mp.memoryHeaps[i].flags&VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) tot+=mp.memoryHeaps[i].size;
  return tot;
}

static void uf_vk_init_body(void);
static void uf_vk_init(void){
  if(uf_vk_ready||uf_vk_broken) return;
  static pthread_once_t once=PTHREAD_ONCE_INIT;
  pthread_once(&once, uf_vk_init_body);
}
static void uf_vk_init_body(void){
  VkApplicationInfo app; memset(&app,0,sizeof app); app.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO; app.pApplicationName="nmerkar"; app.apiVersion=VK_API_VERSION_1_1;
  VkInstanceCreateInfo ci; memset(&ci,0,sizeof ci); ci.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO; ci.pApplicationInfo=&app;
  if(vkCreateInstance(&ci,0,&uf_vk_inst)!=VK_SUCCESS){ uf_vk_broken=1; return; }
  uint32_t nd=0; vkEnumeratePhysicalDevices(uf_vk_inst,&nd,0);
  if(!nd){ uf_vk_broken=1; return; }
  VkPhysicalDevice* pds=(VkPhysicalDevice*)malloc(nd*sizeof(VkPhysicalDevice));
  vkEnumeratePhysicalDevices(uf_vk_inst,&nd,pds);
  /* device selection: auto = most free VRAM (discrete preferred); vk<N> pinned */
  int sel=-1;
  if(uf_device[0]=='v'&&uf_device[1]=='k'&&uf_device[2]>='0'&&uf_device[2]<='9'){
    long want=atol(uf_device+2);
    if((uint32_t)want>=nd){
      char msg[2048]; int n=snprintf(msg,sizeof msg,"device '%s' requested but only %u Vulkan device(s) found:",uf_device,nd);
      for(uint32_t i=0;i<nd&&n>0&&n<(int)sizeof(msg)-256;i++){
        VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties(pds[i],&pr);
        n+=snprintf(msg+n,sizeof(msg)-n," vk%u: '%s',",i,pr.deviceName);
      }
      if(n>0&&msg[n-1]==',')msg[n-1]=0;
      free(pds); vkDestroyInstance(uf_vk_inst,0); uf_vk_broken=1; die(msg);
    }
    sel=(int)atol(uf_device+2);
  } else {
    /* hardware first (discrete > integrated > software), most free VRAM
       within the class (llvmpipe advertises RAM-sized budgets) */
    uint64_t best=0; int bcls=-1;
    for(uint32_t i=0;i<nd;i++){
      uint32_t nec=0; vkEnumerateDeviceExtensionProperties(pds[i],0,&nec,0);
      VkExtensionProperties* ex=(VkExtensionProperties*)malloc(nec*sizeof(VkExtensionProperties));
      vkEnumerateDeviceExtensionProperties(pds[i],0,&nec,ex);
      int hb=0; for(uint32_t k=0;k<nec;k++) if(!strcmp(ex[k].extensionName,"VK_EXT_memory_budget")) hb=1;
      free(ex);
      VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties(pds[i],&pr);
      int cls = pr.deviceType==VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU?2
              : pr.deviceType==VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU?1 : 0;
      int disc; uint64_t fm=uf_vk_free_mem(pds[i],hb,&disc);
      if(cls>bcls||(cls==bcls&&fm>best)){ best=fm; bcls=cls; sel=(int)i; }
    }
  }
  if(sel<0){ free(pds); vkDestroyInstance(uf_vk_inst,0); uf_vk_broken=1; return; }
  uf_vk_pd=pds[sel]; free(pds);
  uint32_t nq=0; vkGetPhysicalDeviceQueueFamilyProperties(uf_vk_pd,&nq,0);
  VkQueueFamilyProperties* qf=(VkQueueFamilyProperties*)malloc(nq*sizeof(VkQueueFamilyProperties));
  vkGetPhysicalDeviceQueueFamilyProperties(uf_vk_pd,&nq,qf);
  uf_vk_qf=UINT32_MAX;
  for(uint32_t i=0;i<nq;i++) if(qf[i].queueFlags&VK_QUEUE_COMPUTE_BIT){ uf_vk_qf=i; break; }
  free(qf);
  if(uf_vk_qf==UINT32_MAX){ vkDestroyInstance(uf_vk_inst,0); uf_vk_broken=1; return; }
  float pri=1.0f;
  VkDeviceQueueCreateInfo qci; memset(&qci,0,sizeof qci); qci.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO; qci.queueFamilyIndex=uf_vk_qf; qci.queueCount=1; qci.pQueuePriorities=&pri;
  const char* devexts[1]; uint32_t ndevext=0;
  uint32_t nec=0; vkEnumerateDeviceExtensionProperties(uf_vk_pd,0,&nec,0);
  VkExtensionProperties* ex=(VkExtensionProperties*)malloc(nec*sizeof(VkExtensionProperties));
  vkEnumerateDeviceExtensionProperties(uf_vk_pd,0,&nec,ex);
  for(uint32_t k=0;k<nec;k++) if(!strcmp(ex[k].extensionName,"VK_EXT_memory_budget")) devexts[ndevext++]=ex[k].extensionName;
  free(ex);
  VkDeviceCreateInfo dci; memset(&dci,0,sizeof dci); dci.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  dci.queueCreateInfoCount=1; dci.pQueueCreateInfos=&qci;
  dci.enabledExtensionCount=ndevext; dci.ppEnabledExtensionNames=devexts;
  if(vkCreateDevice(uf_vk_pd,&dci,0,&uf_vk_dev)!=VK_SUCCESS){ vkDestroyInstance(uf_vk_inst,0); uf_vk_broken=1; return; }
  vkGetDeviceQueue(uf_vk_dev,uf_vk_qf,0,&uf_vk_q);
  VkCommandPoolCreateInfo pci; memset(&pci,0,sizeof pci); pci.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO; pci.queueFamilyIndex=uf_vk_qf; pci.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  if(vkCreateCommandPool(uf_vk_dev,&pci,0,&uf_vk_pool)!=VK_SUCCESS){ uf_vk_broken=1; return; }
  VkCommandBufferAllocateInfo cai; memset(&cai,0,sizeof cai); cai.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO; cai.commandPool=uf_vk_pool; cai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount=1;
  if(vkAllocateCommandBuffers(uf_vk_dev,&cai,&uf_vk_cb)!=VK_SUCCESS){ uf_vk_broken=1; return; }
  /* layouts: 3 storage buffers + 48-byte push constants */
  VkDescriptorSetLayoutBinding lb[8];
  for(int i=0;i<8;i++){ lb[i].binding=(uint32_t)i; lb[i].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; lb[i].descriptorCount=1; lb[i].stageFlags=VK_SHADER_STAGE_COMPUTE_BIT; lb[i].pImmutableSamplers=0; }
  VkDescriptorSetLayoutCreateInfo dsl; memset(&dsl,0,sizeof dsl); dsl.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO; dsl.bindingCount=8; dsl.pBindings=lb;
  vkCreateDescriptorSetLayout(uf_vk_dev,&dsl,0,&uf_vk_dsl);
  VkPushConstantRange pr; pr.stageFlags=VK_SHADER_STAGE_COMPUTE_BIT; pr.offset=0; pr.size=sizeof(struct UFPC);
  VkPipelineLayoutCreateInfo pl; memset(&pl,0,sizeof pl); pl.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO; pl.setLayoutCount=1; pl.pSetLayouts=&uf_vk_dsl; pl.pushConstantRangeCount=1; pl.pPushConstantRanges=&pr;
  vkCreatePipelineLayout(uf_vk_dev,&pl,0,&uf_vk_playout);
  VkDescriptorPoolSize ps; ps.type=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; ps.descriptorCount=128;
  VkDescriptorPoolCreateInfo dpi; memset(&dpi,0,sizeof dpi); dpi.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO; dpi.flags=VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT; dpi.maxSets=16; dpi.poolSizeCount=1; dpi.pPoolSizes=&ps;
  vkCreateDescriptorPool(uf_vk_dev,&dpi,0,&uf_vk_dpool);
  /* dummy buffer for unused bindings */
  VkBufferCreateInfo dbi; memset(&dbi,0,sizeof dbi); dbi.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO; dbi.size=16; dbi.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  vkCreateBuffer(uf_vk_dev,&dbi,0,&uf_vk_dummy);
  VkMemoryRequirements mr; vkGetBufferMemoryRequirements(uf_vk_dev,uf_vk_dummy,&mr);
  VkMemoryAllocateInfo mai; memset(&mai,0,sizeof mai); mai.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO; mai.allocationSize=mr.size;
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(uf_vk_pd,&mp);
  for(uint32_t i=0;i<mp.memoryTypeCount;i++)
    if(mp.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT){ mai.memoryTypeIndex=i; break; }
  vkAllocateMemory(uf_vk_dev,&mai,0,&uf_vk_dummy_mem);
  vkBindBufferMemory(uf_vk_dev,uf_vk_dummy,uf_vk_dummy_mem,0);
  /* pipelines from embedded SPIR-V */
  for(size_t i=0;i<sizeof(uf_spv_all)/sizeof(uf_spv_all[0]);i++){
    VkShaderModuleCreateInfo sm; memset(&sm,0,sizeof sm); sm.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO; sm.codeSize=uf_spv_all[i].words*4; sm.pCode=uf_spv_all[i].code;
    VkShaderModule mod;
    if(vkCreateShaderModule(uf_vk_dev,&sm,0,&mod)!=VK_SUCCESS){ uf_vk_broken=1; return; }
    VkComputePipelineCreateInfo cp; memset(&cp,0,sizeof cp); cp.sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO; cp.stage.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; cp.stage.stage=VK_SHADER_STAGE_COMPUTE_BIT; cp.stage.module=mod; cp.stage.pName="main"; cp.layout=uf_vk_playout;
    if(vkCreateComputePipelines(uf_vk_dev,0,1,&cp,0,&uf_vk_pipe[i])!=VK_SUCCESS){ uf_vk_broken=1; return; }
    vkDestroyShaderModule(uf_vk_dev,mod,0);
  }
  uf_vk_ready=1;
}
static int uf_vk_ensure_pipe(int k){
  if(k<0||(size_t)k>=sizeof(uf_spv_all)/sizeof(uf_spv_all[0])) return 0;
  if(uf_vk_pipe[k]) return 1;
  VkShaderModuleCreateInfo sm; memset(&sm,0,sizeof sm); sm.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO; sm.codeSize=uf_spv_all[k].words*4; sm.pCode=uf_spv_all[k].code;
  VkShaderModule mod;
  if(vkCreateShaderModule(uf_vk_dev,&sm,0,&mod)!=VK_SUCCESS) return 0;
  VkComputePipelineCreateInfo cp; memset(&cp,0,sizeof cp); cp.sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO; cp.stage.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; cp.stage.stage=VK_SHADER_STAGE_COMPUTE_BIT; cp.stage.module=mod; cp.stage.pName="main"; cp.layout=uf_vk_playout;
  int ok=vkCreateComputePipelines(uf_vk_dev,0,1,&cp,0,&uf_vk_pipe[k])==VK_SUCCESS;
  vkDestroyShaderModule(uf_vk_dev,mod,0);
  return ok;
}

/* v13.2 device buffer pool: ONE persistent HOST_VISIBLE (HOST_COHERENT when
   available) allocation, suballocated per launch via offsets and grown on
   demand. The old path did vkCreateBuffer+vkAllocateMemory+vkMapMemory (and
   the matching destroys) per operand per op — tens of milliseconds each on
   RADV, which is why per-op offloaded programs (blackscholes: ~40 ops) spent
   seconds in the driver. Launches stay fully synchronous: upload, dispatch,
   wait, download, next call reuses the pool from offset 0. Growth destroys
   and recreates the buffer BEFORE any data is staged, so nothing is lost.
   Region offsets are 256B-aligned (minStorageBufferOffsetAlignment ≤ 256). */
#define UF_VK_ALIGN 256
typedef struct { VkBuffer buf; VkDeviceMemory mem; char* mapped; VkDeviceSize cap; int coherent; } UFCache;
static UFCache uf_vk_bpool;
static VkFence uf_vk_fence;
static VkDeviceSize uf_vk_al(VkDeviceSize s){ return (s+(UF_VK_ALIGN-1))&~((VkDeviceSize)UF_VK_ALIGN-1); }
/* non-coherent cached pool: make CPU writes visible to the GPU / GPU writes
   visible to the CPU. No-ops on a coherent heap. Offsets are pool-relative;
   ranges are rounded out to UF_VK_ALIGN (>= any known nonCoherentAtomSize
   multiple used here). */
static void uf_vk_flush(VkDeviceSize off, VkDeviceSize sz){
  if(uf_vk_bpool.coherent||!sz||!uf_vk_bpool.mem) return;
  VkMappedMemoryRange r; memset(&r,0,sizeof r); r.sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
  r.memory=uf_vk_bpool.mem; r.offset=off; r.size=uf_vk_al(sz);
  vkFlushMappedMemoryRanges(uf_vk_dev,1,&r);
}
static void uf_vk_inval(VkDeviceSize off, VkDeviceSize sz){
  if(uf_vk_bpool.coherent||!sz||!uf_vk_bpool.mem) return;
  VkMappedMemoryRange r; memset(&r,0,sizeof r); r.sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
  r.memory=uf_vk_bpool.mem; r.offset=off; r.size=uf_vk_al(sz);
  vkInvalidateMappedMemoryRanges(uf_vk_dev,1,&r);
}
static int uf_vk_pool_reserve(VkDeviceSize total){
  if(uf_vk_bpool.cap>=total&&uf_vk_bpool.buf) return 1;
  VkDeviceSize want=uf_vk_al(total); VkDeviceSize min=64UL<<20; if(want<min)want=min;
  if(uf_vk_bpool.buf) vkDestroyBuffer(uf_vk_dev,uf_vk_bpool.buf,0);
  if(uf_vk_bpool.mem){ vkUnmapMemory(uf_vk_dev,uf_vk_bpool.mem); vkFreeMemory(uf_vk_dev,uf_vk_bpool.mem,0); }
  memset(&uf_vk_pool,0,sizeof uf_vk_pool);
  VkBufferCreateInfo bi; memset(&bi,0,sizeof bi); bi.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO; bi.size=want;
  bi.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  if(vkCreateBuffer(uf_vk_dev,&bi,0,&uf_vk_bpool.buf)!=VK_SUCCESS) return 0;
  VkMemoryRequirements mr; vkGetBufferMemoryRequirements(uf_vk_dev,uf_vk_bpool.buf,&mr);
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(uf_vk_pd,&mp);
  int found=0; VkDeviceSize sz=mr.size>want?mr.size:want;
  /* Prefer cached host memory: region outputs are read back by the CPU after
     the fence, and uncached coherent mappings cap that memcpy at PCIe-ish
     speeds (~1.4GB/s here) while cached ones stream from DRAM. On AMD the
     cached heap is typically NON-coherent, so accept it and use explicit
     flush/invalidate barriers (uf_vk_flush/uf_vk_inval) — pass order:
     cached+coherent, cached, coherent, any. */
  int coherent=1;
  for(int pass=0;pass<4&&!found;pass++)
    for(uint32_t i=0;i<mp.memoryTypeCount;i++){
      VkMemoryPropertyFlags f=mp.memoryTypes[i].propertyFlags;
      int wantcached=(pass==0||pass==1), wantcoherent=(pass==0||pass==2);
      if((mp.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        &&(!wantcached||(f&VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
        &&(!wantcoherent||(mp.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        &&(mr.memoryTypeBits&(1u<<i))){
        VkMemoryAllocateInfo ai; memset(&ai,0,sizeof ai); ai.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO; ai.allocationSize=sz; ai.memoryTypeIndex=i;
        if(vkAllocateMemory(uf_vk_dev,&ai,0,&uf_vk_bpool.mem)==VK_SUCCESS){ found=1; coherent=(f&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)?1:0;
          if(getenv("NK_VK_DEBUG"))fprintf(stderr,"[vk-pool] type=%u flags=0x%x cached=%d coherent=%d cap=%lluMB\n",i,(unsigned)f,(f&VK_MEMORY_PROPERTY_HOST_CACHED_BIT)?1:0,coherent,(unsigned long long)(sz>>20));
          break; }
      }
    }
  if(!found||vkBindBufferMemory(uf_vk_dev,uf_vk_bpool.buf,uf_vk_bpool.mem,0)!=VK_SUCCESS
     ||vkMapMemory(uf_vk_dev,uf_vk_bpool.mem,0,sz,0,(void**)&uf_vk_bpool.mapped)!=VK_SUCCESS){
    if(uf_vk_bpool.mem)vkFreeMemory(uf_vk_dev,uf_vk_bpool.mem,0);
    if(uf_vk_bpool.buf)vkDestroyBuffer(uf_vk_dev,uf_vk_bpool.buf,0);
    memset(&uf_vk_pool,0,sizeof uf_vk_pool); return 0;
  }
  uf_vk_bpool.cap=sz; uf_vk_bpool.coherent=coherent;
  if(!uf_vk_fence){ VkFenceCreateInfo fci; memset(&fci,0,sizeof fci); fci.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO; vkCreateFence(uf_vk_dev,&fci,0,&uf_vk_fence); }
  return 1;
}
/* DEVICE_LOCAL twin of the staging pool. Matmul and fused kernels execute
   here so shaders do not stream their working sets from host memory over
   PCIe. The mapped pool remains the upload/download staging area. */
static UFCache uf_vk_dl;
static int uf_vk_dl_reserve(VkDeviceSize total){
  if(uf_vk_dl.cap>=total&&uf_vk_dl.buf) return 1;
  VkDeviceSize want=uf_vk_al(total); VkDeviceSize min=64UL<<20; if(want<min)want=min;
  if(uf_vk_dl.buf) vkDestroyBuffer(uf_vk_dev,uf_vk_dl.buf,0);
  if(uf_vk_dl.mem) vkFreeMemory(uf_vk_dev,uf_vk_dl.mem,0);
  memset(&uf_vk_dl,0,sizeof uf_vk_dl);
  VkBufferCreateInfo bi; memset(&bi,0,sizeof bi); bi.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO; bi.size=want;
  bi.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  if(vkCreateBuffer(uf_vk_dev,&bi,0,&uf_vk_dl.buf)!=VK_SUCCESS) return 0;
  VkMemoryRequirements mr; vkGetBufferMemoryRequirements(uf_vk_dev,uf_vk_dl.buf,&mr);
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(uf_vk_pd,&mp);
  int found=0; VkDeviceSize sz=mr.size>want?mr.size:want;
  for(int pass=0;pass<2&&!found;pass++)
    for(uint32_t i=0;i<mp.memoryTypeCount;i++){
      VkMemoryPropertyFlags f=mp.memoryTypes[i].propertyFlags;
      int ok = (mr.memoryTypeBits&(1u<<i)) && (f&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      if(pass==0) ok = ok && !(f&VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
      if(!ok) continue;
      VkMemoryAllocateInfo ai; memset(&ai,0,sizeof ai); ai.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO; ai.allocationSize=sz; ai.memoryTypeIndex=i;
      if(vkAllocateMemory(uf_vk_dev,&ai,0,&uf_vk_dl.mem)==VK_SUCCESS){ found=1; break; }
    }
  if(!found||vkBindBufferMemory(uf_vk_dev,uf_vk_dl.buf,uf_vk_dl.mem,0)!=VK_SUCCESS){
    if(uf_vk_dl.mem)vkFreeMemory(uf_vk_dev,uf_vk_dl.mem,0);
    if(uf_vk_dl.buf)vkDestroyBuffer(uf_vk_dev,uf_vk_dl.buf,0);
    memset(&uf_vk_dl,0,sizeof uf_vk_dl); return 0;
  }
  uf_vk_dl.cap=sz; return 1;
}
/* submit the prebuilt command buffer and wait (persistent fence) */
static int uf_vk_submit_wait(void){
  if(!uf_vk_fence) return 0;
  vkResetFences(uf_vk_dev,1,&uf_vk_fence);
  VkSubmitInfo si; memset(&si,0,sizeof si); si.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO; si.commandBufferCount=1; si.pCommandBuffers=&uf_vk_cb;
  return vkQueueSubmit(uf_vk_q,1,&si,uf_vk_fence)==VK_SUCCESS && vkWaitForFences(uf_vk_dev,1,&uf_vk_fence,VK_TRUE,UINT64_MAX)==VK_SUCCESS;
}

/* dispatch kernel k over n work items; reads A (and B when non-null) into
   device memory, writes R (rsz bytes) back. Returns 0 on failure. */
static int uf_vk_run(int k,uint64_t n,const void*A,size_t asz,const void*B,size_t bsz,void*R,size_t rsz,struct UFPC pc){
  if(uf_vk_broken) return 0;
  uf_vk_init();
  if(!uf_vk_ready) return 0;
  pthread_mutex_lock(&uf_gpu_mu);
  if(!uf_vk_ensure_pipe(k)){ pthread_mutex_unlock(&uf_gpu_mu); return 0; }
  double _t0=uf_nowd();
  if(getenv("NK_VK_DEBUG"))fprintf(stderr,"[vk] bufs a=%zu b=%zu r=%zu\n",asz,bsz,rsz);
  VkDeviceSize oa=0, ob=uf_vk_al((VkDeviceSize)asz), orr=uf_vk_al(ob+(VkDeviceSize)bsz);
  if(!uf_vk_pool_reserve(orr+uf_vk_al((VkDeviceSize)rsz))){ pthread_mutex_unlock(&uf_gpu_mu); return 0; }
  if(A&&asz) memcpy(uf_vk_bpool.mapped+oa,A,asz);
  if(B&&bsz) memcpy(uf_vk_bpool.mapped+ob,B,bsz);
  uf_vk_flush(oa, (ob+(VkDeviceSize)bsz)-oa);
  int is_mm=(k==uf_spv_index("matmul") && pc.n1>0 && pc.n3>0);
  if(is_mm && !uf_vk_dl_reserve(orr+uf_vk_al((VkDeviceSize)rsz))) is_mm=0;
  VkBuffer cbuf=is_mm?uf_vk_dl.buf:uf_vk_bpool.buf;
  VkDescriptorSetAllocateInfo dsai; memset(&dsai,0,sizeof dsai); dsai.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO; dsai.descriptorPool=uf_vk_dpool; dsai.descriptorSetCount=1; dsai.pSetLayouts=&uf_vk_dsl;
  VkDescriptorSet ds;
  VkResult ar=vkAllocateDescriptorSets(uf_vk_dev,&dsai,&ds);
  if(getenv("NK_VK_DEBUG"))fprintf(stderr,"[vk] dsalloc=%d\n",(int)ar);
  if(ar!=VK_SUCCESS){ pthread_mutex_unlock(&uf_gpu_mu); return 0; }
  VkWriteDescriptorSet w[3]; VkDescriptorBufferInfo bi[3];
  memset(w,0,sizeof w); memset(bi,0,sizeof bi);
  bi[0].buffer=cbuf; bi[0].offset=oa; bi[0].range=asz?asz:16;
  bi[1].buffer=(B&&bsz)?cbuf:uf_vk_dummy; bi[1].offset=(B&&bsz)?ob:0; bi[1].range=(B&&bsz)?bsz:16;
  bi[2].buffer=cbuf; bi[2].offset=orr; bi[2].range=rsz?rsz:16;
  for(int i=0;i<3;i++){ w[i].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[i].dstSet=ds; w[i].dstBinding=(uint32_t)i; w[i].descriptorCount=1; w[i].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[i].pBufferInfo=&bi[i]; }
  vkUpdateDescriptorSets(uf_vk_dev,3,w,0,0);
  if(getenv("NK_VK_DEBUG"))fprintf(stderr,"[vk] updated\n");
  VkCommandBufferBeginInfo cbbi; memset(&cbbi,0,sizeof cbbi); cbbi.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  if(getenv("NK_VK_DEBUG"))fprintf(stderr,"[vk] run k=%d n=%llu begin\n",k,(unsigned long long)n);
  vkBeginCommandBuffer(uf_vk_cb,&cbbi);
  if(is_mm){
    if(A&&asz){ VkBufferCopy c={oa,oa,(VkDeviceSize)asz}; vkCmdCopyBuffer(uf_vk_cb,uf_vk_bpool.buf,uf_vk_dl.buf,1,&c); }
    if(B&&bsz){ VkBufferCopy c={ob,ob,(VkDeviceSize)bsz}; vkCmdCopyBuffer(uf_vk_cb,uf_vk_bpool.buf,uf_vk_dl.buf,1,&c); }
    VkMemoryBarrier mb; memset(&mb,0,sizeof mb); mb.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT; mb.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(uf_vk_cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&mb,0,0,0,0);
  }
  vkCmdBindPipeline(uf_vk_cb,VK_PIPELINE_BIND_POINT_COMPUTE,uf_vk_pipe[k]);
  vkCmdPushConstants(uf_vk_cb,uf_vk_playout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof pc,&pc);
  vkCmdBindDescriptorSets(uf_vk_cb,VK_PIPELINE_BIND_POINT_COMPUTE,uf_vk_playout,0,1,&ds,0,0);
  /* tiled matmul shader is local_size 16×16; everyone else is 256×1 */
  if(k==uf_spv_index("matmul") && pc.n1>0 && pc.n3>0){
    uint32_t gx=(uint32_t)((pc.n3+15)/16), gy=(uint32_t)((pc.n1+15)/16);
    if(!gx)gx=1; if(!gy)gy=1;
    vkCmdDispatch(uf_vk_cb,gx,gy,1);
  } else {
    uint64_t groups=(n+255)/256; if(!groups)groups=1;
    vkCmdDispatch(uf_vk_cb,(uint32_t)(groups>0x7fffffff?0x7fffffff:groups),1,1);
  }
  if(is_mm&&R&&rsz){
    VkMemoryBarrier mb; memset(&mb,0,sizeof mb); mb.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT; mb.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(uf_vk_cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,1,&mb,0,0,0,0);
    VkBufferCopy c={orr,orr,(VkDeviceSize)rsz}; vkCmdCopyBuffer(uf_vk_cb,uf_vk_dl.buf,uf_vk_bpool.buf,1,&c);
  }
  vkEndCommandBuffer(uf_vk_cb);
  if(getenv("NK_VK_DEBUG"))fprintf(stderr,"[vk] submit\n");
  int ok = uf_vk_submit_wait();
  uf_vk_inval(orr, (VkDeviceSize)rsz);
  if(ok&&R&&rsz) memcpy(R,uf_vk_bpool.mapped+orr,rsz);
  if(getenv("NK_VK_DEBUG"))fprintf(stderr,"[vk] total=%.1fms\n",(uf_nowd()-_t0)*1e3);
  vkFreeDescriptorSets(uf_vk_dev,uf_vk_dpool,1,&ds);
  pthread_mutex_unlock(&uf_gpu_mu);
  return ok;
}

/* ---- fused weave-task dispatch (v13.1) ----
   One kernel launch for a whole compilable task body: inputs are the top n
   cells of the ds (peeked, not popped — the ret epilogue drains), the task
   kernel table follows the static library pipelines. Declines (no device,
   non-float/mismatched inputs, below NK_GPU_MIN, any Vulkan failure) return
   the sentinel and the CPU body runs instead. */
static Cell uf_gpu_decline(void);
static Cell uf_gpu_task(Ctx*cx,int k,int n){
  if(uf_vk_broken||n<1||n>7||cx->sp<(uint64_t)n) return uf_gpu_decline();
  Hdr* ins[7];
  for(int j=0;j<n;j++){
    Cell c=cx->ds[cx->sp-n+j];
    if(!uf_numarr(c)) return uf_gpu_decline();
    ins[j]=(Hdr*)(void*)c.i;
    if(ins[j]->ety!=1) return uf_gpu_decline();
    if(ins[j]->len!=ins[0]->len) return uf_gpu_decline();
  }
  uint64_t len=ins[0]->len;
  if(len<(uint64_t)uf_gpu_min()) return uf_gpu_decline();
  uf_vk_init();
  if(!uf_vk_ready) return uf_gpu_decline();
  if(k<0||k>=(int)(sizeof(uf_spv_all)/sizeof(uf_spv_all[0]))) return uf_gpu_decline();
  pthread_mutex_lock(&uf_gpu_mu);
  if(!uf_vk_ensure_pipe(k)){ pthread_mutex_unlock(&uf_gpu_mu); return uf_gpu_decline(); }
  size_t bufsz=(size_t)len*8;
  VkDeviceSize offs[8]; VkDeviceSize cur=0;
  for(int j=0;j<=n;j++){ offs[j]=cur; cur=uf_vk_al(cur+(VkDeviceSize)bufsz); }
  int ok=uf_vk_pool_reserve(cur);
  int use_dl=ok&&uf_vk_dl_reserve(cur);
  VkBuffer cbuf=use_dl?uf_vk_dl.buf:uf_vk_bpool.buf;
  int dbg=getenv("NK_VK_DEBUG")!=0;
  double _t0=dbg?uf_nowd():0;
  Hdr* r=ok?uf_arr_like(ins[0],len):0; UF_PROTECT(&r);
  if(ok){
    for(int j=0;j<n;j++) memcpy(uf_vk_bpool.mapped+offs[j],uf_data(ins[j]),bufsz);
    uf_vk_flush(offs[0], (offs[n-1]+bufsz)-offs[0]);
    VkDescriptorSetAllocateInfo dsai; memset(&dsai,0,sizeof dsai); dsai.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO; dsai.descriptorPool=uf_vk_dpool; dsai.descriptorSetCount=1; dsai.pSetLayouts=&uf_vk_dsl;
    VkDescriptorSet ds;
    ok=vkAllocateDescriptorSets(uf_vk_dev,&dsai,&ds)==VK_SUCCESS;
    if(ok){
      VkWriteDescriptorSet w[8]; VkDescriptorBufferInfo bi[8];
      memset(w,0,sizeof w); memset(bi,0,sizeof bi);
      for(int j=0;j<=n;j++){ bi[j].buffer=cbuf; bi[j].offset=offs[j]; bi[j].range=bufsz;
        w[j].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[j].dstSet=ds; w[j].dstBinding=(uint32_t)j; w[j].descriptorCount=1; w[j].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[j].pBufferInfo=&bi[j]; }
      vkUpdateDescriptorSets(uf_vk_dev,n+1,w,0,0);
      struct UFPC pc; memset(&pc,0,sizeof pc); pc.n0=(int64_t)len;
      VkCommandBufferBeginInfo cbbi; memset(&cbbi,0,sizeof cbbi); cbbi.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
      ok=vkBeginCommandBuffer(uf_vk_cb,&cbbi)==VK_SUCCESS;
      if(ok){
        if(use_dl){
          for(int j=0;j<n;j++){ VkBufferCopy c={offs[j],offs[j],(VkDeviceSize)bufsz}; vkCmdCopyBuffer(uf_vk_cb,uf_vk_bpool.buf,uf_vk_dl.buf,1,&c); }
          VkMemoryBarrier mb; memset(&mb,0,sizeof mb); mb.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER;
          mb.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT; mb.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
          vkCmdPipelineBarrier(uf_vk_cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&mb,0,0,0,0);
        }
        vkCmdBindPipeline(uf_vk_cb,VK_PIPELINE_BIND_POINT_COMPUTE,uf_vk_pipe[k]);
        vkCmdPushConstants(uf_vk_cb,uf_vk_playout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof pc,&pc);
        vkCmdBindDescriptorSets(uf_vk_cb,VK_PIPELINE_BIND_POINT_COMPUTE,uf_vk_playout,0,1,&ds,0,0);
        uint64_t groups=(len+255)/256; if(!groups)groups=1;
        vkCmdDispatch(uf_vk_cb,(uint32_t)(groups>0x7fffffff?0x7fffffff:groups),1,1);
        if(use_dl){
          VkMemoryBarrier mb; memset(&mb,0,sizeof mb); mb.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER;
          mb.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT; mb.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
          vkCmdPipelineBarrier(uf_vk_cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,1,&mb,0,0,0,0);
          VkBufferCopy c={offs[n],offs[n],(VkDeviceSize)bufsz}; vkCmdCopyBuffer(uf_vk_cb,uf_vk_dl.buf,uf_vk_bpool.buf,1,&c);
        }
        vkEndCommandBuffer(uf_vk_cb);
        ok=uf_vk_submit_wait();
        uf_vk_inval(offs[n], (VkDeviceSize)bufsz);
        if(ok) memcpy(uf_data(r),uf_vk_bpool.mapped+offs[n],bufsz);
      }
      vkFreeDescriptorSets(uf_vk_dev,uf_vk_dpool,1,&ds);
    }
  }
  if(dbg)fprintf(stderr,"[vk-task] n=%llu in=%d dl=%d total=%.1fms\n",(unsigned long long)len,n,use_dl,(uf_nowd()-_t0)*1e3);
  UF_UNPROTECT();
  pthread_mutex_unlock(&uf_gpu_mu);
  return ok?uf_mkp(r):uf_gpu_decline();
}

/* ---- v13.2 fused region dispatch: one kernel launch for a straight-line
   elementwise chain in plain (non-weave) code, with up to 4 outputs. Inputs
   arrive explicitly as Cells (compiler-passed locals). Returns 1 and fills
   outs[0..nout) on success; 0 = declined, caller falls back to the fused CPU
   loop / per-op path. */
/* v15: parallel memcpy for multi-64MB staging transfers — the region
   copy-in/copy-out was single-thread bound at ~4GB/s per core. */
#ifdef NK_GPU
typedef struct { char* dst; const char* src; size_t n; } UFPMC;
static void* uf_pmc_fn(void* arg){
  UFPMC* m=(UFPMC*)arg; memcpy(m->dst,m->src,m->n); return 0;
}
static void uf_memcpy_big(void* dst, const void* src, size_t n){
  if(n < (size_t)64<<20 || getenv("NK_VK_NOPMC")){ memcpy(dst,src,n); return; }
  uf_gc_worker_enter();
  enum { NTH = 4 };
  UFPMC parts[NTH]; pthread_t th[NTH-1];
  size_t chunk = n / NTH;
  for(int k=0;k<NTH;k++){
    parts[k].dst=(char*)dst+(size_t)k*chunk;
    parts[k].src=(const char*)src+(size_t)k*chunk;
    parts[k].n = (k==NTH-1) ? n-(size_t)(NTH-1)*chunk : chunk;
    if(k<NTH-1) pthread_create(&th[k],0,uf_pmc_fn,&parts[k]);
  }
  uf_pmc_fn(&parts[NTH-1]);
  for(int k=0;k<NTH-1;k++) pthread_join(th[k],0);
  uf_gc_worker_leave();
}
#else
#define uf_memcpy_big memcpy
#endif

static int uf_region_try_n1(int k,int n,uint64_t rlen,uint64_t rin,int nout,Cell*ins,Cell*outs){
  /* n==0: generator region (Idx expressions only) — rlen is the dispatch
     length from the region's length guard; outputs are fresh float64
     tensors. */
  if(uf_vk_broken||n>7||nout<1||nout>4||n+nout>8) return 0;
  if(n==0&&(rlen==0||rlen>=((uint64_t)1<<31))) return 0;
  Hdr* hs[7];
  for(int j=0;j<n;j++){
    if(!uf_numarr(ins[j])) return 0;
    hs[j]=(Hdr*)(void*)ins[j].i;
    if(hs[j]->ety!=1) return 0;
    if(hs[j]->len!=hs[0]->len) return 0;
  }
  uint64_t len=n?hs[0]->len:rlen;
  if(len<(uint64_t)uf_gpu_min()) return 0;
  /* Matrices must not take the elementwise fused kernel (mul is matmul). */
  for(int j=0;j<n;j++) if(hs[j]->tag==HT_MAT) return 0;
  /* Static first-run estimate: skip GPU when init has not happened and n
     is below the per-op arith floor (blackscholes N=2M stays CPU).
     Pinned vk<N> still launches. */
  if(uf_dev_is_auto() && !uf_vk_ready && len<(uint64_t)uf_gpu_arith_min()) return 0;
  uf_vk_init();
  if(!uf_vk_ready) return 0;
  if(k<0||k>=(int)(sizeof(uf_spv_all)/sizeof(uf_spv_all[0]))) return 0;
  pthread_mutex_lock(&uf_gpu_mu);
  if(!uf_vk_ensure_pipe(k)){ pthread_mutex_unlock(&uf_gpu_mu); return 0; }
  size_t bufsz=(size_t)len*8;
  VkDeviceSize offs[8]; VkDeviceSize cur=0;
  for(int j=0;j<n+nout;j++){ offs[j]=cur; cur=uf_vk_al(cur+(VkDeviceSize)bufsz); }
  int ok=uf_vk_pool_reserve(cur);
  /* generator regions (n==0) have a single streaming output: the device-
     local twin only adds a VRAM->GTT copy, so run directly on the pool */
  int use_dl=ok&&n>0&&uf_vk_dl_reserve(cur);
  VkBuffer cbuf=use_dl?uf_vk_dl.buf:uf_vk_bpool.buf;
  int dbg=getenv("NK_VK_DEBUG")!=0;
  double _t0=dbg?uf_nowd():0;
  double _tin=0,_tsub=0,_tout=0,_tm;
  Hdr tpl; if(n==0){ memset(&tpl,0,sizeof tpl); tpl.tag=HT_TENSOR; tpl.esz=8; tpl.ety=1; tpl.len=len; }
  Hdr* rs[4]; for(int j=0;j<nout;j++){ rs[j]=0; UF_PROTECT(&rs[j]); }
  if(ok){
    if(dbg)_tm=uf_nowd();
    for(int j=0;j<nout;j++) rs[j]=uf_arr_like(n?hs[0]:&tpl,len);
    for(int j=0;j<n;j++) uf_memcpy_big(uf_vk_bpool.mapped+offs[j],uf_data(hs[j]),bufsz);
    uf_vk_flush(offs[0], (offs[n-1]+bufsz)-offs[0]);
    if(dbg){_tin=uf_nowd()-_tm;_tm=uf_nowd();}
    VkDescriptorSetAllocateInfo dsai; memset(&dsai,0,sizeof dsai); dsai.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO; dsai.descriptorPool=uf_vk_dpool; dsai.descriptorSetCount=1; dsai.pSetLayouts=&uf_vk_dsl;
    VkDescriptorSet ds;
    ok=vkAllocateDescriptorSets(uf_vk_dev,&dsai,&ds)==VK_SUCCESS;
    if(ok){
      VkWriteDescriptorSet w[8]; VkDescriptorBufferInfo bi[8];
      memset(w,0,sizeof w); memset(bi,0,sizeof bi);
      for(int j=0;j<n+nout;j++){ bi[j].buffer=cbuf; bi[j].offset=offs[j]; bi[j].range=bufsz;
        w[j].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[j].dstSet=ds; w[j].dstBinding=(uint32_t)j; w[j].descriptorCount=1; w[j].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[j].pBufferInfo=&bi[j]; }
      vkUpdateDescriptorSets(uf_vk_dev,n+nout,w,0,0);
      struct UFPC pc; memset(&pc,0,sizeof pc); pc.n0=(int64_t)len; pc.n1=(int64_t)rin;
      VkCommandBufferBeginInfo cbbi; memset(&cbbi,0,sizeof cbbi); cbbi.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
      ok=vkBeginCommandBuffer(uf_vk_cb,&cbbi)==VK_SUCCESS;
      if(ok){
        if(use_dl){
          for(int j=0;j<n;j++){ VkBufferCopy c={offs[j],offs[j],(VkDeviceSize)bufsz}; vkCmdCopyBuffer(uf_vk_cb,uf_vk_bpool.buf,uf_vk_dl.buf,1,&c); }
          VkMemoryBarrier mb; memset(&mb,0,sizeof mb); mb.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER;
          mb.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT; mb.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
          vkCmdPipelineBarrier(uf_vk_cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&mb,0,0,0,0);
        }
        vkCmdBindPipeline(uf_vk_cb,VK_PIPELINE_BIND_POINT_COMPUTE,uf_vk_pipe[k]);
        vkCmdPushConstants(uf_vk_cb,uf_vk_playout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof pc,&pc);
        vkCmdBindDescriptorSets(uf_vk_cb,VK_PIPELINE_BIND_POINT_COMPUTE,uf_vk_playout,0,1,&ds,0,0);
        uint64_t groups=(len+255)/256; if(!groups)groups=1;
        vkCmdDispatch(uf_vk_cb,(uint32_t)(groups>0x7fffffff?0x7fffffff:groups),1,1);
        if(use_dl){
          VkMemoryBarrier mb; memset(&mb,0,sizeof mb); mb.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER;
          mb.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT; mb.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
          vkCmdPipelineBarrier(uf_vk_cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,1,&mb,0,0,0,0);
          for(int j=0;j<nout;j++){ int q=n+j; VkBufferCopy c={offs[q],offs[q],(VkDeviceSize)bufsz}; vkCmdCopyBuffer(uf_vk_cb,uf_vk_dl.buf,uf_vk_bpool.buf,1,&c); }
        }
        vkEndCommandBuffer(uf_vk_cb);
        ok=uf_vk_submit_wait();
        uf_vk_inval(offs[n], (offs[n+nout-1]+bufsz)-offs[n]);
        if(dbg){_tsub=uf_nowd()-_tm;_tm=uf_nowd();}
        if(ok) for(int j=0;j<nout;j++) uf_memcpy_big(uf_data(rs[j]),uf_vk_bpool.mapped+offs[n+j],bufsz);
        if(dbg)_tout=uf_nowd()-_tm;
      }
      vkFreeDescriptorSets(uf_vk_dev,uf_vk_dpool,1,&ds);
    }
  }
  if(dbg)fprintf(stderr,"[vk-region] n=%llu in=%d out=%d dl=%d in=%.1fms sub=%.1fms out=%.1fms total=%.1fms\n",(unsigned long long)len,n,nout,use_dl,_tin*1e3,_tsub*1e3,_tout*1e3,(uf_nowd()-_t0)*1e3);
  for(int j=0;j<nout;j++) UF_UNPROTECT();
  pthread_mutex_unlock(&uf_gpu_mu);
  if(ok){ for(int j=0;j<nout;j++){ outs[j].tag=T_PTR; outs[j].i=(int64_t)(void*)rs[j]; } return 1; }
  return 0;
}
static int uf_region_try(int k,int n,int nout,uint64_t rlen,Cell*ins,Cell*outs){
  return uf_region_try_n1(k,n,rlen,1,nout,ins,outs);
}
static int uf_region_try2(int k,int nout,uint64_t rlen,uint64_t rin,Cell*ins,Cell*outs){
  /* nested-domain variant: pc.n0 = rlen (product), pc.n1 = rin (inner
     count; 1 for flat domains) */
  return uf_region_try_n1(k,0,rlen,rin,nout,ins,outs);
}

/* ---- op shims (return a T_INT 0 Cell when declined; caller falls back) ---- */
static Cell uf_gpu_decline(void){ Cell c; c.tag=T_INT; c.i=0; return c; }
static Cell uf_gpu_arith(Cell a,Cell b,int op){
  Hdr*ha=uf_numarr(a)?(Hdr*)(void*)a.i:0;
  Hdr*hb=uf_numarr(b)?(Hdr*)(void*)b.i:0;
  static const char* eb[4]={"eadd","esub","emul","ediv"};
  static const char* bb_[4]={"badd","bsub","bmul","bdiv"};
  if(ha&&hb){
    if(ha->ety!=1||hb->ety!=1) return uf_gpu_decline();
    uint64_t n=ha->len;
    struct UFPC pc; memset(&pc,0,sizeof pc); pc.n0=(int64_t)n;
    if(op==2&&ha->tag==HT_MAT&&hb->tag==HT_MAT){
      uint64_t ra=ha->esz, ca=ha->len/ra, rb=hb->esz, cb=hb->len/rb;
      if(ca!=rb) return uf_gpu_decline(); /* let CPU produce the die() */
      pc.n1=(int64_t)ra; pc.n2=(int64_t)ca; pc.n3=(int64_t)cb;
      Hdr*r=uf_mat_new(ra,cb,1); UF_PROTECT(&r);
      int k=uf_spv_index("matmul");
      int ok=k>=0&&uf_vk_run(k,ra*cb,uf_data(ha),(size_t)n*8,uf_data(hb),(size_t)hb->len*8,uf_data(r),(size_t)(ra*cb)*8,pc);
      UF_UNPROTECT();
      return ok?uf_mkp(r):uf_gpu_decline();
    }
    if(op==2&&ha->tag==HT_MAT&&hb->tag!=HT_MAT){
      uint64_t ra=ha->esz, ca=ha->len/ra;
      if(hb->len!=ca) return uf_gpu_decline();
      pc.n1=(int64_t)ra; pc.n2=(int64_t)ca;
      Hdr*r=uf_arr_like(hb,ra); UF_PROTECT(&r);
      int k=uf_spv_index("matvec");
      int ok=k>=0&&uf_vk_run(k,ra,uf_data(ha),(size_t)n*8,uf_data(hb),(size_t)hb->len*8,uf_data(r),(size_t)ra*8,pc);
      UF_UNPROTECT();
      return ok?uf_mkp(r):uf_gpu_decline();
    }
    if(op==2&&ha->tag!=HT_MAT&&hb->tag==HT_MAT){
      uint64_t rb=hb->esz, cb2=hb->len/rb;
      if(ha->len!=rb) return uf_gpu_decline();
      pc.n1=(int64_t)rb; pc.n2=(int64_t)cb2;
      Hdr*r=uf_arr_like(ha,cb2); UF_PROTECT(&r);
      int k=uf_spv_index("matvec"); /* reversed: computes b·a via same kernel */
      int ok=k>=0&&uf_vk_run(k,cb2,uf_data(hb),(size_t)hb->len*8,uf_data(ha),(size_t)n*8,uf_data(r),(size_t)cb2*8,pc);
      UF_UNPROTECT();
      return ok?uf_mkp(r):uf_gpu_decline();
    }
    if(ha->len!=hb->len) return uf_gpu_decline();
    Hdr*r=uf_arr_like(ha,n); UF_PROTECT(&r);
    int k=uf_spv_index(eb[op]);
    int ok=k>=0&&uf_vk_run(k,n,uf_data(ha),(size_t)n*8,uf_data(hb),(size_t)n*8,uf_data(r),(size_t)n*8,pc);
    UF_UNPROTECT();
    return ok?uf_mkp(r):uf_gpu_decline();
  }
  /* broadcast */
  Hdr*h=ha?ha:hb;
  Cell sc=ha?b:a;
  if(!h||h->ety!=1||sc.tag==T_PTR) return uf_gpu_decline();
  uint64_t n=h->len;
  struct UFPC pc; memset(&pc,0,sizeof pc); pc.n0=(int64_t)n; pc.s=uf_f(sc); pc.rev=ha?0:1;
  Hdr*r=uf_arr_like(h,n); UF_PROTECT(&r);
  int k=uf_spv_index(bb_[op]);
  int ok=k>=0&&uf_vk_run(k,n,uf_data(h),(size_t)n*8,NULL,0,uf_data(r),(size_t)n*8,pc);
  UF_UNPROTECT();
  return ok?uf_mkp(r):uf_gpu_decline();
}
static int uf_gpu_reduce(const double*d,uint64_t n,const char*kname,double*out){
  uint64_t groups=(n+255)/256;
  double* partials=(double*)malloc(groups*sizeof(double));
  struct UFPC pc; memset(&pc,0,sizeof pc); pc.n0=(int64_t)n;
  int k=uf_spv_index(kname);
  if(k<0||!uf_vk_run(k,n,d,n*8,NULL,0,partials,groups*8,pc)){ free(partials); return 0; }
  /* second pass: reduce the partials (single group when small) */
  double final=0;
  if(groups==1){ final=partials[0]; }
  else if(groups<=256){
    double one; pc.n0=(int64_t)groups;
    if(!uf_vk_run(k,groups,partials,groups*8,NULL,0,&one,8,pc)){ free(partials); return 0; }
    final=one;
  } else {
    /* chain until one group remains */
    uint64_t g=groups;
    double* cur=partials;
    while(g>1){
      uint64_t ng=(g+255)/256;
      double* nxt=(double*)malloc(ng*sizeof(double));
      pc.n0=(int64_t)g;
      if(!uf_vk_run(k,g,cur,g*8,NULL,0,nxt,ng*8,pc)){ free(cur!=partials?cur:0); free(nxt); if(cur!=partials)free(partials); return 0; }
      if(cur!=partials) free(cur);
      cur=nxt; g=ng;
    }
    final=cur[0];
    if(cur!=partials) free(cur);
    free(partials);
  }
  if(groups==1) free(partials);
  *out=final;
  return 1;
}
#endif /* UF_GPU */

