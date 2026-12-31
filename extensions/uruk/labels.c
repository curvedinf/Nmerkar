/* uruk labels — an application label by name, for template expressions
   that call one (`{isClear(count) ? … : …}`) and for recovering a durable
   job's worker after a restart (Nmerkar-Uruk.md, "Durable execution and
   recovery": the durable record stores registered identifiers, not
   executable addresses).

   Two sources, both published by the build and alive for the process's
   life:
   - `uf_fns` — the runtime's registry of every label *reference* the
     program created (a bare label name is an implicit fn reference, v16).
     Covers any label the running program has already mentioned; a fresh
     process has not yet mentioned a label whose only use is inside
     another label's body.
   - the site table `uf_sites` (always on) and `uf_spawn_ltab` (the label
     code addresses, in ascending label order, published by nk_run on
     entry): together they give the address of *any* label by its display
     name, whatever has run. The site table's label entries and the spawn
     table's addresses list the same pcs ascending, so the i-th entry of
     one is the i-th of the other; a one-time count check proves the
     correspondence before it is trusted (two labels sharing a pc would
     break it — then this path stays off and recovery says so). */

/* own UfFn records for rebuilt fn cells: the registry interned by address
   holds nothing for a label this process never referenced, so a recovered
   cell points at one of these. T_FN cells are never GC-marked (the marker
   only follows T_PTR), and these are never freed. */
#define URUK_LABREC 128
static UfFn uruk_labrec[URUK_LABREC];
static int uruk_labrec_n;

#ifdef UF_URUK_HAS_LTAB
/* Make a fn cell from the compiler's label table without pushing it on the
   caller's stack. The registry is static and shared by all request threads;
   use the same address-interning rule as uf_mkfn, but return the cell. */
static Cell uruk_label_cell_from_table(const UrukLabelEntry* e) {
  UfFn* rec = 0;
  pthread_mutex_lock(&uf_fn_mu);
  for (int k = 0; k < uf_nfn; k++) {
    if (uf_fns[k].addr == e->addr) { rec = &uf_fns[k]; break; }
  }
  if (!rec) {
    if (uf_nfn >= UF_MAXFN) {
      pthread_mutex_unlock(&uf_fn_mu);
      die("too many distinct label references (>4096)");
    }
    rec = &uf_fns[uf_nfn++];
    rec->addr = e->addr;
    rec->ar = (int)e->arity;
    rec->nm = e->label;
  }
  pthread_mutex_unlock(&uf_fn_mu);
  Cell c;
  c.tag = T_FN;
  c.i = (int64_t)rec;
  return c;
}
#endif

/* count/parity of the two label tables, checked once before the
   reconstruction path is trusted (jobs.c calls this at boot) */
static int uruk_lab_checked = 0;
static int uruk_lab_tables_ok = 0;

/* the pcs at which a program label starts, ascending: the site table
   carries the enclosing label's name per instruction, so a label starts
   wherever the name appears or changes. pc 0 is the main flow (name 0)
   unless a label truly sits there. Writes the entries into `buf` (at most
   `n`; a label beyond that is only counted) and answers the total. */
static long uruk_label_pcs(long* buf, long n) {
  long found = 0;
  const UfSite* s = uf_sites;
  long ns = uf_nsites;
  const char* prev = 0;
  for (long i = 0; i < ns; i++) {
    const char* lab = s[i].lab;
    int is_entry = lab != 0 && (i == 0 || prev == 0 || strcmp(lab, prev) != 0);
    if (is_entry) {
      if (found < n) buf[found] = i;
      found++;
    }
    prev = lab;
  }
  return found;
}

/* the code address of the label at entry `idx` (ascending label order),
   through the spawn table nk_run published */
static const void* uruk_label_addr(long idx) {
  if (!uf_spawn_ltab) return 0;
  return uf_spawn_ltab[idx];
}

/* the label's entry index and pc by display name: -1 when absent. `name`
   may be qualified ("tu:label") — the site table carries the display
   (unmangled) name, so a qualified name is matched by its part after the
   last ':' when the whole of it matches nothing. */
static long uruk_label_entry(const char* name) {
  if (!uf_sites || !uf_spawn_ltab) return -1;
  long buf[2048];
  long n = uruk_label_pcs(buf, 2048);
  const char* tail = strrchr(name, ':');
  tail = tail ? tail + 1 : 0;
  for (long i = 0; i < n; i++) {
    const char* lab = uf_sites[buf[i]].lab;
    if (lab && (!strcmp(lab, name) || (tail && !strcmp(lab, tail)))) return i;
  }
  return -1;
}

