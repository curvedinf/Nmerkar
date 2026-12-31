/* uruk store — models (typed fields, revisions, the owner rule), sessions
   and users, and the transaction a request stages its writes in.

   Ownership: the store's data is malloc'd memory and it keeps no cell of
   the collector's (core.c, "the model store").

   Rule of this file: nothing fails while a lock is held. A handler's die
   is contained and the process serves on, so a lock held across one would
   never be released; what the locks protect reports through return values. */

/* ================= users and sessions ================= */
/* URUK_USERS="alice:1,bob:2" (default alice:1,bob:2): a development
   identity is a name away; a deployment authenticates through its own
   front and passes the identity the same way. */
static void uruk_users_init(void) {
  pthread_mutex_lock(&uruk_mu);
  if (uruk_nusers) {
    pthread_mutex_unlock(&uruk_mu);
    return;
  }
  const char* spec = uruk_env("URUK_USERS", "alice:1,bob:2");
  const char* p = spec;
  while (*p && uruk_nusers < 128) {
    const char* colon = strchr(p, ':');
    const char* comma = strchr(p, ',');
    if (!colon || (comma && colon > comma)) break;
    size_t nl = (size_t)(colon - p);
    long long id = strtoll(colon + 1, 0, 10);
    if (nl && id > 0) {
      uruk_users[uruk_nusers].name = uruk_strndup(p, nl);
      uruk_users[uruk_nusers].id = id;
      uruk_nusers++;
    }
    if (!comma) break;
    p = comma + 1;
  }
  pthread_mutex_unlock(&uruk_mu);
}
static UrukUser* uruk_user_by_name(const char* name) {
  for (int i = 0; i < uruk_nusers; i++)
    if (strcmp(uruk_users[i].name, name) == 0) return &uruk_users[i];
  return 0;
}
static UrukUser* uruk_user_by_id(long long id) {
  for (int i = 0; i < uruk_nusers; i++)
    if (uruk_users[i].id == id) return &uruk_users[i];
  return 0;
}
static char* uruk_random_token(void) {
  unsigned char b[24];
  if (getrandom(b, sizeof(b), 0) != (ssize_t)sizeof(b)) die("uruk: getrandom failed");
  char* out = (char*)malloc(sizeof(b) * 2 + 1);
  if (!out) die("uruk: out of memory");
  static const char* hex = "0123456789abcdef";
  for (size_t i = 0; i < sizeof(b); i++) {
    out[i * 2] = hex[b[i] >> 4];
    out[i * 2 + 1] = hex[b[i] & 15];
  }
  out[sizeof(b) * 2] = 0;
  return out;
}
#define URUK_SESSION_SECONDS (7LL * 24 * 3600)
/* free a session that is out of the registry and unreferenced */
static void uruk_session_free(UrukSession* s) {
  free(s->sid);
  free(s->csrf);
  free(s);
}
static UrukSession* uruk_session_new(long long uid) {
  UrukSession* s = (UrukSession*)calloc(1, sizeof(UrukSession));
  if (!s) die("uruk: out of memory");
  s->sid = uruk_random_token();
  s->csrf = uruk_random_token();
  s->uid = uid;
  s->expires = time(0) + URUK_SESSION_SECONDS;
  pthread_mutex_lock(&uruk_mu);
  /* expired sessions leave the registry on the way in; a request still
     running on one frees it when it ends */
  UrukSession** pp = &uruk_sessions;
  while (*pp) {
    UrukSession* t = *pp;
    if (t->expires < time(0)) {
      *pp = t->next;
      t->next = 0;
      t->refs--;
      if (!t->refs) uruk_session_free(t);
    } else {
      pp = &t->next;
    }
  }
  s->refs = 1; /* the registry's */
  s->next = uruk_sessions;
  uruk_sessions = s;
  pthread_mutex_unlock(&uruk_mu);
  uruk_sup_state_touch();
  return s;
}
/* the session of a cookie value, referenced by the caller (which answers
   with uruk_session_unref); 0 when there is none */
static UrukSession* uruk_session_get(const char* sid) {
  UrukSession* found = 0;
  if (!sid || !*sid) return 0;
  pthread_mutex_lock(&uruk_mu);
  for (UrukSession* s = uruk_sessions; s; s = s->next) {
    if (strcmp(s->sid, sid) == 0) {
      if (s->expires >= time(0)) {
        found = s;
        s->refs++;
      }
      break;
    }
  }
  pthread_mutex_unlock(&uruk_mu);
  return found;
}
static void uruk_session_unref(UrukSession* s) {
  if (!s) return;
  pthread_mutex_lock(&uruk_mu);
  int last = --s->refs == 0;
  pthread_mutex_unlock(&uruk_mu);
  if (last) uruk_session_free(s);
}
/* an established event stream remains authorized only while its original
   session is present, unexpired, and belongs to the same principal */
static int uruk_stream_authorized(const char* sid, long long uid) {
  if (!sid || !*sid) return 0;
  UrukSession* s = uruk_session_get(sid);
  int ok = s && s->uid == uid;
  uruk_session_unref(s);
  return ok;
}
/* sign out: the registry lets go of the session */
static void uruk_session_drop(const char* sid) {
  pthread_mutex_lock(&uruk_mu);
  for (UrukSession** pp = &uruk_sessions; *pp; pp = &(*pp)->next) {
    UrukSession* t = *pp;
    if (strcmp(t->sid, sid) == 0) {
      *pp = t->next;
      t->next = 0;
      pthread_mutex_unlock(&uruk_mu);
      uruk_session_unref(t);
      uruk_sup_state_touch();
      return;
    }
  }
  pthread_mutex_unlock(&uruk_mu);
}
/* a request's rows replace the session's record of them (the oldest entry
   gives way when the table is full) */
