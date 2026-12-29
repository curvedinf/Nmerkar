/* uruk supervisor — one restricted child per application invocation.
   The trusted parent keeps the listener, sessions and ledger writers.  The
   child inherits a copy of the application state, but receives a read-only
   ledger connection, a clean environment, no inherited descriptors, resource
   limits and a syscall filter.  Results and staged commits cross through
   shared memory; the parent validates and commits them. */

#include <stddef.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <linux/seccomp.h>
#include <linux/filter.h>
#include <linux/audit.h>
#include <fcntl.h>
#include <unistd.h>

#define URUK_SUP_BODY (1024u * 1024u)
#define URUK_SUP_HEADER (16u * 1024u)
#define URUK_SUP_VALUE 8192
#define URUK_SUP_ARGS (64u * 1024u)
#define URUK_SUP_TASKS 64
#define URUK_SUP_DEPS 64
#define URUK_SUP_SHARED_TEXT 1024

typedef struct UrukSupTask {
  char name[64], label[256];
  int arity, cnt, ndeps, terminal;
  long deps[URUK_SUP_DEPS];
} UrukSupTask;
typedef struct UrukSupWeave {
  int n, multi;
  char label[256], idem[33];
  int order[URUK_SUP_TASKS];
  UrukSupTask tasks[URUK_SUP_TASKS];
} UrukSupWeave;
typedef struct UrukSupSub {
  int weave, arity;
  char label[256], pool[64], args[URUK_SUP_ARGS], idem[33];
  UrukSupWeave plan;
} UrukSupSub;
typedef struct UrukSupWrite {
  char model[128], field[128], value[URUK_SUP_VALUE];
  int tag;
  long long id, expected;
} UrukSupWrite;
typedef struct UrukSupSeen {
  char model[128];
  long long id, revision, at_start;
} UrukSupSeen;
typedef struct UrukSupBound {
  long long job;
  char name[256];
} UrukSupBound;
typedef struct UrukSupAction {
  char name[64], label[256];
  int arity;
  long frame;
} UrukSupAction;
typedef struct UrukSupExposure {
  char pattern[256], name[64];
} UrukSupExposure;
typedef struct UrukSupSharedValue {
  Cell value;
  uint64_t initial_seq, final_seq;
  int is_string, unsupported;
  char text[URUK_SUP_SHARED_TEXT];
} UrukSupSharedValue;
typedef struct UrukSupervisorShared {
  volatile int ready, defer, shown, fatal;
  int status, uid, in_action;
  size_t body_len, headers_len;
  char ctype[64], headers[URUK_SUP_HEADER], body[URUK_SUP_BODY + 1];
  int nwrites;
  UrukSupWrite writes[URUK_REQ_WRITES];
  int nseen;
  UrukSupSeen seen[URUK_REQ_SEEN];
  int nsubs;
  UrukSupSub subs[URUK_REQ_SUBS];
  int nbound;
  UrukSupBound bound[URUK_BOUND];
  int nactions;
  UrukSupAction actions[1024];
  int nexposures;
  UrukSupExposure exposures[1024];
  int worker_ok, worker_cancelled;
  size_t worker_result_len, worker_error_len;
  char worker_result[URUK_SUP_BODY + 1], worker_error[4096], error[4096];
  long nshvars;
  UrukSupSharedValue shvars[1024];
} UrukSupervisorShared;

static UrukSupervisorShared* uruk_sup_shared;
static int uruk_sup_shown;
static int uruk_sup_wait(pid_t pid, UrukSupervisorShared* s);
static UrukResp* uruk_supervised_handle(UrukHttpReq* q);
static int uruk_label_by_name(const char* name, int arity, Cell* fn);

static int uruk_sup_enabled(void) {
  const char* v = getenv("URUK_SUPERVISOR");
  return v && *v && strcmp(v, "0") != 0;
}
static int uruk_sup_wanted(UrukHttpReq* q) {
  if (!uruk_sup_enabled()) return 0;
  if (uruk_starts(q->path, "/_uruk/") && !uruk_starts(q->path, "/_uruk/action/")) return 0;
  return 1;
}
static long uruk_sup_timeout(void) { return uruk_env_long("URUK_SUPERVISOR_TIMEOUT_MS", 5000); }
static long uruk_sup_memory(void) { return uruk_env_long("URUK_SUPERVISOR_MEMORY_BYTES", 134217728); }
static long uruk_sup_cpu(void) { return uruk_env_long("URUK_SUPERVISOR_CPU_SECONDS", 5); }

/* A supervised child may read, but never write, the parent's ledger.  An
   existing idempotency key lets a retry attach to the committed job instead
   of staging a duplicate. */
