/* uruk durable model storage — included after jobs.c and weave.c.
   URUK_DB enables SQLite-backed model rows. The in-memory tables remain the
   read cache; commits update both the cache and the ledger in one transaction. */

static int uruk_store_tx_begin(void) {
  /* The ledger transaction also covers staged jobs when model rows are
     process-memory only.  The caller decides whether durable rows need a
     transaction; opening the default ledger is sufficient for jobs. */
  if (!uruk_jobs_need()) return -1;
  pthread_mutex_lock(&uruk_db_mu);
  uruk_db_external_tx = 1;
  if (sqlite3_exec(uruk_db, "BEGIN IMMEDIATE", 0, 0, 0) != SQLITE_OK) {
    uruk_db_external_tx = 0;
    pthread_mutex_unlock(&uruk_db_mu);
    return -1;
  }
  return 0;
}

static int uruk_store_tx_commit(void) {
  if (!uruk_db_external_tx) return 0;
  int rc = sqlite3_exec(uruk_db, "COMMIT", 0, 0, 0);
  if (rc != SQLITE_OK) sqlite3_exec(uruk_db, "ROLLBACK", 0, 0, 0);
  uruk_db_external_tx = 0;
  pthread_mutex_unlock(&uruk_db_mu);
  return rc == SQLITE_OK ? 0 : -1;
}

static void uruk_store_tx_rollback(void) {
  if (!uruk_db_external_tx) return;
  sqlite3_exec(uruk_db, "ROLLBACK", 0, 0, 0);
  uruk_db_external_tx = 0;
  pthread_mutex_unlock(&uruk_db_mu);
}

typedef struct UrukModelBackup {
  UrukModel* m;
  UrukRow* rows;
  int n;
} UrukModelBackup;

static void uruk_row_backup_clear(UrukRow* row, int nfields) {
  if (!row) return;
  for (int f = 0; f < nfields; f++) uruk_value_clear(&row->vals[f]);
  free(row->vals);
  row->vals = 0;
}

static UrukModelBackup* uruk_store_backup(int* count) {
  *count = 0;
  int n = uruk_nmodels;
  UrukModelBackup* backups = (UrukModelBackup*)calloc((size_t)(n ? n : 1), sizeof(*backups));
  if (!backups) return 0;
  for (int i = 0; i < n; i++) {
    UrukModel* m = uruk_models[i];
    UrukTable* table = m->table;
    UrukModelBackup* b = &backups[i];
    b->m = m;
    b->n = table->n;
    b->rows = (UrukRow*)calloc((size_t)(b->n ? b->n : 1), sizeof(UrukRow));
    if (!b->rows) {
      for (int j = 0; j < i; j++) {
        for (int k = 0; k < backups[j].n; k++) uruk_row_backup_clear(&backups[j].rows[k], backups[j].m->nfields);
        free(backups[j].rows);
      }
      free(backups);
      return 0;
    }
    for (int j = 0; j < b->n; j++) {
      UrukRow* src = &table->rows[j];
      UrukRow* dst = &b->rows[j];
      dst->id = src->id;
      dst->revision = src->revision;
      dst->vals = (UrukValue*)calloc((size_t)(m->nfields ? m->nfields : 1), sizeof(UrukValue));
      if (!dst->vals) {
        for (int k = 0; k < j; k++) uruk_row_backup_clear(&b->rows[k], m->nfields);
        free(b->rows);
        for (int k = 0; k < i; k++) {
          for (int q = 0; q < backups[k].n; q++) uruk_row_backup_clear(&backups[k].rows[q], backups[k].m->nfields);
          free(backups[k].rows);
        }
        free(backups);
        return 0;
      }
      for (int f = 0; f < m->nfields; f++) {
        dst->vals[f] = src->vals[f];
        if (src->vals[f].tag == URK_STR) {
          dst->vals[f].s = uruk_dupn(src->vals[f].s ? src->vals[f].s : "", src->vals[f].s ? strlen(src->vals[f].s) : 0);
          if (!dst->vals[f].s) {
            for (int q = 0; q <= j; q++) uruk_row_backup_clear(&b->rows[q], m->nfields);
            free(b->rows);
            for (int k = 0; k < i; k++) {
              for (int q = 0; q < backups[k].n; q++) uruk_row_backup_clear(&backups[k].rows[q], backups[k].m->nfields);
              free(backups[k].rows);
            }
            free(backups);
            return 0;
          }
        }
      }
    }
  }
  *count = n;
  return backups;
}

static void uruk_store_backup_free(UrukModelBackup* backups, int n) {
  if (!backups) return;
  for (int i = 0; i < n; i++) {
    for (int j = 0; j < backups[i].n; j++) uruk_row_backup_clear(&backups[i].rows[j], backups[i].m->nfields);
    free(backups[i].rows);
  }
  free(backups);
}

