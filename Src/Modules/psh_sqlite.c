/* SPDX-License-Identifier: Apache-2.0 */
/*
 * psh/sqlite — Lazy-dlopen embedded SQLite3 (+ FTS5) module for psh.
 *
 * Strictly zero link-time dependency on libsqlite3 (0 bytes mapped until
 * `psh_sqlite_open` is actually called; dynamically loads libsqlite3.so.0).
 *
 * Builtins:
 *   psh_sqlite_open [-r] [-w] [-t busy_ms] <path>   -> REPLY=<handle>
 *   psh_sqlite_close <handle>
 *   psh_sqlite_exec <handle> <sql> [params...]      -> PSH_SQLITE_CHANGES, PSH_SQLITE_ROWID
 *   psh_sqlite_query [-d delim] [-c cols_var] [-j] [-m max] <handle> <sql> [params...]
 *                                                   -> reply=(rows...), REPLY=<first>, PSH_SQLITE_ROWS
 */

#include "psh_sqlite.mdh"
#include "psh_sqlite.pro"

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SQLITE_OK             0
#define SQLITE_ROW            100
#define SQLITE_DONE           101
#define SQLITE_INTEGER        1
#define SQLITE_FLOAT          2
#define SQLITE_TEXT           3
#define SQLITE_BLOB           4
#define SQLITE_NULL           5
#define SQLITE_OPEN_READONLY  0x00000001
#define SQLITE_OPEN_READWRITE 0x00000002
#define SQLITE_OPEN_CREATE    0x00000004
#define SQLITE_TRANSIENT_PTR  ((void (*)(void *))-1)

typedef struct sqlite3 sqlite3_t;
typedef struct sqlite3_stmt sqlite3_stmt_t;

typedef int          (*fn_sqlite3_open_v2)(const char *, sqlite3_t **, int, const char *);
typedef int          (*fn_sqlite3_close_v2)(sqlite3_t *);
typedef int          (*fn_sqlite3_busy_timeout)(sqlite3_t *, int);
typedef const char  *(*fn_sqlite3_errmsg)(sqlite3_t *);
typedef int          (*fn_sqlite3_changes)(sqlite3_t *);
typedef int64_t      (*fn_sqlite3_last_insert_rowid)(sqlite3_t *);
typedef int          (*fn_sqlite3_prepare_v2)(sqlite3_t *, const char *, int, sqlite3_stmt_t **, const char **);
typedef int          (*fn_sqlite3_step)(sqlite3_stmt_t *);
typedef int          (*fn_sqlite3_finalize)(sqlite3_stmt_t *);
typedef int          (*fn_sqlite3_bind_text)(sqlite3_stmt_t *, int, const char *, int, void (*)(void *));
typedef int          (*fn_sqlite3_bind_null)(sqlite3_stmt_t *, int);
typedef int          (*fn_sqlite3_column_count)(sqlite3_stmt_t *);
typedef int          (*fn_sqlite3_column_type)(sqlite3_stmt_t *, int);
typedef const char  *(*fn_sqlite3_column_name)(sqlite3_stmt_t *, int);
typedef const unsigned char *(*fn_sqlite3_column_text)(sqlite3_stmt_t *, int);
typedef int          (*fn_sqlite3_column_bytes)(sqlite3_stmt_t *, int);
typedef const char  *(*fn_sqlite3_libversion)(void);

static struct {
    int attempted;
    int ready;
    void *dl;
    fn_sqlite3_open_v2          open_v2;
    fn_sqlite3_close_v2         close_v2;
    fn_sqlite3_busy_timeout     busy_timeout;
    fn_sqlite3_errmsg           errmsg;
    fn_sqlite3_changes          changes;
    fn_sqlite3_last_insert_rowid last_rowid;
    fn_sqlite3_prepare_v2       prepare_v2;
    fn_sqlite3_step             step;
    fn_sqlite3_finalize         finalize;
    fn_sqlite3_bind_text        bind_text;
    fn_sqlite3_bind_null        bind_null;
    fn_sqlite3_column_count     col_count;
    fn_sqlite3_column_type      col_type;
    fn_sqlite3_column_name      col_name;
    fn_sqlite3_column_text      col_text;
    fn_sqlite3_column_bytes     col_bytes;
    fn_sqlite3_libversion       libversion;
} sq;