static long long uruk_job_find_idem(const char* idem) {
  if (!uruk_db_ok || !idem || !*idem) return 0;
  sqlite3_stmt* q = 0;
  long long id = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT id FROM jobs WHERE idem=?", -1, &q, 0) == SQLITE_OK) {
    sqlite3_bind_text(q, 1, idem, -1, SQLITE_STATIC);
    if (sqlite3_step(q) == SQLITE_ROW) id = sqlite3_column_int64(q, 0);
  }
  sqlite3_finalize(q);
  return id;
}

static void uruk_sup_text(char* dst, size_t cap, const char* src) {
  if (!src) src = "";
  size_t n = strlen(src);
  if (n >= cap) { if (uruk_sup_shared) uruk_sup_shared->fatal = 1; n = cap - 1; }
  memcpy(dst, src, n);
  dst[n] = 0;
}
static void uruk_sup_reset_locks(void) {
  pthread_mutex_init(&uruk_mu, 0);
  pthread_mutex_init(&uruk_db_mu, 0);
  pthread_mutex_init(&uruk_log_mu, 0);
  pthread_mutex_init(&uruk_pool_mu, 0);
  pthread_mutex_init(&uruk_name_mu, 0);
  pthread_mutex_init(&uruk_bound_mu, 0);
  pthread_mutex_init(&uruk_boot_mu, 0);
  pthread_mutex_init(&uruk_gc_mu, 0);
  pthread_mutex_init(&uf_fn_mu, 0);
  for (int i = 0; i < uruk_nmodels; i++) pthread_mutex_init(&uruk_models[i]->mu, 0);
  uruk_db_external_tx = 0;
  uruk_req = 0;
  uruk_regions = 0;
  uruk_shutdown = 0;
  uruk_jobs_stopping = 0;
  uf_gc_on = 0;
}

static void uruk_sup_capture_initial(void) {
  UrukSupervisorShared* s = uruk_sup_shared;
  if (!s) return;
  s->nshvars = uf_nshvars < 1024 ? uf_nshvars : 1024;
  for (long i = 0; i < s->nshvars; i++)
    s->shvars[i].initial_seq = atomic_load_explicit(&uf_shvars_tbl[i]->seq, memory_order_acquire);
}
static void uruk_sup_save_shared(void) {
  UrukSupervisorShared* s = uruk_sup_shared;
  if (!s) return;
  for (long i = 0; i < s->nshvars; i++) {
    UrukSupSharedValue* d = &s->shvars[i];
    d->final_seq = atomic_load_explicit(&uf_shvars_tbl[i]->seq, memory_order_acquire);
    if (d->final_seq == d->initial_seq) continue;
    Cell c = uf_sh_get(uf_shvars_tbl[i]);
    d->value = c;
    if (uruk_is_str(c)) {
      const char* text = uruk_cstr(c);
      size_t n = strlen(text);
      if (n >= sizeof(d->text)) { d->unsupported = 1; continue; }
      d->is_string = 1;
      memcpy(d->text, text, n + 1);
    } else if (c.tag == T_PTR && c.i) d->unsupported = 1;
  }
}
static int uruk_sup_merge_shared(UrukSupervisorShared* s) {
  for (long i = 0; i < s->nshvars; i++) {
    UrukSupSharedValue* d = &s->shvars[i];
    if (d->final_seq == d->initial_seq) continue;
    if (atomic_load_explicit(&uf_shvars_tbl[i]->seq, memory_order_acquire) != d->initial_seq) continue;
    if (d->unsupported) return -1;
    Cell c = d->is_string ? uruk_str(d->text) : d->value;
    uf_sh_set(uf_shvars_tbl[i], c);
  }
  return 0;
}

/* Save the request's staged state directly into shared memory.  No pointers
   or executable addresses cross the process boundary. */
