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
#include <grp.h>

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
  char label[256], pool[64], args[URUK_SUP_ARGS], scope[8192], idem[33];
  UrukSupWeave plan;
} UrukSupSub;
typedef struct UrukSupWrite {
  char model[128], field[128], value[URUK_SUP_VALUE];
  int tag;
  long long id, expected;
} UrukSupWrite;
typedef struct UrukSupSeen {
  char model[128];
  char route[256];
  long long id, revision, at_start;
  int current;
} UrukSupSeen;
typedef struct UrukSupBound {
  long long job;
  char name[256];
  char scope[8192];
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
typedef struct UrukSupChannel {
  uint64_t magic, operations, budget;
  char entry[256], identity[160];
} UrukSupChannel;
typedef struct UrukSupervisorShared {
  UrukSupChannel channel;
  volatile int ready, defer, shown, fatal;
  int status, uid, in_action;
  /* The child records the OS identity it actually assumed before it marks
     the invocation ready.  The parent compares these values instead of
     racing `/proc/<pid>/status` against a child that may have already exited. */
  uint32_t actual_uid, actual_euid;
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
  /* A supervised request can ask the trusted parent to perform a synchronous
     apply in its named pool.  The child never forks or starts a local pool. */
  volatile int apply_request, apply_done, apply_arity;
  char apply_pool[64], apply_label[256], apply_args[URUK_SUP_ARGS];
  char apply_result[URUK_SUP_BODY + 1], apply_error[4096];
  long nshvars;
  UrukSupSharedValue shvars[1024];
} UrukSupervisorShared;

static _Thread_local UrukSupervisorShared* uruk_sup_shared;
static _Thread_local int uruk_sup_shown;
static int uruk_sup_wait(pid_t pid, UrukSupervisorShared* s);
static long uruk_sup_memory(void);
static void uruk_sup_pool_start(void);
static void uruk_sup_pool_stop(void);
static UrukResp* uruk_supervised_handle(UrukHttpReq* q);
static int uruk_label_by_name(const char* name, int arity, Cell* fn);

static int uruk_sup_enabled(void) {
  const char* v = getenv("URUK_SUPERVISOR");
  return v && *v && strcmp(v, "0") != 0;
}
static int uruk_sup_env_flag(const char* name) {
  const char* v = getenv(name);
  return v && *v && strcmp(v, "0") != 0;
}
static UrukSupChannel uruk_sup_request_channel(UrukHttpReq* q) {
  UrukSupChannel c;
  memset(&c, 0, sizeof(c));
  c.magic = URUK_SUP_CHANNEL_MAGIC;
  c.operations = URUK_SUP_OP_READ | URUK_SUP_OP_JOB;
  if (uruk_starts(q->path, "/_uruk/action/")) c.operations |= URUK_SUP_OP_WRITE;
  c.budget = (uint64_t)uruk_sup_memory();
  const char* entry = q->path;
  char* page = 0;
  if (uruk_starts(q->path, "/_uruk/action/")) {
    page = uruk_query_param(q, "__path");
    if (page && page[0] == '/') entry = page;
  }
  char* vals[16];
  int nv = 0;
  UrukRoute* rt = uruk_route_match(entry, vals, &nv);
  if (rt && rt->pattern) entry = rt->pattern;
  for (int i = 0; i < nv; i++) free(vals[i]);
  snprintf(c.entry, sizeof(c.entry), "%s", entry ? entry : q->path);
  free(page);
  char* nonce = uruk_random_hex();
  snprintf(c.identity, sizeof(c.identity), "%s %s %s", q->method ? q->method : "", q->target ? q->target : "", nonce ? nonce : "");
  free(nonce);
  return c;
}
static UrukSupChannel uruk_sup_worker_channel(UrukClaimed* c) {
  UrukSupChannel ch;
  memset(&ch, 0, sizeof(ch));
  ch.magic = URUK_SUP_CHANNEL_MAGIC;
  ch.operations = URUK_SUP_OP_READ;
  ch.budget = (uint64_t)uruk_sup_memory();
  snprintf(ch.entry, sizeof(ch.entry), "%s", c->label ? c->label : "");
  snprintf(ch.identity, sizeof(ch.identity), "%s/%lld/%lld/%s", c->task, c->step, c->job, c->token);
  return ch;
}
static int uruk_sup_channel_equal(UrukSupChannel* a, UrukSupChannel* b) {
  return a->magic == b->magic && a->operations == b->operations && a->budget == b->budget &&
         !strcmp(a->entry, b->entry) && !strcmp(a->identity, b->identity);
}
static void uruk_sup_require_channel(uint64_t operation, const char* what) {
  if (!uruk_supervisor_child) return;
  if (!uruk_sup_shared || uruk_sup_shared->channel.magic != URUK_SUP_CHANNEL_MAGIC ||
      !(uruk_sup_shared->channel.operations & operation))
    uruk_fail("channel: %s is not granted to this invocation", what);
}

/* Do not let a child inherit the ledger mutex or SQLite's internal mutex in
   a held state.  The child resets its copy during setup; the parent resumes
   immediately after a successful fork. */
static pid_t uruk_sup_fork(void) {
  pthread_mutex_lock(&uruk_db_mu);
  pid_t pid = fork();
  if (pid > 0) pthread_mutex_unlock(&uruk_db_mu);
  return pid;
}

static int uruk_sup_wanted(UrukHttpReq* q) {
  if (!uruk_sup_enabled()) return 0;
  if (uruk_starts(q->path, "/_uruk/") && !uruk_starts(q->path, "/_uruk/action/")) return 0;
  return 1;
}
static long uruk_sup_timeout(void) { return uruk_env_long("URUK_SUPERVISOR_TIMEOUT_MS", 5000); }
static long uruk_sup_memory(void) { return uruk_env_long("URUK_SUPERVISOR_MEMORY_BYTES", 134217728); }
static long uruk_sup_cpu(void) { return uruk_env_long("URUK_SUPERVISOR_CPU_SECONDS", 5); }

static int uruk_sup_identity_required(void) {
  const char* untrusted = getenv("URUK_SUPERVISOR_UNTRUSTED");
  const char* required = getenv("URUK_SUPERVISOR_REQUIRE_IDENTITY");
  const char* uid = getenv("URUK_SUPERVISOR_UID");
  return (untrusted && *untrusted && strcmp(untrusted, "0")) ||
         (required && *required && strcmp(required, "0")) || (uid && *uid);
}
static int uruk_sup_target_uid(uid_t* out) {
  const char* text = getenv("URUK_SUPERVISOR_UID");
  if (!text || !*text) { *out = (uid_t)65534; return 0; }
  char* end = 0;
  errno = 0;
  unsigned long long value = strtoull(text, &end, 10);
  if (errno || end == text || *end || value > 4294967295ULL) return -1;
  *out = (uid_t)value;
  return 0;
}
static int uruk_sup_set_identity(void) {
  if (!uruk_sup_identity_required()) return 0;
  uid_t uid;
  if (uruk_sup_target_uid(&uid) != 0 || geteuid() != 0 || uid == geteuid()) {
    if (uruk_sup_shared) uruk_sup_shared->fatal = 5;
    return -1;
  }
  if (setgroups(0, 0) || setgid((gid_t)uid) || setuid(uid)) {
    if (uruk_sup_shared) uruk_sup_shared->fatal = 5;
    return -1;
  }
  return 0;
}
/* The child records its real/effective uid before publishing `ready`; the
   parent compares those values, avoiding a /proc race with an exited child. */
static int uruk_sup_identity_matches(UrukSupervisorShared* s) {
  if (!uruk_sup_identity_required()) return 1;
  uid_t wanted;
  if (uruk_sup_target_uid(&wanted) != 0) return 0;
  return s->actual_uid == (uint32_t)wanted && s->actual_euid == (uint32_t)wanted;
}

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
    uruk_sup_text(d->route, sizeof(d->route), v->route);
    d->id = v->id; d->revision = v->revision; d->at_start = v->at_start;
    d->current = v->current;
  }
  s->nsubs = 0;
  for (int i = 0; i < r->nsubs; i++) {
    UrukJobSub* v = &r->subs[i];
    UrukSupSub* d = &s->subs[s->nsubs++];
    d->weave = v->weave != 0; d->arity = v->arity;
    uruk_sup_text(d->label, sizeof(d->label), v->label ? v->label : "");
    uruk_sup_text(d->pool, sizeof(d->pool), v->pool ? v->pool : "");
    uruk_sup_text(d->args, sizeof(d->args), v->args ? v->args : "null");
    uruk_sup_text(d->scope, sizeof(d->scope), v->scope ? v->scope : "");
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
    uruk_sup_text(d->scope, sizeof(d->scope), uruk_bound[i].scope ? uruk_bound[i].scope : "");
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
#ifdef URUK_TEST_FORGE_JOB
  /* Test-only fault injection: build with -DURUK_TEST_FORGE_JOB to prove
     that the parent rejects a job absent from the action's grant set. */
  if (s->in_action && s->nsubs == 0 && s->nsubs < URUK_REQ_SUBS) {
    UrukSupSub* d = &s->subs[s->nsubs++];
    d->weave = 0; d->arity = 5;
    uruk_sup_text(d->label, sizeof(d->label), "main:saveItem");
    uruk_sup_text(d->pool, sizeof(d->pool), "default");
    uruk_sup_text(d->args, sizeof(d->args), "null");
    d->scope[0] = 0;
    d->idem[0] = 0;
  }
#endif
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
#define URUK_DENY(n) BPF_JUMP(BPF_JMP + BPF_JEQ + BPF_K, (n), 0, 1), BPF_STMT(BPF_RET + BPF_K, SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA))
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

static void uruk_sup_close_fds(const char* path, int keep_stderr, int keep_fd) {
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
    int keep = fd == keep_fd;
    if (n > 0) {
      target[n] = 0;
      keep |= !strcmp(target, base) || !strcmp(target, wal) || !strcmp(target, shm) || !strcmp(target, journal);
    }
    if (!keep) close(fd);
  }
  free(resolved);
}

