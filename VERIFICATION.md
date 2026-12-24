# SQLite verification

| Law | Bug | Oracle and setup |
|---|---|---|
| **FL8** SQLite round trip | a loan, `SQLITE_TRANSIENT` or `NULL`/empty mistake | In `sqlite`'s own tests, with grant `Foreign=hirsel.ai/sqlite@1/sqlite/Sqlite`: create `t(b blob)`, insert `x''`, `NULL` and `x'00ff'` with `bind_bytes` and `bind_null`, after which the bound list is cleared and refilled. Selecting in insertion order gives `Blob` with 0 bytes, `Null`, and `Blob` with `00 ff`. |
| **FL9** SQLite release paths | a finalizer that runs after an explicit release, a busy close, or a last release that frees the mutex it reports through | Four tests, each preparing `s` from `select 1` on a fresh connection `db`: (a) `finalize(take s)` then `close(take db)`; (b) `close(take db)` then `finalize(take s)`; (c) `close(take db)` with `s` dropped at scope end; (d) both dropped at scope end, in either order. Every explicit call returns `Ok(())`. In (b), `step(mut s)` between the two calls still returns `Row`, because the connection stays open until its count is zero. With `s` from `select abs(-9223372036854775808)` stepped once, so its last result is an error, `close(take db)` returns `Ok(())` and `finalize(take s)` then returns `Error(SqliteError(code: 1, message: "SQL logic error"))`, `sqlite3_errstr(1)`'s text; each test passes with no cause, so no finalizer met a consumed handle. |
| **FL10** no ambient input | the OS layer, libc or a pragma reading or changing process state | `select random()` returns the same value in two runs of a fresh process. `select date('now')`, `select datetime(0, 'localtime')` and `select datetime(0, 'utc')` each return `NULL`. `attach ':memory:' as x` fails at `prepare` with code 23, and `vacuum` and `vacuum into 'x.db'` fail at `step` with code 23 (`SQLITE_AUTH`). `pragma temp_store_directory = '/tmp'` and `pragma soft_heap_limit = 1` fail with code 23. |
| **FL11** directory confinement | a sidecar, temp file, super-journal or attach outside the grant | In a granted scratch `Dir` whose parent holds a sentinel directory: open `a.db`, run a WAL transaction from two connections, then a rollback-journal transaction. The files created are exactly `a.db`, `a.db-wal` and `a.db-shm` (WAL), and `a.db-journal` only while the journal transaction runs. The parent and the sentinel are unchanged. `open(f, d, "../x")` and `open(f, d, "file:a.db?vfs=unix")` give code 14 before C runs. A hot journal whose super-journal name is `/tmp/evil` fails recovery with `SQLITE_CANTOPEN` and opens no file outside. A `sort` over 10⁶ rows creates no file. Two connections to one leaf under two grants of different directories each see only their own rows. |
| **FL19** a SQLite column read with no row, or an unsafe SQL input | C reading a column with no current row or out of range, a C string reader past the loan, or a second statement prepared silently | `column_i64` right after `prepare` fails with `fail("sqlite: no current row")`; after `step` returns `Done`, the same; with a row of 1 column, `column_i64(mut s, 1)` fails with `fail("sqlite: column index out of range")`; `bind_i64(mut s, 0, 1)` gives `Error(SqliteError(code: 25, message: "sqlite: parameter index out of range"))`. `exec` of the bytes `create table t(x); `, a zero byte and `drop table t` gives `SqliteError(code: 1, message: "sqlite: SQL holds a zero byte")` and `t` does not exist afterwards. `prepare` of `select 1; select 2` gives `Error(SqliteError(code: 1, message: "sqlite: prepare takes one statement"))`, `prepare` of ` -- c` gives `… "sqlite: no statement"`, and `exec` of ` -- c` gives `Ok(())`. |
| **FL19** a collected result | a result cut short, rows left from an earlier one, a lock or an error lost at the limit, or a value moved when the result outgrew its room | A result of three rows collects at exactly its size and gives code 18 with no rows one byte below it. The next run has the writes and binds made since. An error after two rows gives no rows, and another connection can write at once. A busy database gives 5. An insert that the limit ends has committed. Every size and encoding of `fl8_every_route` collects to the bound bytes, in fresh memory and in the last result's. All but the last holds with a rollback journal and with a write-ahead log, where short reads take the `collect_now` path. |
| **FL19** a read that must not wait | a scheduler thread that waits for the disk, a lock or a long query, a run that gives up and leaves a wrong page, result or transaction behind, or one that always gives up | `native_laws.c` wraps the system calls of the archive and fails if one that can wait runs inside `collect_now`. In a WAL database that a second connection writes, `collect_now` gives the sum after each commit, also when a read returns part of a page. It gives up, and `collect` then gives the value computed by hand, when a page is not in memory, when Linux 5.9's early 0 comes for a page in the log or in the database file, while another thread holds the connection, in a transaction, after a schema change, with an index of the log to rebuild, past the limits on steps, on one value and on the result, for `like` in the statement or in a view replaced under it, for an insert, and with a rollback journal. |
| **FL20** a SQLite error message at the buffer's edge | a scan past the buffer, a cut inside a character, or a code decoded with the wrong width | In `sqlite`'s own tests through its private `read_error`: a buffer whose bytes 0 to 3 are `01 00 00 00` and bytes 4 to 259 are 256 `a`s decodes to code 1 and a 256-byte message; bytes 0 to 3 `0a 04 00 00` decode to code 1034 (`SQLITE_IOERR_FSYNC`, 10 + 4 · 256) and bytes `ff ff ff ff` to code −1; bytes 4 and 5 `c3 28` decode to `"sqlite: error text is not UTF-8"` and an all-zero payload to `"sqlite: no error text"`. Through the adapter: `prepare` of `select * from ` followed by 240 `a`s and `é` (`c3 a9`) fails with code 1 and the message `no such table: ` and the 240 `a`s, 255 bytes: SQLite's message is 257 bytes, and a cut at 256 would split the `é`. |
| **FL21** SQLite contention from two tasks (`Db` and `Stmt` are `send`) | a bind or column call that blocks a scheduler thread on the connection's mutex, or an error message replaced between the failing call and its read | Two tasks each hold a statement of one connection, one stepping `with recursive c(x) as (select 1 union all select x+1 from c where x < 10⁶) select count(*) from c` and the other binding and stepping `select ?1` 1000 times; both return their expected values (10⁶, and each bound value), and a third task with no SQLite call finishes while they run on a 1-thread scheduler. With `create table u(x unique)` holding 1, a step of `insert into u values (1)` in one task while the other task's statements succeed on the same connection returns `SqliteError(code: 2067, message: "UNIQUE constraint failed: u.x")` (`SQLITE_CONSTRAINT_UNIQUE`, 19 + 8 · 256). |
| **FL22** SQLite in a granted directory under contention | a lock released by a sibling's close, a second writer admitted, a stale `-shm` read, a read-only `Dir` that writes, or a sync error dropped | With `a.db` in a scratch `Dir`: two connections in one process both begin `immediate`; the second gets `SQLITE_BUSY` (5) at once. Closing a third connection to `a.db` while the first holds its write lock leaves the lock held: the second still gets 5. A second process does the same. Opening `a.db` through a read-only grant and running `insert` gives `SQLITE_READONLY` (8), and the directory's bytes are unchanged; with `a.db` in WAL mode, `open` through the read-only grant succeeds and its first `select` fails with `SQLITE_CANTOPEN` (14). A `-shm` file of 32 KiB of `0xFF` left by a killed process is truncated by the next first opener, which reads the database correctly. A hard link `b.db` to `a.db` makes `open(f, d, "a.db")` fail with code 14. |