static void uruk_session_merge(UrukSession* s, const UrukSeen* seen, int n) {
  pthread_mutex_lock(&uruk_mu);
  for (int k = 0; k < n; k++) {
    int at = -1;
    for (int i = 0; i < s->nseen && at < 0; i++)
      if (s->seen[i].m == seen[k].m && s->seen[i].id == seen[k].id) at = i;
    if (at < 0) at = s->nseen < URUK_SESSION_SEEN ? s->nseen++ : s->seen_clock++ % URUK_SESSION_SEEN;
    s->seen[at] = seen[k];
  }
  pthread_mutex_unlock(&uruk_mu);
  uruk_sup_state_touch();
}

/* ================= models ================= */
static UrukModel* uruk_model_find(const char* name) {
  for (int i = 0; i < uruk_nmodels; i++)
    if (strcmp(uruk_models[i]->name, name) == 0) return uruk_models[i];
  return 0;
}
/* a field's index, or -1 */
static int uruk_model_field(UrukModel* m, const char* name) {
  for (int i = 0; i < m->nfields; i++)
    if (strcmp(m->fields[i].name, name) == 0) return i;
  return -1;
}
static int uruk_type_tag(const char* t) {
  if (!strcmp(t, "int") || !strncmp(t, "ref:", 4)) return URK_INT;
  if (!strcmp(t, "str")) return URK_STR;
  if (!strcmp(t, "float")) return URK_FLOAT;
  if (!strcmp(t, "bool")) return URK_BOOL;
  return -1;
}
static void uruk_model_free(UrukModel* m) {
  for (int i = 0; i < m->nfields; i++) { free(m->fields[i].name); free(m->fields[i].type); free(m->fields[i].ref_model); }
  free(m->fields);
  free(m->name);
  free(m->table);
  free(m);
}
/* `model` — name schema → : register a persistent model. The schema is a
   dict { field type ... } of scalars (int, str, float, bool); every record
   has an integer `id` (its key) and a `revision`, and a model with an
   `owner` field keeps each row to that principal (SPEC uruk: "the owner
   rule"). A registration belongs to startup, before `ret serve`. */
static int uruk_ident_ok(const char* s) {
  if (!s || !*s || strlen(s) > 63) return 0;
  unsigned char c = (unsigned char)s[0];
  if (!(isalpha(c) || c == '_')) return 0;
  for (const char* p = s + 1; *p; p++) {
    c = (unsigned char)*p;
    if (!(isalnum(c) || c == '_')) return 0;
  }
  return 1;
}
static void op_uruk_model(Ctx* cx) {
  if (uruk_serving) uruk_fail("model: register models before `ret serve`");
  Cell schema = pop(cx), namec = pop(cx);
  Map* s = uruk_as_map(schema);
  if (!s) uruk_fail("model: the field schema must be a dict { field type ... }");
  const char* name = uruk_cstr(namec);
  if (!*name) uruk_fail("model: a model needs a name");
  if (!uruk_ident_ok(name)) uruk_fail("model: a model name must be an identifier of at most 63 characters");
  UrukModel* m = (UrukModel*)calloc(1, sizeof(UrukModel));
  if (!m) die("uruk: out of memory");
  int cap = 8;
  m->fields = (UrukField*)calloc((size_t)cap, sizeof(UrukField));
  if (!m->fields) die("uruk: out of memory");
  m->name = uruk_strdup(name);
  m->table = (UrukTable*)calloc(1, sizeof(UrukTable));
  if (!m->table) die("uruk: out of memory");
  pthread_mutex_init(&m->mu, 0);
  /* the whole schema is checked before the model becomes visible */
  int has_owner = 0;
  char buf[256];
  buf[0] = 0;
  for (uint64_t i = 0; i < s->cap && !buf[0]; i++) {
    if (s->st[i] != 1) continue;
    const char* fn = uruk_cstr(s->keys[i]);
    const char* ft = uruk_cstr(s->vals[i]);
    int is_ref = !strncmp(ft, "ref:", 4);
    int tag = uruk_type_tag(ft);
    if (is_ref && !uruk_ident_ok(ft + 4)) snprintf(buf, sizeof(buf), "model %s: field '%s' has an invalid reference target", name, fn);
    else if (!*fn) snprintf(buf, sizeof(buf), "model %s: a field needs a name", name);
    else if (!uruk_ident_ok(fn)) snprintf(buf, sizeof(buf), "model %s: field name '%s' must be an identifier of at most 63 characters", name, fn);
    else if (!strcmp(fn, "id") || !strcmp(fn, "revision"))
      snprintf(buf, sizeof(buf), "model %s: '%s' is implicit (the key and the revision) and cannot be declared", name, fn);
    else if (uruk_model_field(m, fn) >= 0) snprintf(buf, sizeof(buf), "model %s: field '%s' is declared twice", name, fn);
    else if (tag < 0) snprintf(buf, sizeof(buf), "model %s: field '%s' has unknown type '%s' (int, str, float, bool)", name, fn, ft);
    else {
      if (m->nfields == cap) {
        cap *= 2;
        UrukField* nf = (UrukField*)realloc(m->fields, (size_t)cap * sizeof(UrukField));
        if (!nf) die("uruk: out of memory");
        m->fields = nf;
      }
      m->fields[m->nfields].name = uruk_strdup(fn);
      m->fields[m->nfields].type = uruk_strdup(ft);
      m->fields[m->nfields].tag = tag;
      m->fields[m->nfields].ref_model = is_ref ? uruk_strdup(ft + 4) : 0;
      if (!strcmp(fn, "owner")) {
        has_owner = 1;
        if (tag != URK_INT) snprintf(buf, sizeof(buf), "model %s: an 'owner' field is an int (the principal's id)", name);
      }
      m->nfields++;
    }
  }
  if (buf[0]) {
    uruk_model_free(m);
    uruk_fail("%s", buf);
  }
  m->has_owner = has_owner;
  m->owner_field = has_owner ? uruk_model_field(m, "owner") : -1;
  pthread_mutex_lock(&uruk_mu);
  int full = uruk_nmodels >= 64;
  int taken = uruk_model_find(name) != 0;
  if (!full && !taken) uruk_models[uruk_nmodels++] = m;
  pthread_mutex_unlock(&uruk_mu);
  if (full || taken) {
    uruk_model_free(m);
    uruk_fail(full ? "model: too many models (64)" : "model: '%s' is registered twice", name);
  }
}

