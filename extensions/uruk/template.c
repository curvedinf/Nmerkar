/* uruk template — the `html` op. A template is Nmerkar's multiline string;
   braces in it belong to the template (`{{` and `}}` are the braces
   themselves). The renderer evaluates `{expr}` against the component's
   shown bindings and the runtime's own ops, encodes each value for its
   destination (text or attribute), rewrites declarative event bindings
   into data attributes the browser runtime reads, and assembles the page
   with its data block. Values the server cannot settle yet (a pending
   binding) are marked for the client. */

/* ---- display forms ---- */
/* a value as text for a reader: strings as themselves, integers and
   floats in the runtime's own formats, booleans, and JSON for the rest */
static char* uruk_display(Ctx* cx, Cell v) {
  if (uruk_is_str(v)) return uruk_strdup(uruk_cstr(v));
  if (v.tag == T_INT) return uruk_fmt("%lld", (long long)v.i);
  if (v.tag == T_BOOL) return uruk_strdup(v.i ? "true" : "false");
  Cell s;
  if (v.tag == T_FLOAT) {
    pushc(cx, v);
    op_ftoa(cx);
    s = pop(cx);
  } else {
    s = uruk_to_json(cx, v);
  }
  return uruk_strdup(uruk_cstr(s));
}
/* text encoded for its destination: a destination inside a tag (an
   attribute value) also encodes the quotes */
static void uruk_escape_into(UrukBuf* b, const char* s, int attribute) {
  for (const char* p = s; *p; p++) {
    switch (*p) {
      case '&': uruk_buf_puts(b, "&amp;"); break;
      case '<': uruk_buf_puts(b, "&lt;"); break;
      case '>': uruk_buf_puts(b, "&gt;"); break;
      case '"': if (attribute) { uruk_buf_puts(b, "&quot;"); break; } uruk_buf_add(b, p, 1); break;
      case '\'': if (attribute) { uruk_buf_puts(b, "&#39;"); break; } uruk_buf_add(b, p, 1); break;
      default: uruk_buf_add(b, p, 1);
    }
  }
}

/* ---- expressions ---- */
/* A template expression is a shown value's name, a literal, a call of a
   runtime op (format_int, to_json, eq, gt, …) or of an application label,
   or a conditional `c ? a : b`. Each op keeps its Nmerkar meaning. */
typedef struct UrukVal {
  int kind; /* 0 = ready, 1 = pending, 2 = error */
  Cell v;
  char* msg; /* the error, when kind is 2 */
} UrukVal;
typedef struct UrukFallback { char* tag; char* pending; char* error; } UrukFallback;
typedef struct UrukTpl {
  UrukReq* r;
  Ctx* cx;
  char** exprs; /* the page's expression table, in first-use order */
  int nexprs;
  char* err; /* the first expression that failed; the render goes on, and fails once at the end */
  /* `pending`/`error` attributes on an enclosing element provide the text
     shown while a binding is not ready.  The renderer is a single pass, so
     keep a small stack of the enclosing elements' fallback strings. */
  UrukFallback fallback[64];
  int nfallback;
} UrukTpl;
typedef struct UrukOp { const char* name; void (*fn)(Ctx*); int arity; } UrukOp;
static const UrukOp uruk_ops[] = {
    { "format_int", op_itoa, 1 }, { "format_float", op_ftoa, 1 }, { "to_json", op_unjson, 1 },
    { "uppercase", op_up, 1 },     { "lowercase", op_down, 1 },    { "trim", op_trim, 1 },
    { "length", op_len, 1 },       { "not", op_not, 1 },
    { "eq", op_eq, 2 },            { "lt", op_lt, 2 },             { "gt", op_gt, 2 },
    { "add", op_add, 2 },
};
static int uruk_expr_id(UrukTpl* t, const char* text, size_t n) {
  for (int i = 0; i < t->nexprs; i++)
    if (strlen(t->exprs[i]) == n && !memcmp(t->exprs[i], text, n)) return i;
  char** ne = (char**)realloc(t->exprs, (size_t)(t->nexprs + 1) * sizeof(char*));
  if (!ne) die("uruk: out of memory");
  t->exprs = ne;
  t->exprs[t->nexprs] = uruk_strndup(text, n);
  return t->nexprs++;
}
static void uruk_tpl_free(UrukTpl* t) {
  for (int i = 0; i < t->nexprs; i++) free(t->exprs[i]);
  for (int i = 0; i < t->nfallback; i++) {
    free(t->fallback[i].tag);
    free(t->fallback[i].pending);
    free(t->fallback[i].error);
  }
  free(t->exprs);
  free(t->err);
  memset(t, 0, sizeof(*t));
}
static void uruk_tpl_push_fallback(UrukTpl* t, const char* tag, const char* pending, const char* error) {
  if (t->nfallback >= 64) return;
  UrukFallback* f = &t->fallback[t->nfallback++];
  f->tag = uruk_strdup(tag);
  f->pending = pending && *pending ? uruk_strdup(pending) : 0;
  f->error = error && *error ? uruk_strdup(error) : 0;
}
static void uruk_tpl_pop_fallback(UrukTpl* t) {
  if (!t->nfallback) return;
  t->nfallback--;
  free(t->fallback[t->nfallback].tag);
  free(t->fallback[t->nfallback].pending);
  free(t->fallback[t->nfallback].error);
  t->fallback[t->nfallback].tag = 0;
  t->fallback[t->nfallback].pending = 0;
  t->fallback[t->nfallback].error = 0;
}
/* A close tag pops only the fallback of the element it closes.  Other
   elements may nest inside an element that supplied a fallback. */
