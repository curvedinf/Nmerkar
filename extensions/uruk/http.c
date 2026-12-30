/* uruk http — a small HTTP/1.1 server. `serve` runs the accept loop on the
   program's thread; each connection gets a thread, and each request on it
   runs inside a collector region (core.c) on a fresh context. The whole
   request runs contained: nothing a client sends can end the process. */

typedef struct UrukHeader { char* name; char* value; } UrukHeader;
typedef struct UrukHttpReq {
  char* method;
  char* target; /* the request target as sent */
  char* version;
  char* path; /* decoded, without the query */
  char* query; /* the raw query string, "" when none */
  UrukHeader hdrs[96];
  int nh;
  char* body;
  size_t body_len;
  int keep_alive;
} UrukHttpReq;
typedef struct UrukResp {
  int status;
  const char* ctype;
  char* ctype_owned;
  char* body;
  size_t len;
  char* headers;
  int stream; /* 1: the event stream — http.c sends the events until the client goes away (page.c marks it) */
  long long stream_uid;    /* whose jobs the stream carries */
  char* stream_sid;        /* the session that authorized this stream */
  char* stream_scope;      /* the rows this stream's session has seen */
  long long stream_cursor; /* the event id to resume from (Last-Event-ID) */
} UrukResp;
typedef struct UrukConn { int fd; char* buf; size_t len, cap; int timed_out; } UrukConn;

static UrukResp* uruk_handle_safely(UrukHttpReq* q); /* page.c */
static int uruk_sup_wanted(UrukHttpReq* q);
static UrukResp* uruk_supervised_handle(UrukHttpReq* q);
static int uruk_sup_enabled(void);
static void uruk_sup_pool_start(void);
static void uruk_sup_pool_stop(void);

#define URUK_MAX_HEADER (64u * 1024u)
#define URUK_MAX_BODY (8u * 1024u * 1024u)

static void uruk_http_free(UrukHttpReq* q) {
  free(q->method);
  free(q->target);
  free(q->version);
  free(q->path);
  free(q->query);
  for (int i = 0; i < q->nh; i++) { free(q->hdrs[i].name); free(q->hdrs[i].value); }
  free(q->body);
  memset(q, 0, sizeof(*q));
}
static const char* uruk_hdr(UrukHttpReq* q, const char* name) {
  for (int i = 0; i < q->nh; i++)
    if (uruk_ieq(q->hdrs[i].name, name)) return q->hdrs[i].value;
  return 0;
}
/* the value of a cookie by name (malloc'd), or 0 */
static char* uruk_cookie(UrukHttpReq* q, const char* name) {
  const char* c = uruk_hdr(q, "Cookie");
  if (!c) return 0;
  size_t nl = strlen(name);
  const char* p = c;
  for (;;) {
    while (*p == ' ' || *p == ';') p++;
    if (!*p) return 0;
    if (!strncmp(p, name, nl) && p[nl] == '=') {
      const char* v = p + nl + 1;
      const char* e = strchr(v, ';');
      return uruk_strndup(v, e ? (size_t)(e - v) : strlen(v));
    }
    p = strchr(p, ';');
    if (!p) return 0;
  }
}
/* percent-decoding (and `+` as space when `form`) */
static char* uruk_url_decode(const char* s, size_t n, int form) {
  char* out = (char*)malloc(n + 1);
  if (!out) die("uruk: out of memory");
  size_t o = 0;
  for (size_t i = 0; i < n; i++) {
    if (s[i] == '%' && i + 2 < n && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
      char h[3] = { s[i + 1], s[i + 2], 0 };
      out[o++] = (char)strtol(h, 0, 16);
      i += 2;
    } else if (form && s[i] == '+') {
      out[o++] = ' ';
    } else {
      out[o++] = s[i];
    }
  }
  out[o] = 0;
  return out;
}

