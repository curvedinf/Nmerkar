/* uruk page — routes, the request lifecycle, pages and JSON endpoints, and
   the action endpoint.
   Every cell a handler produces lives in that request's context and ends
   with it: what leaves a request is text, or a store value copied in. */

/* ================= registration ================= */
static int uruk_next_public = 0; /* `public` sets it; `page`/`api` take it */

static int uruk_seg_ok(const char* s, size_t n) {
  if (!n) return 0;
  if (s[0] == ':') {
    if (n == 1) return 0;
    s++;
    n--;
  }
  for (size_t i = 0; i < n; i++)
    if (!(isalnum((unsigned char)s[i]) || s[i] == '_' || s[i] == '-')) return 0;
  return 1;
}
/* "/notes/:id" → a route; a segment starting with ':' captures that path
   segment. Dies on a bad pattern (before anything is registered). */
static UrukRoute* uruk_route_new(const char* pattern, Cell fn, int kind) {
  if (pattern[0] != '/') uruk_fail("route '%s' must start with /", pattern);
  if (uruk_starts(pattern, "/_uruk")) uruk_fail("route '%s': /_uruk/ is the host's own prefix", pattern);
  const char* p = pattern;
  int nsegs = 0;
  while (*p) {
    while (*p == '/') p++;
    if (!*p) break;
    const char* e = p;
    while (*e && *e != '/') e++;
    if (!uruk_seg_ok(p, (size_t)(e - p)))
      uruk_fail("route '%s': bad segment '%.*s' (letters, digits, _ and -; or :name to capture)", pattern, (int)(e - p), p);
    if (++nsegs > 16) uruk_fail("route '%s': too many segments", pattern);
    p = e;
  }
  UrukRoute* rt = (UrukRoute*)calloc(1, sizeof(UrukRoute));
  if (!rt) die("uruk: out of memory");
  rt->pattern = uruk_strdup(pattern);
  rt->fn = fn;
  rt->frame = nk_spawn_frame(uf_fn_addr(fn));
  rt->kind = kind;
  rt->is_public = uruk_next_public;
  rt->handler = uruk_strdup(uf_fn(fn)->nm);
  rt->segs = (char**)calloc((size_t)nsegs, sizeof(char*));
  if (!rt->segs) die("uruk: out of memory");
  p = pattern;
  while (*p) {
    while (*p == '/') p++;
    if (!*p) break;
    const char* e = p;
    while (*e && *e != '/') e++;
    rt->segs[rt->nsegs++] = uruk_strndup(p, (size_t)(e - p));
    p = e;
  }
  return rt;
}
static void uruk_route_register(UrukRoute* rt) {
  char* conflict = 0;
  pthread_mutex_lock(&uruk_mu);
  for (int i = 0; i < uruk_nroutes && !conflict; i++) {
    UrukRoute* o = uruk_routes[i];
    int same = o->nsegs == rt->nsegs;
    for (int k = 0; same && k < rt->nsegs; k++) {
      char* a = o->segs[k];
      char* b = rt->segs[k];
      same = (*a == ':' && *b == ':') || strcmp(a, b) == 0;
    }
    if (same) conflict = uruk_fmt("route '%s' conflicts with '%s' (%s and %s both handle it)", rt->pattern, o->pattern, o->handler, rt->handler);
  }
  int full = uruk_nroutes >= 1024;
  if (!conflict && !full) uruk_routes[uruk_nroutes++] = rt;
  pthread_mutex_unlock(&uruk_mu);
  uruk_next_public = 0;
  if (conflict) {
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", conflict);
    free(conflict);
    uruk_fail("%s", buf);
  }
  if (full) uruk_fail("too many routes (1024)");
}
static void uruk_register(Ctx* cx, int kind) {
  if (uruk_serving) uruk_fail("%s: register routes before `ret serve`", kind ? "api" : "page");
  Cell fn = pop(cx), pat = pop(cx);
  UfFn* f = uf_fn(fn); /* a handler is a label reference */
  UrukRoute* rt = uruk_route_new(uruk_cstr(pat), fn, kind);
  int captures = 0;
  for (int i = 0; i < rt->nsegs; i++) captures += rt->segs[i][0] == ':';
  if (captures > f->ar) {
    char buf[256];
    snprintf(buf, sizeof(buf), "route '%s' captures %d segment(s) but handler %s declares %d parameter(s)", rt->pattern, captures, f->nm, f->ar);
    uruk_fail("%s", buf);
  }
  uruk_route_register(rt);
}
/* `page` — route handler → : register a GET handler that returns HTML. */
static void op_uruk_page(Ctx* cx) { uruk_register(cx, 0); }
/* `api` — route handler → : register a GET handler whose shown values form
   the JSON object it returns. */
static void op_uruk_api(Ctx* cx) { uruk_register(cx, 1); }
/* `public` — handler → handler: the next `page`/`api` registration allows
   anonymous reads under the guest policy. Actions keep their own
   authorization. */
static void op_uruk_public(Ctx* cx) {
  Cell h = pop(cx);
  uruk_next_public = 1;
  pushc(cx, h);
}
/* the actions a route's handler exposes: an action is invoked from the
   page that exposes it (guarded by uruk_mu) */
static int uruk_route_exposes_locked(UrukRoute* rt, const char* name) {
  int yes = 0;
  for (int i = 0; i < rt->nexposed && !yes; i++) yes = !strcmp(rt->exposed[i], name);
  return yes;
}
static int uruk_route_exposes(UrukRoute* rt, const char* name) {
  int yes;
  pthread_mutex_lock(&uruk_mu);
  yes = uruk_route_exposes_locked(rt, name);
  pthread_mutex_unlock(&uruk_mu);
  return yes;
}
static void uruk_route_expose(UrukRoute* rt, const char* name) {
  char* copy = uruk_strdup(name);
  int added = 0;
  pthread_mutex_lock(&uruk_mu);
  if (uruk_route_exposes_locked(rt, name)) {
    pthread_mutex_unlock(&uruk_mu);
    free(copy);
    return;
  }
  char** ne = (char**)realloc(rt->exposed, (size_t)(rt->nexposed + 1) * sizeof(char*));
  if (ne) {
    rt->exposed = ne;
    rt->exposed[rt->nexposed++] = copy;
    copy = 0;
    added = 1;
  }
  pthread_mutex_unlock(&uruk_mu);
  free(copy);
  if (added) uruk_sup_state_touch();
}
/* `action` — handler → : expose the label to the browser as an
   authenticated POST action, under its own (last) name. The exposure
   belongs to the page whose handler declares it. Exposing the same label
   again (a handler runs on every request) changes nothing; another label
   under the same name is a collision. */
static void op_uruk_action(Ctx* cx) {
  UrukReq* r = uruk_req;
  if (!r) uruk_fail("action: only inside a handler");
  Cell fn = pop(cx);
  UfFn* f = uf_fn(fn);
  const char* colon = strrchr(f->nm, ':');
  const char* name = colon ? colon + 1 : f->nm;
  if (r->route) uruk_route_expose(r->route, name);
  pthread_mutex_lock(&uruk_mu);
  int state = 0; /* 1 = the same label is exposed, 2 = another label holds the name */
  for (int i = 0; i < uruk_nactions && !state; i++) {
    if (!strcmp(uruk_actions[i]->name, name)) {
      const char* other = uf_fn(uruk_actions[i]->fn)->nm;
      state = !strcmp(other, f->nm) ? 1 : 2;
    }
  }
  int full = uruk_nactions >= 1024;
  pthread_mutex_unlock(&uruk_mu);
  if (state == 1) return;
  if (state == 2) uruk_fail("action '%s' is exposed twice by different labels", name);
  if (full) uruk_fail("too many actions (1024)");
  UrukAction* a = (UrukAction*)calloc(1, sizeof(UrukAction));
  if (!a) die("uruk: out of memory");
  a->name = uruk_strdup(name);
  a->fn = fn;
  a->frame = nk_spawn_frame(uf_fn_addr(fn));
  a->arity = f->ar;
  pthread_mutex_lock(&uruk_mu);
  uruk_actions[uruk_nactions++] = a;
  pthread_mutex_unlock(&uruk_mu);
  uruk_sup_state_touch();
}

