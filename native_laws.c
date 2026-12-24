#define _GNU_SOURCE
#include "native.h"
#include "sqlite3.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { WAL_REGION = 32768, DEADMAN = 128 };
static const uint8_t leaf[] = "law.db";
static const char sidecar[] = "law.db-shm";
static uint8_t error[260];
static sqlite3 *opened;

static int capture_db(sqlite3 *db, char **message, const sqlite3_api_routines *api) {
    (void)message; (void)api;
    opened = db;
    return SQLITE_OK;
}

static void *open_directory(int dir) {
    int fd = dup(dir);
    assert(fd >= 0);
    void *handle = hsq_open(fd, 1, leaf, sizeof leaf - 1, error, sizeof error);
    assert(handle && opened);
    return handle;
}

static sqlite3_file *database_file(void) {
    sqlite3_file *file = NULL;
    assert(sqlite3_file_control(opened, "main", SQLITE_FCNTL_FILE_POINTER, &file) == SQLITE_OK);
    return file;
}

static struct flock deadman(short type) {
    return (struct flock){.l_type = type, .l_whence = SEEK_SET, .l_start = DEADMAN, .l_len = 1};
}

static void signal_peer(int fd) {
    assert(write(fd, "!", 1) == 1);
}

static void wait_for_peer(int fd) {
    char c;
    assert(read(fd, &c, 1) == 1);
}

static int release_peer = -1;
static int peer_released = -1;
extern int __real_fcntl(int fd, int command, ...);

int __wrap_fcntl(int fd, int command, ...) {
    assert(command == F_OFD_GETLK || command == F_OFD_SETLK);
    va_list args;
    va_start(args, command);
    struct flock *lock = va_arg(args, struct flock *);
    va_end(args);
    short requested = lock->l_type;
    int rc = __real_fcntl(fd, command, lock);
    int saved_errno = errno;
    if (release_peer >= 0 && lock->l_start == DEADMAN && requested == F_WRLCK &&
        ((command == F_OFD_GETLK && rc == 0 && lock->l_type == F_WRLCK) ||
         (command == F_OFD_SETLK && rc == -1 && saved_errno == EAGAIN))) {
        // Release the peer after the kernel reports exclusive contention.
        signal_peer(release_peer);
        wait_for_peer(peer_released);
        release_peer = -1;
    }
    errno = saved_errno;
    return rc;
}