/* ================= values at the boundary ================= */
static void uruk_value_clear(UrukValue* v) {
  if (v->tag == URK_STR) free(v->s);
  v->s = 0;
}
static int uruk_value_is(const UrukValue* v, int tag) { return v->tag == tag && (tag != URK_STR || v->s != 0); }
/* whether a handler's value is a value of the field's type */
static int uruk_cell_is(int tag, Cell c) {
  if (tag == URK_INT) return c.tag == T_INT;
  if (tag == URK_BOOL) return c.tag == T_BOOL;
  if (tag == URK_FLOAT) return c.tag == T_FLOAT || c.tag == T_INT;
  return uruk_is_str(c);
}
/* a handler's value as a store value of a field's type: 0 when it is not
   one (a string that is memory-forsaken answers 0 too, and `*oom` says so) */
static int uruk_value_from_cell(int tag, Cell c, UrukValue* v, int* oom) {
  memset(v, 0, sizeof(*v));
  v->tag = tag;
  if (tag == URK_INT) { if (c.tag != T_INT) return 0; v->i = c.i; return 1; }
  if (tag == URK_BOOL) { if (c.tag != T_BOOL) return 0; v->i = c.i; return 1; }
  if (tag == URK_FLOAT) {
    if (c.tag == T_FLOAT) v->f = uf_fbits(c.i);
    else if (c.tag == T_INT) v->f = (double)c.i;
    else return 0;
    return 1;
  }
  if (!uruk_is_str(c)) return 0;
  const char* s = uruk_cstr(c);
  v->s = uruk_dupn(s, strlen(s));
  if (!v->s) *oom = 1;
  return v->s != 0;
}
/* the type's own value for a record that does not exist yet */
static int uruk_value_empty(int tag, UrukValue* v) {
  memset(v, 0, sizeof(*v));
  v->tag = tag;
  if (tag == URK_STR) v->s = uruk_dupn("", 0);
  return uruk_value_is(v, tag);
}
/* a store value as a fresh cell in the request's context */
static Cell uruk_value_cell(UrukReq* r, const UrukValue* v) {
  if (v->tag == URK_INT) return uruk_int((long long)v->i);
  if (v->tag == URK_FLOAT) return uf_mkf(v->f);
  if (v->tag == URK_BOOL) return uruk_bool(v->i);
  return uruk_req_str(r, v->s);
}
/* what a cell is, for a message */
static const char* uruk_cell_name(Cell c) {
  if (c.tag == T_INT) return "int";
  if (uruk_is_str(c)) return "str";
  if (c.tag == T_FLOAT) return "float";
  if (c.tag == T_BOOL) return "bool";
  if (c.tag == T_PTR && !c.i) return "null";
  return c.tag == T_FN ? "a label" : "another type";
}
static const char* uruk_tag_name(int tag) {
  return tag == URK_INT ? "int" : tag == URK_FLOAT ? "float" : tag == URK_BOOL ? "bool" : "str";
}

/* ================= rows ================= */
/* every accessor runs with the model's lock held */
static UrukRow* uruk_row_find(UrukModel* m, long long id) {
  UrukTable* t = m->table;
  for (int i = 0; i < t->n; i++)
    if (t->rows[i].id == id) return &t->rows[i];
  return 0;
}
/* a new record at revision 1; 0 when memory ran out (nothing changed) */
static UrukRow* uruk_row_create(UrukModel* m, long long id, long long uid) {
  UrukTable* t = m->table;
  UrukValue* vals = (UrukValue*)calloc((size_t)m->nfields ? (size_t)m->nfields : 1, sizeof(UrukValue));
  if (!vals) return 0;
  for (int f = 0; f < m->nfields; f++) {
    vals[f].tag = m->fields[f].tag;
    if (vals[f].tag == URK_STR) vals[f].s = uruk_dupn("", 0);
    if (m->has_owner && f == m->owner_field) vals[f].i = uid;
    if (!uruk_value_is(&vals[f], vals[f].tag)) {
      while (f >= 0) uruk_value_clear(&vals[f--]);
      free(vals);
      return 0;
    }
  }
  if (t->n == t->cap) {
    int ncap = t->cap ? t->cap * 2 : 16;
    UrukRow* nr = (UrukRow*)realloc(t->rows, (size_t)ncap * sizeof(UrukRow));
    if (!nr) {
      for (int f = 0; f < m->nfields; f++) uruk_value_clear(&vals[f]);
      free(vals);
      return 0;
    }
    t->rows = nr;
    t->cap = ncap;
  }
  t->rows[t->n].id = id;
  t->rows[t->n].revision = 1;
  t->rows[t->n].vals = vals;
  UrukRow* row = &t->rows[t->n++];
  uruk_sup_state_touch();
  return row;
}
/* undo a creation of this commit (its row is empty: no value was applied) */
static void uruk_row_forget(UrukModel* m, long long id) {
  UrukTable* t = m->table;
  for (int i = 0; i < t->n; i++) {
    if (t->rows[i].id != id) continue;
    for (int f = 0; f < m->nfields; f++) uruk_value_clear(&t->rows[i].vals[f]);
    free(t->rows[i].vals);
    t->rows[i] = t->rows[t->n - 1];
    t->n--;
    uruk_sup_state_touch();
    return;
  }
}
/* a row's state, without its values: nothing here is allocated, so a
   refusal after it has nothing to skip */