/* percent-encoding for a value that goes into a URL */
static char* uruk_url_encode(const char* s) {
  size_t n = strlen(s);
  char* out = (char*)malloc(n * 3 + 1);
  if (!out) die("uruk: out of memory");
  size_t o = 0;
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if (isalnum(c) || strchr("-_.~", c)) out[o++] = (char)c;
    else o += (size_t)sprintf(out + o, "%%%02X", c);
  }
  out[o] = 0;
  return out;
}

/* ---- reading ---- */
/* more bytes into the connection buffer: 1 got some, 0 peer closed,
   -1 error or idle timeout (`cn->timed_out`) */
static int uruk_fill(UrukConn* cn) {
  if (cn->len == cn->cap) {
    cn->cap = cn->cap ? cn->cap * 2 : 8192;
    char* nb = (char*)realloc(cn->buf, cn->cap);
    if (!nb) die("uruk: out of memory");
    cn->buf = nb;
  }
  ssize_t n = recv(cn->fd, cn->buf + cn->len, cn->cap - cn->len, 0);
  if (n > 0) {
    cn->len += (size_t)n;
    return 1;
  }
  if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) cn->timed_out = 1;
  return n == 0 ? 0 : -1;
}
/* parse one request from the buffer. 1 = parsed, 0 = the peer closed (or
   went quiet) before a request, -1 = malformed (the caller answers 400). */
static int uruk_read_request(UrukConn* cn, UrukHttpReq* q) {
  memset(q, 0, sizeof(*q));
  size_t hend = 0;
  for (;;) {
    for (size_t i = 0; i + 1 < cn->len; i++) {
      if (cn->buf[i] == '\n' && (cn->buf[i + 1] == '\n' || (cn->buf[i + 1] == '\r' && i + 2 < cn->len && cn->buf[i + 2] == '\n'))) {
        hend = i + (cn->buf[i + 1] == '\n' ? 2 : 3);
        break;
      }
    }
    if (hend) break;
    if (cn->len >= URUK_MAX_HEADER) return -1;
    int n = uruk_fill(cn);
    if (n <= 0) return (n == 0 || cn->timed_out) && cn->len == 0 ? 0 : -1;
  }
  /* the head, as lines */
  char* head = uruk_strndup(cn->buf, hend);
  char* save = 0;
  char* line = strtok_r(head, "\n", &save);
  int ok = line != 0;
  if (ok) {
    size_t ll = strlen(line);
    if (ll && line[ll - 1] == '\r') line[ll - 1] = 0;
    char* sp1 = strchr(line, ' ');
    char* sp2 = sp1 ? strchr(sp1 + 1, ' ') : 0;
    ok = sp1 && sp2 && sp2 > sp1 + 1;
    if (ok) {
      q->method = uruk_strndup(line, (size_t)(sp1 - line));
      q->target = uruk_strndup(sp1 + 1, (size_t)(sp2 - sp1 - 1));
      q->version = uruk_strdup(sp2 + 1);
    }
  }
  while (ok && (line = strtok_r(0, "\n", &save))) {
    size_t ll = strlen(line);
    if (ll && line[ll - 1] == '\r') line[ll - 1] = 0;
    if (!*line) break;
    char* colon = strchr(line, ':');
    ok = colon && q->nh < 96 && colon != line;
    if (!ok) break;
    *colon = 0;
    char* v = colon + 1;
    while (*v == ' ' || *v == '\t') v++;
    q->hdrs[q->nh].name = uruk_strdup(line);
    q->hdrs[q->nh].value = uruk_strdup(v);
    q->nh++;
  }
  free(head);
  if (!ok) return -1;
  q->keep_alive = !uruk_ieq(q->version, "HTTP/1.0");
  const char* conn = uruk_hdr(q, "Connection");
  if (conn) {
    if (strcasestr(conn, "close")) q->keep_alive = 0;
    else if (strcasestr(conn, "keep-alive")) q->keep_alive = 1;
  }
  /* path and query (an absolute-form target carries its authority: skip it) */
  const char* raw = q->target;
  if (uruk_starts(raw, "http://") || uruk_starts(raw, "https://")) {
    const char* sl = strchr(strstr(raw, "://") + 3, '/');
    if (sl) raw = sl;
    else raw = "/";
  }
  const char* qm = strchr(raw, '?');
  size_t plen = qm ? (size_t)(qm - raw) : strlen(raw);
  q->path = uruk_url_decode(raw, plen, 0);
  q->query = uruk_strndup(qm ? qm + 1 : "", qm ? strlen(qm + 1) : 0);
  /* the body: a length, never chunks */
  if (uruk_hdr(q, "Transfer-Encoding")) return -1;
  size_t need = 0;
  const char* cl = uruk_hdr(q, "Content-Length");
  if (cl) {
    char* e = 0;
    long long v = strtoll(cl, &e, 10);
    if (*e || v < 0 || (unsigned long long)v > URUK_MAX_BODY) return -1;
    need = (size_t)v;
  }
  while (cn->len < hend + need) {
    int n = uruk_fill(cn);
    if (n <= 0) return -1;
  }
  q->body = uruk_strndup(cn->buf + hend, need);
  q->body_len = need;
  memmove(cn->buf, cn->buf + hend + need, cn->len - hend - need);
  cn->len -= hend + need;
  return 1;
}

