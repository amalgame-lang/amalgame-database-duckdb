/*
 * Amalgame Standard Library — Amalgame.Database.DuckDB
 * Copyright (c) 2026 Bastien MOUGET
 * https://github.com/amalgame-lang/amalgame-database-duckdb
 *
 * DuckDB binding. The official amalgamation
 * (`runtime/Amalgame_Database/duckdb/duckdb.cpp` +
 *  `runtime/Amalgame_Database/duckdb/duckdb.h` + `.hpp`)
 * is vendored from duckdb.org under DuckDB's MIT licence — no
 * external `libduckdb-dev` needed on any supported OS. User projects
 * that import `Amalgame.Database.DuckDB` get the C++ amalgamation
 * compiled with g++ and linked into their binary; the amc compiler
 * itself never imports this header so amc's own build doesn't pull
 * in 25 MB of C++.
 *
 * Sibling backends (SQLite, Postgres, MySQL, …) live under the
 * `Amalgame.Database.<Engine>` namespace family — the convention
 * keeps user code explicit about which engine it talks to.
 *
 * v0.1 surface: open / close, IsOpen, exec (no-result SQL),
 * QueryAll (returns a List<List<string>> with column values as
 * text), LastError. Prepared statements + typed accessors are
 * the next ask, tracked in the repo issues.
 *
 * Threading: DuckDB connections are not thread-safe — open a
 * separate connection per thread. The AmalgameDuckDB struct owns
 * one connection; spawn one per worker if you need concurrency.
 */

#ifndef AMALGAME_DATABASE_DUCKDB_H
#define AMALGAME_DATABASE_DUCKDB_H

#include "_runtime.h"
#include "Amalgame_Collections.h"
#include "Amalgame_Database/duckdb/duckdb.h"
#include <string.h>
#include <stdlib.h>

typedef struct AmalgameDuckDB {
    duckdb_database   db;
    duckdb_connection con;
    char*             last_error;  /* GC-strdup'd snapshot of the last error message */
    int               is_open;
} AmalgameDuckDB;

static inline code_string Amalgame_DuckDB_strdup_err(const char* msg) {
    if (!msg) return NULL;
    size_t n = strlen(msg);
    char* p = (char*) code_alloc(n + 1);
    memcpy(p, msg, n + 1);
    return p;
}

/* Open a DuckDB database at `path`. An empty string or NULL opens
 * a transient in-memory database (great for tests + ETL pipelines
 * that don't need persistence). Returns a non-NULL AmalgameDuckDB*
 * even on failure — call `Db.IsOpen()` to check, or `Db.LastError()`
 * for the message. */
static inline AmalgameDuckDB* Amalgame_Database_DuckDB_Open(code_string path) {
    AmalgameDuckDB* d = (AmalgameDuckDB*) code_alloc(sizeof(AmalgameDuckDB));
    d->db         = NULL;
    d->con        = NULL;
    d->last_error = NULL;
    d->is_open    = 0;
    const char* p = (path && path[0] != '\0') ? path : NULL;
    if (duckdb_open(p, &d->db) != DuckDBSuccess) {
        d->last_error = Amalgame_DuckDB_strdup_err("duckdb_open failed");
        return d;
    }
    if (duckdb_connect(d->db, &d->con) != DuckDBSuccess) {
        d->last_error = Amalgame_DuckDB_strdup_err("duckdb_connect failed");
        duckdb_close(&d->db);
        d->db = NULL;
        return d;
    }
    /* Auto-install + auto-load known DuckDB extensions on first use.
     * The bare amalgamation ships without `core_functions` (which is
     * where SUM / AVG / STDDEV / etc. live), so without this most
     * analytical queries error out with "Scalar Function with name
     * 'sum' is not in the catalog". With these two settings the first
     * such query downloads + caches the extension from extensions.
     * duckdb.org into `~/.duckdb/extensions/<ver>/<plat>/`; subsequent
     * uses hit the cache and need no network. Offline environments
     * (CI without internet, air-gapped boxes) stick to COUNT / MIN /
     * MAX which are built into the parser/core. */
    duckdb_result r0;
    if (duckdb_query(d->con, "SET autoinstall_known_extensions=1;", &r0) == DuckDBSuccess) {
        duckdb_destroy_result(&r0);
    }
    if (duckdb_query(d->con, "SET autoload_known_extensions=1;", &r0) == DuckDBSuccess) {
        duckdb_destroy_result(&r0);
    }
    d->is_open = 1;
    return d;
}

/* Close the underlying DuckDB connection + database. Idempotent —
 * calling twice (or on a never-opened handle) is a no-op. The
 * AmalgameDuckDB struct is GC-managed; we don't free it here. */