typedef struct UrukRowInfo { int exists; long long revision; int64_t owner; } UrukRowInfo;
static void uruk_row_info(UrukModel* m, long long id, UrukRowInfo* info) {
  memset(info, 0, sizeof(*info));
  pthread_mutex_lock(&m->mu);
  UrukRow* r = uruk_row_find(m, id);
  if (r) {
    info->exists = 1;
    info->revision = r->revision;
    if (m->has_owner) info->owner = r->vals[m->owner_field].i;
  }
  pthread_mutex_unlock(&m->mu);
}
/* one field's value, as the caller's copy (it calls uruk_value_clear).
   Answers 0 when memory ran out. */
static int uruk_row_value(UrukModel* m, long long id, int field, UrukValue* v) {
  memset(v, 0, sizeof(*v));
  v->tag = m->fields[field].tag;
  pthread_mutex_lock(&m->mu);
  UrukRow* r = uruk_row_find(m, id);
  int ok = 1;
  if (r) {
    if (v->tag == URK_STR && r->vals[field].s) v->s = uruk_dupn(r->vals[field].s, strlen(r->vals[field].s));
    else *v = r->vals[field];
    ok = uruk_value_is(v, v->tag);
  }
  pthread_mutex_unlock(&m->mu);
  return r ? ok : 0;
}
/* the owner rule: a model with an `owner` field shows and changes a row
   only to that principal */
static void uruk_authorize(UrukReq* r, UrukModel* m, int64_t owner, long long id) {
  if (m->has_owner && (!r->uid || owner != (int64_t)r->uid)) uruk_reject(403, "%s %lld: not yours", m->name, id);
}
/* "Model.field": the model and the field's index. Dies on an unknown model
   or field: a program error, not the request's. */
static int uruk_ref(const char* text, UrukModel** mout) {
  const char* dot = strchr(text, '.');
  if (!dot || dot == text || !dot[1]) uruk_fail("'%s' is not a model field (write it as Model.field)", text);
  char mname[128];
  snprintf(mname, sizeof(mname), "%.*s", (int)(dot - text), text);
  UrukModel* m = uruk_model_find(mname);
  if (!m) uruk_fail("unknown model '%s'", mname);
  int f = uruk_model_field(m, dot + 1);
  if (f < 0) uruk_fail("model %s has no field '%s'", m->name, dot + 1);
  *mout = m;
  return f;
}

/* ================= what a request knows ================= */
static UrukSeen* uruk_req_seen(UrukReq* r, UrukModel* m, long long id) {
  for (int i = 0; i < r->nseen; i++)
    if (r->seen[i].m == m && r->seen[i].id == id) return &r->seen[i];
  return 0;
}
/* note (model, row) read at `revision`: the latest the request knows, and
   what a successful request leaves in the session. The revision the
   request began with stays — a write runs against that one (what the
   principal was shown: an action's own later read cannot move it, or a
   stale draft would overwrite what the read just saw). */
static void uruk_req_note(UrukReq* r, UrukModel* m, long long id, long long revision) {
  UrukSeen* s = uruk_req_seen(r, m, id);
  if (s) {
    s->revision = revision;
    s->current = 1;
    if (r->route) snprintf(s->route, sizeof s->route, "%s", r->route->pattern);
    return;
  }
  if (r->nseen == URUK_REQ_SEEN) uruk_fail("too many records in one request (%d)", URUK_REQ_SEEN);
  s = &r->seen[r->nseen++];
  s->m = m;
  s->id = id;
  s->revision = revision;
  s->at_start = -1;
  s->current = 1;
  if (r->route) snprintf(s->route, sizeof s->route, "%s", r->route->pattern);
}
/* mark a row the request has just written, even when it was already in the
   session's inherited revision set. */
static void uruk_req_touch(UrukReq* r, UrukModel* m, long long id) {
  UrukSeen* s = uruk_req_seen(r, m, id);
  if (s) s->current = 1;
}

/* ================= event-stream authorization scope =================
   A job submitted from a handler carries the rows that handler actually read
   or wrote in this request. A stream subscription carries the rows its page
   can currently reach. Before a frame is published, the job's scope is
   checked against the stream's scope and against the row's current owner, so
   a revoked viewer cannot keep receiving a result through an old stream. */
/* Validate the complete encoding before using it as an authorization
   boundary.  In particular, an overlong or unterminated token must not be
   mistaken for the end of a scope and silently ignored. */
static int uruk_scope_valid(const char* scope) {
  if (!scope || !*scope) return 1;
  const char* p = scope;
  while (*p) {
    const char* e = strchr(p, ';');
    if (!e) return 0;
    size_t n = (size_t)(e - p) + 1;
    if (n >= 192) return 0;
    char token[192];
    memcpy(token, p, n);
    token[n] = 0;
    char* hash = strrchr(token, '#');
    if (!hash || hash == token || !hash[1] || hash[1] == ';') return 0;
    *hash = 0;
    if (!uruk_ident_ok(token)) return 0;
    char* end = 0;
    errno = 0;
    long long id = strtoll(hash + 1, &end, 10);
    if (errno || end == hash + 1 || !end || *end != ';' || id <= 0) return 0;
    char canonical[32];
    snprintf(canonical, sizeof canonical, "%lld;", id);
    if (strcmp(hash + 1, canonical) != 0) return 0;
    p = e + 1;
  }
  return 1;
}
static int uruk_scope_token(const char** p, char* out, size_t outn) {
  const char* s = *p;
  if (!s || !*s) return 0;
  const char* e = strchr(s, ';');
  /* A token without its terminator is malformed, not a prefix of a valid
     one.  Failing closed here is safer than letting a partial token match
     or merge. */
  if (!e) return 0;
  size_t n = (size_t)(e - s) + 1;
  if (n >= outn) return 0;
  memcpy(out, s, n);
  out[n] = 0;
  *p = e ? e + 1 : s + strlen(s);
  return 1;
}
/* Tokens are whole `Model#id;` entries.  A substring match is unsafe:
   `XNote#1;` would otherwise make a later `Note#1;` token look present and
   a scope merge could silently drop the row that must be reauthorized. */
