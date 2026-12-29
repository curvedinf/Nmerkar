/* ================= weave: static task DAG + dynamic fanout ================= */
typedef void(*UfRun)(Ctx*,long);
typedef struct WeaveTaskS { long pc; int ninputs; int* inputs; long count; Cell result; _Atomic int state; double t0,t1; long items; long retries; long tolerated; } WeaveTask;
static void uf_weave_mark(struct WeaveJobS* j){ if(!j)return; for(int i=0;i<j->n;i++) uf_mark_cell(j->ts[i].result); }
static double uf_nowd(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts); return ts.tv_sec+ts.tv_nsec/1e9; }

/* fanout coordination: feeder drains the (iterable) first input into an
   internal bounded chan; `count` workers pull items dynamically. Broadcast
   inputs (declared after the first) sit beneath the item on each worker's
   initial stack. Results collect in completion order. */
typedef struct { WeaveJob* j; WeaveTask* t; Ring* q; Dyn* results; pthread_mutex_t* rmu; Iter* it; Ctx* fcx; } UfFan;
static void* uf_fan_feeder(void* arg){
  UfFan* f=(UfFan*)arg;
  Cell v;
  while(uf_iter_next(f->fcx,f->it,&v)) ring_enq(f->q,v);
  ring_close(f->q);
  return 0;
}
static void* uf_fan_worker(void* arg){
  UfFan* f=(UfFan*)arg;
  WeaveTask* t=f->t; WeaveJob* j=f->j;
  Ctx* c=ctx_new(1<<16,1<<12);
  uf_cur_task=t;
  Cell item;
  while(ring_deq1(f->q,&item)==0){
    /* initial stack: the fanout item deepest, broadcast inputs (declared
       after the first) above it — the reversed param pops bind the first
       declared input to the item and later inputs to the broadcasts */
    pushc(c,item);
    for(int k=1;k<t->ninputs;k++) pushc(c,j->ts[t->inputs[k]].result);
    j->run(c,t->pc);
    Cell r = c->sp>0 ? c->ds[c->sp-1] : uf_mki(0);
    c->sp=0; c->csp=0; c->lsp=0; c->local_base=0; c->local_fsp=0;
    pthread_mutex_lock(f->rmu);
    f->results=uf_dyn_push2(f->results,r);
    t->items++;
    pthread_mutex_unlock(f->rmu);
  }
  uf_cur_task=0;
  ctx_free(c);
  return 0;
}
static void uf_run_fanout(WeaveJob* j, WeaveTask* t){
  Cell input = j->ts[t->inputs[0]].result;
  Iter* it = uf_iter_new(input); /* dies if not iterable */
  Ring* q = uf_ring_new(64);
  Dyn* results = uf_dyn_new(8);
  pthread_mutex_t rmu; pthread_mutex_init(&rmu,0);
  UF_PROTECT(&it); UF_PROTECT(&q); UF_PROTECT(&results);
  UfFan f; f.j=j; f.t=t; f.q=q; f.results=results; f.rmu=&rmu; f.it=it;
  f.fcx=ctx_new(1<<12,1<<8);
  pthread_t ft; if(pthread_create(&ft,0,uf_fan_feeder,&f))die("WEAVE: feeder thread");
  long nw=t->count; if(nw<1)nw=1; if(nw>64)nw=64;
  pthread_t th[64];
  for(long i=0;i<nw;i++) if(pthread_create(&th[i],0,uf_fan_worker,&f))die("WEAVE: worker thread");
  for(long i=0;i<nw;i++) pthread_join(th[i],0);
  pthread_join(ft,0);
  ctx_free(f.fcx);
  UF_UNPROTECT(); UF_UNPROTECT(); UF_UNPROTECT();
  t->result=uf_mkp(f.results);
  pthread_mutex_destroy(&rmu);
}
/* ---- weave worker loop: claim ready tasks, run, publish ---- */
static void* uf_worker(void*arg){
  WeaveJob*j=(WeaveJob*)arg;
  for(;;){
    int pick=-1;
    /* graceful shutdown: stop scheduling new tasks. Running tasks finish,
       then the weave drains and run returns; tasks that never started stay
       pending (their results remain uninitialized). */
    if(atomic_load(&j->shutdown)){
      int running = 0;
      for(int i=0;i<j->n;i++) if(atomic_load(&j->ts[i].state)==1){running=1;break;}
      if(!running) return 0;
      sched_yield(); continue;
    }
    for(int i=0;i<j->n;i++){
      if(atomic_load(&j->ts[i].state)!=0) continue;
      int ready=1;
      for(int k=0;k<j->ts[i].ninputs;k++) if(atomic_load(&j->ts[j->ts[i].inputs[k]].state)!=2){ready=0;break;}
      if(!ready) continue;
      int exp=0;
      if(atomic_compare_exchange_strong(&j->ts[i].state,&exp,1)){ pick=i; break; }
    }
    if(pick<0){
      int alldone=1; for(int i=0;i<j->n;i++) if(atomic_load(&j->ts[i].state)!=2){alldone=0;break;}
      if(alldone) return 0;
      sched_yield(); continue;
    }
    WeaveTask*t=&j->ts[pick];
    t->t0=uf_nowd();
    uf_cur_task=t;
    if(t->count>1){
      uf_run_fanout(j,t);
    } else {
      Ctx*c=ctx_new(1<<16,1<<12);
      for(int k=0;k<t->ninputs;k++) pushc(c,j->ts[t->inputs[k]].result);
      j->run(c,t->pc);
      t->result = c->sp>0 ? c->ds[c->sp-1] : uf_mki(0);
      t->items = 1;
      ctx_free(c);
    }
    uf_cur_task=0;
    t->t1=uf_nowd();
    atomic_store(&t->state,2);
  }
}
static void uf_weave(Ctx*cx,WeaveTask*ts,int n,UfRun run){
  (void)cx;
  uf_gc_worker_enter();
  long ncpu=sysconf(_SC_NPROCESSORS_ONLN);
  long total=0; for(int i=0;i<n;i++) total += ts[i].count>1?ts[i].count:1;
  int nw=(int)total; if(ncpu>0&&(long)nw>ncpu)nw=(int)ncpu; if(nw<1)nw=1; if(nw>64)nw=64;
  WeaveJob j={ts,n,run,0};
  uf_active_job=&j;
  if(nw<=1){ uf_worker(&j); }
  else {
    pthread_t th[64];
    for(int i=0;i<nw-1;i++) pthread_create(&th[i],0,uf_worker,&j);
    uf_worker(&j);
    for(int i=0;i<nw-1;i++) pthread_join(th[i],0);
  }
  uf_active_job=0;
  uf_gc_worker_leave();
  if(getenv("NK_WEAVE_DEBUG")){
    for(int i=0;i<n;i++){
      WeaveTask*t=&ts[i];
      fprintf(stderr,"weave: task pc=%ld wall=%.3fms workers=%ld items=%ld retries=%ld tolerated=%ld\n",
        t->pc,(t->t1-t->t0)*1e3,t->count,t->items,t->retries,t->tolerated);
    }
  }
}