static inline void Amalgame_Database_DuckDB_Close(AmalgameDuckDB* d) {
    if (!d) return;
    if (d->con) { duckdb_disconnect(&d->con); d->con = NULL; }
    if (d->db)  { duckdb_close(&d->db); d->db = NULL; }
    d->is_open = 0;
}

static inline code_bool Amalgame_Database_DuckDB_IsOpen(AmalgameDuckDB* d) {
    return (d && d->is_open) ? 1 : 0;
}

/* Snapshot of the most recent error message (open / connect /
 * malformed SQL / constraint violation). Empty string if no
 * error has been recorded on this handle. */
static inline code_string Amalgame_Database_DuckDB_LastError(AmalgameDuckDB* d) {
    if (!d || !d->last_error) return "";
    return d->last_error;
}

/* Execute a no-result SQL statement (CREATE / INSERT / UPDATE /
 * DELETE / etc.). Returns 1 on success, 0 on failure — call
 * LastError() for the message on failure. */
static inline code_bool Amalgame_Database_DuckDB_Exec(AmalgameDuckDB* d, code_string sql) {
    if (!d || !d->is_open || !sql) return 0;
    duckdb_result r;
    if (duckdb_query(d->con, sql, &r) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&r);
        d->last_error = Amalgame_DuckDB_strdup_err(err ? err : "duckdb_query failed");
        duckdb_destroy_result(&r);
        return 0;
    }
    duckdb_destroy_result(&r);
    return 1;
}

/* Run a SELECT (or any statement that returns rows) and collect
 * every result into a List<List<string>> — outer list is rows,
 * inner list is columns. Every column value is materialized as
 * text via duckdb_value_varchar regardless of declared type;
 * NULL columns become empty strings. Returns an empty list on
 * query failure — check LastError() to distinguish a real empty
 * result from a failure. */
static inline AmalgameList* Amalgame_Database_DuckDB_QueryAll(AmalgameDuckDB* d, code_string sql) {
    AmalgameList* rows = AmalgameList_new();
    if (!d || !d->is_open || !sql) return rows;
    duckdb_result r;
    if (duckdb_query(d->con, sql, &r) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&r);
        d->last_error = Amalgame_DuckDB_strdup_err(err ? err : "duckdb_query failed");
        duckdb_destroy_result(&r);
        return rows;
    }
    idx_t nRows = duckdb_row_count(&r);
    idx_t nCols = duckdb_column_count(&r);
    for (idx_t i = 0; i < nRows; i++) {
        AmalgameList* row = AmalgameList_new();
        for (idx_t j = 0; j < nCols; j++) {
            char* val = duckdb_value_varchar(&r, j, i);
            const char* s = val ? val : "";
            size_t n = strlen(s);
            char* copy = (char*) code_alloc(n + 1);
            memcpy(copy, s, n + 1);
            AmalgameList_add(row, (void*) copy);
            if (val) duckdb_free(val);
        }
        AmalgameList_add(rows, (void*) row);
    }
    duckdb_destroy_result(&r);
    return rows;
}

/* ────────────────────────────────────────────────────────────────
 * v0.3 surface — parameter binding + transactions.
 *
 * Parameter binding uses positional `?` placeholders (1-indexed in
 * SQL, 0-indexed in the Amalgame list — mirrors the SQLite sibling).
 * Every binding goes through `duckdb_bind_varchar`; DuckDB's type
 * coercion converts the text to INTEGER / DOUBLE / DATE / TIMESTAMP
 * per the destination column's declared type. NULL list entries
 * bind as SQL NULL.
 *
 * Transactions are wrappers around BEGIN TRANSACTION / COMMIT /
 * ROLLBACK through the existing Exec path so error reporting stays
 * uniform with the rest of the surface.
 * ──────────────────────────────────────────────────────────────── */

/* Shared bind step: prepare + bind every param. Returns the
 * prepared-statement handle on success, NULL on failure (with
 * d->last_error populated). Caller owns destroying the handle. */
static inline duckdb_prepared_statement Amalgame_DuckDB_prepare_bound(
    AmalgameDuckDB* d, code_string sql, AmalgameList* params)
{
    duckdb_prepared_statement prep = NULL;
    if (duckdb_prepare(d->con, sql ? sql : "", &prep) != DuckDBSuccess) {
        const char* err = prep ? duckdb_prepare_error(prep) : NULL;
        d->last_error = Amalgame_DuckDB_strdup_err(err ? err : "duckdb_prepare failed");
        if (prep) duckdb_destroy_prepare(&prep);
        return NULL;
    }
    int n = params ? (int) AmalgameList_size(params) : 0;
    idx_t wanted = duckdb_nparams(prep);
    if ((idx_t) n != wanted) {
        char buf[128];
        snprintf(buf, sizeof(buf),
            "param count mismatch: got %d, sql expects %llu",
            n, (unsigned long long) wanted);
        d->last_error = Amalgame_DuckDB_strdup_err(buf);
        duckdb_destroy_prepare(&prep);
        return NULL;
    }
    for (int i = 0; i < n; i++) {
        code_string v = (code_string) AmalgameList_get(params, i);
        duckdb_state br;
        if (v) {
            br = duckdb_bind_varchar(prep, (idx_t)(i + 1), v);
        } else {
            br = duckdb_bind_null(prep, (idx_t)(i + 1));
        }
        if (br != DuckDBSuccess) {
            const char* err = duckdb_prepare_error(prep);
            d->last_error = Amalgame_DuckDB_strdup_err(err ? err : "duckdb_bind failed");
            duckdb_destroy_prepare(&prep);
            return NULL;
        }
    }
    return prep;
}

