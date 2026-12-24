# SQLite package specification

The package `hirsel.ai/sqlite@1` is the acceptance consumer for Hirsel native archives. Its foreign
module `native` binds an **adapter**. This is the C file `hirsel_sqlite.c`, with its OS layer
(the mutexes and the memory VFS) in `hirsel_sqlite_os.c` and `hirsel_sqlite_os.h`, compiled
together with the SQLite amalgamation into one static archive per target. The adapter is the audited
code: it calls the SQLite API and gives each call the FFI-5 shape. The interface is
`pub opaque type Sqlite {}` in module `sqlite`, and the kinds are `DbHandle` and `StmtHandle`
there. Its archive rows are `x86_64-unknown-linux-gnu`, `aarch64-unknown-linux-gnu` and
`aarch64-apple-darwin`.

The [SQLite build script](build.sh) owns the archive recipe.
The [native laws](native_laws.c) check the adapter.

`SQLITE_THREADSAFE=1` (serialized) is chosen because tasks move between threads, helpers are
threads, and a statement and its connection are separate handles that two tasks may use at
once. Under `SQLITE_OS_OTHER=1` that setting alone selects SQLite's no-op mutex, so the adapter
supplies real ones. Once per process, with `pthread_once`, it calls
`sqlite3_config(SQLITE_CONFIG_MUTEX, &m)`, where `m` implements the `sqlite3_mutex_methods`
over `pthread_mutex_t`, with `PTHREAD_MUTEX_RECURSIVE` for `SQLITE_MUTEX_RECURSIVE` and the
static mutexes allocated once, and then `sqlite3_initialize()`. It keeps the first result
that is not `SQLITE_OK`, or `SQLITE_OK`, in a process global, and every open returns that code
without opening when it is not `SQLITE_OK`. SQLite then serializes any two calls on one
connection. Because a call on one connection may wait for another on that mutex, every
public function that passes a handle is `waits` (below), so no other task is held up by it.
When the adapter reads an error message after a call on a live connection, it holds
`sqlite3_db_mutex` across the failing call and `sqlite3_errmsg`, so another call on the same
connection cannot replace the message in between. It never holds that mutex across a call
that can free the connection.

**OS layer and ambient state.** With `SQLITE_OS_OTHER` the adapter supplies `sqlite3_os_init`
and `sqlite3_os_end`, and it registers its VFSes itself. SQLite gets no ambient input:

- `xRandomness` fills its buffer with zero bytes. SQLite's PRNG then always starts from the
  same seed, so SQL `random()` and `randomblob()` are a fixed sequence, not a source of
  randomness. A program that needs random bytes binds bytes from `Random`.
- `xCurrentTime` and `xCurrentTimeInt64` return `SQLITE_ERROR`, so `'now'` in a date
  function gives `NULL`. `SQLITE_OMIT_LOCALTIME` removes the `localtime` and `utc` modifiers,
  which would read the host's time zone through libc, so they give `NULL` too. A program that
  needs the time binds a value from `Clock`.
- No busy handler is installed, so a busy database returns `SQLITE_BUSY` at once. The memory
  VFS's `xSleep` returns at once, having slept 0 microseconds. The Directory VFS's `xSleep`
  sleeps the requested microseconds with `nanosleep` and returns them: SQLite calls it during its finite WAL read retry before returning
  `SQLITE_PROTOCOL`, and it holds up only the calling task (FFI-7). File locks stay
  nonblocking.
- `xDlOpen` and the other loader hooks are null.
- **The authorizer.** Right after a connection opens, the adapter installs, with
  `sqlite3_set_authorizer`, an authorizer that returns `SQLITE_DENY` for `SQLITE_ATTACH` and
  `SQLITE_DETACH` whatever their arguments, and for `SQLITE_PRAGMA` whose name is, in any
  case, `temp_store_directory`, `data_store_directory`, `soft_heap_limit` or
  `hard_heap_limit`, the pragmas that read or change process globals, and for
  `busy_timeout` with a value, which would install a sleeping busy handler (reading it is
  allowed); it allows everything else. If installing it fails, the open closes the connection and fails with that code. A
  computed attach name is denied too. `VACUUM` and `VACUUM INTO` attach a database internally
  through the same authorizer, so both fail with `SQLITE_AUTH` (23) when they are stepped. The
  null-name files SQLite opens are the adapter's in-memory files and never read
  `sqlite3_temp_directory`.
