/* uruk saved-Weave jobs — included after jobs.c in the extension fragment.
   A saved Weave is persisted as one ledger step per task. Dependent steps
   stay in `waiting` until all predecessor results are durable; workers then
   claim them with the same lease/retry/recovery machinery as plain labels. */

typedef struct UrukWeaveTask {
  char* name;              /* task name in the saved dictionary */
  char* label;             /* qualified fn name */
  int arity;
  long cnt;                /* fanout count; 0/1 means an ordinary task */
  Cell ins;                /* rooted by the saved Weave during the build */
  long* deps;              /* predecessor task indices */
  int ndeps;
  int terminal;
  long long step;
} UrukWeaveTask;

typedef struct UrukWeavePlan {
  UrukWeaveTask* tasks;
  long* order;             /* topological task indices */
  int n, multi;
  char* label;             /* weave:<terminal> or weave:<dict> */
  char* idem_label;        /* graph fingerprint used for idempotency */
} UrukWeavePlan;

static void uruk_weave_plan_free(void* ptr) {
  UrukWeavePlan* p = (UrukWeavePlan*)ptr;
  if (!p) return;
  if (p->tasks) {
    for (int i = 0; i < p->n; i++) {
      free(p->tasks[i].name);
      free(p->tasks[i].label);
      free(p->tasks[i].deps);
    }
  }
  free(p->tasks);
  free(p->order);
  free(p->label);
  free(p->idem_label);
  free(p);
}

static void* uruk_weave_plan_build(Cell weave, char* err, size_t errn) {
  Cell tasks_value = weave;
  if (!uruk_as_map(tasks_value) && tasks_value.tag == T_PTR && tasks_value.i) {
    Hdr* h = uf_gc_find((void*)tasks_value.i);
    if (h && h->tag == HT_OBJ) {
      /* The caller protects the target while this named-field lookup
         allocates its key cell. */
      Cell key = uruk_str("tasks");
      int64_t off = uf_obj_off(h, key);
      if (off >= 0 && (uint64_t)off + sizeof(Cell) <= h->esz)
        tasks_value = *(Cell*)(h->data + off);
    }
  }
  Map* m = uruk_as_map(tasks_value);
  if (!m) {
    snprintf(err, errn, "on/job: the target is not a saved Weave");
    return 0;
  }
  int n = 0;
  for (uint64_t i = 0; i < m->cap; i++) if (m->st[i] == 1) n++;
  if (!n) {
    snprintf(err, errn, "on/job: a saved Weave has no tasks");
    return 0;
  }
  UrukWeavePlan* p = (UrukWeavePlan*)calloc(1, sizeof(*p));
  if (!p) { snprintf(err, errn, "out of memory"); return 0; }
  p->n = n;
  p->tasks = (UrukWeaveTask*)calloc((size_t)n, sizeof(UrukWeaveTask));
  if (!p->tasks) { free(p); snprintf(err, errn, "out of memory"); return 0; }
  int at = 0;
  for (uint64_t i = 0; i < m->cap && at < n; i++) {
    if (m->st[i] != 1) continue;
    Cell v = m->vals[i];
    Hdr* h = uf_gc_find((void*)v.i);
    if (!h || h->tag != HT_DYN || h->len != 3) {
      snprintf(err, errn, "weave: task '%s' must map to [fn, inputs, count]", uruk_cstr(m->keys[i]));
      goto fail;
    }
    Dyn* d = (Dyn*)h;
    if (d->data[0].tag != T_FN) {
      snprintf(err, errn, "weave: task '%s' has no fn cell", uruk_cstr(m->keys[i]));
      goto fail;
    }
    Hdr* ih = uf_gc_find((void*)d->data[1].i);
    if (!ih || ih->tag != HT_DYN) {
      snprintf(err, errn, "weave: task '%s' inputs must be a list", uruk_cstr(m->keys[i]));
      goto fail;
    }
    UfFn* f = (UfFn*)d->data[0].i;
    UrukWeaveTask* t = &p->tasks[at++];
    t->name = uruk_strdup(uruk_cstr(m->keys[i]));
    t->label = uruk_strdup(f->nm);
    t->arity = f->ar;
    t->cnt = uf_i(d->data[2]);
    t->ins = d->data[1];
    if (!t->name || !t->label) { snprintf(err, errn, "out of memory"); goto fail; }
  }
  /* Resolve names only after every task has been seen: inputs may point
     forward in the dictionary. */
  for (int i = 0; i < n; i++) {
    UrukWeaveTask* t = &p->tasks[i];
    Dyn* inputs = (Dyn*)uf_gc_find((void*)t->ins.i);
    t->ndeps = (int)inputs->len;
    t->deps = (long*)calloc((size_t)(t->ndeps ? t->ndeps : 1), sizeof(long));
    if (!t->deps) { snprintf(err, errn, "out of memory"); goto fail; }
    for (int k = 0; k < t->ndeps; k++) {
      if (!uruk_is_str(inputs->data[k])) {
        snprintf(err, errn, "weave: task '%s' has a non-string input", t->name);
        goto fail;
      }
      const char* wanted = uruk_cstr(inputs->data[k]);
      long found = -1;
      for (int j = 0; j < n; j++) {
        if (!strcmp(p->tasks[j].name, wanted)) { found = j; break; }
      }
      if (found < 0) {
        snprintf(err, errn, "weave: task '%s' has missing input '%s'", t->name, wanted);
        goto fail;
      }
      t->deps[k] = found;
    }
  }
  int* indeg = (int*)calloc((size_t)n, sizeof(int));
  int* dependents = (int*)calloc((size_t)n, sizeof(int));
  char* ready = (char*)calloc((size_t)n, 1);
  p->order = (long*)malloc((size_t)n * sizeof(long));
  if (!indeg || !dependents || !ready || !p->order) {
    free(indeg); free(dependents); free(ready);
    snprintf(err, errn, "out of memory");
    goto fail;
  }
  for (int i = 0; i < n; i++) {
    indeg[i] = p->tasks[i].ndeps;
    for (int k = 0; k < p->tasks[i].ndeps; k++) dependents[p->tasks[i].deps[k]]++;
  }
  int done = 0, terminals = 0;
  for (int pass = 0; pass < n; pass++) {
    long pick = -1;
    for (int i = 0; i < n; i++) if (!ready[i] && indeg[i] == 0) { pick = i; break; }
    if (pick < 0) {
      free(indeg); free(dependents); free(ready);
      snprintf(err, errn, "weave: cycle in the task DAG");
      goto fail;
    }
    ready[pick] = 1;
    p->order[done++] = pick;
    for (int i = 0; i < n; i++) {
      if (ready[i]) continue;
      for (int k = 0; k < p->tasks[i].ndeps; k++) {
        if (p->tasks[i].deps[k] == pick) indeg[i]--;
      }
    }
  }
  for (int i = 0; i < n; i++) {
    if (!dependents[i]) { p->tasks[i].terminal = 1; terminals++; }
  }
  p->multi = terminals > 1;
  if (p->multi) p->label = uruk_strdup("weave:<dict>");
  else {
    for (int i = 0; i < n; i++) if (p->tasks[i].terminal) {
      p->label = uruk_fmt("weave:%s", p->tasks[i].name);
      break;
    }
  }
  unsigned long long h = 1469598103934665603ULL;
  uruk_fnv("urk-weave-v1", &h);
  for (int k = 0; k < n; k++) {
    UrukWeaveTask* t = &p->tasks[p->order[k]];
    uruk_fnv(t->name, &h); uruk_fnv("\x1f", &h);
    uruk_fnv(t->label, &h); uruk_fnv("\x1f", &h);
    for (int j = 0; j < t->ndeps; j++) {
      uruk_fnv(p->tasks[t->deps[j]].name, &h); uruk_fnv(",", &h);
    }
    char count[32]; snprintf(count, sizeof(count), "%ld", t->cnt);
    uruk_fnv(count, &h); uruk_fnv("\x1e", &h);
  }
  p->idem_label = uruk_fmt("weave:%016llx", h);
  free(indeg); free(dependents); free(ready);
  if (!p->label || !p->idem_label) { snprintf(err, errn, "out of memory"); goto fail; }
  return p;
fail:
  uruk_weave_plan_free(p);
  return 0;
}