static void uruk_tpl_pop_fallback_tag(UrukTpl* t, const char* tag, size_t n) {
  if (!t->nfallback) return;
  UrukFallback* f = &t->fallback[t->nfallback - 1];
  if (strlen(f->tag) == n && !strncasecmp(f->tag, tag, n)) uruk_tpl_pop_fallback(t);
}
static const char* uruk_tpl_fallback(UrukTpl* t, int error) {
  if (!t->nfallback) return 0;
  UrukFallback* f = &t->fallback[t->nfallback - 1];
  const char* s = error ? f->error : f->pending;
  return s && *s ? s : 0;
}
static UrukVal uruk_val(Cell v) { UrukVal r; r.kind = 0; r.v = v; r.msg = 0; return r; }
static UrukVal uruk_pending(void) { UrukVal r; memset(&r, 0, sizeof(r)); r.kind = 1; return r; }
static UrukVal uruk_val_err(const char* fmt, ...) {
  UrukVal r;
  memset(&r, 0, sizeof(r));
  r.kind = 2;
  va_list ap;
  va_start(ap, fmt);
  if (vasprintf(&r.msg, fmt, ap) < 0) die("uruk: out of memory");
  va_end(ap);
  return r;
}
static void uruk_val_free(UrukVal* v) { free(v->msg); v->msg = 0; }

/* an application label by name (labels.c) */
static int uruk_label_lookup(UrukReq* r, const char* name, Cell* fn);