## speedtest1

[tests/speedtest1](tests/speedtest1/main.hirsel) runs the `main` test set of SQLite's own
benchmark through the public API. Its law compares the hash of every result with the C
program's. [native.c](tests/speedtest1/native.c) builds that C program on the package's
archive and its open path, so the difference in time is the binding's cost. Case 200,
`VACUUM`, runs on neither side because the package refuses it. The other test sets are not
ported: `cte`, `fp`, `parsenumber`, `json`, `star`, `orm` and `app` time SQLite's own
functions over the same calls, `rtree` needs an extension this build lacks, and `trigger`,
`orindex` and `debug1` add no other calls.

## Package-context examples

```hirsel signatures sqlite/native
// native.hirsel, module native of package sqlite, marked foreign
pub fn open_memory(f: Foreign[sqlite.Sqlite], mut e: Bytes) -> Option[foreign.Ptr[sqlite.DbHandle]] waits
pub fn exec(f: Foreign[sqlite.Sqlite], db: foreign.Ptr[sqlite.DbHandle], sql: Bytes, mut e: Bytes) -> i32 waits
pub fn close(f: Foreign[sqlite.Sqlite], take db: foreign.Ptr[sqlite.DbHandle]) -> i32 waits
```

```hirsel in sqlite/native
// native.hirsel, marked foreign
pub fn version(f: Foreign[sqlite.Sqlite]) -> i32 { 3 }          // refused: FFI-2, a foreign function has no body
```

