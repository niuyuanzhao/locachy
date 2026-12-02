/*
 * search-index.c: portable SQLite/FTS5 index engine for LOCachy global search.
 *
 * Strictly standard C + POSIX (faccessat) + sqlite3; no Linux-only headers.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "search-index.h"
#include "base.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PATH_CACHE_SLOTS 1024 /* power of two */
#define SHORT_LIKE_SCAN  2000

struct path_cache_entry {
    int64_t  dir_id;
    uint64_t stamp;
    char     path[SEARCH_PATH_MAX];
};

/* The prepared statements: X(id, sql). Hit queries share columns 0..5
 * (id, dir, name, size, mtime, kind); 6 is the bm25 rank, 7 a body preview or
 * snippet. */
#define STATEMENTS(X) \
    X(DIR_UPSERT, "INSERT INTO dirs(parent, name, mtime, gen) VALUES (?1, ?2, ?3, ?4) " \
        "ON CONFLICT(parent, name) DO UPDATE SET mtime=excluded.mtime, gen=excluded.gen RETURNING id;") \
    X(DIR_FIND, "SELECT id, mtime FROM dirs WHERE parent=?1 AND name=?2;") \
    X(DIR_PARENT, "SELECT parent, name FROM dirs WHERE id=?1;") \
    X(DIR_UNDER, "WITH RECURSIVE up(id) AS (SELECT ?1 UNION SELECT d.parent FROM dirs d JOIN up ON d.id = up.id " \
        "WHERE d.parent > 0) SELECT count(*) FROM up WHERE id=?2;") \
    X(DIR_MOVE, "UPDATE dirs SET parent=?2, name=?3 WHERE id=?1;") \
    X(FILE_FIND, "SELECT id, size, mtime, text_state FROM files WHERE dir=?1 AND name=?2;") \
    X(FILE_INSERT, "INSERT INTO files(dir, name, size, mtime, kind, gen, text_state) " \
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7) RETURNING id;") \
    X(FILE_UPDATE, "UPDATE files SET size=?2, mtime=?3, kind=?4, gen=?5, text_state=?6 WHERE id=?1;") \
    X(FILE_MOVE, "UPDATE files SET dir=?2, name=?3 WHERE id=?1;") \
    X(FILE_TEXT_STATE, "UPDATE files SET text_state=?2 WHERE id=?1;") \
    X(DOC_FTS_DEL, "DELETE FROM docs_fts WHERE rowid=?1;") \
    X(DOC_UNI_DEL, "DELETE FROM docs_uni WHERE rowid=?1;") \
    X(DOC_FTS_INS, "INSERT INTO docs_fts(rowid, body) VALUES (?1, ?2);") \
    X(DOC_UNI_INS, "INSERT INTO docs_uni(rowid, body) VALUES (?1, ?2);") \
    X(PENDING_DOCS, "SELECT id, dir, name, size, mtime FROM files " \
        "WHERE text_state IN (0, 3) ORDER BY mtime DESC, id ASC LIMIT ?1;") \
    X(QUERY_NAMES_FTS, "SELECT f.id, f.dir, f.name, f.size, f.mtime, f.kind, bm25(names_fts) AS rank " \
        "FROM names_fts JOIN files f ON f.id = names_fts.rowid WHERE names_fts MATCH ?1 " \
        "ORDER BY rank ASC, length(f.name) ASC, f.mtime DESC LIMIT ?2;") \
    X(QUERY_NAMES_PREFIX, "SELECT id, dir, name, size, mtime, kind FROM files " \
        "WHERE name COLLATE NOCASE >= ?1 AND name COLLATE NOCASE < ?2 ORDER BY length(name) ASC, mtime DESC LIMIT ?3;") \
    X(QUERY_NAMES_LIKE, "SELECT id, dir, name, size, mtime, kind FROM (" \
        "SELECT id, dir, name, size, mtime, kind FROM files ORDER BY mtime DESC LIMIT ?3" \
        ") WHERE name LIKE ?1 ESCAPE '\\' ORDER BY length(name) ASC, mtime DESC LIMIT ?2;") \
    X(QUERY_DOCS_FTS, "SELECT m.id, m.dir, m.name, m.size, m.mtime, m.kind, m.rank, " \
        "COALESCE(substr(u.body, 1, 16384), '') FROM (" \
        "SELECT f.id, f.dir, f.name, f.size, f.mtime, f.kind, bm25(docs_fts) AS rank " \
        "FROM docs_fts JOIN files f ON f.id = docs_fts.rowid WHERE docs_fts MATCH ?1 ORDER BY rank ASC, f.mtime DESC LIMIT ?2" \
        ") m LEFT JOIN docs_uni u ON u.rowid = m.id ORDER BY m.rank ASC, m.mtime DESC;") \
    X(QUERY_DOCS_UNI, "SELECT f.id, f.dir, f.name, f.size, f.mtime, f.kind, bm25(docs_uni) AS rank, " \
        "snippet(docs_uni, 0, '', '', '...', 16) FROM docs_uni JOIN files f ON f.id = docs_uni.rowid " \
        "WHERE docs_uni MATCH ?1 ORDER BY rank ASC, f.mtime DESC LIMIT ?2;") \
    X(GEN_SET, "INSERT INTO meta(key, value) VALUES ('generation', ?1) " \
        "ON CONFLICT(key) DO UPDATE SET value=excluded.value;") \
    X(GEN_GET, "SELECT COALESCE((SELECT CAST(value AS INTEGER) FROM meta WHERE key='generation'), 0);") \
    X(COUNT_FILES, "SELECT count(*) FROM files;") \
    X(COUNT_DOCS, "SELECT count(*) FROM files WHERE text_state=1;")

#define STMT_ID(id, sql) ST_##id,
#define STMT_SQL(id, sql) sql,
enum stmt_id { STATEMENTS(STMT_ID) ST_COUNT };
static const char *const k_stmt_sql[ST_COUNT] = { STATEMENTS(STMT_SQL) };

struct search_index {
    sqlite3 *db;
    int      in_tx;
    int64_t  current_gen;
    uint64_t path_cache_epoch;
    struct path_cache_entry path_cache[PATH_CACHE_SLOTS];
    sqlite3_stmt *st[ST_COUNT];
    char errmsg[256];
};

