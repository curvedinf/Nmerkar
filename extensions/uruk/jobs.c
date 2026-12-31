/* uruk jobs — `on`, `job`, `input`, `every`: pools, tickets and durable
   work (Nmerkar-Uruk.md, "From one call to a durable weave" and "Durable
   execution and recovery").

   The ledger is SQLite (the manifest's `link sqlite3`; URUK_DB selects the
   file, default uruk.sqlite3 in the program's directory). One connection
   under one mutex, every transition one transaction: a process that dies
   mid-run leaves the ledger at a step boundary, and the next boot requeues
   what was running. Jobs, steps and events are durable; pool workers claim
   steps under an expiring lease and are the only writers of results (a
   stale holder's commit is refused by its token); a bounded retry policy
   carries transient failures; cancellation stops queued work at once and
   running work after its current attempt.

   A ticket is a real value — a map {__uruk_job: id} — that names the
   durable job; `status`, `result`, `events` and `cancel` are its surface.
   The receiver spellings ('ticket.status and friends) use the runtime's
   extension-send fallback after built-in methods; the postfix ops remain
   available as the explicit form. `on` produces a target the same way: a
   map carrying the callable and
   its pool.

   Everything a worker runs is contained (uf_try_call); every cell a
   worker makes lives and dies inside its own collector region; what
   crosses into the ledger and back is text. Nothing here dies while a
   lock is held: the ledger's failures are logged and reported through
   return values. */
#include <sqlite3.h>

/* saved-Weave graph support lives in weave.c, included after this file. */
static int uruk_weave_boot(void);
static void* uruk_weave_plan_build(Cell weave, char* err, size_t errn);
static void uruk_weave_plan_free(void* plan);
static long long uruk_weave_job_submit(void* plan, const char* pool, const char* args_json,
                                       long long uid, const char* scope, UrukReq* r, char* err, size_t errn);
static void uruk_jobs_discard_req(UrukReq* r);
static int uruk_weave_after_finish(long long job, long long step);
static char* uruk_weave_job_result(long long job, int* multi);
static int uruk_ext_send(Ctx* cx, int64_t mid);
static long long uruk_job_find_idem(const char* idem);
static void uruk_weave_idem(void* plan, const char* pool, const char* args_json, long long uid, UrukReq* r, char* idem);
static int uruk_sup_enabled(void);

/* The current claim and its optional trusted request context. */
static _Thread_local struct {
  Cell frozen;
  int live;
  UrukReq* req;
  UrukReq* previous_req;
  long long step, job;
  char token[33];
  int defer;
  long long defer_ms;
  char defer_reason[256];
} uruk_work;

/* a label's name, stable for the process's life: a recovered fn cell
   points at its name (labels.c), so the claim's copy is interned first */
#define URUK_NAMES 256
static char* uruk_names[URUK_NAMES];
static int uruk_nnames;
static pthread_mutex_t uruk_name_mu = PTHREAD_MUTEX_INITIALIZER;
static const char* uruk_name_intern(const char* name) {
  pthread_mutex_lock(&uruk_name_mu);
  const char* found = 0;
  for (int i = 0; i < uruk_nnames && !found; i++)
    if (!strcmp(uruk_names[i], name)) found = uruk_names[i];
  if (!found && uruk_nnames < URUK_NAMES) {
    found = uruk_strdup(name);
    if (found) uruk_names[uruk_nnames++] = (char*)found;
  }
  pthread_mutex_unlock(&uruk_name_mu);
  return found; /* 0 only when the table is full: the caller fails the job */
}

/* ================= policy (environment) ================= */
static long uruk_env_long(const char* name, long dflt) {
  const char* v = getenv(name);
  if (!v || !*v) return dflt;
  char* e = 0;
  long n = strtol(v, &e, 10);
  return *e || n < 0 ? dflt : n;
}
static long long uruk_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
/* "120ms", "30s", "15m", "2h", "1d"; a bare number is seconds */
static long long uruk_interval_ms(const char* text) {
  char* e = 0;
  long long n = strtoll(text, &e, 10);
  if (e == text || n <= 0) uruk_fail("every: the interval is a positive number with a unit (ms, s, m, h, d), not '%s'", text);
  long long mul = 1000;
  if (*e) {
    if (!strcmp(e, "ms")) mul = 1;
    else if (!strcmp(e, "s")) mul = 1000;
    else if (!strcmp(e, "m")) mul = 60 * 1000;
    else if (!strcmp(e, "h")) mul = 3600 * 1000;
    else if (!strcmp(e, "d")) mul = 24 * 3600 * 1000;
    else uruk_fail("every: unknown interval unit '%s' (ms, s, m, h, d)", e);
  }
  return n * mul;
}

/* ================= the ledger ================= */
static pthread_cond_t uruk_jobs_cv = PTHREAD_COND_INITIALIZER; /* broadcast under uruk_db_mu at every transition */
static int uruk_jobs_stopping;

/* Action commits may already own the ledger transaction. Submission helpers
   honor that outer transaction instead of starting a nested one. */
#define URUK_TX_LOCK() do { if (!uruk_db_external_tx) pthread_mutex_lock(&uruk_db_mu); } while (0)
#define URUK_TX_UNLOCK() do { if (!uruk_db_external_tx) pthread_mutex_unlock(&uruk_db_mu); } while (0)
#define URUK_TX_BEGIN() (uruk_db_external_tx ? SQLITE_OK : sqlite3_exec(uruk_db, "BEGIN IMMEDIATE", 0, 0, 0))
#define URUK_TX_COMMIT() (uruk_db_external_tx ? SQLITE_OK : sqlite3_exec(uruk_db, "COMMIT", 0, 0, 0))
#define URUK_TX_ROLLBACK() (uruk_db_external_tx ? SQLITE_OK : sqlite3_exec(uruk_db, "ROLLBACK", 0, 0, 0))

enum { UJ_QUEUED = 0, UJ_RUNNING, UJ_DONE, UJ_FAILED, UJ_CANCELLED };
static const char* const UJ_NAME[] = { "queued", "running", "done", "failed", "cancelled" };
static int uruj_state(const char* s) {
  for (int i = 0; i < 5; i++)
    if (!strcmp(s, UJ_NAME[i])) return i;
  return UJ_QUEUED;
}
static long uruk_attempts_max(void) { return uruk_env_long("URUK_JOB_ATTEMPTS", 3); }
static long uruk_lease_ms(void) { return uruk_env_long("URUK_JOB_LEASE_MS", 30000); }
static long uruk_wait_ms(void) { return uruk_env_long("URUK_JOB_WAIT_MS", 5000); }
static void uruk_jobs_wake_locked(void) { pthread_cond_broadcast(&uruk_jobs_cv); }

static const char* URUK_LEDGER_SCHEMA =
    "CREATE TABLE IF NOT EXISTS jobs("
    " id INTEGER PRIMARY KEY AUTOINCREMENT,"
    " idem TEXT NOT NULL UNIQUE,"
    " label TEXT NOT NULL,"
    " pool TEXT NOT NULL,"
    " args TEXT NOT NULL,"
    " state TEXT NOT NULL,"
    " result TEXT,"
    " error TEXT,"
    " cancel_requested INTEGER NOT NULL DEFAULT 0,"
    " uid INTEGER NOT NULL,"
    " scope TEXT NOT NULL DEFAULT '',"
    " attempts INTEGER NOT NULL DEFAULT 0,"
    " created_at INTEGER NOT NULL,"
    " updated_at INTEGER NOT NULL,"
    " available_at INTEGER NOT NULL DEFAULT 0,"
    " scheduled INTEGER NOT NULL DEFAULT 0);"
    "CREATE TABLE IF NOT EXISTS steps("
    " id INTEGER PRIMARY KEY AUTOINCREMENT,"
    " job_id INTEGER NOT NULL,"
    " seq INTEGER NOT NULL,"
    " label TEXT NOT NULL,"
    " pool TEXT NOT NULL,"
    " arity INTEGER NOT NULL,"
    " state TEXT NOT NULL,"
    " attempts INTEGER NOT NULL DEFAULT 0,"
    " lease_until INTEGER NOT NULL DEFAULT 0,"
    " lease_token TEXT,"
    " result TEXT,"
    " error TEXT,"
    " available_at INTEGER NOT NULL DEFAULT 0,"
    " created_at INTEGER NOT NULL,"
    " updated_at INTEGER NOT NULL);"
    "CREATE TABLE IF NOT EXISTS events("
    " id INTEGER PRIMARY KEY AUTOINCREMENT,"
    " job_id INTEGER NOT NULL,"
    " at INTEGER NOT NULL,"
    " kind TEXT NOT NULL,"
    " detail TEXT);"
    "CREATE TABLE IF NOT EXISTS schedules("
    " name TEXT PRIMARY KEY,"
    " label TEXT NOT NULL,"
    " pool TEXT NOT NULL,"
    " arity INTEGER NOT NULL,"
    " interval_ms INTEGER NOT NULL,"
    " next_fire INTEGER NOT NULL,"
    " created_at INTEGER NOT NULL);"
    "CREATE TABLE IF NOT EXISTS uruk_rows(model TEXT NOT NULL,id INTEGER NOT NULL,revision INTEGER NOT NULL,payload TEXT NOT NULL,PRIMARY KEY(model,id));"
    "CREATE INDEX IF NOT EXISTS steps_ready ON steps(state, pool, id);"
    "CREATE INDEX IF NOT EXISTS events_job ON events(job_id, id);";

/* a JSON string for a detail column: fixed buffer, so a long message is
   truncated instead of overflowing (thread-local: several threads finish
   steps at once) */
static const char* uruk_json_qw(const char* s) {
  static _Thread_local char buf[640];
  char* q = uruk_json_quote(s);
  snprintf(buf, sizeof(buf), "%s", q);
  free(q);
  return buf;
}

/* ================= tickets and targets ================= */
static const char URUK_TKEY[] = "__uruk_job";
static const char URUK_ONKEY[] = "__uruk_on";
/* a ticket: the map `job` answers. id 0 = a submission staged in an action
   that has not committed ("in an action the ticket is provisional until
   commit"). The caller protects the cell across the lookups. */
static int uruk_is_ticket(Cell c, long long* id) {
  if (!uruk_as_map(c)) return 0;
  Cell v = uf_mki(0);
  if (!uruk_map_get(c, URUK_TKEY, &v)) return 0;
  if (v.tag != T_INT) return 0;
  *id = v.i;
  return 1;
}
static Cell uruk_ticket_new(long long id) {
  Map* m = uf_map_new();
  Cell mc = uf_mkp(m);
  UF_PROTECT((void**)(void*)&mc.i);
  map_put(m, uruk_str(URUK_TKEY), uruk_int(id));
  UF_UNPROTECT();
  uf_ext_send_register(uruk_ext_send);
  return mc;
}
/* a saved Weave is a Weave struct (HT_OBJ) with its tasks map in the first
   field; accepting a plain map as well keeps the extension easy to test. */
static int uruk_weave_value(Cell c) {
  if (uruk_as_map(c)) return 1;
  if (c.tag == T_PTR && c.i) {
    Hdr* h = uf_gc_find((void*)c.i);
    return h && h->tag == HT_OBJ;
  }
  return 0;
}

/* an `on` target: {__uruk_on: <the label or saved Weave>, pool: <its pool>} */
static int uruk_is_target(Cell c, Cell* fn, const char** pool) {
  if (!uruk_as_map(c)) return 0;
  Cell f = uf_mki(0);
  if (!uruk_map_get(c, URUK_ONKEY, &f)) return 0;
  Cell p = uf_mki(0);
  if (!uruk_map_get(c, "pool", &p) || !uruk_is_str(p)) return 0;
  *fn = f;
  *pool = uruk_cstr(p);
  return 1;
}
static Cell uruk_target_new(Cell fn, const char* pool) {
  Map* m = uf_map_new();
  Cell mc = uf_mkp(m);
  UF_PROTECT((void**)(void*)&mc.i);
  map_put(m, uruk_str(URUK_ONKEY), fn);
  map_put(m, uruk_str("pool"), uruk_str(pool));
  UF_UNPROTECT();
  return mc;
}

/* ================= the binding the stream patches ================= */
/* the name a pending ticket was last shown under (`show`): the event
   stream carries it so a client can find the binding to patch. One small
   string per distinct job shown, for the process's life. */
#define URUK_BOUND 512
static struct { long long job; char* name; char* scope; } uruk_bound[URUK_BOUND];
static int uruk_nbound;
static int uruk_bound_next; /* ring position when the fixed table is full */
static pthread_mutex_t uruk_bound_mu = PTHREAD_MUTEX_INITIALIZER;
static void uruk_bound_set(long long job, const char* name, const char* scope) {
  pthread_mutex_lock(&uruk_bound_mu);
  int at = -1;
  for (int i = 0; i < uruk_nbound; i++)
    if (uruk_bound[i].job == job) at = i;
  if (at < 0) {
    if (uruk_nbound < URUK_BOUND) at = uruk_nbound++;
    else {
      /* A bounded table is enough for the live page set: once full, evict
         the oldest slot rather than silently losing every later patch. */
      at = uruk_bound_next % URUK_BOUND;
      uruk_bound_next++;
    }
  }
  if (at >= 0) {
    int same_job = uruk_bound[at].job == job;
    const char* old_scope = same_job && uruk_bound[at].scope ? uruk_bound[at].scope : "";
    char merged[16384];
    merged[0] = 0;
    int scope_ok = uruk_scope_merge_into(old_scope, scope ? scope : "", merged, sizeof merged);
    free(uruk_bound[at].name);
    uruk_bound[at].job = job;
    uruk_bound[at].name = uruk_strdup(name);
    if (scope_ok) {
      free(uruk_bound[at].scope);
      uruk_bound[at].scope = uruk_strdup(merged);
    } else if (!same_job) {
      /* An evicted slot belongs to a different job; never carry its scope
         into this one when the new scope cannot be merged safely. */
      free(uruk_bound[at].scope);
      uruk_bound[at].scope = 0;
    }
  }
  pthread_mutex_unlock(&uruk_bound_mu);
}
/* Copy the binding name while the mutex is held: `uruk_bound_set()` may
   replace and free the old name from another thread at any time. */
static int uruk_bound_get(long long job, char* out, size_t outn) {
  int found = 0;
  if (!outn) return 0;
  out[0] = 0;
  pthread_mutex_lock(&uruk_bound_mu);
  for (int i = 0; i < uruk_nbound; i++) {
    if (uruk_bound[i].job == job) {
      snprintf(out, outn, "%s", uruk_bound[i].name ? uruk_bound[i].name : "");
      found = 1;
      break;
    }
  }
  pthread_mutex_unlock(&uruk_bound_mu);
  return found;
}

/* ================= pools and threads ================= */
typedef struct UrukPool UrukPool;
typedef struct UrukSyncCall {
  UrukPool* pool;
  char* label;
  int arity;
  char* args_json, *result_json, *error;
  int done, abandoned;
  pthread_cond_t cv;
  struct UrukSyncCall* next;
} UrukSyncCall;
typedef struct UrukPool {
  char* name; pthread_t th[64]; int n;
  UrukSyncCall* sync_head, *sync_tail;
  pthread_mutex_t sync_mu;
  pthread_cond_t sync_cv;
} UrukPool;
#define URUK_MAXPOOLS 32
static UrukPool* uruk_pools[URUK_MAXPOOLS];
static int uruk_npools;
static pthread_mutex_t uruk_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t uruk_sched_th;
static int uruk_sched_on;

static void* uruk_pool_worker(void* arg);
static void* uruk_sched_loop(void* arg);

/* the pool `name`, created with `n` worker threads when it does not
   exist. Answers 0 when it cannot be created. */
static UrukPool* uruk_pool_get(const char* name, int n) {
  pthread_mutex_lock(&uruk_pool_mu);
  UrukPool* p = 0;
  for (int i = 0; i < uruk_npools && !p; i++)
    if (!strcmp(uruk_pools[i]->name, name)) p = uruk_pools[i];
  int fresh = 0;
  if (!p && uruk_npools < URUK_MAXPOOLS) {
    p = (UrukPool*)calloc(1, sizeof(UrukPool));
    if (p) {
      pthread_mutex_init(&p->sync_mu, 0);
      pthread_cond_init(&p->sync_cv, 0);
      p->name = uruk_strdup(name);
      if (!p->name) {
        free(p);
        p = 0;
      } else {
        uruk_pools[uruk_npools++] = p;
        fresh = 1;
      }
    }
  }
  /* start the threads under the lock: two lookups of one new pool must
     not both see it empty. The threads stay joinable: uruk_jobs_stop
     joins them (each finishes the claim it holds, then exits). */
  if (p && p->n == 0 && n > 0 && !uruk_jobs_stopping) {
    if (n > 64) n = 64;
    for (int i = 0; i < n; i++) {
      pthread_t th;
      if (pthread_create(&th, 0, uruk_pool_worker, p)) break;
      p->th[p->n++] = th;
    }
  }
  int dead = fresh && p && p->n == 0;
  if (dead) {
    for (int i = 0; i < uruk_npools; i++)
      if (uruk_pools[i] == p) {
        uruk_pools[i] = uruk_pools[--uruk_npools];
        break;
      }
  }
  pthread_mutex_unlock(&uruk_pool_mu);
  if (dead) {
    free(p->name);
    free(p);
    return 0;
  }
  return p;
}