/* ---- writing ---- */
static const char* uruk_status_text(int s) {
  switch (s) {
    case 200: return "OK";
    case 303: return "See Other";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 428: return "Precondition Required";
    case 415: return "Unsupported Media Type";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "OK";
  }
}
static void uruk_send_all(int fd, const char* p, size_t n) {
  while (n) {
    ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
    if (w <= 0) return;
    p += w;
    n -= (size_t)w;
  }
}
/* `head_only` (a HEAD request): the headers with the body's length, no body */
static void uruk_send_response(int fd, int keep_alive, UrukResp* r, int head_only) {
  char* head = uruk_fmt("HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                        "X-Content-Type-Options: nosniff\r\nX-Uruk-Contract: 1\r\nReferrer-Policy: same-origin\r\nConnection: %s\r\n%s\r\n",
                        r->status, uruk_status_text(r->status), r->ctype, r->len, keep_alive ? "keep-alive" : "close",
                        r->headers ? r->headers : "");
  uruk_send_all(fd, head, strlen(head));
  if (!head_only) uruk_send_all(fd, r->body, r->len);
  free(head);
}
static UrukResp* uruk_resp_new(int status, const char* ctype) {
  UrukResp* r = (UrukResp*)calloc(1, sizeof(UrukResp));
  if (!r) die("uruk: out of memory");
  r->status = status;
  r->ctype = ctype;
  r->body = uruk_strdup("");
  return r;
}
static void uruk_resp_set(UrukResp* r, const char* text) {
  free(r->body);
  r->body = uruk_strdup(text);
  r->len = strlen(text);
}
static void uruk_resp_free(UrukResp* r) {
  if (!r) return;
  free(r->body);
  free(r->headers);
  free(r->ctype_owned);
  free(r->stream_sid);
  free(r->stream_scope);
  free(r);
}

/* ---- a connection ---- */
/* the event stream: the headers, then one frame per job event of this
   principal as it happens (jobs.c frames them), a heartbeat to keep the
   connection honest, until the client goes away or the host stops. The
   loop touches no cell (the frames are the host's memory), so it runs
   outside every collector region. */