static int uruk_scope_has(const char* scope, const char* token) {
  if (!uruk_scope_valid(scope)) return 0;
  const char* p = scope;
  char candidate[192];
  while (uruk_scope_token(&p, candidate, sizeof candidate))
    if (strcmp(candidate, token) == 0) return 1;
  return 0;
}
static int uruk_scope_subset(const char* stream, const char* job) {
  if (!uruk_scope_valid(stream) || !uruk_scope_valid(job)) return 0;
  const char* p = job ? job : "";
  char token[192];
  while (uruk_scope_token(&p, token, sizeof token))
    if (!uruk_scope_has(stream, token)) return 0;
  return 1;
}
static int uruk_scope_merge_into(const char* a, const char* b, char* out, size_t outn) {
  if (!outn) return 0;
  out[0] = 0;
  if (!uruk_scope_valid(a) || !uruk_scope_valid(b)) return 0;
  size_t used = 0;
  if (a) {
    size_t n = strlen(a);
    if (n >= outn) return 0;
    memcpy(out, a, n);
    out[n] = 0;
    used = n;
  }
  const char* p = b ? b : "";
  char token[192];
  while (uruk_scope_token(&p, token, sizeof token)) {
    if (uruk_scope_has(out, token)) continue;
    size_t n = strlen(token);
    if (used + n >= outn) return 0;
    memcpy(out + used, token, n);
    used += n;
    out[used] = 0;
  }
  return 1;
}
/* Build the scope of rows a session has actually seen.  The event stream
   uses this as the outer boundary: a job may publish only when every row
   named by its scope is also in the stream's seen-row scope, and every such
   row still belongs to the stream's principal. */
static void uruk_scope_into_seen(const UrukSeen* seen, int n, char* out, size_t outn) {
  if (!outn) return;
  out[0] = 0;
  size_t used = 0;
  for (int i = 0; i < n; i++) {
    char token[192];
    int w = snprintf(token, sizeof token, "%s#%lld;", seen[i].m->name, seen[i].id);
    if (w < 0 || (size_t)w >= sizeof token) continue;
    if (uruk_scope_has(out, token)) continue;
    size_t len = strlen(token);
    if (used + len >= outn) break;
    memcpy(out + used, token, len);
    used += len;
    out[used] = 0;
  }
}
static int uruk_scope_authorized(long long uid, const char* scope) {
  if (!uruk_scope_valid(scope)) return 0;
  const char* p = scope ? scope : "";
  char token[192];
  while (uruk_scope_token(&p, token, sizeof token)) {
    char* hash = strrchr(token, '#');
    if (!hash) return 0;
    *hash = 0;
    char* end = 0;
    long long id = strtoll(hash + 1, &end, 10);
    if (end == hash + 1 || !end || *end != ';') return 0;
    UrukModel* m = uruk_model_find(token);
    if (!m) return 0;
    UrukRowInfo info;
    uruk_row_info(m, id, &info);
    if (!info.exists) return 0;
    if (m->has_owner && info.owner != (int64_t)uid) return 0;
  }
  return 1;
}
static int uruk_scope_cmp(const void* a, const void* b) {
  const UrukSeen* x = *(UrukSeen* const*)a;
  const UrukSeen* y = *(UrukSeen* const*)b;
  int c = strcmp(x->m->name, y->m->name);
  if (c) return c;
  return x->id < y->id ? -1 : x->id > y->id ? 1 : 0;
}
static void uruk_req_scope_into(UrukReq* r, char* out, size_t outn) {
  if (!outn) return;
  out[0] = 0;
  if (!r) return;
  UrukSeen* current[URUK_REQ_SEEN];
  int n = 0;
  for (int i = 0; i < r->nseen; i++)
    if (r->seen[i].current) current[n++] = &r->seen[i];
  qsort(current, (size_t)n, sizeof current[0], uruk_scope_cmp);
  size_t used = 0;
  int i = 0;
  for (; i < n && used + 1 < outn; i++) {
    if (i && current[i - 1]->m == current[i]->m && current[i - 1]->id == current[i]->id) continue;
    int w = snprintf(out + used, outn - used, "%s#%lld;", current[i]->m->name, current[i]->id);
    if (w < 0 || (size_t)w >= outn - used) {
      /* Never turn an incomplete scope into an empty or valid prefix: an
         authorization check must fail closed when the buffer is too small. */
      out[0] = '\x1f';
      if (outn > 1) out[1] = 0;
      return;
    }
    used += (size_t)w;
  }
  if (i < n) {
    out[0] = '\x1f';
    if (outn > 1) out[1] = 0;
  }
}

/* the revision a write to (model, row) runs against: the one the principal
   was shown when the request began, else the request's own read */
static long long uruk_req_expected(UrukSeen* s) { return s->at_start >= 0 ? s->at_start : s->revision; }

/* ================= `read` and `write` ================= */
/* `read` — input opname → value: an authorized model field (input: the
   record id), or a registered read-only worker operation (jobs.c). The
   record id is a positive integer. A record that does not exist yet reads
   as its field's own value (an empty text is a value); the first write
   creates it. */
/* Read one model field in the current request. The returned cell is rooted
   in the request before it is returned to a batch or pushed to the stack. */