/* ================= matching ================= */
static void uruk_split_path(const char* path, char** segs, int* ns) {
  *ns = 0;
  const char* p = path;
  while (*p && *ns < 32) {
    while (*p == '/') p++;
    if (!*p) break;
    const char* e = p;
    while (*e && *e != '/') e++;
    segs[(*ns)++] = uruk_strndup(p, (size_t)(e - p));
    p = e;
  }
}
/* the route for `path`; `vals` receives the captured segments (malloc'd,
   `*nvals` of them). A route without captures wins over one with them;
   otherwise registration order decides. 0 when no route matches. */
static UrukRoute* uruk_route_match(const char* path, char** vals, int* nvals) {
  char* segs[32];
  int ns = 0;
  uruk_split_path(path, segs, &ns);
  UrukRoute* found = 0;
  for (int pass = 0; pass < 2 && !found; pass++) {
    pthread_mutex_lock(&uruk_mu);
    for (int i = 0; i < uruk_nroutes && !found; i++) {
      UrukRoute* rt = uruk_routes[i];
      if (rt->nsegs != ns) continue;
      int ok = 1, captures = 0;
      for (int k = 0; ok && k < ns; k++) {
        if (rt->segs[k][0] == ':') captures = 1;
        else ok = !strcmp(rt->segs[k], segs[k]);
      }
      if (!ok || captures != pass) continue;
      found = rt;
      *nvals = 0;
      for (int k = 0; k < ns; k++)
        if (rt->segs[k][0] == ':') vals[(*nvals)++] = uruk_strdup(segs[k]);
    }
    pthread_mutex_unlock(&uruk_mu);
  }
  for (int k = 0; k < ns; k++) free(segs[k]);
  return found;
}
static UrukAction* uruk_action_find(const char* name) {
  UrukAction* a = 0;
  pthread_mutex_lock(&uruk_mu);
  for (int i = 0; i < uruk_nactions && !a; i++)
    if (!strcmp(uruk_actions[i]->name, name)) a = uruk_actions[i];
  pthread_mutex_unlock(&uruk_mu);
  return a;
}

/* ================= responses ================= */
static UrukResp* uruk_text_response(int status, const char* msg) {
  UrukResp* r = uruk_resp_new(status, "text/plain; charset=utf-8");
  free(r->body);
  r->body = uruk_fmt("%d %s\n%s\n", status, uruk_status_text(status), msg ? msg : "");
  r->len = strlen(r->body);
  if (status >= 500) atomic_fetch_add(&uruk_failures, 1);
  return r;
}
/* a JSON string literal (quoted, escaped) for the text `s` — moved to
   core.c (jobs.c quotes too) */

static UrukResp* uruk_json_response(int status, const char* body) {
  UrukResp* r = uruk_resp_new(status, "application/json; charset=utf-8");
  uruk_resp_set(r, body);
  if (status >= 500) atomic_fetch_add(&uruk_failures, 1);
  return r;
}
/* the same, for a body built on the heap (freed here) */
static UrukResp* uruk_json_owned(int status, char* body) {
  UrukResp* r = uruk_json_response(status, body);
  free(body);
  return r;
}
static UrukResp* uruk_text_owned(int status, char* msg) {
  UrukResp* r = uruk_text_response(status, msg);
  free(msg);
  return r;
}
/* {"ok":false,"error":<quoted message>} */
static UrukResp* uruk_json_error(int status, const char* message) {
  char* q = uruk_json_quote(message);
  UrukResp* r = uruk_json_owned(status, uruk_fmt("{\"ok\":false,\"error\":%s}", q));
  free(q);
  return r;
}

/* ================= the request lifecycle ================= */
/* a captured path segment: an integer when it is all digits, else a string
   (the editor's :id arrives as the integer key) */
static Cell uruk_param_cell(UrukReq* r, const char* s) {
  if (*s) {
    int digits = 1;
    for (const char* p = s; *p; p++) digits = digits && isdigit((unsigned char)*p);
    if (digits) {
      char* e = 0;
      errno = 0;
      long long v = strtoll(s, &e, 10);
      if (!*e && !errno) return uruk_req_keep(r, uruk_int(v));
    }
  }
  return uruk_req_str(r, s);
}
static void uruk_req_clear(UrukReq* r) {
  if (uruk_supervisor_child) uruk_sup_save_req(r);
  for (int i = 0; i < r->nbinds; i++) { free(r->binds[i].name); free(r->binds[i].error); }
  for (int i = 0; i < r->nwrites; i++) uruk_value_clear(&r->writes[i].v);
  uruk_jobs_discard_req(r);
  free(r->uname);
  free(r->csrf);
  free(r->host);
  free(r->seen);
  r->seen = 0;
}
/* open a request on this thread: its context, the route it answers and the
   principal from the session cookie. The request starts from what the
   session was shown. The caller closes it with uruk_req_end. */
static void uruk_req_begin(UrukReq* r, UrukHttpReq* q, UrukRoute* rt) {
  memset(r, 0, sizeof(*r));
  r->seen = (UrukSeen*)calloc(URUK_REQ_SEEN, sizeof(*r->seen));
  if (!r->seen) die("uruk: out of memory");
  uruk_req = r;
  r->cx = ctx_new(1 << 16, 1 << 13);
  r->keep = uf_mkp(uf_dyn_new(16));
  UF_PROTECT((void**)(void*)&r->keep.i);
  r->http = q;
  r->route = rt;
  r->method = q->method;
  r->path = q->path;
  const char* host = uruk_hdr(q, "Host");
  r->host = uruk_strdup(host ? host : "");
  char* sid = uruk_cookie(q, "uruk_sid");
  UrukSession* s = uruk_session_get(sid);
  free(sid);
  r->sess = s;
  if (s) {
    UrukUser* u = uruk_user_by_id(s->uid);
    pthread_mutex_lock(&uruk_mu);
    r->nseen = s->nseen;
    memcpy(r->seen, s->seen, (size_t)s->nseen * sizeof(*r->seen));
    for (int i = 0; i < r->nseen; i++) {
      r->seen[i].at_start = r->seen[i].revision;
      r->seen[i].current = 0;
    }
    pthread_mutex_unlock(&uruk_mu);
    if (u) {
      r->uid = u->id;
      r->uname = uruk_strdup(u->name);
      r->csrf = uruk_strdup(s->csrf);
    }
  }
  if (!r->csrf) r->csrf = uruk_strdup("");
}
/* close a request. `shown`: it succeeded, so what it read was shown to the
   principal and becomes the revision the session tracks. */
static void uruk_req_end(UrukReq* r, int shown) {
  if (uruk_supervisor_child) uruk_sup_note_shown(shown);
  if (r->sess && shown) uruk_session_merge(r->sess, r->seen, r->nseen);
  uruk_session_unref(r->sess);
  UF_UNPROTECT();
  ctx_free(r->cx);
  uruk_req_clear(r);
  uruk_req = 0;
}
/* run `fn` contained: the route's captured segments, then the browser
   arguments, become its parameters in order. 1 and the handler's result
   in `*out`, or 0 (the failure is read with uruk_req_failure). */