static void lock_case(int dir, sqlite3_file *file, short type) {
    int fd = openat(dir, sidecar, O_CREAT | O_RDWR | O_TRUNC, 0600);
    assert(fd >= 0);
    if (type != F_WRLCK) assert(write(fd, "index", 5) == 5);
    assert(close(fd) == 0);

    int to_peer[2], from_peer[2];
    assert(pipe(to_peer) == 0 && pipe(from_peer) == 0);
    pid_t peer = fork();
    assert(peer >= 0);
    if (peer == 0) {
        close(to_peer[1]);
        close(from_peer[0]);
        fd = openat(dir, sidecar, O_RDWR);
        assert(fd >= 0);
        struct flock lock = deadman(type);
        assert(__real_fcntl(fd, F_OFD_SETLK, &lock) == 0);
        signal_peer(from_peer[1]);
        wait_for_peer(to_peer[0]);
        assert(close(fd) == 0);
        signal_peer(from_peer[1]);
        _exit(0);
    }
    close(to_peer[0]);
    close(from_peer[1]);
    wait_for_peer(from_peer[0]);
    if (type == F_WRLCK) {
        release_peer = to_peer[1];
        peer_released = from_peer[0];
    }
    void volatile *page = NULL;
    int rc = file->pMethods->xShmMap(file, 0, WAL_REGION, 0, &page);
    if (type != F_WRLCK || release_peer >= 0) {
        signal_peer(to_peer[1]);
        wait_for_peer(from_peer[0]);
    }
    release_peer = -1;
    close(to_peer[1]);
    close(from_peer[0]);
    int status;
    assert(waitpid(peer, &status, 0) == peer && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(page == NULL);
    if (type == F_WRLCK) {
        assert(rc == SQLITE_BUSY);
        assert(file->pMethods->xShmMap(file, 0, WAL_REGION, 0, &page) == SQLITE_OK);
    } else {
        assert(rc == SQLITE_OK);
    }
    fd = openat(dir, sidecar, O_RDWR);
    assert(fd >= 0);
    struct flock lock = deadman(F_WRLCK);
    assert(__real_fcntl(fd, F_OFD_GETLK, &lock) == 0 && lock.l_type == F_RDLCK);
    struct stat st;
    assert(fstat(fd, &st) == 0 && st.st_size == (type == F_RDLCK ? 5 : 0));
    assert(close(fd) == 0);
    assert(file->pMethods->xShmUnmap(file, 1) == SQLITE_OK);
}

static void deadman_openers(int dir) {
    void *handle = open_directory(dir);
    sqlite3_file *file = database_file();
    lock_case(dir, file, F_UNLCK);
    lock_case(dir, file, F_RDLCK);
    lock_case(dir, file, F_WRLCK);
    assert(hsq_close(handle) == SQLITE_OK);
}

static void allocation(int dir) {
    void *handle = open_directory(dir);
    sqlite3_file *file = database_file();
    struct statvfs fs;
    assert(fstatvfs(dir, &fs) == 0);
    assert(fs.f_bavail * fs.f_frsize >= WAL_REGION && fs.f_bavail * fs.f_frsize <= 65536);
    int filler = openat(dir, "filler", O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(filler >= 0);
    assert(fallocate(filler, 0, 0, fs.f_bavail * fs.f_frsize - WAL_REGION / 2) == 0);

    void volatile *page = NULL;
    assert(file->pMethods->xShmMap(file, 0, WAL_REGION, 1, &page) == SQLITE_IOERR_SHMSIZE);
    assert(page == NULL);
    struct stat st;
    assert(fstatat(dir, sidecar, &st, 0) == 0);
    assert(st.st_size > 0 && st.st_size < WAL_REGION && st.st_size == st.st_blocks * 512);

    assert(close(filler) == 0 && unlinkat(dir, "filler", 0) == 0);
    assert(file->pMethods->xShmMap(file, 0, WAL_REGION, 1, &page) == SQLITE_OK && page);
    for (int offset = 0; offset < WAL_REGION; offset += 4096)
        ((volatile unsigned char *)page)[offset] = 1;
    assert(file->pMethods->xShmUnmap(file, 1) == SQLITE_OK);
    assert(hsq_close(handle) == SQLITE_OK);
}

static void check_trusted_schema(void *handle) {
    assert(handle && opened);
    int trusted = -1;
    assert(sqlite3_db_config(opened, SQLITE_DBCONFIG_TRUSTED_SCHEMA, -1, &trusted) == SQLITE_OK);
    assert(trusted == 0);
    assert(hsq_close(handle) == SQLITE_OK);
}

static void trusted_schema_memory(int dir) {
    (void)dir;
    check_trusted_schema(hsq_open_memory(error, sizeof error));
}

static void trusted_schema_directory(int dir) {
    check_trusted_schema(open_directory(dir));
}

static void persistent_statements(int dir) {
    (void)dir;
    void *handle = hsq_open_memory(error, sizeof error);
    assert(handle && opened);
    static const uint8_t sql[] = "select 1";
    int hits, high;
    assert(sqlite3_db_status(opened, SQLITE_DBSTATUS_LOOKASIDE_HIT, &hits, &high, 1) == SQLITE_OK);
    void *statement = hsq_prepare(handle, sql, sizeof sql - 1, error, sizeof error);
    assert(statement);
    assert(sqlite3_db_status(opened, SQLITE_DBSTATUS_LOOKASIDE_HIT, &hits, &high, 1) == SQLITE_OK);
    assert(high == 0);
    assert(hsq_finalize(statement) == SQLITE_OK);
    assert(hsq_exec(handle, sql, sizeof sql - 1, error, sizeof error) == SQLITE_OK);
    assert(sqlite3_db_status(opened, SQLITE_DBSTATUS_LOOKASIDE_HIT, &hits, &high, 0) == SQLITE_OK);
    assert(high > 0);
    assert(hsq_close(handle) == SQLITE_OK);
}

static void powersafe_overwrite(int dir) {
    void *handle = open_directory(dir);
    sqlite3_file *file = database_file();
    assert((file->pMethods->xDeviceCharacteristics(file) & SQLITE_IOCAP_POWERSAFE_OVERWRITE) == 0);
    assert(hsq_close(handle) == SQLITE_OK);
}

static void wal_sleep(int dir) {
    void *handle = open_directory(dir);
    sqlite3_vfs *vfs = NULL;
    assert(sqlite3_file_control(opened, "main", SQLITE_FCNTL_VFS_POINTER, &vfs) == SQLITE_OK);
    assert(vfs->xSleep(vfs, 1000) == 1000);
    sqlite3_vfs *memory = sqlite3_vfs_find("hirsel-none");
    assert(memory && memory->xSleep(memory, 1000) == 0);
    static const uint8_t sql[] = "pragma busy_timeout = 1000";
    assert(hsq_exec(handle, sql, sizeof sql - 1, error, sizeof error) == SQLITE_AUTH);
    static const uint8_t query[] = "pragma busy_timeout";
    assert(hsq_exec(handle, query, sizeof query - 1, error, sizeof error) == SQLITE_OK);
    assert(hsq_close(handle) == SQLITE_OK);
}

// Set while hsq_collect_now runs. Nothing it calls may then wait.
static int nowait;
// What a read that must not wait reports: what the kernel does, a page that is not in
// memory, a part of it, or Linux 5.9's 0.
static enum { AS_IS, ABSENT, PART, ZERO } cached;

#define MAY_WAIT(type, name, parameters, arguments) \
    extern type __real_##name parameters; \
    type __wrap_##name parameters { \
        assert(!nowait); \
        return __real_##name arguments; \
    }
MAY_WAIT(ssize_t, pread, (int fd, void *p, size_t n, off_t at), (fd, p, n, at))
MAY_WAIT(ssize_t, pwrite, (int fd, const void *p, size_t n, off_t at), (fd, p, n, at))
MAY_WAIT(int, fsync, (int fd), (fd))
MAY_WAIT(int, ftruncate, (int fd, off_t size), (fd, size))
MAY_WAIT(int, unlinkat, (int fd, const char *name, int flags), (fd, name, flags))
MAY_WAIT(int, nanosleep, (const struct timespec *t, struct timespec *left), (t, left))
MAY_WAIT(long, syscall, (long call, long a, long b, long c, long d), (call, a, b, c, d))

extern int __real_pthread_mutex_lock(pthread_mutex_t *mutex);
int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex) {
    if (!nowait) return __real_pthread_mutex_lock(mutex);
    assert(pthread_mutex_trylock(mutex) == 0);
    return 0;
}