static Cell uruk_read_one(UrukReq* r, Cell in, Cell opc) {
  const char* op = uruk_cstr(opc);
  if (!r) uruk_fail("read: a model field is only inside a handler (a worker step reads a worker operation)");
  uruk_req_keep(r, opc);
  UrukModel* m = 0;
  int field = uruk_ref(op, &m);
  if (in.tag != T_INT) uruk_reject(400, "read %s: the record id is a positive integer, not %s", op, uruk_cell_name(in));
  long long id = in.i;
  if (id <= 0) uruk_reject(400, "read %s: the record id is a positive integer, not %lld", op, id);
  UrukRowInfo info;
  uruk_row_info(m, id, &info);
  if (info.exists) uruk_authorize(r, m, info.owner, id);
  uruk_req_note(r, m, id, info.revision);
  /* A staged write is part of the same unit of work. Later reads in the
     action see the newest pending value, while commit still validates the
     original expected revision. */
  for (int i = r->nwrites; i-- > 0;) {
    UrukWrite* w = &r->writes[i];
    if (w->m == m && w->id == id && w->field == field) return uruk_value_cell(r, &w->v);
  }
  UrukValue v;
  if (!info.exists) {
    if (!uruk_value_empty(m->fields[field].tag, &v)) die("uruk: out of memory");
  } else if (!uruk_row_value(m, id, field, &v)) {
    die("uruk: out of memory");
  }
  Cell out = uruk_value_cell(r, &v);
  uruk_value_clear(&v);
  return out;
}

static void op_uruk_read(Ctx* cx) {
  uruk_sup_require_channel(URUK_SUP_OP_READ, "read");
  UrukReq* r = uruk_req;
  Cell opc = pop(cx), in = pop(cx);
  const char* op = uruk_cstr(opc);
  if (!strchr(op, '.')) {
    uruk_worker_read(cx, in, opc);
    return;
  }
  pushc(cx, uruk_read_one(r, in, opc));
}

static void op_uruk_urfield(Ctx* cx) {
  uruk_sup_require_channel(URUK_SUP_OP_READ, "urfield");
  UrukReq* r = uruk_req;
  Cell opc = pop(cx), in = pop(cx);
  if (!strchr(uruk_cstr(opc), '.')) uruk_fail("urfield: expected a Model.field string");
  pushc(cx, uruk_read_one(r, in, opc));
}

static void op_uruk_urinvoke(Ctx* cx) {
  uruk_sup_require_channel(URUK_SUP_OP_READ, "urinvoke");
  Cell opc = pop(cx), in = pop(cx);
  if (strchr(uruk_cstr(opc), '.')) uruk_fail("urinvoke: expected a registered worker operation name");
  uruk_worker_read(cx, in, opc);
}

/* A read descriptor is { "id": int, "field": "Model.field" }. A two-item
   list [id, field] is accepted as a compact alternative. No descriptor is a
   capability: every item is authorized and revision-checked when resolved. */
static int uruk_read_descriptor(Cell d, Cell* id, Cell* field) {
  if (uruk_as_map(d)) return uruk_map_get(d, "id", id) && uruk_map_get(d, "field", field);
  Dyn* l = uruk_as_list(d);
  if (l && l->len == 2) {
    *id = l->data[0];
    *field = l->data[1];
    return 1;
  }
  return 0;
}

static void op_uruk_urfields(Ctx* cx) {
  uruk_sup_require_channel(URUK_SUP_OP_READ, "urfields");
  UrukReq* r = uruk_req;
  if (!r) uruk_fail("urfields: only inside a handler");
  Cell listc = pop(cx);
  Dyn* inputs = uruk_as_list(listc);
  if (!inputs) uruk_reject(400, "urfields: expected a list of read descriptors");
  uruk_req_keep(r, listc);
  Dyn* out = uf_dyn_new(inputs->len ? inputs->len : 1);
  UF_PROTECT(&out);
  Cell outc = uf_mkp(out);
  uruk_req_keep(r, outc);
  for (uint64_t i = 0; i < inputs->len; i++) {
    Cell id, field;
    if (!uruk_read_descriptor(inputs->data[i], &id, &field) || !uruk_is_str(field) || !strchr(uruk_cstr(field), '.')) {
      uruk_reject(400, "urfields: item %llu needs {id field} with a Model.field string", (unsigned long long)i);
    }
    Cell value = uruk_read_one(r, id, field);
    uruk_req_keep(r, value);
    uf_dyn_push(&out, value);
  }
  UF_UNPROTECT();
  pushc(cx, outc);
}

/* `write` — record id, field path, value → : validate the change and stage
   it in the action's transaction. The write is marked with the revision
   the request first knew the row at — the one the principal was shown —
   and the commit refuses it when the row has moved on (a revision
   conflict). A row the request never came to know cannot be written: read
   it first. */
static void uruk_stage_write(UrukReq* r, Cell idc, Cell opc, Cell v) {
  if (!r) uruk_fail("write: only inside a handler");
  if (!r->in_action) uruk_reject(405, "write: a change needs an action (a GET handler may only read)");
  uruk_req_keep(r, opc);
  uruk_req_keep(r, v);
  const char* op = uruk_cstr(opc);
  UrukModel* m = 0;
  int field = uruk_ref(op, &m);
  if (idc.tag != T_INT) uruk_reject(400, "write %s: the record id is a positive integer, not %s", op, uruk_cell_name(idc));
  long long id = idc.i;
  if (id <= 0) uruk_reject(400, "write %s: the record id is a positive integer, not %lld", op, id);
  int tag = m->fields[field].tag;
  if (!uruk_cell_is(tag, v)) uruk_reject(400, "write %s: expected %s, got %s", op, uruk_tag_name(tag), uruk_cell_name(v));
  UrukRowInfo info;
  uruk_row_info(m, id, &info);
  if (info.exists) uruk_authorize(r, m, info.owner, id);
  UrukSeen* s = uruk_req_seen(r, m, id);
  if (!s) {
    if (info.exists) uruk_reject(428, "write %s %lld: it was not read in the page this action was invoked from — load the page, then save again", m->name, id);
    uruk_req_note(r, m, id, 0);
    s = uruk_req_seen(r, m, id);
  }
  uruk_req_touch(r, m, id);
  if (r->nwrites == URUK_REQ_WRITES) uruk_fail("write: too many writes in one action (%d)", URUK_REQ_WRITES);
  int oom = 0;
  UrukValue val;
  if (!uruk_value_from_cell(tag, v, &val, &oom)) die("uruk: out of memory");
  r->writes[r->nwrites].m = m;
  r->writes[r->nwrites].field = field;
  r->writes[r->nwrites].id = id;
  r->writes[r->nwrites].expected = uruk_req_expected(s);
  r->writes[r->nwrites].v = val;
  r->nwrites++;
}