- **Untrusted schema.** Every open, in memory or in a `Dir`, then sets
  `SQLITE_DBCONFIG_TRUSTED_SCHEMA` to 0 and reads it back; if the call fails or the value is
  not 0, the open closes the connection and fails, so a database file's schema cannot run
  functions or virtual tables that are not marked innocuous.

**The control record.** A `DbHandle`'s pointer is the adapter's control record, not the
`sqlite3 *`: it holds the connection, a reference count and, the connection's VFS
context. A `StmtHandle`'s pointer is a statement record holding the `sqlite3_stmt *`, a
pointer to its connection's control record, the statement's column count and its **row
state**. A connection's count is one for its `DbHandle` and one for each statement prepared on
it. `close` drops the `DbHandle`'s count, and `finalize` calls `sqlite3_finalize`, reads
its code, and then drops the statement's count. When a count reaches zero, the adapter calls
`sqlite3_close` on the connection, which has no statement left, so it is never busy, and
frees the record. So a statement may outlive its connection's `close`: the connection stays
open, every later call on the statement is a valid C call on a live connection, and no
SQLite zombie connection is ever made. A release reports only a code. The message for it
comes from `sqlite3_errstr(code)`, which reads no connection, through the native function
`errstr` below.

## In-memory databases

The only VFS is `hirsel-none`. Its `xOpen` refuses every name with `SQLITE_CANTOPEN`, its
`xAccess` reports every name as absent, and its `xDelete` returns `SQLITE_IOERR_DELETE`. A
connection is opened with `sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE |
SQLITE_OPEN_CREATE | SQLITE_OPEN_EXRESCODE, "hirsel-none")`, with no URI flag. When it fails
with a non-null `db`, the adapter copies `sqlite3_errmsg(db)` into the error buffer and then
calls `sqlite3_close(db)` once. Temporary storage is in memory (`SQLITE_TEMP_STORE=3`).

The public API, in module `sqlite`:

The foreign module `native`, prefix `hsq_`, has exactly these functions. Every one is `waits`
except `errstr` and `collect_now`, and every `e` is an error buffer:

- **Contract.** Every public function that passes a handle is `waits`, `bind_` and `column_`
  included: under the serialized mutex a call can wait for a long query on another statement
  of its connection, and a `waits` call holds up only its own task. `Db` and `Stmt` are `send`,
  so two tasks may each hold a statement of one connection; their calls are serialized by
  SQLite, and neither holds up a third task. A statement call passes the statement's
  handle only, and the adapter reaches the connection through the statement record.
- **Calls into C.** A call made while the run has another task costs a hand-off to a helper
  thread. A program whose root is its only task makes the call on its own thread, which is far
  cheaper; FFI-7 gives the exact conditions. For the first case, `step` carries what
  surrounds it: the reset and binds the statement is owed go in with it, and the row comes
  back with it. A bind, a `reset` after `Done` and a column read served from the row make no
  call, and so are not cancellation points; `step` always is one. A step never reads past
  the row it returns, so a statement holds its locks no longer than SQLite does, and no
  later row is computed before it is asked for.
  `collect` makes one call for a whole result, or two when the result is larger than the room
  that the wrapper gave it, so beside other tasks a result of N rows costs one or two
  hand-offs, not N + 1. A short read costs none:
- **Short reads.** `collect_now` does what `collect` does on the scheduler's own thread, since
  a hand-off costs more than most point queries. It is not `waits`, so it must be bounded and
  must not block (FFI-7). It does not guess that a run is short: it stops the run and returns
  0 where the run would wait or grow long, and the wrapper then calls `collect`, which starts
  from the beginning. Giving up changes nothing that a program can observe. The wrapper checks
  for a cancellation first, so `collect` stays a cancellation point.

  The wrapper tries it only when the statement's last `collect` said to: the database is in a
  directory, the statement only reads, no transaction is open, and the run took at most 4000
  steps, where a step is one of SQLite's virtual machine and a page found in the cache counts
  as four. A pragma never qualifies, nor does a statement that calls `like`, `glob`, `instr`,
  `replace`, `trim`, `ltrim`, `rtrim` or `json_patch`, whose time is a product of two lengths,
  or `random` or `randomblob`, whose next value a stopped run would use up.

  The run gives up when another task is in the connection, when it needs a page that is in
  neither SQLite's cache nor the system's (`preadv2` with `RWF_NOWAIT`; on macOS any file
  read), after 16 reads of a file, after 4000 steps, for a value or a result over 65536 bytes or
  over the room it was given, when the schema has changed, when it has to look for a hot
  journal, which every read does without a write-ahead log, when it must open or map a file, and
  for any error. After a statement has given up n times in a row it is not tried for 2ⁿ
  runs, at most 256. Once the short reads of a connection add up to 16000 steps, the next
  `collect` waits, so that a task that only queries does not hold up the others.