/* Only deployment-selected pools may execute model writes in the parent
   host. Everything else keeps the isolated, read-only worker channel. */
static int uruk_pool_trusted(const char* name) {
  const char* spec = getenv("URUK_TRUSTED_POOLS");
  if (!spec || !*spec) return 0;
  char* copy = uruk_strdup(spec);
  if (!copy) return 0;
  char* save = 0;
  int found = 0;
  for (char* tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(0, ",", &save)) {
    if (!strcmp(tok, name)) { found = 1; break; }
  }
  free(copy);
  return found;
}

static void uruk_sync_free(UrukSyncCall* c) {
  if (!c) return;
  free(c->label); free(c->args_json); free(c->result_json); free(c->error);
  pthread_cond_destroy(&c->cv);
  free(c);
}
static void uruk_sync_signal(UrukSyncCall* c) {
  pthread_mutex_lock(&c->pool->sync_mu);
  c->done = 1;
  pthread_cond_broadcast(&c->cv);
  int abandoned = c->abandoned;
  pthread_mutex_unlock(&c->pool->sync_mu);
  if (abandoned) uruk_sync_free(c);
}
static void uruk_pool_queue_sync(UrukPool* p, UrukSyncCall* c) {
  pthread_mutex_lock(&p->sync_mu);
  c->next = 0;
  if (p->sync_tail) p->sync_tail->next = c;
  else p->sync_head = c;
  p->sync_tail = c;
  pthread_mutex_unlock(&p->sync_mu);
  URUK_TX_LOCK();
  uruk_jobs_wake_locked();
  URUK_TX_UNLOCK();
}
static UrukSyncCall* uruk_pool_take_sync(UrukPool* p) {
  pthread_mutex_lock(&p->sync_mu);
  UrukSyncCall* c = p->sync_head;
  if (c) {
    p->sync_head = c->next;
    if (!p->sync_head) p->sync_tail = 0;
    c->next = 0;
  }
  pthread_mutex_unlock(&p->sync_mu);
  return c;
}

/* URUK_POOLS="name:N,name2" — the pools to start at boot, with their sizes
   (parsed first, so an explicit `default:N` wins over the default count) */
static void uruk_pools_boot(void) {
  long dflt = uruk_env_long("URUK_POOL_WORKERS", 2);
  const char* spec = getenv("URUK_POOLS");
  if (spec) {
    char* copy = uruk_strdup(spec);
    char* save = 0;
    for (char* tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(0, ",", &save)) {
      char* colon = strchr(tok, ':');
      long n = dflt;
      if (colon) {
        *colon = 0;
        n = strtol(colon + 1, 0, 10);
        if (n < 1) n = 1;
      }
      if (*tok) uruk_pool_get(tok, (int)n);
    }
    free(copy);
  }
  uruk_pool_get("default", (int)dflt);
}

/* ================= boot and recovery ================= */
static pthread_mutex_t uruk_boot_mu = PTHREAD_MUTEX_INITIALIZER;
static int uruk_jobs_booted;
static int uruk_jobs_boot(void) {
  pthread_mutex_lock(&uruk_boot_mu);
  if (uruk_jobs_booted || uruk_jobs_stopping) {
    pthread_mutex_unlock(&uruk_boot_mu);
    return uruk_jobs_booted;
  }
  const char* path = uruk_env("URUK_DB", "uruk.sqlite3");
  if (sqlite3_open_v2(path, &uruk_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, 0) != SQLITE_OK) {
    uruk_log("jobs: cannot open the ledger %s: %s", path, uruk_db ? sqlite3_errmsg(uruk_db) : "out of memory");
    if (uruk_db) {
      sqlite3_close(uruk_db);
      uruk_db = 0;
    }
    pthread_mutex_unlock(&uruk_boot_mu);
    return 0;
  }
  sqlite3_busy_timeout(uruk_db, 5000);
  char* err = 0;
  int schema_ok = sqlite3_exec(uruk_db, "PRAGMA journal_mode=WAL;PRAGMA synchronous=NORMAL;", 0, 0, &err) == SQLITE_OK &&
                  sqlite3_exec(uruk_db, URUK_LEDGER_SCHEMA, 0, 0, &err) == SQLITE_OK;
  if (schema_ok) {
    /* Existing ledgers predate the per-job authorization scope. Add it once;
       a fresh schema already has the column, which is not an error. */
    char* mig = 0;
    if (sqlite3_exec(uruk_db, "ALTER TABLE jobs ADD COLUMN scope TEXT NOT NULL DEFAULT ''", 0, 0, &mig) != SQLITE_OK) {
      if (!mig || !strstr(mig, "duplicate column name")) {
        sqlite3_free(err);
        err = mig;
        mig = 0;
        schema_ok = 0;
      }
    }
    sqlite3_free(mig);
    if (schema_ok) {
      mig = 0;
      if (sqlite3_exec(uruk_db, "ALTER TABLE jobs ADD COLUMN available_at INTEGER NOT NULL DEFAULT 0", 0, 0, &mig) != SQLITE_OK) {
        if (!mig || !strstr(mig, "duplicate column name")) {
          sqlite3_free(err); err = mig; mig = 0; schema_ok = 0;
        }
      }
      sqlite3_free(mig);
    }
    if (schema_ok) {
      mig = 0;
      if (sqlite3_exec(uruk_db, "ALTER TABLE steps ADD COLUMN available_at INTEGER NOT NULL DEFAULT 0", 0, 0, &mig) != SQLITE_OK) {
        if (!mig || !strstr(mig, "duplicate column name")) {
          sqlite3_free(err); err = mig; mig = 0; schema_ok = 0;
        }
      }
      sqlite3_free(mig);
    }
  }
  if (schema_ok) {
    char* index_err = 0;
    if (sqlite3_exec(uruk_db, "CREATE INDEX IF NOT EXISTS steps_deferred_ready ON steps(state, pool, available_at, id)", 0, 0, &index_err) != SQLITE_OK) {
      sqlite3_free(err); err = index_err; schema_ok = 0;
    } else sqlite3_free(index_err);
  }
  if (!schema_ok || !uruk_weave_boot()) {
    uruk_log("jobs: cannot prepare the ledger %s: %s", path, err ? err : sqlite3_errmsg(uruk_db));
    sqlite3_free(err);
    sqlite3_close(uruk_db);
    uruk_db = 0;
    pthread_mutex_unlock(&uruk_boot_mu);
    return 0;
  }
  uruk_db_ok = 1;
  /* recovery: the process that wrote these rows is gone, so every lease
     is stale by construction — the work that was running is queued again
     and the next worker claims it ("the remaining steps finish") */
  URUK_TX_LOCK();
  sqlite3_stmt* up = 0;
  long long now = uruk_now_ms();
  if (sqlite3_prepare_v2(uruk_db, "UPDATE steps SET state='queued', lease_until=0, lease_token=NULL, updated_at=? WHERE state='running'", -1, &up, 0) == SQLITE_OK) {
    sqlite3_bind_int64(up, 1, now);
    sqlite3_step(up);
  }
  sqlite3_finalize(up);
  up = 0;
  if (sqlite3_prepare_v2(uruk_db, "UPDATE jobs SET state='queued', updated_at=? WHERE state='running'", -1, &up, 0) == SQLITE_OK) {
    sqlite3_bind_int64(up, 1, now);
    sqlite3_step(up);
  }
  sqlite3_finalize(up);
  URUK_TX_UNLOCK();
  uruk_pools_boot();
  /* the scheduler stays joinable too: uruk_jobs_stop joins it */
  if (pthread_create(&uruk_sched_th, 0, uruk_sched_loop, 0) == 0) {
    uruk_sched_on = 1;
  }
  uruk_jobs_booted = 1;
  pthread_mutex_unlock(&uruk_boot_mu);
  {
    int n = 0, w = 0;
    pthread_mutex_lock(&uruk_pool_mu);
    for (int i = 0; i < uruk_npools; i++) {
      n++;
      w += uruk_pools[i]->n;
    }
    pthread_mutex_unlock(&uruk_pool_mu);
    uruk_log("jobs: ledger %s (%d pool(s), %d worker(s)); recovered work is queued", path, n, w);
  }
  return 1;
}
/* the ledger must exist before any job op runs; this is the gate */
static int uruk_jobs_need(void) {
  if (uruk_jobs_booted) return 1;
  if (uruk_jobs_stopping) return 0;
  return uruk_jobs_boot();
}
/* stop the pools and close the ledger (serve, after the accept loop) */
static void uruk_jobs_stop(void) {
  pthread_mutex_lock(&uruk_boot_mu);
  if (!uruk_jobs_booted) {
    pthread_mutex_unlock(&uruk_boot_mu);
    return;
  }
  uruk_jobs_stopping = 1;
  pthread_mutex_unlock(&uruk_boot_mu);
  /* workers and the scheduler watch uruk_shutdown; each finishes the claim
     it holds (a label cannot be interrupted) and exits */
  URUK_TX_LOCK();
  pthread_cond_broadcast(&uruk_jobs_cv);
  URUK_TX_UNLOCK();
  pthread_mutex_lock(&uruk_pool_mu);
  int n = uruk_npools;
  UrukPool* ps[URUK_MAXPOOLS];
  for (int i = 0; i < n && i < URUK_MAXPOOLS; i++) ps[i] = uruk_pools[i];
  pthread_mutex_unlock(&uruk_pool_mu);
  for (int i = 0; i < n && i < URUK_MAXPOOLS; i++) {
    for (int k = 0; k < ps[i]->n; k++) pthread_join(ps[i]->th[k], 0);
    ps[i]->n = 0;
  }
  if (uruk_sched_on) {
    pthread_join(uruk_sched_th, 0);
    uruk_sched_on = 0;
  }
  URUK_TX_LOCK();
  sqlite3_close(uruk_db);
  uruk_db = 0;
  uruk_db_ok = 0;
  URUK_TX_UNLOCK();
  uruk_jobs_booted = 0;
}

/* ================= the idempotency key ================= */
/* FNV-1a over the operation's identity: what runs, where, with which
   frozen input, for whom — and, inside an action, what the action staged
   ("Retried submissions of the same action use the original operation
   key"; a save of different text is a new operation). */
static void uruk_fnv(const char* s, unsigned long long* h) {
  for (const char* p = s; *p; p++) {
    *h ^= (unsigned char)*p;
    *h *= 1099511628211ULL;
  }
}
/* Hash one length-delimited field.  Separators inside a draft are data, not
   framing: two different writes must never produce the same operation key. */
static void uruk_fnv_part(const char* s, unsigned long long* h) {
  size_t n = s ? strlen(s) : 0;
  for (int i = 0; i < 8; i++) {
    *h ^= (unsigned char)((unsigned long long)n >> (i * 8));
    *h *= 1099511628211ULL;
  }
  if (s) uruk_fnv(s, h);
}
static void uruk_idem_hex(unsigned long long h, char* out /*33*/) {
  static const char hex[] = "0123456789abcdef";
  for (int i = 0; i < 16; i++) out[i] = hex[(h >> ((15 - i) * 4)) & 15];
  out[16] = 0;
}
static void uruk_job_idem(const char* label, const char* pool, const char* args_json, long long uid, UrukReq* r, char* idem) {
  unsigned long long h = 1469598103934665603ULL;
  uruk_fnv("urk-job", &h);
  uruk_fnv(label, &h);
  uruk_fnv("\x1f", &h);
  uruk_fnv(pool, &h);
  uruk_fnv("\x1f", &h);
  uruk_fnv(args_json, &h);
  char who[40];
  snprintf(who, sizeof(who), "\x1f%lld", uid);
  uruk_fnv(who, &h);
  if (r && r->in_action && r->nwrites) {
    for (int i = 0; i < r->nwrites; i++) {
      UrukWrite* w = &r->writes[i];
      /* Hash the complete value, length-delimited. A fixed formatting
         buffer silently truncates long drafts, so two different writes with
         a common prefix can collide on the same operation key (and a very
         long model/field name can overflow the buffer). */
      char idbuf[32];
      char tagbuf[16];
      snprintf(tagbuf, sizeof(tagbuf), "%d", w->v.tag);
      uruk_fnv_part(tagbuf, &h);
      uruk_fnv_part(w->m->name, &h);
      uruk_fnv_part(w->m->fields[w->field].name, &h);
      snprintf(idbuf, sizeof(idbuf), "%lld", w->id);
      uruk_fnv_part(idbuf, &h);
      if (w->v.tag == URK_STR) uruk_fnv_part(w->v.s ? w->v.s : "", &h);
      else if (w->v.tag == URK_INT || w->v.tag == URK_BOOL) {
        snprintf(idbuf, sizeof(idbuf), "%lld", (long long)w->v.i);
        uruk_fnv_part(idbuf, &h);
      } else {
        snprintf(idbuf, sizeof(idbuf), "%.17g", w->v.f);
        uruk_fnv_part(idbuf, &h);
      }
    }
  }
  uruk_idem_hex(h, idem);
}

/* ================= submission ================= */
/* insert the job (or find the one the key already names — a re-render or a
   retried action reuses it: "bounded, reusable read jobs"), with its first
   step and its first event, in one transaction. Answers the job id, 0 on
   failure (the reason in `err`). The caller keeps the bound strings alive
   for the call. */
static long long uruk_job_submit_ex(const char* label, int arity, const char* pool, const char* args_json, long long uid, const char* scope, const char* idem, char* err, size_t errn, int scheduled) {
  if (!uruk_jobs_need()) {
    snprintf(err, errn, "the jobs ledger is unavailable (see the log)");
    return 0;
  }
  long long id = 0;
  long long now = uruk_now_ms();
  URUK_TX_LOCK();
  sqlite3_stmt* find = 0;
  sqlite3_stmt* ins = 0;
  sqlite3_stmt* step = 0;
  sqlite3_stmt* ev = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT id FROM jobs WHERE idem=?", -1, &find, 0) != SQLITE_OK) goto fail;
  sqlite3_bind_text(find, 1, idem, -1, SQLITE_STATIC);
  if (sqlite3_step(find) == SQLITE_ROW) {
    id = sqlite3_column_int64(find, 0);
    sqlite3_finalize(find);
    URUK_TX_UNLOCK();
    return id; /* the original job: no new submission, no new event */
  }
  sqlite3_finalize(find);
  find = 0;
  if (URUK_TX_BEGIN() != SQLITE_OK) goto fail;
  if (sqlite3_prepare_v2(uruk_db, "INSERT INTO jobs(idem,label,pool,args,state,uid,scope,created_at,updated_at,scheduled) VALUES(?,?,?,?,'queued',?,?,?,?,?)", -1, &ins, 0) != SQLITE_OK) goto fail;
  sqlite3_bind_text(ins, 1, idem, -1, SQLITE_STATIC);
  sqlite3_bind_text(ins, 2, label, -1, SQLITE_STATIC);
  sqlite3_bind_text(ins, 3, pool, -1, SQLITE_STATIC);
  sqlite3_bind_text(ins, 4, args_json, -1, SQLITE_STATIC);
  sqlite3_bind_int64(ins, 5, uid);
  sqlite3_bind_text(ins, 6, scope ? scope : "", -1, SQLITE_STATIC);
  sqlite3_bind_int64(ins, 7, now);
  sqlite3_bind_int64(ins, 8, now);
  sqlite3_bind_int(ins, 9, scheduled);
  if (sqlite3_step(ins) != SQLITE_DONE) goto fail;
  id = sqlite3_last_insert_rowid(uruk_db);
  if (sqlite3_prepare_v2(uruk_db, "INSERT INTO steps(job_id,seq,label,pool,arity,state,created_at,updated_at) VALUES(?,1,?,?,?,'queued',?,?)", -1, &step, 0) != SQLITE_OK) goto fail;
  sqlite3_bind_int64(step, 1, id);
  sqlite3_bind_text(step, 2, label, -1, SQLITE_STATIC);
  sqlite3_bind_text(step, 3, pool, -1, SQLITE_STATIC);
  sqlite3_bind_int(step, 4, arity);
  sqlite3_bind_int64(step, 5, now);
  sqlite3_bind_int64(step, 6, now);
  if (sqlite3_step(step) != SQLITE_DONE) goto fail;
  if (sqlite3_prepare_v2(uruk_db, "INSERT INTO events(job_id,at,kind,detail) VALUES(?,?,'submitted',?)", -1, &ev, 0) != SQLITE_OK) goto fail;
  sqlite3_bind_int64(ev, 1, id);
  sqlite3_bind_int64(ev, 2, now);
  char detail[256];
  snprintf(detail, sizeof(detail), "{\"pool\":\"%s\",\"uid\":%lld}", pool, uid);
  sqlite3_bind_text(ev, 3, detail, -1, SQLITE_TRANSIENT);
  if (sqlite3_step(ev) != SQLITE_DONE) goto fail;
  if (URUK_TX_COMMIT() != SQLITE_OK) goto fail;
  sqlite3_finalize(ins);
  sqlite3_finalize(step);
  sqlite3_finalize(ev);
  uruk_jobs_wake_locked();
  URUK_TX_UNLOCK();
  return id;
fail:
  snprintf(err, errn, "sqlite: %s", sqlite3_errmsg(uruk_db));
  uruk_log("jobs: submit failed: %s", sqlite3_errmsg(uruk_db));
  URUK_TX_ROLLBACK();
  sqlite3_finalize(find);
  sqlite3_finalize(ins);
  sqlite3_finalize(step);
  sqlite3_finalize(ev);
  URUK_TX_UNLOCK();
  return 0;
}
static long long uruk_job_submit(const char* label, int arity, const char* pool, const char* args_json, long long uid, const char* scope, const char* idem, char* err, size_t errn) {
  return uruk_job_submit_ex(label, arity, pool, args_json, uid, scope, idem, err, errn, 0);
}