static void set_sql_err(struct search_index *idx, const char *ctx)
{
    const char *m = idx->db ? sqlite3_errmsg(idx->db) : "no database";
    snprintf(idx->errmsg, sizeof idx->errmsg, "%s: %s", ctx, m ? m : "unknown sqlite error");
}

const char *search_index_errmsg(const struct search_index *idx)
{
    return idx ? idx->errmsg : "";
}

static void invalidate_path_cache(struct search_index *idx)
{
    if (++idx->path_cache_epoch == 0) {
        memset(idx->path_cache, 0, sizeof idx->path_cache);
        idx->path_cache_epoch = 1;
    }
}

static int exec_sql(struct search_index *idx, const char *sql)
{
    if (sqlite3_exec(idx->db, sql, NULL, NULL, NULL) == SQLITE_OK) return SEARCH_OK;
    set_sql_err(idx, sql);
    return SEARCH_ERR_SQLITE;
}

static int prepare_stmt(struct search_index *idx, const char *sql, sqlite3_stmt **out)
{
    if (sqlite3_prepare_v2(idx->db, sql, -1, out, NULL) == SQLITE_OK) return SEARCH_OK;
    set_sql_err(idx, "prepare");
    return SEARCH_ERR_SQLITE;
}

/* One ad hoc statement, ?1 bound to val when it has one: column 0 of its
 * first row, or the rows it changed; SEARCH_ERR_SQLITE on failure. */
static int64_t run_sql(struct search_index *idx, const char *sql, int64_t val)
{
    sqlite3_stmt *st = NULL;
    if (prepare_stmt(idx, sql, &st) != SEARCH_OK) return SEARCH_ERR_SQLITE;
    if (sqlite3_bind_parameter_count(st) > 0) sqlite3_bind_int64(st, 1, val);
    int rc = sqlite3_step(st);
    int64_t v = rc == SQLITE_ROW ? sqlite3_column_int64(st, 0) : sqlite3_changes64(idx->db);
    sqlite3_finalize(st);
    if (rc == SQLITE_ROW || rc == SQLITE_DONE) return v;
    set_sql_err(idx, sql);
    return SEARCH_ERR_SQLITE;
}

/* Reset and bind a prepared statement using a format string:
 * 'i' = int, 'q' = int64_t, 's' = NUL-terminated text, 'n' = (const char *, int len). */
static sqlite3_stmt *stmt_bind(struct search_index *idx, enum stmt_id id, const char *fmt, ...)
{
    sqlite3_stmt *st = idx->st[id];
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);
    va_list ap;
    va_start(ap, fmt);
    for (int col = 1; *fmt; fmt++, col++) {
        if (*fmt == 'i') sqlite3_bind_int(st, col, va_arg(ap, int));
        else if (*fmt == 'q') sqlite3_bind_int64(st, col, va_arg(ap, int64_t));
        else {
            const char *s = va_arg(ap, const char *);
            sqlite3_bind_text(st, col, s, *fmt == 'n' ? va_arg(ap, int) : -1, SQLITE_TRANSIENT);
        }
    }
    va_end(ap);
    return st;
}

/* Step st once and reset it: column 0 of its row (want_row), or SEARCH_OK when
 * it finished (!want_row); SEARCH_ERR_SQLITE otherwise. */
static int64_t stmt_run(struct search_index *idx, sqlite3_stmt *st, int want_row, const char *tag)
{
    int rc = sqlite3_step(st);
    int64_t v = rc == SQLITE_ROW ? sqlite3_column_int64(st, 0) : SEARCH_OK;
    sqlite3_reset(st);
    if (rc == (want_row ? SQLITE_ROW : SQLITE_DONE)) return v;
    set_sql_err(idx, tag);
    return SEARCH_ERR_SQLITE;
}

static const char k_schema_sql[] =
    "BEGIN IMMEDIATE;"
    "CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);"
    "CREATE TABLE IF NOT EXISTS dirs ("
    "    id INTEGER PRIMARY KEY, parent INTEGER NOT NULL DEFAULT 0,"
    "    name TEXT NOT NULL, mtime INTEGER NOT NULL DEFAULT 0,"
    "    gen INTEGER NOT NULL, UNIQUE(parent, name)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_dirs_parent ON dirs(parent);"
    "CREATE INDEX IF NOT EXISTS idx_dirs_gen ON dirs(gen);"
    "CREATE TABLE IF NOT EXISTS files ("
    "    id INTEGER PRIMARY KEY, dir INTEGER NOT NULL, name TEXT NOT NULL,"
    "    size INTEGER NOT NULL DEFAULT 0, mtime INTEGER NOT NULL DEFAULT 0,"
    "    kind INTEGER NOT NULL DEFAULT 0, gen INTEGER NOT NULL,"
    "    text_state INTEGER NOT NULL DEFAULT 0, UNIQUE(dir, name)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_files_dir_name ON files(dir, name);"
    "CREATE INDEX IF NOT EXISTS idx_files_gen ON files(gen);"
    "CREATE INDEX IF NOT EXISTS idx_files_mtime ON files(mtime DESC);"
    "CREATE INDEX IF NOT EXISTS idx_files_name_nocase ON files(name COLLATE NOCASE);"
    "CREATE INDEX IF NOT EXISTS idx_files_text_state ON files(text_state) WHERE text_state IN (0, 3);"
    "CREATE VIRTUAL TABLE IF NOT EXISTS names_fts USING fts5("
    "    name, content='files', content_rowid='id', tokenize='trigram'"
    ");"
    "CREATE TRIGGER IF NOT EXISTS files_ai AFTER INSERT ON files BEGIN "
    "    INSERT INTO names_fts(rowid, name) VALUES (new.id, new.name); END;"
    "CREATE TRIGGER IF NOT EXISTS files_ad AFTER DELETE ON files BEGIN "
    "    INSERT INTO names_fts(names_fts, rowid, name) VALUES ('delete', old.id, old.name); END;"
    "CREATE TRIGGER IF NOT EXISTS files_au AFTER UPDATE OF name ON files "
    "WHEN old.name IS NOT new.name BEGIN "
    "    INSERT INTO names_fts(names_fts, rowid, name) VALUES ('delete', old.id, old.name);"
    "    INSERT INTO names_fts(rowid, name) VALUES (new.id, new.name); END;"
    "CREATE VIRTUAL TABLE IF NOT EXISTS docs_fts USING fts5("
    "    body, content='', contentless_delete=1, tokenize='trigram'"
    ");"
    "CREATE VIRTUAL TABLE IF NOT EXISTS docs_uni USING fts5(body, tokenize='unicode61');"
    "INSERT OR IGNORE INTO meta(key, value) VALUES ('generation', '0');";