/* Add the graph columns to ledgers created by older revisions. */
static int uruk_weave_column(const char* table, const char* column, const char* definition) {
  char pragma[128];
  snprintf(pragma, sizeof(pragma), "PRAGMA table_info(%s)", table);
  sqlite3_stmt* q = 0;
  int exists = 0;
  if (sqlite3_prepare_v2(uruk_db, pragma, -1, &q, 0) != SQLITE_OK) return 0;
  while (sqlite3_step(q) == SQLITE_ROW) {
    const char* name = (const char*)sqlite3_column_text(q, 1);
    if (name && !strcmp(name, column)) { exists = 1; break; }
  }
  sqlite3_finalize(q);
  if (exists) return 1;
  char sql[256];
  snprintf(sql, sizeof(sql), "ALTER TABLE %s ADD COLUMN %s %s", table, column, definition);
  return sqlite3_exec(uruk_db, sql, 0, 0, 0) == SQLITE_OK;
}
static int uruk_weave_boot(void) {
  return uruk_weave_column("jobs", "kind", "INTEGER NOT NULL DEFAULT 0") &&
         uruk_weave_column("jobs", "multi", "INTEGER NOT NULL DEFAULT 0") &&
         uruk_weave_column("jobs", "scheduled", "INTEGER NOT NULL DEFAULT 0") &&
         uruk_weave_column("steps", "kind", "INTEGER NOT NULL DEFAULT 0") &&
         uruk_weave_column("steps", "task", "TEXT") &&
         uruk_weave_column("steps", "args", "TEXT") &&
         uruk_weave_column("steps", "deps", "TEXT") &&
         uruk_weave_column("steps", "fanout", "INTEGER NOT NULL DEFAULT 0") &&
         uruk_weave_column("steps", "fanout_parent", "INTEGER NOT NULL DEFAULT 0") &&
         uruk_weave_column("steps", "item_index", "INTEGER NOT NULL DEFAULT -1") &&
         uruk_weave_column("steps", "terminal", "INTEGER NOT NULL DEFAULT 0") &&
         uruk_weave_column("steps", "completion_seq", "INTEGER NOT NULL DEFAULT 0");
}