static int
sq_ensure_loaded(void)
{
    if (sq.attempted) return sq.ready ? 0 : -1;
    sq.attempted = 1;
    void *h = dlopen("libsqlite3.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!h) h = dlopen("libsqlite3.so", RTLD_LAZY | RTLD_LOCAL);
    if (!h) return -1;
    sq.dl           = h;
    sq.open_v2      = (fn_sqlite3_open_v2)dlsym(h, "sqlite3_open_v2");
    sq.close_v2     = (fn_sqlite3_close_v2)dlsym(h, "sqlite3_close_v2");
    sq.busy_timeout = (fn_sqlite3_busy_timeout)dlsym(h, "sqlite3_busy_timeout");
    sq.errmsg       = (fn_sqlite3_errmsg)dlsym(h, "sqlite3_errmsg");
    sq.changes      = (fn_sqlite3_changes)dlsym(h, "sqlite3_changes");
    sq.last_rowid   = (fn_sqlite3_last_insert_rowid)dlsym(h, "sqlite3_last_insert_rowid");
    sq.prepare_v2   = (fn_sqlite3_prepare_v2)dlsym(h, "sqlite3_prepare_v2");
    sq.step         = (fn_sqlite3_step)dlsym(h, "sqlite3_step");
    sq.finalize     = (fn_sqlite3_finalize)dlsym(h, "sqlite3_finalize");
    sq.bind_text    = (fn_sqlite3_bind_text)dlsym(h, "sqlite3_bind_text");
    sq.bind_null    = (fn_sqlite3_bind_null)dlsym(h, "sqlite3_bind_null");
    sq.col_count    = (fn_sqlite3_column_count)dlsym(h, "sqlite3_column_count");
    sq.col_type     = (fn_sqlite3_column_type)dlsym(h, "sqlite3_column_type");
    sq.col_name     = (fn_sqlite3_column_name)dlsym(h, "sqlite3_column_name");
    sq.col_text     = (fn_sqlite3_column_text)dlsym(h, "sqlite3_column_text");
    sq.col_bytes    = (fn_sqlite3_column_bytes)dlsym(h, "sqlite3_column_bytes");
    sq.libversion   = (fn_sqlite3_libversion)dlsym(h, "sqlite3_libversion");

    if (!sq.open_v2 || !sq.close_v2 || !sq.errmsg || !sq.prepare_v2 ||
        !sq.step || !sq.finalize || !sq.bind_text || !sq.col_count ||
        !sq.col_type || !sq.col_name || !sq.col_text || !sq.col_bytes) {
        dlclose(h);
        sq.dl = NULL;
        return -1;
    }
    sq.ready = 1;
    return 0;
}

#define SQ_MAX_HANDLES 64
typedef struct {
    uint32_t id;
    sqlite3_t *db;
} sq_handle_t;

static sq_handle_t sq_handles[SQ_MAX_HANDLES];
static uint32_t sq_next_id = 1;

static sqlite3_t *
sq_find_db(const char *s, int *out_slot)
{
    uint32_t id = (uint32_t)strtoul(s, NULL, 10);
    if (id == 0) return NULL;
    for (int i = 0; i < SQ_MAX_HANDLES; i++) {
        if (sq_handles[i].db && sq_handles[i].id == id) {
            if (out_slot) *out_slot = i;
            return sq_handles[i].db;
        }
    }
    return NULL;
}

static void
sq_set_err(const char *msg)
{
    setsparam("PSH_SQLITE_ERROR", ztrdup(msg ? msg : ""));
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} sq_sb_t;

static void
sq_sb_put(sq_sb_t *s, const char *p, size_t n)
{
    if (n == 0) return;
    if (s->len + n + 1u > s->cap) {
        size_t nc = s->cap ? s->cap * 2u : 256u;
        while (nc < s->len + n + 1u) nc *= 2u;
        char *nb = (char *)realloc(s->buf, nc);
        if (!nb) return;
        s->buf = nb;
        s->cap = nc;
    }
    memcpy(s->buf + s->len, p, n);
    s->len += n;
    s->buf[s->len] = '\0';
}

static void
sq_sb_json_str(sq_sb_t *s, const char *p, size_t n)
{
    sq_sb_put(s, "\"", 1);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c == '"' || c == '\\') {
            char e[2] = { '\\', (char)c };
            sq_sb_put(s, e, 2);
        } else if (c == '\n') sq_sb_put(s, "\\n", 2);
        else if (c == '\r') sq_sb_put(s, "\\r", 2);
        else if (c == '\t') sq_sb_put(s, "\\t", 2);
        else if (c < 0x20u) {
            char u[7];
            snprintf(u, sizeof(u), "\\u%04x", (unsigned)c);
            sq_sb_put(s, u, 6);
        } else {
            sq_sb_put(s, (const char *)&c, 1);
        }
    }
    sq_sb_put(s, "\"", 1);
}