int search_index_open(const char *db_path, struct search_index **out)
{
    if (!db_path || !db_path[0] || !out) return SEARCH_ERR_INVAL;
    *out = NULL;
    if (sqlite3_libversion_number() < 3043000) return SEARCH_ERR_SQLITE;

    struct search_index *idx = calloc(1, sizeof *idx);
    if (!idx) return SEARCH_ERR;
    idx->path_cache_epoch = 1;

    int err = SEARCH_ERR_SQLITE;
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
    if (sqlite3_open_v2(db_path, &idx->db, flags, NULL) != SQLITE_OK) goto fail;
    sqlite3_busy_timeout(idx->db, 2000);

    int64_t pages = run_sql(idx, "PRAGMA page_count;", 0), user_ver = run_sql(idx, "PRAGMA user_version;", 0);
    if (pages < 0 || user_ver < 0) goto fail;
    /* auto_vacuum=INCREMENTAL MUST be set before the first table is created. */
    if (pages == 0 && exec_sql(idx, "PRAGMA auto_vacuum=INCREMENTAL;") != SEARCH_OK) goto fail;
    if (exec_sql(idx, "PRAGMA journal_mode=WAL;PRAGMA synchronous=NORMAL;"
                      "PRAGMA temp_store=MEMORY;PRAGMA cache_size=-4000;") != SEARCH_OK) goto fail;

    if (user_ver == 0) {
        int64_t tables = pages > 0 ? run_sql(idx, "SELECT count(*) FROM sqlite_master WHERE type='table';", 0) : 0;
        if (tables < 0) goto fail;
        if (tables > 0) {
            err = SEARCH_ERR_SCHEMA;
            goto fail;
        }
        char ver_sql[64];
        snprintf(ver_sql, sizeof ver_sql, "PRAGMA user_version=%d;COMMIT;", SEARCH_SCHEMA_VERSION);
        if (exec_sql(idx, k_schema_sql) != SEARCH_OK || exec_sql(idx, ver_sql) != SEARCH_OK) {
            (void)sqlite3_exec(idx->db, "ROLLBACK;", NULL, NULL, NULL);
            goto fail;
        }
    } else if (user_ver != SEARCH_SCHEMA_VERSION) {
        err = SEARCH_ERR_SCHEMA;
        goto fail;
    }

    for (int i = 0; i < ST_COUNT; i++) {
        if (prepare_stmt(idx, k_stmt_sql[i], &idx->st[i]) != SEARCH_OK) goto fail;
    }
    idx->current_gen = stmt_run(idx, idx->st[ST_GEN_GET], 1, "load generation");
    if (idx->current_gen < 0) goto fail;
    *out = idx;
    return SEARCH_OK;

fail:
    search_index_close(idx);
    return err;
}

void search_index_close(struct search_index *idx)
{
    if (!idx) return;
    if (idx->in_tx && idx->db) (void)exec_sql(idx, "ROLLBACK;");
    for (int i = 0; i < ST_COUNT; i++) sqlite3_finalize(idx->st[i]);
    if (idx->db) sqlite3_close(idx->db);
    free(idx);
}

/* BEGIN (begin = 1), COMMIT or ROLLBACK the batch transaction; a no-op when
 * it is already in that state. A rollback always ends it. */
static int tx_exec(struct search_index *idx, int begin, const char *sql)
{
    if (!idx || !idx->db) return SEARCH_ERR_INVAL;
    if (idx->in_tx == begin) return SEARCH_OK;
    int rc = exec_sql(idx, sql);
    if (rc == SEARCH_OK || sql[0] == 'R') idx->in_tx = begin;
    if (sql[0] == 'R') invalidate_path_cache(idx);
    return rc;
}

int search_index_begin(struct search_index *idx) { return tx_exec(idx, 1, "BEGIN IMMEDIATE;"); }
int search_index_commit(struct search_index *idx) { return tx_exec(idx, 0, "COMMIT;"); }
int search_index_rollback(struct search_index *idx) { return tx_exec(idx, 0, "ROLLBACK;"); }

int search_index_in_tx(const struct search_index *idx)
{
    return idx ? idx->in_tx : 0;
}

static int tx_begin(struct search_index *idx, int *own_tx)
{
    *own_tx = !idx->in_tx;
    return (*own_tx && search_index_begin(idx) != SEARCH_OK) ? SEARCH_ERR_SQLITE : SEARCH_OK;
}

static int tx_end(struct search_index *idx, int own_tx, int rc)
{
    if (!own_tx) return rc;
    if (rc == SEARCH_OK && search_index_commit(idx) != SEARCH_OK) rc = SEARCH_ERR_SQLITE;
    if (rc != SEARCH_OK) (void)search_index_rollback(idx);
    return rc;
}

/* Rows to delete, ?1 bound to one value: files matching files_where (with
 * their docs_fts and docs_uni rows) and dirs matching dirs_where (NULL:
 * none), each statement prefixed by cte. */
struct purge_spec {
    const char *cte, *files_where, *dirs_where;
};

#define SUBTREE(seed) "WITH RECURSIVE sub(id) AS (" seed " UNION ALL SELECT d.id FROM dirs d JOIN sub s ON d.parent = s.id) "
#define SUBTREE_ROWS(seed) { SUBTREE(seed), "dir IN (SELECT id FROM sub)", "id IN (SELECT id FROM sub)" }

/* Every spec in one transaction; counts[0..3] (may be NULL) add the rows
 * deleted from docs_fts, docs_uni, files and dirs. */