```hirsel
// in package app, which depends on sqlite
fn text(f: Foreign[sqlite.Sqlite], mut e: Bytes) { sqlite.native.errstr(f, 1, mut e) }   // refused: FFI-2, native is private to sqlite
```

```hirsel in sqlite/sqlite
// in module sqlite of package sqlite
fn later() -> fn(Foreign[Sqlite], i32, mut Bytes) { native.errstr }   // refused: FFI-2, a foreign function is only called
```

```hirsel
pub fn main(out: Stdout, db: Foreign[sqlite.Sqlite]) -> Result[(), sqlite.SqliteError] waits {
  let mut c = sqlite.open_memory(db)?
  sqlite.exec(mut c, "create table t (x integer)")?
  sqlite.close(take c)
}
```

```hirsel in sqlite/sqlite
// in the wrapper: copy a column of known size out through an exclusive loan
fn column(f: Foreign[Sqlite], s: foreign.Ptr[StmtHandle], i: u32, size: u64, mut out: Bytes) -> i64 waits {
  let mut e: Bytes = error_buffer()
  let start = list.len(out)
  list.fill(mut out, size, 0)
  native.column_copy(f, s, i, mut out, start, mut e)   // the length, or -1 with the error in e
}
```

```hirsel in sqlite/native
// native.hirsel, marked foreign
pub fn label(f: Foreign[sqlite.Sqlite], s: String) -> i32      // refused: FFI-5, String is not a foreign type
```

```hirsel signatures sqlite/sqlite
// in module sqlite of package sqlite
pub opaque type DbHandle
pub opaque resource type Db: send      // { f: Foreign[Sqlite], p: foreign.Ptr[DbHandle] }; drop calls native.close(d.f, d.p)
```

```hirsel in sqlite/sqlite
// in module sqlite of package sqlite
pub type Leak { p: foreign.Ptr[DbHandle] }                        // refused: FFI-6, a handle field outside a resource
```

```hirsel in sqlite/sqlite
// in module sqlite of package sqlite
pub fn raw(d: Db) -> foreign.Ptr[DbHandle] { d.p }                // refused: FFI-6, a handle in a pub signature
```