static int uruk_invoke(UrukReq* r, Cell fn, long frame, char** vals, int nv, Cell* args, int nargs, Cell* out) {
  for (int i = 0; i < nv; i++) pushc(r->cx, uruk_param_cell(r, vals[i]));
  for (int i = 0; i < nargs; i++) pushc(r->cx, args[i]);
  return uf_try_call(r->cx, fn, frame, nv + nargs, out);
}
/* a handler that died: its message and the status it answers (the caller
   frees the message). A refusal records both in the request; any other die
   — a runtime op's, or a label's — leaves its message with the runtime
   (uf_die_last) and is the handler's failure: 500. */
static char* uruk_req_failure(UrukReq* r, int* status) {
  const char* msg = r->err[0] ? r->err : uf_die_last();
  if (!msg[0]) msg = "the handler died without a message";
  *status = r->fail_status ? r->fail_status : 500;
  return uruk_strdup(msg);
}

/* ================= JSON of the host's own (contained) ================= */
/* the JSON text of the shown values, in show order, copied out of the
   request before it ends. 0 with the reason in `*err` when a shown value
   cannot be encoded. */
static char* uruk_shown_json_text(UrukReq* r, char** err) {
  UrukBuf b;
  memset(&b, 0, sizeof(b));
  uruk_buf_puts(&b, "{");
  for (int i = 0; i < r->nbinds && !*err; i++) {
    UrukBinding* bd = &r->binds[i];
    char* name = uruk_json_quote(bd->name);
    uruk_buf_printf(&b, "%s%s:", i ? "," : "", name);
    free(name);
    if (bd->pending) {
      uruk_buf_puts(&b, "{\"pending\":1}");
    } else if (bd->error) {
      char* e = uruk_json_quote(bd->error);
      uruk_buf_printf(&b, "{\"error\":%s}", e);
      free(e);
    } else {
      UrukJsonArg a;
      a.cx = r->cx;
      a.in = bd->v;
      a.out = uf_mki(0);
      if (uf_try_host(r->cx, uruk_encode_cb, &a)) {
        uruk_req_keep(r, a.out);
        uruk_buf_puts(&b, uruk_cstr(a.out));
      } else {
        *err = uruk_fmt("a shown value cannot be encoded as JSON: %s", uf_die_last());
      }
    }
  }
  if (*err) {
    uruk_buf_free(&b);
    return 0;
  }
  uruk_buf_puts(&b, "}");
  return uruk_buf_take(&b);
}
/* run a page handler and return its HTML (the caller frees it); on a
 * contained failure `*err` gets the message and `*status` the status it
 * answers (500 unless the handler refused the request) */
static char* uruk_render_page(UrukHttpReq* q, UrukRoute* rt, char** vals, int nv, char** err, int* status) {
  UrukReq r;
  uruk_req_begin(&r, q, rt);
  Cell out = uf_mki(0);
  char* html = 0;
  if (uruk_invoke(&r, rt->fn, rt->frame, vals, nv, 0, 0, &out)) {
    if (uruk_is_str(out)) html = uruk_strdup(uruk_cstr(out));
    else *err = uruk_fmt("%s: a page handler must return the html (its last statement is `ret html`)", rt->handler);
  } else {
    *err = uruk_req_failure(&r, status);
  }
  uruk_req_end(&r, html != 0);
  return html;
}

/* ================= bodies ================= */
typedef struct { UrukReq* r; UrukHttpReq* q; Cell body; } UrukBodyArg;
static void uruk_body_cb(void* p) {
  UrukBodyArg* a = (UrukBodyArg*)p;
  UrukReq* r = a->r;
  UrukHttpReq* q = a->q;
  const char* ct = uruk_hdr(q, "Content-Type");
  Cell obj = uruk_req_keep(r, uruk_map_new());
  if (ct && strcasestr(ct, "application/x-www-form-urlencoded")) {
    const char* p = q->body;
    size_t left = q->body_len;
    while (left) {
      const char* amp = memchr(p, '&', left);
      size_t n = amp ? (size_t)(amp - p) : left;
      const char* eq = memchr(p, '=', n);
      if (eq) {
        char* k = uruk_url_decode(p, (size_t)(eq - p), 1);
        char* v = uruk_url_decode(eq + 1, n - (size_t)(eq - p) - 1, 1);
        uruk_map_set(obj, k, uruk_req_str(r, v));
        free(k);
        free(v);
      }
      if (!amp) break;
      left -= n + 1;
      p = amp + 1;
    }
    a->body = obj;
    return;
  }
  if (q->body_len && ct && !strcasestr(ct, "json")) uruk_fail("expected a JSON body (Content-Type %s)", ct);
  if (!q->body_len) {
    a->body = obj;
    return;
  }
  UrukJsonArg ja;
  ja.cx = r->cx;
  ja.in = uruk_req_str(r, q->body);
  ja.out = uf_mki(0);
  uruk_parse_cb(&ja);
  a->body = uruk_req_keep(r, ja.out);
}
/* the body as a Nmerkar value on the request's keep-list: a JSON document,
   or an object of a form's fields. 0 with the reason in `*err` (the caller
   frees it) when the body cannot be read: the request's fault, never the
   server's. */
static int uruk_body_value(UrukReq* r, UrukHttpReq* q, Cell* out, char** err) {
  UrukBodyArg a;
  a.r = r;
  a.q = q;
  a.body = uf_mki(0);
  if (uf_try_host(r->cx, uruk_body_cb, &a)) {
    *out = a.body;
    return 1;
  }
  *err = uruk_fmt("%s", uf_die_last());
  return 0;
}

/* ================= sign in and out ================= */
/* A login redirect is local only when it is a single leading slash, not a
   protocol-relative URL and not a control-character path. */
static int uruk_local_path(const char* s) {
  if (!s || s[0] != '/' || s[1] == '/' || s[1] == '\\') return 0;
  for (const unsigned char* p = (const unsigned char*)s; *p; p++)
    if (*p < 0x20 || *p == 0x7f) return 0;
  return 1;
}
/* the sign-in page. `next` is the page the visitor asked for: the form
   posts to the login endpoint with it, and a successful sign-in returns
   there (the endpoint accepts a local `next` only). */