static UrukVal uruk_eval(UrukTpl* t, const char* s, size_t n);
static void uruk_trim(const char** s, size_t* n) {
  while (*n && isspace((unsigned char)**s)) { (*s)++; (*n)--; }
  while (*n && isspace((unsigned char)(*s)[*n - 1])) (*n)--;
}
/* the first `want` in [s, s+n) outside quotes and parentheses, or -1 */
static long uruk_top_level(const char* s, size_t n, char want) {
  int depth = 0;
  char q = 0;
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (q) { if (c == q) q = 0; continue; }
    if (c == '\'' || c == '"') q = c;
    else if (c == '(') depth++;
    else if (c == ')') depth--;
    else if (c == want && depth == 0) return (long)i;
  }
  return -1;
}
static int uruk_ident_char(char c) { return isalnum((unsigned char)c) || c == '_'; }
static UrukVal uruk_call(UrukTpl* t, const char* name, UrukVal* argv, int nargs) {
  for (size_t i = 0; i < sizeof(uruk_ops) / sizeof(uruk_ops[0]); i++) {
    if (strcmp(uruk_ops[i].name, name)) continue;
    if ((int)uruk_ops[i].arity != nargs) return uruk_val_err("%s takes %d argument(s), got %d", name, uruk_ops[i].arity, nargs);
    for (int k = 0; k < nargs; k++) pushc(t->cx, argv[k].v);
    uruk_ops[i].fn(t->cx);
    return uruk_val(uruk_req_keep(t->r, pop(t->cx)));
  }
  Cell fn;
  if (uruk_label_lookup(t->r, name, &fn)) {
    for (int k = 0; k < nargs; k++) pushc(t->cx, argv[k].v);
    Cell out = uf_mki(0);
    if (uf_try_call(t->cx, fn, nk_spawn_frame(uf_fn_addr(fn)), nargs, &out)) return uruk_val(uruk_req_keep(t->r, out));
    return uruk_val_err("%s died: %s", name, uf_die_last());
  }
  return uruk_val_err("unknown function '%s'", name);
}
/* `name(arg, arg)` */
static UrukVal uruk_call_expr(UrukTpl* t, const char* s, size_t n, size_t lp) {
  UrukVal out;
  memset(&out, 0, sizeof(out));
  char* name = uruk_strndup(s, lp);
  int ident = lp > 0;
  for (size_t i = 0; i < lp; i++) ident &= uruk_ident_char(name[i]);
  if (!ident) {
    free(name);
    return uruk_val_err("'%.*s' is not a function", (int)n, s);
  }
  const char* rest = s + lp + 1;
  size_t restn = n - lp - 2;
  UrukVal argv[16];
  int nargs = 0;
  if (restn) {
    for (;;) {
      long comma = uruk_top_level(rest, restn, ',');
      size_t an = comma >= 0 ? (size_t)comma : restn;
      UrukVal a = uruk_eval(t, rest, an);
      if (a.kind) {
        out = a;
        break;
      }
      if (nargs == 16) {
        out = uruk_val_err("%s takes at most 16 argument(s) in a template", name);
        break;
      }
      argv[nargs++] = a;
      if (comma < 0) break;
      rest += (size_t)comma + 1;
      restn -= (size_t)comma + 1;
    }
  }
  if (!out.kind) out = uruk_call(t, name, argv, nargs);
  for (int k = 0; k < nargs; k++) uruk_val_free(&argv[k]);
  free(name);
  return out;
}
static UrukVal uruk_eval(UrukTpl* t, const char* s, size_t n) {
  uruk_trim(&s, &n);
  if (!n) return uruk_val_err("empty expression");
  /* a conditional: `c ? a : b` */
  long q = uruk_top_level(s, n, '?');
  if (q >= 0) {
    UrukVal cond = uruk_eval(t, s, (size_t)q);
    if (cond.kind) return cond;
    int truthy = uf_truthy(cond.v);
    long colon = uruk_top_level(s + q + 1, n - (size_t)q - 1, ':');
    if (colon < 0) return uruk_val_err("a conditional needs its `:`");
    if (truthy) return uruk_eval(t, s + q + 1, (size_t)colon);
    return uruk_eval(t, s + q + 1 + colon + 1, n - (size_t)q - 1 - (size_t)colon - 1);
  }
  if (s[0] == '(' && s[n - 1] == ')') return uruk_eval(t, s + 1, n - 2);
  /* literals */
  if ((s[0] == '\'' || s[0] == '\"') && n >= 2 && s[n - 1] == s[0] && !memchr(s + 1, s[0], n - 2)) {
    char* text = uruk_strndup(s + 1, n - 2);
    UrukVal v = uruk_val(uruk_req_str(t->r, text));
    free(text);
    return v;
  }
  if (n == 4 && !strncmp(s, "true", 4)) return uruk_val(uruk_req_keep(t->r, uruk_bool(1)));
  if (n == 5 && !strncmp(s, "false", 5)) return uruk_val(uruk_req_keep(t->r, uruk_bool(0)));
  if (n == 4 && !strncmp(s, "null", 4)) return uruk_val(uf_mki(0));
  if (isdigit((unsigned char)s[0]) || (s[0] == '-' && n > 1 && isdigit((unsigned char)s[1]))) {
    char* text = uruk_strndup(s, n);
    char* e = 0;
    UrukVal v;
    if (memchr(text, '.', n)) {
      double d = strtod(text, &e);
      v = *e ? uruk_val_err("bad number '%s'", text) : uruk_val(uruk_req_keep(t->r, uf_mkf(d)));
    } else {
      long long i = strtoll(text, &e, 10);
      v = *e ? uruk_val_err("bad number '%s'", text) : uruk_val(uruk_req_keep(t->r, uruk_int(i)));
    }
    free(text);
    return v;
  }
  /* a call */
  long lp = -1;
  for (size_t i = 0; i < n; i++)
    if (s[i] == '(') { lp = (long)i; break; }
  if (lp >= 0 && s[n - 1] == ')') return uruk_call_expr(t, s, n, (size_t)lp);
  /* a shown value */
  for (int i = 0; i < t->r->nbinds; i++) {
    UrukBinding* b = &t->r->binds[i];
    if (strlen(b->name) == n && !memcmp(b->name, s, n)) {
      if (b->pending) return uruk_pending();
      if (b->error) return uruk_val_err("%s", b->error);
      return uruk_val(b->v);
    }
  }
  if (memchr(s, ' ', n) || memchr(s, '\t', n))
    return uruk_val_err("'%.*s' is not an expression (a shown value's name, a literal, f(x, y) or c ? a : b)", (int)n, s);
  return uruk_val_err("'%.*s' is not a shown value", (int)n, s);
}