static void uruk_sup_save_req(UrukReq* r) {
  UrukSupervisorShared* s = uruk_sup_shared;
  if (!s || !uruk_supervisor_child) return;
  s->uid = (int)r->uid;
  s->in_action = r->in_action;
  s->shown = uruk_sup_shown;
  s->nwrites = 0;
  for (int i = 0; i < r->nwrites; i++) {
    UrukWrite* w = &r->writes[i];
    UrukSupWrite* d = &s->writes[s->nwrites++];
    uruk_sup_text(d->model, sizeof(d->model), w->m->name);
    uruk_sup_text(d->field, sizeof(d->field), w->m->fields[w->field].name);
    d->id = w->id; d->expected = w->expected; d->tag = w->v.tag;
    if (w->v.tag == URK_STR) uruk_sup_text(d->value, sizeof(d->value), w->v.s ? w->v.s : "");
    else if (w->v.tag == URK_FLOAT) snprintf(d->value, sizeof(d->value), "%.17g", w->v.f);
    else snprintf(d->value, sizeof(d->value), "%lld", (long long)w->v.i);
  }
  s->nseen = 0;
  for (int i = 0; i < r->nseen; i++) {
    UrukSeen* v = &r->seen[i];
    UrukSupSeen* d = &s->seen[s->nseen++];
    uruk_sup_text(d->model, sizeof(d->model), v->m->name);
    d->id = v->id; d->revision = v->revision; d->at_start = v->at_start;
  }
  s->nsubs = 0;
  for (int i = 0; i < r->nsubs; i++) {
    UrukJobSub* v = &r->subs[i];
    UrukSupSub* d = &s->subs[s->nsubs++];
    d->weave = v->weave != 0; d->arity = v->arity;
    uruk_sup_text(d->label, sizeof(d->label), v->label ? v->label : "");
    uruk_sup_text(d->pool, sizeof(d->pool), v->pool ? v->pool : "");
    uruk_sup_text(d->args, sizeof(d->args), v->args ? v->args : "null");
    uruk_sup_text(d->idem, sizeof(d->idem), v->idem);
    if (!v->weave) continue;
    UrukWeavePlan* p = (UrukWeavePlan*)v->weave;
    UrukSupWeave* w = &d->plan;
    w->n = p->n; w->multi = p->multi;
    uruk_sup_text(w->label, sizeof(w->label), p->label ? p->label : "");
    uruk_sup_text(w->idem, sizeof(w->idem), p->idem_label ? p->idem_label : "");
    for (int k = 0; k < p->n && k < URUK_SUP_TASKS; k++) w->order[k] = (int)p->order[k];
    for (int k = 0; k < p->n && k < URUK_SUP_TASKS; k++) {
      UrukWeaveTask* t = &p->tasks[k];
      UrukSupTask* d2 = &w->tasks[k];
      if (p->n > URUK_SUP_TASKS || t->ndeps > URUK_SUP_DEPS) { s->fatal = 1; continue; }
      uruk_sup_text(d2->name, sizeof(d2->name), t->name ? t->name : "");
      uruk_sup_text(d2->label, sizeof(d2->label), t->label ? t->label : "");
      d2->arity = t->arity; d2->cnt = (int)t->cnt; d2->ndeps = t->ndeps; d2->terminal = t->terminal;
      for (int j = 0; j < t->ndeps && j < URUK_SUP_DEPS; j++) d2->deps[j] = t->deps[j];
    }
  }
  s->nbound = 0;
  for (int i = 0; i < uruk_nbound && i < URUK_BOUND; i++) {
    UrukSupBound* d = &s->bound[s->nbound++];
    d->job = uruk_bound[i].job;
    uruk_sup_text(d->name, sizeof(d->name), uruk_bound[i].name ? uruk_bound[i].name : "");
  }
  s->nactions = 0;
  for (int i = 0; i < uruk_nactions && i < 1024; i++) {
    UrukAction* a = uruk_actions[i];
    UrukSupAction* d = &s->actions[s->nactions++];
    uruk_sup_text(d->name, sizeof(d->name), a->name);
    UfFn* f = uf_fn(a->fn);
    uruk_sup_text(d->label, sizeof(d->label), f->nm);
    d->arity = a->arity; d->frame = a->frame;
  }
  s->nexposures = 0;
  for (int i = 0; i < uruk_nroutes && i < 1024; i++) {
    UrukRoute* rt = uruk_routes[i];
    for (int j = 0; j < rt->nexposed && s->nexposures < 1024; j++) {
      UrukSupExposure* d = &s->exposures[s->nexposures++];
      uruk_sup_text(d->pattern, sizeof(d->pattern), rt->pattern);
      uruk_sup_text(d->name, sizeof(d->name), rt->exposed[j]);
    }
  }
}
static void uruk_sup_note_shown(int shown) { uruk_sup_shown = shown; }
static void uruk_sup_defer(void) { if (uruk_sup_shared) uruk_sup_shared->defer = 1; }

static void uruk_sup_child_response(UrukResp* r) {
  uruk_sup_save_shared();
  UrukSupervisorShared* s = uruk_sup_shared;
  if (!s) _exit(2);
  if (!r) { s->fatal = 2; s->status = 500; s->ready = 1; _exit(2); }
  s->status = r->status;
  uruk_sup_text(s->ctype, sizeof(s->ctype), r->ctype ? r->ctype : "text/plain");
  const char* headers = r->headers ? r->headers : "";
  size_t hn = strlen(headers), bn = r->len;
  if (hn >= sizeof(s->headers) || bn > URUK_SUP_BODY) { s->fatal = 1; s->status = 500; }
  else {
    memcpy(s->headers, headers, hn); s->headers[hn] = 0; s->headers_len = hn;
    memcpy(s->body, r->body, bn); s->body[bn] = 0; s->body_len = bn;
  }
  const char* error = uf_die_last();
  if (error && *error) uruk_sup_text(s->error, sizeof(s->error), error);
  __sync_synchronize();
  s->ready = 1;
  _exit(s->fatal ? 2 : 0);
}

