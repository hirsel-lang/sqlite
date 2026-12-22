/* Upstream speedtest1.c on the package's own archive, so both sides share one
** SQLite build, VFS and connection setup. Build from this directory, with the
** speedtest1.c that NOTICES.md names and SQLite 3.54.1's sqlite3.h on the
** include path:
**
**   llvm-objcopy --wildcard --globalize-symbol='sqlite3_*' ../../libhirsel_sqlite.a api.a
**   cc -O2 -I DIR native.c api.a -lpthread -lm -o speedtest1-native
**   ./speedtest1-native --testset main --verify --size N [--journal MODE] :memory:|speedtest1.db
*/
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "sqlite3.h"

void *hsq_open_memory(uint8_t *e, uint64_t e_len);
void *hsq_open(int dir, uint32_t flags, const uint8_t *name, uint64_t n, uint8_t *e, uint64_t e_len);
int32_t hsq_close(void *handle);

static sqlite3 *opened;
static void *connection;

static int capture(sqlite3 *db, char **error, const sqlite3_api_routines *api) {
    (void)error; (void)api;
    opened = db;
    return SQLITE_OK;
}

/* The adapter configures SQLite on its first open, which must come before
** anything that initializes the library. */
__attribute__((constructor)) static void prime(void) {
    uint8_t error[260];
    hsq_close(hsq_open_memory(error, sizeof error));
    sqlite3_auto_extension((void (*)(void))capture);
}

static int package_open(const char *name, sqlite3 **db, int flags, const char *vfs) {
    (void)flags; (void)vfs;
    uint8_t error[260];
    connection = strcmp(name, ":memory:") == 0
        ? hsq_open_memory(error, sizeof error)
        : hsq_open(open(".", O_DIRECTORY | O_RDONLY), 1, (const uint8_t *)name, strlen(name),
                   error, sizeof error);
    *db = opened;
    return connection ? SQLITE_OK : SQLITE_CANTOPEN;
}

static int package_close(sqlite3 *db) { (void)db; return hsq_close(connection); }

/* The package refuses VACUUM, so case 200 runs nothing on either side. */
static int package_exec(sqlite3 *db, const char *sql, int (*row)(void *, int, char **, char **),
                        void *context, char **error) {
    return strcmp(sql, "VACUUM") == 0 ? SQLITE_OK : sqlite3_exec(db, sql, row, context, error);
}

/* The package's VFS has no clock. */
static int milliseconds(sqlite3_vfs *vfs, sqlite3_int64 *out) {
    (void)vfs;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    *out = (sqlite3_int64)t.tv_sec * 1000 + t.tv_nsec / 1000000;
    return SQLITE_OK;
}

static int leave(sqlite3_vfs *vfs, const char *name, int sync) {
    (void)vfs; (void)name; (void)sync;
    return SQLITE_OK;
}

static sqlite3_vfs *clock_vfs(const char *name) {
    (void)name;
    static sqlite3_vfs vfs = {.iVersion = 2, .xDelete = leave, .xCurrentTimeInt64 = milliseconds};
    return &vfs;
}

#define sqlite3_exec package_exec
#define sqlite3_vfs_find clock_vfs
#define sqlite3_open_v2 package_open
#define sqlite3_close package_close
#include "speedtest1.c"