/* ---- interpolation ---- */
/* the text [s, s+n) into `out`: `{expr}` becomes a span the client can
   find again by its expression id, or — inside a tag — the value itself.
   Returns the id of the first expression the text used, or -1. */
static int uruk_interpolate(UrukTpl* t, UrukBuf* out, const char* s, size_t n, int attribute) {
  size_t i = 0;
  int first = -1;
  while (i < n) {
    if (s[i] == '{' && s[i + 1] == '{') { uruk_escape_into(out, "{", attribute); i += 2; continue; }
    if (s[i] == '}' && s[i + 1] == '}') { uruk_escape_into(out, "}", attribute); i += 2; continue; }
    if (s[i] == '{') {
      /* the closing brace at the same depth */
      long close = -1;
      int depth = 0;
      char q = 0;
      for (size_t k = i; k < n; k++) {
        char c = s[k];
        if (q) { if (c == q) q = 0; continue; }
        if (c == '\'' || c == '\"') q = c;
        else if (c == '{') depth++;
        else if (c == '}' && --depth == 0) { close = (long)k; break; }
      }
      if (close < 0) { uruk_escape_into(out, "{", attribute); i++; continue; }
      int id = uruk_expr_id(t, s + i + 1, (size_t)close - i - 1);
      if (first < 0) first = id;
      UrukVal v = uruk_eval(t, t->exprs[id], strlen(t->exprs[id]));
      const char* fallback = v.kind == 1 ? uruk_tpl_fallback(t, 0) : v.kind == 2 ? uruk_tpl_fallback(t, 1) : 0;
      if (v.kind == 2 && !fallback) {
        if (!t->err) {
          char* m = uruk_fmt("{%s}: %s", t->exprs[id], v.msg);
          free(v.msg);
          v.msg = m;
          t->err = v.msg;
          v.msg = 0;
        }
      } else if (v.kind == 1 || v.kind == 2) {
        /* not ready yet (a ticket), or failed with an enclosing fallback:
           show the element's `pending`/`error` text.  With no fallback a
           pending value is an empty marked span; an error remains a page
           failure. */
        const char* text = fallback ? fallback : "";
        if (!attribute) {
          char* open = v.kind == 1
            ? uruk_fmt("<span data-uruk-b=\"%d\" data-uruk-p=\"1\">", id)
            : uruk_fmt("<span data-uruk-b=\"%d\">", id);
          uruk_buf_puts(out, open);
          free(open);
          uruk_escape_into(out, text, 0);
          uruk_buf_puts(out, "</span>");
        } else {
          uruk_escape_into(out, text, 1);
        }
      } else {
        char* shown = uruk_display(t->cx, v.v);
        if (!attribute) {
          char* open = uruk_fmt("<span data-uruk-b=\"%d\">", id);
          uruk_buf_puts(out, open);
          free(open);
          uruk_escape_into(out, shown, 0);
          uruk_buf_puts(out, "</span>");
        } else {
          uruk_escape_into(out, shown, 1);
        }
        free(shown);
      }
      uruk_val_free(&v);
      i = (size_t)close + 1;
      continue;
    }
    size_t j = i;
    while (j < n && s[j] != '{' && !(s[j] == '}' && s[j + 1] == '}')) j++;
    char* run = uruk_strndup(s + i, j - i);
    uruk_escape_into(out, run, attribute);
    free(run);
    i = j;
  }
  return first;
}

/* ---- markup ---- */
typedef struct UrukAttr { char* name; char* value; } UrukAttr; /* value 0: a bare attribute */
/* text elements: their content is text — no element inside it is one — so
   an interpolation there is escaped text, and the client patches the
   element itself */
static int uruk_is_textel(const char* tag) { return !strcmp(tag, "textarea") || !strcmp(tag, "title") || !strcmp(tag, "option"); }
/* raw-text elements: their content is not markup, and braces in it belong
   to the script or the stylesheet */
static int uruk_is_raw(const char* tag) { return !strcmp(tag, "script") || !strcmp(tag, "style"); }
/* where `</tag` (a close tag, not a longer name) starts at or after `from` */
static size_t uruk_find_close(const char* s, size_t n, size_t from, const char* tag) {
  char* want = uruk_fmt("</%s", tag);
  size_t wl = strlen(want);
  for (size_t k = from; k + wl <= n; k++) {
    if (strncasecmp(s + k, want, wl) != 0) continue;
    char after = s[k + wl];
    if (!after || isspace((unsigned char)after) || after == '>') {
      free(want);
      return k;
    }
  }
  free(want);
  return n;
}
/* an event binding's expression: `{updateText}` or 'updateText($value)' */
static char* uruk_unbrace(const char* s) {
  size_t n = strlen(s);
  while (n && isspace((unsigned char)*s)) { s++; n--; }
  while (n && isspace((unsigned char)s[n - 1])) n--;
  if (n >= 2 && s[0] == '{' && s[n - 1] == '}') return uruk_strndup(s + 1, n - 2);
  return uruk_strndup(s, n);
}
static const char* uruk_attr_value(UrukAttr* attrs, int n, const char* name) {
  for (int i = 0; i < n; i++)
    if (!strcmp(attrs[i].name, name)) return attrs[i].value;
  return 0;
}
/* the open tag at s[i] ('<'), rewritten into `out`. Returns the index
   after the element: a text element's or a raw-text element's content and
   close tag are written here too. */