/* ================= claim, finish, retry, cancel ================= */
typedef struct UrukClaimed {
  long long job, step, uid;
  const char* label; /* interned: a recovered fn cell points at it */
  char pool[64];
  char token[33];
  char* args; /* the step input, as JSON text */
  char* input; /* the original job input for `input` in a Weave task */
  int arity;
  int kind, fanout, terminal, multi, vector, trusted;
  long long fanout_parent, item_index;
  void* sync; /* synchronous apply call, not a durable ledger step */
  char task[64];
} UrukClaimed;
static void uruk_supervised_claim(UrukClaimed* c);
static void uruk_run_sync(UrukSyncCall* c);
static void uruk_run_weave_claimed(UrukClaimed* c);
static void uruk_claim_free(UrukClaimed* c) {
  free(c->args);
  free(c->input);
  c->args = c->input = 0;
}
static char* uruk_random_hex(void) {
  unsigned char b[16];
  if (getrandom(b, sizeof(b), 0) != (ssize_t)sizeof(b)) die("uruk: getrandom failed");
  char* out = (char*)malloc(sizeof(b) * 2 + 1);
  if (!out) die("uruk: out of memory");
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < sizeof(b); i++) {
    out[i * 2] = hex[b[i] >> 4];
    out[i * 2 + 1] = hex[b[i] & 15];
  }
  out[sizeof(b) * 2] = 0;
  return out;
}

/* one ready step of `pool`, claimed under a lease: only this lease holder
   may report the step's outcome. Answers 1 with the claim, 0 when the pool
   has nothing ready (the ledger's failures are logged, not died). */
static int uruk_job_claim(const char* pool, UrukClaimed* out) {
  memset(out, 0, sizeof(*out));
  out->item_index = -1;
  if (!uruk_db_ok) return 0;
  long long now = uruk_now_ms();
  char* token = uruk_random_hex();
  char label[160];
  int got = 0;
  int began = 0;
  int oops = 0; /* a real failure (the empty queue is not one) */
  URUK_TX_LOCK();
  sqlite3_stmt* q = 0;
  sqlite3_stmt* up = 0;
  sqlite3_stmt* jp = 0;
  sqlite3_stmt* ev = 0;
  /* 1. find the oldest ready step of this pool (no transaction: the claim
        below is guarded by its own WHERE) */
  long long step_id = 0, job_id = 0, attempts = 0;
  int arity = 0, kind = 0, fanout = 0, terminal = 0, multi = 0, vector = 0;
  char task[64] = "";
  char spool[64] = "";
  char* sargs = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT s.id,s.job_id,s.label,s.pool,s.arity,s.attempts,j.args,s.args,s.kind,s.fanout,s.terminal,s.task,j.multi,s.deps,s.fanout_parent,s.item_index,j.uid FROM steps s JOIN jobs j ON j.id=s.job_id"
                                  " WHERE s.state='queued' AND s.pool=?1 AND s.available_at<=?2 AND j.state IN ('queued','running')"
                                  " AND (s.fanout_parent=0 OR (SELECT COUNT(*) FROM steps c WHERE c.fanout_parent=s.fanout_parent AND c.state='running') < (SELECT fanout FROM steps p WHERE p.id=s.fanout_parent))"
                                  " ORDER BY j.scheduled,s.id LIMIT 1",
                         -1, &q, 0) != SQLITE_OK) {
    oops = 1;
    goto done;
  }
  sqlite3_bind_text(q, 1, pool, -1, SQLITE_STATIC);
  sqlite3_bind_int64(q, 2, now);
  if (sqlite3_step(q) != SQLITE_ROW) {
    if (sqlite3_errcode(uruk_db) != SQLITE_DONE) oops = 1;
    goto done; /* nothing ready for this pool */
  }
  step_id = sqlite3_column_int64(q, 0);
  job_id = sqlite3_column_int64(q, 1);
  snprintf(label, sizeof(label), "%s", (const char*)sqlite3_column_text(q, 2) ?: "?");
  snprintf(spool, sizeof(spool), "%s", (const char*)sqlite3_column_text(q, 3) ?: "");
  arity = sqlite3_column_int(q, 4);
  attempts = sqlite3_column_int64(q, 5);
  {
    const char* job_args = (const char*)sqlite3_column_text(q, 6);
    const char* step_args = (const char*)sqlite3_column_text(q, 7);
    kind = sqlite3_column_int(q, 8);
    fanout = sqlite3_column_int(q, 9);
    terminal = sqlite3_column_int(q, 10);
    snprintf(task, sizeof(task), "%s", (const char*)sqlite3_column_text(q, 11) ?: "");
    multi = sqlite3_column_int(q, 12);
    const char* deps = (const char*)sqlite3_column_text(q, 13);
    out->fanout_parent = sqlite3_column_int64(q, 14);
    out->item_index = sqlite3_column_int64(q, 15);
    out->uid = sqlite3_column_int64(q, 16);
    vector = kind == 1 && deps && strcmp(deps, "[]") != 0 && out->fanout_parent == 0;
    const char* chosen = kind == 1 ? (step_args ? step_args : "null") : (job_args ? job_args : "null");
    sargs = uruk_strdup(chosen);
    if (!sargs) goto done;
    if (kind == 1) {
      const char* original = job_args ? job_args : "null";
      out->input = uruk_strdup(original);
      if (!out->input) goto done;
    }
  }
  sqlite3_finalize(q);
  q = 0;
  /* 2. claim it: the token names the holder until the lease expires */
  if (URUK_TX_BEGIN() != SQLITE_OK) {
    oops = 1;
    goto done;
  }
  began = 1;
  if (sqlite3_prepare_v2(uruk_db, "UPDATE steps SET state='running', attempts=attempts+1, lease_until=?1, lease_token=?2, updated_at=?1 WHERE id=?3 AND state='queued'", -1, &up, 0) != SQLITE_OK) goto done;
  sqlite3_bind_int64(up, 1, now + uruk_lease_ms());
  sqlite3_bind_text(up, 2, token, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(up, 3, step_id);
  if (sqlite3_step(up) != SQLITE_DONE || sqlite3_changes(uruk_db) != 1) goto done;
  if (sqlite3_prepare_v2(uruk_db, "UPDATE jobs SET state='running', attempts=?2, updated_at=?3 WHERE id=?1", -1, &jp, 0) != SQLITE_OK) goto done;
  sqlite3_bind_int64(jp, 1, job_id);
  sqlite3_bind_int64(jp, 2, attempts + 1);
  sqlite3_bind_int64(jp, 3, now);
  if (sqlite3_step(jp) != SQLITE_DONE) goto done;
  if (sqlite3_prepare_v2(uruk_db, "INSERT INTO events(job_id,at,kind,detail) VALUES(?,?,'claimed',?)", -1, &ev, 0) != SQLITE_OK) goto done;
  sqlite3_bind_int64(ev, 1, job_id);
  sqlite3_bind_int64(ev, 2, now);
  char detail[256];
  if (kind == 1 && out->item_index >= 0) snprintf(detail, sizeof(detail), "{\"pool\":\"%s\",\"attempt\":%lld,\"task\":\"%s\",\"item\":%lld}", spool, attempts + 1, task, out->item_index);
  else if (kind == 1) snprintf(detail, sizeof(detail), "{\"pool\":\"%s\",\"attempt\":%lld,\"task\":\"%s\"}", spool, attempts + 1, task);
  else snprintf(detail, sizeof(detail), "{\"pool\":\"%s\",\"attempt\":%lld}", spool, attempts + 1);
  sqlite3_bind_text(ev, 3, detail, -1, SQLITE_TRANSIENT);
  if (sqlite3_step(ev) != SQLITE_DONE) goto done;
  if (URUK_TX_COMMIT() != SQLITE_OK) goto done;
  out->step = step_id;
  out->job = job_id;
  out->arity = arity;
  out->kind = kind;
  out->fanout = fanout;
  out->terminal = terminal;
  out->multi = multi;
  out->vector = vector;
  snprintf(out->task, sizeof(out->task), "%s", task);
  snprintf(out->pool, sizeof(out->pool), "%s", spool);
  memcpy(out->token, token, sizeof(out->token));
  out->args = sargs;
  sargs = 0;
  out->label = uruk_name_intern(label);
  got = out->label != 0 && out->args != 0 && (kind != 1 || out->input != 0);
done:
  if (!got) {
    free(out->input);
    out->input = 0;
  }
  if (!got && began) URUK_TX_ROLLBACK();
  if (oops) uruk_log("jobs: claim failed: %s", sqlite3_errmsg(uruk_db));
  if (got) uruk_jobs_wake_locked();
  sqlite3_finalize(q);
  sqlite3_finalize(up);
  sqlite3_finalize(jp);
  sqlite3_finalize(ev);
  URUK_TX_UNLOCK();
  free(token);
  free(sargs);
  return got;
}

/* the lease holder reports the step's outcome: done (with its result) or
   cancelled (the attempt finished after cancellation — its result is
   discarded). The job lands when no step of it is left unfinished. A
   stale token (a requeued lease, a recovered process) is refused: the
   outcome is not the ledger's. */