static void uruk_sup_seccomp(void) {
#ifdef __linux__
  struct sock_filter filter[] = {
    BPF_STMT(BPF_LD + BPF_W + BPF_ABS, offsetof(struct seccomp_data, nr)),
#define URUK_DENY(n) BPF_JUMP(BPF_JMP + BPF_JEQ + BPF_K, (n), 0, 1), BPF_STMT(BPF_RET + BPF_K, SECCOMP_RET_ERRNO)
#ifdef __NR_open
    URUK_DENY(__NR_open),
#endif
#ifdef __NR_openat
    URUK_DENY(__NR_openat),
#endif
#ifdef __NR_openat2
    URUK_DENY(__NR_openat2),
#endif
#ifdef __NR_creat
    URUK_DENY(__NR_creat),
#endif
#ifdef __NR_execve
    URUK_DENY(__NR_execve),
#endif
#ifdef __NR_execveat
    URUK_DENY(__NR_execveat),
#endif
#ifdef __NR_fork
    URUK_DENY(__NR_fork),
#endif
#ifdef __NR_vfork
    URUK_DENY(__NR_vfork),
#endif
#ifdef __NR_clone
    URUK_DENY(__NR_clone),
#endif
#ifdef __NR_clone3
    URUK_DENY(__NR_clone3),
#endif
#ifdef __NR_socket
    URUK_DENY(__NR_socket),
#endif
#ifdef __NR_connect
    URUK_DENY(__NR_connect),
#endif
#ifdef __NR_accept
    URUK_DENY(__NR_accept),
#endif
#ifdef __NR_accept4
    URUK_DENY(__NR_accept4),
#endif
#ifdef __NR_sendto
    URUK_DENY(__NR_sendto),
#endif
#ifdef __NR_sendmsg
    URUK_DENY(__NR_sendmsg),
#endif
#ifdef __NR_recvfrom
    URUK_DENY(__NR_recvfrom),
#endif
#ifdef __NR_recvmsg
    URUK_DENY(__NR_recvmsg),
#endif
#ifdef __NR_ptrace
    URUK_DENY(__NR_ptrace),
#endif
#ifdef __NR_process_vm_writev
    URUK_DENY(__NR_process_vm_writev),
#endif
#ifdef __NR_bpf
    URUK_DENY(__NR_bpf),
#endif
#ifdef __NR_perf_event_open
    URUK_DENY(__NR_perf_event_open),
#endif
#ifdef __NR_mount
    URUK_DENY(__NR_mount),
#endif
#ifdef __NR_umount2
    URUK_DENY(__NR_umount2),
#endif
#ifdef __NR_reboot
    URUK_DENY(__NR_reboot),
#endif
#ifdef __NR_ptrace
    URUK_DENY(__NR_ptrace),
#endif
    BPF_STMT(BPF_RET + BPF_K, SECCOMP_RET_ALLOW),
#undef URUK_DENY
  };
  struct sock_fprog program = { .len = (unsigned short)(sizeof(filter) / sizeof(filter[0])), .filter = filter };
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program)) {
    if (uruk_sup_shared) uruk_sup_shared->fatal = 3;
  }
#endif
}

static void uruk_sup_close_fds(const char* path, int keep_stderr) {
  char* resolved = realpath(path, 0);
  const char* base = resolved ? resolved : path;
  char wal[4096], shm[4096], journal[4096];
  snprintf(wal, sizeof(wal), "%s-wal", base);
  snprintf(shm, sizeof(shm), "%s-shm", base);
  snprintf(journal, sizeof(journal), "%s-journal", base);
  for (int fd = 0; fd < 1024; fd++) {
    if (fd == 2 && keep_stderr) continue;
    char link[64], target[4096];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, target, sizeof(target) - 1);
    int keep = 0;
    if (n > 0) {
      target[n] = 0;
      keep = !strcmp(target, base) || !strcmp(target, wal) || !strcmp(target, shm) || !strcmp(target, journal);
    }
    if (!keep) close(fd);
  }
  free(resolved);
}

static int uruk_sup_child_setup(void) {
  uruk_supervisor_child = 1;
  uruk_sup_shown = 0;
  uruk_sup_reset_locks();
  uruk_sup_capture_initial();
#ifdef __linux__
  if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() == 1) _exit(2);