static char* uruk_login_page(const char* next) {
  char* action = uruk_strdup("/_uruk/login");
  if (next && uruk_local_path(next)) {
    char* enc = uruk_url_encode(next);
    free(action);
    action = uruk_fmt("/_uruk/login?next=%s", enc);
    free(enc);
  }
  char* html = uruk_fmt("<!doctype html><html><head><meta charset=\"utf-8\"><title>Sign in</title></head>"
                        "<body><h1>Sign in</h1><form method=\"post\" action=\"%s\">"
                        "<input name=\"user\" placeholder=\"user\" autofocus> <button>Sign in</button></form></body></html>",
                        action);
  free(action);
  return html;
}
/* `__path`-style query parameter by name (malloc'd), or 0 */
static char* uruk_query_param(UrukHttpReq* q, const char* name) {
  if (!q->query) return 0;
  size_t nl = strlen(name);
  const char* p = q->query;
  for (;;) {
    if (!strncmp(p, name, nl) && (p[nl] == '=' || p[nl] == 0)) {
      if (p[nl] == 0) return uruk_strdup("");
      const char* v = p + nl + 1;
      const char* e = strchr(v, '&');
      return uruk_url_decode(v, e ? (size_t)(e - v) : strlen(v), 1);
    }
    p = strchr(p, '&');
    if (!p) return 0;
    p++;
  }
}
static UrukResp* uruk_login(UrukHttpReq* q) {
  const char* accept = uruk_hdr(q, "Accept");
  int as_json = accept && strcasestr(accept, "application/json");
  UrukReq r;
  uruk_req_begin(&r, q, 0);
  char* bad = 0;
  Cell body = uf_mki(0);
  char* user = 0;
  if (uruk_body_value(&r, q, &body, &bad)) {
    Cell u = uf_mki(0);
    if (uruk_as_map(body) && uruk_map_get(body, "user", &u) && uruk_is_str(u)) user = uruk_strdup(uruk_cstr(u));
  }
  uruk_req_end(&r, 0);
  if (bad) {
    UrukResp* resp = uruk_json_error(400, bad);
    free(bad);
    return resp;
  }
  if (!user) {
    char* from_query = uruk_query_param(q, "user");
    user = from_query;
  }
  UrukUser* found = user ? uruk_user_by_name(user) : 0;
  free(user);
  if (!found) {
    if (as_json) return uruk_json_response(401, "{\"ok\":false,\"error\":\"unknown user\"}");
    char* next = uruk_query_param(q, "next");
    char* page = uruk_login_page(next && uruk_local_path(next) ? next : 0);
    free(next);
    UrukResp* resp = uruk_resp_new(401, "text/html; charset=utf-8");
    free(resp->body);
    resp->body = uruk_fmt("%s<p>Unknown user.</p>", page);
    resp->len = strlen(resp->body);
    free(page);
    return resp;
  }
  UrukSession* s = uruk_session_new(found->id);
  char* cookie = uruk_fmt("Set-Cookie: uruk_sid=%s; HttpOnly; SameSite=Lax; Path=/; Max-Age=%lld\r\n", s->sid, URUK_SESSION_SECONDS);
  /* the registry holds the session; the caller borrowed it */
  UrukResp* resp;
  if (as_json) {
    char* qname = uruk_json_quote(found->name);
    resp = uruk_json_owned(200, uruk_fmt("{\"ok\":true,\"user\":%s,\"id\":%lld}", qname, found->id));
    free(qname);
    resp->headers = cookie;
  } else {
    char* next = uruk_query_param(q, "next");
    if (next && !uruk_local_path(next)) { free(next); next = 0; }
    resp = uruk_resp_new(303, "text/plain; charset=utf-8");
    resp->headers = uruk_fmt("%sLocation: %s\r\n", cookie, next ? next : "/");
    free(cookie);
    free(next);
  }
  return resp;
}
static UrukResp* uruk_logout(UrukHttpReq* q) {
  char* sid = uruk_cookie(q, "uruk_sid");
  if (sid) uruk_session_drop(sid);
  free(sid);
  UrukResp* resp = uruk_resp_new(303, "text/plain; charset=utf-8");
  resp->headers = uruk_strdup("Set-Cookie: uruk_sid=; HttpOnly; SameSite=Lax; Path=/; Max-Age=0\r\nLocation: /\r\n");
  return resp;
}

/* ================= actions ================= */
/* the browser arguments of an action body, in call order, on the request's
   keep-list: `__args` (an explicit call: a list in the action's declared
   order), `__order` (a form: its fields, by name), else the object's own
   keys that are not the host's. 0, or the reason the body cannot be used
   (the caller frees it). */
static const char* uruk_contract_type(const char* action, long index) {
#ifdef UF_URUK_HAS_CONTRACTS
  if (uf_uruk_contracts) {
    for (long i = 0; i < uf_uruk_contracts_n; i++) {
      if (!strcmp(uf_uruk_contracts[i].name, action) && index < uf_uruk_contracts[i].n)
        return uf_uruk_contracts[i].types[index];
    }
  }
#endif
  return 0;
}

static const char* uruk_contract_param(const char* action, long index) {
#ifdef UF_URUK_HAS_CONTRACTS
  if (uf_uruk_contracts) {
    for (long i = 0; i < uf_uruk_contracts_n; i++) {
      if (!strcmp(uf_uruk_contracts[i].name, action) && index < uf_uruk_contracts[i].n)
        return uf_uruk_contracts[i].params[index];
    }
  }
#endif
  return 0;
}
static const char* uruk_contract_field(const char* action, long index) {
#ifdef UF_URUK_HAS_CONTRACTS
  if (uf_uruk_contracts) {
    for (long i = 0; i < uf_uruk_contracts_n; i++) {
      if (!strcmp(uf_uruk_contracts[i].name, action) && index < uf_uruk_contracts[i].n)
        return uf_uruk_contracts[i].fields[index];
    }
  }
#endif
  return 0;
}

#ifdef UF_URUK_HAS_CONTRACTS
static const UrukActionContract* uruk_action_contract(const char* action) {
  if (uf_uruk_contracts) {
    for (long i = 0; i < uf_uruk_contracts_n; i++)
      if (!strcmp(uf_uruk_contracts[i].name, action)) return &uf_uruk_contracts[i];
  }
  return 0;
}
#endif

static char* uruk_arg_decode_form(UrukReq* r, int index, const char* expected, Cell* args) {
  if (!r->http) return 0;
  const char* ct = uruk_hdr(r->http, "Content-Type");
  if (!ct || !strcasestr(ct, "application/x-www-form-urlencoded")) return 0;
  Cell c = args[index];
  if (!uruk_is_str(c)) return 0;
  const char* text = uruk_cstr(c);
  if (!strcmp(expected, "int")) {
    int64_t value;
    if (!uruk_i64_decimal(text, &value)) return uruk_fmt("action argument %d expects int, got a malformed form value", index + 1);
    args[index] = uruk_req_keep(r, uruk_int(value));
  } else if (!strcmp(expected, "float") || !strcmp(expected, "number")) {
    char* end = 0;
    double value = strtod(text, &end);
    if (end == text || *end || !isfinite(value)) return uruk_fmt("action argument %d expects float, got a malformed form value", index + 1);
    args[index] = uruk_req_keep(r, uf_mkf(value));
  } else if (!strcmp(expected, "bool")) {
    if (!strcmp(text, "true") || !strcmp(text, "on") || !strcmp(text, "1")) args[index] = uruk_req_keep(r, uruk_bool(1));
    else if (!strcmp(text, "false") || !strcmp(text, "off") || !strcmp(text, "0")) args[index] = uruk_req_keep(r, uruk_bool(0));
    else return uruk_fmt("action argument %d expects bool, got a malformed form value", index + 1);
  }
  return 0;
}

static int uruk_arg_type_ok(Cell c, const char* expected) {
  if (!strcmp(expected, "int")) return c.tag == T_INT;
  if (!strcmp(expected, "float")) return c.tag == T_FLOAT || c.tag == T_INT;
  if (!strcmp(expected, "str")) return uruk_is_str(c);
  if (!strcmp(expected, "bool")) return c.tag == T_BOOL;
  if (!strcmp(expected, "number")) return c.tag == T_INT || c.tag == T_FLOAT;
  if (!strcmp(expected, "list")) return uruk_as_list(c) != 0;
  if (!strcmp(expected, "dict")) return uruk_as_map(c) != 0;
  if (!strcmp(expected, "any")) return 1;
  if (!strcmp(expected, "null")) return c.tag == T_PTR && !c.i;
  if (!strcmp(expected, "fn")) return c.tag == T_FN;
  /* an unknown schema is not permission to pass a value through */
  return 0;
}

static int uruk_key_in_names(const char* key, const char** names, int n) {
  for (int i = 0; i < n; i++) if (names[i] && !strcmp(key, names[i])) return 1;
  return 0;
}