static int
sq_exec_raw(sqlite3_t *db, const char *sql)
{
    const char *p = sql;
    while (p && *p) {
        sqlite3_stmt_t *stmt = NULL;
        const char *tail = NULL;
        int rc = sq.prepare_v2(db, p, -1, &stmt, &tail);
        if (rc != SQLITE_OK) return rc;
        if (stmt) {
            do { rc = sq.step(stmt); } while (rc == SQLITE_ROW);
            int frc = sq.finalize(stmt);
            if (rc != SQLITE_DONE) return rc;
            if (frc != SQLITE_OK) return frc;
        }
        if (!tail || tail == p) break;
        p = tail;
    }
    return SQLITE_OK;
}

static int
sq_bind_params(sqlite3_stmt_t *stmt, char **params)
{
    int idx = 1;
    for (char **p = params; *p; p++, idx++) {
        int ulen = 0;
        char *u = ztrdup(*p);
        unmetafy(u, &ulen);
        int rc = sq.bind_text(stmt, idx, u, ulen, SQLITE_TRANSIENT_PTR);
        zsfree(u);
        if (rc != SQLITE_OK) return rc;
    }
    return SQLITE_OK;
}

/* psh_sqlite_open [-r] [-w] [-t busy_ms] <path> */
static int
bin_psh_sqlite_open(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    int readonly = 0, wal = 0, busy_ms = 5000;
    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-r")) { readonly = 1; args++; }
        else if (!strcmp(*args, "-w")) { wal = 1; args++; }
        else if (!strcmp(*args, "-t") && args[1]) { busy_ms = atoi(args[1]); args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!args[0]) {
        zwarnnam(nam, "usage: psh_sqlite_open [-r] [-w] [-t busy_ms] <path>");
        return 1;
    }
    if (sq_ensure_loaded() < 0) {
        sq_set_err("libsqlite3.so.0 unavailable");
        zwarnnam(nam, "libsqlite3.so.0 unavailable");
        return 1;
    }

    int slot = -1;
    for (int i = 0; i < SQ_MAX_HANDLES; i++) {
        if (!sq_handles[i].db) { slot = i; break; }
    }
    if (slot < 0) {
        sq_set_err("too many open sqlite handles");
        return 1;
    }

    int plen = 0;
    char *path = ztrdup(args[0]);
    unmetafy(path, &plen);
    int oflags = readonly ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    sqlite3_t *db = NULL;
    int rc = sq.open_v2(path, &db, oflags, NULL);
    zsfree(path);
    if (rc != SQLITE_OK || !db) {
        const char *msg = db ? sq.errmsg(db) : "open failed";
        sq_set_err(msg);
        if (db) sq.close_v2(db);
        return 1;
    }
    if (sq.busy_timeout && busy_ms > 0) sq.busy_timeout(db, busy_ms);
    if (wal && !readonly) {
        (void)sq_exec_raw(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;");
    }

    uint32_t hid = sq_next_id++;
    if (sq_next_id == 0) sq_next_id = 1;
    sq_handles[slot].id = hid;
    sq_handles[slot].db = db;

    char idbuf[32];
    snprintf(idbuf, sizeof(idbuf), "%u", hid);
    setsparam("REPLY", ztrdup(idbuf));
    if (sq.libversion) setsparam("PSH_SQLITE_VERSION", ztrdup(sq.libversion()));
    sq_set_err("");
    return 0;
}

/* psh_sqlite_close <handle> */
static int
bin_psh_sqlite_close(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    if (!args[0]) { zwarnnam(nam, "usage: psh_sqlite_close <handle>"); return 1; }
    int slot = -1;
    sqlite3_t *db = sq_find_db(args[0], &slot);
    if (!db) {
        sq_set_err("invalid sqlite handle");
        return 1;
    }
    sq.close_v2(db);
    sq_handles[slot].db = NULL;
    sq_handles[slot].id = 0;
    sq_set_err("");
    return 0;
}

/* psh_sqlite_exec <handle> <sql> [params...] */
static int
bin_psh_sqlite_exec(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    if (!args[0] || !args[1]) {
        zwarnnam(nam, "usage: psh_sqlite_exec <handle> <sql> [params...]");
        return 1;
    }
    sqlite3_t *db = sq_find_db(args[0], NULL);
    if (!db) { sq_set_err("invalid sqlite handle"); return 1; }

    int slen = 0;
    char *sql = ztrdup(args[1]);
    unmetafy(sql, &slen);
    int rc;

    if (!args[2]) {
        rc = sq_exec_raw(db, sql);
    } else {
        sqlite3_stmt_t *stmt = NULL;
        rc = sq.prepare_v2(db, sql, slen, &stmt, NULL);
        if (rc == SQLITE_OK && stmt) {
            rc = sq_bind_params(stmt, args + 2);
            if (rc == SQLITE_OK) {
                do { rc = sq.step(stmt); } while (rc == SQLITE_ROW);
                if (rc == SQLITE_DONE) rc = SQLITE_OK;
            }
            int frc = sq.finalize(stmt);
            if (rc == SQLITE_OK) rc = frc;
        }
    }
    zsfree(sql);

    if (rc != SQLITE_OK) {
        sq_set_err(sq.errmsg(db));
        return 1;
    }
    if (sq.changes) setiparam("PSH_SQLITE_CHANGES", (zlong)sq.changes(db));
    if (sq.last_rowid) setiparam("PSH_SQLITE_ROWID", (zlong)sq.last_rowid(db));
    sq_set_err("");
    return 0;
}

/* psh_sqlite_query [-d delim] [-c cols_var] [-j] [-m max_rows] <handle> <sql> [params...] */
static int
bin_psh_sqlite_query(char *nam, char **args, UNUSED(Options ops), UNUSED(int func))
{
    const char *delim_arg = "\t";
    const char *cols_var = NULL;
    int json_mode = 0;
    size_t max_rows = 100000u;

    while (*args && **args == '-') {
        if (!strcmp(*args, "--")) { args++; break; }
        if (!strcmp(*args, "-d") && args[1]) { delim_arg = args[1]; args += 2; }
        else if (!strcmp(*args, "-c") && args[1]) { cols_var = args[1]; args += 2; }
        else if (!strcmp(*args, "-j")) { json_mode = 1; args++; }
        else if (!strcmp(*args, "-m") && args[1]) { max_rows = (size_t)strtoul(args[1], NULL, 10); args += 2; }
        else { zwarnnam(nam, "unknown option: %s", *args); return 1; }
    }
    if (!args[0] || !args[1]) {
        zwarnnam(nam, "usage: psh_sqlite_query [-d delim] [-c cols_var] [-j] [-m max] <handle> <sql> [params...]");
        return 1;
    }
    if (cols_var && !isident((char *)cols_var)) {
        zwarnnam(nam, "invalid variable name: %s", cols_var);
        return 1;
    }
    sqlite3_t *db = sq_find_db(args[0], NULL);
    if (!db) { sq_set_err("invalid sqlite handle"); return 1; }

    int dlen = 0, slen = 0;
    char *delim = ztrdup(delim_arg); unmetafy(delim, &dlen);
    char *sql   = ztrdup(args[1]);   unmetafy(sql, &slen);

    sqlite3_stmt_t *stmt = NULL;
    int rc = sq.prepare_v2(db, sql, slen, &stmt, NULL);
    zsfree(sql);
    if (rc != SQLITE_OK || !stmt) {
        sq_set_err(sq.errmsg(db));
        zsfree(delim);
        return 1;
    }
    if (args[2]) {
        rc = sq_bind_params(stmt, args + 2);
        if (rc != SQLITE_OK) {
            sq_set_err(sq.errmsg(db));
            sq.finalize(stmt);
            zsfree(delim);
            return 1;
        }
    }

    int ncols = sq.col_count(stmt);
    if (cols_var) {
        char **carr = (char **)zalloc(((size_t)ncols + 1u) * sizeof(char *));
        for (int c = 0; c < ncols; c++) {
            const char *cn = sq.col_name(stmt, c);
            carr[c] = ztrdup(cn ? cn : "");
        }
        carr[ncols] = NULL;
        setaparam((char *)cols_var, carr);
    }

    size_t rcap = 16u, rlen = 0;
    char **rows = (char **)zalloc((rcap + 1u) * sizeof(char *));
    sq_sb_t line = {0};

    while (rlen < max_rows && (rc = sq.step(stmt)) == SQLITE_ROW) {
        line.len = 0;
        if (json_mode) {
            sq_sb_put(&line, "{", 1);
            for (int c = 0; c < ncols; c++) {
                if (c > 0) sq_sb_put(&line, ",", 1);
                const char *cn = sq.col_name(stmt, c);
                sq_sb_json_str(&line, cn ? cn : "", cn ? strlen(cn) : 0u);
                sq_sb_put(&line, ":", 1);
                int ct = sq.col_type(stmt, c);
                if (ct == SQLITE_NULL) {
                    sq_sb_put(&line, "null", 4);
                } else if (ct == SQLITE_INTEGER || ct == SQLITE_FLOAT) {
                    const char *t = (const char *)sq.col_text(stmt, c);
                    int tb = sq.col_bytes(stmt, c);
                    if (t && tb > 0) sq_sb_put(&line, t, (size_t)tb);
                    else sq_sb_put(&line, "0", 1);
                } else {
                    const char *t = (const char *)sq.col_text(stmt, c);
                    int tb = sq.col_bytes(stmt, c);
                    sq_sb_json_str(&line, t ? t : "", tb > 0 ? (size_t)tb : 0u);
                }
            }
            sq_sb_put(&line, "}", 1);
        } else {
            for (int c = 0; c < ncols; c++) {
                if (c > 0 && dlen > 0) sq_sb_put(&line, delim, (size_t)dlen);
                int ct = sq.col_type(stmt, c);
                if (ct != SQLITE_NULL) {
                    const char *t = (const char *)sq.col_text(stmt, c);
                    int tb = sq.col_bytes(stmt, c);
                    if (t && tb > 0) sq_sb_put(&line, t, (size_t)tb);
                }
            }
        }
        if (rlen >= rcap) {
            size_t nc = rcap * 2u;
            rows = (char **)zrealloc(rows, (nc + 1u) * sizeof(char *));
            rcap = nc;
        }
        rows[rlen++] = line.len ? metafy(line.buf, (int)line.len, META_DUP) : ztrdup("");
    }
    rows[rlen] = NULL;
    free(line.buf);

    int ok = (rc == SQLITE_DONE || rc == SQLITE_ROW);
    int frc = sq.finalize(stmt);
    zsfree(delim);

    if (!ok || frc != SQLITE_OK) {
        sq_set_err(sq.errmsg(db));
        freearray(rows);
        return 1;
    }

    queue_signals();
    setsparam("REPLY", rlen > 0 ? ztrdup(rows[0]) : ztrdup(""));
    setaparam("reply", rows);
    setiparam("PSH_SQLITE_ROWS", (zlong)rlen);
    sq_set_err("");
    unqueue_signals();
    return 0;
}

static struct builtin bintab[] = {
    BUILTIN("psh_sqlite_open",  BINF_HANDLES_OPTS, bin_psh_sqlite_open,  1, -1, 0, NULL, NULL),
    BUILTIN("psh_sqlite_close", 0,                 bin_psh_sqlite_close, 1,  1, 0, NULL, NULL),
    BUILTIN("psh_sqlite_exec",  0,                 bin_psh_sqlite_exec,  2, -1, 0, NULL, NULL),
    BUILTIN("psh_sqlite_query", BINF_HANDLES_OPTS, bin_psh_sqlite_query, 2, -1, 0, NULL, NULL),
};

static struct features module_features = {
    bintab, sizeof(bintab) / sizeof(*bintab),
    NULL, 0, NULL, 0, NULL, 0, 0
};

/**/
int
setup_(Module m)
{
    psh_scope_module_ack(m);
    return 0;
}

/**/
int
features_(Module m, char ***features)
{
    *features = featuresarray(m, &module_features);
    return 0;
}

/**/
int
enables_(Module m, int **enables)
{
    return handlefeatures(m, &module_features, enables);
}

/**/
int
boot_(UNUSED(Module m))
{
    return 0;
}

/**/
int
cleanup_(Module m)
{
    for (int i = 0; i < SQ_MAX_HANDLES; i++) {
        if (sq_handles[i].db && sq.close_v2) {
            sq.close_v2(sq_handles[i].db);
            sq_handles[i].db = NULL;
            sq_handles[i].id = 0;
        }
    }
    if (sq.dl) {
        dlclose(sq.dl);
        sq.dl = NULL;
        sq.ready = 0;
        sq.attempted = 0;
    }
    return setfeatureenables(m, &module_features, NULL);
}

/**/
int
finish_(UNUSED(Module m))
{
    return 0;
}