static inline code_bool Amalgame_Database_DuckDB_ExecBind(
    AmalgameDuckDB* d, code_string sql, AmalgameList* params)
{
    if (!d || !d->is_open) return 0;
    duckdb_prepared_statement prep = Amalgame_DuckDB_prepare_bound(d, sql, params);
    if (!prep) return 0;
    duckdb_result r;
    duckdb_state st = duckdb_execute_prepared(prep, &r);
    if (st != DuckDBSuccess) {
        const char* err = duckdb_result_error(&r);
        d->last_error = Amalgame_DuckDB_strdup_err(err ? err : "duckdb_execute_prepared failed");
        duckdb_destroy_result(&r);
        duckdb_destroy_prepare(&prep);
        return 0;
    }
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&prep);
    return 1;
}

static inline AmalgameList* Amalgame_Database_DuckDB_QueryBindAll(
    AmalgameDuckDB* d, code_string sql, AmalgameList* params)
{
    AmalgameList* rows = AmalgameList_new();
    if (!d || !d->is_open) return rows;
    duckdb_prepared_statement prep = Amalgame_DuckDB_prepare_bound(d, sql, params);
    if (!prep) return rows;
    duckdb_result r;
    duckdb_state st = duckdb_execute_prepared(prep, &r);
    if (st != DuckDBSuccess) {
        const char* err = duckdb_result_error(&r);
        d->last_error = Amalgame_DuckDB_strdup_err(err ? err : "duckdb_execute_prepared failed");
        duckdb_destroy_result(&r);
        duckdb_destroy_prepare(&prep);
        return rows;
    }
    idx_t nRows = duckdb_row_count(&r);
    idx_t nCols = duckdb_column_count(&r);
    for (idx_t i = 0; i < nRows; i++) {
        AmalgameList* row = AmalgameList_new();
        for (idx_t j = 0; j < nCols; j++) {
            char* val = duckdb_value_varchar(&r, j, i);
            const char* s = val ? val : "";
            size_t n = strlen(s);
            char* copy = (char*) code_alloc(n + 1);
            memcpy(copy, s, n + 1);
            AmalgameList_add(row, (void*) copy);
            if (val) duckdb_free(val);
        }
        AmalgameList_add(rows, (void*) row);
    }
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&prep);
    return rows;
}

static inline code_bool Amalgame_Database_DuckDB_Begin(AmalgameDuckDB* d) {
    return Amalgame_Database_DuckDB_Exec(d, "BEGIN TRANSACTION");
}

static inline code_bool Amalgame_Database_DuckDB_Commit(AmalgameDuckDB* d) {
    return Amalgame_Database_DuckDB_Exec(d, "COMMIT");
}

static inline code_bool Amalgame_Database_DuckDB_Rollback(AmalgameDuckDB* d) {
    return Amalgame_Database_DuckDB_Exec(d, "ROLLBACK");
}

/* ── v0.4: the Appender ──────────────────────────────────────────────
 *
 * Rows straight into a table, without SQL : no statement to parse per
 * row (an INSERT ... VALUES costs tens of microseconds a row ; the
 * appender about one). The values of a row are given in the order of
 * the table's columns, then EndRow. Close (or Flush) writes them ; on
 * the connection's open transaction when there is one (Begin / Append
 * ... / Close / Commit is atomic, a Rollback drops the rows), on its
 * own otherwise. A value of another type than the column is converted
 * by DuckDB (AppendText("2.5") into a DOUBLE column), or refused.
 *
 * The appender belongs to its connection : same thread rule (one
 * thread at a time). Every call returns 1 on success ; on failure the
 * appender keeps its error (AppenderError) and should be closed. */
typedef struct AmalgameDuckDBAppender {
    duckdb_appender app;
    int             open;
    char*           error;     /* GC copy of the last error */
} AmalgameDuckDBAppender;