static char* uruk_action_args(UrukReq* r, UrukAction* act, int route_args, Cell body, Cell* args, int* nargs) {
  Map* m = uruk_as_map(body);
  if (!m) return uruk_strdup("the action's arguments must be a JSON object");
  int need = act->arity - route_args;
  if (need < 0 || need > 64) return uruk_strdup("the action has an invalid browser argument count");
  Cell version = uf_mki(0);
  int contract_versioned = uruk_map_get(body, "__contract", &version);
  if (contract_versioned && (version.tag != T_INT || version.i != 1))
    return uruk_strdup("unsupported Uruk contract version");
  Cell list = uf_mki(0), order = uf_mki(0);
  int has_list = uruk_map_get(body, "__args", &list);
  int has_order = uruk_map_get(body, "__order", &order);
  if (has_list && has_order) return uruk_strdup("__args and __order are alternative encodings; send only one");
  Dyn* lst = has_list ? uruk_as_list(list) : 0;
  Dyn* ord = has_order ? uruk_as_list(order) : 0;
  if (has_list && !lst) return uruk_strdup("__args must be a list, in the action's declared order");
  if (has_order && !ord) return uruk_strdup("__order must be a list of the form's field names");
  const char* declared[64];
  int named = 1;
  for (int i = 0; i < need; i++) {
    declared[i] = uruk_contract_param(act->name, (long)route_args + i);
    if (!declared[i]) named = 0;
  }
  /* The transport keys are fixed; anything else at the top level is either
     a declared browser argument or a forged extra key.  Check that here so
     `__args`/`__order` cannot hide an extra `id` or another field. */
  for (uint64_t i = 0; i < m->cap; i++) {
    if (m->st[i] != 1) continue;
    const char* key = uruk_cstr(m->keys[i]);
    if (!uruk_starts(key, "__")) continue;
    if (!strcmp(key, "__contract")) continue;
    if (has_list && !strcmp(key, "__args")) continue;
    if (has_order && !strcmp(key, "__order")) continue;
    return uruk_fmt("action '%s' does not accept transport key '%s'", act->name, key);
  }
  int n = 0;
  if (lst) {
    for (uint64_t i = 0; i < m->cap; i++) {
      if (m->st[i] != 1) continue;
      const char* key = uruk_cstr(m->keys[i]);
      if (!uruk_starts(key, "__"))
        return uruk_fmt("action '%s' does not accept browser argument '%s' with __args", act->name, key);
    }
    if (lst->len != (uint64_t)need)
      return uruk_fmt("action '%s' takes %d browser argument(s), got %llu", act->name, need, (unsigned long long)lst->len);
    for (int i = 0; i < need; i++) args[n++] = uruk_req_keep(r, lst->data[i]);
  } else if (ord) {
    if (ord->len != (uint64_t)need) { *nargs = (int)ord->len; return 0; }
    for (uint64_t i = 0; i < m->cap; i++) {
      if (m->st[i] != 1) continue;
      const char* key = uruk_cstr(m->keys[i]);
      if (uruk_starts(key, "__")) continue;
      int known = 0;
      if (named) known = uruk_key_in_names(key, declared, need);
      else {
        for (uint64_t q = 0; q < ord->len; q++)
          if (uruk_is_str(ord->data[q]) && !strcmp(key, uruk_cstr(ord->data[q]))) known = 1;
      }
      if (!known) return uruk_fmt("action '%s' does not accept browser argument '%s'", act->name, key);
    }
    if (named) {
      /* The order list is a set of control names, not permission to reorder
         the action's parameters.  Reject unknown and duplicate names. */
      for (uint64_t k = 0; k < ord->len; k++) {
        if (!uruk_is_str(ord->data[k])) return uruk_strdup("__order entries must be strings");
        const char* key = uruk_cstr(ord->data[k]);
        int found = 0;
        for (int i = 0; i < need; i++) found |= !strcmp(key, declared[i]);
        if (!found) return uruk_fmt("action '%s' does not declare browser argument '%s'", act->name, key);
        for (uint64_t q = 0; q < k; q++)
          if (uruk_is_str(ord->data[q]) && !strcmp(key, uruk_cstr(ord->data[q])))
            return uruk_fmt("__order names argument '%s' twice", key);
      }
      for (int i = 0; i < need; i++) {
        Cell v = uf_mki(0);
        if (!uruk_map_get(body, declared[i], &v))
          return uruk_fmt("action '%s' is missing browser argument '%s'", act->name, declared[i]);
        args[n++] = uruk_req_keep(r, v);
      }
    } else {
      for (uint64_t i = 0; i < ord->len; i++) {
        Cell v = uf_mki(0);
        if (!uruk_is_str(ord->data[i]) || !uruk_map_get(body, uruk_cstr(ord->data[i]), &v))
          return uruk_fmt("__order names an argument (%llu) that is missing from the request", (unsigned long long)i);
        args[n++] = uruk_req_keep(r, v);
      }
    }
  } else {
    int keys = 0;
    for (uint64_t i = 0; i < m->cap; i++) {
      if (m->st[i] != 1) continue;
      const char* key = uruk_cstr(m->keys[i]);
      if (uruk_starts(key, "__")) continue;
      keys++;
    }
    if (keys != need) { *nargs = keys; return 0; }
    if (named) {
      for (uint64_t i = 0; i < m->cap; i++) {
        if (m->st[i] != 1) continue;
        const char* key = uruk_cstr(m->keys[i]);
        if (!uruk_starts(key, "__") && !uruk_key_in_names(key, declared, need))
          return uruk_fmt("action '%s' does not accept browser argument '%s'", act->name, key);
      }
      for (int i = 0; i < need; i++) {
        Cell v = uf_mki(0);
        if (!uruk_map_get(body, declared[i], &v))
          return uruk_fmt("action '%s' is missing browser argument '%s'", act->name, declared[i]);
        args[n++] = uruk_req_keep(r, v);
      }
    } else {
      for (uint64_t i = 0; i < m->cap && n < need; i++) {
        if (m->st[i] != 1 || uruk_starts(uruk_cstr(m->keys[i]), "__")) continue;
        args[n++] = uruk_req_keep(r, m->vals[i]);
      }
    }
  }
  /* Known static types are checked for every request, not only for a
     versioned one.  A legacy model write keeps its established diagnostic;
     a versioned contract failure names the action argument instead. */
  for (int i = 0; i < n; i++) {
    const char* expected = uruk_contract_type(act->name, (long)route_args + i);
    if (expected) {
      char* decode_bad = uruk_arg_decode_form(r, i, expected, args);
      if (decode_bad) return decode_bad;
    }
    if (expected && !uruk_arg_type_ok(args[i], expected)) {
      if (!contract_versioned) {
        const char* field = uruk_contract_field(act->name, (long)route_args + i);
        if (field) return uruk_fmt("write %s: expected %s, got %s", field, expected, uruk_cell_name(args[i]));
      }
      return uruk_fmt("action '%s' argument %d expects %s, got %s", act->name, i, expected, uruk_cell_name(args[i]));
    }
  }
  *nargs = n;
  return 0;
}
/* POST /_uruk/action/<name>?__path=<the page's path>
   The page's route supplies the handler's first parameters (so `id` comes
   from the authorized route, never from the browser); the body carries the
   browser arguments. The action must be one the page's handler exposes. A
   successful action commits its transaction and answers with the page
   re-rendered; the client swaps in what changed and keeps the draft. A
   write against a row that moved on is a conflict (409), and one against a
   row the request never came to know is refused (428): both leave the
   draft to its author. */
