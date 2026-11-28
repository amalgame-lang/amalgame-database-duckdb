# amalgame-database-duckdb

[DuckDB](https://duckdb.org) binding for [Amalgame](https://github.com/amalgame-lang/Amalgame).
Embedded analytical (OLAP) database — think "SQLite for analytics".
Vendored C++ amalgamation, MIT-licensed, no external `libduckdb-dev`
needed.

## Prerequisites

| Requirement | Detail |
|---|---|
| amc | **>= 0.5.4** (precompile-on-install + C++ source support) |
| C++17 compiler | g++ ≥ 8 / clang++ ≥ 7 |
| Initial compile time | ~30–60 s once per platform — DuckDB's amalgamation is ~25 MB of C++; subsequent builds reuse the precompiled `.o` |

A C++17-capable compiler is the only system dep — DuckDB itself
is vendored. Most desktop OSes ship one out of the box; on a
minimal install:

| OS / distro | Command |
|---|---|
| Debian / Ubuntu | `sudo apt install g++` (or `build-essential`) |
| Fedora / RHEL | `sudo dnf install gcc-c++` |
| Arch / Manjaro | `sudo pacman -S gcc` (g++ ships with gcc) |
| Alpine | `apk add g++` |
| macOS | `xcode-select --install` (provides clang++) |
| Windows (MSYS2) | `pacman -S mingw-w64-x86_64-gcc` |

Runtime: no extra package — the precompiled `.o` is linked
statically into your binary alongside `libstdc++` (already on
every glibc-based system).

## Install

```bash
amc package add github.com/amalgame-lang/amalgame-database-duckdb@v0.4.0
# or via the curated index:
amc package add duckdb@v0.4.0
```

Since v0.1.1 the package opts into **precompile-on-install** (amc
v0.5.4+): the 5-minute g++ pass runs once during `amc package add`,
the resulting `.o` lives at
`~/.amalgame/packages/.../build/<platform>/DuckDB-duckdb.cpp.o`,
and every subsequent `amc test` / `amc build` reuses it instantly.
Skip it with `--no-precompile` if you just want to install without
paying the compile cost upfront.

## Use

```amalgame
namespace Demo

import Amalgame.Collections
import Amalgame.Database.DuckDB

public class Program {
    public static void Main(string[] args) {
        // Empty path = in-memory ephemeral database.
        // Pass a filename like "analytics.db" for persistence.
        let db = DuckDB.Open("")
        if (!DuckDB.IsOpen(db)) {
            Console.WriteError("open failed: " + DuckDB.LastError(db))
            return
        }

        DuckDB.Exec(db, "CREATE TABLE events (ts TIMESTAMP, kind VARCHAR, count INTEGER)")
        DuckDB.Exec(db, "INSERT INTO events VALUES (NOW(), 'login', 42), (NOW(), 'logout', 17)")

        let rows = DuckDB.QueryAll(db, "SELECT kind, SUM(count) FROM events GROUP BY kind")
        let n: int = rows.Count()
        for i in 0..n {
            let row: List<string> = rows.Get(i)
            Console.WriteLine(row.Get(0) + " → " + row.Get(1))
        }

        DuckDB.Close(db)
    }
}
```

Run it:

```bash
amc test                  # auto-resolves the dep, links the amalgamation
```

## Surface

| Method                          | Returns         | Description |
| ------------------------------- | --------------- | ----------- |
| `DuckDB.Open(path)`             | `AmalgameDuckDB*` | Opens a database; empty path → in-memory. |
| `DuckDB.Close(db)`              | `void`            | Closes connection + database. Idempotent. |
| `DuckDB.IsOpen(db)`             | `bool`            | True if `Open` succeeded. |
| `DuckDB.LastError(db)`          | `string`          | Last error message (empty if none). |
| `DuckDB.Exec(db, sql)`          | `bool`            | Runs a no-result statement. Returns success. |
| `DuckDB.QueryAll(db, sql)`      | `List<List<string>>` | Runs a SELECT; every value materialised as text. |
| `DuckDB.ExecBind(db, sql, params)` | `bool`         | `?` placeholders bound from `List<string>` (v0.3+). |
| `DuckDB.QueryBindAll(db, sql, params)` | `List<List<string>>` | Parameterised SELECT (v0.3+). |
| `DuckDB.Begin(db)`              | `bool`            | Start transaction (v0.3+). |
| `DuckDB.Commit(db)`             | `bool`            | Commit transaction (v0.3+). |
| `DuckDB.Rollback(db)`           | `bool`            | Roll back transaction (v0.3+). |
| `DuckDB.AppenderOpen(db, table)` | `AmalgameDuckDBAppender` | Rows straight into a table, no SQL (v0.4+). Never null : check `AppenderOk`. |
| `DuckDB.AppenderOk(a)` / `AppenderError(a)` | `bool` / `string` | Opened ? The last error. |
| `DuckDB.AppendText(a, s)` / `AppendDouble(a, f)` / `AppendInt(a, i)` / `AppendTimestampMs(a, ms)` / `AppendNull(a)` | `bool` | The next value of the row, in column order. A text into another type is converted by DuckDB. |
| `DuckDB.AppendEndRow(a)` | `bool` | The row is complete (as many values as columns). |
| `DuckDB.AppenderFlush(a)` / `AppenderClose(a)` | `bool` | Write the rows (Close also frees the appender). |

### Parameter binding (v0.3+)

```amalgame
let params: List<string> = new List<string>()
params.Add("1")
params.Add("Alice")
params.Add("30")
DuckDB.ExecBind(db, "INSERT INTO users VALUES (?, ?, ?)", params)
```

Positional `?` placeholders (1-indexed in SQL, 0-indexed in the
list). Every value goes through `duckdb_bind_varchar`; DuckDB's
type coercion converts to the destination column type. Arity
mismatches surface as `"param count mismatch: got X, sql expects Y"`
in `LastError`.

### The Appender (v0.4+)

```amalgame
let ap = DuckDB.AppenderOpen(db, "measures")   // (ts TIMESTAMP, site VARCHAR, value DOUBLE)
DuckDB.Begin(db)
DuckDB.AppendTimestampMs(ap, 1795800000123)
DuckDB.AppendText(ap, "plant/a")
DuckDB.AppendDouble(ap, 247.6)
DuckDB.AppendEndRow(ap)
let ok: bool = DuckDB.AppenderClose(ap) && DuckDB.Commit(db)
```

No statement to parse per row : about a microsecond a value, where an
`INSERT ... VALUES` costs tens of microseconds. The rows go on the
connection's open transaction when there is one (a `Rollback` drops
them, tested), on their own otherwise. Same thread rule as the
connection. Measured in a historian : 7 000 → 86 000 values a second
committed, with group commit.

## Why DuckDB?

DuckDB is the SQLite of analytics — embedded, single-file, no
server, but optimised for columnar OLAP queries on millions of
rows. Use it for:

- ETL pipelines that don't fit in memory but don't need a full
  warehouse;
- Local analytics on Parquet / CSV / JSON without a separate
  process;
- Read-heavy workloads where SQLite's row-based storage caps
  performance.

For OLTP / row-by-row writes, prefer `amalgame-database-sqlite`.

## Roadmap

- Typed column accessors (`AsInt(row, col)`, `AsDouble`, etc.)
- Parquet ingest helpers (`DuckDB.LoadParquet(path)`)
- Type-safe param binding (vs the v0.3 `List<string>` shape)
- BLOB / `?N` named placeholders
- Result-streaming for queries that don't fit in memory

## Licence

Apache-2.0 for the binding (see `LICENSE`). The vendored DuckDB
amalgamation is MIT — see `NOTICE.md` for attribution.

## Authorship + contributions

Bastien Mouget is the sole author of the binding. External pull
requests are paused, mirroring the upstream
[Amalgame contribution policy](https://github.com/amalgame-lang/Amalgame/blob/main/CONTRIBUTING.md).
Bug reports via Issues remain open.
