/* uruk core — host state, the per-request record, and small helpers.
   Compiled into the program right after the Nmerkar runtime (SPEC
   "Extensions"): everything here may use the runtime's internals. */

#include <stdarg.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <sys/time.h>
#include <sys/random.h>

typedef struct UrukModel UrukModel;
typedef struct UrukReq UrukReq;
typedef struct UrukRoute UrukRoute;
typedef struct UrukSession UrukSession;

/* ================= configuration (environment) ================= */
static const char* uruk_env(const char* name, const char* dflt) {
  const char* v = getenv(name);
  return (v && *v) ? v : dflt;
}

/* ================= C strings ================= */
/* The store's data and everything the host keeps between requests is
   malloc'd memory, not cells. `uruk_dupn` answers 0 when memory runs out;
   the others die. Code that holds a lock uses only uruk_dupn: a handler's
   die is contained and the process serves on, so a lock held across one
   would never be released. */
static char* uruk_dupn(const char* s, size_t n) {
  char* p = (char*)malloc(n + 1);
  if (!p) return 0;
  memcpy(p, s, n);
  p[n] = 0;
  return p;
}
static char* uruk_strndup(const char* s, size_t n) {
  char* p = uruk_dupn(s, n);
  if (!p) die("uruk: out of memory");
  return p;
}
static char* uruk_strdup(const char* s) { return uruk_strndup(s, strlen(s)); }
static char* uruk_fmt(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char* p = 0;
  if (vasprintf(&p, fmt, ap) < 0) die("uruk: out of memory");
  va_end(ap);
  return p;
}
/* ================= a growable byte buffer ================= */
/* text a response is assembled in (the host's memory, never a cell) */
typedef struct UrukBuf { char* p; size_t n, cap; } UrukBuf;
static void uruk_buf_add(UrukBuf* b, const char* s, size_t n) {
  if (b->n + n + 1 > b->cap) {
    size_t nc = b->cap ? b->cap : 256;
    while (b->n + n + 1 > nc) nc *= 2;
    char* np = (char*)realloc(b->p, nc);
    if (!np) die("uruk: out of memory");
    b->p = np;
    b->cap = nc;
  }
  memcpy(b->p + b->n, s, n);
  b->n += n;
  b->p[b->n] = 0;
}
static void uruk_buf_puts(UrukBuf* b, const char* s) { uruk_buf_add(b, s, strlen(s)); }
static void uruk_buf_printf(UrukBuf* b, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char* p = 0;
  if (vasprintf(&p, fmt, ap) < 0) die("uruk: out of memory");
  va_end(ap);
  uruk_buf_puts(b, p);
  free(p);
}
static char* uruk_buf_take(UrukBuf* b) {
  if (!b->p) return uruk_strdup("");
  char* p = b->p;
  b->p = 0;
  b->n = b->cap = 0;
  return p;
}
static void uruk_buf_free(UrukBuf* b) {
  free(b->p);
  b->p = 0;
  b->n = b->cap = 0;
}

/* Parse a complete signed decimal integer without going through a double.
   The tagged wire format uses this same range check on both sides. */
static int uruk_i64_decimal(const char* s, int64_t* out) {
  const unsigned char* p = (const unsigned char*)s;
  int neg = 0;
  if (*p == '-') { neg = 1; p++; }
  if (!isdigit(*p)) return 0;
  uint64_t limit = neg ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
  uint64_t value = 0;
  do {
    unsigned digit = (unsigned)(*p - '0');
    if (value > (limit - digit) / 10) return 0;
    value = value * 10 + digit;
    p++;
  } while (isdigit(*p));
  if (*p) return 0;
  if (neg) {
    if (value == (uint64_t)INT64_MAX + 1) *out = INT64_MIN;
    else *out = -(int64_t)value;
  } else *out = (int64_t)value;
  return 1;
}

/* Uruk's browser boundary cannot represent every int64 as a JSON number.
   Wrap only integers outside JavaScript's safe range; all other JSON text,
   including floats and small integers, stays byte-for-byte unchanged. */