static UrukResp* uruk_do_action(UrukHttpReq* q, const char* name) {
  char buf[256];
  char* sid = uruk_cookie(q, "uruk_sid");
  UrukSession* sess = uruk_session_get(sid);
  free(sid);
  if (!sess) return uruk_json_error(401, "sign in first");
  int csrf_ok = 0;
  const char* csrf = uruk_hdr(q, "X-Uruk-CSRF");
  pthread_mutex_lock(&uruk_mu);
  csrf_ok = csrf && !strcmp(csrf, sess->csrf);
  pthread_mutex_unlock(&uruk_mu);
  uruk_session_unref(sess);
  if (!csrf_ok) return uruk_json_error(403, "bad CSRF token");
  /* a browser's request originates on this host, or carries no Origin */
  const char* origin = uruk_hdr(q, "Origin");
  const char* host = uruk_hdr(q, "Host");
  if (origin && *origin && host) {
    const char* auth = strstr(origin, "://");
    auth = auth ? auth + 3 : origin;
    const char* slash = strchr(auth, '/');
    char* ohost = uruk_strndup(auth, slash ? (size_t)(slash - auth) : strlen(auth));
    int same = uruk_ieq(ohost, host);
    free(ohost);
    if (!same) return uruk_json_error(403, "cross-origin request refused");
  }
  UrukAction* act = uruk_action_find(name);
  if (!act) {
    snprintf(buf, sizeof(buf), "no action '%s'", name);
    return uruk_json_error(404, buf);
  }
  char* page = uruk_query_param(q, "__path");
  char* vals[16];
  int nv = 0;
  UrukRoute* rt = page ? uruk_route_match(page, vals, &nv) : 0;
  free(page);
  UrukResp* resp = 0;
  if (!rt) resp = uruk_json_error(400, "the action was not invoked from a page");
  else if (!uruk_route_exposes(rt, name)) {
    snprintf(buf, sizeof(buf), "'%s' is not an action of %s", name, rt->pattern);
    resp = uruk_json_error(403, buf);
  } else if (nv > act->arity) {
    snprintf(buf, sizeof(buf), "%s declares %d parameter(s) but its route supplies %d", act->name, act->arity, nv);
    resp = uruk_json_error(500, buf);
  }
  if (!resp) {
    UrukReq r;
    uruk_req_begin(&r, q, rt);
    r.in_action = 1;
    Cell args[64];
    int nargs = 0;
    char* bad = 0;
    Cell body = uf_mki(0);
    if (!uruk_body_value(&r, q, &body, &bad)) {
      /* `bad` keeps the reason */
    } else {
      bad = uruk_action_args(&r, act, nv, body, args, &nargs);
      int need = act->arity - nv;
      if (!bad && need != nargs) bad = uruk_fmt("action '%s' takes %d browser argument(s), got %d", name, need, nargs);
    }
    if (bad) {
      uruk_req_end(&r, 0);
      resp = uruk_json_error(400, bad);
      free(bad);
    } else {
      Cell out = uf_mki(0);
      if (!uruk_invoke(&r, act->fn, act->frame, vals, nv, args, nargs, &out)) {
        /* as for a page: a refusal's message is the request's to read; a
           failure's stays in the log */
        int status = 500;
        char* why = uruk_req_failure(&r, &status);
        if (status >= 500) {
          uruk_log("action %s failed with %d: %s", name, status, why);
          resp = uruk_json_error(status, "the action failed (its message is in the server log)");
        } else {
          resp = uruk_json_error(status, why);
        }
        free(why);
        uruk_req_end(&r, 0);
      } else {
        if (uruk_supervisor_child) {
          /* The parent validates and commits the staged writes and jobs. */
          uruk_sup_defer();
          uruk_req_end(&r, 0);
          return uruk_json_response(200, "{}");
        }
        char* why = 0;
        int changed = 0;
        int status = 0;
        if (r.nsubs && !uruk_jobs_need()) {
          status = 500;
          why = uruk_strdup("the jobs ledger is unavailable; the action and its jobs were not committed");
        } else {
          status = uruk_commit(&r, &why, &changed);
        }
        if (status) {
          uruk_log("action %s was not committed (%d): %s", name, status, why);
          resp = uruk_json_error(status, why);
          free(why);
          uruk_req_end(&r, 0);
        } else {
          /* the writes committed: the action's job submissions belong to
             the same change (Nmerkar-Uruk.md "Worker calls, schedules and
             writes") — a rollback above would have discarded both */
          if (!r.jobs_committed) uruk_jobs_commit_req(&r);
          uruk_req_end(&r, 1);
          char* perr = 0;
          int pstatus = 500;
          /* The re-rendered page belongs to the page path, not to the
             action endpoint; otherwise its data block and subsequent
             relative paths describe the wrong resource. */
          char* page_path = uruk_query_param(q, "__path");
          UrukHttpReq page_req = *q;
          page_req.method = "GET";
          if (page_path && page_path[0] == '/') page_req.path = page_path;
          page_req.query = "";
          page_req.body = 0;
          page_req.body_len = 0;
          char* html = uruk_render_page(&page_req, rt, vals, nv, &perr, &pstatus);
          free(page_path);
          if (html) {
            char* qhtml = uruk_json_quote(html);
            resp = uruk_json_owned(200, uruk_fmt("{\"ok\":true,\"changed\":%d,\"contract\":1,\"html\":%s}", changed, qhtml));
            free(qhtml);
          } else {
            uruk_log("after action %s: the page handler failed: %s", name, perr);
            resp = uruk_json_response(200, uruk_fmt("{\"ok\":true,\"changed\":%d,\"contract\":1,\"html\":null,\"reload\":true}", changed));
          }
          free(html);
          free(perr);
        }
      }
    }
  }
  for (int i = 0; i < nv; i++) free(vals[i]);
  return resp;
}

/* ================= the jobs endpoints ================= */
/* the job id of "/_uruk/jobs/<id>[/cancel]": -1 when the path is not one */
static long long uruk_job_id_path(const char* rest) {
  if (!uruk_starts(rest, "jobs/")) return -1;
  const char* p = rest + 5;
  if (!isdigit((unsigned char)*p)) return -1;
  char* e = 0;
  errno = 0;
  long long id = strtoll(p, &e, 10);
  if (errno || id <= 0) return -1;
  if (*e == 0) return id;
  if (!strcmp(e, "/cancel")) return id;
  return -1;
}
/* the requester's uid from the session cookie, or 0 when anonymous */
static long long uruk_session_uid(UrukHttpReq* q) {
  char* sid = uruk_cookie(q, "uruk_sid");
  UrukSession* s = uruk_session_get(sid);
  free(sid);
  long long uid = 0;
  if (s) {
    uid = s->uid;
    uruk_session_unref(s);
  }
  return uid;
}
/* GET /_uruk/jobs/<id>: the job's state, result, attempts and events, as
   JSON. The job must be the requester's (a service job, uid 0, is the
   host's). Operators use this to inspect a ticket by id ("Operators can
   inspect attempts by ticket"). */
static int uruk_operator_request(UrukHttpReq* q) {
  const char* want = getenv("URUK_OPERATOR_TOKEN");
  const char* got = uruk_hdr(q, "X-Uruk-Operator");
  return want && *want && got && !strcmp(got, want);
}
static UrukResp* uruk_job_show(UrukHttpReq* q, long long id) {
  int operator = uruk_operator_request(q);
  long long uid = operator ? -1 : uruk_session_uid(q);
  if (!uid) return uruk_json_error(401, "sign in first");
  int code = 0;
  char* why = 0;
  char* json = uruk_job_json(id, uid, &code, &why);
  if (!json) {
    UrukResp* r = uruk_json_error(code, why);
    free(why);
    return r;
  }
  return uruk_json_owned(200, json);
}
/* POST /_uruk/jobs/<id>/cancel: request cancellation of the requester's
   job — the browser-facing surface of `cancel` ("a browser action can
   authorize cancellation without exposing the ticket itself"). Carries
   the same CSRF and origin rules as an action. */