static size_t uruk_open_tag(UrukTpl* t, UrukBuf* out, const char* s, size_t n, size_t i) {
  size_t j = i + 1, name0 = j;
  while (j < n && uruk_ident_char(s[j])) j++;
  char* tag = uruk_strndup(s + name0, j - name0);
  for (char* p = tag; *p; p++) *p = (char)tolower((unsigned char)*p);
  /* the attributes */
  UrukAttr attrs[64];
  int na = 0;
  while (j < n && s[j] != '>' && s[j] != '/') {
    while (j < n && isspace((unsigned char)s[j])) j++;
    if (j >= n || s[j] == '>' || s[j] == '/') break;
    size_t a0 = j;
    while (j < n && !isspace((unsigned char)s[j]) && s[j] != '=' && s[j] != '>' && s[j] != '/') j++;
    char* aname = uruk_strndup(s + a0, j - a0);
    size_t after = j;
    while (j < n && isspace((unsigned char)s[j])) j++;
    char* avalue = 0;
    char quote = 0; /* the value's delimiter; 0 when the value is unquoted or absent */
    if (j < n && s[j] == '=') {
      j++;
      while (j < n && isspace((unsigned char)s[j])) j++;
      if (j < n && (s[j] == '"' || s[j] == '\'')) {
        quote = s[j];
        const char* e = memchr(s + j + 1, quote, n - j - 1);
        size_t end = e ? (size_t)(e - s) : n;
        avalue = uruk_strndup(s + j + 1, end - j - 1);
        j = e ? end + 1 : n;
      } else {
        size_t v0 = j;
        while (j < n && !isspace((unsigned char)s[j]) && s[j] != '>') j++;
        avalue = uruk_strndup(s + v0, j - v0);
      }
    } else {
      j = after;
    }
    /* an unquoted attribute value ends at its first space, as in any HTML:
       a binding with spaces in it has to be quoted */
    if (avalue && !quote && avalue[0] == '{' && avalue[strlen(avalue) - 1] != '}') {
      if (!t->err) t->err = uruk_fmt("%s={%s …}: an attribute value that starts with { and has spaces in it must be quoted (%s=\"{…}\")", aname, avalue, aname);
      free(aname);
      free(avalue);
      for (int k = 0; k < na; k++) { free(attrs[k].name); free(attrs[k].value); }
      free(tag);
      while (j < n && s[j] != '>') j++;
      return j < n ? j + 1 : n;
    }
    if (na == 64) {
      /* the renderer never dies: the error is recorded, the element is left out, and the page fails once at the end */
      if (!t->err) t->err = uruk_fmt("template: <%s> has more than 64 attributes", tag);
      free(aname);
      free(avalue);
      for (int k = 0; k < na; k++) { free(attrs[k].name); free(attrs[k].value); }
      free(tag);
      while (j < n && s[j] != '>') j++;
      return j < n ? j + 1 : n;
    }
    attrs[na].name = aname;
    attrs[na].value = avalue;
    na++;
  }
  int selfclosing = 0;
  while (j < n && isspace((unsigned char)s[j])) j++;
  if (j < n && s[j] == '/') {
    selfclosing = 1;
    j++;
  }
  if (j < n && s[j] == '>') j++;
  int fallback_pushed = 0;
  if (!selfclosing) {
    const char* pending_text = uruk_attr_value(attrs, na, "pending");
    const char* error_text = uruk_attr_value(attrs, na, "error");
    if ((pending_text && *pending_text) || (error_text && *error_text)) {
      uruk_tpl_push_fallback(t, tag, pending_text, error_text);
      fallback_pushed = 1;
    }
  }
  /* a text element's content first: its mark goes into the open tag */
  UrukBuf content;
  memset(&content, 0, sizeof(content));
  size_t body0 = j, body1 = j, after = j;
  int bound = -1;
  int textel = uruk_is_textel(tag) && !selfclosing;
  int raw = uruk_is_raw(tag) && !selfclosing;
  if (textel || raw) {
    body1 = uruk_find_close(s, n, body0, tag);
    if (textel) bound = uruk_interpolate(t, &content, s + body0, body1 - body0, 1);
    else uruk_buf_add(&content, s + body0, body1 - body0);
    /* the close tag, as written */
    const char* gt = body1 < n ? strchr(s + body1, '>') : 0;
    after = gt ? (size_t)(gt - s) + 1 : n;
  }
  /* the tag. `mark` is where it begins: an element that cannot be written is cut back to here */
  size_t mark = out->n;
  uruk_buf_puts(out, "<");
  uruk_buf_puts(out, tag);
  UrukBuf ev;
  memset(&ev, 0, sizeof(ev));
  UrukBuf ab;
  memset(&ab, 0, sizeof(ab));
  int nevents = 0;
  for (int k = 0; k < na; k++) {
    UrukAttr* a = &attrs[k];
    const char* event = 0;
    if (a->value && a->name[0] == '@' && a->name[1]) event = a->name + 1;
    else if (a->value && !strncmp(a->name, "on", 2) && a->name[2]) event = a->name + 2;
    if (event) {
      /* `onSubmit={updateText}` and `@click='clearText()'`: the listener is generated, so the attribute itself never reaches the page */
      char* expr = uruk_unbrace(a->value);
      /* the action — the name the expression starts with, `updateText` in
         `updateText('')` — must be one this page exposes (`updateText
         action`, before the template) */
      char aname[64];
      size_t nl = 0;
      while (uruk_ident_char(expr[nl])) nl++;
      int exposed = 0;
      if (nl > 0 && nl < sizeof(aname) && t->r->route) {
        memcpy(aname, expr, nl);
        aname[nl] = 0;
        exposed = uruk_route_exposes(t->r->route, aname);
      }
      if (!exposed) {
        /* the renderer never dies (SPEC uruk: a template that cannot be rendered fails the request once, at the end) */
        if (!t->err) t->err = uruk_fmt("%s={%s} is not an action this page exposes (expose it with `%s action` before the template)", a->name, expr, nl < sizeof(aname) ? aname : "…");
        free(expr);
        for (int k = 0; k < na; k++) { free(attrs[k].name); free(attrs[k].value); }
        free(tag);
        uruk_buf_free(&content);
        uruk_buf_free(&ev);
        uruk_buf_free(&ab);
        if (fallback_pushed) uruk_tpl_pop_fallback(t);
        out->n = mark;
        out->p[mark] = 0;
        return textel || raw ? after : j;
      }
      char* e = uruk_json_quote(event);
      char* x = uruk_json_quote(expr);
      for (char* p = e + 1; *p && *p != '"'; p++) *p = (char)tolower((unsigned char)*p);
      /* a list of [event, action-expression] pairs: [["submit","updateText"],["click","clearText()"]] */
      uruk_buf_puts(&ev, nevents++ ? ",[" : "[[");
      uruk_buf_puts(&ev, e);
      uruk_buf_puts(&ev, ",");
      uruk_buf_puts(&ev, x);
      uruk_buf_puts(&ev, "]");
      free(e);
      free(x);
      free(expr);
      continue;
    }
    uruk_buf_puts(out, " ");
    uruk_buf_puts(out, a->name);
    if (!a->value) continue;
    uruk_buf_puts(out, "=\"");
    int first = uruk_interpolate(t, out, a->value, strlen(a->value), 1);
    uruk_buf_puts(out, "\"");
    if (first >= 0) {
      char* mark = uruk_fmt("%s%s=%d", ab.n ? "," : "", a->name, first);
      uruk_buf_puts(&ab, mark);
      free(mark);
    }
  }
  for (int k = 0; k < na; k++) { free(attrs[k].name); free(attrs[k].value); }
  if (nevents) {
    uruk_buf_puts(&ev, "]");
    uruk_buf_puts(out, " data-uruk-ev=\"");
    uruk_escape_into(out, ev.p ? ev.p : "", 1);
    uruk_buf_puts(out, "\"");
  }
  if (ab.n) {
    uruk_buf_puts(out, " data-uruk-ab=\"");
    uruk_escape_into(out, ab.p, 1);
    uruk_buf_puts(out, "\"");
  }
  if (textel && bound >= 0) {
    char* mark = uruk_fmt(" data-uruk-t=\"%d\"", bound);
    uruk_buf_puts(out, mark);
    free(mark);
  }
  uruk_buf_puts(out, selfclosing ? "/>" : ">");
  if (textel || raw) {
    uruk_buf_puts(out, content.p ? content.p : "");
    uruk_buf_add(out, s + body1, after - body1);
  }
  uruk_buf_free(&content);
  uruk_buf_free(&ev);
  uruk_buf_free(&ab);
  free(tag);
  if (fallback_pushed && (textel || raw)) uruk_tpl_pop_fallback(t);
  return textel || raw ? after : j;
}
/* the template into `out` */
static void uruk_render_tpl(UrukTpl* t, UrukBuf* out, const char* s) {
  size_t n = strlen(s), i = 0;
  while (i < n) {
    if (s[i] != '<') {
      size_t j = i;
      while (j < n && s[j] != '<') j++;
      uruk_interpolate(t, out, s + i, j - i, 0);
      i = j;
      continue;
    }
    if (!strncmp(s + i, "<!--", 4)) {
      const char* e = strstr(s + i, "-->");
      size_t end = e ? (size_t)(e - s) + 3 : n;
      uruk_buf_add(out, s + i, end - i);
      i = end;
      continue;
    }
    if (s[i + 1] == '!' || s[i + 1] == '?') {
      const char* e = strchr(s + i, '>');
      size_t end = e ? (size_t)(e - s) + 1 : n;
      uruk_buf_add(out, s + i, end - i);
      i = end;
      continue;
    }
    if (s[i + 1] == '/') {
      const char* e = strchr(s + i, '>');
      size_t end = e ? (size_t)(e - s) + 1 : n;
      size_t name0 = i + 2, name1 = name0;
      while (name1 < end && s[name1] != '>' && !isspace((unsigned char)s[name1])) name1++;
      uruk_tpl_pop_fallback_tag(t, s + name0, name1 - name0);
      uruk_buf_add(out, s + i, end - i);
      i = end;
      continue;
    }
    if (isalpha((unsigned char)s[i + 1])) {
      i = uruk_open_tag(t, out, s, n, i);
      continue;
    }
    uruk_buf_puts(out, "&lt;");
    i++;
  }
}