static void uruk_weave_idem(void* ptr, const char* pool, const char* args_json,
                            long long uid, UrukReq* r, char* idem) {
  UrukWeavePlan* p = (UrukWeavePlan*)ptr;
  uruk_job_idem(p->idem_label, pool, args_json, uid, r, idem);
}

/* Mark a fanout coordinator done and record its terminal event. */
static int uruk_fanout_parent_done(long long job, long long parent, const char* result) {
  sqlite3_stmt* up = 0, *ev = 0;
  long long now = uruk_now_ms();
  if (sqlite3_prepare_v2(uruk_db,
        "UPDATE steps SET state='done',result=?,lease_token=NULL,lease_until=0,updated_at=? WHERE id=? AND state='waiting'",
        -1, &up, 0) != SQLITE_OK) return -1;
  sqlite3_bind_text(up, 1, result, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(up, 2, now);
  sqlite3_bind_int64(up, 3, parent);
  if (sqlite3_step(up) != SQLITE_DONE) { sqlite3_finalize(up); return -1; }
  sqlite3_finalize(up);
  if (sqlite3_prepare_v2(uruk_db, "INSERT INTO events(job_id,at,kind,detail) VALUES(?,?,'done',?)", -1, &ev, 0) != SQLITE_OK) return -1;
  sqlite3_bind_int64(ev, 1, job);
  sqlite3_bind_int64(ev, 2, now);
  char detail[128];
  snprintf(detail, sizeof(detail), "{\"step\":%lld,\"fanout\":1}", parent);
  sqlite3_bind_text(ev, 3, detail, -1, SQLITE_TRANSIENT);
  int ok = sqlite3_step(ev) == SQLITE_DONE;
  sqlite3_finalize(ev);
  return ok ? 0 : -1;
}

/* Expand one fanout input list into durable per-item steps.  The coordinator
   stays waiting; each child has its own lease, retry policy and item index. */
static int uruk_fanout_expand(const char* label, const char* pool, int arity,
                              const char* task, long long job, long long parent,
                              long long seq, const char* args_json, const char* deps_text,
                              Ctx* cx, int* empty, char* err, size_t errn) {
  Cell textc = uruk_str(args_json ? args_json : "null");
  UF_PROTECT((void**)(void*)&textc.i);
  UrukJsonArg ja;
  ja.cx = cx; ja.in = textc; ja.out = uf_mki(0);
  UF_PROTECT((void**)(void*)&ja.out.i);
  int ok = uf_try_host(cx, uruk_parse_cb, &ja);
  if (!ok) {
    snprintf(err, errn, "fanout input is not valid JSON: %s", uf_die_last());
    UF_UNPROTECT(); UF_UNPROTECT();
    return 0;
  }
  Dyn* items = uruk_as_list(ja.out);
  if (!items) {
    snprintf(err, errn, "fanout input must be a list");
    UF_UNPROTECT(); UF_UNPROTECT();
    return 0;
  }
  long max_items = uruk_env_long("URUK_FANOUT_MAX_ITEMS", 1024);
  if (max_items <= 0) {
    snprintf(err, errn, "URUK_FANOUT_MAX_ITEMS must be positive");
    UF_UNPROTECT(); UF_UNPROTECT();
    return 0;
  }
  if (items->len > (uint64_t)max_items) {
    snprintf(err, errn, "fanout input has more than %ld items (URUK_FANOUT_MAX_ITEMS)", max_items);
    UF_UNPROTECT(); UF_UNPROTECT();
    return 0;
  }
  /* Claim the expansion exactly once.  A second completion must not create
     another generation of children for the same coordinator. */
  sqlite3_stmt* mark = 0;
  if (sqlite3_prepare_v2(uruk_db, "UPDATE steps SET item_index=-2 WHERE id=? AND item_index=-1", -1, &mark, 0) != SQLITE_OK) {
    snprintf(err, errn, "sqlite: %s", sqlite3_errmsg(uruk_db));
    UF_UNPROTECT(); UF_UNPROTECT();
    return 0;
  }
  sqlite3_bind_int64(mark, 1, parent);
  int marked = sqlite3_step(mark) == SQLITE_DONE && sqlite3_changes(uruk_db) == 1;
  sqlite3_finalize(mark);
  if (!marked) {
    snprintf(err, errn, "fanout was already expanded");
    UF_UNPROTECT(); UF_UNPROTECT();
    return 0;
  }
  *empty = items->len == 0;
  if (*empty) {
    UF_UNPROTECT(); UF_UNPROTECT();
    return uruk_fanout_parent_done(job, parent, "[]") == 0;
  }
  for (uint64_t k = 0; k < items->len; k++) {
    char* item_json = uruk_json_text(cx, &items->data[k]);
    if (!item_json) {
      snprintf(err, errn, "fanout item cannot be encoded: %s", uf_die_last());
      UF_UNPROTECT(); UF_UNPROTECT();
      return 0;
    }
    sqlite3_stmt* q = 0;
    const char* sql = "INSERT INTO steps(job_id,seq,label,pool,arity,state,created_at,updated_at,kind,task,args,deps,fanout,fanout_parent,item_index,terminal) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)";
    if (sqlite3_prepare_v2(uruk_db, sql, -1, &q, 0) != SQLITE_OK) {
      free(item_json);
      snprintf(err, errn, "sqlite: %s", sqlite3_errmsg(uruk_db));
      UF_UNPROTECT(); UF_UNPROTECT();
      return 0;
    }
    long long now = uruk_now_ms();
    sqlite3_bind_int64(q, 1, job); sqlite3_bind_int64(q, 2, seq);
    sqlite3_bind_text(q, 3, label, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(q, 4, pool, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(q, 5, arity); sqlite3_bind_text(q, 6, "queued", -1, SQLITE_STATIC);
    sqlite3_bind_int64(q, 7, now); sqlite3_bind_int64(q, 8, now);
    sqlite3_bind_int(q, 9, 1); sqlite3_bind_text(q, 10, task, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(q, 11, item_json, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(q, 12, deps_text ? deps_text : "[]", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(q, 13, 0); sqlite3_bind_int64(q, 14, parent);
    sqlite3_bind_int64(q, 15, (long long)k); sqlite3_bind_int(q, 16, 0);
    int rc = sqlite3_step(q);
    sqlite3_finalize(q);
    free(item_json);
    if (rc != SQLITE_DONE) {
      snprintf(err, errn, "sqlite: %s", sqlite3_errmsg(uruk_db));
      UF_UNPROTECT(); UF_UNPROTECT();
      return 0;
    }
  }
  UF_UNPROTECT(); UF_UNPROTECT();
  return 1;
}

/* When the last child lands, collapse its rows into the coordinator result. */
static int uruk_fanout_finish_parent(long long job, long long finished) {
  sqlite3_stmt* q = 0;
  long long parent = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT fanout_parent FROM steps WHERE id=?", -1, &q, 0) != SQLITE_OK) return -1;
  sqlite3_bind_int64(q, 1, finished);
  if (sqlite3_step(q) != SQLITE_ROW) { sqlite3_finalize(q); return 0; }
  parent = sqlite3_column_int64(q, 0);
  sqlite3_finalize(q); q = 0;
  if (!parent) return 0;
  sqlite3_stmt* check = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT state FROM steps WHERE id=?", -1, &check, 0) != SQLITE_OK) return -1;
  sqlite3_bind_int64(check, 1, parent);
  if (sqlite3_step(check) != SQLITE_ROW) { sqlite3_finalize(check); return -1; }
  const char* st = (const char*)sqlite3_column_text(check, 0);
  int waiting = st && !strcmp(st, "waiting");
  sqlite3_finalize(check);
  if (!waiting) return 0;
  int left = 0, failed = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT state FROM steps WHERE fanout_parent=?", -1, &q, 0) != SQLITE_OK) return -1;
  sqlite3_bind_int64(q, 1, parent);
  while (sqlite3_step(q) == SQLITE_ROW) {
    const char* s = (const char*)sqlite3_column_text(q, 0);
    if (!s || (strcmp(s, "done") && strcmp(s, "cancelled") && strcmp(s, "failed"))) left++;
    if (s && !strcmp(s, "failed")) failed++;
  }
  sqlite3_finalize(q); q = 0;
  if (left || failed) return 0;
  UrukBuf b;
  memset(&b, 0, sizeof(b));
  uruk_buf_puts(&b, "[");
  int first = 1;
  if (sqlite3_prepare_v2(uruk_db, "SELECT result FROM steps WHERE fanout_parent=? ORDER BY CASE WHEN completion_seq>0 THEN completion_seq ELSE 1000000000 + item_index END", -1, &q, 0) == SQLITE_OK) {
    sqlite3_bind_int64(q, 1, parent);
    while (sqlite3_step(q) == SQLITE_ROW) {
      if (!first) uruk_buf_puts(&b, ",");
      first = 0;
      const char* result = (const char*)sqlite3_column_text(q, 0);
      uruk_buf_puts(&b, result ? result : "null");
    }
  }
  sqlite3_finalize(q);
  uruk_buf_puts(&b, "]");
  char* result = uruk_buf_take(&b);
  int rc = uruk_fanout_parent_done(job, parent, result);
  free(result);
  return rc;
}

/* Insert a graph and all of its task rows in one transaction. */
static long long uruk_weave_job_submit(void* ptr, const char* pool, const char* args_json,
                                       long long uid, const char* scope, UrukReq* r, char* err, size_t errn) {
  UrukWeavePlan* p = (UrukWeavePlan*)ptr;
  if (!p || !uruk_jobs_need()) {
    snprintf(err, errn, "the jobs ledger is unavailable (see the log)");
    return 0;
  }
  char idem[33];
  uruk_job_idem(p->idem_label, pool, args_json, uid, r, idem);
  long long id = 0, now = uruk_now_ms();
  long long* step_ids = 0;
  sqlite3_stmt *find = 0, *ins = 0, *step = 0, *ev = 0;
  URUK_TX_LOCK();
  if (sqlite3_prepare_v2(uruk_db, "SELECT id FROM jobs WHERE idem=?", -1, &find, 0) != SQLITE_OK) goto fail;
  sqlite3_bind_text(find, 1, idem, -1, SQLITE_STATIC);
  if (sqlite3_step(find) == SQLITE_ROW) {
    id = sqlite3_column_int64(find, 0);
    sqlite3_finalize(find);
    URUK_TX_UNLOCK();
    return id;
  }
  sqlite3_finalize(find); find = 0;
  if (URUK_TX_BEGIN() != SQLITE_OK) goto fail;
  if (sqlite3_prepare_v2(uruk_db,
        "INSERT INTO jobs(idem,label,pool,args,state,uid,scope,created_at,updated_at,kind,multi) "
        "VALUES(?,?,?,?,'queued',?,?,?,?,1,?)", -1, &ins, 0) != SQLITE_OK) goto fail;
  sqlite3_bind_text(ins, 1, idem, -1, SQLITE_STATIC);
  sqlite3_bind_text(ins, 2, p->label, -1, SQLITE_STATIC);
  sqlite3_bind_text(ins, 3, pool, -1, SQLITE_STATIC);
  sqlite3_bind_text(ins, 4, args_json, -1, SQLITE_STATIC);
  sqlite3_bind_int64(ins, 5, uid);
  sqlite3_bind_text(ins, 6, scope ? scope : "", -1, SQLITE_STATIC);
  sqlite3_bind_int64(ins, 7, now);
  sqlite3_bind_int64(ins, 8, now);
  sqlite3_bind_int(ins, 9, p->multi);
  if (sqlite3_step(ins) != SQLITE_DONE) goto fail;
  id = sqlite3_last_insert_rowid(uruk_db);
  step_ids = (long long*)calloc((size_t)p->n, sizeof(long long));
  if (!step_ids) { snprintf(err, errn, "out of memory"); goto fail; }
  long long empty_parent = 0;
  for (int k = 0; k < p->n; k++) {
    UrukWeaveTask* t = &p->tasks[p->order[k]];
    UrukBuf deps;
    memset(&deps, 0, sizeof(deps));
    uruk_buf_puts(&deps, "[");
    for (int j = 0; j < t->ndeps; j++) {
      if (j) uruk_buf_puts(&deps, ",");
      uruk_buf_printf(&deps, "%lld", step_ids[t->deps[j]]);
    }
    uruk_buf_puts(&deps, "]");
    char* deps_text = uruk_buf_take(&deps);
    if (sqlite3_prepare_v2(uruk_db,
          "INSERT INTO steps(job_id,seq,label,pool,arity,state,created_at,updated_at,kind,task,args,deps,fanout,fanout_parent,item_index,terminal) "
          "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", -1, &step, 0) != SQLITE_OK) {
      free(deps_text);
      goto fail;
    }
    sqlite3_bind_int64(step, 1, id);
    sqlite3_bind_int(step, 2, k + 1);
    sqlite3_bind_text(step, 3, t->label, -1, SQLITE_STATIC);
    sqlite3_bind_text(step, 4, pool, -1, SQLITE_STATIC);
    sqlite3_bind_int(step, 5, t->arity);
    sqlite3_bind_text(step, 6, t->cnt > 1 || t->ndeps ? "waiting" : "queued", -1, SQLITE_STATIC);
    sqlite3_bind_int64(step, 7, now);
    sqlite3_bind_int64(step, 8, now);
    sqlite3_bind_int(step, 9, 1);
    sqlite3_bind_text(step, 10, t->name, -1, SQLITE_STATIC);
    if (t->ndeps) sqlite3_bind_null(step, 11);
    else sqlite3_bind_text(step, 11, args_json, -1, SQLITE_STATIC);
    sqlite3_bind_text(step, 12, deps_text, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(step, 13, t->cnt > 1 ? (int)t->cnt : 0);
    sqlite3_bind_int(step, 14, 0);
    sqlite3_bind_int(step, 15, -1);
    sqlite3_bind_int(step, 16, t->terminal);
    int rc = sqlite3_step(step);
    sqlite3_finalize(step); step = 0;
    if (rc != SQLITE_DONE) { free(deps_text); goto fail; }
    step_ids[p->order[k]] = sqlite3_last_insert_rowid(uruk_db);
    t->step = step_ids[p->order[k]];
    if (t->cnt > 1 && !t->ndeps) {
      int empty = 0;
      if (!uruk_fanout_expand(t->label, pool, t->arity, t->name, id, t->step, k + 1,
                              args_json, deps_text, main_cx, &empty, err, errn)) {
        free(deps_text);
        goto fail;
      }
      if (empty) empty_parent = t->step;
    }
    free(deps_text);
  }
  if (empty_parent && uruk_weave_after_finish(id, empty_parent) != 1) goto fail;
  if (sqlite3_prepare_v2(uruk_db, "INSERT INTO events(job_id,at,kind,detail) VALUES(?,?,'submitted',?)", -1, &ev, 0) != SQLITE_OK) goto fail;
  sqlite3_bind_int64(ev, 1, id);
  sqlite3_bind_int64(ev, 2, now);
  char detail[256];
  snprintf(detail, sizeof(detail), "{\"pool\":\"%s\",\"uid\":%lld,\"weave\":1}", pool, uid);
  sqlite3_bind_text(ev, 3, detail, -1, SQLITE_TRANSIENT);
  if (sqlite3_step(ev) != SQLITE_DONE) goto fail;
  if (URUK_TX_COMMIT() != SQLITE_OK) goto fail;
  sqlite3_finalize(ins); sqlite3_finalize(ev);
  free(step_ids);
  uruk_jobs_wake_locked();
  URUK_TX_UNLOCK();
  return id;
fail:
  snprintf(err, errn, "sqlite: %s", sqlite3_errmsg(uruk_db));
  uruk_log("jobs: weave submit failed: %s", sqlite3_errmsg(uruk_db));
  URUK_TX_ROLLBACK();
  sqlite3_finalize(find); sqlite3_finalize(ins); sqlite3_finalize(step); sqlite3_finalize(ev);
  free(step_ids);
  URUK_TX_UNLOCK();
  return 0;
}

/* Parse one JSON value and leave its cell rooted for the caller. */
static int uruk_weave_parse(Ctx* cx, const char* text, Cell* out) {
  int depth = uf_tr_depth();
  Cell textc = uruk_str(text ? text : "null");
  UF_PROTECT((void**)(void*)&textc.i);
  UrukJsonArg ja;
  ja.cx = cx; ja.in = textc; ja.out = uf_mki(0);
  int ok = uf_try_host(cx, uruk_parse_cb, &ja);
  /* Remove the temporary text root and any roots left by the contained
     parser. The result root belongs to the caller's stack frame. */
  uf_tr_unwind(depth);
  if (ok) {
    *out = ja.out;
    UF_PROTECT((void**)(void*)&out->i);
  }
  return ok;
}

/* Activate dependent steps whose predecessors have all landed. Called in
   the finishing transaction, so args and state change atomically. */
static int uruk_weave_after_finish(long long job, long long finished) {
  /* called with uruk_db_mu held by uruk_step_finish */
  int kind = 0;
  char state[16] = "";
  sqlite3_stmt* q = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT kind,state FROM steps WHERE id=?", -1, &q, 0) != SQLITE_OK) goto fail;
  sqlite3_bind_int64(q, 1, finished);
  if (sqlite3_step(q) != SQLITE_ROW) { sqlite3_finalize(q); return 1; }
  kind = sqlite3_column_int(q, 0);
  snprintf(state, sizeof(state), "%s", (const char*)sqlite3_column_text(q, 1) ?: "");
  sqlite3_finalize(q); q = 0;
  if (kind != 1 || strcmp(state, "done")) return 1;
  if (uruk_fanout_finish_parent(job, finished) < 0) goto fail;
  long long ids[1024];
  int n = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT id FROM steps WHERE job_id=? AND state='waiting' ORDER BY id", -1, &q, 0) != SQLITE_OK) goto fail;
  sqlite3_bind_int64(q, 1, job);
  while (sqlite3_step(q) == SQLITE_ROW) {
    if (n >= 1024) { sqlite3_finalize(q); goto fail; }
    ids[n++] = sqlite3_column_int64(q, 0);
  }
  sqlite3_finalize(q); q = 0;
  for (int at = 0; at < n; at++) {
    long long id = ids[at];
    char* deps = 0;
    int fanout = 0, arity = 0, item_index = -1;
    char label[160] = "", pool[64] = "", task[64] = "";
    if (sqlite3_prepare_v2(uruk_db, "SELECT label,pool,arity,task,deps,fanout,item_index FROM steps WHERE id=?", -1, &q, 0) != SQLITE_OK) goto fail;
    sqlite3_bind_int64(q, 1, id);
    if (sqlite3_step(q) != SQLITE_ROW) { sqlite3_finalize(q); goto fail; }
    snprintf(label, sizeof(label), "%s", (const char*)sqlite3_column_text(q, 0) ?: "");
    snprintf(pool, sizeof(pool), "%s", (const char*)sqlite3_column_text(q, 1) ?: "");
    arity = sqlite3_column_int(q, 2);
    snprintf(task, sizeof(task), "%s", (const char*)sqlite3_column_text(q, 3) ?: "");
    deps = uruk_db_strdup_col(q, 4);
    fanout = sqlite3_column_int(q, 5);
    item_index = sqlite3_column_int(q, 6);
    sqlite3_finalize(q); q = 0;
    if (!deps) continue;
    long long dep[64];
    char* result[64] = {0};
    int nd = 0, ready = 1, bad = 0;
    const char* p = deps;
    while (*p && *p != ']') {
      while (*p == ' ' || *p == '[' || *p == ',') p++;
      if (*p == ']') break;
      char* end = 0;
      long long value = strtoll(p, &end, 10);
      if (end == p || nd >= 64) { bad = 1; ready = 0; break; }
      dep[nd++] = value;
      p = end;
    }
    for (int j = 0; j < nd && ready; j++) {
      sqlite3_stmt* dq = 0;
      if (sqlite3_prepare_v2(uruk_db, "SELECT state,result FROM steps WHERE id=?", -1, &dq, 0) != SQLITE_OK) { bad = 1; ready = 0; break; }
      sqlite3_bind_int64(dq, 1, dep[j]);
      if (sqlite3_step(dq) != SQLITE_ROW) { sqlite3_finalize(dq); bad = 1; ready = 0; break; }
      const char* st = (const char*)sqlite3_column_text(dq, 0);
      if (!st || strcmp(st, "done")) { sqlite3_finalize(dq); ready = 0; break; }
      result[j] = uruk_db_strdup_col(dq, 1);
      sqlite3_finalize(dq);
    }
    if (ready) {
      if (fanout > 1) {
        if (item_index != -1) {
          /* The coordinator already has its child generation. */
        } else if (nd != 1) bad = 1;
        else {
          int empty = 0;
          char why[256] = "";
          const char* input = result[0] ? result[0] : "null";
          if (!uruk_fanout_expand(label, pool, arity, task, job, id, id, input, deps,
                                  main_cx, &empty, why, sizeof(why))) {
            uruk_log("weave: fanout expansion failed: %s", why);
            bad = 1;
          }
        }
      } else {
        UrukBuf args;
        memset(&args, 0, sizeof(args));
        uruk_buf_puts(&args, "[");
        for (int j = 0; j < nd; j++) {
          if (j) uruk_buf_puts(&args, ",");
          uruk_buf_puts(&args, result[j] ? result[j] : "null");
        }
        uruk_buf_puts(&args, "]");
        char* args_text = uruk_buf_take(&args);
        sqlite3_stmt* up = 0;
        if (sqlite3_prepare_v2(uruk_db, "UPDATE steps SET state='queued',args=?,updated_at=? WHERE id=? AND state='waiting'", -1, &up, 0) == SQLITE_OK) {
          sqlite3_bind_text(up, 1, args_text, -1, SQLITE_TRANSIENT);
          sqlite3_bind_int64(up, 2, uruk_now_ms());
          sqlite3_bind_int64(up, 3, id);
          if (sqlite3_step(up) != SQLITE_DONE) bad = 1;
        } else bad = 1;
        sqlite3_finalize(up);
        free(args_text);
      }
    }
    for (int j = 0; j < nd; j++) free(result[j]);
    free(deps);
    if (bad) goto fail;
  }
  return 1;
fail:
  sqlite3_finalize(q);
  return 0;
}

/* The final job result is the terminal projection, not whichever task
   happened to finish last. Multi-terminal graphs produce a dictionary. */
static char* uruk_weave_job_result(long long job, int* multi) {
  /* called with uruk_db_mu held by uruk_step_finish */
  *multi = 0;
  sqlite3_stmt* q = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT multi FROM jobs WHERE id=?", -1, &q, 0) != SQLITE_OK) {
    return 0;
  }
  sqlite3_bind_int64(q, 1, job);
  if (sqlite3_step(q) == SQLITE_ROW) *multi = sqlite3_column_int(q, 0);
  sqlite3_finalize(q); q = 0;
  UrukBuf b;
  memset(&b, 0, sizeof(b));
  if (*multi) uruk_buf_puts(&b, "{");
  if (sqlite3_prepare_v2(uruk_db, "SELECT task,result FROM steps WHERE job_id=? AND terminal=1 ORDER BY seq", -1, &q, 0) == SQLITE_OK) {
    sqlite3_bind_int64(q, 1, job);
    int first = 1;
    while (sqlite3_step(q) == SQLITE_ROW) {
      const char* result = (const char*)sqlite3_column_text(q, 1);
      if (*multi) {
        if (!first) uruk_buf_puts(&b, ",");
        first = 0;
        char* name = uruk_json_quote((const char*)sqlite3_column_text(q, 0) ?: "");
        uruk_buf_printf(&b, "%s:%s", name, result ? result : "null");
        free(name);
      } else {
        uruk_buf_puts(&b, result ? result : "null");
      }
    }
  }
  sqlite3_finalize(q);
  if (*multi) uruk_buf_puts(&b, "}");
  return uruk_buf_take(&b);
}

/* Execute one Weave claim. The original job input remains available through
   `input`; dependent arguments come from the step's stored predecessor
   results. A fanout item receives its own argument and lease; the coordinator
   collects the completed item results into the terminal list. */
static void uruk_run_weave_claimed(UrukClaimed* c) {
  Cell fn;
  if (!uruk_label_by_name(c->label, c->arity, &fn)) {
    char msg[256];
    snprintf(msg, sizeof(msg), "the label '%s' cannot be found in this process", c->label);
    uruk_step_retry(c->step, c->token, msg);
    return;
  }
  uruk_gc_enter();
  Ctx* cx = ctx_new(1 << 16, 1 << 13);
  Cell input = uf_mki(0), args = uf_mki(0), out = uf_mki(0), outc = uf_mki(0);
  int root_base = uf_tr_depth();
  char* result_json = 0, *error = 0;
  int ok = 0, cancelled = 0;
  if (!uruk_weave_parse(cx, c->input ? c->input : "null", &input)) {
    error = uruk_fmt("the frozen input is not valid JSON: %s", uf_die_last());
    goto finish;
  }
  uruk_work.frozen = input;
  uruk_work.live = 1;
  if (!uruk_weave_parse(cx, c->args ? c->args : "null", &args)) {
    error = uruk_fmt("the step input is not valid JSON: %s", uf_die_last());
    goto finish;
  }
  if (c->fanout_parent > 0) uruk_work.frozen = args;
  char schema_err[512];
  if (c->fanout_parent > 0) {
    if (!uruk_validate_item_arg(c->label, args, schema_err, sizeof(schema_err))) {
      error = uruk_strdup(schema_err);
      goto finish;
    }
  } else if (c->fanout <= 1 && !uruk_validate_args(c->label, args, schema_err, sizeof(schema_err))) {
    error = uruk_strdup(schema_err);
    goto finish;
  }
  if (c->fanout > 1) {
    Dyn* items = uruk_as_list(args);
    if (!items) { error = uruk_strdup("weave: fanout input must be a list"); goto finish; }
    Dyn* collected = uf_dyn_new(items->len ? items->len : 1);
    outc = uf_mkp(collected);
    UF_PROTECT((void**)(void*)&outc.i);
    for (uint64_t i = 0; i < items->len; i++) {
      pushc(cx, items->data[i]);
      Cell item = uf_mki(0);
      if (!uf_try_call(cx, fn, nk_spawn_frame(((UfFn*)fn.i)->addr), 1, &item)) {
        error = uruk_strdup(uf_die_last());
        goto finish;
      }
      uf_dyn_push(&collected, item);
    }
    out = outc;
    ok = 1;
  } else {
    int nargs = 0;
    if (c->fanout_parent > 0) {
      pushc(cx, args); nargs = 1;
    } else if (c->vector) {
      Dyn* list = uruk_as_list(args);
      if (!list) { error = uruk_strdup("weave: dependent task input must be a list"); goto finish; }
      for (uint64_t i = 0; i < list->len && nargs < 64; i++) { pushc(cx, list->data[i]); nargs++; }
    } else {
      Dyn* list = uruk_as_list(args);
      if (list) {
        for (uint64_t i = 0; i < list->len && nargs < 64; i++) { pushc(cx, list->data[i]); nargs++; }
      } else if (!(args.tag == T_PTR && !args.i)) {
        pushc(cx, args); nargs = 1;
      }
    }
    if (!uf_try_call(cx, fn, nk_spawn_frame(((UfFn*)fn.i)->addr), nargs, &out)) {
      error = uruk_strdup(uf_die_last());
      goto finish;
    }
    UF_PROTECT((void**)(void*)&out.i);
    ok = 1;
  }
finish:
  if (ok) {
    char why[512];
    if (!uruk_validate_result(c->label, out, c->fanout, why, sizeof(why))) {
      ok = 0;
      error = uruk_strdup(why);
    }
  }
  if (ok) {
    result_json = uruk_json_text(cx, &out);
    if (!result_json) {
      ok = 0;
      error = uruk_fmt("the result cannot be encoded as JSON: %s", uf_die_last());
    }
  }
  UrukJobInfo ji;
  if (uruk_job_info(c->job, &ji)) {
    cancelled = ji.cancel_requested && ji.state == UJ_RUNNING;
    uruk_job_info_free(&ji);
  }
  if (ok && !cancelled) uruk_step_finish(c->step, c->token, result_json, 0);
  else if (cancelled) uruk_step_finish(c->step, c->token, 0, 1);
  else {
    if (!error || !*error) {
      free(error);
      error = uruk_strdup("the worker died without a message");
    }
    uruk_step_retry(c->step, c->token, error);
  }
  uruk_work.live = 0;
  uf_tr_unwind(root_base);
  free(result_json);
  free(error);
  ctx_free(cx);
  uruk_gc_leave();
}