/* one-time: the two tables list the same labels, in the same order */
static void uruk_label_tables_check(void) {
  if (uruk_lab_checked) return;
  uruk_lab_checked = 1;
  uruk_lab_tables_ok = 0;
  if (!uf_sites || !uf_spawn_ltab) return;
  long n = uruk_label_pcs(0, 0);
  long m = 0;
  while (uf_spawn_ltab[m]) m++;
  if (n == m && n > 0) uruk_lab_tables_ok = 1;
}

/* a fn cell for `name` at `arity` (the arity from the durable record:
   cells carry their declared arity, and uf_call_fn checks it). Answers 0
   when the label cannot be found. The name recorded in the cell is the
   durable record's, so diagnostics name what ran. */
static int uruk_label_by_name(const char* name, int arity, Cell* fn) {
#ifdef UF_URUK_HAS_LTAB
  /* The build plan is complete even when a label has never been referenced
   * by the parent process. Prefer it over the site/spawn fallback, whose
   * tables need not have the same cardinality in a multi-TU build. */
  if (uf_uruk_ltab) {
    const char* tail = strrchr(name, ':');
    tail = tail ? tail + 1 : name;
    for (long i = 0; i < uf_uruk_ltab_n; i++) {
      const UrukLabelEntry* e = &uf_uruk_ltab[i];
      if (!strcmp(e->label, name) || !strcmp(e->name, name) || !strcmp(e->name, tail)) {
        *fn = uruk_label_cell_from_table(e);
        return 1;
      }
    }
  }
#endif
  /* 1. the running program's own references: exact name */
  pthread_mutex_lock(&uf_fn_mu);
  UfFn* found = 0;
  for (int k = 0; k < uf_nfn && !found; k++)
    if (!strcmp(uf_fns[k].nm, name)) found = &uf_fns[k];
  pthread_mutex_unlock(&uf_fn_mu);
  if (found) {
    fn->tag = T_FN;
    fn->i = (int64_t)found;
    return 1;
  }
  /* 2. any label, by display name, through the site+spawn tables */
  uruk_label_tables_check();
  if (!uruk_lab_tables_ok) return 0;
  long idx = uruk_label_entry(name);
  if (idx < 0) return 0;
  const void* addr = uruk_label_addr(idx);
  if (!addr) return 0;
  if (uruk_labrec_n >= URUK_LABREC) return 0;
  UfFn* rec = &uruk_labrec[uruk_labrec_n++];
  rec->addr = addr;
  rec->ar = arity;
  rec->nm = name; /* the caller keeps the name (the durable record) */
  fn->tag = T_FN;
  fn->i = (int64_t)rec;
  return 1;
}

/* an application label by name for a template expression: the name as
   written in the template (unqualified) against the registry's qualified
   names ("main:isClear"). 0 when no label of that name has run. */
static int uruk_label_lookup(UrukReq* r, const char* name, Cell* fn) {
  (void)r;
#ifdef UF_URUK_HAS_LTAB
  /* The build plan knows every label, including one never referenced by an
     executing instruction. Prefer that complete table over the fallback
     registries; the compiler rejects duplicate bare names in Uruk builds. */
  if (uf_uruk_ltab) {
    for (long i = 0; i < uf_uruk_ltab_n; i++) {
      if (!strcmp(uf_uruk_ltab[i].name, name)) {
        *fn = uruk_label_cell_from_table(&uf_uruk_ltab[i]);
        return 1;
      }
    }
  }
#endif
  size_t nl = strlen(name);
  pthread_mutex_lock(&uf_fn_mu);
  UfFn* exact = 0;
  UfFn* suffix = 0;
  for (int k = 0; k < uf_nfn; k++) {
    const char* nm = uf_fns[k].nm;
    if (!strcmp(nm, name)) {
      exact = &uf_fns[k];
      break;
    }
    size_t ml = strlen(nm);
    if (!suffix && ml > nl + 1 && nm[ml - nl - 1] == ':' && !strcmp(nm + ml - nl, name)) suffix = &uf_fns[k];
  }
  pthread_mutex_unlock(&uf_fn_mu);
  UfFn* found = exact ? exact : suffix;
  if (!found) return 0;
  fn->tag = T_FN;
  fn->i = (int64_t)found;
  return 1;
}