static void op_uruk_write(Ctx* cx) {
  uruk_sup_require_channel(URUK_SUP_OP_WRITE, "write");
  Cell v = pop(cx), opc = pop(cx), idc = pop(cx);
  uruk_stage_write(uruk_req, idc, opc, v);
}

static int uruk_write_descriptor(Cell d, Cell* id, Cell* field, Cell* value) {
  if (uruk_as_map(d)) return uruk_map_get(d, "id", id) && uruk_map_get(d, "field", field) && uruk_map_get(d, "value", value);
  Dyn* l = uruk_as_list(d);
  if (l && l->len == 3) {
    *id = l->data[0];
    *field = l->data[1];
    *value = l->data[2];
    return 1;
  }
  return 0;
}

static void op_uruk_urwrites(Ctx* cx) {
  uruk_sup_require_channel(URUK_SUP_OP_WRITE, "urwrites");
  UrukReq* r = uruk_req;
  if (!r) uruk_fail("urwrites: only inside a handler");
  Cell listc = pop(cx);
  Dyn* inputs = uruk_as_list(listc);
  if (!inputs) uruk_reject(400, "urwrites: expected a list of write descriptors");
  uruk_req_keep(r, listc);
  for (uint64_t i = 0; i < inputs->len; i++) {
    Cell id, field, value;
    if (!uruk_write_descriptor(inputs->data[i], &id, &field, &value) || !uruk_is_str(field)) {
      uruk_reject(400, "urwrites: item %llu needs {id field value}", (unsigned long long)i);
    }
    uruk_stage_write(r, id, field, value);
  }
}

static void op_uruk_urlink(Ctx* cx) {
  uruk_sup_require_channel(URUK_SUP_OP_WRITE, "urlink");
  UrukReq* r = uruk_req;
  if (!r) uruk_fail("urlink: only inside a handler");
  if (!r->in_action) uruk_reject(405, "urlink: a change needs an action");
  Cell target = pop(cx), fieldc = pop(cx), source = pop(cx);
  uruk_req_keep(r, fieldc);
  if (source.tag != T_INT || source.i <= 0 || target.tag != T_INT || target.i <= 0) {
    uruk_reject(400, "urlink: source and target ids must be positive integers");
  }
  UrukModel* sm = 0;
  int sf = uruk_ref(uruk_cstr(fieldc), &sm);
  UrukField* field = &sm->fields[sf];
  if (!field->ref_model) uruk_reject(400, "urlink: %s is not a ref:Model field", uruk_cstr(fieldc));
  UrukModel* tm = uruk_model_find(field->ref_model);
  if (!tm) uruk_reject(400, "urlink: unknown target model '%s'", field->ref_model);
  UrukRowInfo info;
  uruk_row_info(tm, target.i, &info);
  int staged = 0;
  for (int i = 0; i < r->nwrites; i++) {
    if (r->writes[i].m == tm && r->writes[i].id == target.i) { staged = 1; break; }
  }
  if (!info.exists && !staged) uruk_reject(404, "urlink: target %s %lld does not exist", tm->name, target.i);
  if (info.exists) {
    uruk_authorize(r, tm, info.owner, target.i);
    uruk_req_note(r, tm, target.i, info.revision);
  }
  uruk_stage_write(r, source, fieldc, target);
}

/* ================= durable commit support (durable.c) ================= */
typedef struct UrukModelBackup UrukModelBackup;
static int uruk_store_tx_begin(void);
static int uruk_store_tx_commit(void);
static void uruk_store_tx_rollback(void);
static UrukModelBackup* uruk_store_backup(int* count);
static void uruk_store_backup_free(UrukModelBackup* backups, int n);
static void uruk_store_restore(UrukModelBackup* backups, int n);
static int uruk_store_persist_row(UrukModel* m, long long id);
static int uruk_jobs_need(void);
static int uruk_jobs_commit_req(UrukReq* r);

/* ================= commit ================= */
/* Apply a request's staged writes — all or none. Every expectation is
   checked under the models' locks before anything changes: a row must be
   at the revision the request knew it (a row that does not exist yet is
   revision 0), and the principal must still own it. Returns 0 when the
   writes are applied, else the status to answer, with the reason in `*msg`
   (the caller frees it). Nothing fails under a lock: memory running out
   leaves the store untouched and answers 500. `*changed` receives the
   number of rows the writes changed. */