ssize_t __wrap_preadv2(int fd, const struct iovec *to, int count, off_t at, int flags) {
    assert(nowait && count == 1 && flags == RWF_NOWAIT);
    if (cached == ZERO) return 0;
    if (cached == ABSENT) {
        errno = EAGAIN;
        return -1;
    }
    // tmpfs, where the laws run, may not know the flag.
    return __real_pread(fd, to->iov_base, cached == PART && to->iov_len > 300 ? 300 : to->iov_len, at);
}

static void run_sql(void *handle, const char *sql) {
    assert(hsq_exec(handle, (const uint8_t *)sql, strlen(sql), error, sizeof error) == SQLITE_OK);
}

static void *prepared(void *handle, const char *sql) {
    void *s = hsq_prepare(handle, (const uint8_t *)sql, strlen(sql), error, sizeof error);
    assert(s);
    return s;
}

static uint8_t result[131072];

static int collect(int32_t (*call)(void *, uint32_t, const uint8_t *, uint64_t, uint64_t, uint8_t *,
                                   uint64_t, uint8_t *, uint64_t), void *s, int64_t bind) {
    uint8_t binds[16] = {1, 0, 0, 0, SQLITE_INTEGER};
    memcpy(binds + 8, &bind, sizeof bind);
    memset(result, 0xa5, sizeof result);
    nowait = call == hsq_collect_now;
    int rc = call(s, 1, binds, sizeof binds, sizeof result, result, sizeof result, error, sizeof error);
    nowait = 0;
    return rc;
}

static int64_t first_integer(void) {
    int64_t value;
    assert(error[0] == 1 && result[12] == SQLITE_INTEGER);
    memcpy(&value, result, sizeof value);
    return value;
}

static void waits(void *s, int64_t bind, int64_t expected) {
    assert(collect(hsq_collect, s, bind) == SQLITE_DONE && first_integer() == expected);
}

static void gives(void *s, int64_t bind, int64_t expected) {
    assert(collect(hsq_collect_now, s, bind) == SQLITE_DONE && first_integer() == expected);
}

static void gives_up(void *s, int64_t bind, int64_t expected) {
    assert(collect(hsq_collect_now, s, bind) == SQLITE_OK);
    waits(s, bind, expected);
}

static int held[2], release[2];

static void *hold_connection(void *db) {
    sqlite3_mutex *mutex = sqlite3_db_mutex(db);
    sqlite3_mutex_enter(mutex);
    signal_peer(held[1]);
    wait_for_peer(release[0]);
    sqlite3_mutex_leave(mutex);
    return NULL;
}