static int uruk_step_finish(long long step_id, const char* token, const char* result_json, int cancelled) {
  if (uruk_supervisor_child && uruk_supervisor_worker) {
    uruk_sup_worker_result(1, result_json, 0, cancelled);
    return 1;
  }
  int ok = 0;
  int stale = 0, weave_job = 0;
  char* final_result = 0;
  long long now = uruk_now_ms();
  URUK_TX_LOCK();
  sqlite3_stmt* q = 0;
  sqlite3_stmt* up = 0;
  sqlite3_stmt* rem = 0;
  sqlite3_stmt* ev = 0;
  sqlite3_stmt* jp = 0;
  if (URUK_TX_BEGIN() != SQLITE_OK) goto done;
  if (sqlite3_prepare_v2(uruk_db, "SELECT s.lease_token,s.job_id,j.kind FROM steps s JOIN jobs j ON j.id=s.job_id WHERE s.id=?", -1, &q, 0) != SQLITE_OK) goto done;
  sqlite3_bind_int64(q, 1, step_id);
  if (sqlite3_step(q) != SQLITE_ROW) goto done;
  const char* lt = (const char*)sqlite3_column_text(q, 0);
  if (!lt || !token || strcmp(lt, token) != 0) {
    stale = 1;
    goto done;
  }
  long long job = sqlite3_column_int64(q, 1);
  weave_job = sqlite3_column_int(q, 2);
  sqlite3_finalize(q);
  q = 0;
  if (sqlite3_prepare_v2(uruk_db, "UPDATE steps SET state=?1, result=?2, lease_token=NULL, lease_until=0, updated_at=?3, completion_seq=CASE WHEN ?1='done' THEN (SELECT COALESCE(MAX(completion_seq),0)+1 FROM steps) ELSE completion_seq END WHERE id=?4", -1, &up, 0) != SQLITE_OK) goto done;
  sqlite3_bind_text(up, 1, cancelled ? "cancelled" : "done", -1, SQLITE_STATIC);
  if (!cancelled) sqlite3_bind_text(up, 2, result_json ? result_json : "null", -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(up, 3, now);
  sqlite3_bind_int64(up, 4, step_id);
  if (sqlite3_step(up) != SQLITE_DONE) goto done;
  if (!uruk_weave_after_finish(job, step_id)) goto done;
  /* the job: no unfinished step left → it lands with its result */
  if (sqlite3_prepare_v2(uruk_db, "SELECT COUNT(*) FROM steps WHERE job_id=? AND state NOT IN ('done','cancelled','failed')", -1, &rem, 0) != SQLITE_OK) goto done;
  sqlite3_bind_int64(rem, 1, job);
  int left = 1;
  if (sqlite3_step(rem) == SQLITE_ROW) left = (int)sqlite3_column_int64(rem, 0);
  sqlite3_finalize(rem);
  rem = 0;
  if (!left) {
    const char* final = result_json ? result_json : "null";
    if (weave_job) {
      int multi = 0;
      final_result = uruk_weave_job_result(job, &multi);
      if (!final_result) goto done;
      final = final_result;
    }
    if (sqlite3_prepare_v2(uruk_db, "UPDATE jobs SET state=?1, result=?2, updated_at=?3 WHERE id=?4", -1, &jp, 0) != SQLITE_OK) goto done;
    sqlite3_bind_text(jp, 1, cancelled ? "cancelled" : "done", -1, SQLITE_STATIC);
    if (!cancelled) sqlite3_bind_text(jp, 2, final, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(jp, 3, now);
    sqlite3_bind_int64(jp, 4, job);
    if (sqlite3_step(jp) != SQLITE_DONE) goto done;
  }
  if (sqlite3_prepare_v2(uruk_db, "INSERT INTO events(job_id,at,kind,detail) VALUES(?,?,?,?)", -1, &ev, 0) != SQLITE_OK) goto done;
  sqlite3_bind_int64(ev, 1, job);
  sqlite3_bind_int64(ev, 2, now);
  sqlite3_bind_text(ev, 3, cancelled ? "cancelled" : "done", -1, SQLITE_STATIC);
  char detail[640];
  if (cancelled) snprintf(detail, sizeof(detail), "{\"step\":%lld,\"note\":\"the attempt finished after cancellation; its result was discarded\"}", step_id);
  else snprintf(detail, sizeof(detail), "{\"step\":%lld}", step_id);
  sqlite3_bind_text(ev, 4, detail, -1, SQLITE_TRANSIENT);
  if (sqlite3_step(ev) != SQLITE_DONE) goto done;
  if (URUK_TX_COMMIT() != SQLITE_OK) goto done;
  ok = 1;
done:
  if (!ok) {
    if (stale) uruk_log("jobs: the outcome of step %lld was discarded (its lease moved on)", step_id);
    else uruk_log("jobs: finish of step %lld failed: %s", step_id, sqlite3_errmsg(uruk_db));
    URUK_TX_ROLLBACK();
  } else {
    uruk_jobs_wake_locked();
  }
  sqlite3_finalize(q);
  sqlite3_finalize(up);
  sqlite3_finalize(rem);
  sqlite3_finalize(ev);
  sqlite3_finalize(jp);
  URUK_TX_UNLOCK();
  free(final_result);
  return ok;
}

/* a failed attempt: bounded retries — the step goes back to the queue
   until URUK_JOB_ATTEMPTS is reached, then the job fails with the error. */
static int uruk_step_retry(long long step_id, const char* token, const char* error) {
  if (uruk_supervisor_child && uruk_supervisor_worker) {
    uruk_sup_worker_result(0, 0, error, 0);
    return 1;
  }
  int ok = 0;
  int stale = 0;
  long long now = uruk_now_ms();
  URUK_TX_LOCK();
  sqlite3_stmt* q = 0;
  sqlite3_stmt* up = 0;
  sqlite3_stmt* jp = 0;
  sqlite3_stmt* ev = 0;
  if (URUK_TX_BEGIN() != SQLITE_OK) goto done;
  if (sqlite3_prepare_v2(uruk_db, "SELECT lease_token,job_id,attempts FROM steps WHERE id=?", -1, &q, 0) != SQLITE_OK) goto done;
  sqlite3_bind_int64(q, 1, step_id);
  if (sqlite3_step(q) != SQLITE_ROW) goto done;
  const char* lt = (const char*)sqlite3_column_text(q, 0);
  if (!lt || !token || strcmp(lt, token) != 0) {
    stale = 1;
    goto done;
  }
  long long job = sqlite3_column_int64(q, 1);
  long long attempts = sqlite3_column_int64(q, 2);
  sqlite3_finalize(q);
  q = 0;
  int again = attempts < uruk_attempts_max();
  if (sqlite3_prepare_v2(uruk_db, "UPDATE steps SET state=?1, lease_token=NULL, lease_until=0, error=?2, updated_at=?3 WHERE id=?4", -1, &up, 0) != SQLITE_OK) goto done;
  sqlite3_bind_text(up, 1, again ? "queued" : "failed", -1, SQLITE_STATIC);
  sqlite3_bind_text(up, 2, error, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(up, 3, now);
  sqlite3_bind_int64(up, 4, step_id);
  if (sqlite3_step(up) != SQLITE_DONE) goto done;
  if (sqlite3_prepare_v2(uruk_db, "UPDATE jobs SET state=?1, error=?2, updated_at=?3 WHERE id=?4", -1, &jp, 0) != SQLITE_OK) goto done;
  sqlite3_bind_text(jp, 1, again ? "queued" : "failed", -1, SQLITE_STATIC);
  sqlite3_bind_text(jp, 2, error, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(jp, 3, now);
  sqlite3_bind_int64(jp, 4, job);
  if (sqlite3_step(jp) != SQLITE_DONE) goto done;
  if (sqlite3_prepare_v2(uruk_db, "INSERT INTO events(job_id,at,kind,detail) VALUES(?,?,?,?)", -1, &ev, 0) != SQLITE_OK) goto done;
  sqlite3_bind_int64(ev, 1, job);
  sqlite3_bind_int64(ev, 2, now);
  sqlite3_bind_text(ev, 3, again ? "retried" : "failed", -1, SQLITE_STATIC);
  char detail[640];
  snprintf(detail, sizeof(detail), "{\"step\":%lld,\"attempt\":%lld,\"error\":%s}", step_id, attempts, uruk_json_qw(error));
  sqlite3_bind_text(ev, 4, detail, -1, SQLITE_TRANSIENT);
  if (sqlite3_step(ev) != SQLITE_DONE) goto done;
  if (URUK_TX_COMMIT() != SQLITE_OK) goto done;
  ok = 1;
done:
  if (!ok) {
    if (stale) uruk_log("jobs: the retry of step %lld was discarded (its lease moved on)", step_id);
    else uruk_log("jobs: retry of step %lld failed: %s", step_id, sqlite3_errmsg(uruk_db));
    URUK_TX_ROLLBACK();
  } else {
    uruk_jobs_wake_locked();
  }
  sqlite3_finalize(q);
  sqlite3_finalize(up);
  sqlite3_finalize(jp);
  sqlite3_finalize(ev);
  URUK_TX_UNLOCK();
  return ok;
}

/* Deferred continuation is distinct from a failed attempt: it preserves the
   step and its graph dependencies, clears the lease, and becomes claimable
   only after the requested delay. It does not consume the retry budget. */
static int uruk_step_defer(long long step_id, const char* token, long long delay_ms, const char* reason) {
  int ok = 0, stale = 0;
  long long now = uruk_now_ms();
  URUK_TX_LOCK();
  sqlite3_stmt* q = 0, *sp = 0, *jp = 0, *ev = 0;
  if (URUK_TX_BEGIN() != SQLITE_OK) goto done;
  if (sqlite3_prepare_v2(uruk_db, "SELECT lease_token,job_id FROM steps WHERE id=?", -1, &q, 0) != SQLITE_OK) goto done;
  sqlite3_bind_int64(q, 1, step_id);
  if (sqlite3_step(q) != SQLITE_ROW) goto done;
  const char* lt = (const char*)sqlite3_column_text(q, 0);
  if (!lt || !token || strcmp(lt, token) != 0) { stale = 1; goto done; }
  long long job = sqlite3_column_int64(q, 1);
  sqlite3_finalize(q); q = 0;
  long long ready = now + (delay_ms > 0 ? delay_ms : 0);
  if (sqlite3_prepare_v2(uruk_db, "UPDATE steps SET state='queued',available_at=?,lease_token=NULL,lease_until=0,error=?,attempts=0,updated_at=? WHERE id=?", -1, &sp, 0) != SQLITE_OK) goto done;
  sqlite3_bind_int64(sp, 1, ready);
  sqlite3_bind_text(sp, 2, reason ? reason : "deferred", -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(sp, 3, now);
  sqlite3_bind_int64(sp, 4, step_id);
  if (sqlite3_step(sp) != SQLITE_DONE || sqlite3_changes(uruk_db) != 1) goto done;
  if (sqlite3_prepare_v2(uruk_db, "UPDATE jobs SET state='queued',error=?,available_at=?,attempts=0,updated_at=? WHERE id=?", -1, &jp, 0) != SQLITE_OK) goto done;
  sqlite3_bind_text(jp, 1, reason ? reason : "deferred", -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(jp, 2, ready);
  sqlite3_bind_int64(jp, 3, now);
  sqlite3_bind_int64(jp, 4, job);
  if (sqlite3_step(jp) != SQLITE_DONE) goto done;
  if (sqlite3_prepare_v2(uruk_db, "INSERT INTO events(job_id,at,kind,detail) VALUES(?,?,'deferred',?)", -1, &ev, 0) != SQLITE_OK) goto done;
  sqlite3_bind_int64(ev, 1, job);
  sqlite3_bind_int64(ev, 2, now);
  char detail[640];
  snprintf(detail, sizeof detail, "{\"step\":%lld,\"delay_ms\":%lld,\"reason\":%s}", step_id, delay_ms, uruk_json_qw(reason ? reason : "deferred"));
  sqlite3_bind_text(ev, 3, detail, -1, SQLITE_TRANSIENT);
  if (sqlite3_step(ev) != SQLITE_DONE) goto done;
  if (URUK_TX_COMMIT() != SQLITE_OK) goto done;
  ok = 1;
done:
  if (!ok) {
    if (stale) uruk_log("jobs: the deferral of step %lld was discarded (its lease moved on)", step_id);
    else uruk_log("jobs: deferral of step %lld failed: %s", step_id, sqlite3_errmsg(uruk_db));
    URUK_TX_ROLLBACK();
  } else uruk_jobs_wake_locked();
  sqlite3_finalize(q); sqlite3_finalize(sp); sqlite3_finalize(jp); sqlite3_finalize(ev);
  URUK_TX_UNLOCK();
  return ok;
}

/* Trusted workers get a request-shaped unit of work so the existing model
   authorization, staging and commit code can be reused. Isolated workers do
   not get this context and retain their read-only channel. */
static void uruk_worker_req_begin(UrukClaimed* c, Ctx* cx) {
  uruk_work.step = c->step;
  uruk_work.job = c->job;
  snprintf(uruk_work.token, sizeof uruk_work.token, "%s", c->token);
  uruk_work.defer = 0;
  uruk_work.defer_ms = 0;
  uruk_work.defer_reason[0] = 0;
  uruk_work.req = 0;
  uruk_work.previous_req = 0;
  if (!c->trusted) return;
  UrukReq* r = (UrukReq*)calloc(1, sizeof *r);
  if (!r) die("uruk: out of memory");
  r->cx = cx;
  r->uid = c->uid;
  r->in_action = 1;
  r->seen = (UrukSeen*)calloc(URUK_REQ_SEEN, sizeof *r->seen);
  if (!r->seen) die("uruk: out of memory");
  r->keep = uf_mkp(uf_dyn_new(16));
  UF_PROTECT((void**)(void*)&r->keep.i);
  uruk_work.previous_req = uruk_req;
  uruk_req = r;
  uruk_work.req = r;
}

static void uruk_worker_req_end(UrukClaimed* c, Ctx* cx, int ok, const char* error, int cancelled, const char* result) {
  (void)cx;
  if (!c->trusted) {
    if (ok && !cancelled) uruk_step_finish(c->step, c->token, result, 0);
    else if (cancelled) uruk_step_finish(c->step, c->token, 0, 1);
    else uruk_step_retry(c->step, c->token, error);
    return;
  }
  UrukReq* r = uruk_work.req;
  if (!r) return;
  if (uruk_work.defer) {
    if (r->nwrites || r->nsubs) {
      uruk_step_retry(c->step, c->token, "urdefer cannot discard staged writes or submissions");
    } else if (!uruk_step_defer(c->step, c->token, uruk_work.defer_ms, uruk_work.defer_reason)) {
      uruk_step_retry(c->step, c->token, "could not defer the worker step");
    }
  } else if (cancelled) {
    uruk_step_finish(c->step, c->token, 0, 1);
  } else if (!ok) {
    uruk_step_retry(c->step, c->token, error);
  } else {
    char* why = 0;
    int changed = 0;
    int status = uruk_commit(r, &why, &changed);
    if (status) uruk_step_retry(c->step, c->token, why ? why : "could not commit worker writes");
    else uruk_step_finish(c->step, c->token, result, 0);
    free(why);
  }
  UF_UNPROTECT();
  for (int i = 0; i < r->nbinds; i++) { free(r->binds[i].name); free(r->binds[i].error); }
  for (int i = 0; i < r->nwrites; i++) uruk_value_clear(&r->writes[i].v);
  uruk_jobs_discard_req(r);
  free(r->uname); free(r->csrf); free(r->host); free(r->seen);
  uruk_req = uruk_work.previous_req;
  free(r);
  uruk_work.req = 0;
  uruk_work.previous_req = 0;
}

static void op_uruk_urdefer(Ctx* cx) {
  uruk_sup_require_channel(URUK_SUP_OP_WRITE, "urdefer");
  if (!uruk_work.live || !uruk_work.req) uruk_fail("urdefer: only inside a trusted worker step");
  Cell reason = pop(cx), delay = pop(cx);
  if (delay.tag != T_INT || delay.i <= 0) uruk_reject(400, "urdefer: delay must be a positive number of milliseconds");
  if (!uruk_is_str(reason)) uruk_reject(400, "urdefer: reason must be a string");
  if (uruk_work.req->nwrites || uruk_work.req->nsubs) uruk_fail("urdefer: stage or submit work before deferring, not after");
  uruk_work.defer = 1;
  uruk_work.defer_ms = delay.i;
  snprintf(uruk_work.defer_reason, sizeof uruk_work.defer_reason, "%s", uruk_cstr(reason));
  /* Unwind the current label immediately. The worker's contained call boundary
     turns this into the deferred ledger transition instead of a failed attempt;
     no subsequent statement can stage a write before that transition. */
  die("urdefer");
}

/* request cancellation. A queued job stops now (its steps too); a running
   one is marked and stops after its current attempt (the attempt's result
   is then discarded); a job that already landed stays as it is. Answers
   the job's state, or -1 with the reason in `err` (unknown job, not the
   requester's, or the ledger's). */
static int uruk_job_cancel(long long job, long long uid, char* err, size_t errn) {
  int state = -1;
  long long now = uruk_now_ms();
  err[0] = 0;
  URUK_TX_LOCK();
  sqlite3_stmt* q = 0;
  sqlite3_stmt* jp = 0;
  sqlite3_stmt* sp = 0;
  sqlite3_stmt* ev = 0;
  if (URUK_TX_BEGIN() != SQLITE_OK) goto done;
  if (sqlite3_prepare_v2(uruk_db, "SELECT state,uid FROM jobs WHERE id=?", -1, &q, 0) != SQLITE_OK) goto done;
  sqlite3_bind_int64(q, 1, job);
  if (sqlite3_step(q) != SQLITE_ROW) {
    snprintf(err, errn, "no job %lld", job);
    goto done;
  }
  int st = uruj_state((const char*)sqlite3_column_text(q, 0));
  long long owner = sqlite3_column_int64(q, 1);
  sqlite3_finalize(q);
  q = 0;
  /* `uid == -1` is the trusted, no-request context used by a program that
     submits and inspects its own service jobs before `serve`.  It may touch
     only uid-0 service jobs; a browser request always supplies a positive
     uid and must match the job's owner exactly. */
  if (uid != -2 && ((uid == -1 && owner != 0) || (uid != -1 && (uid <= 0 || owner != uid)))) {
    snprintf(err, errn, "job %lld is not yours", job);
    goto done;
  }
  if (st == UJ_QUEUED) {
    if (sqlite3_prepare_v2(uruk_db, "UPDATE jobs SET state='cancelled', updated_at=? WHERE id=?", -1, &jp, 0) != SQLITE_OK) goto done;
    sqlite3_bind_int64(jp, 1, now);
    sqlite3_bind_int64(jp, 2, job);
    if (sqlite3_step(jp) != SQLITE_DONE) goto done;
    if (sqlite3_prepare_v2(uruk_db, "UPDATE steps SET state='cancelled', lease_token=NULL, lease_until=0, updated_at=? WHERE job_id=? AND state IN ('queued','waiting')", -1, &sp, 0) != SQLITE_OK) goto done;
    sqlite3_bind_int64(sp, 1, now);
    sqlite3_bind_int64(sp, 2, job);
    if (sqlite3_step(sp) != SQLITE_DONE) goto done;
    st = UJ_CANCELLED;
  } else if (st == UJ_RUNNING) {
    if (sqlite3_prepare_v2(uruk_db, "UPDATE jobs SET cancel_requested=1, updated_at=? WHERE id=?", -1, &jp, 0) != SQLITE_OK) goto done;
    sqlite3_bind_int64(jp, 1, now);
    sqlite3_bind_int64(jp, 2, job);
    if (sqlite3_step(jp) != SQLITE_DONE) goto done;
    if (sqlite3_prepare_v2(uruk_db, "UPDATE steps SET state='cancelled', lease_token=NULL, lease_until=0, updated_at=? WHERE job_id=? AND state IN ('queued','waiting')", -1, &sp, 0) != SQLITE_OK) goto done;
    sqlite3_bind_int64(sp, 1, now);
    sqlite3_bind_int64(sp, 2, job);
    if (sqlite3_step(sp) != SQLITE_DONE) goto done;
    sqlite3_finalize(sp);
    sp = 0;
  } else {
    state = st; /* already landed: nothing to stop */
    goto done;
  }
  if (sqlite3_prepare_v2(uruk_db, "INSERT INTO events(job_id,at,kind,detail) VALUES(?,?,?,?)", -1, &ev, 0) != SQLITE_OK) goto done;
  sqlite3_bind_int64(ev, 1, job);
  sqlite3_bind_int64(ev, 2, now);
  sqlite3_bind_text(ev, 3, st == UJ_CANCELLED ? "cancelled" : "cancel-requested", -1, SQLITE_STATIC);
  sqlite3_bind_text(ev, 4, st == UJ_CANCELLED ? "null" : "\"stops after its current attempt\"", -1, SQLITE_TRANSIENT);
  if (sqlite3_step(ev) != SQLITE_DONE) goto done;
  if (URUK_TX_COMMIT() != SQLITE_OK) goto done;
  state = st;
done:
  if (state < 0) {
    if (!err[0]) snprintf(err, errn, "sqlite: %s", sqlite3_errmsg(uruk_db));
    URUK_TX_ROLLBACK();
  } else {
    uruk_jobs_wake_locked();
  }
  sqlite3_finalize(q);
  sqlite3_finalize(jp);
  sqlite3_finalize(sp);
  sqlite3_finalize(ev);
  URUK_TX_UNLOCK();
  return state;
}

/* ================= reading a job ================= */
typedef struct UrukJobInfo {
  int state;
  long long id, attempts, uid;
  char* label;
  char* pool;
  char* result; /* JSON text, the job's result when done */
  char* error;
  int cancel_requested;
  int multi;
} UrukJobInfo;
static void uruk_job_info_free(UrukJobInfo* j) {
  free(j->label);
  free(j->pool);
  free(j->result);
  free(j->error);
  memset(j, 0, sizeof(*j));
}
static char* uruk_db_strdup_col(sqlite3_stmt* st, int col) {
  const char* t = (const char*)sqlite3_column_text(st, col);
  return t ? uruk_strdup(t) : 0;
}
/* the job's state as of now (the strings are copies; the caller frees
   them with uruk_job_info_free). 0 when there is no such job. */
static int uruk_job_info(long long id, UrukJobInfo* out) {
  memset(out, 0, sizeof(*out));
  if (!uruk_db_ok) return 0;
  int ok = 0;
  URUK_TX_LOCK();
  sqlite3_stmt* q = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT state,label,pool,result,error,attempts,cancel_requested,multi,uid FROM jobs WHERE id=?", -1, &q, 0) == SQLITE_OK) {
    sqlite3_bind_int64(q, 1, id);
    if (sqlite3_step(q) == SQLITE_ROW) {
      out->state = uruj_state((const char*)sqlite3_column_text(q, 0));
      out->label = uruk_db_strdup_col(q, 1);
      out->pool = uruk_db_strdup_col(q, 2);
      out->result = uruk_db_strdup_col(q, 3);
      out->error = uruk_db_strdup_col(q, 4);
      out->attempts = sqlite3_column_int64(q, 5);
      out->cancel_requested = sqlite3_column_int(q, 6);
      out->multi = sqlite3_column_int(q, 7);
      out->uid = sqlite3_column_int64(q, 8);
      out->id = id;
      ok = 1;
    }
  }
  sqlite3_finalize(q);
  URUK_TX_UNLOCK();
  return ok;
}
/* a ticket is an application value, not a capability. Every read of a real
   job must therefore be bound to the authenticated request that owns the
   job; a forged {__uruk_job:id} map must not become a cross-principal read. */
static void uruk_ticket_require_owner(long long id, const char* op) {
  UrukReq* r = uruk_req;
  UrukJobInfo ji;
  if (!uruk_job_info(id, &ji)) uruk_fail("%s: no job %lld in the ledger", op, id);
  /* A request always requires its authenticated owner.  With no request we
     are in the trusted host/program context; that context may inspect only
     uid-0 service jobs, so a forged map cannot become a cross-principal
     read. */
  int ok = r ? (r->uid > 0 && ji.uid == r->uid) : (ji.uid == 0);
  uruk_job_info_free(&ji);
  if (!ok) uruk_fail("%s: job %lld is not yours", op, id);
}
/* a ticket shown on a page also carries that page's current request scope, so
   a later stream for the page can recheck the rows it actually mounted. */
static void uruk_job_merge_scope(long long id, const char* scope) {
  if (!uruk_db_ok || !scope || !*scope) return;
  char old[16384], merged[16384];
  old[0] = 0;
  URUK_TX_LOCK();
  sqlite3_stmt* q = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT scope FROM jobs WHERE id=?", -1, &q, 0) == SQLITE_OK) {
    sqlite3_bind_int64(q, 1, id);
    if (sqlite3_step(q) == SQLITE_ROW) {
      const char* text = (const char*)sqlite3_column_text(q, 0);
      if (text) snprintf(old, sizeof old, "%s", text);
    }
  }
  sqlite3_finalize(q);
  if (!uruk_scope_merge_into(old, scope, merged, sizeof merged)) {
    URUK_TX_UNLOCK();
    return;
  }
  if (strcmp(old, merged)) {
    sqlite3_stmt* up = 0;
    if (sqlite3_prepare_v2(uruk_db, "UPDATE jobs SET scope=? WHERE id=?", -1, &up, 0) == SQLITE_OK) {
      sqlite3_bind_text(up, 1, merged, -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(up, 2, id);
      sqlite3_step(up);
    }
    sqlite3_finalize(up);
  }
  URUK_TX_UNLOCK();
}

/* a Cell as JSON text, contained: the caller protects the cell. 0 when it
   cannot be encoded (the reason in uf_die_last()) — the caller decides
   whether that is a contained failure. */
typedef struct { Ctx* cx; Cell in; char* out; } UrukEncArg;
static void uruk_enc_cb(void* p) {
  UrukEncArg* a = (UrukEncArg*)p;
  Cell j = uruk_to_json(a->cx, a->in);
  a->out = uruk_strdup(uruk_cstr(j));
}
static char* uruk_json_text(Ctx* cx, Cell* vp) {
  /* Root the caller's cell, not this function's by-value parameter. */
  UF_PROTECT((void**)(void*)&vp->i);
  UrukEncArg a;
  a.cx = cx;
  a.in = *vp;
  a.out = 0;
  int ok = uf_try_host(cx, uruk_enc_cb, &a);
  UF_UNPROTECT();
  if (!ok) return 0;
  if (!a.out) die("uruk: out of memory");
  return a.out;
}

/* ================= the worker ================= */
/* the claim a worker is running, for `input` */
static int uruk_label_by_name(const char* name, int arity, Cell* fn); /* labels.c */

/* ---- static boundary schemas (emitted by comp/src/gen.rs) ---- */
typedef struct UrukSchema {
  const char* result;
  const char* required;
  long nparams;
  const char* const* params;
  int has_min, has_max;
  long long min, max;
  int bounded;
} UrukSchema;
static int uruk_schema_for(const char* label, UrukSchema* out) {
#ifdef UF_URUK_HAS_CONTRACTS
  if (uf_uruk_label_contracts) {
    for (long i = 0; i < uf_uruk_label_contracts_n; i++) {
      const UrukLabelContract* c = uf_uruk_label_contracts[i];
      if (!c || (strcmp(c->label, label) && strcmp(c->name, label))) continue;
      out->result = c->result;
      out->required = c->required;
      out->nparams = c->nparams;
      out->params = c->params;
      out->has_min = c->has_min;
      out->has_max = c->has_max;
      out->min = c->min;
      out->max = c->max;
      out->bounded = c->bounded;
      return 1;
    }
  }
#endif
  (void)label; (void)out;
  return 0;
}
static int uruk_schema_value(Cell c, const char* expected, int has_min, long long min,
                             int has_max, long long max, char* err, size_t errn) {
  int ok = 1;
  if (!expected || !strcmp(expected, "any")) return 1;
  if (!strcmp(expected, "int")) ok = c.tag == T_INT;
  else if (!strcmp(expected, "float")) ok = c.tag == T_FLOAT || c.tag == T_INT;
  else if (!strcmp(expected, "str")) ok = uruk_is_str(c);
  else if (!strcmp(expected, "bool")) ok = c.tag == T_BOOL;
  else if (!strcmp(expected, "list")) ok = uruk_as_list(c) != 0;
  else if (!strcmp(expected, "dict")) ok = uruk_as_map(c) != 0;
  else if (!strcmp(expected, "number")) ok = c.tag == T_INT || c.tag == T_FLOAT;
  else if (!strcmp(expected, "conflict")) ok = 0;
  else if (!strcmp(expected, "null")) ok = c.tag == T_PTR && !c.i;
  else if (!strcmp(expected, "fn")) ok = c.tag == T_FN;
  if (ok && (has_min || has_max) && (!strcmp(expected, "int") || !strcmp(expected, "number")) && c.tag == T_INT) {
    if ((has_min && c.i < min) || (has_max && c.i > max)) ok = 0;
  }
  if (!ok) {
    if ((has_min || has_max) && (!strcmp(expected, "int") || !strcmp(expected, "number")) && c.tag == T_INT)
      snprintf(err, errn, "returned int %lld outside the contracted range", (long long)c.i);
    else snprintf(err, errn, "returned %s, expected %s", uruk_cell_name(c), expected);
  }
  return ok;
}
static int uruk_schema_missing(const char* label, const char* what, char* err, size_t errn) {
  snprintf(err, errn, "dynamic label '%s' has no %s schema; register an explicit contract", label, what);
  return 0;
}
static int uruk_validate_result_as(const char* label, Cell value, int fanout,
                                   const char* expected, int has_min, long long min,
                                   int has_max, long long max, int bounded,
                                   char* err, size_t errn) {
  if (bounded && !strcmp(expected, "int")) {
    if (!has_min || min < 0) { min = 0; has_min = 1; }
    if (!has_max || max > 2147483647LL) { max = 2147483647LL; has_max = 1; }
  }
  if (fanout > 1) {
    Dyn* items = uruk_as_list(value);
    if (!items) { snprintf(err, errn, "fanout result is not a list"); return 0; }
    if (bounded && !strcmp(expected, "number")) {
      for (uint64_t i = 0; i < items->len; i++) {
        if (items->data[i].tag != T_INT) { snprintf(err, errn, "bounded worker result must be an integer"); return 0; }
      }
    }
    for (uint64_t i = 0; i < items->len; i++) {
      if (!uruk_schema_value(items->data[i], expected, has_min, min, has_max, max, err, errn)) {
        char detail[256];
        snprintf(detail, sizeof(detail), "%s", err);
        snprintf(err, errn, "fanout element %llu: %s", (unsigned long long)i, detail);
        return 0;
      }
    }
    return 1;
  }
  if (bounded && !strcmp(expected, "number") && value.tag != T_INT) {
    snprintf(err, errn, "bounded worker result must be an integer");
    return 0;
  }
  if (!uruk_schema_value(value, expected, has_min, min, has_max, max, err, errn)) {
    char detail[256];
    snprintf(detail, sizeof(detail), "%s", err);
    snprintf(err, errn, "worker '%s' %s", label, detail);
    return 0;
  }
  return 1;
}
static int uruk_validate_result(const char* label, Cell value, int fanout, char* err, size_t errn) {
  UrukSchema s;
  if (!uruk_schema_for(label, &s)) return uruk_schema_missing(label, "result", err, errn);
  const char* actual = s.result, *required = s.required;
  const char* first = actual;
  if (!first || !strcmp(first, "any")) {
    if (required && strcmp(required, "any")) first = required;
  }
  if (!first) return uruk_schema_missing(label, "result", err, errn);
  if (!uruk_validate_result_as(label, value, fanout, first,
                               s.has_min, s.min, s.has_max, s.max, s.bounded, err, errn)) return 0;
  /* A concrete consumer requirement is an additional contract, not a
   * replacement for the producer's actual result schema. */
  if (actual && strcmp(actual, "any") && required && strcmp(required, "any")
      && strcmp(actual, required)) {
    if (!uruk_validate_result_as(label, value, fanout, required,
                                 s.has_min, s.min, s.has_max, s.max, s.bounded, err, errn)) return 0;
  }
  return 1;
}
static int uruk_validate_item_arg(const char* label, Cell value, char* err, size_t errn) {
  UrukSchema s;
  if (!uruk_schema_for(label, &s)) return uruk_schema_missing(label, "parameter", err, errn);
  if (s.nparams < 1 || !s.params[0]) return uruk_schema_missing(label, "parameter", err, errn);
  return uruk_schema_value(value, s.params[0], 0, 0, 0, 0, err, errn);
}

static int uruk_validate_args(const char* label, Cell args, char* err, size_t errn) {
  UrukSchema s;
  if (!uruk_schema_for(label, &s)) return uruk_schema_missing(label, "parameter", err, errn);
  if (s.nparams <= 0) return 1;
  Dyn* list = uruk_as_list(args);
  uint64_t n = list ? list->len : ((args.tag == T_PTR && !args.i) ? 0 : 1);
  if (n != (uint64_t)s.nparams) {
    snprintf(err, errn, "worker '%s' expects %ld argument(s), got %llu", label, s.nparams, (unsigned long long)n);
    return 0;
  }
  for (long i = 0; i < s.nparams; i++) {
    if (!s.params[i]) return uruk_schema_missing(label, "parameter", err, errn);
    Cell value = list ? list->data[i] : args;
    if (!uruk_schema_value(value, s.params[i], 0, 0, 0, 0, err, errn)) {
      char detail[256];
      snprintf(detail, sizeof(detail), "%s", err);
      snprintf(err, errn, "worker '%s' argument %ld: %s", label, i + 1, detail);
      return 0;
    }
  }
  return 1;
}

/* run one claimed step: resolve the label by name (the durable record
   names it — "the durable record stores registered identifiers and data,
   excluding executable addresses" — and a fresh process has not
   necessarily referenced it yet), thaw the frozen input, and call the
   label contained in this thread's own context and collector region.
   What crosses back into the ledger is text. */
static void uruk_run_claimed(UrukClaimed* c) {
  if (c->sync) { uruk_run_sync((UrukSyncCall*)c->sync); return; }
  if (c->kind == 1) {
    uruk_run_weave_claimed(c);
    return;
  }
  Cell fn;
  if (!uruk_label_by_name(c->label, c->arity, &fn)) {
    char msg[256];
    snprintf(msg, sizeof(msg), "the label '%s' cannot be found in this process (recovery resolves labels by name)", c->label);
    uruk_step_retry(c->step, c->token, msg);
    return;
  }
  uruk_gc_enter();
  Ctx* cx = ctx_new(1 << 16, 1 << 13);
  /* the frozen input, thawed in this context */
  Cell argcell = uruk_str(c->args ? c->args : "null");
  UF_PROTECT((void**)(void*)&argcell.i);
  UrukJsonArg ja;
  ja.cx = cx;
  ja.in = argcell;
  ja.out = uf_mki(0);
  if (!uf_try_host(cx, uruk_parse_cb, &ja)) {
    char msg[512];
    snprintf(msg, sizeof(msg), "the frozen input is not valid JSON: %s", uf_die_last());
    UF_UNPROTECT();
    uruk_step_retry(c->step, c->token, msg);
    ctx_free(cx);
    uruk_gc_leave();
    return;
  }
  UF_UNPROTECT();
  uruk_work.frozen = ja.out;
  uruk_work.live = 1;
  UF_PROTECT((void**)(void*)&uruk_work.frozen.i);
  char schema_err[512];
  if (!uruk_validate_args(c->label, ja.out, schema_err, sizeof(schema_err))) {
    UF_UNPROTECT();
    uruk_work.live = 0;
    uruk_step_retry(c->step, c->token, schema_err);
    ctx_free(cx);
    uruk_gc_leave();
    return;
  }
  /* the argument vector: a list spreads over the label's parameters (the
     `apply` contract); a single value is one argument; null is none */
  int nargs = 0;
  {
    Dyn* d = uruk_as_list(ja.out);
    if (d) {
      for (uint64_t i = 0; i < d->len && nargs < 64; i++) {
        pushc(cx, d->data[i]);
        nargs++;
      }
    } else if (!(ja.out.tag == T_PTR && !ja.out.i)) {
      pushc(cx, ja.out);
      nargs = 1;
    }
  }
  Cell out = uf_mki(0);
  UfFn* f = (UfFn*)fn.i;
  long frame = nk_spawn_frame(f->addr);
  uruk_worker_req_begin(c, cx);
  int ok = uf_try_call(cx, fn, frame, nargs, &out);
  char* result_json = 0;
  char* error = 0;
  if (ok) {
    UF_PROTECT((void**)(void*)&out.i);
    char why[512];
    if (!uruk_validate_result(c->label, out, 0, why, sizeof(why))) {
      ok = 0;
      error = uruk_strdup(why);
    } else {
      result_json = uruk_json_text(cx, &out);
      if (!result_json) {
        ok = 0;
        error = uruk_fmt("the result cannot be encoded as JSON: %s", uf_die_last());
      }
    }
    UF_UNPROTECT();
  } else {
    error = uruk_strdup(uf_die_last());
    if (!error[0]) {
      free(error);
      error = uruk_strdup("the worker died without a message");
    }
  }
  UF_UNPROTECT();
  uruk_work.live = 0;
  /* a cancellation that arrived while the attempt ran: its result is
     discarded and the job lands cancelled — including when the attempt
     failed, otherwise a cancelled job could be retried to completion. */
  int cancelled = 0;
  UrukJobInfo ji;
  if (uruk_job_info(c->job, &ji)) {
    cancelled = ji.cancel_requested && ji.state == UJ_RUNNING;
    uruk_job_info_free(&ji);
  }
  uruk_worker_req_end(c, cx, ok, error, cancelled, result_json);
  free(result_json);
  free(error);
  ctx_free(cx);
  uruk_gc_leave();
}

/* Execute one synchronous apply call in this worker's own collector region.
   The caller and worker share only strings; no GC cell crosses the queue. */
static void uruk_run_sync(UrukSyncCall* c) {
  int ok = 0, arg_protected = 0, work_protected = 0, out_protected = 0;
  char* result = 0, *error = 0;
  Cell fn = uf_mki(0), argcell = uf_mki(0), out = uf_mki(0);
  Ctx* cx = 0;
  int root_base = 0;
  if (!uruk_label_by_name(c->label, c->arity, &fn)) {
    error = uruk_fmt("apply: the label '%s' cannot be found in this process", c->label);
    goto finish;
  }
  uruk_gc_enter();
  cx = ctx_new(1 << 16, 1 << 13);
  root_base = uf_tr_depth();
  argcell = uruk_str(c->args_json ? c->args_json : "null");
  UF_PROTECT((void**)(void*)&argcell.i); arg_protected = 1;
  UrukJsonArg ja;
  ja.cx = cx; ja.in = argcell; ja.out = uf_mki(0);
  if (!uf_try_host(cx, uruk_parse_cb, &ja)) {
    error = uruk_fmt("apply: the argument vector is not valid JSON: %s", uf_die_last());
    goto finish;
  }
  uruk_work.frozen = ja.out; uruk_work.live = 1;
  UF_PROTECT((void**)(void*)&uruk_work.frozen.i); work_protected = 1;
  char why[512];
  if (!uruk_validate_args(c->label, ja.out, why, sizeof(why))) {
    error = uruk_strdup(why);
    goto finish;
  }
  int nargs = 0;
  Dyn* list = uruk_as_list(ja.out);
  if (list) {
    for (uint64_t i = 0; i < list->len && nargs < 64; i++) { pushc(cx, list->data[i]); nargs++; }
  } else if (!(ja.out.tag == T_PTR && !ja.out.i)) {
    pushc(cx, ja.out); nargs = 1;
  }
  UfFn* f = (UfFn*)fn.i;
  if (!uf_try_call(cx, fn, nk_spawn_frame(f->addr), nargs, &out)) {
    error = uruk_strdup(uf_die_last());
    goto finish;
  }
  UF_PROTECT((void**)(void*)&out.i); out_protected = 1;
  if (!uruk_validate_result(c->label, out, 0, why, sizeof(why))) error = uruk_strdup(why);
  else {
    result = uruk_json_text(cx, &out);
    if (!result) error = uruk_fmt("apply: the result cannot be encoded as JSON: %s", uf_die_last());
    else ok = 1;
  }
finish:
  if (out_protected) UF_UNPROTECT();
  if (work_protected) { uruk_work.live = 0; UF_UNPROTECT(); }
  if (arg_protected) UF_UNPROTECT();
  if (cx) { uf_tr_unwind(root_base); ctx_free(cx); uruk_gc_leave(); }
  if (!ok && (!error || !*error)) { free(error); error = uruk_strdup("apply: the worker died without a message"); }
  c->result_json = result; c->error = error;
  if (uruk_supervisor_child && uruk_supervisor_worker) uruk_sup_worker_result(ok, result, error, 0);
  else uruk_sync_signal(c);
}

static void* uruk_pool_worker(void* arg) {
  UrukPool* p = (UrukPool*)arg;
  for (;;) {
    if (uruk_shutdown) return 0;
    UrukSyncCall* sync = uruk_pool_take_sync(p);
    if (sync) {
      if (uruk_sup_enabled()) {
        UrukClaimed c;
        memset(&c, 0, sizeof(c));
        c.sync = sync; c.label = sync->label; c.arity = sync->arity;
        snprintf(c.task, sizeof(c.task), "apply");
        snprintf(c.token, sizeof(c.token), "sync");
        uruk_supervised_claim(&c);
      } else uruk_run_sync(sync);
      continue;
    }
    UrukClaimed c;
    if (!uruk_job_claim(p->name, &c)) {
      /* nothing ready: wait for a transition, or look again in 100ms */
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_nsec += 100 * 1000000;
      if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
      }
      URUK_TX_LOCK();
      pthread_cond_timedwait(&uruk_jobs_cv, &uruk_db_mu, &ts);
      URUK_TX_UNLOCK();
      continue;
    }
    c.trusted = uruk_pool_trusted(p->name);
    if (uruk_sup_enabled() && !c.trusted) uruk_supervised_claim(&c);
    else uruk_run_claimed(&c);
    uruk_claim_free(&c);
  }
  return 0;
}

/* ================= the scheduler: `every` and the lease reaper ======== */
/* requeue or fail every step whose lease expired — the holder is gone or
   hung, and there is no token to check anyone against */
static void uruk_reap_one(long long step, long long job, long long attempts, long long now) {
  char msg[256];
  int again = attempts < uruk_attempts_max();
  snprintf(msg, sizeof(msg), again ? "the lease expired while the attempt ran (attempt %lld)" : "the lease expired after %lld attempt(s)", attempts);
  URUK_TX_LOCK();
  URUK_TX_BEGIN();
  sqlite3_stmt* sp = 0;
  sqlite3_stmt* jp = 0;
  sqlite3_stmt* ev = 0;
  if (sqlite3_prepare_v2(uruk_db, "UPDATE steps SET state=?1, lease_token=NULL, lease_until=0, error=?2, updated_at=?3 WHERE id=?4", -1, &sp, 0) == SQLITE_OK) {
    sqlite3_bind_text(sp, 1, again ? "queued" : "failed", -1, SQLITE_STATIC);
    sqlite3_bind_text(sp, 2, msg, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(sp, 3, now);
    sqlite3_bind_int64(sp, 4, step);
    sqlite3_step(sp);
  }
  if (sqlite3_prepare_v2(uruk_db, "UPDATE jobs SET state=?1, error=?2, updated_at=?3 WHERE id=?4", -1, &jp, 0) == SQLITE_OK) {
    sqlite3_bind_text(jp, 1, again ? "queued" : "failed", -1, SQLITE_STATIC);
    sqlite3_bind_text(jp, 2, msg, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(jp, 3, now);
    sqlite3_bind_int64(jp, 4, job);
    sqlite3_step(jp);
  }
  if (sqlite3_prepare_v2(uruk_db, "INSERT INTO events(job_id,at,kind,detail) VALUES(?,?,?,?)", -1, &ev, 0) == SQLITE_OK) {
    sqlite3_bind_int64(ev, 1, job);
    sqlite3_bind_int64(ev, 2, now);
    sqlite3_bind_text(ev, 3, again ? "lease-expired" : "failed", -1, SQLITE_STATIC);
    char detail[640];
    snprintf(detail, sizeof(detail), "{\"step\":%lld,\"attempt\":%lld,\"error\":%s}", step, attempts, uruk_json_qw(msg));
    sqlite3_bind_text(ev, 4, detail, -1, SQLITE_TRANSIENT);
    sqlite3_step(ev);
  }
  URUK_TX_COMMIT();
  sqlite3_finalize(sp);
  sqlite3_finalize(jp);
  sqlite3_finalize(ev);
  uruk_jobs_wake_locked();
  URUK_TX_UNLOCK();
}

static int uruk_schedule_backlogged(const char* label, const char* pool) {
  int backlog = 0;
  URUK_TX_LOCK();
  sqlite3_stmt* q = 0;
  if (sqlite3_prepare_v2(uruk_db,
        "SELECT COUNT(*) FROM jobs WHERE label=?1 AND pool=?2 AND state IN ('queued','running')",
        -1, &q, 0) == SQLITE_OK) {
    sqlite3_bind_text(q, 1, label, -1, SQLITE_STATIC);
    sqlite3_bind_text(q, 2, pool, -1, SQLITE_STATIC);
    if (sqlite3_step(q) == SQLITE_ROW) backlog = sqlite3_column_int(q, 0) >= 32;
  }
  sqlite3_finalize(q);
  URUK_TX_UNLOCK();
  return backlog;
}

static void uruk_prune_ledger(void) {
  long retention = uruk_env_long("URUK_JOB_RETENTION_MS", 0);
  if (retention <= 0) return;
  long long cutoff = uruk_now_ms() - retention;
  URUK_TX_LOCK();
  if (sqlite3_exec(uruk_db, "BEGIN IMMEDIATE", 0, 0, 0) != SQLITE_OK) {
    URUK_TX_UNLOCK();
    return;
  }
  const char* old = "updated_at<? AND state IN ('done','failed','cancelled')";
  const char* tables[] = { "events", "steps", "jobs" };
  int ok = 1;
  for (int k = 0; k < 3; k++) {
    char sql[512];
    if (k < 2)
      snprintf(sql, sizeof sql, "DELETE FROM %s WHERE job_id IN (SELECT id FROM jobs WHERE %s)", tables[k], old);
    else
      snprintf(sql, sizeof sql, "DELETE FROM jobs WHERE %s", old);
    sqlite3_stmt* q = 0;
    if (sqlite3_prepare_v2(uruk_db, sql, -1, &q, 0) != SQLITE_OK ||
        sqlite3_bind_int64(q, 1, cutoff) != SQLITE_OK || sqlite3_step(q) != SQLITE_DONE) {
      ok = 0;
    }
    sqlite3_finalize(q);
    if (!ok) break;
  }
  if (!ok || sqlite3_exec(uruk_db, "COMMIT", 0, 0, 0) != SQLITE_OK)
    sqlite3_exec(uruk_db, "ROLLBACK", 0, 0, 0);
  URUK_TX_UNLOCK();
}
static void* uruk_sched_loop(void* arg) {
  (void)arg;
  while (!uruk_shutdown) {
    uruk_prune_ledger();
    long long now = uruk_now_ms();
    /* 1. fire the schedules that are due: one job per intended firing
          time (the key names it), the next firing committed with the job */
    for (;;) {
      char label[160], pool[64], idem[33];
      long long fire = 0, interval = 0;
      int arity = 0, due = 0;
      URUK_TX_LOCK();
      sqlite3_stmt* q = 0;
      if (sqlite3_prepare_v2(uruk_db, "SELECT label,pool,arity,interval_ms,next_fire FROM schedules WHERE next_fire<=? ORDER BY next_fire LIMIT 1", -1, &q, 0) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, now);
        if (sqlite3_step(q) == SQLITE_ROW) {
          snprintf(label, sizeof(label), "%s", (const char*)sqlite3_column_text(q, 0));
          snprintf(pool, sizeof(pool), "%s", (const char*)sqlite3_column_text(q, 1));
          arity = sqlite3_column_int(q, 2);
          interval = sqlite3_column_int64(q, 3);
          fire = sqlite3_column_int64(q, 4);
          due = 1;
        }
      }
      sqlite3_finalize(q);
      URUK_TX_UNLOCK();
      if (!due) break;
      /* the key of the intended firing time: a restart that refires the
         same slot lands on the same job */
      {
        unsigned long long h = 1469598103934665603ULL;
        uruk_fnv("urk-every", &h);
        uruk_fnv(label, &h);
        uruk_fnv(pool, &h);
        char t[32];
        snprintf(t, sizeof(t), "%lld", fire);
        uruk_fnv(t, &h);
        uruk_idem_hex(h, idem);
      }
      const char* lname = uruk_name_intern(label);
      char err[256] = "";
      int skip = uruk_schedule_backlogged(label, pool);
      long long id = skip ? 0 : uruk_job_submit_ex(lname ? lname : label, arity, pool, "null", 0, "", idem, err, sizeof(err), 1);
      /* advance the schedule whatever happened (a failing ledger must not
         spin): missed firings are skipped, the next is in the future */
      long long next = fire + interval;
      if (next <= now) next = now + interval;
      URUK_TX_LOCK();
      sqlite3_stmt* up = 0;
      if (sqlite3_prepare_v2(uruk_db, "UPDATE schedules SET next_fire=? WHERE label=? AND pool=?", -1, &up, 0) == SQLITE_OK) {
        sqlite3_bind_int64(up, 1, next);
        sqlite3_bind_text(up, 2, label, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(up, 3, pool, -1, SQLITE_TRANSIENT);
        sqlite3_step(up);
      }
      sqlite3_finalize(up);
      URUK_TX_UNLOCK();
      if (!skip && !id) uruk_log("jobs: the schedule %s/%s could not fire: %s", label, pool, err);
    }
    /* 2. reap expired leases */
    for (;;) {
      long long step = 0, job = 0, attempts = 0;
      URUK_TX_LOCK();
      sqlite3_stmt* q = 0;
      if (sqlite3_prepare_v2(uruk_db, "SELECT id,job_id,attempts FROM steps WHERE state='running' AND lease_until>0 AND lease_until<? ORDER BY id LIMIT 1", -1, &q, 0) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, now);
        if (sqlite3_step(q) == SQLITE_ROW) {
          step = sqlite3_column_int64(q, 0);
          job = sqlite3_column_int64(q, 1);
          attempts = sqlite3_column_int64(q, 2);
        }
      }
      sqlite3_finalize(q);
      URUK_TX_UNLOCK();
      if (!step) break;
      uruk_reap_one(step, job, attempts, uruk_now_ms());
    }
    struct timespec ts = { 0, 200 * 1000000 };
    nanosleep(&ts, 0);
  }
  return 0;
}

/* ================= the ops ================= */
/* `on` — callable pool → target: bind the label to the named worker pool.
   The target is a value (a map carrying the callable and the pool); `job`
   takes it — or a bare label, for the default pool. */
static void op_uruk_on(Ctx* cx) {
  Cell poolc = pop(cx), callable = pop(cx);
  UF_PROTECT((void**)(void*)&poolc.i);
  if (!uruk_is_str(poolc)) {
    UF_UNPROTECT();
    uruk_fail("on: the pool name is a string, not %s", uruk_cell_name(poolc));
  }
  const char* pool = uruk_cstr(poolc);
  size_t pl = strlen(pool);
  int bad = !pl || pl > 32;
  for (const char* p = pool; *p && !bad; p++)
    if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '-')) bad = 1;
  if (bad) {
    UF_UNPROTECT();
    uruk_fail("on: the pool name is 1–32 characters of letters, digits, _ and -");
  }
  if (callable.tag != T_FN && !uruk_weave_value(callable)) {
    UF_UNPROTECT();
    uruk_fail("on: the callable is a label or saved Weave, not %s", uruk_cell_name(callable));
  }
  pushc(cx, uruk_target_new(callable, pool));
  UF_UNPROTECT();
}

/* the target of a `job` (or `every`): an `on` target, or a bare label
   (the default pool). Validates and answers the fn cell and its pool
   (read-only: the caller protects the target cell). */
static void uruk_job_target(Cell target, Cell* fn, const char** pool) {
  if (uruk_is_target(target, fn, pool)) return;
  if (target.tag == T_FN) {
    *fn = target;
    *pool = "default";
    return;
  }
  if (uruk_weave_value(target)) {
    *fn = target;
    *pool = "default";
    return;
  }
  uruk_fail("job: the target is an `on` target, a label, or a saved Weave, not %s", uruk_cell_name(target));
}

/* `apply` on an `on` target: execute the label synchronously in its named
   pool.  Other values retain the core list-function apply behavior. */
static void op_uruk_apply(Ctx* cx) {
  Cell target = pop(cx), args = pop(cx);
  UF_PROTECT((void**)(void*)&target.i);
  UF_PROTECT((void**)(void*)&args.i);
  Cell fn;
  const char* pool = 0;
  if (!uruk_is_target(target, &fn, &pool)) {
    pushc(cx, args); pushc(cx, target);
    UF_UNPROTECT(); UF_UNPROTECT();
    op_apply(cx);
    return;
  }
  if (fn.tag != T_FN) uruk_fail("apply: an `on` target must contain a label");
  UfFn* f = (UfFn*)fn.i;
  char* label = uruk_strdup(f->nm);
  int arity = f->ar;
  char* args_json = uruk_json_text(cx, &args);
  if (!args_json) uruk_fail("apply: the argument vector cannot be encoded as JSON: %s", uf_die_last());
  UrukSyncCall* call = (UrukSyncCall*)calloc(1, sizeof(*call));
  if (!call) { free(label); free(args_json); uruk_fail("apply: out of memory"); }
  call->label = label; call->arity = arity; call->args_json = args_json;
  pthread_cond_init(&call->cv, 0);
  if (uruk_supervisor_child) {
    if (uruk_supervisor_worker) uruk_fail("apply: a worker step cannot make a nested apply");
    uruk_sup_require_channel(URUK_SUP_OP_JOB, "apply");
    size_t result_cap = 1024 * 1024 + 1;
    char* result = (char*)malloc(result_cap);
    if (!result) uruk_fail("apply: out of memory");
    char error[4096] = "";
    if (uruk_sup_apply_request(pool, label, args_json, arity) != 0) {
      free(result);
      uruk_fail("apply: the supervisor channel is unavailable or too small");
    }
    int apply_status = uruk_sup_apply_wait(result, result_cap, error, sizeof(error));
    if (apply_status) call->error = uruk_strdup(error[0] ? error : "apply: the parent apply failed");
    else call->result_json = uruk_strdup(result);
    free(result);
  } else {
    UrukPool* p = uruk_pool_get(pool, (int)uruk_env_long("URUK_POOL_WORKERS", 2));
    if (!p) { free(label); free(args_json); uruk_fail("apply: pool '%s' is unavailable", pool); }
    call->pool = p;
    uruk_pool_queue_sync(p, call);
    long long deadline = uruk_now_ms() + uruk_wait_ms();
    struct timespec ts;
    ts.tv_sec = (time_t)(deadline / 1000);
    ts.tv_nsec = (long)((deadline % 1000) * 1000000);
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    pthread_mutex_lock(&p->sync_mu);
    while (!call->done) {
      int rc = pthread_cond_timedwait(&call->cv, &p->sync_mu, &ts);
      if (rc == ETIMEDOUT && !call->done) {
        call->abandoned = 1;
        pthread_mutex_unlock(&p->sync_mu);
        uruk_fail("apply: the call in pool '%s' exceeded URUK_JOB_WAIT_MS", pool);
      }
    }
    pthread_mutex_unlock(&p->sync_mu);
  }
  if (call->error) {
    char message[512];
    snprintf(message, sizeof(message), "%s", call->error);
    uruk_sync_free(call);
    uruk_fail("apply: %s", message);
  }
  if (!call->result_json) { uruk_sync_free(call); uruk_fail("apply: the worker returned no result"); }
  Cell text = uruk_str(call->result_json);
  UF_PROTECT((void**)(void*)&text.i);
  UrukJsonArg ja;
  ja.cx = cx; ja.in = text; ja.out = uf_mki(0);
  int ok = uf_try_host(cx, uruk_parse_cb, &ja);
  if (!ok) {
    char message[512];
    snprintf(message, sizeof(message), "%s", uf_die_last());
    UF_UNPROTECT();
    uruk_sync_free(call);
    uruk_fail("apply: the result cannot be decoded: %s", message);
  }
  UF_UNPROTECT();
  pushc(cx, ja.out);
  uruk_sync_free(call);
  UF_UNPROTECT(); UF_UNPROTECT();
}

/* `job` — args target → ticket: submit the durable run. Outside an action
   the job is in the ledger before the op answers ("before replying, the
   host commits … the input values"); inside one it is staged with the
   writes and inserted when the action commits — a rollback discards
   both. The ticket is a map naming the job (0 while provisional). */
static void op_uruk_job(Ctx* cx) {
  if (uruk_supervisor_worker) uruk_fail("job: a worker step cannot submit a nested job");
  uruk_sup_require_channel(URUK_SUP_OP_JOB, "job");
  UrukReq* r = uruk_req;
  char scope[16384];
  uruk_req_scope_into(r, scope, sizeof scope);
  Cell target = pop(cx), args = pop(cx);
  UF_PROTECT((void**)(void*)&args.i);
  UF_PROTECT((void**)(void*)&target.i);
  Cell fn;
  const char* pool;
  uruk_job_target(target, &fn, &pool);
  if (fn.tag != T_FN) {
    char *args_json = uruk_json_text(cx, &args);
    if (!args_json) {
      UF_UNPROTECT();
      UF_UNPROTECT();
      uruk_fail("job: the frozen input cannot be encoded as JSON: %s", uf_die_last());
    }
    char why[256] = "";
    void* plan = uruk_weave_plan_build(fn, why, sizeof(why));
    if (!plan) {
      free(args_json);
      UF_UNPROTECT();
      UF_UNPROTECT();
      uruk_fail("job: %s", why);
    }
    long long uid = r ? r->uid : 0;
    if (uruk_supervisor_child) {
      char idem[33];
      uruk_weave_idem(plan, pool, args_json, uid, r, idem);
      long long existing = uruk_job_find_idem(idem);
      if (existing) {
        free(args_json);
        uruk_weave_plan_free(plan);
        UF_UNPROTECT();
        UF_UNPROTECT();
        pushc(cx, uruk_ticket_new(existing));
        return;
      }
    }
    if ((r && r->in_action) || uruk_supervisor_child) {
      if (r->nsubs == URUK_REQ_SUBS) {
        free(args_json);
        uruk_weave_plan_free(plan);
        UF_UNPROTECT();
        UF_UNPROTECT();
        uruk_fail("job: too many submissions in one action (%d)", URUK_REQ_SUBS);
      }
      UrukJobSub* s = &r->subs[r->nsubs++];
      s->label = uruk_strdup("weave");
      s->pool = uruk_strdup(pool);
      s->args = args_json;
      s->scope = uruk_strdup(scope);
      s->arity = 0;
      s->idem[0] = 0;
      s->weave = plan;
      UF_UNPROTECT();
      UF_UNPROTECT();
      pushc(cx, uruk_ticket_new(0));
      return;
    }
    if (!uruk_jobs_need()) {
      free(args_json);
      uruk_weave_plan_free(plan);
      UF_UNPROTECT();
      UF_UNPROTECT();
      uruk_fail("job: the jobs ledger is unavailable (see the log)");
    }
    char submit_error[256] = "";
    long long id = uruk_weave_job_submit(plan, pool, args_json, uid, scope, r, submit_error, sizeof(submit_error));
    free(args_json);
    uruk_weave_plan_free(plan);
    UF_UNPROTECT();
    UF_UNPROTECT();
    if (!id) uruk_fail("job: %s", submit_error);
    pushc(cx, uruk_ticket_new(id));
    return;
  }
  UfFn* f = (UfFn*)fn.i;
  char submit_schema_err[512];
  if (!uruk_validate_args(f->nm, args, submit_schema_err, sizeof(submit_schema_err))) {
    UF_UNPROTECT();
    UF_UNPROTECT();
    uruk_fail("job: %s", submit_schema_err);
  }
  if (strlen(f->nm) > 156) {
    UF_UNPROTECT();
    UF_UNPROTECT();
    uruk_fail("job: the label name is too long to record");
  }
  /* the frozen input as text (host memory: it is staged and stored) */
  char* args_json = uruk_json_text(cx, &args);
  if (!args_json) {
    UF_UNPROTECT();
    UF_UNPROTECT();
    uruk_fail("job: the frozen input cannot be encoded as JSON: %s", uf_die_last());
  }
  long long uid = r ? r->uid : 0;
  char idem[33];
  uruk_job_idem(f->nm, pool, args_json, uid, r, idem);
  if (uruk_supervisor_child) {
    long long existing = uruk_job_find_idem(idem);
    if (existing) {
      free(args_json);
      UF_UNPROTECT();
      UF_UNPROTECT();
      pushc(cx, uruk_ticket_new(existing));
      return;
    }
  }
  if ((r && r->in_action) || uruk_supervisor_child) {
    if (r->nsubs == URUK_REQ_SUBS) {
      free(args_json);
      UF_UNPROTECT();
      UF_UNPROTECT();
      uruk_fail("job: too many submissions in one action (%d)", URUK_REQ_SUBS);
    }
    UrukJobSub* s = &r->subs[r->nsubs++];
    s->label = uruk_strdup(f->nm);
    s->pool = uruk_strdup(pool);
    s->args = args_json;
    s->scope = uruk_strdup(scope);
    s->arity = f->ar;
    s->weave = 0;
    snprintf(s->idem, sizeof(s->idem), "%s", idem);
    UF_UNPROTECT();
    UF_UNPROTECT();
    pushc(cx, uruk_ticket_new(0)); /* provisional until commit */
    return;
  }
  if (!uruk_jobs_need()) {
    free(args_json);
    UF_UNPROTECT();
    UF_UNPROTECT();
    uruk_fail("job: the jobs ledger is unavailable (see the log)");
  }
  char err[256] = "";
  long long id = uruk_job_submit(f->nm, f->ar, pool, args_json, uid, scope, idem, err, sizeof(err));
  free(args_json);
  UF_UNPROTECT();
  UF_UNPROTECT();
  if (!id) uruk_fail("job: %s", err);
  pushc(cx, uruk_ticket_new(id));
}

/* `input` — → value: the frozen argument the job was submitted with, for
   a worker step (a label that declares no parameter bind, like a weave's
   source task, reads its input this way). */
static void op_uruk_input(Ctx* cx) {
  if (!uruk_work.live) uruk_fail("input: only inside a worker step");
  pushc(cx, uruk_work.frozen);
}

/* `every` — target interval → : register recurring work under a service
   identity (uid 0). The schedule is durable: a restart keeps the next
   firing, and each intended firing time is its own job (its key). */
static void op_uruk_every(Ctx* cx) {
  if (uruk_serving) uruk_fail("every: register recurring work before `ret serve`");
  Cell intervalc = pop(cx), target = pop(cx);
  UF_PROTECT((void**)(void*)&intervalc.i);
  UF_PROTECT((void**)(void*)&target.i);
  Cell fn;
  const char* pool;
  uruk_job_target(target, &fn, &pool);
  if (fn.tag != T_FN) {
    UF_UNPROTECT();
    UF_UNPROTECT();
    uruk_fail("every: a timer requires a zero-argument label, not a saved Weave");
  }
  UfFn* f = (UfFn*)fn.i;
  if (f->ar != 0) {
    UF_UNPROTECT();
    UF_UNPROTECT();
    uruk_fail("every: '%s' declares %d parameter(s) — a timer starts a zero-argument label", f->nm, f->ar);
  }
  if (!uruk_is_str(intervalc)) {
    UF_UNPROTECT();
    UF_UNPROTECT();
    uruk_fail("every: the interval is a string like \"15m\", not %s", uruk_cell_name(intervalc));
  }
  long long ms = uruk_interval_ms(uruk_cstr(intervalc));
  UF_UNPROTECT();
  UF_UNPROTECT();
  if (!uruk_jobs_need()) uruk_fail("every: the jobs ledger is unavailable (see the log)");
  long long now = uruk_now_ms();
  char why[256] = "";
  URUK_TX_LOCK();
  sqlite3_stmt* q = 0;
  if (sqlite3_prepare_v2(uruk_db,
                         "INSERT INTO schedules(name,label,pool,arity,interval_ms,next_fire,created_at) VALUES(?,?,?,?,?,?,?) "
                         "ON CONFLICT(name) DO UPDATE SET interval_ms=excluded.interval_ms, arity=excluded.arity",
                         -1, &q, 0) != SQLITE_OK) {
    snprintf(why, sizeof(why), "%s", sqlite3_errmsg(uruk_db));
    URUK_TX_UNLOCK();
    uruk_fail("every: %s", why);
  }
  char name[224];
  snprintf(name, sizeof(name), "%s:%s", f->nm, pool);
  sqlite3_bind_text(q, 1, name, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(q, 2, f->nm, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(q, 3, pool, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(q, 4, f->ar);
  sqlite3_bind_int64(q, 5, ms);
  sqlite3_bind_int64(q, 6, now + ms);
  sqlite3_bind_int64(q, 7, now);
  int ok = sqlite3_step(q) == SQLITE_DONE;
  if (!ok) snprintf(why, sizeof(why), "%s", sqlite3_errmsg(uruk_db));
  sqlite3_finalize(q);
  URUK_TX_UNLOCK();
  if (!ok) uruk_fail("every: the schedule could not be registered: %s", why);
}

/* the ticket of a ticket-taking op: {__uruk_job: id} */
static long long uruk_ticket_of(Cell c, const char* op) {
  UF_PROTECT((void**)(void*)&c.i);
  long long id = 0;
  int is = uruk_is_ticket(c, &id);
  UF_UNPROTECT();
  if (!is) uruk_fail("%s: the value is not a job ticket (the map `job` answers)", op);
  return id;
}
/* `status` — ticket → str: queued, running, done, failed or cancelled. A
   provisional ticket (staged in an uncommitted action) answers queued. */
static void op_uruk_status(Ctx* cx) {
  Cell t = pop(cx);
  long long id = uruk_ticket_of(t, "status");
  if (!id) {
    pushc(cx, uruk_str("queued"));
    return;
  }
  if (!uruk_jobs_need()) uruk_fail("status: the jobs ledger is unavailable");
  uruk_ticket_require_owner(id, "status");
  UrukJobInfo ji;
  if (!uruk_job_info(id, &ji)) uruk_fail("status: no job %lld in the ledger", id);
  pushc(cx, uruk_str(UJ_NAME[ji.state]));
  uruk_job_info_free(&ji);
}
static int uruk_job_result_label(long long id, char* out, size_t outn, int* fanout) {
  sqlite3_stmt* q = 0;
  *fanout = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT label,multi,kind FROM jobs WHERE id=?", -1, &q, 0) != SQLITE_OK) return 0;
  sqlite3_bind_int64(q, 1, id);
  if (sqlite3_step(q) != SQLITE_ROW) { sqlite3_finalize(q); return 0; }
  const char* label = (const char*)sqlite3_column_text(q, 0);
  int multi = sqlite3_column_int(q, 1);
  int kind = sqlite3_column_int(q, 2);
  if (multi) { sqlite3_finalize(q); return 0; }
  if (!kind) {
    snprintf(out, outn, "%s", label ? label : "");
    sqlite3_finalize(q);
    return out[0] != 0;
  }
  sqlite3_finalize(q); q = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT label,fanout FROM steps WHERE job_id=? AND terminal=1 ORDER BY seq LIMIT 1", -1, &q, 0) != SQLITE_OK) return 0;
  sqlite3_bind_int64(q, 1, id);
  if (sqlite3_step(q) != SQLITE_ROW) { sqlite3_finalize(q); return 0; }
  snprintf(out, outn, "%s", (const char*)sqlite3_column_text(q, 0) ?: "");
  *fanout = sqlite3_column_int(q, 1);
  sqlite3_finalize(q);
  return out[0] != 0;
}

/* `result` — ticket → value: wait (bounded, URUK_JOB_WAIT_MS) for the
   job's result; a failed or cancelled job dies contained, carrying the
   job's message. */
static void op_uruk_result(Ctx* cx) {
  Cell t = pop(cx);
  long long id = uruk_ticket_of(t, "result");
  if (!id) uruk_fail("result: the ticket is provisional — its action has not committed");
  if (!uruk_jobs_need()) uruk_fail("result: the jobs ledger is unavailable");
  uruk_ticket_require_owner(id, "result");
  long long deadline = uruk_now_ms() + uruk_wait_ms();
  for (;;) {
    UrukJobInfo ji;
    if (!uruk_job_info(id, &ji)) uruk_fail("result: no job %lld in the ledger", id);
    if (ji.state == UJ_DONE) {
      UrukJsonArg ja;
      ja.cx = cx;
      Cell text = uruk_str(ji.result ? ji.result : "null");
      UF_PROTECT((void**)(void*)&text.i);
      ja.in = text;
      ja.out = uf_mki(0);
      int ok = uf_try_host(cx, uruk_parse_cb, &ja);
      UF_UNPROTECT();
      uruk_job_info_free(&ji);
      if (!ok) uruk_fail("result: the job's result cannot be decoded: %s", uf_die_last());
      char label[160], why[512];
      int result_fanout = 0;
      if (uruk_job_result_label(id, label, sizeof(label), &result_fanout) &&
          !uruk_validate_result(label, ja.out, result_fanout, why, sizeof(why)))
        uruk_fail("result: %s", why);
      pushc(cx, ja.out);
      return;
    }
    if (ji.state == UJ_FAILED) {
      char msg[512];
      snprintf(msg, sizeof(msg), "job %lld failed: %s", id, ji.error ? ji.error : "(no message)");
      uruk_job_info_free(&ji);
      uruk_fail("%s", msg);
    }
    if (ji.state == UJ_CANCELLED) {
      uruk_job_info_free(&ji);
      uruk_fail("result: job %lld was cancelled", id);
    }
    uruk_job_info_free(&ji);
    long long left = deadline - uruk_now_ms();
    if (left <= 0) uruk_fail("result: job %lld is still running after %ldms (URUK_JOB_WAIT_MS)", id, uruk_wait_ms());
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    long ms = left < 50 ? left : 50;
    ts.tv_nsec += ms * 1000000;
    if (ts.tv_nsec >= 1000000000) {
      ts.tv_sec++;
      ts.tv_nsec -= 1000000000;
    }
    if (uruk_supervisor_child) {
      /* The parent and child have different condition-variable addresses.
         Poll the inherited ledger connection instead of sleeping on a private
         copy of the parent's broadcast. */
      struct timespec pause = { 0, 10000000 };
      nanosleep(&pause, 0);
    } else {
      URUK_TX_LOCK();
      pthread_cond_timedwait(&uruk_jobs_cv, &uruk_db_mu, &ts);
      URUK_TX_UNLOCK();
    }
  }
}
/* `events` — ticket → list: the job's event history, oldest first, each
   {id at job event detail} */
static void op_uruk_events(Ctx* cx) {
  Cell t = pop(cx);
  long long id = uruk_ticket_of(t, "events");
  if (!id) uruk_fail("events: the ticket is provisional — its action has not committed");
  if (!uruk_jobs_need()) uruk_fail("events: the jobs ledger is unavailable");
  uruk_ticket_require_owner(id, "events");
  Dyn* d = uf_dyn_new(16);
  Cell lc = uf_mkp(d);
  UF_PROTECT((void**)(void*)&lc.i);
  int bad = 0;
  char why[256] = "";
  URUK_TX_LOCK();
  sqlite3_stmt* q = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT id,at,kind,detail FROM events WHERE job_id=? ORDER BY id", -1, &q, 0) != SQLITE_OK) {
    bad = 1;
    snprintf(why, sizeof(why), "%s", sqlite3_errmsg(uruk_db));
  } else {
    sqlite3_bind_int64(q, 1, id);
    while (sqlite3_step(q) == SQLITE_ROW) {
      Map* m = uf_map_new();
      Cell mc = uf_mkp(m);
      UF_PROTECT((void**)(void*)&mc.i);
      map_put(m, uruk_str("id"), uruk_int(sqlite3_column_int64(q, 0)));
      map_put(m, uruk_str("at"), uruk_int(sqlite3_column_int64(q, 1)));
      map_put(m, uruk_str("job"), uruk_int(id));
      {
        char kind[64];
        snprintf(kind, sizeof(kind), "%s", (const char*)sqlite3_column_text(q, 2));
        map_put(m, uruk_str("event"), uruk_str(kind));
      }
      {
        const char* detail = (const char*)sqlite3_column_text(q, 3);
        if (detail && *detail) {
          /* the detail is stored as JSON: parse it into the map (a plain
             string when it is not one) */
          UrukJsonArg ja;
          ja.cx = cx;
          Cell text = uruk_str(detail);
          UF_PROTECT((void**)(void*)&text.i);
          ja.in = text;
          ja.out = uf_mki(0);
          int ok = uf_try_host(cx, uruk_parse_cb, &ja);
          UF_UNPROTECT();
          if (ok) map_put(m, uruk_str("detail"), ja.out);
          else map_put(m, uruk_str("detail"), text);
        }
      }
      UF_UNPROTECT();
      uf_dyn_push(&d, mc);
    }
  }
  sqlite3_finalize(q);
  URUK_TX_UNLOCK();
  UF_UNPROTECT();
  if (bad) uruk_fail("events: %s", why);
  pushc(cx, lc);
}
/* `cancel` — ticket → str: request cancellation. Answers the job's state
   after the request (cancelled, or running while it stops after its
   current attempt). */
static void op_uruk_cancel(Ctx* cx) {
  UrukReq* r = uruk_req;
  Cell t = pop(cx);
  long long id = uruk_ticket_of(t, "cancel");
  if (!id) uruk_fail("cancel: the ticket is provisional — its action has not committed");
  if (!uruk_jobs_need()) uruk_fail("cancel: the jobs ledger is unavailable");
  char err[256] = "";
  int state = uruk_job_cancel(id, r ? r->uid : -1, err, sizeof(err));
  if (state < 0) uruk_fail("cancel: %s", err);
  pushc(cx, uruk_str(UJ_NAME[state]));
}

/* ================= `show` of a ticket (page.c calls this) ============= */
/* Resolve a ticket for publication: a done job publishes its result (the
   JSON thawed in this request's context), a failed or cancelled one its
   error, and a queued or running one stays pending — the binding
   remembers the job so the stream can patch it when it lands. Answers 1
   when `v` was a ticket (the binding was filled), 0 when it was not. */
static int uruk_job_show_resolve(UrukReq* r, Ctx* cx, Cell v, UrukBinding* b) {
  long long id;
  UF_PROTECT((void**)(void*)&v.i);
  int is = uruk_is_ticket(v, &id);
  UF_UNPROTECT();
  if (!is) return 0;
  if (!id) { /* provisional (an action's staged submission): pending until commit */
    b->pending = 1;
    b->jobid = 0;
    return 1;
  }
  if (!uruk_jobs_need()) uruk_fail("show: the jobs ledger is unavailable");
  uruk_ticket_require_owner(id, "show");
  char scope[16384];
  uruk_req_scope_into(r, scope, sizeof scope);
  uruk_job_merge_scope(id, scope);
  UrukJobInfo ji;
  if (!uruk_job_info(id, &ji)) uruk_fail("show: no job %lld in the ledger", id);
  if (ji.state == UJ_DONE) {
    if (ji.multi) {
      uruk_job_info_free(&ji);
      uruk_fail("show: this Weave has several terminal tasks; select a result with `result` and `get` before `show` (an explicit projection is required)");
    }
    UrukJsonArg ja;
    ja.cx = cx;
    Cell text = uruk_str(ji.result ? ji.result : "null");
    UF_PROTECT((void**)(void*)&text.i);
    ja.in = text;
    ja.out = uf_mki(0);
    int ok = uf_try_host(cx, uruk_parse_cb, &ja);
    UF_UNPROTECT();
    uruk_job_info_free(&ji);
    if (!ok) uruk_fail("show: the job's result cannot be decoded: %s", uf_die_last());
    char label[160], why[512];
    int result_fanout = 0;
    if (uruk_job_result_label(id, label, sizeof(label), &result_fanout) &&
        !uruk_validate_result(label, ja.out, result_fanout, why, sizeof(why)))
      uruk_fail("show: %s", why);
    uruk_req_keep(r, ja.out);
    b->v = ja.out;
    b->pending = 0;
    b->jobid = id;
    return 1;
  }
  if (ji.state == UJ_FAILED || ji.state == UJ_CANCELLED) {
    char msg[512];
    snprintf(msg, sizeof(msg), "%s", ji.state == UJ_CANCELLED ? "cancelled" : (ji.error ? ji.error : "the job failed"));
    uruk_job_info_free(&ji);
    free(b->error);
    b->error = uruk_strdup(msg);
    b->pending = 0;
    b->jobid = id;
    return 1;
  }
  b->pending = 1;
  b->jobid = id;
  uruk_bound_set(id, b->name, scope);
  uruk_job_info_free(&ji);
  return 1;
}

/* ================= the staged submissions of an action =============== */
/* the action did not commit (or the request is over): the staged jobs go
   with it ("a rollback discards both") */
static void uruk_jobs_discard_req(UrukReq* r) {
  for (int i = 0; i < r->nsubs; i++) {
    free(r->subs[i].label);
    free(r->subs[i].pool);
    free(r->subs[i].args);
    free(r->subs[i].scope);
    uruk_weave_plan_free(r->subs[i].weave);
    r->subs[i].label = r->subs[i].pool = r->subs[i].args = r->subs[i].scope = 0;
    r->subs[i].weave = 0;
  }
  r->nsubs = 0;
}
/* Insert the jobs an action staged.  The caller may already own the outer
   SQLite transaction; the TX macros then participate in it instead of
   starting a nested transaction.  A failure is reported so the action's
   model writes can be rolled back with the jobs. */
static int uruk_jobs_commit_req(UrukReq* r) {
  if (!r->nsubs) return 0;
  if (!uruk_jobs_need()) {
    uruk_log("jobs: the action's %d submission(s) were dropped: no ledger", r->nsubs);
    uruk_jobs_discard_req(r);
    return -1;
  }
  int failed = 0;
  for (int i = 0; i < r->nsubs; i++) {
    UrukJobSub* s = &r->subs[i];
    char err[256] = "";
    long long id = s->weave
      ? uruk_weave_job_submit(s->weave, s->pool, s->args, r->uid, s->scope, r, err, sizeof(err))
      : uruk_job_submit(s->label, s->arity, s->pool, s->args, r->uid, s->scope, s->idem, err, sizeof(err));
    if (!id) {
      uruk_log("jobs: the action's submission of '%s' failed: %s", s->label, err);
      failed = 1;
    }
    free(s->label);
    free(s->pool);
    free(s->args);
    free(s->scope);
    uruk_weave_plan_free(s->weave);
    s->label = s->pool = s->args = s->scope = 0;
    s->weave = 0;
  }
  r->nsubs = 0;
  return failed ? -1 : 0;
}

/* ================= the host surface (page.c / http.c) ================ */
/* the job as JSON for /_uruk/jobs/<id>: its state, result, error, attempts
   and events. The caller frees the text. 0 with a status in `*code` and
   the reason in `*why` (the caller frees) when it is unknown or not the
   requester's. */
static char* uruk_job_json(long long id, long long uid, int* code, char** why) {
  *code = 0;
  *why = 0;
  if (!uruk_jobs_need()) {
    *code = 500;
    *why = uruk_strdup("the jobs ledger is unavailable");
    return 0;
  }
  UrukJobInfo ji;
  if (!uruk_job_info(id, &ji)) {
    *code = 404;
    *why = uruk_fmt("no job %lld", id);
    return 0;
  }
  long long owner = ji.uid;
  /* -1 is the explicit operator context installed by page.c.  No other
     negative or zero identity may bypass the owner check. */
  if (uid != -1 && (uid <= 0 || owner != uid)) {
    uruk_job_info_free(&ji);
    *code = 403;
    *why = uruk_fmt("job %lld is not yours", id);
    return 0;
  }
  UrukBuf b;
  memset(&b, 0, sizeof(b));
  uruk_buf_printf(&b, "{\"id\":%lld,\"contract\":1,\"state\":\"%s\",\"attempts\":%lld", id, UJ_NAME[ji.state], ji.attempts);
  if (ji.label) {
    char* q = uruk_json_quote(ji.label);
    uruk_buf_printf(&b, ",\"label\":%s", q);
    free(q);
  }
  if (ji.pool) {
    char* q = uruk_json_quote(ji.pool);
    uruk_buf_printf(&b, ",\"pool\":%s", q);
    free(q);
  }
  if (ji.state == UJ_DONE) uruk_buf_printf(&b, ",\"result\":%s", ji.result ? ji.result : "null");
  if (ji.error) {
    char* q = uruk_json_quote(ji.error);
    uruk_buf_printf(&b, ",\"error\":%s", q);
    free(q);
  }
  uruk_buf_puts(&b, ",\"events\":[");
  URUK_TX_LOCK();
  sqlite3_stmt* q = 0;
  int first = 1;
  if (sqlite3_prepare_v2(uruk_db, "SELECT id,at,kind,detail FROM events WHERE job_id=? ORDER BY id", -1, &q, 0) == SQLITE_OK) {
    sqlite3_bind_int64(q, 1, id);
    while (sqlite3_step(q) == SQLITE_ROW) {
      if (!first) uruk_buf_puts(&b, ",");
      first = 0;
      uruk_buf_printf(&b, "{\"id\":%lld,\"at\":%lld", sqlite3_column_int64(q, 0), sqlite3_column_int64(q, 1));
      {
        char* k = uruk_json_quote((const char*)sqlite3_column_text(q, 2));
        uruk_buf_printf(&b, ",\"event\":%s", k);
        free(k);
      }
      const char* detail = (const char*)sqlite3_column_text(q, 3);
      if (detail && *detail) uruk_buf_printf(&b, ",\"detail\":%s", detail);
      uruk_buf_puts(&b, "}");
    }
  }
  sqlite3_finalize(q);
  URUK_TX_UNLOCK();
  uruk_buf_puts(&b, "]}");
  uruk_job_info_free(&ji);
  return uruk_buf_take(&b);
}

/* cancel through the host endpoint (POST /_uruk/jobs/<id>/cancel): the
   same rule as the op — the job must be the requester's. Answers the new
   state name, or 0 with `*why` (the caller frees). */
static const char* uruk_job_cancel_http(long long id, long long uid, char** why) {
  if (!uruk_jobs_need()) {
    *why = uruk_strdup("the jobs ledger is unavailable");
    return 0;
  }
  char err[256] = "";
  int state = uruk_job_cancel(id, uid, err, sizeof(err));
  if (state < 0) {
    *why = uruk_strdup(err);
    return 0;
  }
  return UJ_NAME[state];
}

/* one SSE frame for the next event after `*cursor` belonging to a job of
   `uid` ("one event stream carries changes for all mounted components";
   here: every job of the principal — the frames name the job and, when a
   page showed it, the binding). The frame is appended to `b`; `*cursor`
   advances to the event's id — the replay cursor, durable with the
   events. 0 when there is nothing new. */
static int uruk_stream_next(long long uid, long long* cursor, const char* stream_scope, UrukBuf* b) {
  if (!uruk_db_ok) return 0;
  long long eid = 0, job = 0, at = 0;
  char kind[64] = "?";
  URUK_TX_LOCK();
  char scope[16384];
  scope[0] = 0;
  sqlite3_stmt* q = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT e.id,e.job_id,e.kind,e.at,j.scope FROM events e JOIN jobs j ON j.id=e.job_id WHERE e.id>?1 AND j.uid=?2 ORDER BY e.id LIMIT 1", -1, &q, 0) == SQLITE_OK) {
    sqlite3_bind_int64(q, 1, *cursor);
    sqlite3_bind_int64(q, 2, uid);
    if (sqlite3_step(q) == SQLITE_ROW) {
      eid = sqlite3_column_int64(q, 0);
      job = sqlite3_column_int64(q, 1);
      snprintf(kind, sizeof(kind), "%s", (const char*)sqlite3_column_text(q, 2));
      at = sqlite3_column_int64(q, 3);
      const char* text = (const char*)sqlite3_column_text(q, 4);
      if (text) snprintf(scope, sizeof scope, "%s", text);
    }
  }
  sqlite3_finalize(q);
  URUK_TX_UNLOCK();
  if (!eid) return 0;
  /* publication is a fresh authorization decision, not a property of the
     connection that happened to be open when the job was submitted.  The
     job's rows must also be inside the rows this stream's session has seen. */
  if (!uruk_scope_subset(stream_scope, scope)) return -1;
  if (!uruk_scope_authorized(uid, scope)) return -1;
  UrukJobInfo ji;
  int known = uruk_job_info(job, &ji);
  UrukBuf f;
  memset(&f, 0, sizeof(f));
  uruk_buf_printf(&f, "id: %lld\nevent: job\ndata: {\"id\":%lld,\"job\":%lld,\"at\":%lld", eid, eid, job, at);
  {
    char* k = uruk_json_quote(kind);
    uruk_buf_printf(&f, ",\"event\":%s", k);
    free(k);
  }
  if (known) {
    uruk_buf_printf(&f, ",\"status\":\"%s\"", UJ_NAME[ji.state]);
    char name[256];
    name[0] = 0;
    if (uruk_bound_get(job, name, sizeof name) && name[0]) {
      char* q = uruk_json_quote(name);
      uruk_buf_printf(&f, ",\"binding\":%s", q);
      free(q);
    }
    if (ji.state == UJ_DONE) uruk_buf_printf(&f, ",\"result\":%s", ji.result ? ji.result : "null");
    if (ji.state == UJ_FAILED && ji.error) {
      char* q = uruk_json_quote(ji.error);
      uruk_buf_printf(&f, ",\"error\":%s", q);
      free(q);
    }
    uruk_job_info_free(&ji);
  }
  uruk_buf_puts(&f, ",\"contract\":1}\n\n");
  char* frame = uruk_buf_take(&f);
  uruk_buf_puts(b, frame);
  free(frame);
  *cursor = eid;
  return 1;
}
/* wait for a job transition (or `ms`), so a stream wakes when there is
   something to send */
static void uruk_jobs_wait(long ms) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_nsec += ms * 1000000;
  if (ts.tv_nsec >= 1000000000) {
    ts.tv_sec++;
    ts.tv_nsec -= 1000000000;
  }
  URUK_TX_LOCK();
  pthread_cond_timedwait(&uruk_jobs_cv, &uruk_db_mu, &ts);
  URUK_TX_UNLOCK();
}

/* Registered read-only worker operations. Registration is startup-only;
   the function cells are static runtime objects and need no GC root. */
#define URUK_WORKERS 64
static struct { char* name; Cell fn; } uruk_workers[URUK_WORKERS];
static int uruk_nworkers;

static void op_uruk_worker(Ctx* cx) {
  Cell fn = pop(cx), name = pop(cx);
  if (!uruk_is_str(name) || fn.tag != T_FN) uruk_fail("worker: expected a name and a label");
  if (uruk_serving) uruk_fail("worker: register operations before `ret serve`");
  const char* nm = uruk_cstr(name);
  if (!*nm || strlen(nm) > 63) uruk_fail("worker: the operation name must be 1–63 characters");
  char* copy = uruk_strdup(nm);
  pthread_mutex_lock(&uruk_mu);
  for (int i = 0; i < uruk_nworkers; i++) {
    if (!strcmp(uruk_workers[i].name, nm)) {
      pthread_mutex_unlock(&uruk_mu);
      free(copy);
      uruk_fail("worker: '%s' is registered twice", nm);
    }
  }
  if (uruk_nworkers >= URUK_WORKERS) {
    pthread_mutex_unlock(&uruk_mu);
    free(copy);
    uruk_fail("worker: too many operations (%d)", URUK_WORKERS);
  }
  uruk_workers[uruk_nworkers].name = copy;
  uruk_workers[uruk_nworkers].fn = fn;
  uruk_nworkers++;
  pthread_mutex_unlock(&uruk_mu);
}

static void uruk_worker_read(Ctx* cx, Cell in, Cell opc) {
  char name[64];
  snprintf(name, sizeof(name), "%s", uruk_cstr(opc));
  Cell fn = uf_mki(0);
  pthread_mutex_lock(&uruk_mu);
  for (int i = 0; i < uruk_nworkers; i++) {
    if (!strcmp(uruk_workers[i].name, name)) { fn = uruk_workers[i].fn; break; }
  }
  pthread_mutex_unlock(&uruk_mu);
  if (fn.tag != T_FN) uruk_fail("'%s' is not a model field, and no worker operation of that name is registered", name);
  UF_PROTECT((void**)(void*)&in.i);
  UF_PROTECT((void**)(void*)&opc.i);
  const char* label = ((UfFn*)fn.i)->nm;
  char why[512];
  if (!uruk_validate_args(label, in, why, sizeof(why))) {
    UF_UNPROTECT();
    UF_UNPROTECT();
    uruk_fail("worker '%s': %s", name, why);
  }
  pushc(cx, in);
  Cell out = uf_mki(0);
  int ok = uf_try_call(cx, fn, nk_spawn_frame(((UfFn*)fn.i)->addr), 1, &out);
  UF_UNPROTECT();
  UF_UNPROTECT();
  if (!ok) uruk_fail("worker '%s' failed: %s", name, uf_die_last());
  if (!uruk_validate_result(label, out, 0, why, sizeof(why))) uruk_fail("worker '%s': %s", name, why);
  pushc(cx, out);
}

/* Extension method dispatch for ticket receiver syntax ('ticket.status and
   friends). The compiler emits the same FNV-1a selector used here. */
static int64_t uruk_selector(const char* text) {
  uint64_t h = 1469598103934665603ULL;
  for (const unsigned char* p = (const unsigned char*)text; *p; p++) {
    h ^= *p;
    h *= 1099511628211ULL;
  }
  return (int64_t)h;
}

static int uruk_ext_send(Ctx* cx, int64_t mid) {
  if (cx->sp <= 0) return 0;
  Cell ticket = cx->ds[cx->sp - 1];
  long long id;
  if (!uruk_is_ticket(ticket, &id)) return 0;
  if (mid == uruk_selector("status")) {
    op_uruk_status(cx);
    return 1;
  }
  if (mid == uruk_selector("result")) {
    op_uruk_result(cx);
    return 1;
  }
  if (mid == uruk_selector("events")) {
    op_uruk_events(cx);
    return 1;
  }
  if (mid == uruk_selector("cancel")) {
    op_uruk_cancel(cx);
    return 1;
  }
  return 0;
}