static inline code_bool Amalgame_DuckDB_app_fail(AmalgameDuckDBAppender* a, const char* fallback) {
    const char* e = (a && a->app) ? duckdb_appender_error(a->app) : NULL;
    if (a) a->error = Amalgame_DuckDB_strdup_err(e && e[0] ? e : fallback);
    return 0;
}

/* An appender on `table` (main schema). Never NULL : AppenderOk says
 * whether it opened (an unknown table does not), AppenderError why. */
static inline AmalgameDuckDBAppender* Amalgame_Database_DuckDB_AppenderOpen(AmalgameDuckDB* d, code_string table) {
    AmalgameDuckDBAppender* a = (AmalgameDuckDBAppender*) code_alloc(sizeof(AmalgameDuckDBAppender));
    a->app = NULL;
    a->open = 0;
    a->error = NULL;
    if (!d || !d->is_open || !table) { a->error = Amalgame_DuckDB_strdup_err("database not open"); return a; }
    if (duckdb_appender_create(d->con, NULL, table, &a->app) != DuckDBSuccess) {
        Amalgame_DuckDB_app_fail(a, "duckdb_appender_create failed");
        duckdb_appender_destroy(&a->app);
        a->app = NULL;
        return a;
    }
    a->open = 1;
    return a;
}

static inline code_bool Amalgame_Database_DuckDB_AppenderOk(AmalgameDuckDBAppender* a) {
    return (a && a->open) ? 1 : 0;
}

static inline code_string Amalgame_Database_DuckDB_AppenderError(AmalgameDuckDBAppender* a) {
    if (!a || !a->error) return "";
    return a->error;
}

static inline code_bool Amalgame_Database_DuckDB_AppendText(AmalgameDuckDBAppender* a, code_string v) {
    if (!a || !a->open) return 0;
    if ((v ? duckdb_append_varchar(a->app, v) : duckdb_append_null(a->app)) != DuckDBSuccess) return Amalgame_DuckDB_app_fail(a, "append failed");
    return 1;
}

static inline code_bool Amalgame_Database_DuckDB_AppendDouble(AmalgameDuckDBAppender* a, double v) {
    if (!a || !a->open) return 0;
    if (duckdb_append_double(a->app, v) != DuckDBSuccess) return Amalgame_DuckDB_app_fail(a, "append failed");
    return 1;
}

static inline code_bool Amalgame_Database_DuckDB_AppendInt(AmalgameDuckDBAppender* a, int64_t v) {
    if (!a || !a->open) return 0;
    if (duckdb_append_int64(a->app, v) != DuckDBSuccess) return Amalgame_DuckDB_app_fail(a, "append failed");
    return 1;
}

/* A TIMESTAMP from milliseconds since 1970-01-01 UTC (epoch_ms). */
static inline code_bool Amalgame_Database_DuckDB_AppendTimestampMs(AmalgameDuckDBAppender* a, int64_t ms) {
    if (!a || !a->open) return 0;
    duckdb_timestamp t;
    t.micros = ms * 1000;
    if (duckdb_append_timestamp(a->app, t) != DuckDBSuccess) return Amalgame_DuckDB_app_fail(a, "append failed");
    return 1;
}

static inline code_bool Amalgame_Database_DuckDB_AppendNull(AmalgameDuckDBAppender* a) {
    if (!a || !a->open) return 0;
    if (duckdb_append_null(a->app) != DuckDBSuccess) return Amalgame_DuckDB_app_fail(a, "append failed");
    return 1;
}

/* The row is complete : as many values as the table has columns. */
static inline code_bool Amalgame_Database_DuckDB_AppendEndRow(AmalgameDuckDBAppender* a) {
    if (!a || !a->open) return 0;
    if (duckdb_appender_end_row(a->app) != DuckDBSuccess) return Amalgame_DuckDB_app_fail(a, "end of row refused");
    return 1;
}

/* Write the rows appended so far (on the open transaction, if any). */
static inline code_bool Amalgame_Database_DuckDB_AppenderFlush(AmalgameDuckDBAppender* a) {
    if (!a || !a->open) return 0;
    if (duckdb_appender_flush(a->app) != DuckDBSuccess) return Amalgame_DuckDB_app_fail(a, "flush failed");
    return 1;
}

/* Flush, then free the appender. 1 if the rows were written. */
static inline code_bool Amalgame_Database_DuckDB_AppenderClose(AmalgameDuckDBAppender* a) {
    if (!a || !a->app) return 0;
    code_bool ok = 1;
    if (a->open && duckdb_appender_close(a->app) != DuckDBSuccess) ok = Amalgame_DuckDB_app_fail(a, "close failed");
    duckdb_appender_destroy(&a->app);
    a->app = NULL;
    a->open = 0;
    return ok;
}

#endif /* AMALGAME_DATABASE_DUCKDB_H */