static int uruk_commit(UrukReq* r, char** msg, int* changed) {
  *msg = 0;
  *changed = 0;
  /* the models to lock, in address order: every other path holds one model
     lock at a time, so this order cannot close a cycle */
  UrukModel* ms[64];
  int nm = 0;
  for (int i = 0; i < r->nwrites; i++) {
    int known = 0;
    for (int k = 0; k < nm; k++) known |= ms[k] == r->writes[i].m;
    if (!known) ms[nm++] = r->writes[i].m;
  }
  for (int a = 1; a < nm; a++) {
    UrukModel* x = ms[a];
    int b = a;
    while (b > 0 && ms[b - 1] > x) { ms[b] = ms[b - 1]; b--; }
    ms[b] = x;
  }
  /* the copies that become the rows' own values */
  UrukValue mine[URUK_REQ_WRITES];
  int oom = 0;
  for (int i = 0; i < r->nwrites; i++) {
    mine[i] = r->writes[i].v;
    mine[i].s = 0;
    if (mine[i].tag == URK_STR) {
      mine[i].s = uruk_dupn(r->writes[i].v.s, strlen(r->writes[i].v.s));
      oom |= mine[i].s == 0;
    }
  }
  if (oom) {
    for (int i = 0; i < r->nwrites; i++) uruk_value_clear(&mine[i]);
    *msg = uruk_strdup("out of memory");
    return 500;
  }
  int durable = getenv("URUK_DB") != 0;
  int with_jobs = r->nsubs > 0;
  int transaction = durable || with_jobs;
  UrukModelBackup* backups = 0;
  int nbackups = 0;
  if (with_jobs && !uruk_jobs_need()) {
    for (int i = 0; i < r->nwrites; i++) uruk_value_clear(&mine[i]);
    *msg = uruk_strdup("the jobs ledger is unavailable; the action was not committed");
    return 500;
  }
  if (transaction) {
    if (uruk_store_tx_begin() != 0) {
      for (int i = 0; i < r->nwrites; i++) uruk_value_clear(&mine[i]);
      *msg = uruk_strdup("the jobs ledger is unavailable; the action was not committed");
      return 500;
    }
    backups = uruk_store_backup(&nbackups);
    if (!backups && nm) {
      uruk_store_tx_rollback();
      for (int i = 0; i < r->nwrites; i++) uruk_value_clear(&mine[i]);
      *msg = uruk_strdup("out of memory");
      return 500;
    }
  }
  for (int k = 0; k < nm; k++) pthread_mutex_lock(&ms[k]->mu);
  int status = 0;
  char buf[256];
  buf[0] = 0;
  /* 1. every expectation holds */
  for (int i = 0; i < r->nwrites && !status; i++) {
    UrukWrite* w = &r->writes[i];
    UrukRow* row = uruk_row_find(w->m, w->id);
    long long expected = w->expected;
    if (!row && expected != 0) {
      status = 409;
      snprintf(buf, sizeof(buf), "%s %lld no longer exists", w->m->name, w->id);
    } else if (row && row->revision != expected) {
      status = 409;
      snprintf(buf, sizeof(buf), "revision conflict: %s %lld changed since it was read — reload and retry", w->m->name, w->id);
    } else if (row && w->m->has_owner && (!r->uid || row->vals[w->m->owner_field].i != (int64_t)r->uid)) {
      status = 403;
      snprintf(buf, sizeof(buf), "%s %lld: not yours", w->m->name, w->id);
    }
  }
  /* 2. the rows that do not exist yet */
  struct { UrukModel* m; long long id; } made[URUK_REQ_WRITES];
  int nmade = 0;
  for (int i = 0; i < r->nwrites && !status && !oom; i++) {
    UrukWrite* w = &r->writes[i];
    int before = w->m->table->n;
    if (!uruk_row_find(w->m, w->id) && !uruk_row_create(w->m, w->id, r->uid)) oom = 1;
    else if (w->m->table->n != before) {
      made[nmade].m = w->m;
      made[nmade].id = w->id;
      nmade++;
    }
  }
  if (oom)
    for (int k = nmade - 1; k >= 0; k--) uruk_row_forget(made[k].m, made[k].id);
  /* 3. the values, and one revision step per row: the request then knows
        each written row at its new revision */
  UrukValue old[URUK_REQ_WRITES];
  int nold = 0;
  if (!status && !oom) {
    for (int i = 0; i < r->nwrites; i++) {
      UrukWrite* w = &r->writes[i];
      UrukRow* row = uruk_row_find(w->m, w->id);
      int first = 1;
      for (int k = 0; k < i; k++) first &= r->writes[k].m != w->m || r->writes[k].id != w->id;
      old[nold++] = row->vals[w->field];
      row->vals[w->field] = mine[i];
      mine[i].s = 0;
      if (first) {
        row->revision++;
        uruk_req_seen(r, w->m, w->id)->revision = row->revision; /* the request now knows the row at its new revision */
        (*changed)++;
      }
    }
    /* Persist once per row, after every field in this action has landed.
       Persisting inside the field loop would save only the first field when
       one action writes several columns of the same record. */
    if (durable) {
      for (int i = 0; i < r->nwrites && !status; i++) {
        int first = 1;
        for (int k = 0; k < i; k++) first &= r->writes[k].m != r->writes[i].m || r->writes[k].id != r->writes[i].id;
        if (first && uruk_store_persist_row(r->writes[i].m, r->writes[i].id) != 0) {
          status = 500;
          snprintf(buf, sizeof(buf), "could not persist model row");
        }
      }
    }
  }
  if (transaction) {
    if (!status && !oom && with_jobs && uruk_jobs_commit_req(r) != 0) {
      status = 500;
      snprintf(buf, sizeof(buf), "could not commit staged jobs");
    }
    if (!status && !oom) {
      if (uruk_store_tx_commit() != 0) {
        status = 500;
        snprintf(buf, sizeof(buf), "could not commit the action transaction");
      } else if (with_jobs) {
        r->jobs_committed = 1;
      }
    }
    if (status || oom) {
      uruk_store_tx_rollback();
      uruk_store_restore(backups, nbackups);
      backups = 0;
    }
    uruk_store_backup_free(backups, nbackups);
  }
  for (int k = nm - 1; k >= 0; k--) pthread_mutex_unlock(&ms[k]->mu);
  for (int i = 0; i < r->nwrites; i++) uruk_value_clear(&mine[i]);
  /* old[] owns the displaced values on both paths.  The durable restore
     installs deep backups; it does not free these displaced originals. */
  for (int i = 0; i < nold; i++) uruk_value_clear(&old[i]);
  if (status || oom) {
    *msg = uruk_strdup(status ? buf : "out of memory");
    return status ? status : 500;
  }
  if (*changed || r->jobs_committed) uruk_sup_state_touch();
  return 0;
}