#endif
  char* path = uruk_strdup(uruk_env("URUK_DB", "uruk.sqlite3"));
  long memory_budget = uruk_sup_memory();
  long cpu_budget = uruk_sup_cpu();
  int debug = getenv("URUK_SUPERVISOR_DEBUG") != 0;
  clearenv();
  setenv("NK_CAP_CEILING", "", 1);
  setenv("URUK_DB", path, 1);
  setenv("LC_ALL", "C", 1);
  uf_rt_ceiling();
  uruk_sup_close_fds(path, debug);
  free(path);
  if (!uruk_db) {
    if (uruk_sup_shared) { uruk_sup_shared->fatal = 2; uruk_sup_shared->status = 500; uruk_sup_shared->ready = 1; }
    return -1;
  }
  uruk_db_ok = 1;
  sqlite3_exec(uruk_db, "PRAGMA query_only=ON", 0, 0, 0);
  struct rlimit lim;
  if (memory_budget > 0) {
    lim.rlim_cur = lim.rlim_max = (rlim_t)memory_budget;
    if (setrlimit(RLIMIT_AS, &lim)) perror("setrlimit AS");
  }
  lim.rlim_cur = lim.rlim_max = (rlim_t)cpu_budget;
  if (setrlimit(RLIMIT_CPU, &lim)) perror("setrlimit CPU");
  lim.rlim_cur = lim.rlim_max = URUK_SUP_BODY;
  setrlimit(RLIMIT_FSIZE, &lim);
  uruk_sup_seccomp();
  if (uruk_sup_shared && uruk_sup_shared->fatal) return -1;
  sqlite3_stmt* qry = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT 1", -1, &qry, 0) == SQLITE_OK) sqlite3_finalize(qry);
  return 0;
}
static void uruk_sup_child_main(UrukHttpReq* q) {
  if (uruk_sup_child_setup() != 0) _exit(2);
  UrukResp* r = uruk_handle_safely(q);
  uruk_sup_child_response(r);
}