static char* uruk_json_tag_ints(const char* json) {
  UrukBuf b;
  memset(&b, 0, sizeof(b));
  int in_string = 0, escaped = 0, changed = 0;
  size_t i = 0;
  while (json[i]) {
    char c = json[i];
    if (in_string) {
      uruk_buf_add(&b, &c, 1);
      i++;
      if (escaped) escaped = 0;
      else if (c == '\\') escaped = 1;
      else if (c == '"') in_string = 0;
      continue;
    }
    if (c == '"') {
      in_string = 1;
      uruk_buf_add(&b, &c, 1);
      i++;
      continue;
    }
    if (c == '-' || isdigit((unsigned char)c)) {
      size_t start = i, p = i;
      if (json[p] == '-') p++;
      size_t digits = p;
      while (isdigit((unsigned char)json[p])) p++;
      if (p == digits) {
        uruk_buf_add(&b, &c, 1);
        i++;
        continue;
      }
      if (json[p] == '.') {
        p++;
        while (isdigit((unsigned char)json[p])) p++;
      }
      if (json[p] == 'e' || json[p] == 'E') {
        p++;
        if (json[p] == '+' || json[p] == '-') p++;
        while (isdigit((unsigned char)json[p])) p++;
      }
      size_t end = p;
      int integer = 1;
      for (size_t k = start; k < end; k++) {
        if (!isdigit((unsigned char)json[k]) && !(k == start && json[k] == '-')) {
          integer = 0;
          break;
        }
      }
      if (integer && end - start < 64) {
        char token[64];
        memcpy(token, json + start, end - start);
        token[end - start] = 0;
        int64_t value;
        if (uruk_i64_decimal(token, &value) &&
            (value > 9007199254740991LL || value < -9007199254740991LL)) {
          uruk_buf_puts(&b, "{\"$i64\":\"");
          uruk_buf_add(&b, token, end - start);
          uruk_buf_puts(&b, "\"}");
          changed = 1;
          i = end;
          continue;
        }
      }
      uruk_buf_add(&b, json + start, end - start);
      i = end;
      continue;
    }
    uruk_buf_add(&b, &c, 1);
    i++;
  }
  if (!changed) {
    uruk_buf_free(&b);
    return 0;
  }
  return uruk_buf_take(&b);
}

static int uruk_ieq(const char* a, const char* b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    a++;
    b++;
  }
  return *a == *b;
}
static int uruk_starts(const char* s, const char* prefix) { return strncmp(s, prefix, strlen(prefix)) == 0; }
/* a JSON string literal (quoted, escaped) for the text `s` — the host's
   own JSON, in the host's memory (jobs.c and page.c both quote) */
static char* uruk_json_quote(const char* s) {
  size_t n = strlen(s);
  char* out = (char*)malloc(n * 6 + 3);
  if (!out) die("uruk: out of memory");
  size_t o = 0;
  out[o++] = '"';
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
    else if (c == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
    else if (c == '\r') { out[o++] = '\\'; out[o++] = 'r'; }
    else if (c == '\t') { out[o++] = '\\'; out[o++] = 't'; }
    else if (c < 0x20) o += (size_t)sprintf(out + o, "\\u%04x", c);
    else out[o++] = (char)c;
  }
  out[o++] = '"';
  out[o] = 0;
  return out;
}

/* ================= cells (inside a request) ================= */
static Cell uruk_str(const char* s) { return uf_str_new(s, strlen(s)); }
static Cell uruk_int(long long v) { return uf_mki((int64_t)v); }
static Cell uruk_bool(int64_t v) { Cell c; c.tag = T_BOOL; c.i = v; return c; }
static int uruk_is_str(Cell c) {
  if (c.tag != T_PTR || !c.i) return 0;
  Hdr* h = uf_gc_find((void*)c.i);
  return h && h->tag == HT_STR;
}
static const char* uruk_cstr(Cell c) { return uruk_is_str(c) ? uf_sptr(c) : ""; }
static Map* uruk_as_map(Cell c) {
  if (c.tag != T_PTR || !c.i) return 0;
  Hdr* h = uf_gc_find((void*)c.i);
  return (h && h->tag == HT_MAP) ? (Map*)h : 0;
}
static Dyn* uruk_as_list(Cell c) {
  if (c.tag != T_PTR || !c.i) return 0;
  Hdr* h = uf_gc_find((void*)c.i);
  return (h && h->tag == HT_DYN) ? (Dyn*)h : 0;
}
static Cell uruk_map_new(void) { return uf_mkp(uf_map_new()); }
static void uruk_map_set(Cell map, const char* key, Cell v) {
  Map* m = uruk_as_map(map);
  if (!m) die("uruk: not a map");
  map_put(m, uruk_str(key), v);
}
static int uruk_map_get(Cell map, const char* key, Cell* out) {
  Map* m = uruk_as_map(map);
  return m ? map_get(m, uruk_str(key), out) : 0;
}

/* Decode the tagged decimal representation recursively. A map is tagged
   only when it has exactly one member, `$i64`, with a valid signed decimal
   string; ordinary objects with that key plus other fields remain objects. */