static int purge(struct search_index *idx, const struct purge_spec *p, size_t n, int64_t val, int64_t *counts)
{
    static const char *const tmpl[] = {
        "%sDELETE FROM docs_fts WHERE rowid IN (SELECT id FROM files WHERE %s);",
        "%sDELETE FROM docs_uni WHERE rowid IN (SELECT id FROM files WHERE %s);",
        "%sDELETE FROM files WHERE %s;",
        "%sDELETE FROM dirs WHERE %s;",
    };
    int own_tx = 0, dirs = 0;
    int rc = tx_begin(idx, &own_tx);
    for (size_t k = 0; k < n; k++) {
        for (int i = 0; rc == SEARCH_OK && i < 4; i++) {
            const char *where = i < 3 ? p[k].files_where : p[k].dirs_where;
            if (!where) continue;
            char sql[512];
            snprintf(sql, sizeof sql, tmpl[i], p[k].cte, where);
            int64_t changed = run_sql(idx, sql, val);
            if (changed < 0) rc = SEARCH_ERR_SQLITE;
            else if (counts) counts[i] += changed;
            dirs |= i == 3;
        }
    }
    rc = tx_end(idx, own_tx, rc);
    if (rc == SEARCH_OK && dirs) invalidate_path_cache(idx);
    return rc;
}

static int64_t find_by_parent_name(struct search_index *idx, enum stmt_id sid, int64_t parent_id,
                                   const char *name, int64_t *col1_out, const char *tag)
{
    sqlite3_stmt *st = stmt_bind(idx, sid, "qs", parent_id, name);
    int rc = sqlite3_step(st);
    int64_t id = rc == SQLITE_ROW ? sqlite3_column_int64(st, 0) : SEARCH_ERR_NOTFOUND;
    if (rc == SQLITE_ROW && col1_out) *col1_out = sqlite3_column_int64(st, 1);
    sqlite3_reset(st);
    if (rc == SQLITE_ROW || rc == SQLITE_DONE) return id;
    set_sql_err(idx, tag);
    return SEARCH_ERR_SQLITE;
}

int search_index_counts(struct search_index *idx, int64_t *files_out, int64_t *docs_out)
{
    if (!idx || !idx->db) return SEARCH_ERR_INVAL;
    int64_t *outs[2] = { files_out, docs_out };
    for (int i = 0; i < 2; i++) {
        if (!outs[i]) continue;
        int64_t v = stmt_run(idx, stmt_bind(idx, i ? ST_COUNT_DOCS : ST_COUNT_FILES, ""), 1, "count");
        if (v < 0) return SEARCH_ERR_SQLITE;
        *outs[i] = v;
    }
    return SEARCH_OK;
}

int64_t search_index_current_gen(const struct search_index *idx)
{
    return idx ? idx->current_gen : 0;
}

int64_t search_index_next_gen(struct search_index *idx)
{
    if (!idx || !idx->db) return SEARCH_ERR_INVAL;
    if (stmt_run(idx, stmt_bind(idx, ST_GEN_SET, "q", idx->current_gen + 1), 0, "next_gen") != SEARCH_OK) {
        return SEARCH_ERR_SQLITE;
    }
    return ++idx->current_gen;
}

static int delete_doc_rows(struct search_index *idx, int64_t file_id)
{
    int rc = SEARCH_OK;
    for (int i = 0; rc == SEARCH_OK && i < 2; i++) {
        rc = (int)stmt_run(idx, stmt_bind(idx, ST_DOC_FTS_DEL + i, "q", file_id), 0, "delete docs");
    }
    return rc;
}

int64_t search_index_upsert_dir(struct search_index *idx, int64_t parent_id,
                                const char *name, int64_t mtime, int64_t gen)
{
    if (!idx || !idx->db || parent_id < 0 || !name || !name[0]) return SEARCH_ERR_INVAL;
    return stmt_run(idx, stmt_bind(idx, ST_DIR_UPSERT, "qsqq", parent_id, name, mtime, gen), 1, "upsert_dir");
}

int64_t search_index_find_dir(struct search_index *idx, int64_t parent_id,
                              const char *name, int64_t *mtime_out)
{
    if (!idx || !idx->db || parent_id < 0 || !name || !name[0]) return SEARCH_ERR_INVAL;
    return find_by_parent_name(idx, ST_DIR_FIND, parent_id, name, mtime_out, "find_dir");
}

int64_t search_index_find_file(struct search_index *idx, int64_t dir_id, const char *name)
{
    if (!idx || !idx->db || dir_id <= 0 || !name || !name[0]) return SEARCH_ERR_INVAL;
    return find_by_parent_name(idx, ST_FILE_FIND, dir_id, name, NULL, "find_file");
}

/* Move or rename a directory or file with one UPDATE, replacing an entry of
 * the same name at the target; a directory never into itself or below. */
static int move_entry(struct search_index *idx, int is_dir, int64_t id, int64_t new_parent, const char *new_name)
{
    if (!idx || !idx->db || id <= 0 || new_parent < !is_dir || !new_name || !new_name[0]) return SEARCH_ERR_INVAL;
    int64_t under = is_dir ? stmt_run(idx, stmt_bind(idx, ST_DIR_UNDER, "qq", new_parent, id), 1, "move_dir") : 0;
    if (under != 0) return under > 0 ? SEARCH_ERR_INVAL : (int)under;
    int64_t existing = is_dir ? search_index_find_dir(idx, new_parent, new_name, NULL)
                              : search_index_find_file(idx, new_parent, new_name);
    if (existing > 0 && existing != id) {
        int rc = is_dir ? search_index_delete_subtree(idx, existing) : search_index_delete_file(idx, existing);
        if (rc != SEARCH_OK) return rc;
    } else if (existing < 0 && existing != SEARCH_ERR_NOTFOUND) {
        return (int)existing;
    }
    int rc = (int)stmt_run(idx, stmt_bind(idx, is_dir ? ST_DIR_MOVE : ST_FILE_MOVE, "qqs", id, new_parent, new_name),
                           0, "move");
    if (rc == SEARCH_OK && sqlite3_changes(idx->db) == 0) rc = SEARCH_ERR_NOTFOUND;
    if (is_dir && rc != SEARCH_ERR_SQLITE) invalidate_path_cache(idx);
    return rc;
}

int search_index_move_dir(struct search_index *idx, int64_t dir_id, int64_t new_parent_id, const char *new_name)
{
    return move_entry(idx, 1, dir_id, new_parent_id, new_name);
}