static int uruk_sup_child_setup(void) {
  uruk_supervisor_child = 1;
  if (!uruk_sup_shared || uruk_sup_shared->channel.magic != URUK_SUP_CHANNEL_MAGIC) {
    if (uruk_sup_shared) uruk_sup_shared->fatal = 4;
    return -1;
  }
  uruk_sup_shown = 0;
  uruk_sup_reset_locks();
  uruk_sup_capture_initial();
  if (uruk_sup_set_identity() != 0) return -1;
  if (uruk_sup_shared && uruk_sup_identity_required()) {
    uruk_sup_shared->actual_uid = (uint32_t)getuid();
    uruk_sup_shared->actual_euid = (uint32_t)geteuid();
    __sync_synchronize();
  }
#ifdef __linux__
  if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() == 1) _exit(2);
#endif
  char* path = uruk_strdup(uruk_env("URUK_DB", "uruk.sqlite3"));
  long memory_budget = uruk_sup_memory();
  long cpu_budget = uruk_sup_cpu();
  int debug = uruk_sup_env_flag("URUK_SUPERVISOR_DEBUG");
  clearenv();
  setenv("NK_CAP_CEILING", "", 1);
  setenv("URUK_DB", path, 1);
  setenv("LC_ALL", "C", 1);
  uf_rt_ceiling();
  uruk_sup_close_fds(path, debug, -1);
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
  UrukSupChannel expected = uruk_sup_worker_channel(c);
  s->channel = expected;
  uruk_sup_shared = s;
  pid_t pid = uruk_sup_fork();
  if (pid == 0) uruk_sup_worker_main(c);
  if (pid < 0) {
    uruk_sup_shared = 0; munmap(s, sizeof(*s));
    uruk_step_retry(c->step, c->token, "cannot start the isolated worker");
    return;
  }
  int waited = uruk_sup_wait(pid, s);
  uruk_sup_shared = 0;
  if (c->sync) {
    UrukSyncCall* sync = (UrukSyncCall*)c->sync;
    if (waited <= 0) sync->error = uruk_strdup(waited < 0 ? "the isolated apply timed out" : "the isolated apply died");
    else if (!uruk_sup_channel_equal(&s->channel, &expected)) sync->error = uruk_strdup("the isolated apply returned a mismatched channel");
    else if (!s->fatal && uruk_sup_merge_shared(s) != 0) sync->error = uruk_strdup("the isolated apply returned an unsupported shared value");
    else if (s->fatal) sync->error = uruk_strdup("the isolated apply returned an invalid result");
    else if (s->worker_ok) sync->result_json = uruk_strdup(s->worker_result);
    else sync->error = uruk_strdup(s->worker_error_len ? s->worker_error : "the isolated apply failed");
    uruk_sync_signal(sync);
    munmap(s, sizeof(*s));
    return;
  }
  if (waited <= 0) {
    uruk_step_retry(c->step, c->token, waited < 0 ? "the isolated worker timed out" : "the isolated worker died");
  } else if (!uruk_sup_channel_equal(&s->channel, &expected)) {
    uruk_step_retry(c->step, c->token, "the isolated worker returned a mismatched channel");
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

static int uruk_sup_apply_request(const char* pool, const char* label, const char* args, int arity) {
  UrukSupervisorShared* s = uruk_sup_shared;
  if (!s) return -1;
  uruk_sup_text(s->apply_pool, sizeof(s->apply_pool), pool);
  uruk_sup_text(s->apply_label, sizeof(s->apply_label), label);
  uruk_sup_text(s->apply_args, sizeof(s->apply_args), args);
  s->apply_arity = arity;
  if (s->fatal) return -1;
  s->apply_done = 0;
  __sync_synchronize();
  s->apply_request = 1;
  return 0;
}
static int uruk_sup_apply_wait(char* result, size_t resultn, char* error, size_t errorn) {
  UrukSupervisorShared* s = uruk_sup_shared;
  if (!s) return -1;
  long long deadline = uruk_now_ms() + uruk_wait_ms();
  while (!s->apply_done) {
    if (uruk_now_ms() >= deadline) {
      snprintf(error, errorn, "apply: the parent apply exceeded URUK_JOB_WAIT_MS");
      return -1;
    }
    struct timespec pause = { 0, 10000000 };
    nanosleep(&pause, 0);
  }
  if (s->apply_error[0]) {
    snprintf(error, errorn, "%s", s->apply_error);
    return -1;
  }
  snprintf(result, resultn, "%s", s->apply_result);
  return 0;
}

static void uruk_sup_handle_apply(UrukSupervisorShared* s, long long deadline) {
  if (!__sync_lock_test_and_set(&s->apply_request, 0)) return;
  const char* pool_name = s->apply_pool[0] ? s->apply_pool : "default";
  UrukPool* p = uruk_pool_get(pool_name, (int)uruk_env_long("URUK_POOL_WORKERS", 2));
  if (!p) {
    snprintf(s->apply_error, sizeof(s->apply_error), "apply: pool '%s' is unavailable", pool_name);
    __sync_synchronize(); s->apply_done = 1;
    return;
  }
  UrukSyncCall* call = (UrukSyncCall*)calloc(1, sizeof(*call));
  if (!call) {
    snprintf(s->apply_error, sizeof(s->apply_error), "apply: out of memory");
    __sync_synchronize(); s->apply_done = 1;
    return;
  }
  call->pool = p;
  call->label = uruk_strdup(s->apply_label);
  call->arity = s->apply_arity;
  call->args_json = uruk_strdup(s->apply_args);
  pthread_cond_init(&call->cv, 0);
  uruk_pool_queue_sync(p, call);
  struct timespec ts;
  ts.tv_sec = (time_t)(deadline / 1000);
  ts.tv_nsec = (long)((deadline % 1000) * 1000000);
  int expired = 0;
  pthread_mutex_lock(&p->sync_mu);
  while (!call->done) {
    int rc = pthread_cond_timedwait(&call->cv, &p->sync_mu, &ts);
    if (rc == ETIMEDOUT && !call->done) { call->abandoned = 1; expired = 1; break; }
  }
  pthread_mutex_unlock(&p->sync_mu);
  if (expired) {
    snprintf(s->apply_error, sizeof(s->apply_error), "apply: the call in pool '%s' exceeded its deadline", pool_name);
  } else if (call->error) {
    snprintf(s->apply_error, sizeof(s->apply_error), "%s", call->error);
  } else {
    snprintf(s->apply_result, sizeof(s->apply_result), "%s", call->result_json ? call->result_json : "null");
  }
  if (!expired) uruk_sync_free(call);
  __sync_synchronize(); s->apply_done = 1;
}

static int uruk_sup_wait(pid_t pid, UrukSupervisorShared* s) {
  long long deadline = uruk_now_ms() + uruk_sup_timeout();
  for (;;) {
    if (s->apply_request) uruk_sup_handle_apply(s, deadline);
    if (s->ready) {
      int status = 0;
      if (!uruk_sup_identity_matches(s)) { kill(pid, SIGKILL); waitpid(pid, &status, 0); return 0; }
      waitpid(pid, &status, 0); return 1;
    }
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

static UrukResp* uruk_sup_once_fork(UrukHttpReq* q, UrukSupervisorShared** out) {
  UrukSupervisorShared* s = (UrukSupervisorShared*)mmap(0, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (s == MAP_FAILED) return uruk_json_error(500, "cannot allocate the supervisor channel");
  memset(s, 0, sizeof(*s));
  UrukSupChannel expected = uruk_sup_request_channel(q);
  s->channel = expected;
  uruk_sup_shared = s;
  pid_t pid = uruk_sup_fork();
  if (pid == 0) uruk_sup_child_main(q);
  if (pid < 0) { uruk_sup_shared = 0; munmap(s, sizeof(*s)); return uruk_json_error(500, "cannot start the isolated invocation"); }
  int waited = uruk_sup_wait(pid, s);
  uruk_sup_shared = 0;
  if (waited <= 0) {
    munmap(s, sizeof(*s));
    return uruk_json_error(waited < 0 ? 504 : 500, waited < 0 ? "the isolated invocation timed out" : "the isolated invocation died");
  }
  if (!uruk_sup_channel_equal(&s->channel, &expected)) {
    munmap(s, sizeof(*s));
    return uruk_json_error(500, "the isolated invocation returned a mismatched channel");
  }
  *out = s;
  return uruk_sup_response(s);
}

/* ---- a bounded pool of prestarted one-invocation children ---- */
#define URUK_SUP_POOL_MAX 16
#define URUK_SUP_WIRE_MAGIC 0x55524b31u
typedef struct UrukSupWireHead {
  uint32_t magic, method, target, version, path, query, nh, keep_alive;
  uint64_t body_len;
} UrukSupWireHead;
typedef struct UrukSupPoolSlot {
  pid_t pid;
  int fd;
  int busy;
  UrukSupervisorShared* shared;
  unsigned long long epoch;
} UrukSupPoolSlot;
static UrukSupPoolSlot uruk_sup_pool[URUK_SUP_POOL_MAX];
static int uruk_sup_pool_n;
static int uruk_sup_pool_started;
static pthread_mutex_t uruk_sup_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t uruk_sup_state_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned long long uruk_sup_state_epoch;

static void uruk_sup_state_touch(void) {
  /* A supervised child's registries are private copy-on-write state.  The
     parent merges them later and touches the epoch there. */
  if (uruk_supervisor_child) return;
  atomic_fetch_add_explicit(&uruk_sup_state_epoch, 1, memory_order_acq_rel);
}

static void uruk_sup_pool_early_reset(void) {
  /* fork may inherit a mutex held by another request thread.  No parent
     lock is used by the warm child; reset everything before allocation. */
  uruk_sup_reset_locks();
  pthread_mutex_init(&uruk_sup_pool_mu, 0);
  pthread_mutex_init(&uruk_sup_state_mu, 0);
}

static int uruk_sup_pool_enabled(void) {
  pthread_mutex_lock(&uruk_sup_pool_mu);
  int yes = uruk_sup_pool_started && uruk_sup_pool_n > 0;
  pthread_mutex_unlock(&uruk_sup_pool_mu);
  return yes;
}
static int uruk_sup_write_all(int fd, const void* data, size_t n) {
  const char* p = (const char*)data;
  while (n) {
    ssize_t wrote = write(fd, p, n);
    if (wrote < 0 && errno == EINTR) continue;
    if (wrote <= 0) return -1;
    p += wrote; n -= (size_t)wrote;
  }
  return 0;
}
static int uruk_sup_read_all(int fd, void* data, size_t n) {
  char* p = (char*)data;
  while (n) {
    ssize_t got = read(fd, p, n);
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) return -1;
    p += got; n -= (size_t)got;
  }
  return 0;
}
static int uruk_sup_write_string(int fd, const char* s) {
  if (!s) s = "";
  size_t n = strlen(s);
  if (n > UINT32_MAX) return -1;
  uint32_t len = (uint32_t)n;
  return uruk_sup_write_all(fd, &len, sizeof(len)) || uruk_sup_write_all(fd, s, n) ? -1 : 0;
}
static int uruk_sup_read_string(int fd, char** out, size_t max) {
  uint32_t n = 0;
  if (uruk_sup_read_all(fd, &n, sizeof(n)) || n > max) return -1;
  char* s = (char*)malloc((size_t)n + 1);
  if (!s) return -1;
  if (uruk_sup_read_all(fd, s, n)) { free(s); return -1; }
  s[n] = 0; *out = s;
  return 0;
}
typedef struct UrukSupWireShared {
  uint32_t tag, is_string;
  int64_t i;
  double f;
  char* text;
  uint64_t seq; /* the parent's seqlock value, restored in the child */
} UrukSupWireShared;
typedef struct UrukSupSharedSnapshot {
  int count;
  UrukSupWireShared* values;
} UrukSupSharedSnapshot;

static int uruk_sup_shared_supported(void) {
  if (uf_nshvars > 1024) return 0;
  for (long i = 0; i < uf_nshvars; i++) {
    Cell c = uf_sh_get(uf_shvars_tbl[i]);
    if (c.tag != T_INT && c.tag != T_FLOAT && c.tag != T_PTR && c.tag != T_BYTE &&
        c.tag != T_TIME && c.tag != T_DUR && c.tag != T_BOOL) return 0;
    if (c.tag == T_PTR && c.i && !uruk_is_str(c)) return 0;
    if (uruk_is_str(c) && strlen(uruk_cstr(c)) > 1024 * 1024) return 0;
  }
  return 1;
}
static int uruk_sup_write_shared(int fd) {
  uint32_t count = (uint32_t)uf_nshvars;
  if (uruk_sup_write_all(fd, &count, sizeof(count))) return -1;
  for (long i = 0; i < uf_nshvars; i++) {
    Cell c = uf_sh_get(uf_shvars_tbl[i]);
    uint32_t tag = (uint32_t)c.tag, string = (uint32_t)uruk_is_str(c);
    int64_t integer = c.i;
    double floating = c.tag == T_FLOAT ? uf_f(c) : 0;
    const char* text = string ? uruk_cstr(c) : "";
    uint32_t len = (uint32_t)strlen(text);
    uint64_t seq = atomic_load_explicit(&uf_shvars_tbl[i]->seq, memory_order_acquire);
    if (uruk_sup_write_all(fd, &tag, sizeof(tag)) || uruk_sup_write_all(fd, &string, sizeof(string)) ||
        uruk_sup_write_all(fd, &integer, sizeof(integer)) || uruk_sup_write_all(fd, &floating, sizeof(floating)) ||
        uruk_sup_write_all(fd, &len, sizeof(len)) || (len && uruk_sup_write_all(fd, text, len)) ||
        uruk_sup_write_all(fd, &seq, sizeof(seq))) return -1;
  }
  return 0;
}
static void uruk_sup_free_shared(UrukSupSharedSnapshot* snapshot) {
  if (snapshot->values) {
    for (int i = 0; i < snapshot->count; i++) free(snapshot->values[i].text);
    free(snapshot->values);
  }
  snapshot->values = 0; snapshot->count = 0;
}
static int uruk_sup_read_shared(int fd, UrukSupSharedSnapshot* snapshot) {
  uint32_t count = 0;
  snapshot->count = 0; snapshot->values = 0;
  if (uruk_sup_read_all(fd, &count, sizeof(count)) || count > 1024 || count != (uint32_t)uf_nshvars) return -1;
  snapshot->values = (UrukSupWireShared*)calloc(count ? count : 1, sizeof(*snapshot->values));
  if (!snapshot->values) return -1;
  snapshot->count = (int)count;
  for (int i = 0; i < snapshot->count; i++) {
    UrukSupWireShared* v = &snapshot->values[i];
    uint32_t len = 0;
    if (uruk_sup_read_all(fd, &v->tag, sizeof(v->tag)) || uruk_sup_read_all(fd, &v->is_string, sizeof(v->is_string)) ||
        uruk_sup_read_all(fd, &v->i, sizeof(v->i)) || uruk_sup_read_all(fd, &v->f, sizeof(v->f)) ||
        uruk_sup_read_all(fd, &len, sizeof(len)) || v->is_string > 1 || len > 1024 * 1024) goto fail;
    if (v->is_string) {
      v->text = (char*)malloc((size_t)len + 1);
      if (!v->text) goto fail;
      if (uruk_sup_read_all(fd, v->text, len)) goto fail;
      v->text[len] = 0;
    } else if (len) goto fail;
    /* The wire format appends the sequence after the optional string, as
       uruk_sup_write_shared() does.  Reading it before a string desynchronizes
       every later request on a pooled child. */
    if (uruk_sup_read_all(fd, &v->seq, sizeof(v->seq))) goto fail;
  }
  return 0;
fail:
  uruk_sup_free_shared(snapshot);
  return -1;
}
static int uruk_sup_apply_shared(UrukSupSharedSnapshot* snapshot) {
  if (snapshot->count != uf_nshvars) return -1;
  for (int i = 0; i < snapshot->count; i++) {
    UrukSupWireShared* v = &snapshot->values[i];
    Cell c;
    if (v->is_string) c = uruk_str(v->text ? v->text : "");
    else if (v->tag == (uint32_t)T_INT) c = uruk_int(v->i);
    else if (v->tag == (uint32_t)T_FLOAT) c = uf_mkf(v->f);
    else if (v->tag == (uint32_t)T_BOOL) c = uruk_bool(v->i);
    else if (v->tag == (uint32_t)T_PTR && !v->i) { c.tag = T_PTR; c.i = 0; }
    else if (v->tag == (uint32_t)T_BYTE || v->tag == (uint32_t)T_TIME || v->tag == (uint32_t)T_DUR) {
      c.tag = (int)v->tag; c.i = v->i;
    } else return -1;
    uf_sh_set(uf_shvars_tbl[i], c);
    /* `uf_sh_set` advances the child's seqlock.  Restore the parent's
       sequence so the child's later optimistic merge compares against the
       same baseline the parent still holds. */
    atomic_store_explicit(&uf_shvars_tbl[i]->seq, v->seq, memory_order_release);
  }
  return 0;
}

static int uruk_sup_write_request(int fd, UrukHttpReq* q) {
  if (q->nh < 0 || q->nh > 96 || q->body_len > URUK_MAX_BODY) return -1;
  UrukSupWireHead h;
  memset(&h, 0, sizeof(h));
  h.magic = URUK_SUP_WIRE_MAGIC;
  h.method = (uint32_t)strlen(q->method ? q->method : "");
  h.target = (uint32_t)strlen(q->target ? q->target : "");
  h.version = (uint32_t)strlen(q->version ? q->version : "");
  h.path = (uint32_t)strlen(q->path ? q->path : "");
  h.query = (uint32_t)strlen(q->query ? q->query : "");
  h.nh = (uint32_t)q->nh; h.keep_alive = (uint32_t)q->keep_alive;
  h.body_len = (uint64_t)q->body_len;
  if (uruk_sup_write_all(fd, &h, sizeof(h))) return -1;
  if (uruk_sup_write_string(fd, q->method) || uruk_sup_write_string(fd, q->target) ||
      uruk_sup_write_string(fd, q->version) || uruk_sup_write_string(fd, q->path) ||
      uruk_sup_write_string(fd, q->query)) return -1;
  for (int i = 0; i < q->nh; i++)
    if (uruk_sup_write_string(fd, q->hdrs[i].name) || uruk_sup_write_string(fd, q->hdrs[i].value)) return -1;
  if (q->body_len && uruk_sup_write_all(fd, q->body, q->body_len)) return -1;
  return uruk_sup_write_shared(fd);
}
static int uruk_sup_read_request(int fd, UrukHttpReq* q, UrukSupSharedSnapshot* snapshot) {
  memset(q, 0, sizeof(*q));
  snapshot->count = 0; snapshot->values = 0;
  UrukSupWireHead h;
  if (uruk_sup_read_all(fd, &h, sizeof(h)) || h.magic != URUK_SUP_WIRE_MAGIC ||
      h.nh > 96 || h.body_len > URUK_MAX_BODY) return -1;
  if (uruk_sup_read_string(fd, &q->method, 32) || uruk_sup_read_string(fd, &q->target, 1024 * 1024) ||
      uruk_sup_read_string(fd, &q->version, 32) || uruk_sup_read_string(fd, &q->path, 1024 * 1024) ||
      uruk_sup_read_string(fd, &q->query, 1024 * 1024)) goto fail;
  q->nh = (int)h.nh; q->keep_alive = (int)h.keep_alive;
  for (int i = 0; i < q->nh; i++) {
    if (uruk_sup_read_string(fd, &q->hdrs[i].name, 256) ||
        uruk_sup_read_string(fd, &q->hdrs[i].value, 65536)) goto fail;
  }
  q->body_len = (size_t)h.body_len;
  q->body = (char*)malloc(q->body_len + 1);
  if (!q->body) goto fail;
  if (q->body_len && uruk_sup_read_all(fd, q->body, q->body_len)) goto fail;
  q->body[q->body_len] = 0;
  if (uruk_sup_read_shared(fd, snapshot)) goto fail;
  return 0;
fail:
  uruk_sup_free_shared(snapshot);
  uruk_http_free(q);
  return -1;
}

static void uruk_sup_pool_child_main(int fd, UrukSupervisorShared* s) {
  uruk_sup_shared = s;
  UrukHttpReq q;
  UrukSupSharedSnapshot snapshot;
  if (uruk_sup_read_request(fd, &q, &snapshot) != 0) _exit(0);
  if (uruk_sup_apply_shared(&snapshot) != 0) {
    uruk_sup_free_shared(&snapshot); uruk_http_free(&q); _exit(2);
  }
  uruk_sup_free_shared(&snapshot);
  if (uruk_sup_child_setup() != 0) { uruk_http_free(&q); _exit(2); }
  UrukResp* r = uruk_handle_safely(&q);
  uruk_sup_child_response(r);
  _exit(2);
}

static int uruk_sup_pool_spawn(UrukSupPoolSlot* slot) {
  UrukSupervisorShared* s = (UrukSupervisorShared*)mmap(0, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (s == MAP_FAILED) return -1;
  memset(s, 0, sizeof(*s));
  int fds[2];
  if (pipe(fds) != 0) { munmap(s, sizeof(*s)); return -1; }
  pid_t pid = uruk_sup_fork();
  if (pid == 0) {
    close(fds[1]);
    uruk_sup_pool_early_reset();
    /* An idle pooled child has no forking request thread to signal.  Its
       private pipe gives EOF when the parent process exits; active children
       install PR_SET_PDEATHSIG in uruk_sup_child_setup after dispatch. */
    int debug = uruk_sup_env_flag("URUK_SUPERVISOR_DEBUG");
    char* path = uruk_strdup(uruk_env("URUK_DB", "uruk.sqlite3"));
    uruk_sup_close_fds(path, debug, fds[0]);
    const char* preserved[] = {
      "URUK_SUPERVISOR_MEMORY_BYTES", "URUK_SUPERVISOR_CPU_SECONDS",
      "URUK_SUPERVISOR_TIMEOUT_MS", "URUK_SUPERVISOR_UNTRUSTED",
      "URUK_SUPERVISOR_REQUIRE_IDENTITY", "URUK_SUPERVISOR_UID",
      "URUK_SUPERVISOR_DEBUG", "URUK_JOB_WAIT_MS", "URUK_JOB_ATTEMPTS",
      "URUK_LEASE_MS"
    };
    char* saved[sizeof(preserved) / sizeof(preserved[0])];
    for (size_t i = 0; i < sizeof(preserved) / sizeof(preserved[0]); i++) {
      const char* value = getenv(preserved[i]);
      saved[i] = value ? uruk_strdup(value) : 0;
    }
    clearenv();
    for (size_t i = 0; i < sizeof(preserved) / sizeof(preserved[0]); i++)
      if (saved[i]) setenv(preserved[i], saved[i], 1);
    for (size_t i = 0; i < sizeof(preserved) / sizeof(preserved[0]); i++) free(saved[i]);
    setenv("NK_CAP_CEILING", "", 1);
    setenv("URUK_DB", path, 1);
    setenv("LC_ALL", "C", 1);
    if (debug) setenv("URUK_SUPERVISOR_DEBUG", "1", 1);
    free(path);
    uruk_sup_pool_child_main(fds[0], s);
  }
  if (pid < 0) {
    close(fds[0]); close(fds[1]); munmap(s, sizeof(*s));
    return -1;
  }
  close(fds[0]);
  slot->pid = pid; slot->fd = fds[1]; slot->busy = 0; slot->shared = s;
  slot->epoch = atomic_load_explicit(&uruk_sup_state_epoch, memory_order_acquire);
  return 0;
}

static int uruk_sup_pool_acquire(void) {
  if (!uruk_sup_pool_enabled()) return -1;
  long long deadline = uruk_now_ms() + uruk_sup_timeout();
  for (;;) {
    pthread_mutex_lock(&uruk_sup_pool_mu);
    for (int i = 0; i < uruk_sup_pool_n; i++) {
      UrukSupPoolSlot* slot = &uruk_sup_pool[i];
      if (slot->pid > 0 && !slot->busy && slot->epoch != atomic_load_explicit(&uruk_sup_state_epoch, memory_order_acquire)) {
        int status;
        kill(slot->pid, SIGKILL);
        waitpid(slot->pid, &status, 0);
        if (slot->fd >= 0) close(slot->fd);
        if (slot->shared) munmap(slot->shared, sizeof(*slot->shared));
        slot->fd = -1; slot->pid = -1; slot->shared = 0;
      }
    }
    for (int i = 0; i < uruk_sup_pool_n; i++) {
      if (uruk_sup_pool[i].pid > 0 && !uruk_sup_pool[i].busy) {
        uruk_sup_pool[i].busy = 1;
        pthread_mutex_unlock(&uruk_sup_pool_mu);
        return i;
      }
    }
    for (int i = 0; i < uruk_sup_pool_n; i++)
      if (uruk_sup_pool[i].pid <= 0) uruk_sup_pool_spawn(&uruk_sup_pool[i]);
    pthread_mutex_unlock(&uruk_sup_pool_mu);
    if (uruk_now_ms() >= deadline) return -2;
    struct timespec ts = { 0, 10000000 };
    /* Do not block worker/session merges while every pool slot is busy. */
    pthread_mutex_unlock(&uruk_sup_state_mu);
    nanosleep(&ts, 0);
    pthread_mutex_lock(&uruk_sup_state_mu);
  }
}
static void uruk_sup_pool_release(int index) {
  pthread_mutex_lock(&uruk_sup_pool_mu);
  UrukSupPoolSlot* slot = &uruk_sup_pool[index];
  slot->busy = 0;
  if (slot->fd >= 0) close(slot->fd);
  slot->fd = -1; slot->pid = -1; slot->shared = 0;
  if (uruk_sup_pool_started) uruk_sup_pool_spawn(slot);
  pthread_mutex_unlock(&uruk_sup_pool_mu);
}
static UrukResp* uruk_sup_pool_once(UrukHttpReq* q, UrukSupervisorShared** out) {
  if (!uruk_sup_shared_supported()) return uruk_sup_once_fork(q, out);
  for (int attempt = 0; attempt < 3; attempt++) {
    pthread_mutex_lock(&uruk_sup_state_mu);
    int index = uruk_sup_pool_acquire();
    if (index == -2) { pthread_mutex_unlock(&uruk_sup_state_mu); return uruk_json_error(504, "the isolated invocation pool is exhausted"); }
    if (index < 0) { pthread_mutex_unlock(&uruk_sup_state_mu); return uruk_json_error(503, "the isolated invocation pool is stopping"); }
    UrukSupPoolSlot* slot = &uruk_sup_pool[index];
    pid_t pid = slot->pid;
    int fd = slot->fd;
    UrukSupervisorShared* s = slot->shared;
    unsigned long long epoch = atomic_load_explicit(&uruk_sup_state_epoch, memory_order_acquire);
    UrukSupChannel expected = uruk_sup_request_channel(q);
    s->channel = expected;
    if (uruk_sup_write_request(fd, q) != 0) {
      kill(pid, SIGKILL); int status; waitpid(pid, &status, 0);
      uruk_sup_pool_release(index);
      pthread_mutex_unlock(&uruk_sup_state_mu);
      return uruk_json_error(500, "cannot send the request to the isolated invocation");
    }
    /* Worker merges and host-only requests must be able to advance the
       epoch while this invocation runs.  The response is retried if they do. */
    pthread_mutex_unlock(&uruk_sup_state_mu);
    uruk_sup_shared = s;
    int waited = uruk_sup_wait(pid, s);
    uruk_sup_shared = 0;
    pthread_mutex_lock(&uruk_sup_state_mu);
    int stale = epoch != atomic_load_explicit(&uruk_sup_state_epoch, memory_order_acquire);
    uruk_sup_pool_release(index);
    pthread_mutex_unlock(&uruk_sup_state_mu);
    if (waited <= 0) {
      munmap(s, sizeof(*s));
      return uruk_json_error(waited < 0 ? 504 : 500, waited < 0 ? "the isolated invocation timed out" : "the isolated invocation died");
    }
    if (!uruk_sup_channel_equal(&s->channel, &expected)) {
      munmap(s, sizeof(*s));
      return uruk_json_error(500, "the isolated invocation returned a mismatched channel");
    }
    if (stale) { munmap(s, sizeof(*s)); continue; }
    *out = s;
    return uruk_sup_response(s);
  }
  return uruk_json_error(503, "application state changed repeatedly during the isolated invocation");
}

static void uruk_sup_pool_start(void) {
  if (!uruk_sup_enabled()) return;
  int n = (int)uruk_env_long("URUK_SUPERVISOR_POOL", 2);
  if (n <= 0) return;
  if (n > URUK_SUP_POOL_MAX) n = URUK_SUP_POOL_MAX;
  pthread_mutex_lock(&uruk_sup_state_mu);
  pthread_mutex_lock(&uruk_sup_pool_mu);
  if (uruk_sup_pool_started) { pthread_mutex_unlock(&uruk_sup_pool_mu); pthread_mutex_unlock(&uruk_sup_state_mu); return; }
  uruk_sup_pool_started = 1; uruk_sup_pool_n = n;
  for (int i = 0; i < n; i++)
    if (uruk_sup_pool_spawn(&uruk_sup_pool[i]) != 0)
      uruk_log("supervisor: could not prestart pool slot %d", i);
  pthread_mutex_unlock(&uruk_sup_pool_mu);
  pthread_mutex_unlock(&uruk_sup_state_mu);
}
static void uruk_sup_pool_stop(void) {
  pid_t pids[URUK_SUP_POOL_MAX]; int np = 0;
  pthread_mutex_lock(&uruk_sup_state_mu);
  pthread_mutex_lock(&uruk_sup_pool_mu);
  if (!uruk_sup_pool_started) { pthread_mutex_unlock(&uruk_sup_pool_mu); pthread_mutex_unlock(&uruk_sup_state_mu); return; }
  uruk_sup_pool_started = 0;
  for (int i = 0; i < uruk_sup_pool_n; i++) {
    UrukSupPoolSlot* slot = &uruk_sup_pool[i];
    if (slot->pid > 0) pids[np++] = slot->pid;
    if (slot->pid > 0) kill(slot->pid, SIGTERM);
    if (slot->fd >= 0) close(slot->fd);
    slot->fd = -1; slot->pid = -1; slot->busy = 0; slot->shared = 0;
  }
  pthread_mutex_unlock(&uruk_sup_pool_mu);
  for (int i = 0; i < np; i++) { int status; waitpid(pids[i], &status, 0); }
  pthread_mutex_unlock(&uruk_sup_state_mu);
}
static UrukResp* uruk_sup_once(UrukHttpReq* q, UrukSupervisorShared** out) {
  if (uruk_sup_pool_enabled()) return uruk_sup_pool_once(q, out);
  return uruk_sup_once_fork(q, out);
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
  free(r->seen);
  r->seen = 0;
  for (int i = 0; i < r->nwrites; i++) uruk_value_clear(&r->writes[i].v);
  for (int i = 0; i < r->nsubs; i++) {
    free(r->subs[i].label); free(r->subs[i].pool); free(r->subs[i].args); free(r->subs[i].scope);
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
  long long uid = uruk_session_uid(q);
  for (int i = 0; i < s->nseen && n < URUK_REQ_SEEN; i++) {
    UrukModel* m = uruk_model_find(s->seen[i].model);
    if (!m) continue;
    long long id = s->seen[i].id;
    UrukRowInfo info;
    uruk_row_info(m, id, &info);
    if (info.exists && m->has_owner && (!uid || info.owner != uid)) continue;
    long long at_start = info.revision;
    char route[256];
    route[0] = 0;
    uruk_sup_text(route, sizeof route, s->seen[i].route);
    pthread_mutex_lock(&uruk_mu);
    for (int k = 0; k < session->nseen; k++) {
      if (session->seen[k].m == m && session->seen[k].id == id) {
        at_start = session->seen[k].revision;
        if (!route[0]) uruk_sup_text(route, sizeof route, session->seen[k].route);
        break;
      }
    }
    pthread_mutex_unlock(&uruk_mu);
    seen[n].m = m; seen[n].id = id;
    seen[n].revision = info.revision; seen[n].at_start = at_start;
    uruk_sup_text(seen[n].route, sizeof seen[n].route, route);
    n++;
  }
  uruk_session_merge(session, seen, n);
  uruk_session_unref(session);
}
static void uruk_sup_merge_bound(UrukSupervisorShared* s) {
  for (int i = 0; i < s->nbound; i++) {
    uruk_bound_set(s->bound[i].job, s->bound[i].name, s->bound[i].scope);
    uruk_job_merge_scope(s->bound[i].job, s->bound[i].scope);
  }
}
static void uruk_sup_merge_actions(UrukSupervisorShared* s) {
  int changed = 0;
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
    changed = 1;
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
  if (changed) uruk_sup_state_touch();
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

static int uruk_sup_action_allowed(UrukHttpReq* q, UrukAction** out) {
  const char* prefix = "/_uruk/action/";
  if (!uruk_starts(q->path, prefix)) return 1;
  const char* name = q->path + strlen(prefix);
  UrukAction* act = uruk_action_find(name);
  char* page = uruk_query_param(q, "__path");
  char* vals[16];
  int nv = 0;
  UrukRoute* rt = page ? uruk_route_match(page, vals, &nv) : 0;
  int ok = act && rt && uruk_route_exposes(rt, name);
  for (int i = 0; i < nv; i++) free(vals[i]);
  free(page);
  if (ok && out) *out = act;
  return ok;
}

static void uruk_sup_session_rows(UrukHttpReq* q, UrukSeen* out, int* nout) {
  *nout = 0;
  char* sid = uruk_cookie(q, "uruk_sid");
  UrukSession* session = uruk_session_get(sid);
  free(sid);
  if (!session) return;
  pthread_mutex_lock(&uruk_mu);
  for (int i = 0; i < session->nseen && *nout < URUK_REQ_SEEN; i++) {
    out[*nout] = session->seen[i];
    out[*nout].at_start = out[*nout].revision;
    (*nout)++;
  }
  pthread_mutex_unlock(&uruk_mu);
  uruk_session_unref(session);
}

static void uruk_sup_merge_session_req(UrukHttpReq* q, UrukReq* r) {
  char* sid = uruk_cookie(q, "uruk_sid");
  UrukSession* session = uruk_session_get(sid);
  free(sid);
  if (session) {
    uruk_session_merge(session, r->seen, r->nseen);
    uruk_session_unref(session);
  }
}

static int uruk_sup_write_allowed(UrukAction* act, const char* model, const char* field) {
#ifdef UF_URUK_HAS_CONTRACTS
  if (!act) return 0;
  char full[256];
  snprintf(full, sizeof(full), "%s.%s", model, field);
  for (long i = 0; i < uf_uruk_contracts_n; i++) {
    if (strcmp(uf_uruk_contracts[i].name, act->name)) continue;
    for (long j = 0; j < uf_uruk_contracts[i].nwrites; j++) {
      const char* wanted = uf_uruk_contracts[i].writes[j];
      if (wanted && !strcmp(wanted, full)) return 1;
    }
  }
#else
  (void)act; (void)model; (void)field;
#endif
  return 0;
}

static int uruk_sup_job_allowed(UrukAction* act, const char* label) {
#ifdef UF_URUK_HAS_CONTRACTS
  if (!act || !label) return 0;
  for (long i = 0; i < uf_uruk_contracts_n; i++) {
    if (strcmp(uf_uruk_contracts[i].name, act->name)) continue;
    for (long j = 0; j < uf_uruk_contracts[i].njobs; j++) {
      if (!strcmp(uf_uruk_contracts[i].jobs[j], label)) return 1;
    }
  }
#else
  (void)act; (void)label;
#endif
  return 0;
}

/* The child can know a row that is absent from the parent's session: a
 * first write creates it, or an action reads it for the first time. Rebuild
 * those entries before validating staged writes. Keep the session's original
 * revision for rows it already knows; the child's revision describes what
 * this invocation observed and must not move the optimistic-concurrency
 * baseline backwards or forwards behind the parent's back. */
static int uruk_sup_merge_seen(UrukSupervisorShared* s, UrukReq* r) {
  for (int i = 0; i < s->nseen; i++) {
    UrukSupSeen* src = &s->seen[i];
    UrukModel* m = uruk_model_find(src->model);
    if (!m) return 403;
    int found = -1;
    for (int k = 0; k < r->nseen; k++) {
      if (r->seen[k].m == m && r->seen[k].id == src->id) { found = k; break; }
    }
    if (found >= 0) {
      r->seen[found].revision = src->revision;
      r->seen[found].current |= src->current;
      if (src->route[0]) snprintf(r->seen[found].route, sizeof(r->seen[found].route), "%s", src->route);
      continue;
    }
    if (r->nseen >= URUK_REQ_SEEN) return 500;
    UrukSeen* dst = &r->seen[r->nseen++];
    dst->m = m;
    dst->id = src->id;
    dst->revision = src->revision;
    dst->at_start = src->at_start;
    dst->current = src->current;
    snprintf(dst->route, sizeof(dst->route), "%s", src->route);
  }
  return 0;
}

static int uruk_sup_commit(UrukHttpReq* q, UrukSupervisorShared* s, int* changed) {
  int action = uruk_starts(q->path, "/_uruk/action/");
  UrukAction* act = 0;
  if (!uruk_sup_action_allowed(q, &act)) return 403;
  if (s->channel.magic != URUK_SUP_CHANNEL_MAGIC) return 403;
  if (!(s->channel.operations & URUK_SUP_OP_WRITE) && s->nwrites) return 403;
  if (!(s->channel.operations & URUK_SUP_OP_JOB) && s->nsubs) return 403;
  if (!action && s->nwrites) return 405;
  if (s->uid != (int)uruk_session_uid(q)) return 403;
  UrukReq r;
  memset(&r, 0, sizeof(r));
  r.seen = (UrukSeen*)calloc(URUK_REQ_SEEN, sizeof(*r.seen));
  if (!r.seen) return 500;
  r.cx = main_cx; r.uid = s->uid; r.in_action = action;
  uruk_sup_session_rows(q, r.seen, &r.nseen);
  int seen_status = uruk_sup_merge_seen(s, &r);
  if (seen_status) { uruk_sup_free_req(&r); return seen_status; }
  for (int i = 0; i < s->nwrites; i++) {
    UrukSupWrite* d = &s->writes[i];
    UrukModel* m = uruk_model_find(d->model);
    if (!m) { uruk_sup_free_req(&r); return 403; }
    int field = uruk_model_field(m, d->field);
    if (field < 0) { uruk_sup_free_req(&r); return 403; }
    if (d->tag != m->fields[field].tag) { uruk_sup_free_req(&r); return 400; }
    if (action && !uruk_sup_write_allowed(act, m->name, m->fields[field].name)) {
      uruk_sup_free_req(&r);
      return 403;
    }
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
  for (int i = 0; i < s->nsubs; i++) {
    UrukSupSub* d = &s->subs[i];
    if (!d->weave) {
      const char* label = uruk_name_intern(d->label);
      Cell fn = uf_mki(0);
      if (!label || !uruk_label_by_name(label, d->arity, &fn)) { uruk_sup_free_req(&r); return 404; }
      if (action && !uruk_sup_job_allowed(act, label)) { uruk_sup_free_req(&r); return 403; }
      char why[512];
      if (!uruk_sup_validate_job_args(d->label, d->args, why, sizeof(why))) { uruk_sup_free_req(&r); return 400; }
    }
    UrukJobSub* v = &r.subs[r.nsubs++];
    v->label = uruk_strdup(d->label); v->pool = uruk_strdup(d->pool); v->args = uruk_strdup(d->args);
    v->scope = uruk_strdup(d->scope);
    v->arity = d->arity; snprintf(v->idem, sizeof(v->idem), "%s", d->idem);
    v->weave = d->weave ? uruk_sup_weave_plan(&d->plan) : 0;
    if (d->weave && !v->weave) { uruk_sup_free_req(&r); return 500; }
    if (v->weave) {
      UrukWeavePlan* p = (UrukWeavePlan*)v->weave;
      for (int k = 0; k < p->n; k++) {
        const char* label = uruk_name_intern(p->tasks[k].label);
        Cell fn = uf_mki(0);
        if (!label || !uruk_label_by_name(label, p->tasks[k].arity, &fn)) { uruk_sup_free_req(&r); return 404; }
        if (action && !uruk_sup_job_allowed(act, p->tasks[k].label)) { uruk_sup_free_req(&r); return 403; }
      }
    }
  }
  char* why = 0;
  int status = uruk_commit(&r, &why, changed);
  if (!status) uruk_sup_merge_session_req(q, &r);
  else if (why && *why) uruk_sup_text(s->error, sizeof(s->error), why);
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
    if (s->fatal) {
      uruk_resp_free(response);
      munmap(s, sizeof(*s));
      return uruk_json_error(500, "the isolated invocation returned an invalid result");
    }
    if (s->defer) {
      if (!action) { uruk_resp_free(response); munmap(s, sizeof(*s)); return uruk_json_error(500, "invalid deferred invocation"); }
      int changed = 0;
      int status = uruk_sup_commit(q, s, &changed);
      if (status) {
        UrukResp* error = uruk_json_error(status, s->error[0] ? s->error : "the isolated action could not be committed");
        uruk_resp_free(response);
        munmap(s, sizeof(*s));
        return error;
      }
      /* A failed commit must not leave shared-variable mutations behind. */
      if (uruk_sup_merge_shared(s) != 0) {
        uruk_resp_free(response);
        munmap(s, sizeof(*s));
        return uruk_json_error(500, "the isolated invocation returned an unsupported shared value");
      }
      uruk_sup_merge_bound(s);
      uruk_sup_merge_actions(s);
      uruk_resp_free(response);
      munmap(s, sizeof(*s));
      return uruk_sup_action_render(q, changed);
    }
    if (s->nsubs && !action) {
      int changed = 0;
      int status = uruk_sup_commit(q, s, &changed);
      if (status) {
        UrukResp* error = uruk_json_error(status, s->error[0] ? s->error : "the isolated jobs could not be committed");
        uruk_resp_free(response);
        munmap(s, sizeof(*s));
        return error;
      }
      if (attempt < 2) {
        if (uruk_sup_merge_shared(s) != 0) {
          uruk_resp_free(response);
          munmap(s, sizeof(*s));
          return uruk_json_error(500, "the isolated invocation returned an unsupported shared value");
        }
        uruk_sup_merge_bound(s);
        uruk_sup_merge_actions(s);
        uruk_resp_free(response);
        munmap(s, sizeof(*s));
        continue;
      }
    }
    /* A failed invocation has no authority to change parent shared state. */
    if (s->status >= 500) {
      munmap(s, sizeof(*s));
      return response;
    }
    if (uruk_sup_merge_shared(s) != 0) {
      uruk_resp_free(response);
      munmap(s, sizeof(*s));
      return uruk_json_error(500, "the isolated invocation returned an unsupported shared value");
    }
    uruk_sup_merge_session(q, s, s->shown);
    uruk_sup_merge_bound(s);
    uruk_sup_merge_actions(s);
    munmap(s, sizeof(*s));
    return response;
  }
  return uruk_json_error(500, "the isolated invocation did not settle");
}