static Cell uruk_decode_i64(Cell v) {
  Map* m = uruk_as_map(v);
  if (m) {
    int n = 0;
    for (uint64_t i = 0; i < m->cap; i++) if (m->st[i] == 1) n++;
    if (n == 1) {
      Cell tag;
      if (uruk_map_get(v, "$i64", &tag) && uruk_is_str(tag)) {
        int64_t value;
        if (uruk_i64_decimal(uruk_cstr(tag), &value)) return uruk_int(value);
      }
    }
    for (uint64_t i = 0; i < m->cap; i++) {
      if (m->st[i] == 1) m->vals[i] = uruk_decode_i64(m->vals[i]);
    }
    return v;
  }
  Dyn* d = uruk_as_list(v);
  if (d) {
    for (uint64_t i = 0; i < d->len; i++) d->data[i] = uruk_decode_i64(d->data[i]);
  }
  return v;
}

/* JSON through the runtime's own encoder and parser (they work on a
   stack): `to_json` is op_unjson, `parse_json` is op_json. Both may die on
   bad input, so the host runs them contained (uf_try_host). jobs.c runs
   them in workers, so the helpers and their callbacks live here
   (core.c), not page.c. */
static Cell uruk_to_json(Ctx* cx, Cell v) {
  pushc(cx, v);
  op_unjson(cx);
  /* Keep the encoded string rooted while a tagged replacement is allocated. */
  Cell encoded = cx->ds[cx->sp - 1];
  char* tagged = uruk_json_tag_ints(uruk_cstr(encoded));
  if (!tagged) {
    pop(cx);
    return encoded;
  }
  Cell out = uruk_str(tagged);
  free(tagged);
  pop(cx);
  return out;
}
static Cell uruk_from_json(Ctx* cx, const char* text) {
  pushc(cx, uruk_str(text));
  op_json(cx);
  Cell decoded = uruk_decode_i64(cx->ds[cx->sp - 1]);
  pop(cx);
  return decoded;
}
typedef struct { Ctx* cx; Cell in; Cell out; } UrukJsonArg;
static void uruk_encode_cb(void* p) {
  UrukJsonArg* a = (UrukJsonArg*)p;
  a->out = uruk_to_json(a->cx, a->in);
}
static void uruk_parse_cb(void* p) {
  UrukJsonArg* a = (UrukJsonArg*)p;
  a->out = uruk_from_json(a->cx, uruk_cstr(a->in));
}
/* JSON text that may sit inside a <script> element: `<` becomes the
   escape \u003c, so a shown value cannot close the element. (A `<` only
   ever occurs inside a JSON string, where the escape is equivalent.) */
static char* uruk_json_for_script(const char* json) {
  size_t n = strlen(json), extra = 0;
  for (size_t i = 0; i < n; i++) extra += json[i] == '<';
  char* out = uruk_strndup(json, n + extra * 5);
  size_t o = 0;
  for (size_t i = 0; i < n; i++) {
    if (json[i] == '<') { memcpy(out + o, "\\u003c", 6); o += 6; }
    else out[o++] = json[i];
  }
  out[o] = 0;
  return out;
}

/* ================= the model store ================= */
/* A field value is one of four typed scalars, owned by the store as plain
   C memory. The store keeps no garbage-collected cell: the collector
   cannot reach into it, and it holds nothing of the collector's. A value
   crosses the boundary only by copy — in on `write`, out on `read`. */
enum { URK_INT, URK_FLOAT, URK_BOOL, URK_STR };
typedef struct UrukValue { int tag; int64_t i; double f; char* s; } UrukValue;
typedef struct UrukField { char* name; char* type; int tag; char* ref_model; } UrukField;
typedef struct UrukRow { long long id; long long revision; UrukValue* vals; } UrukRow;
typedef struct UrukTable { UrukRow* rows; int n, cap; } UrukTable;
struct UrukModel {
  char* name;
  UrukField* fields; /* in schema order; a row's values use the same order */
  int nfields;
  int has_owner; /* an `owner` int field: a row belongs to that principal */
  int owner_field;
  UrukTable* table;
  pthread_mutex_t mu; /* the table: every row accessor runs under it */
};
/* one row as a request came to know it (a row that does not exist yet is
   revision 0). `revision` is the latest the request read or wrote — what a
   successful request leaves in the session. `at_start` is the revision
   when the request began, the one the principal was shown; a write runs
   against it. */
typedef struct UrukSeen {
  UrukModel* m;
  long long id;
  long long revision;
  long long at_start;
  int current; /* read or written by this request, not merely inherited from the session */
  char route[256]; /* the route pattern that showed this row */
} UrukSeen;