static void uruk_sup_worker_result(int ok, const char* result, const char* error, int cancelled) {
  UrukSupervisorShared* s = uruk_sup_shared;
  if (!s) return;
  s->worker_ok = ok; s->worker_cancelled = cancelled;
  const char* text = ok ? (result ? result : "null") : (error ? error : "worker failed");
  size_t n = strlen(text);
  if (ok && n > URUK_SUP_BODY) { s->fatal = 1; n = URUK_SUP_BODY; }
  if (!ok && n >= sizeof(s->worker_error)) { s->fatal = 1; n = sizeof(s->worker_error) - 1; }
  if (ok) {
    memcpy(s->worker_result, text, n); s->worker_result[n] = 0; s->worker_result_len = n;
  } else {
    memcpy(s->worker_error, text, n); s->worker_error[n] = 0; s->worker_error_len = n;
  }
  __sync_synchronize();
  s->ready = 1;
}
static void uruk_sup_worker_main(UrukClaimed* c) {
  uruk_supervisor_worker = 1;
  if (uruk_sup_child_setup() != 0) _exit(2);
  uruk_run_claimed(c);
  uruk_sup_save_shared();
  if (uruk_sup_shared && !uruk_sup_shared->ready) {
    uruk_sup_shared->fatal = 2;
    uruk_sup_shared->ready = 1;
  }
  _exit(uruk_sup_shared && uruk_sup_shared->fatal ? 2 : 0);
}
static void uruk_supervised_claim(UrukClaimed* c) {
  UrukSupervisorShared* s = (UrukSupervisorShared*)mmap(0, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (s == MAP_FAILED) {
    uruk_step_retry(c->step, c->token, "cannot allocate the worker supervisor channel");
    return;
  }
  memset(s, 0, sizeof(*s));
  uruk_sup_shared = s;
  pid_t pid = fork();
  if (pid == 0) uruk_sup_worker_main(c);
  if (pid < 0) {
    uruk_sup_shared = 0; munmap(s, sizeof(*s));
    uruk_step_retry(c->step, c->token, "cannot start the isolated worker");
    return;
  }
  int waited = uruk_sup_wait(pid, s);
  uruk_sup_shared = 0;
  if (waited <= 0) {
    uruk_step_retry(c->step, c->token, waited < 0 ? "the isolated worker timed out" : "the isolated worker died");
  } else if (!s->fatal && uruk_sup_merge_shared(s) != 0) {
    uruk_step_retry(c->step, c->token, "the isolated worker returned an unsupported shared value");
  } else if (s->fatal) {
    uruk_step_retry(c->step, c->token, "the isolated worker returned an invalid result");
  } else if (s->worker_ok) {
    int cancelled = s->worker_cancelled;
    UrukJobInfo ji;
    if (uruk_job_info(c->job, &ji)) {
      cancelled |= ji.cancel_requested && ji.state == UJ_RUNNING;
      uruk_job_info_free(&ji);
    }
    uruk_step_finish(c->step, c->token, s->worker_result, cancelled);
  } else {
    uruk_step_retry(c->step, c->token, s->worker_error_len ? s->worker_error : "the isolated worker failed");
  }
  munmap(s, sizeof(*s));
}

static UrukResp* uruk_sup_response(UrukSupervisorShared* s) {
  if (s->error[0]) uruk_log("isolated invocation: %s", s->error);
  if (s->fatal || s->status >= 500) return uruk_json_error(s->status ? s->status : 500, "the isolated invocation failed");
  UrukResp* r = uruk_resp_new(s->status, s->ctype);
  r->ctype_owned = uruk_strdup(s->ctype);
  r->ctype = r->ctype_owned;
  free(r->body);
  r->body = uruk_strndup(s->body, s->body_len);
  r->len = s->body_len;
  if (s->headers_len) r->headers = uruk_strndup(s->headers, s->headers_len);
  return r;
}

static int uruk_sup_wait(pid_t pid, UrukSupervisorShared* s) {
  long long deadline = uruk_now_ms() + uruk_sup_timeout();
  for (;;) {
    if (s->ready) { int status; waitpid(pid, &status, 0); return 1; }
    int status = 0;
    pid_t got = waitpid(pid, &status, WNOHANG);
    if (got == pid) return 0;
    if (uruk_now_ms() >= deadline) {
      kill(pid, SIGKILL); waitpid(pid, &status, 0); return -1;
    }
    struct timespec ts = { 0, 10000000 };
    nanosleep(&ts, 0);
  }
}

static UrukResp* uruk_sup_once(UrukHttpReq* q, UrukSupervisorShared** out) {
  UrukSupervisorShared* s = (UrukSupervisorShared*)mmap(0, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (s == MAP_FAILED) return uruk_json_error(500, "cannot allocate the supervisor channel");
  memset(s, 0, sizeof(*s));
  uruk_sup_shared = s;
  pid_t pid = fork();
  if (pid == 0) uruk_sup_child_main(q);
  if (pid < 0) { uruk_sup_shared = 0; munmap(s, sizeof(*s)); return uruk_json_error(500, "cannot start the isolated invocation"); }
  int waited = uruk_sup_wait(pid, s);
  uruk_sup_shared = 0;
  if (waited <= 0) {
    munmap(s, sizeof(*s));
    return uruk_json_error(waited < 0 ? 504 : 500, waited < 0 ? "the isolated invocation timed out" : "the isolated invocation died");
  }
  *out = s;
  return uruk_sup_response(s);
}

static UrukWeavePlan* uruk_sup_weave_plan(UrukSupWeave* w) {
  UrukWeavePlan* p = (UrukWeavePlan*)calloc(1, sizeof(*p));
  if (!p) return 0;
  p->n = w->n; p->multi = w->multi;
  p->label = uruk_strdup(w->label); p->idem_label = uruk_strdup(w->idem);
  p->tasks = (UrukWeaveTask*)calloc((size_t)(p->n ? p->n : 1), sizeof(*p->tasks));
  p->order = (long*)calloc((size_t)(p->n ? p->n : 1), sizeof(long));
  if (!p->label || !p->idem_label || !p->tasks || !p->order) { uruk_weave_plan_free(p); return 0; }
  for (int i = 0; i < p->n; i++) {
    p->order[i] = w->order[i];
    UrukWeaveTask* t = &p->tasks[i]; UrukSupTask* d = &w->tasks[i];
    t->name = uruk_strdup(d->name); t->label = uruk_strdup(d->label);
    t->arity = d->arity; t->cnt = d->cnt; t->ndeps = d->ndeps; t->terminal = d->terminal;
    t->deps = (long*)calloc((size_t)(t->ndeps ? t->ndeps : 1), sizeof(long));
    if (!t->name || !t->label || !t->deps) { uruk_weave_plan_free(p); return 0; }
    for (int j = 0; j < t->ndeps; j++) t->deps[j] = d->deps[j];
  }
  return p;
}

static void uruk_sup_free_req(UrukReq* r) {
  for (int i = 0; i < r->nwrites; i++) uruk_value_clear(&r->writes[i].v);
  for (int i = 0; i < r->nsubs; i++) {
    free(r->subs[i].label); free(r->subs[i].pool); free(r->subs[i].args);
    uruk_weave_plan_free(r->subs[i].weave);
  }
}

static void uruk_sup_merge_session(UrukHttpReq* q, UrukSupervisorShared* s, int merge) {
  if (!merge) return;
  char* sid = uruk_cookie(q, "uruk_sid");
  UrukSession* session = uruk_session_get(sid);
  free(sid);
  if (!session) return;
  UrukSeen seen[URUK_REQ_SEEN]; int n = 0;
  for (int i = 0; i < s->nseen && n < URUK_REQ_SEEN; i++) {
    UrukModel* m = uruk_model_find(s->seen[i].model);
    if (!m) continue;
    seen[n].m = m; seen[n].id = s->seen[i].id;
    seen[n].revision = s->seen[i].revision; seen[n].at_start = s->seen[i].at_start; n++;
  }
  uruk_session_merge(session, seen, n);
  uruk_session_unref(session);
}
static void uruk_sup_merge_bound(UrukSupervisorShared* s) {
  for (int i = 0; i < s->nbound; i++) uruk_bound_set(s->bound[i].job, s->bound[i].name);
}
static void uruk_sup_merge_actions(UrukSupervisorShared* s) {
  for (int i = 0; i < s->nactions; i++) {
    UrukSupAction* d = &s->actions[i];
    if (uruk_action_find(d->name)) continue;
    const char* label = uruk_name_intern(d->label);
    if (!label) continue;
    Cell fn = uf_mki(0);
    if (!uruk_label_by_name(label, d->arity, &fn)) continue;
    UrukAction* a = (UrukAction*)calloc(1, sizeof(*a));
    if (!a) continue;
    a->name = uruk_strdup(d->name);
    a->fn = fn; a->frame = d->frame; a->arity = d->arity;
    pthread_mutex_lock(&uruk_mu);
    if (uruk_nactions >= 1024) {
      pthread_mutex_unlock(&uruk_mu);
      free(a->name); free(a);
      continue;
    }
    uruk_actions[uruk_nactions++] = a;
    pthread_mutex_unlock(&uruk_mu);
  }
  for (int i = 0; i < s->nexposures; i++) {
    UrukSupExposure* d = &s->exposures[i];
    pthread_mutex_lock(&uruk_mu);
    UrukRoute* rt = 0;
    for (int j = 0; j < uruk_nroutes; j++)
      if (!strcmp(uruk_routes[j]->pattern, d->pattern)) { rt = uruk_routes[j]; break; }
    pthread_mutex_unlock(&uruk_mu);
    if (rt) uruk_route_expose(rt, d->name);
  }
}

static int uruk_sup_validate_job_args(const char* label, const char* text, char* err, size_t errn) {
  Cell textc = uruk_str(text);
  UF_PROTECT((void**)(void*)&textc.i);
  UrukJsonArg ja;
  ja.cx = main_cx; ja.in = textc; ja.out = uf_mki(0);
  UF_PROTECT((void**)(void*)&ja.out.i);
  int ok = uf_try_host(main_cx, uruk_parse_cb, &ja);
  if (ok) ok = uruk_validate_args(label, ja.out, err, errn);
  UF_UNPROTECT();
  UF_UNPROTECT();
  return ok;
}

static int uruk_sup_commit(UrukHttpReq* q, UrukSupervisorShared* s, int* changed) {
  if (s->uid != (int)uruk_session_uid(q)) return 403;
  UrukReq r;
  memset(&r, 0, sizeof(r));
  r.cx = main_cx; r.uid = s->uid; r.in_action = s->in_action;
  for (int i = 0; i < s->nwrites; i++) {
    UrukSupWrite* d = &s->writes[i];
    UrukModel* m = uruk_model_find(d->model);
    if (!m) { uruk_sup_free_req(&r); return 403; }
    int field = uruk_model_field(m, d->field);
    if (field < 0) { uruk_sup_free_req(&r); return 403; }
    if (d->tag != m->fields[field].tag) { uruk_sup_free_req(&r); return 400; }
    UrukWrite* w = &r.writes[r.nwrites];
    w->m = m; w->field = field; w->id = d->id; w->expected = d->expected; w->v.tag = d->tag;
    char* end = 0;
    errno = 0;
    if (d->tag == URK_STR) {
      w->v.s = uruk_strdup(d->value);
      if (!w->v.s) { uruk_sup_free_req(&r); return 500; }
    } else if (d->tag == URK_FLOAT) {
      w->v.f = strtod(d->value, &end);
      if (errno || *end || !isfinite(w->v.f)) { uruk_sup_free_req(&r); return 400; }
    } else {
      w->v.i = strtoll(d->value, &end, 10);
      if (errno || *end || (d->tag == URK_BOOL && w->v.i != 0 && w->v.i != 1)) {
        uruk_sup_free_req(&r); return 400;
      }
    }
    r.nwrites++;
  }
  for (int i = 0; i < s->nseen; i++) {
    UrukModel* m = uruk_model_find(s->seen[i].model);
    if (!m) continue;
    UrukSeen* v = &r.seen[r.nseen++];
    v->m = m; v->id = s->seen[i].id; v->revision = s->seen[i].revision; v->at_start = s->seen[i].at_start;
  }
  for (int i = 0; i < s->nsubs; i++) {
    UrukSupSub* d = &s->subs[i];
    if (!d->weave) {
      const char* label = uruk_name_intern(d->label);
      Cell fn = uf_mki(0);
      if (!label || !uruk_label_by_name(label, d->arity, &fn)) { uruk_sup_free_req(&r); return 404; }
      char why[512];
      if (!uruk_sup_validate_job_args(d->label, d->args, why, sizeof(why))) { uruk_sup_free_req(&r); return 400; }
    }
    UrukJobSub* v = &r.subs[r.nsubs++];
    v->label = uruk_strdup(d->label); v->pool = uruk_strdup(d->pool); v->args = uruk_strdup(d->args);
    v->arity = d->arity; snprintf(v->idem, sizeof(v->idem), "%s", d->idem);
    v->weave = d->weave ? uruk_sup_weave_plan(&d->plan) : 0;
    if (d->weave && !v->weave) { uruk_sup_free_req(&r); return 500; }
    if (v->weave) {
      UrukWeavePlan* p = (UrukWeavePlan*)v->weave;
      for (int k = 0; k < p->n; k++) {
        const char* label = uruk_name_intern(p->tasks[k].label);
        Cell fn = uf_mki(0);
        if (!label || !uruk_label_by_name(label, p->tasks[k].arity, &fn)) { uruk_sup_free_req(&r); return 404; }
      }
    }
  }
  char* why = 0;
  int status = uruk_commit(&r, &why, changed);
  if (!status) {
    for (int i = 0; i < r.nseen && i < s->nseen; i++) {
      s->seen[i].revision = r.seen[i].revision; s->seen[i].at_start = r.seen[i].at_start;
    }
    uruk_sup_merge_session(q, s, 1);
  }
  free(why);
  uruk_sup_free_req(&r);
  return status;
}

static UrukResp* uruk_sup_action_render(UrukHttpReq* q, int changed) {
  char* path = uruk_query_param(q, "__path");
  if (!path || path[0] != '/') { free(path); return uruk_json_error(400, "the action page path is missing"); }
  UrukHttpReq page = *q;
  page.method = "GET"; page.path = path; page.query = ""; page.body = 0; page.body_len = 0;
  UrukResp* rendered = uruk_supervised_handle(&page);
  UrukResp* out;
  if (rendered->status == 200) {
    char* html = uruk_json_quote(rendered->body ? rendered->body : "");
    out = uruk_json_owned(200, uruk_fmt("{\"ok\":true,\"changed\":%d,\"html\":%s}", changed, html));
    free(html);
  } else out = uruk_json_response(200, uruk_fmt("{\"ok\":true,\"changed\":%d,\"html\":null,\"reload\":true}", changed));
  uruk_resp_free(rendered);
  free(path);
  return out;
}

static UrukResp* uruk_supervised_handle(UrukHttpReq* q) {
  int action = uruk_starts(q->path, "/_uruk/action/");
  for (int attempt = 0; attempt < 3; attempt++) {
    UrukSupervisorShared* s = 0;
    UrukResp* response = uruk_sup_once(q, &s);
    if (!s) return response;
    if (uruk_sup_merge_shared(s) != 0) {
      uruk_resp_free(response);
      munmap(s, sizeof(*s));
      return uruk_json_error(500, "the isolated invocation returned an unsupported shared value");
    }
    if (s->fatal) {
      uruk_resp_free(response);
      munmap(s, sizeof(*s));
      return uruk_json_error(500, "the isolated invocation returned an invalid result");
    }
    if (s->defer) {
      if (!action) { uruk_resp_free(response); munmap(s, sizeof(*s)); return uruk_json_error(500, "invalid deferred invocation"); }
      int changed = 0;
      int status = uruk_sup_commit(q, s, &changed);
      uruk_sup_merge_bound(s);
      uruk_sup_merge_actions(s);
      uruk_resp_free(response);
      munmap(s, sizeof(*s));
      if (status) return uruk_json_error(status, "the isolated action could not be committed");
      return uruk_sup_action_render(q, changed);
    }
    if (s->nsubs && !action) {
      int changed = 0;
      int status = uruk_sup_commit(q, s, &changed);
      uruk_sup_merge_bound(s);
      uruk_sup_merge_actions(s);
      if (status) { uruk_resp_free(response); munmap(s, sizeof(*s)); return uruk_json_error(status, "the isolated jobs could not be committed"); }
      if (attempt < 2) { uruk_resp_free(response); munmap(s, sizeof(*s)); continue; }
    }
    uruk_sup_merge_session(q, s, s->shown);
    uruk_sup_merge_bound(s);
    uruk_sup_merge_actions(s);
    munmap(s, sizeof(*s));
    return response;
  }
  return uruk_json_error(500, "the isolated invocation did not settle");
}