static UrukResp* uruk_job_cancel_end(UrukHttpReq* q, long long id) {
  long long uid = -2; /* operator: any job */
  if (!uruk_operator_request(q)) {
    char* sid = uruk_cookie(q, "uruk_sid");
    UrukSession* sess = uruk_session_get(sid);
    free(sid);
    if (!sess) return uruk_json_error(401, "sign in first");
    int csrf_ok = 0;
    const char* csrf = uruk_hdr(q, "X-Uruk-CSRF");
    pthread_mutex_lock(&uruk_mu);
    csrf_ok = csrf && !strcmp(csrf, sess->csrf);
    uid = sess->uid;
    pthread_mutex_unlock(&uruk_mu);
    uruk_session_unref(sess);
    if (!csrf_ok) return uruk_json_error(403, "bad CSRF token");
    const char* origin = uruk_hdr(q, "Origin");
    const char* host = uruk_hdr(q, "Host");
    if (origin && *origin && host) {
      const char* auth = strstr(origin, "://");
      auth = auth ? auth + 3 : origin;
      const char* slash = strchr(auth, '/');
      char* ohost = uruk_strndup(auth, slash ? (size_t)(slash - auth) : strlen(auth));
      int same = uruk_ieq(ohost, host);
      free(ohost);
      if (!same) return uruk_json_error(403, "cross-origin request refused");
    }
  }
  char* why = 0;
  const char* state = uruk_job_cancel_http(id, uid, &why);
  if (!state) {
    UrukResp* r = uruk_json_error(404, why);
    free(why);
    return r;
  }
  char* qs = uruk_json_quote(state);
  UrukResp* r = uruk_json_owned(200, uruk_fmt("{\"ok\":true,\"state\":%s}", qs));
  free(qs);
  return r;
}
/* The rows this session has actually seen form the outer scope of an open
   stream.  A job may publish only when its resource scope is a subset of
   this set; `uruk_scope_authorized` then rechecks current ownership. */
static void uruk_stream_scope(UrukHttpReq* q, char* out, size_t outn) {
  if (!outn) return;
  out[0] = 0;
  char* sid = uruk_cookie(q, "uruk_sid");
  UrukSession* session = uruk_session_get(sid);
  free(sid);
  if (!session) return;
  UrukSeen seen[URUK_SESSION_SEEN];
  int n = 0;
  pthread_mutex_lock(&uruk_mu);
  n = session->nseen;
  memcpy(seen, session->seen, sizeof(seen));
  pthread_mutex_unlock(&uruk_mu);
  uruk_scope_into_seen(seen, n, out, outn);
  uruk_session_unref(session);
}
/* GET /_uruk/stream: the event stream (server-sent events) of the
   requester's jobs — one channel for every mounted component. The
   response is marked `stream`: http.c writes the events as they happen
   (jobs.c frames them) until the client goes away. `Last-Event-ID` (the
   event id the client last saw) resumes from the ledger's history: the
   ids are durable with the events. */
static int uruk_stream_path_status(UrukHttpReq* q, long long uid) {
  char* page = uruk_query_param(q, "__path");
  if (!page || !*page) { free(page); return 0; }
  char* vals[16];
  int nv = 0;
  UrukRoute* rt = uruk_route_match(page, vals, &nv);
  if (!rt) {
    for (int i = 0; i < nv; i++) free(vals[i]);
    free(page);
    return 404;
  }
  if (rt->is_public) {
    for (int i = 0; i < nv; i++) free(vals[i]);
    free(page);
    return 0;
  }
  int captures = 0;
  for (int i = 0; i < rt->nsegs; i++) captures += rt->segs[i][0] == ':';
  if (!captures) {
    for (int i = 0; i < nv; i++) free(vals[i]);
    free(page);
    return 0;
  }
  char* sid = uruk_cookie(q, "uruk_sid");
  UrukSession* session = uruk_session_get(sid);
  free(sid);
  int allowed = 0;
  if (session) {
    UrukSeen seen[URUK_SESSION_SEEN];
    int n = 0;
    pthread_mutex_lock(&uruk_mu);
    n = session->nseen;
    memcpy(seen, session->seen, sizeof(seen));
    pthread_mutex_unlock(&uruk_mu);
    int vi = 0;
    for (int k = 0; k < rt->nsegs && !allowed; k++) {
      if (rt->segs[k][0] != ':') continue;
      const char* text = vals[vi++];
      if (!text || !*text) continue;
      char* end = 0;
      errno = 0;
      long long id = strtoll(text, &end, 10);
      if (errno || end == text || *end) continue;
      for (int i = 0; i < n; i++) {
        if (seen[i].id != id || strcmp(seen[i].route, rt->pattern) != 0) continue;
        UrukRowInfo info;
        uruk_row_info(seen[i].m, id, &info);
        if (info.exists && (!seen[i].m->has_owner || info.owner == uid)) { allowed = 1; break; }
      }
    }
    uruk_session_unref(session);
  }
  for (int i = 0; i < nv; i++) free(vals[i]);
  free(page);
  /* Not every capture is a model row: a route can also carry a job id.
     One current, route-matching row proves that this principal mounted the
     page; the job's own scope is checked again for every stream frame. */
  return allowed ? 0 : 403;
}

static UrukResp* uruk_stream_resp(UrukHttpReq* q) {
  long long uid = uruk_session_uid(q);
  if (!uid) return uruk_json_error(401, "sign in first");
  int path_status = uruk_stream_path_status(q, uid);
  if (path_status) return uruk_json_error(path_status, path_status == 404 ? "the event page does not exist" : "the event subscription is not authorized for this page");
  UrukResp* r = uruk_resp_new(200, "text/event-stream; charset=utf-8");
  r->stream = 1;
  r->stream_uid = uid;
  char scope[16384];
  scope[0] = 0;
  uruk_stream_scope(q, scope, sizeof scope);
  r->stream_scope = uruk_strdup(scope);
  char* stream_sid = uruk_cookie(q, "uruk_sid");
  r->stream_sid = uruk_strdup(stream_sid ? stream_sid : "");
  free(stream_sid);
  r->stream_cursor = 0;
  const char* last = uruk_hdr(q, "Last-Event-ID");
  char* query_last = 0;
  if (!last || !*last) {
    query_last = uruk_query_param(q, "cursor");
    last = query_last;
  }
  if (last && *last) {
    char* e = 0;
    errno = 0;
    long long v = strtoll(last, &e, 10);
    if (!errno && e != last && v >= 0) r->stream_cursor = v;
  }
  free(query_last);
  return r;
}