int search_index_move_file(struct search_index *idx, int64_t file_id, int64_t new_dir_id, const char *new_name)
{
    return move_entry(idx, 0, file_id, new_dir_id, new_name);
}

int search_index_delete_subtree(struct search_index *idx, int64_t dir_id)
{
    static const struct purge_spec subtree = SUBTREE_ROWS("SELECT ?1");
    if (!idx || !idx->db || dir_id <= 0) return SEARCH_ERR_INVAL;
    return purge(idx, &subtree, 1, dir_id, NULL);
}

int search_index_mark_dir_children_stale(struct search_index *idx, int64_t dir_id)
{
    if (!idx || !idx->db || dir_id <= 0) return SEARCH_ERR_INVAL;
    if (run_sql(idx, "UPDATE files SET gen=-1 WHERE dir=?1;", dir_id) < 0 ||
        run_sql(idx, "UPDATE dirs SET gen=-1 WHERE parent=?1;", dir_id) < 0) {
        return SEARCH_ERR_SQLITE;
    }
    return SEARCH_OK;
}

int search_index_prune_dir_stale(struct search_index *idx, int64_t dir_id)
{
    static const struct purge_spec stale[] = {
        { "", "dir=?1 AND gen=-1", NULL },
        SUBTREE_ROWS("SELECT id FROM dirs WHERE parent=?1 AND gen=-1"),
    };
    if (!idx || !idx->db || dir_id <= 0) return SEARCH_ERR_INVAL;
    return purge(idx, stale, 2, dir_id, NULL);
}

int search_index_sweep_gen(struct search_index *idx, int64_t min_gen,
                           int64_t *deleted_files, int64_t *deleted_dirs)
{
    static const struct purge_spec old = { "", "gen < ?1", "gen < ?1" };
    int64_t counts[4] = { 0 };
    if (deleted_files) *deleted_files = 0;
    if (deleted_dirs) *deleted_dirs = 0;
    if (!idx || !idx->db || min_gen <= 0) return SEARCH_ERR_INVAL;
    int rc = purge(idx, &old, 1, min_gen, counts);
    if (rc == SEARCH_OK && deleted_files) *deleted_files = counts[2];
    if (rc == SEARCH_OK && deleted_dirs) *deleted_dirs = counts[3];
    return rc;
}

int search_index_delete_file(struct search_index *idx, int64_t file_id)
{
    static const struct purge_spec one = { "", "id=?1", NULL };
    if (!idx || !idx->db || file_id <= 0) return SEARCH_ERR_INVAL;
    return purge(idx, &one, 1, file_id, NULL);
}

int search_index_dir_path(struct search_index *idx, int64_t dir_id, char *out, size_t out_size)
{
    if (!idx || !idx->db || dir_id <= 0 || !out || out_size < 2) return SEARCH_ERR_INVAL;

    size_t slot = (size_t)(((uint64_t)dir_id * 11400714819323198485ULL) >> 54) & (PATH_CACHE_SLOTS - 1);
    struct path_cache_entry *ce = &idx->path_cache[slot];
    if (ce->stamp != idx->path_cache_epoch || ce->dir_id != dir_id) {
        /* Assemble right to left: leaf name first, then each parent's. */
        char buf[SEARCH_PATH_MAX];
        size_t pos = sizeof buf - 1;
        buf[pos] = '\0';
        int depth = 0;
        for (int64_t cur = dir_id; cur > 0; depth++) {
            sqlite3_stmt *st = stmt_bind(idx, ST_DIR_PARENT, "q", cur);
            int rc = sqlite3_step(st);
            int64_t parent = rc == SQLITE_ROW ? sqlite3_column_int64(st, 0) : 0;
            const char *name = rc == SQLITE_ROW ? (const char *)sqlite3_column_text(st, 1) : NULL;
            size_t len = name ? strlen(name) : 0;
            int slash = depth > 0 && len > 0 && name[len - 1] != '/';
            int fits = name && depth < 256 && parent != cur && len + (size_t)slash <= pos;
            if (fits) {
                if (slash) buf[--pos] = '/';
                pos -= len;
                memcpy(buf + pos, name, len);
            }
            sqlite3_reset(st);
            if (rc != SQLITE_ROW) return rc == SQLITE_DONE ? SEARCH_ERR_NOTFOUND : SEARCH_ERR_SQLITE;
            if (!fits) return SEARCH_ERR;
            cur = parent;
        }
        ce->dir_id = dir_id;
        ce->stamp = idx->path_cache_epoch;
        memcpy(ce->path, buf + pos, sizeof buf - pos);
    }
    size_t len = strlen(ce->path);
    if (len + 1 > out_size) return SEARCH_ERR;
    memcpy(out, ce->path, len + 1);
    return SEARCH_OK;
}

int64_t search_index_upsert_file(struct search_index *idx, int64_t dir_id,
                                 const char *name, int64_t size, int64_t mtime,
                                 int kind, int64_t gen, int initial_text_state)
{
    if (!idx || !idx->db || dir_id <= 0 || !name || !name[0]) return SEARCH_ERR_INVAL;

    sqlite3_stmt *st = stmt_bind(idx, ST_FILE_FIND, "qs", dir_id, name);
    int rc = sqlite3_step(st);
    if (rc != SQLITE_ROW) {
        sqlite3_reset(st);
        if (rc != SQLITE_DONE) {
            set_sql_err(idx, "find_file");
            return SEARCH_ERR_SQLITE;
        }
        return stmt_run(idx, stmt_bind(idx, ST_FILE_INSERT, "qsqqiqi", dir_id, name, size, mtime, kind, gen,
                                       initial_text_state), 1, "insert_file");
    }
    int64_t id = sqlite3_column_int64(st, 0);
    int changed = sqlite3_column_int64(st, 1) != size || sqlite3_column_int64(st, 2) != mtime;
    int state = sqlite3_column_int(st, 3);
    sqlite3_reset(st);
    if (changed && (state == SEARCH_TEXT_INDEXED || state == SEARCH_TEXT_STALE)) {
        state = initial_text_state == SEARCH_TEXT_SKIPPED ? SEARCH_TEXT_SKIPPED : SEARCH_TEXT_STALE;
        if (state == SEARCH_TEXT_SKIPPED && delete_doc_rows(idx, id) != SEARCH_OK) return SEARCH_ERR_SQLITE;
    } else if (changed) {
        state = initial_text_state;
    }
    if (stmt_run(idx, stmt_bind(idx, ST_FILE_UPDATE, "qqqiqi", id, size, mtime, kind, gen, state), 0,
                 "update_file") != SEARCH_OK) {
        return SEARCH_ERR_SQLITE;
    }
    return id;
}