/* ================= routes and actions ================= */
typedef struct UrukRoute {
  char* pattern;
  char** segs; /* a segment starting with ':' captures that path segment */
  int nsegs;
  int kind; /* 0 = page (HTML), 1 = api (JSON of the shown values) */
  int is_public;
  Cell fn; /* the handler's fn cell: a static registry record, never collected */
  long frame;
  char* handler; /* the label's name, for diagnostics */
  char** exposed; /* the actions the handler exposes (guarded by uruk_mu) */
  int nexposed;
} UrukRoute;
typedef struct UrukAction { char* name; Cell fn; long frame; int arity; } UrukAction;

/* ================= sessions and users ================= */
/* A session is referenced by the registry and by every request running on
   it, and is freed when the last reference goes. `seen` is the document's
   "the host tracks the read of Note.text by row and revision": the rows
   this principal was last shown, each with the revision shown. A write by
   this principal runs against that revision. */
#define URUK_SESSION_SEEN 64
typedef struct UrukSession {
  char* sid;
  char* csrf;
  long long uid;
  time_t expires;
  int refs;
  UrukSeen seen[URUK_SESSION_SEEN];
  int nseen;
  int seen_clock; /* where the ring overwrites when full */
  struct UrukSession* next;
} UrukSession;
typedef struct UrukUser { char* name; long long id; } UrukUser;

/* ================= host state ================= */
/* one mutex covers every registry and the sessions; each model has its own
   for its table */
static pthread_mutex_t uruk_mu = PTHREAD_MUTEX_INITIALIZER;
static UrukModel* uruk_models[64];
static int uruk_nmodels;
static UrukRoute* uruk_routes[1024];
static int uruk_nroutes;
static UrukAction* uruk_actions[1024];
static int uruk_nactions;
static UrukSession* uruk_sessions;
static UrukUser uruk_users[128];
static int uruk_nusers;
static int uruk_serving = 0; /* set by `serve`: registrations are startup-only */
static char* uruk_client_module = 0; /* optional generated helper module */
static volatile int uruk_shutdown = 0;
static int uruk_listen_fd = -1;
static _Atomic long uruk_requests, uruk_failures;
static pthread_mutex_t uruk_log_mu = PTHREAD_MUTEX_INITIALIZER;
static void uruk_log(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  time_t t = time(0);
  struct tm tm;
  localtime_r(&t, &tm);
  char stamp[32];
  strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
  pthread_mutex_lock(&uruk_log_mu);
  fprintf(stderr, "[uruk %s] ", stamp);
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  fflush(stderr);
  pthread_mutex_unlock(&uruk_log_mu);
  va_end(ap);
}

/* The jobs ledger connection is shared with the durable model store. */
#include <sqlite3.h>
static sqlite3* uruk_db;
static pthread_mutex_t uruk_db_mu = PTHREAD_MUTEX_INITIALIZER;
static int uruk_db_ok;
static _Thread_local int uruk_db_external_tx;

/* ================= the request on this thread ================= */
#define URUK_REQ_SEEN 64
#define URUK_REQ_WRITES 256
/* a job submitted inside an action: staged like a write and inserted into
   the ledger only when the action's transaction commits (Nmerkar-Uruk.md
   "Worker calls, schedules and writes": a rollback discards both) */
#define URUK_REQ_SUBS 32
typedef struct UrukJobSub { char* label; char* pool; char* args; char* scope; int arity; char idem[33]; void* weave; } UrukJobSub;
typedef struct UrukBinding { char* name; Cell v; int pending; char* error; long long jobid; } UrukBinding;
typedef struct UrukWrite { UrukModel* m; int field; long long id; long long expected; UrukValue v; } UrukWrite;
struct UrukReq {
  Ctx* cx; /* the handler's context */
  struct UrukHttpReq* http; /* the request being answered (its path, headers) */
  UrukRoute* route; /* the route being answered, when it is one */
  UrukSession* sess; /* referenced for the request's life; 0 when anonymous */
  Cell keep; /* every cell the request stores, on one protected list */
  long long uid; /* 0 = anonymous */
  char* uname;
  char* method;
  char* path; /* decoded path, without the query */
  char* csrf; /* the session's CSRF token ("" when anonymous) */
  char* host; /* the Host header, for the Origin check */
  UrukBinding binds[256]; /* shown bindings, in order */
  int nbinds;
  /* every row the request came to know: seeded from the session (what the
     principal was shown), extended and brought up to date by the
     request's own reads. A write runs against the revision at the start. */
  /* Keep the per-request row array off the stack.  Besides reducing request
     frame size, this matters for supervised children whose address-space
     budget is applied after fork: a large inline array can make the next
     stack growth fault instead of returning a contained allocation error. */
  UrukSeen* seen;
  int nseen;
  UrukWrite writes[URUK_REQ_WRITES]; /* staged writes, applied together when the action succeeds */
  int nwrites;
  UrukJobSub subs[URUK_REQ_SUBS]; /* staged job submissions, inserted when the action commits */
  int nsubs;
  int jobs_committed;
  int in_action;
  char err[512]; /* the last failure's message */
  int fail_status; /* the status it answers: 500 unless the handler refused
                      the request (uruk_reject) */
};
static _Thread_local UrukReq* uruk_req = 0;