static UrukResp* uruk_handle(UrukHttpReq* q) {
  const char* p = q->path;
  /* the host's own endpoints */
  if (uruk_starts(p, "/_uruk/")) {
    const char* rest = p + 7;
    if (!strcmp(rest, "client.js")) {
      UrukResp* r = uruk_resp_new(200, "application/javascript; charset=utf-8");
      free(r->body);
      r->body = uruk_strdup(uf_ext_asset_client);
      r->len = strlen(r->body);
      return r;
    }
    if (!strcmp(rest, "client-module.js")) {
      if (!uruk_client_module) return uruk_text_response(404, "no generated client module is configured");
      UrukResp* r = uruk_resp_new(200, "application/javascript; charset=utf-8");
      free(r->body);
      r->body = uruk_strdup(uruk_client_module);
      r->len = strlen(r->body);
      return r;
    }
    if (!strcmp(rest, "login")) return strcmp(q->method, "POST") ? uruk_text_response(405, "POST to sign in") : uruk_login(q);
    if (!strcmp(rest, "logout")) return strcmp(q->method, "POST") ? uruk_text_response(405, "POST to sign out") : uruk_logout(q);
    if (uruk_starts(rest, "action/")) return strcmp(q->method, "POST") ? uruk_json_error(405, "an action is a POST") : uruk_do_action(q, rest + 7);
    if (!strcmp(rest, "stream")) {
      if (strcmp(q->method, "GET")) return uruk_json_error(405, "the event stream is a GET");
      return uruk_stream_resp(q);
    }
    {
      long long jid = uruk_job_id_path(rest);
      if (jid > 0) {
        size_t rl = strlen(rest);
        int is_cancel = rl > 7 && !strcmp(rest + rl - 7, "/cancel");
        if (is_cancel) {
          if (strcmp(q->method, "POST")) return uruk_json_error(405, "cancellation is a POST");
          return uruk_job_cancel_end(q, jid);
        }
        if (strcmp(q->method, "GET") && strcmp(q->method, "HEAD")) return uruk_json_error(405, "a job is a GET");
        return uruk_job_show(q, jid);
      }
    }
    if (!strcmp(rest, "me")) {
      char* sid = uruk_cookie(q, "uruk_sid");
      UrukSession* s = uruk_session_get(sid);
      free(sid);
      UrukUser* u = s ? uruk_user_by_id(s->uid) : 0;
      char* qname = u ? uruk_json_quote(u->name) : 0;
      UrukResp* r = u ? uruk_json_owned(200, uruk_fmt("{\"id\":%lld,\"name\":%s}", u->id, qname)) : uruk_json_response(200, "null");
      free(qname);
      uruk_session_unref(s);
      return r;
    }
    return uruk_text_response(404, "no such host endpoint");
  }
  char* vals[16];
  int nv = 0;
  UrukRoute* rt = uruk_route_match(p, vals, &nv);
  if (!rt) return uruk_text_owned(404, uruk_fmt("no route for %s", p));
  UrukResp* resp = 0;
  if (strcmp(q->method, "GET") && strcmp(q->method, "HEAD")) {
    resp = uruk_text_response(405, "routes answer GET; changes go through an action");
  } else {
    int authed = rt->is_public;
    if (!authed) {
      char* sid = uruk_cookie(q, "uruk_sid");
      UrukSession* s = uruk_session_get(sid);
      free(sid);
      authed = s != 0;
      uruk_session_unref(s);
    }
    if (!authed) {
      if (rt->kind == 1) resp = uruk_json_error(401, "sign in first");
      else {
        resp = uruk_resp_new(401, "text/html; charset=utf-8");
        free(resp->body);
        resp->body = uruk_login_page(p);
        resp->len = strlen(resp->body);
      }
    } else if (rt->kind == 0) {
      char* err = 0;
      int status = 500;
      char* html = uruk_render_page(q, rt, vals, nv, &err, &status);
      if (html) {
        resp = uruk_resp_new(200, "text/html; charset=utf-8");
        free(resp->body);
        resp->body = html;
        resp->len = strlen(html);
      } else {
        uruk_log("handler %s failed %s with %d: %s", rt->handler, p, status, err);
        /* a refusal's message is the request's to read; a failure's stays in the log */
        if (status >= 500) {
          resp = uruk_text_response(status, "the page handler failed (its message is in the server log)");
          free(err);
        } else {
          resp = uruk_text_owned(status, err);
        }
      }
    } else {
      UrukReq r;
      uruk_req_begin(&r, q, rt);
      Cell out = uf_mki(0);
      char* json = 0;
      char* err = 0;
      int status = 500;
      if (uruk_invoke(&r, rt->fn, rt->frame, vals, nv, 0, 0, &out)) json = uruk_shown_json_text(&r, &err);
      else err = uruk_req_failure(&r, &status);
      uruk_req_end(&r, json != 0);
      if (json) resp = uruk_json_response(200, json);
      else if (status >= 500) {
        uruk_log("handler %s failed %s with %d: %s", rt->handler, p, status, err);
        resp = uruk_json_response(status, "{\"ok\":false,\"error\":\"the handler failed\"}");
      } else {
        uruk_log("handler %s refused %s with %d: %s", rt->handler, p, status, err);
        resp = uruk_json_error(status, err);
      }
      free(json);
      free(err);
    }
  }
  for (int i = 0; i < nv; i++) free(vals[i]);
  return resp;
}

/* Answer one request, contained. A die in the host's own code — or in a
   runtime op it calls outside a handler — is the request's failure: the
   response is 500, the message goes to the log, and the process serves
   on. A request the failure left open is closed here. */
typedef struct { UrukHttpReq* q; UrukResp* resp; } UrukHandleArg;
static void uruk_handle_cb(void* p) {
  UrukHandleArg* a = (UrukHandleArg*)p;
  a->resp = uruk_handle(a->q);
}
static UrukResp* uruk_handle_safely(UrukHttpReq* q) {
  UrukHandleArg a;
  a.q = q;
  a.resp = 0;
  if (uf_try_host(0, uruk_handle_cb, &a)) return a.resp;
  char msg[512];
  snprintf(msg, sizeof(msg), "%s", uf_die_last());
  if (uruk_req) uruk_req_end(uruk_req, 0);
  uruk_log("%s %s failed in the host: %s", q->method, q->target, msg);
  return uruk_text_response(500, "the request failed (its message is in the server log)");
}

/* ================= the handler-side ops ================= */
/* `me` — → principal: the authenticated principal as {id name}, or null
   for an anonymous (public) request. */
static void op_uruk_me(Ctx* cx) {
  UrukReq* r = uruk_req;
  if (!r || !r->uid) {
    pushi(cx, 0);
    return;
  }
  Cell who = uruk_req_keep(r, uruk_map_new());
  uruk_map_set(who, "id", uruk_int(r->uid));
  uruk_map_set(who, "name", uruk_req_str(r, r->uname));
  pushc(cx, who);
}
/* `show` — named value → : publish the binding in this component (the
   compiler supplies the name as the operand above the value). A ticket
   publishes its result and status: pending until the job is done, then
   the result (or its error) — the page that re-renders resolves it, and
   the event stream patches it in place (jobs.c). */
static void op_uruk_show(Ctx* cx) {
  UrukReq* r = uruk_req;
  if (!r) uruk_fail("show: only inside a handler");
  Cell namec = pop(cx), v = pop(cx);
  uruk_req_keep(r, namec);
  const char* name = uruk_cstr(namec);
  if (!*name) uruk_fail("show: the binding needs a name");
  uruk_req_keep(r, v);
  for (int i = 0; i < r->nbinds; i++) {
    if (!strcmp(r->binds[i].name, name)) {
      r->binds[i].v = v;
      r->binds[i].pending = 0;
      free(r->binds[i].error);
      r->binds[i].error = 0;
      r->binds[i].jobid = 0;
      uruk_job_show_resolve(r, cx, v, &r->binds[i]);
      return;
    }
  }
  if (r->nbinds == 256) uruk_fail("show: too many bindings in one handler");
  r->binds[r->nbinds].name = uruk_strdup(name);
  r->binds[r->nbinds].v = v;
  r->binds[r->nbinds].pending = 0;
  r->binds[r->nbinds].error = 0;
  r->binds[r->nbinds].jobid = 0;
  uruk_job_show_resolve(r, cx, v, &r->binds[r->nbinds]);
  r->nbinds++;
}