```hirsel signatures sqlite/sqlite
pub opaque type Sqlite
pub opaque type DbHandle
pub opaque type StmtHandle
pub type SqliteError { code: i32, message: String }
pub type Step = Row | Done
pub opaque resource type Db: send      // { f: Foreign[Sqlite], p: foreign.Ptr[DbHandle] }; drop calls native.close(d.f, d.p)
pub opaque resource type Stmt: send    // { f: Foreign[Sqlite], p: foreign.Ptr[StmtHandle] }; drop calls native.finalize(s.f, s.p)
pub fn open_memory(f: Foreign[Sqlite]) -> Result[Db, SqliteError] waits
pub fn exec(mut db: Db, sql: String) -> Result[(), SqliteError] waits
pub fn prepare(mut db: Db, sql: String) -> Result[Stmt, SqliteError] waits
pub fn bind_i64(mut s: Stmt, i: u32, v: i64) -> Result[(), SqliteError] waits
pub fn bind_f64(mut s: Stmt, i: u32, v: f64) -> Result[(), SqliteError] waits
pub fn bind_bytes(mut s: Stmt, i: u32, v: Bytes) -> Result[(), SqliteError] waits
pub fn bind_text(mut s: Stmt, i: u32, v: String) -> Result[(), SqliteError] waits
pub fn bind_null(mut s: Stmt, i: u32) -> Result[(), SqliteError] waits
pub fn step(mut s: Stmt) -> Result[Step, SqliteError] waits
pub opaque type Rows: send             // { count: u64, columns: u32, data: Bytes }
pub fn rows() -> Rows
pub fn collect(mut s: Stmt, mut out: Rows, max_bytes: u64) -> Result[(), SqliteError] waits
pub fn row_count(r: Rows) -> u64
pub fn row_kind(r: Rows, row: u64, column: u32) -> Kind
pub fn row_i64(r: Rows, row: u64, column: u32) -> Option[i64]
pub fn row_f64(r: Rows, row: u64, column: u32) -> Option[f64]
pub fn row_bytes(r: Rows, row: u64, column: u32) -> Option[View[Bytes]] in r
pub fn column_kind(mut s: Stmt, i: u32) -> Kind waits
pub fn column_i64(mut s: Stmt, i: u32) -> i64 waits
pub fn column_f64(mut s: Stmt, i: u32) -> f64 waits
pub fn column_bytes(mut s: Stmt, i: u32, mut out: Bytes) -> Result[(), SqliteError] waits
pub fn reset(mut s: Stmt) -> Result[(), SqliteError] waits
pub fn finalize(take s: Stmt) -> Result[(), SqliteError] waits
pub fn close(take db: Db) -> Result[(), SqliteError] waits
pub type Kind = Integer | Float | Text | Blob | Null
```

```hirsel signatures sqlite/native
// native.hirsel, module native of package sqlite, marked foreign
pub fn open_memory(f: Foreign[sqlite.Sqlite], mut e: Bytes) -> Option[foreign.Ptr[sqlite.DbHandle]] waits
pub fn exec(f: Foreign[sqlite.Sqlite], db: foreign.Ptr[sqlite.DbHandle], sql: Bytes, mut e: Bytes) -> i32 waits
pub fn prepare(f: Foreign[sqlite.Sqlite], db: foreign.Ptr[sqlite.DbHandle], sql: Bytes, mut e: Bytes) -> Option[foreign.Ptr[sqlite.StmtHandle]] waits
pub fn bind_i64(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], i: u32, v: i64, mut e: Bytes) -> i32 waits
pub fn bind_f64(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], i: u32, v: f64, mut e: Bytes) -> i32 waits
pub fn bind_blob(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], i: u32, v: Bytes, mut e: Bytes) -> i32 waits
pub fn bind_text(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], i: u32, v: Bytes, mut e: Bytes) -> i32 waits
pub fn bind_null(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], i: u32, mut e: Bytes) -> i32 waits
pub fn bind_queued(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], rewind: u32, binds: Bytes, mut e: Bytes) -> i32 waits
pub fn step(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], rewind: u32, numbers_as_text: u32, binds: Bytes, mut out: Bytes) -> i32 waits
pub fn collect(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], rewind: u32, binds: Bytes, max: u64, mut out: Bytes, mut e: Bytes) -> i32 waits
pub fn collect_now(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], rewind: u32, binds: Bytes, max: u64, mut out: Bytes, mut e: Bytes) -> i32
pub fn take_result(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], mut out: Bytes) -> i32 waits
pub fn column_i64(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], i: u32) -> i64 waits
pub fn column_f64(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], i: u32) -> f64 waits
pub fn column_copy(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], i: u32, mut out: Bytes, start: u64, mut e: Bytes) -> i64 waits
pub fn reset(f: Foreign[sqlite.Sqlite], s: foreign.Ptr[sqlite.StmtHandle], mut e: Bytes) -> i32 waits
pub fn finalize(f: Foreign[sqlite.Sqlite], take s: foreign.Ptr[sqlite.StmtHandle]) -> i32 waits
pub fn close(f: Foreign[sqlite.Sqlite], take db: foreign.Ptr[sqlite.DbHandle]) -> i32 waits
pub fn errstr(f: Foreign[sqlite.Sqlite], code: i32, mut e: Bytes)
```