/* The optional per-invocation supervisor is implemented in supervisor.c.
   These hooks are inert in the ordinary trusted-host path. */
static int uruk_supervisor_child = 0;
static int uruk_supervisor_worker = 0;
static void uruk_sup_worker_result(int ok, const char* result, const char* error, int cancelled);
static void uruk_sup_save_req(UrukReq* r);
static void uruk_sup_note_shown(int shown);
static void uruk_sup_defer(void);
static void uruk_sup_state_touch(void);
static void uruk_sup_require_channel(uint64_t operation, const char* what);
static int uruk_sup_apply_request(const char* pool, const char* label, const char* args, int arity);
static int uruk_sup_apply_wait(char* result, size_t resultn, char* error, size_t errorn);
#define URUK_SUP_CHANNEL_MAGIC 0x55524347u
#define URUK_SUP_OP_READ (1ULL << 0)
#define URUK_SUP_OP_WRITE (1ULL << 1)
#define URUK_SUP_OP_JOB (1ULL << 2)

static void uruk_worker_read(Ctx* cx, Cell in, Cell opc); /* jobs.c */

/* die inside a request: the message is kept for the response. A handler's
   own failure answers 500; a refusal — the request asked for something it
   may not have, or sent the wrong thing — answers its own status. */
static void uruk_vfail(int status, const char* fmt, va_list ap) {
  char buf[512];
  vsnprintf(buf, sizeof(buf), fmt, ap);
  if (uruk_req) {
    snprintf(uruk_req->err, sizeof(uruk_req->err), "%s", buf);
    uruk_req->fail_status = status;
  }
  die(buf);
}
static void uruk_fail(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  uruk_vfail(500, fmt, ap);
  va_end(ap);
}
static void uruk_reject(int status, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  uruk_vfail(status, fmt, ap);
  va_end(ap);
}
/* a cell the request stores is kept on its list, which stays protected
   (UF_PROTECT) for the request's life */
static Cell uruk_req_keep(UrukReq* r, Cell c) {
  Dyn* d = uruk_as_list(r->keep);
  uf_dyn_push(&d, c);
  return c;
}
static Cell uruk_req_str(UrukReq* r, const char* s) { return uruk_req_keep(r, uruk_str(s)); }

/* ================= collector regions ================= */
/* The collector cannot scan a running thread, so it holds off while any
   worker exists, and no allocation inside a worker's region starts one.
   Every request runs inside a worker region. The host counts the regions
   itself to gain a second safe point: when the last one closes and the
   threshold has been crossed, that thread collects. A server whose requests
   overlap forever would otherwise never reach an idle accept loop, and
   nothing would ever be swept. Entering a region takes the same mutex, so
   no request starts while a collection runs. */
static pthread_mutex_t uruk_gc_mu = PTHREAD_MUTEX_INITIALIZER;
static int uruk_regions = 0; /* threads inside a region (guarded by uruk_gc_mu) */
static int uruk_gc_due(void) { return uf_gc_on && atomic_load(&uf_gc_bytes_since) > uf_gc_threshold; }
static void uruk_gc_enter(void) {
  pthread_mutex_lock(&uruk_gc_mu);
  uf_gc_worker_enter();
  uruk_regions++;
  pthread_mutex_unlock(&uruk_gc_mu);
}
static void uruk_gc_leave(void) {
  pthread_mutex_lock(&uruk_gc_mu);
  uf_gc_worker_leave();
  uruk_regions--;
  if (!uruk_regions && uruk_gc_due()) uf_gc_collect();
  pthread_mutex_unlock(&uruk_gc_mu);
}
/* the accept loop, between requests */
static void uruk_gc_idle(void) {
  pthread_mutex_lock(&uruk_gc_mu);
  if (!uruk_regions && uruk_gc_due()) uf_gc_collect();
  pthread_mutex_unlock(&uruk_gc_mu);
}