static void uruk_store_restore(UrukModelBackup* backups, int n) {
  if (!backups) return;
  for (int i = 0; i < n; i++) {
    UrukModel* m = backups[i].m;
    UrukTable* table = m->table;
    for (int j = 0; j < table->n; j++) uruk_row_backup_clear(&table->rows[j], m->nfields);
    free(table->rows);
    table->rows = backups[i].rows;
    table->n = backups[i].n;
    table->cap = backups[i].n;
    backups[i].rows = 0;
    backups[i].n = 0;
  }
  free(backups);
}

static char* uruk_row_json(UrukModel* m, UrukRow* row) {
  UrukBuf b;
  memset(&b, 0, sizeof(b));
  uruk_buf_puts(&b, "{");
  for (int f = 0; f < m->nfields; f++) {
    if (f) uruk_buf_puts(&b, ",");
    char* name = uruk_json_quote(m->fields[f].name);
    uruk_buf_puts(&b, name);
    free(name);
    uruk_buf_puts(&b, ":");
    UrukValue* v = &row->vals[f];
    if (v->tag == URK_STR) {
      char* text = uruk_json_quote(v->s ? v->s : "");
      uruk_buf_puts(&b, text);
      free(text);
    } else if (v->tag == URK_FLOAT) {
      uruk_buf_printf(&b, "%.17g", v->f);
    } else if (v->tag == URK_BOOL) {
      uruk_buf_puts(&b, v->i ? "true" : "false");
    } else {
      uruk_buf_printf(&b, "%lld", (long long)v->i);
    }
  }
  uruk_buf_puts(&b, "}");
  return uruk_buf_take(&b);
}

static int uruk_store_persist_row(UrukModel* m, long long id) {
  if (!getenv("URUK_DB") || !uruk_db_ok) return 0;
  UrukRow* row = uruk_row_find(m, id);
  if (!row) return -1;
  char* json = uruk_row_json(m, row);
  sqlite3_stmt* q = 0;
  const char* sql = "INSERT INTO uruk_rows(model,id,revision,payload) VALUES(?,?,?,?) "
                    "ON CONFLICT(model,id) DO UPDATE SET revision=excluded.revision,payload=excluded.payload";
  if (sqlite3_prepare_v2(uruk_db, sql, -1, &q, 0) != SQLITE_OK) {
    free(json);
    return -1;
  }
  sqlite3_bind_text(q, 1, m->name, -1, SQLITE_STATIC);
  sqlite3_bind_int64(q, 2, id);
  sqlite3_bind_int64(q, 3, row->revision);
  sqlite3_bind_text(q, 4, json, -1, SQLITE_TRANSIENT);
  int ok = sqlite3_step(q) == SQLITE_DONE;
  sqlite3_finalize(q);
  free(json);
  return ok ? 0 : -1;
}

static int uruk_store_loaded;
static void uruk_store_load(void) {
  if (uruk_store_loaded || !getenv("URUK_DB") || !uruk_db_ok) return;
  uruk_store_loaded = 1;
  sqlite3_stmt* q = 0;
  if (sqlite3_prepare_v2(uruk_db, "SELECT model,id,revision,payload FROM uruk_rows", -1, &q, 0) != SQLITE_OK) return;
  while (sqlite3_step(q) == SQLITE_ROW) {
    const char* model = (const char*)sqlite3_column_text(q, 0);
    long long id = sqlite3_column_int64(q, 1);
    long long revision = sqlite3_column_int64(q, 2);
    const char* json = (const char*)sqlite3_column_text(q, 3);
    UrukModel* m = uruk_model_find(model ? model : "");
    if (!m || !json) continue;
    Cell parsed = uruk_from_json(main_cx, json);
    UF_PROTECT((void**)(void*)&parsed.i);
    long long uid = 0;
    Cell owner = uf_mki(0);
    if (uruk_map_get(parsed, "owner", &owner) && owner.tag == T_INT) uid = owner.i;
    UrukRow* row = uruk_row_create(m, id, uid);
    if (row) {
      row->revision = revision;
      for (int f = 0; f < m->nfields; f++) {
        Cell value = uf_mki(0);
        if (!uruk_map_get(parsed, m->fields[f].name, &value)) continue;
        UrukValue decoded;
        int oom = 0;
        if (uruk_value_from_cell(m->fields[f].tag, value, &decoded, &oom)) {
          uruk_value_clear(&row->vals[f]);
          row->vals[f] = decoded;
        }
      }
    }
    UF_UNPROTECT();
  }
  sqlite3_finalize(q);
}