/* files.text_state of file_id, first (a vanished file cannot leave orphan
 * FTS rows: SEARCH_ERR_NOTFOUND), then its docs_fts and docs_uni rows gone. */
static int set_text_state(struct search_index *idx, int64_t file_id, int state)
{
    int rc = (int)stmt_run(idx, stmt_bind(idx, ST_FILE_TEXT_STATE, "qi", file_id, state), 0, "text state");
    if (rc == SEARCH_OK && sqlite3_changes(idx->db) == 0) return SEARCH_ERR_NOTFOUND;
    return rc == SEARCH_OK ? delete_doc_rows(idx, file_id) : rc;
}

int search_index_set_text(struct search_index *idx, int64_t file_id,
                          const char *text, size_t text_len)
{
    if (!idx || !idx->db || file_id <= 0 || (!text && text_len > 0) || text_len > (size_t)INT_MAX) {
        return SEARCH_ERR_INVAL;
    }
    int own_tx = 0;
    if (tx_begin(idx, &own_tx) != SEARCH_OK) return SEARCH_ERR_SQLITE;
    int rc = set_text_state(idx, file_id, SEARCH_TEXT_INDEXED);
    for (int i = 0; rc == SEARCH_OK && i < 2; i++) {
        rc = (int)stmt_run(idx, stmt_bind(idx, ST_DOC_FTS_INS + i, "qn", file_id, text ? text : "", (int)text_len),
                           0, "insert docs");
    }
    return tx_end(idx, own_tx, rc);
}

int search_index_clear_text(struct search_index *idx, int64_t file_id, int new_text_state)
{
    if (!idx || !idx->db || file_id <= 0) return SEARCH_ERR_INVAL;
    int own_tx = 0;
    if (tx_begin(idx, &own_tx) != SEARCH_OK) return SEARCH_ERR_SQLITE;
    int rc = set_text_state(idx, file_id, new_text_state);
    return tx_end(idx, own_tx, rc == SEARCH_ERR_NOTFOUND ? SEARCH_OK : rc);
}

int search_join_path(const char *dir_path, const char *name, char *out, size_t out_size)
{
    size_t dlen = strlen(dir_path);
    int n = snprintf(out, out_size, "%s%s%s", dir_path, dlen && dir_path[dlen - 1] != '/' ? "/" : "", name);
    return n >= 0 && (size_t)n < out_size ? 0 : -1;
}

/* The full path of a row's (dir_id, name) into out: 0, or -1. */
static int row_path(struct search_index *idx, int64_t dir_id, const char *name, char *out, size_t size)
{
    char dpath[SEARCH_PATH_MAX];
    return name && name[0] && search_index_dir_path(idx, dir_id, dpath, sizeof dpath) == SEARCH_OK &&
           search_join_path(dpath, name, out, size) == 0 ? 0 : -1;
}

int search_index_next_pending_docs(struct search_index *idx, struct search_pending_doc *out,
                                   size_t cap, size_t *count_out)
{
    if (!idx || !idx->db || (!out && cap > 0) || !count_out) return SEARCH_ERR_INVAL;
    *count_out = 0;
    if (cap == 0) return SEARCH_OK;

    sqlite3_stmt *st = stmt_bind(idx, ST_PENDING_DOCS, "q", (int64_t)cap);
    size_t n = 0;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW && n < cap) {
        if (row_path(idx, sqlite3_column_int64(st, 1), (const char *)sqlite3_column_text(st, 2),
                     out[n].path, sizeof out[n].path) != 0) {
            continue;
        }
        out[n].file_id = sqlite3_column_int64(st, 0);
        out[n].size = sqlite3_column_int64(st, 3);
        out[n].mtime = sqlite3_column_int64(st, 4);
        n++;
    }
    sqlite3_reset(st);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        set_sql_err(idx, "next_pending_docs");
        return SEARCH_ERR_SQLITE;
    }
    *count_out = n;
    return SEARCH_OK;
}

/* --- Query normalization, escaping, and snippet helpers --- */

static size_t utf8_codepoint_count(const char *s, size_t len)
{
    size_t count = 0;
    for (size_t i = 0; i < len; i++) count += ((unsigned char)s[i] & 0xC0u) != 0x80u;
    return count;
}

/* raw without surrounding white space into out; 0 when empty, too long or
 * with a CR or LF. */
static size_t normalize_query(const char *raw, char *out, size_t out_size)
{
    size_t len = strnlen(raw, SEARCH_QUERY_MAX + 1);
    if (len > SEARCH_QUERY_MAX || strpbrk(raw, "\r\n")) return 0;
    size_t start = 0, end = len;
    while (start < len && isspace((unsigned char)raw[start])) start++;
    while (end > start && isspace((unsigned char)raw[end - 1])) end--;
    size_t n = end - start;
    if (n == 0 || n >= out_size) return 0;
    memcpy(out, raw + start, n);
    out[n] = '\0';
    return n;
}

/* Append a double-quoted FTS5 literal with embedded quotes doubled (or
 * dropped) and an optional suffix; -1 when out is full. */
static int append_quoted_term(char *out, size_t out_size, size_t *w, const char *src, size_t len,
                              int keep_quotes, const char *suffix)
{
    size_t need = 4 + strlen(suffix); /* ' ', two quotes, NUL */
    for (size_t k = 0; k < len; k++) need += src[k] == '"' ? (keep_quotes ? 2 : 0) : 1;
    if (*w + need > out_size) return -1;
    if (*w > 0) out[(*w)++] = ' ';
    out[(*w)++] = '"';
    for (size_t k = 0; k < len; k++) {
        if (src[k] == '"' && !keep_quotes) continue;
        out[(*w)++] = src[k];
        if (src[k] == '"') out[(*w)++] = '"';
    }
    *w += (size_t)sprintf(out + *w, "\"%s", suffix);
    return 0;
}