- **SQL text.** `exec` and `prepare` pass `sql` as an immutable loan of exactly its bytes, and
  the adapter never calls a SQLite routine that reads to a terminator (`sqlite3_exec`
  included). Before C runs, the wrapper refuses a `sql` that holds a zero byte with
  `SqliteError(code: 1, message: "sqlite: SQL holds a zero byte")` and one longer than
  the [SQLite signed C length field](https://www.sqlite.org/c3ref/prepare.html) can represent with
  `SqliteError(code: 18, message: "sqlite: SQL is too long")`
  (`SQLITE_TOOBIG`); the adapter makes the same two checks and returns the same codes. `exec`
  loops `sqlite3_prepare_v3(db, p, n, 0, &st, &tail)` over the remaining bytes: it steps each
  statement to `SQLITE_DONE`, finalizes it, and goes on from `tail` until no bytes remain; a
  null statement, from whitespace or comments, is skipped. The first error ends the loop with
  its code. `prepare` prepares the first statement the same way, but with
  `SQLITE_PREPARE_PERSISTENT`, since the statement it returns is held and reused, and then
  prepares the rest:
  if the rest is not empty of statements, it finalizes both and fails with
  `SqliteError(code: 1, message: "sqlite: prepare takes one statement")`. A `sql` with no
  statement at all fails with `SqliteError(code: 1, message: "sqlite: no statement")`, so
  `prepare` never returns a statement record over a null `sqlite3_stmt *`.
- **Indexes and lengths.** A parameter index is 1 or more and a column index is less than the
  statement's column count. The wrapper checks both before C runs: a bind index of 0 or above
  the [SQLite signed C index](https://www.sqlite.org/c3ref/bind_blob.html) can represent gives
  `SqliteError(code: 25, message: "sqlite: parameter index out of range")`
  (`SQLITE_RANGE`). Bytes and text are bound with `sqlite3_bind_blob64` and
  `sqlite3_bind_text64` with the `uint64_t` length and `SQLITE_TRANSIENT`, so SQLite copies
  them before the bind returns and keeps no loaned pointer, and a length SQLite does not take
  comes back as its own `SQLITE_TOOBIG`. No length or index is cast to `int` without a check.
- **Queued binds.** A bind waits for the next step only when SQLite is certain to take it: the
  statement is ready, the index is at most the parameter count from `prepare`, and the value
  with its 16-byte head fits in 4096 bytes. When the queue would pass 4096 bytes,
  `bind_queued` applies it first. Any other bind first applies the queue and then calls C
  itself, so `SQLITE_RANGE`, `SQLITE_MISUSE` on a statement that is not reset and
  `SQLITE_TOOBIG` come back from the bind that earned them. Only running out of memory while
  copying a queued value is reported later, by the call that applies it. `step` then returns
  that code negated without stepping, and the wrapper keeps the whole queue, so a retry
  binds everything again.
- **Row state.** The statement record's row state is `none` after `prepare`, `reset` and a step
  that does not return `SQLITE_ROW`, and `row` after a step that does. The wrapper's `Stmt`
  keeps its own state in a private field, with the column and parameter counts that `prepare`
  writes to the start of `e`. After `SQLITE_DONE` SQLite has halted the statement and released
  its locks, so `reset` only records that the next call must rewind it; after a row or an
  error `reset` calls C. A `column_` call with no current row fails before C with
  `fail("sqlite: no current row")`, and one whose index is not below the column count fails
  with `fail("sqlite: column index out of range")`, so SQLite's undefined column reads are
  never reached. The adapter checks both again.
- **Rows.** `step` writes the row to `out`: a 24-byte little-endian cell for each column, then
  the bytes the cells point at. A cell holds the 64 bits of an integer or a float, the offset
  and length of the bytes, the kind, and whether the bytes are present (2), only sized (1) or
  neither (0). Text and blobs are present when they fit in `out`. The wrapper starts with the
  260 bytes of `prepare`'s error buffer, or the cells alone if they need more, and adds room,
  up to 4096 bytes, when a value it had to fetch would have fit. Text that needs conversion
  from UTF-16 is not sized. An error uses `out` as its error buffer.
- **Collected results.** `collect` runs a statement from its start to its end while C holds the
  connection's mutex, and then resets it. No row is handed out before the last one is computed
  and the statement's locks are released, so a write made after `collect` is never missing
  from, or mixed into, rows still to be read. A statement on a row is reset by its own call
  first. Queued binds behave as they do in `step`.

  `Rows` holds one buffer: a 16-byte little-endian value for each column of each row from the
  front, and the text and blobs from the back. A value holds the 64 bits of an integer or a
  float, or how far before the end of the buffer its bytes start, then the length and the
  kind. `max_bytes` limits the bytes used from both ends together. A result that needs more
  gives `SqliteError` with code 18 (`SQLITE_TOOBIG`). No result is ever cut short. As with
  `reset`, ending a statement at the limit keeps the changes it made, and an error of that
  commit takes the place of code 18. After any error, `Rows` holds no rows and the statement is
  reset; only a queued bind that failed leaves the statement as it was.

  The wrapper gives C the room `Rows` already has, and at least 4096 bytes or a quarter more
  than the statement's last result, within `max_bytes`. When that is too small, C goes on in an
  allocation of its own, no larger than `max_bytes`, and returns 100. The wrapper then adds
  exactly the missing room, which is charged as any `Bytes` is, and `take_result` copies the
  result and frees the allocation. The next `collect` or the statement's release frees one
  that was not taken.

  `row_kind`, `row_i64`, `row_f64` and `row_bytes` read `Rows` without a call into C. They
  convert nothing: a value of another kind is `None`. A row or column out of range fails with
  `fail("sqlite: row index out of range")` or `fail("sqlite: column index out of range")`.
- **Column values.** The kind comes from `sqlite3_column_type` before any conversion, so it is
  the stored one. `column_i64` of an integer, `column_f64` of a float and `column_bytes` of
  present bytes come from the row; any other read calls C for SQLite's own conversion.
  `column_bytes` appends the column's bytes to `out`: it adds room with `list.fill`, for the
  length in the cell or 32 bytes when there is none, and `column_copy` takes the kind first,
  calls `sqlite3_column_blob` (or `_text` for text) and then `sqlite3_column_bytes`, and
  returns the length, having written the bytes at `start` if they fit. If they did not, the
  wrapper calls again with that length. When the pointer is null for a non-empty value, or the
  conversion ran out of memory (`sqlite3_errcode` is `SQLITE_NOMEM` under the connection's
  mutex), `column_copy` returns −1 with the error in `e`, and `column_bytes` returns that error
  with `out` unchanged. Once a statement has read a number as bytes, its later rows carry the
  text of every number. All of this runs while the task holds `mut s`, so no other call on the
  statement runs in between. An empty blob and `NULL` are told apart by `column_kind`.
- **Errors.** `SqliteError` carries the extended result code and the message.
  The adapter truncates the message at a UTF-8 character boundary within
  `sqlite_error_text_max_bytes`. It reports `"sqlite: error text is not UTF-8"`
  for invalid UTF-8 and `"sqlite: no error text"` for an empty message. A release
  with a nonzero result uses `sqlite3_errstr` for its message after release.

  Except for releases, a fallible adapter function takes an error buffer `mut e: Bytes`.
  It requires room for a little-endian `i32` followed by `sqlite_error_text_max_bytes`
  message bytes. The wrapper supplies a zero-filled buffer. On failure the adapter
  writes the code and message, leaving the unused suffix zero. It writes nothing if the
  buffer is too short. An `i32` return carries the code directly. When `open_memory` or
  `prepare` returns `None`, the wrapper reads the code from the buffer. It reads the
  message through the first zero byte or the end of the buffer.
- **Release.** `close` and `finalize` release through the control record (above). Each
  consumes its handle whatever it returns (FFI-6). The public `close` and `finalize` end their
  resource by a whole destructure, so its finalizer does not run
  ([FAIL-11](https://github.com/hirsel-lang/hirsel/blob/main/docs/spec/failure.md#fail-11-resources)), and then issue the release as their next call, with
  nothing fallible in between; the error buffer comes after:

  ```hirsel unbuilt
  pub fn close(take db: Db) -> Result[(), SqliteError] waits {
    let Db(f: f, p: p) = take db          // db ends without its finalizer
    let rc = native.close(f, p)            // a release: not cancelled, allocates nothing
    if rc == 0 { Ok(()) } else { Error(release_error(f, rc)) }
  }
  ```

  A `Db` or `Stmt` dropped without these is released by its finalizer, and the result is
  discarded. A finalizer that fails or is abandoned leaves the release to the run (FFI-6).
- **A refused admission.** A function that receives a new handle builds its resource as its
  next step, with nothing fallible in between. When a `Db` or `Stmt` literal returns
  `Error((c, (f, p, ...)))`, the wrapper releases `p` with `native.close` or `native.finalize`.
  It then returns `Error(SqliteError(code: 7, message: "sqlite: no capacity for the handle"))`,
  where 7 is `SQLITE_NOMEM`.
- **Native bounds.** A query's native time and SQLite's heap are not charged (FFI-7).

## Databases in a granted directory

Persistent databases use a granted `Dir`. Every file that SQLite opens, deletes
or checks for the database goes through that directory: the database, its rollback journal,
its WAL and its `-shm`. Temporary files never reach a directory.

- **Directory ABI.** A foreign parameter `d: Dir` passes to C two parameters,
  `int d_fd, uint32_t d_flags`; its ABI text is `dir`. `d_fd` is a new `O_RDONLY |
  O_DIRECTORY | O_CLOEXEC` descriptor for the directory, which can be synced, and which the
  callee owns from then on and must close exactly once. Bit 0 of `d_flags` is set when the
  `Dir` permits writing. This is the one descriptor transfer in the ABI. A `Dir` made by
  virtual construction, or by the model world, has no descriptor, and the call fails in
  FFI-6's preflight with `Fail("foreign call needs a host Dir")`, before any handle is marked.
  The run makes the descriptor at the call's issue. A failure to make it, such as the
  descriptor table being full, is delivered as `d_fd = -1`, and the callee returns its own
  error.
- **API.** `pub fn open(f: Foreign[Sqlite], d: Dir, name: String) -> Result[Db, SqliteError]
  waits`, over `native.open(f, d, name: Bytes, mut e) -> Option[foreign.Ptr[DbHandle]] waits`.
  `name` is nonempty and at most `sqlite_leaf_max_bytes` bytes. It uses only
  `A`–`Z`, `a`–`z`, `0`–`9`, `.`, `_` and `-`. It does not start
  with `.`, and it does not end with `-journal`, `-wal` or `-shm`. Any other name gives
  `SqliteError(code: 14, message: "sqlite: name is not one leaf in the directory")`
  (`SQLITE_CANTOPEN`) before C runs. A read-only `Dir` opens with `SQLITE_OPEN_READONLY`.
- **One VFS per connection.** For each `open`, the adapter makes a **VFS context** holding the
  root descriptor, whether it may write, and the database's leaf name, and registers a VFS of
  its own, named `hirsel-dir-<n>` with `n` a process counter, whose `pAppData` is that context.
  It passes that name to `sqlite3_open_v2`. Every method finds the root, its rights and the
  database through `pAppData`, never through a pathname, so two opens with one leaf under two
  grants can never use each other's root. `xFullPathname` returns `/` and the leaf. The context
  belongs to the control record: after the connection's `sqlite3_close` returns, the adapter
  unregisters the VFS and closes the root descriptor, once, whether or not any file ever
  opened. If the open fails, it does the same right after its `sqlite3_close`.
- **Names.** A name SQLite passes to `xOpen`, `xAccess` or `xDelete` is admitted only when it is
  `/` and exactly the context's leaf, or that leaf followed by exactly `-journal`, `-wal` or
  `-shm`, and its open flags' file kind matches: `SQLITE_OPEN_MAIN_DB` for the leaf,
  `MAIN_JOURNAL` for `-journal` and `WAL` for `-wal`. Every other name and kind gives
  `SQLITE_CANTOPEN` (`SQLITE_IOERR_DELETE` for a delete, absent for an access), a
  super-journal open (`SQLITE_OPEN_SUPER_JOURNAL`) and every name read from a journal on disk
  included, so recovery that names any other file fails and never escapes the directory.
  `xOpen` acts through `openat2(root, leaf, RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS |
  RESOLVE_NO_MAGICLINKS)`, `xAccess` through the same `openat2` with `O_PATH` and an `fstat`,
  never `faccessat`, and `xDelete` through `unlinkat` on the root. Only regular files are
  opened, and the main database is refused with `SQLITE_CANTOPEN` when its link count is not 1,
  because SQLite finds a database's journal by its name and two names of one file would have
  two journals. A null-name open, which SQLite makes for temporary and sort files that
  `SQLITE_TEMP_STORE=3` did not keep in memory, gets an in-memory file of the adapter, never a
  host file. A rename of the directory while it is open does not move the descriptor.
- **Read-only.** In a context that may not write, every `xOpen` that asks for
  `SQLITE_OPEN_READWRITE` or `SQLITE_OPEN_CREATE` gives `SQLITE_CANTOPEN` before any system
  call, with no read-only retry (SQLite's own Unix VFS retries; this one does not); files are
  opened `O_RDONLY`; `xDelete` gives `SQLITE_IOERR_DELETE`; and `xShmMap` gives
  `SQLITE_IOERR_SHMOPEN`. SQLite opens a WAL only with `SQLITE_OPEN_READWRITE |
  SQLITE_OPEN_CREATE`, so a WAL database cannot be read through a read-only `Dir`: its
  first statement fails with `SQLITE_CANTOPEN`, and `open` itself succeeds, because SQLite
  reads nothing until then. A rollback database can be read.
- **File methods.** Offset reads that zero-fill short reads, writes, `ftruncate`, `fsync` for
  `xSync`, and `SQLITE_NOTFOUND` for unhandled file controls. After creating or deleting a
  journal or WAL, the adapter calls `fsync` on the root descriptor, and an error of any
  `fsync` is returned as `SQLITE_IOERR_FSYNC` or `SQLITE_IOERR_DIR_FSYNC`, never dropped. On a
  failed open `pMethods` stays null after the partial state is cleaned.
- **Locks.** The five lock levels use open file description locks (`F_OFD_SETLK` with
  `F_RDLCK`, `F_WRLCK` and `F_UNLCK` over SQLite's own byte ranges: the pending byte, the
  reserved byte and the shared range), never `F_SETLK` and never a waiting form. An OFD lock
  belongs to its own open file, so two connections in one process exclude each other exactly
  as two processes do, and closing one connection's descriptor never releases another's
  locks. A lock that is held elsewhere gives `SQLITE_BUSY` at once.
- **WAL index.** Each connection opens the `-shm` of its leaf under the same root through
  `openat2`, maps each region it is asked for with `MAP_SHARED`, and locks with `F_OFD_SETLK`
  on its own descriptor over SQLite's shm lock slots, so two connections, in one process or
  two, see one WAL index and exclude each other. An opener first queries the dead-man byte
  (offset 128 of the `-shm` file, as in the
  [SQLite Unix VFS](https://sqlite.org/src/file?name=src/os_unix.c)) with `F_OFD_GETLK`, as SQLite's
  `unixLockSharedMemory` does. If another descriptor holds it shared, the opener is admitted
  without truncating. If one holds it exclusive, the open gives `SQLITE_BUSY`, because that
  first opener may have died before its truncation finished, and SQLite retries. If it is
  free, the opener takes it exclusive (`SQLITE_BUSY` if it loses that race) and truncates the
  file to zero, so a stale index from a crash is never read. Every admitted opener then holds
  the byte shared. To extend the file for a new region, the adapter writes the last byte of
  each new `sqlite_shm_allocation_page_bytes`-byte allocation unit before mapping, so the file's size
  never runs ahead of the pages written: a full disk gives `SQLITE_IOERR_SHMSIZE` there, before
  the region is mapped, rather than `SIGBUS` on a later store. Like SQLite's, this does not
  make every later fault of the mapping impossible. `xDeviceCharacteristics` reports 0, so
  `SQLITE_IOCAP_POWERSAFE_OVERWRITE` stays clear for an arbitrary granted directory. `xShmBarrier` is a sequentially
  consistent fence. `xShmUnmap` unmaps, closes, and with its delete flag, which SQLite passes
  only when this connection is the last one, removes the `-shm` with `unlinkat` on the root.
- **Durability.** A commit is durable as SQLite's own contract makes it, over `xSync` that
  really syncs and the directory syncs above. The sync barriers are SQLite's, not
  `host.sync`'s, and a SQLite database is not the store's durability contract
  ([CAP-9](https://github.com/hirsel-lang/hirsel/blob/main/docs/spec/capabilities.md#cap-9-recording-is-outside-the-program)). It holds for a database
  opened always by one leaf name, from any number of connections and processes.
- **Refused selection.** URI filenames are off globally (`SQLITE_USE_URI=0`, no
  `SQLITE_CONFIG_URI`) and in every open, so `file:` and `vfs=` have no meaning and name a
  leaf, which the leaf rule refuses. The authorizer denies `ATTACH` and `DETACH`, so `VACUUM`
  and `VACUUM INTO` fail with `SQLITE_AUTH`.

## Settings

| Setting | Default | Owner |
|---|---|---|
| `sqlite_leaf_max_bytes` | 200 bytes | SQLite directory API |
| `sqlite_error_text_max_bytes` | 256 bytes | SQLite adapter |
| `sqlite_shm_allocation_page_bytes` | 4096 bytes | SQLite WAL index |

SQLite cancellation via `sqlite3_interrupt`, progress-handler budgets and a heap limit are deferred.

## Prepared transaction batches

`prepare_batch(mut db, statements)` prepares a reusable set of single statements
on one connection. Transaction control, savepoints and pragmas are refused.
`enqueue(mut batch, index, parameters)` selects a zero-based statement and
copies one value per SQLite parameter slot, starting with slot 1. Bind values
are `IntValue`, `FloatValue`, `TextValue`, `BlobValue` and `NullValue`.

`run_batch(mut batch, max_bytes)` drains the queue, including on error. It
reserves max_bytes for all collected rows together, measured as for `collect`,
plus 288 bytes per command. One waiting foreign call holds the connection
mutex from BEGIN IMMEDIATE through COMMIT or rollback. The caller must be
outside a transaction. A busy BEGIN leaves any existing transaction alone.

Success returns one result per command in order. Each success contains
`rows` (including RETURNING) and `changes` (direct changes, zero for a read).
A constraint error returns its extended code and message in that position.
A constraint that rolls back the transaction or advances SQLite's total
change counter (for example a partial INSERT OR FAIL) aborts the batch.
Any other failure, including parameter mismatch, excess output and deferred
constraints at commit, rolls back the batch and returns no outcomes.

Cancellation may remove queued work. Once a helper starts, it finishes the
transaction before the task observes cancellation. A cancelled call can
therefore have committed the whole batch. Do not retry it blindly.