/* ---- the page ---- */
/* the data block the browser runtime starts from: the page's path and
   CSRF token, the shown values, the actions this page exposes and its
   expression table */
static char* uruk_hydration(UrukTpl* t) {
  UrukReq* r = t->r;
  UrukBuf b;
  memset(&b, 0, sizeof(b));
  char* path = uruk_json_quote(r->path);
  char* csrf = uruk_json_quote(r->csrf);
  uruk_buf_printf(&b, "{\"v\":1,\"contract\":1,\"path\":%s,\"csrf\":%s,\"bindings\":{", path, csrf);
  free(path);
  free(csrf);
  for (int i = 0; i < r->nbinds; i++) {
    UrukBinding* bd = &r->binds[i];
    char* name = uruk_json_quote(bd->name);
    uruk_buf_puts(&b, i ? "," : "");
    uruk_buf_puts(&b, name);
    uruk_buf_puts(&b, ":");
    free(name);
    if (bd->pending) {
      uruk_buf_printf(&b, "{\"pending\":1,\"job\":%lld}", bd->jobid);
    } else if (bd->error) {
      char* e = uruk_json_quote(bd->error);
      uruk_buf_printf(&b, "{\"error\":%s,\"job\":%lld}", e, bd->jobid);
      free(e);
    } else {
      Cell j = uruk_to_json(r->cx, bd->v);
      uruk_req_keep(r, j);
      if (bd->jobid) uruk_buf_printf(&b, "{\"v\":%s,\"job\":%lld}", uruk_cstr(j), bd->jobid);
      else uruk_buf_printf(&b, "{\"v\":%s}", uruk_cstr(j));
    }
  }
  uruk_buf_puts(&b, "},\"actions\":[");
  UrukRoute* rt = r->route;
  char** exposed = 0;
  int nexposed = 0;
  if (rt) {
    pthread_mutex_lock(&uruk_mu);
    nexposed = rt->nexposed;
    pthread_mutex_unlock(&uruk_mu);
    exposed = (char**)calloc((size_t)(nexposed ? nexposed : 1), sizeof(*exposed));
    if (!exposed) die("uruk: out of memory");
    pthread_mutex_lock(&uruk_mu);
    int n = rt->nexposed < nexposed ? rt->nexposed : nexposed;
    for (int i = 0; i < n; i++) {
      exposed[i] = uruk_dupn(rt->exposed[i], strlen(rt->exposed[i]));
      if (!exposed[i]) {
        pthread_mutex_unlock(&uruk_mu);
        for (int j = 0; j < i; j++) free(exposed[j]);
        free(exposed);
        die("uruk: out of memory");
      }
    }
    pthread_mutex_unlock(&uruk_mu);
    nexposed = n;
    for (int i = 0; i < nexposed; i++) {
      char* qn = uruk_json_quote(exposed[i]);
      uruk_buf_puts(&b, i ? "," : "");
      uruk_buf_puts(&b, qn);
      free(qn);
    }
  }
  uruk_buf_puts(&b, "],\"actionSchemas\":{");
#ifdef UF_URUK_HAS_CONTRACTS
  if (rt) {
    int captures = 0, first = 1;
    for (int k = 0; k < rt->nsegs; k++) captures += rt->segs[k][0] == ':';
    for (int i = 0; i < nexposed; i++) {
      const UrukActionContract* ac = uruk_action_contract(exposed[i]);
      if (!ac) continue;
      if (!first) uruk_buf_puts(&b, ",");
      first = 0;
      char* qn = uruk_json_quote(exposed[i]);
      uruk_buf_printf(&b, "%s:[", qn);
      free(qn);
      long start = captures < ac->n ? captures : ac->n;
      for (long j = start; j < ac->n; j++) {
        if (j > start) uruk_buf_puts(&b, ",");
        char* pn = uruk_json_quote(ac->params[j] ? ac->params[j] : "");
        char* tn = ac->types[j] ? uruk_json_quote(ac->types[j]) : uruk_strdup("null");
        uruk_buf_printf(&b, "{\"name\":%s,\"type\":%s}", pn, tn);
        free(pn); free(tn);
      }
      uruk_buf_puts(&b, "]");
    }
  }
#endif
  for (int i = 0; i < nexposed; i++) free(exposed[i]);
  free(exposed);
  uruk_buf_puts(&b, "},\"exprs\":[");
  for (int i = 0; i < t->nexprs; i++) {
    char* qe = uruk_json_quote(t->exprs[i]);
    uruk_buf_puts(&b, i ? "," : "");
    uruk_buf_puts(&b, qe);
    free(qe);
  }
  uruk_buf_puts(&b, "]}");
  char* json = uruk_buf_take(&b);
  char* safe = uruk_json_for_script(json);
  free(json);
  return safe;
}
/* `html` — markup → page: render the template and return the page: the
   markup, its data block and the browser runtime. A template that is
   already a whole page (<html>) gets them before </body>. */