/* Build an FTS5 trigram MATCH expression safely.
 * If every whitespace-separated term has >= 3 UTF-8 codepoints, emit each term
 * as a separate double-quoted literal ("term1" "term2"); otherwise one phrase. */
static int escape_fts5_trigram(const char *q, size_t qlen, char *out, size_t out_size)
{
    size_t w = 0, terms = 0;
    for (size_t i = 0; i < qlen;) {
        while (i < qlen && isspace((unsigned char)q[i])) i++;
        size_t start = i;
        while (i < qlen && !isspace((unsigned char)q[i])) i++;
        if (i == start) continue;
        if (utf8_codepoint_count(q + start, i - start) < 3) {
            terms = 0;
            break;
        }
        if (append_quoted_term(out, out_size, &w, q + start, i - start, 1, "") < 0) return -1;
        terms++;
    }
    if (terms < 2) {
        w = 0;
        if (append_quoted_term(out, out_size, &w, q, qlen, 1, "") < 0) return -1;
    }
    out[w] = '\0';
    return 0;
}

/* Each run of letters, digits or non-ASCII bytes as an FTS5 prefix ("t"*). */
static int escape_fts5_uni_prefix(const char *q, size_t qlen, char *out, size_t out_size)
{
    size_t w = 0;
    for (size_t i = 0; i < qlen;) {
        while (i < qlen && (unsigned char)q[i] < 0x80u && !isalnum((unsigned char)q[i])) i++;
        size_t start = i;
        while (i < qlen && ((unsigned char)q[i] >= 0x80u || isalnum((unsigned char)q[i]))) i++;
        if (i > start && append_quoted_term(out, out_size, &w, q + start, i - start, 0, "*") < 0) return -1;
    }
    if (w == 0) return -1;
    out[w] = '\0';
    return 0;
}

static int escape_like_contains(const char *q, size_t qlen, char *out, size_t out_size)
{
    size_t w = 0;
    out[w++] = '%';
    for (size_t i = 0; i < qlen; i++) {
        if (w + 3 >= out_size) return -1;
        if (q[i] == '%' || q[i] == '_' || q[i] == '\\') out[w++] = '\\';
        out[w++] = q[i];
    }
    out[w++] = '%';
    out[w] = '\0';
    return 0;
}

/* NOCASE range [low, high) of names starting with q (ASCII lowered). */
static int make_nocase_prefix_bounds(const char *q, size_t qlen, char *low, char *high, size_t size)
{
    if (qlen + 1 > size) return -1;
    for (size_t i = 0; i <= qlen; i++) low[i] = high[i] = (char)(q[i] >= 'A' && q[i] <= 'Z' ? q[i] + 32 : q[i]);
    for (size_t i = qlen; i > 0; i--) {
        unsigned char c = (unsigned char)high[i - 1];
        if (c < 0xFFu) {
            high[i - 1] = (char)(c + 1 >= 'A' && c + 1 <= 'Z' ? '[' : c + 1);
            high[i] = '\0';
            return 0;
        }
    }
    return -1;
}

static void sanitize_snippet(const char *src, char *dst, size_t dst_size)
{
    size_t w = 0;
    int prev_sp = 1;
    for (const unsigned char *p = (const unsigned char *)src; *p && w + 1 < dst_size; p++) {
        if (*p < 0x20u || *p == 0x7Fu) {
            if (!prev_sp) dst[w++] = ' ';
            prev_sp = 1;
        } else {
            dst[w++] = (char)*p;
            prev_sp = (*p == ' ');
        }
    }
    while (w > 0 && dst[w - 1] == ' ') w--;
    /* Do not leave a truncated UTF-8 multibyte sequence at the end. */
    size_t back = w;
    while (back > 0 && ((unsigned char)dst[back - 1] & 0xC0u) == 0x80u) back--;
    if (back > 0 && ((unsigned char)dst[back - 1] & 0x80u)) {
        unsigned char lead = (unsigned char)dst[back - 1];
        size_t expect = (lead & 0xE0u) == 0xC0u ? 2 : (lead & 0xF0u) == 0xE0u ? 3 : (lead & 0xF8u) == 0xF0u ? 4 : 1;
        if (w - (back - 1) < expect) w = back - 1;
    }
    dst[w] = '\0';
}

/* About 40 bytes of body before the first match of the query (or of its
 * first word), else the start of body. */
static void build_window_snippet(const char *body, const char *query, char *out, size_t out_size)
{
    const char *hit = str_find_ci(body, query);
    size_t tlen = strcspn(query, " \t\n\v\f\r");
    if (!hit && tlen > 0 && query[tlen]) {
        char first[SEARCH_QUERY_MAX + 1];
        snprintf(first, sizeof first, "%.*s", (int)tlen, query);
        hit = str_find_ci(body, first);
    }
    size_t start = hit && hit - body > 40 ? (size_t)(hit - body) - 40 : 0;
    while (start > 0 && ((unsigned char)body[start] & 0xC0u) == 0x80u) start++;
    char raw[SEARCH_SNIPPET_MAX + 16];
    snprintf(raw, sizeof raw, "%s%s", start ? "..." : "", body + start);
    sanitize_snippet(raw, out, out_size);
}

static double score_name_match(const char *name, const char *query, size_t qlen, double base_rank)
{
    double score = 100.0 - base_rank;
    size_t nlen = strlen(name);
    const char *hit = str_find_ci(name, query);
    if (hit == name) score += nlen == qlen ? 200.0 : 100.0;
    else if (hit && strchr("-_. ", hit[-1])) score += 40.0;
    return score - (double)nlen * 0.1;
}

static int cmp_hits_desc(const void *a, const void *b)
{
    const struct search_hit *ha = a, *hb = b;
    if (ha->score != hb->score) return ha->score > hb->score ? -1 : 1;
    if (ha->mtime != hb->mtime) return ha->mtime > hb->mtime ? -1 : 1;
    return strcmp(ha->name, hb->name);
}

/* How a query statement's rows become hits: its layer, the name rank (col 6,
 * or a constant for statements without one), and the snippet column 7
 * (a body to window around the query, or the snippet itself). */
enum hit_mode { NAMES_FTS, NAMES_PREFIX, NAMES_LIKE, DOCS_FTS, DOCS_UNI };