static int uruk_stream_send(int fd, const char* p, size_t n) {
  while (n) {
    ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
    if (w <= 0) return 0;
    p += w;
    n -= (size_t)w;
  }
  return 1;
}
static int uruk_client_gone(int fd) {
  char c;
  ssize_t n = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
  return n == 0; /* 0: the peer closed; -1 (EAGAIN): still there */
}
static void uruk_stream_conn(int fd, UrukResp* r) {
  static const char head[] =
      "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=utf-8\r\n"
      "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
      "X-Uruk-Contract: 1\r\nConnection: keep-alive\r\n\r\n";
  if (!uruk_stream_send(fd, head, sizeof(head) - 1)) return;
  if (!uruk_stream_send(fd, "retry: 2000\n\n", 13)) return;
  long long cursor = r->stream_cursor;
  long long last_hb = uruk_now_ms();
  while (!uruk_shutdown) {
    if (!uruk_stream_authorized(r->stream_sid, r->stream_uid)) return;
    UrukBuf frames;
    memset(&frames, 0, sizeof(frames));
    int one;
    while ((one = uruk_stream_next(r->stream_uid, &cursor, r->stream_scope, &frames)) > 0) {
    }
    if (one < 0) {
      uruk_buf_free(&frames);
      return; /* access was revoked while the stream was open */
    }
    if (frames.n) {
      int ok = uruk_stream_send(fd, frames.p, frames.n);
      uruk_buf_free(&frames);
      if (!ok) return;
      last_hb = uruk_now_ms();
      continue;
    }
    uruk_buf_free(&frames);
    if (uruk_client_gone(fd)) return;
    if (uruk_now_ms() - last_hb > 5000) {
      if (!uruk_stream_send(fd, ": keep-alive\n\n", 14)) return;
      last_hb = uruk_now_ms();
    }
    uruk_jobs_wait(200);
  }
}
static void* uruk_conn_thread(void* arg) {
  UrukConn* cn = (UrukConn*)arg;
  int one = 1;
  setsockopt(cn->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  struct timeval tv = { 15, 0 };
  setsockopt(cn->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  for (int served = 0; served < 1000 && !uruk_shutdown; served++) {
    UrukHttpReq req;
    int n = uruk_read_request(cn, &req);
    if (n <= 0) {
      /* a request read only in part is freed like a whole one */
      uruk_http_free(&req);
      if (n < 0 && !uruk_shutdown) {
        static const char bad[] = "HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\nContent-Length: 12\r\nConnection: close\r\n\r\nbad request\n";
        uruk_send_all(cn->fd, bad, sizeof(bad) - 1);
      }
      break;
    }
    int keep = req.keep_alive;
    int head_only = !strcmp(req.method, "HEAD");
    atomic_fetch_add(&uruk_requests, 1);
    /* every cell this thread makes or uses is made and used inside the
       region; the response that leaves it is the host's own memory */
    UrukResp* r;
    if (uruk_sup_wanted(&req)) {
      r = uruk_supervised_handle(&req);
    } else {
      uruk_gc_enter();
      r = uruk_handle_safely(&req);
      uruk_gc_leave();
    }
    if (r->stream) {
      /* the event stream owns the connection until the client goes away */
      uruk_stream_conn(cn->fd, r);
      uruk_resp_free(r);
      uruk_http_free(&req);
      break;
    }
    uruk_send_response(cn->fd, keep, r, head_only);
    uruk_resp_free(r);
    uruk_http_free(&req);
    if (!keep) break;
  }
  close(cn->fd);
  free(cn->buf);
  free(cn);
  return 0;
}

static void uruk_on_signal(int sig) {
  (void)sig;
  uruk_shutdown = 1;
  if (uruk_listen_fd >= 0) shutdown(uruk_listen_fd, SHUT_RDWR);
}

/* `serve` — → status: start the native host and return its exit status at
   shutdown (SIGINT or SIGTERM). URUK_ADDR / URUK_PORT choose the
   listener (default 127.0.0.1:8080; URUK_ADDR=* binds every interface).
   URUK_DB set: the durable-jobs ledger opens here — recovered work is
   queued before the listener accepts (an app that never submits jobs
   opens no ledger; the first job op opens one). */
static void op_uruk_serve(Ctx* cx) {
  uf_ext_send_register(uruk_ext_send);
  uruk_users_init();
  const char* client_path = getenv("URUK_CLIENT_MODULE");
  if (client_path && *client_path) {
    FILE* f = fopen(client_path, "rb");
    if (!f) uruk_fail("serve: cannot read URUK_CLIENT_MODULE '%s'", client_path);
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); uruk_fail("serve: cannot seek URUK_CLIENT_MODULE '%s'", client_path); }
    long n = ftell(f);
    if (n < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); uruk_fail("serve: cannot size URUK_CLIENT_MODULE '%s'", client_path); }
    char* text = (char*)malloc((size_t)n + 1);
    if (!text) { fclose(f); die("uruk: out of memory"); }
    size_t got = fread(text, 1, (size_t)n, f);
    fclose(f);
    if (got != (size_t)n) { free(text); uruk_fail("serve: cannot read URUK_CLIENT_MODULE '%s'", client_path); }
    text[n] = 0;
    uruk_client_module = text;
  }
  if (!uruk_nroutes) uruk_fail("serve: nothing to serve — register a page or an api before `ret serve`");
  if (getenv("URUK_DB") || uruk_sup_enabled()) {
    uruk_jobs_boot();
    uruk_store_load();
  }
  const char* addr = uruk_env("URUK_ADDR", "127.0.0.1");
  const char* port = uruk_env("URUK_PORT", "8080");
  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE | AI_NUMERICHOST | AI_NUMERICSERV;
  struct addrinfo* res = 0;
  int gai = getaddrinfo(strcmp(addr, "*") == 0 ? 0 : addr, port, &hints, &res);
  if (gai) uruk_fail("serve: cannot resolve %s:%s: %s", addr, port, gai_strerror(gai));
  int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (fd < 0) {
    int e = errno;
    freeaddrinfo(res);
    uruk_fail("serve: socket: %s", strerror(e));
  }
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  if (bind(fd, res->ai_addr, res->ai_addrlen) || listen(fd, 256)) {
    int e = errno;
    close(fd);
    freeaddrinfo(res);
    uruk_fail("serve: cannot listen on %s:%s: %s", addr, port, strerror(e));
  }
  freeaddrinfo(res);
  uruk_listen_fd = fd;
  signal(SIGPIPE, SIG_IGN);
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = uruk_on_signal;
  sigaction(SIGINT, &sa, 0);
  sigaction(SIGTERM, &sa, 0);
  uruk_log("listening on http://%s:%s (%d route%s)", addr, port, uruk_nroutes, uruk_nroutes == 1 ? "" : "s");
  /* from here on, routes and models are the deployment's: a handler may
     only expose actions */
  uruk_serving = 1;
  uruk_sup_pool_start();
  while (!uruk_shutdown) {
    struct pollfd p = { fd, POLLIN, 0 };
    int n = poll(&p, 1, 200);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0 || !(p.revents & POLLIN)) {
      uruk_gc_idle();
      continue;
    }
    int cfd = accept(fd, 0, 0);
    if (cfd < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == ECONNABORTED) continue;
      uruk_log("accept: %s", strerror(errno));
      break;
    }
    UrukConn* cn = (UrukConn*)calloc(1, sizeof(UrukConn));
    if (!cn) die("uruk: out of memory");
    cn->fd = cfd;
    pthread_t th;
    /* the new thread enters a region itself before it touches a cell; the
       accept loop holds none (a worker count is released only by the
       thread that opened it) */
    if (pthread_create(&th, 0, uruk_conn_thread, cn)) {
      close(cfd);
      free(cn);
      continue;
    }
    pthread_detach(th);
  }
  close(fd);
  uruk_listen_fd = -1;
  /* the pools finish the claims they hold, then stop; the ledger closes */
  uruk_sup_pool_stop();
  uruk_jobs_stop();
  uruk_log("stopped after %ld request(s), %ld failure(s)", (long)uruk_requests, (long)uruk_failures);
  pushi(cx, 0);
}