static void op_uruk_html(Ctx* cx) {
  UrukReq* r = uruk_req;
  if (!r) uruk_fail("html: only inside a handler");
  Cell tplc = pop(cx);
  uruk_req_keep(r, tplc);
  if (!uruk_is_str(tplc)) uruk_fail("html: the template must be a string");
  UrukTpl t;
  memset(&t, 0, sizeof(t));
  t.r = r;
  t.cx = cx;
  UrukBuf body;
  memset(&body, 0, sizeof(body));
  uruk_render_tpl(&t, &body, uruk_cstr(tplc));
  char* err = t.err;
  t.err = 0;
  int failed = err != 0;
  char* data = failed ? 0 : uruk_hydration(&t);
  uruk_tpl_free(&t);
  if (failed) {
    char buf[512];
    snprintf(buf, sizeof(buf), "template: %s", err);
    free(err);
    uruk_buf_free(&body);
    uruk_fail("%s", buf);
  }
  char* tail = uruk_fmt("<script id=\"uruk-data\" type=\"application/json\">%s</script>\n<script src=\"/_uruk/client.js\"></script>", data);
  free(data);
  UrukBuf page;
  memset(&page, 0, sizeof(page));
  const char* html = body.p ? body.p : "";
  const char* close = strcasestr(html, "</body>");
  if (strcasestr(html, "<html")) {
    if (close) {
      uruk_buf_add(&page, html, (size_t)(close - html));
      uruk_buf_puts(&page, tail);
      uruk_buf_puts(&page, close);
    } else {
      uruk_buf_puts(&page, html);
      uruk_buf_puts(&page, tail);
    }
  } else {
    uruk_buf_puts(&page, "<!doctype html>\n<html><head><meta charset=\"utf-8\">"
                         "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                         "<title>");
    uruk_escape_into(&page, uruk_env("URUK_TITLE", "Uruk"), 0);
    uruk_buf_puts(&page, "</title></head>\n<body>\n");
    uruk_buf_puts(&page, html);
    uruk_buf_puts(&page, "\n");
    uruk_buf_puts(&page, tail);
    uruk_buf_puts(&page, "\n</body></html>\n");
  }
  free(tail);
  uruk_buf_free(&body);
  char* out = uruk_buf_take(&page);
  pushc(cx, uruk_req_str(r, out));
  free(out);
}