static int collect_hits(struct search_index *idx, sqlite3_stmt *st, enum hit_mode mode,
                        const char *norm, size_t qlen, size_t limit, struct search_hit *out, size_t *n_io)
{
    size_t n = *n_io;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW && n < limit) {
        struct search_hit *h = &out[n];
        h->file_id = sqlite3_column_int64(st, 0);
        int dup = 0;
        for (size_t i = 0; mode == NAMES_LIKE && i < n && !dup; i++) dup = out[i].file_id == h->file_id;
        const char *name = (const char *)sqlite3_column_text(st, 2);
        h->dir_id = sqlite3_column_int64(st, 1);
        if (dup || !name || row_path(idx, h->dir_id, name, h->path, sizeof h->path) != 0) continue;
        h->size = sqlite3_column_int64(st, 3);
        h->mtime = sqlite3_column_int64(st, 4);
        h->kind = sqlite3_column_int(st, 5);
        h->layer = mode >= DOCS_FTS ? 2 : 1;
        snprintf(h->name, sizeof h->name, "%s", name);
        const char *col7 = mode >= DOCS_FTS ? (const char *)sqlite3_column_text(st, 7) : NULL;
        char snip[SEARCH_SNIPPET_MAX] = "";
        if (mode == DOCS_FTS && col7 && col7[0]) build_window_snippet(col7, norm, snip, sizeof snip);
        sanitize_snippet(mode == DOCS_UNI && col7 ? col7 : snip, h->snippet, sizeof h->snippet);
        h->score = mode >= DOCS_FTS ? -sqlite3_column_double(st, 6)
                 : score_name_match(name, norm, qlen, mode == NAMES_FTS ? sqlite3_column_double(st, 6)
                                                         : mode == NAMES_LIKE ? 5.0 : 0.0);
        n++;
    }
    sqlite3_reset(st);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        set_sql_err(idx, "query");
        return SEARCH_ERR_SQLITE;
    }
    *n_io = n;
    return SEARCH_OK;
}

static int query_layer(struct search_index *idx, int layer, const char *query,
                       size_t limit, struct search_hit *out, size_t *count_out)
{
    if (!idx || !idx->db || !query || !out || !count_out) return SEARCH_ERR_INVAL;
    *count_out = 0;

    char norm[SEARCH_QUERY_MAX + 1], match[SEARCH_QUERY_MAX * 2 + 16], high[SEARCH_QUERY_MAX + 2];
    size_t qlen = normalize_query(query, norm, sizeof norm), n = 0;
    if (qlen == 0) return SEARCH_OK;
    if (limit == 0 || limit > SEARCH_MAX_RESULTS) limit = SEARCH_MAX_RESULTS;
    int64_t lim = (int64_t)limit;
    int rc = SEARCH_OK;

    if (utf8_codepoint_count(norm, qlen) >= 3) {
        if (escape_fts5_trigram(norm, qlen, match, sizeof match) != 0) return SEARCH_ERR_INVAL;
        rc = collect_hits(idx, stmt_bind(idx, layer == 1 ? ST_QUERY_NAMES_FTS : ST_QUERY_DOCS_FTS, "sq", match, lim),
                          layer == 1 ? NAMES_FTS : DOCS_FTS, norm, qlen, limit, out, &n);
    } else if (layer == 1) {
        if (make_nocase_prefix_bounds(norm, qlen, match, high, sizeof high) == 0) {
            rc = collect_hits(idx, stmt_bind(idx, ST_QUERY_NAMES_PREFIX, "ssq", match, high, lim),
                              NAMES_PREFIX, norm, qlen, limit, out, &n);
        }
        if (rc == SEARCH_OK && n < limit) {
            if (escape_like_contains(norm, qlen, match, sizeof match) != 0) return SEARCH_ERR_INVAL;
            rc = collect_hits(idx, stmt_bind(idx, ST_QUERY_NAMES_LIKE, "sqq", match, lim, (int64_t)SHORT_LIKE_SCAN),
                              NAMES_LIKE, norm, qlen, limit, out, &n);
        }
    } else {
        if (escape_fts5_uni_prefix(norm, qlen, match, sizeof match) != 0) return SEARCH_OK;
        rc = collect_hits(idx, stmt_bind(idx, ST_QUERY_DOCS_UNI, "sq", match, lim), DOCS_UNI, norm, qlen, limit, out, &n);
    }
    if (rc != SEARCH_OK) return rc;
    if (layer == 1 && n > 1) qsort(out, n, sizeof out[0], cmp_hits_desc);
    *count_out = n;
    return SEARCH_OK;
}

int search_index_query_names(struct search_index *idx, const char *query,
                             size_t limit, struct search_hit *out, size_t *count_out)
{
    return query_layer(idx, 1, query, limit, out, count_out);
}

int search_index_query_content(struct search_index *idx, const char *query,
                               size_t limit, struct search_hit *out, size_t *count_out)
{
    return query_layer(idx, 2, query, limit, out, count_out);
}

size_t search_index_filter_ghosts(struct search_hit *hits, size_t *count, size_t top_n,
                                  int64_t *gone_ids, size_t gone_cap, size_t *gone_count)
{
    if (gone_count) *gone_count = 0;
    if (!hits || !count || *count == 0) return 0;

    size_t total = *count, w = 0, recorded = 0;
    size_t check_limit = (top_n == 0 || top_n > total) ? total : top_n;
    for (size_t i = 0; i < total; i++) {
        if (i < check_limit && faccessat(AT_FDCWD, hits[i].path, F_OK, 0) != 0 &&
            (errno == ENOENT || errno == ENOTDIR)) {
            if (gone_ids && recorded < gone_cap) gone_ids[recorded++] = hits[i].file_id;
            continue;
        }
        if (w != i) hits[w] = hits[i];
        w++;
    }
    *count = w;
    if (gone_count) *gone_count = recorded;
    return total - w;
}

int search_index_incremental_vacuum(struct search_index *idx, int pages)
{
    if (!idx || !idx->db || pages < 0) return SEARCH_ERR_INVAL;
    if (idx->in_tx) return SEARCH_ERR;
    char sql[64];
    snprintf(sql, sizeof sql, pages ? "PRAGMA incremental_vacuum(%d);" : "PRAGMA incremental_vacuum;", pages);
    return exec_sql(idx, sql);
}