static void collect_without_waiting(int dir) {
    void *writer = open_directory(dir);
    run_sql(writer, "pragma page_size = 512; pragma journal_mode = wal;"
                    "create table t(x); insert into t values (1); create view v as select 5 y");
    void *reader = open_directory(dir);
    sqlite3 *db = opened;
    void *s = prepared(reader, "select sum(x) from t where x >= ?1");
    waits(s, 0, 1);
    gives(s, 0, 1);
    gives(s, 1, 1);

    // Each commit of the other connection makes the reader read a page again.
    run_sql(writer, "insert into t values (10)");
    gives(s, 0, 11);
    run_sql(writer, "insert into t values (100)");
    cached = PART;
    gives(s, 0, 111);
    run_sql(writer, "insert into t values (1000)");
    cached = ABSENT;
    gives_up(s, 0, 1111);
    run_sql(writer, "insert into t values (10000)");
    cached = ZERO;
    gives_up(s, 0, 11111);
    cached = AS_IS;
    gives(s, 1000, 11000);

    assert(pipe(held) == 0 && pipe(release) == 0);
    pthread_t holder;
    assert(pthread_create(&holder, NULL, hold_connection, db) == 0);
    wait_for_peer(held[0]);
    assert(collect(hsq_collect_now, s, 0) == SQLITE_OK);
    signal_peer(release[1]);
    assert(pthread_join(holder, NULL) == 0);
    waits(s, 0, 11111);

    // An error of a read in a transaction could end the transaction.
    run_sql(reader, "begin");
    gives_up(s, 0, 11111);
    run_sql(reader, "commit");

    run_sql(writer, "create index i on t(x)");
    gives_up(s, 0, 11111);
    gives(s, 0, 11111);

    // Rebuilding the index of the log reads the whole log.
    int fd = openat(dir, sidecar, O_RDWR);
    assert(fd >= 0 && __real_pwrite(fd, (char[96]){0}, 96, 0) == 96 && close(fd) == 0);
    gives_up(s, 0, 11111);

    void *count = prepared(reader, "with recursive c(x) as (select 1 union all select x + 1 from c"
                                   " where x < ?1) select count(*) from c");
    waits(count, 3, 3);
    gives(count, 3, 3);
    gives_up(count, 1000000, 1000000);
    void *value = prepared(reader, "select length(hex(zeroblob(?1)))");
    waits(value, 1, 2);
    gives(value, 1, 2);
    gives_up(value, 50000, 100000);
    void *values = prepared(reader, "select 1, zeroblob(?1), zeroblob(?1)");
    waits(values, 1, 1);
    gives(values, 1, 1);
    gives_up(values, 40000, 1);

    // Statements whose steps bound nothing, one of them only since its view changed.
    void *like = prepared(reader, "select ?1 like '1'");
    waits(like, 1, 1);
    gives_up(like, 1, 1);
    void *view = prepared(reader, "select y from v where ?1");
    waits(view, 1, 5);
    gives(view, 1, 5);
    run_sql(writer, "drop view v; create view v as select 2 + ('a' like 'a') y");
    waits(view, 1, 3);
    gives_up(view, 1, 3);
    void *insert = prepared(reader, "insert into t values (?1) returning x");
    waits(insert, 7, 7);
    gives_up(insert, 7, 7);
    waits(s, 0, 11125);

    // A page of the database file that a read calls empty would be a page of zeros.
    run_sql(writer, "pragma wal_checkpoint(truncate)");
    cached = ZERO;
    gives_up(s, 0, 11125);
    cached = AS_IS;

    void *statements[] = {s, count, value, values, like, view, insert};
    for (size_t i = 0; i < sizeof statements / sizeof statements[0]; ++i)
        assert(hsq_finalize(statements[i]) == SQLITE_OK);
    assert(hsq_close(reader) == SQLITE_OK);

    // A rollback journal takes locks and looks for a hot journal in every read.
    run_sql(writer, "pragma journal_mode = delete");
    s = prepared(writer, "select sum(x) from t where x >= ?1");
    waits(s, 0, 11125);
    gives_up(s, 0, 11125);
    assert(hsq_finalize(s) == SQLITE_OK && hsq_close(writer) == SQLITE_OK);
}

int main(void) {
    static const struct {
        const char *name;
        void (*check)(int);
    } cases[] = {
        {"allocation", allocation},
        {"deadman_openers", deadman_openers},
        {"trusted_schema_memory", trusted_schema_memory},
        {"trusted_schema_directory", trusted_schema_directory},
        {"persistent_statements", persistent_statements},
        {"powersafe_overwrite", powersafe_overwrite},
        {"wal_sleep", wal_sleep},
        {"collect_without_waiting", collect_without_waiting},
    };
    void *memory = hsq_open_memory(error, sizeof error);
    assert(memory && hsq_close(memory) == SQLITE_OK);
    assert(sqlite3_auto_extension((void (*)(void))capture_db) == SQLITE_OK);
    int dir = open(".", O_DIRECTORY | O_RDONLY);
    assert(dir >= 0);
    int failures = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            cases[i].check(dir);
            _exit(0);
        }
        int status;
        assert(waitpid(child, &status, 0) == child);
        int passed = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        printf("%s %s\n", cases[i].name, passed ? "PASS" : "FAIL");
        fflush(stdout);
        failures += !passed;
        assert(unlinkat(dir, (const char *)leaf, 0) == 0 || errno == ENOENT);
        assert(unlinkat(dir, sidecar, 0) == 0 || errno == ENOENT);
        assert(unlinkat(dir, "filler", 0) == 0 || errno == ENOENT);
    }
    assert(close(dir) == 0);
    return failures ? 1 : 0;
}
