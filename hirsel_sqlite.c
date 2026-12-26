#define _GNU_SOURCE
#include "native.h"
#include "hirsel_sqlite_os.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#ifndef __APPLE__
#include <sys/syscall.h>
#endif
#include <time.h>
#include <unistd.h>

HIRSEL_ABI_TEXT

static pthread_once_t init_once = PTHREAD_ONCE_INIT;
static int init_code = SQLITE_ERROR;

static void initialize(void) { init_code = os_initialize(); }

/* What the authorizer tells and learns while the connection prepares a statement,
   which a step does again after a schema change. */
typedef struct {
    /* hsq_collect_now is running, which prepares nothing. */
    bool refuse;
    bool batching;
    /* The statement must not run in hsq_collect_now. */
    bool unbounded;
} Prepare;

static int authorize(void *ctx, int op, const char *a, const char *b, const char *schema, const char *trigger) {
    (void)schema; (void)trigger;
    Prepare *prepare = ctx;
    if (prepare->refuse) return SQLITE_DENY;
    if (prepare->batching && (op == SQLITE_TRANSACTION || op == SQLITE_SAVEPOINT ||
                              op == SQLITE_PRAGMA)) return SQLITE_DENY;
    /* One step of a pragma can read the whole database, and one call of most of these
       takes the product of its arguments' lengths. A random value must not depend on
       a run that was given up. */
    if (op == SQLITE_PRAGMA) prepare->unbounded = true;
    if (op == SQLITE_FUNCTION && b != NULL) {
        const char *unbounded[] = {
            "like", "glob", "instr", "replace", "trim", "ltrim", "rtrim", "json_patch",
            "jsonb_patch", "random", "randomblob",
        };
        for (size_t i = 0; i < sizeof unbounded / sizeof unbounded[0]; ++i)
            if (strcasecmp(b, unbounded[i]) == 0) prepare->unbounded = true;
    }
    if (op == SQLITE_ATTACH || op == SQLITE_DETACH) return SQLITE_DENY;
    if (op == SQLITE_PRAGMA && a != NULL) {
        const char *blocked[] = {
            "temp_store_directory", "data_store_directory", "soft_heap_limit", "hard_heap_limit",
        };
        for (size_t i = 0; i < sizeof blocked / sizeof blocked[0]; ++i)
            if (strcasecmp(a, blocked[i]) == 0) return SQLITE_DENY;
        /* Setting it installs a busy handler that sleeps; reading it is harmless. */
        if (b != NULL && strcasecmp(a, "busy_timeout") == 0) return SQLITE_DENY;
    }
    return SQLITE_OK;
}

/* SQLite's lock bytes in the database and WAL index. */
#define DB_PENDING ((off_t)0x40000000)
#define DB_RESERVED (DB_PENDING + 1)
#define DB_SHARED (DB_PENDING + 2)
#define DB_SHARED_LEN 510
#define SHM_LOCK_BASE ((22 + SQLITE_SHM_NLOCK) * 4)
#define SHM_DEADMAN 128
#define SHM_PAGE ((off_t)4096)

typedef struct {
    sqlite3_vfs vfs;
    int root;
    bool writable;
    /* hsq_collect_now is running: what a reader calls and could wait refuses instead. */
    bool now;
    unsigned reads;
    char leaf[201];
    char name[48];
} DirVfs;

typedef struct {
    void *address;
    size_t size;
} Mapping;

typedef struct {
    sqlite3_file base;
    DirVfs *dir;
    int fd;
    int level;
    int shm;
    Mapping *maps;
    size_t mapped;
} DirFile;

typedef enum { INVALID, DATABASE, JOURNAL, WAL, SHM } FileKind;

static FileKind file_kind(const DirVfs *dir, const char *name) {
    if (name == NULL || name[0] != '/') return INVALID;
    size_t n = strlen(dir->leaf);
    if (strncmp(name + 1, dir->leaf, n) != 0) return INVALID;
    const char *suffix = name + 1 + n;
    if (!*suffix) return DATABASE;
    if (strcmp(suffix, "-journal") == 0) return JOURNAL;
    if (strcmp(suffix, "-wal") == 0) return WAL;
    if (strcmp(suffix, "-shm") == 0) return SHM;
    return INVALID;
}

#ifdef __APPLE__
/* Darwin (design 6.3): O_RESOLVE_BENEATH refuses an escape with ENOTCAPABLE,
   O_NOFOLLOW_ANY refuses a symlink anywhere on the path, and Darwin has no
   magic links. A leaf opened only to fstat takes O_EVTONLY|O_NONBLOCK. */
#define PATH_ONLY (O_EVTONLY | O_NONBLOCK)
static int beneath(const DirVfs *dir, const char *leaf, int flags) {
    return openat(dir->root, leaf, flags | O_CLOEXEC | O_RESOLVE_BENEATH | O_NOFOLLOW_ANY,
                  (flags & O_CREAT) ? 0600 : 0);
}

/* fsync on Darwin leaves the data in the drive's cache; F_FULLFSYNC is the
   durable sync, for files and directories alike. */
static int durable_sync(int fd) { return fcntl(fd, F_FULLFSYNC); }
#else
#define PATH_ONLY O_PATH
/* Linux UAPI <linux/openat2.h>: the pinned Arm sysroot's kernel headers (4.20)
   predate openat2, whose number is 437 on x86_64 and aarch64 alike. */
struct open_how { uint64_t flags, mode, resolve; };
enum { OPENAT2 = 437, RESOLVE_NO_MAGICLINKS = 0x02, RESOLVE_NO_SYMLINKS = 0x04,
       RESOLVE_BENEATH = 0x08 };
static int beneath(const DirVfs *dir, const char *leaf, int flags) {
    struct open_how how = {
        .flags = (uint64_t)(flags | O_CLOEXEC),
        .mode = (flags & O_CREAT) ? 0600 : 0,
        .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS,
    };
    return (int)syscall(OPENAT2, dir->root, leaf, &how, sizeof how);
}

static int durable_sync(int fd) { return fsync(fd); }
#endif

static int set_lock(int fd, short type, off_t at, off_t len, int error) {
    struct flock lock = {
        .l_type = type,
        .l_whence = SEEK_SET,
        .l_start = at,
        .l_len = len,
    };
    if (fcntl(fd, F_OFD_SETLK, &lock) == 0) return SQLITE_OK;
    return (errno == EAGAIN || errno == EACCES) ? SQLITE_BUSY : error;
}

/* The most hsq_collect_now does before it gives the statement up: its steps with
   PAGE_STEPS for each page, the reads from the system's page cache, the bytes of
   one value or of the result, and the steps on a connection between two calls
   that let other tasks run. */
enum { NOW_STEPS = 4000, PAGE_STEPS = 4, NOW_READS = 16, NOW_BYTES = 65536, NOW_TURN = 16000 };

static ssize_t read_some(const DirFile *file, uint8_t *p, size_t length, sqlite3_int64 offset) {
    if (!file->dir || !file->dir->now) return pread(file->fd, p, length, offset);
#ifdef RWF_NOWAIT
    if (file->dir->reads < NOW_READS) {
        ++file->dir->reads;
        struct iovec to = {p, length};
        return preadv2(file->fd, &to, 1, offset, RWF_NOWAIT);
    }
#endif
    errno = EAGAIN;
    return -1;
}

static int disk_read(sqlite3_file *base, void *data, int length, sqlite3_int64 offset) {
    const DirFile *file = (const DirFile *)base;
    if (offset < 0 || length < 0 || offset > INT64_MAX - length) return SQLITE_IOERR_READ;
    uint8_t *p = data;
    while (length) {
        ssize_t n = read_some(file, p, (size_t)length, offset);
        if (n < 0 && errno == EINTR) continue;
        /* Linux 5.9 and 5.10 can return 0 for a page that is not in memory. */
        if (n < 0 || (n == 0 && file->dir && file->dir->now)) return SQLITE_IOERR_READ;
        if (n == 0) {
            memset(p, 0, (size_t)length);
            return SQLITE_IOERR_SHORT_READ;
        }
        p += n;
        offset += n;
        length -= (int)n;
    }
    return SQLITE_OK;
}

static int disk_write(sqlite3_file *base, const void *data, int length, sqlite3_int64 offset) {
    const DirFile *file = (const DirFile *)base;
    if (!file->dir->writable) return SQLITE_READONLY;
    if (offset < 0 || length < 0 || offset > INT64_MAX - length) return SQLITE_IOERR_WRITE;
    const uint8_t *p = data;
    while (length) {
        ssize_t n = pwrite(file->fd, p, (size_t)length, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return errno == ENOSPC ? SQLITE_FULL : SQLITE_IOERR_WRITE;
        p += n;
        offset += n;
        length -= (int)n;
    }
    return SQLITE_OK;
}

static int disk_truncate(sqlite3_file *base, sqlite3_int64 size) {
    const DirFile *file = (const DirFile *)base;
    if (!file->dir->writable) return SQLITE_READONLY;
    return ftruncate(file->fd, size) == 0 ? SQLITE_OK : SQLITE_IOERR_TRUNCATE;
}

static int disk_sync(sqlite3_file *base, int flags) {
    (void)flags;
    return durable_sync(((DirFile *)base)->fd) == 0 ? SQLITE_OK : SQLITE_IOERR_FSYNC;
}

static int disk_size(sqlite3_file *base, sqlite3_int64 *size) {
    struct stat stat;
    if (fstat(((DirFile *)base)->fd, &stat) != 0) return SQLITE_IOERR_FSTAT;
    *size = stat.st_size;
    return SQLITE_OK;
}

static int disk_lock(sqlite3_file *base, int target) {
    DirFile *file = (DirFile *)base;
    if (target <= file->level) return SQLITE_OK;
    int fd = file->fd;
    int rc;
    if (target == SQLITE_LOCK_SHARED) {
        rc = set_lock(fd, F_RDLCK, DB_PENDING, 1, SQLITE_IOERR_LOCK);
        if (rc != SQLITE_OK) return rc;
        rc = set_lock(fd, F_RDLCK, DB_SHARED, DB_SHARED_LEN, SQLITE_IOERR_LOCK);
        int unlock = set_lock(fd, F_UNLCK, DB_PENDING, 1, SQLITE_IOERR_UNLOCK);
        if (rc == SQLITE_OK) file->level = SQLITE_LOCK_SHARED;
        return rc == SQLITE_OK ? unlock : rc;
    }
    if (target == SQLITE_LOCK_RESERVED) {
        rc = set_lock(fd, F_WRLCK, DB_RESERVED, 1, SQLITE_IOERR_LOCK);
        if (rc == SQLITE_OK) file->level = SQLITE_LOCK_RESERVED;
        return rc;
    }
    if (file->level < SQLITE_LOCK_PENDING) {
        rc = set_lock(fd, F_WRLCK, DB_PENDING, 1, SQLITE_IOERR_LOCK);
        if (rc != SQLITE_OK) return rc;
        file->level = SQLITE_LOCK_PENDING;
    }
    if (target == SQLITE_LOCK_PENDING) return SQLITE_OK;
    rc = set_lock(fd, F_WRLCK, DB_SHARED, DB_SHARED_LEN, SQLITE_IOERR_LOCK);
    if (rc == SQLITE_OK) file->level = SQLITE_LOCK_EXCLUSIVE;
    return rc;
}

static int disk_unlock(sqlite3_file *base, int target) {
    DirFile *file = (DirFile *)base;
    if (target >= file->level) return SQLITE_OK;
    int fd = file->fd;
    int rc;
    if (target == SQLITE_LOCK_SHARED) {
        rc = set_lock(fd, F_RDLCK, DB_SHARED, DB_SHARED_LEN, SQLITE_IOERR_UNLOCK);
        if (rc != SQLITE_OK) return rc;
        rc = set_lock(fd, F_UNLCK, DB_PENDING, 2, SQLITE_IOERR_UNLOCK);
    } else {
        rc = set_lock(fd, F_UNLCK, DB_PENDING, DB_SHARED_LEN + 2, SQLITE_IOERR_UNLOCK);
    }
    if (rc == SQLITE_OK) file->level = target;
    return rc;
}

static int disk_reserved(sqlite3_file *base, int *held) {
    DirFile *file = (DirFile *)base;
    if (file->level >= SQLITE_LOCK_RESERVED) {
        *held = 1;
        return SQLITE_OK;
    }
    struct flock lock = {
        .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = DB_RESERVED, .l_len = 1,
    };
    if (fcntl(file->fd, F_OFD_GETLK, &lock) != 0) return SQLITE_IOERR_CHECKRESERVEDLOCK;
    *held = lock.l_type != F_UNLCK;
    return SQLITE_OK;
}

static void shm_name(const DirVfs *dir, char name[205]) {
    snprintf(name, 205, "%s-shm", dir->leaf);
}

static int open_shm(DirFile *file) {
    char name[205];
    shm_name(file->dir, name);
    int fd = beneath(file->dir, name, O_RDWR | O_CREAT | O_NONBLOCK);
    if (fd < 0) return SQLITE_IOERR_SHMOPEN;
    struct stat stat;
    int rc = SQLITE_OK;
    /* SQLite's unixLockSharedMemory: a shared holder admits this opener, an
       exclusive holder may have died before its truncation finished and gives
       BUSY, and a free byte makes this opener the one that truncates. */
    struct flock held = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = SHM_DEADMAN, .l_len = 1};
    if (fstat(fd, &stat) != 0 || !S_ISREG(stat.st_mode)) {
        rc = SQLITE_IOERR_SHMOPEN;
    } else if (fcntl(fd, F_OFD_GETLK, &held) != 0) {
        rc = SQLITE_IOERR_SHMLOCK;
    } else if (held.l_type == F_WRLCK) {
        rc = SQLITE_BUSY;
    } else if (held.l_type == F_UNLCK) {
        rc = set_lock(fd, F_WRLCK, SHM_DEADMAN, 1, SQLITE_IOERR_SHMLOCK);
        if (rc == SQLITE_OK && ftruncate(fd, 0) != 0) rc = SQLITE_IOERR_SHMSIZE;
    }
    if (rc == SQLITE_OK) rc = set_lock(fd, F_RDLCK, SHM_DEADMAN, 1, SQLITE_IOERR_SHMLOCK);
    if (rc != SQLITE_OK) close(fd);
    else file->shm = fd;
    return rc;
}

static int disk_shm_map(sqlite3_file *base, int page, int length, int extend, void volatile **out) {
    DirFile *file = (DirFile *)base;
    *out = NULL;
    if (!file->dir->writable) return SQLITE_IOERR_SHMOPEN;
    if (page < 0 || length <= 0) return SQLITE_IOERR_SHMSIZE;
    if (file->shm < 0) {
        if (file->dir->now) return SQLITE_IOERR_SHMOPEN;
        int rc = open_shm(file);
        if (rc != SQLITE_OK) return rc;
    }
    size_t index = (size_t)page;
    if (index < file->mapped && file->maps[index].address) {
        if (file->maps[index].size != (size_t)length) return SQLITE_IOERR_SHMSIZE;
        *out = file->maps[index].address;
        return SQLITE_OK;
    }
    if (file->dir->now) return SQLITE_IOERR_SHMMAP;
    off_t offset = (off_t)page * length;
    off_t end = offset + length;
    struct stat stat;
    if (fstat(file->shm, &stat) != 0) return SQLITE_IOERR_SHMSIZE;
    if (stat.st_size < end) {
        if (!extend) return SQLITE_OK;
        /* Grow by writing the last byte of each new page, as SQLite's Unix VFS
           does, so every page under the size is allocated and a full disk is
           SQLITE_IOERR_SHMSIZE here, never SIGBUS on a later store. */
        for (off_t at = stat.st_size / SHM_PAGE * SHM_PAGE; at < end; at += SHM_PAGE) {
            ssize_t n;
            do { n = pwrite(file->shm, "", 1, at + SHM_PAGE - 1); } while (n < 0 && errno == EINTR);
            if (n != 1) return SQLITE_IOERR_SHMSIZE;
        }
    }
    if (index >= file->mapped) {
        size_t count = index + 1;
        if (count > SIZE_MAX / sizeof *file->maps) return SQLITE_NOMEM;
        Mapping *maps = realloc(file->maps, count * sizeof *file->maps);
        if (!maps) return SQLITE_NOMEM;
        memset(maps + file->mapped, 0, (count - file->mapped) * sizeof *maps);
        file->maps = maps;
        file->mapped = count;
    }
    void *address = mmap(NULL, (size_t)length, PROT_READ | PROT_WRITE, MAP_SHARED, file->shm, offset);
    if (address == MAP_FAILED) return SQLITE_IOERR_SHMMAP;
    file->maps[index] = (Mapping){address, (size_t)length};
    *out = address;
    return SQLITE_OK;
}

static int disk_shm_lock(sqlite3_file *base, int slot, int length, int flags) {
    DirFile *file = (DirFile *)base;
    if (slot < 0 || length <= 0 || slot > SQLITE_SHM_NLOCK - length || file->shm < 0)
        return SQLITE_IOERR_SHMLOCK;
    short type = flags & SQLITE_SHM_UNLOCK ? F_UNLCK
        : flags & SQLITE_SHM_EXCLUSIVE ? F_WRLCK : F_RDLCK;
    return set_lock(file->shm, type, SHM_LOCK_BASE + slot, length, SQLITE_IOERR_SHMLOCK);
}

static void disk_shm_barrier(sqlite3_file *base) {
    (void)base;
    atomic_thread_fence(memory_order_seq_cst);
}

static int disk_shm_unmap(sqlite3_file *base, int remove) {
    DirFile *file = (DirFile *)base;
    for (size_t i = 0; i < file->mapped; ++i) {
        if (file->maps[i].address) munmap(file->maps[i].address, file->maps[i].size);
    }
    free(file->maps);
    file->maps = NULL;
    file->mapped = 0;
    if (file->shm < 0) return SQLITE_OK;
    int rc = SQLITE_OK;
    if (remove) {
        int lock = set_lock(file->shm, F_WRLCK, SHM_DEADMAN, 1, SQLITE_IOERR_SHMLOCK);
        if (lock == SQLITE_OK) {
            char name[205];
            shm_name(file->dir, name);
            if (unlinkat(file->dir->root, name, 0) != 0 && errno != ENOENT)
                rc = SQLITE_IOERR_DELETE;
        } else if (lock != SQLITE_BUSY) {
            rc = lock;
        }
    }
    close(file->shm);
    file->shm = -1;
    return rc;
}

static int disk_close(sqlite3_file *base) {
    DirFile *file = (DirFile *)base;
    int rc = disk_shm_unmap(base, 0);
    if (close(file->fd) != 0 && rc == SQLITE_OK) rc = SQLITE_IOERR_CLOSE;
    return rc;
}

static const sqlite3_io_methods disk_methods = {
    .iVersion = 2,
    .xClose = disk_close,
    .xRead = disk_read,
    .xWrite = disk_write,
    .xTruncate = disk_truncate,
    .xSync = disk_sync,
    .xFileSize = disk_size,
    .xLock = disk_lock,
    .xUnlock = disk_unlock,
    .xCheckReservedLock = disk_reserved,
    .xFileControl = temp_control,
    .xSectorSize = temp_sector,
    .xDeviceCharacteristics = temp_characteristics,
    .xShmMap = disk_shm_map,
    .xShmLock = disk_shm_lock,
    .xShmBarrier = disk_shm_barrier,
    .xShmUnmap = disk_shm_unmap,
};

static uint32_t be32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16
        | (uint32_t)bytes[2] << 8 | (uint32_t)bytes[3];
}

static int reject_super_journal(const DirFile *file, off_t size) {
    /* SQLite 3.54.1 treats a missing super-journal as a committed transaction.
       Reject that record before recovery so a forbidden reference cannot turn
       into an apparently absent one through xAccess. */
    static const uint8_t magic[] = {0xd9, 0xd5, 0x05, 0xf9, 0x20, 0xa1, 0x63, 0xd7};
    if (size < 28 + 20) return SQLITE_OK;
    uint8_t footer[16];
    int rc = disk_read((sqlite3_file *)file, footer, sizeof footer, size - sizeof footer);
    if (rc != SQLITE_OK) return rc;
    uint32_t length = be32(footer);
    if (length == 0 || (off_t)length > size - 20
        || memcmp(footer + 8, magic, sizeof magic) != 0) return SQLITE_OK;
    uint8_t header[28];
    rc = disk_read((sqlite3_file *)file, header, sizeof header, 0);
    if (rc != SQLITE_OK) return rc;
    uint32_t page_size = be32(header + 24);
    if (memcmp(header, magic, sizeof magic) != 0
        || page_size < 512 || page_size > 65536 || (page_size & (page_size - 1)))
        return SQLITE_OK;
    uint8_t marker[4];
    rc = disk_read((sqlite3_file *)file, marker, sizeof marker, size - 20 - length);
    if (rc != SQLITE_OK) return rc;
    return be32(marker) == DB_PENDING / page_size + 1 ? SQLITE_CANTOPEN : SQLITE_OK;
}

static int dir_open(sqlite3_vfs *vfs, const char *name, sqlite3_file *base, int flags, int *out) {
    base->pMethods = NULL;
    const DirVfs *dir = vfs->pAppData;
    if (name && dir->now) return SQLITE_CANTOPEN;
    if (flags & SQLITE_OPEN_SUPER_JOURNAL) return SQLITE_CANTOPEN;
    if (!dir->writable && (flags & (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)))
        return SQLITE_CANTOPEN;
    if (!name) return no_open(vfs, name, base, flags, out);
    FileKind kind = file_kind(dir, name);
    if (!((kind == DATABASE && (flags & SQLITE_OPEN_MAIN_DB))
        || (kind == JOURNAL && (flags & SQLITE_OPEN_MAIN_JOURNAL))
        || (kind == WAL && (flags & SQLITE_OPEN_WAL)))) return SQLITE_CANTOPEN;

    int mode = (flags & SQLITE_OPEN_READWRITE ? O_RDWR : O_RDONLY) | O_NONBLOCK;
    bool created = false;
    int fd;
    if (flags & SQLITE_OPEN_CREATE) {
        fd = beneath(dir, name + 1, mode | O_CREAT | O_EXCL);
        if (fd >= 0) created = true;
        else if (errno == EEXIST && !(flags & SQLITE_OPEN_EXCLUSIVE))
            fd = beneath(dir, name + 1, mode);
    } else {
        fd = beneath(dir, name + 1, mode);
    }
    if (fd < 0) return SQLITE_CANTOPEN;
    struct stat stat;
    int rc = SQLITE_OK;
    if (fstat(fd, &stat) != 0 || !S_ISREG(stat.st_mode) || (kind == DATABASE && stat.st_nlink != 1))
        rc = SQLITE_CANTOPEN;
    if (rc == SQLITE_OK && kind == JOURNAL && !created) {
        DirFile candidate = {.fd = fd};
        rc = reject_super_journal(&candidate, stat.st_size);
    }
    if (rc == SQLITE_OK && created && (kind == JOURNAL || kind == WAL) && durable_sync(dir->root) != 0)
        rc = SQLITE_IOERR_DIR_FSYNC;
    if (rc != SQLITE_OK) {
        close(fd);
        return rc;
    }
    *(DirFile *)base = (DirFile){.base.pMethods = &disk_methods, .dir = vfs->pAppData, .fd = fd, .shm = -1};
    if (out) *out = flags;
    return SQLITE_OK;
}

static int dir_access(sqlite3_vfs *vfs, const char *name, int flags, int *out) {
    const DirVfs *dir = vfs->pAppData;
    *out = 0;
    /* Every read under a rollback journal looks for a hot one here. */
    if (dir->now) return SQLITE_IOERR_ACCESS;
    if (file_kind(dir, name) == INVALID || (flags == SQLITE_ACCESS_READWRITE && !dir->writable))
        return SQLITE_OK;
    int fd = beneath(dir, name + 1, PATH_ONLY);
    if (fd < 0) return SQLITE_OK;
    struct stat stat;
    *out = fstat(fd, &stat) == 0 && S_ISREG(stat.st_mode);
    close(fd);
    return SQLITE_OK;
}

static int dir_delete(sqlite3_vfs *vfs, const char *name, int sync_dir) {
    const DirVfs *dir = vfs->pAppData;
    FileKind kind = file_kind(dir, name);
    if (!dir->writable || kind == INVALID) return SQLITE_IOERR_DELETE;
    if (unlinkat(dir->root, name + 1, 0) != 0)
        return errno == ENOENT ? SQLITE_IOERR_DELETE_NOENT : SQLITE_IOERR_DELETE;
    if ((sync_dir || kind == JOURNAL || kind == WAL) && durable_sync(dir->root) != 0)
        return SQLITE_IOERR_DIR_FSYNC;
    return SQLITE_OK;
}

static int dir_path(sqlite3_vfs *vfs, const char *name, int length, char *out) {
    const DirVfs *dir = vfs->pAppData;
    if (!name || (strcmp(name, dir->leaf) != 0 && file_kind(dir, name) != DATABASE))
        return SQLITE_CANTOPEN;
    int n = snprintf(out, (size_t)length, "/%s", dir->leaf);
    return n < 0 || n >= length ? SQLITE_CANTOPEN : SQLITE_OK;
}

/* SQLite's only sleeper here is its finite WAL read retry: no busy handler is
   installed and the authorizer refuses setting busy_timeout. */
static int dir_sleep(sqlite3_vfs *vfs, int microseconds) {
    if (microseconds <= 0 || ((const DirVfs *)vfs->pAppData)->now) return 0;
    struct timespec left = {microseconds / 1000000, (long)(microseconds % 1000000) * 1000};
    while (nanosleep(&left, &left) != 0 && errno == EINTR) {}
    return microseconds;
}

static void release_dir(DirVfs *dir) {
    if (!dir) return;
    sqlite3_vfs_unregister(&dir->vfs);
    close(dir->root);
    free(dir);
}

typedef struct {
    sqlite3 *db;
    DirVfs *dir;
    _Atomic size_t refs;
    /* Steps hsq_collect_now has taken since hsq_collect last ran. */
    unsigned turn;
    Prepare prepare;
} Connection;

/* The buffer of a result and how many of its bytes are used from each end. */
typedef struct {
    uint8_t *data;
    uint64_t size, front, back;
} Result;

typedef struct {
    Connection *connection;
    sqlite3_stmt *stmt;
    Result result;
    uint32_t columns;
    int row;
    /* The steps of the last run, and the runs to wait after a refusal before
       hsq_collect_now is worth another try. */
    unsigned steps, wait, refused;
    bool unbounded;
    int column_types[];
} Statement;

static int record_error(uint8_t *out, uint64_t length, int code, const char *text) {
    if (length < 260) return code;
    uint32_t bits = (uint32_t)code;
    for (unsigned i = 0; i < 4; ++i) out[i] = (uint8_t)(bits >> (8 * i));
    memset(out + 4, 0, 256);
    size_t n = strnlen(text, 257);
    if (n > 256) {
        n = 256;
        while (n && ((unsigned char)text[n] & 0xc0) == 0x80) --n;
    }
    memcpy(out + 4, text, n);
    return code;
}

static int database_error(sqlite3 *db, uint8_t *out, uint64_t length, int code) {
    if (db && (sqlite3_errcode(db) & 0xff) == (code & 0xff)) {
        code = sqlite3_extended_errcode(db);
        return record_error(out, length, code, sqlite3_errmsg(db));
    }
    return record_error(out, length, code, sqlite3_errstr(code));
}

static int release_connection(Connection *connection) {
    if (atomic_fetch_sub_explicit(&connection->refs, 1, memory_order_acq_rel) != 1)
        return SQLITE_OK;
    int code = sqlite3_close(connection->db);
    release_dir(connection->dir);
    free(connection);
    return code;
}

static Connection *open_connection(const char *name, int flags, DirVfs *dir,
                                   uint8_t *e, uint64_t e_len) {
    Connection *connection = calloc(1, sizeof *connection);
    if (!connection) {
        database_error(NULL, e, e_len, SQLITE_NOMEM);
        release_dir(dir);
        return NULL;
    }
    sqlite3 *db = NULL;
    int code = sqlite3_open_v2(name, &db, flags | SQLITE_OPEN_EXRESCODE,
                              dir ? dir->name : "hirsel-none");
    if (code == SQLITE_OK) code = sqlite3_set_authorizer(db, authorize, &connection->prepare);
    if (code == SQLITE_OK) {
        int trusted = -1;
        code = sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, &trusted);
        if (code == SQLITE_OK && trusted != 0) code = SQLITE_ERROR;
    }
    if (code != SQLITE_OK) {
        database_error(db, e, e_len, code);
        if (db) sqlite3_close(db);
        release_dir(dir);
        free(connection);
        return NULL;
    }
    connection->db = db;
    connection->dir = dir;
    atomic_init(&connection->refs, 1);
    return connection;
}

void *hsq_open_memory(uint8_t *e, uint64_t e_len) {
    pthread_once(&init_once, initialize);
    if (init_code != SQLITE_OK) {
        database_error(NULL, e, e_len, init_code);
        return NULL;
    }
    return open_connection(":memory:", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL, e, e_len);
}

static bool valid_leaf(const uint8_t *name, uint64_t n) {
    if (n == 0 || n > 200 || name[0] == '.') return false;
    for (uint64_t i = 0; i < n; ++i) {
        uint8_t byte = name[i];
        if (!((byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z')
            || (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-')) {
            return false;
        }
    }
    return !(n >= 8 && memcmp(name + n - 8, "-journal", 8) == 0)
        && !(n >= 4 && (memcmp(name + n - 4, "-wal", 4) == 0
                     || memcmp(name + n - 4, "-shm", 4) == 0));
}

static _Atomic uint64_t vfs_serial = 0;

void *hsq_open(int d_fd, uint32_t d_flags, const uint8_t *name, uint64_t n,
               uint8_t *e, uint64_t e_len) {
    if (d_fd < 0) {
        database_error(NULL, e, e_len, SQLITE_CANTOPEN);
        return NULL;
    }
    if (!valid_leaf(name, n)) {
        close(d_fd);
        record_error(e, e_len, SQLITE_CANTOPEN, "sqlite: name is not one leaf in the directory");
        return NULL;
    }
    pthread_once(&init_once, initialize);
    if (init_code != SQLITE_OK) {
        close(d_fd);
        database_error(NULL, e, e_len, init_code);
        return NULL;
    }
    DirVfs *dir = calloc(1, sizeof *dir);
    if (!dir) {
        close(d_fd);
        database_error(NULL, e, e_len, SQLITE_NOMEM);
        return NULL;
    }
    dir->root = d_fd;
    memcpy(dir->leaf, name, (size_t)n);
    dir->writable = (d_flags & 1) != 0;
    uint64_t serial = atomic_fetch_add_explicit(&vfs_serial, 1, memory_order_relaxed);
    snprintf(dir->name, sizeof dir->name, "hirsel-dir-%llu", (unsigned long long)serial);
    dir->vfs = no_files;
    dir->vfs.szOsFile = sizeof(DirFile) > (size_t)no_files.szOsFile ? (int)sizeof(DirFile) : no_files.szOsFile;
    dir->vfs.mxPathname = 210;
    dir->vfs.zName = dir->name;
    dir->vfs.pAppData = dir;
    dir->vfs.xOpen = dir_open;
    dir->vfs.xDelete = dir_delete;
    dir->vfs.xAccess = dir_access;
    dir->vfs.xFullPathname = dir_path;
    dir->vfs.xSleep = dir_sleep;
    int code = sqlite3_vfs_register(&dir->vfs, 0);
    if (code != SQLITE_OK) {
        release_dir(dir);
        database_error(NULL, e, e_len, code);
        return NULL;
    }
    int flags = dir->writable ? SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE : SQLITE_OPEN_READONLY;
    return open_connection(dir->leaf, flags, dir, e, e_len);
}

static int sql_input(const uint8_t *sql, uint64_t n, uint8_t *e, uint64_t e_len) {
    if (n > INT_MAX) return record_error(e, e_len, SQLITE_TOOBIG, "sqlite: SQL is too long");
    if (memchr(sql, 0, (size_t)n))
        return record_error(e, e_len, SQLITE_ERROR, "sqlite: SQL holds a zero byte");
    return SQLITE_OK;
}

static int next_statement(sqlite3 *db, const char **p, int *len, unsigned flags,
                          sqlite3_stmt **stmt) {
    const char *tail = *p;
    int rc = sqlite3_prepare_v3(db, *p, *len, flags, stmt, &tail);
    if (rc != SQLITE_OK) return rc;
    if (tail <= *p || tail - *p > *len) return SQLITE_MISUSE;
    *len -= (int)(tail - *p);
    *p = tail;
    return SQLITE_OK;
}

int32_t hsq_exec(void *handle, const uint8_t *sql, uint64_t n, uint8_t *e, uint64_t e_len) {
    int rc = sql_input(sql, n, e, e_len);
    if (rc != SQLITE_OK) return rc;
    sqlite3 *db = ((Connection *)handle)->db;
    sqlite3_mutex *mutex = sqlite3_db_mutex(db);
    sqlite3_mutex_enter(mutex);
    const char *p = (const char *)sql;
    for (int len = (int)n; len > 0 && rc == SQLITE_OK;) {
        sqlite3_stmt *stmt = NULL;
        rc = next_statement(db, &p, &len, 0, &stmt);
        if (stmt && rc == SQLITE_OK) {
            do { rc = sqlite3_step(stmt); } while (rc == SQLITE_ROW);
            if (rc == SQLITE_DONE) rc = SQLITE_OK;
        }
        if (rc != SQLITE_OK) rc = database_error(db, e, e_len, rc);
        int finalized = sqlite3_finalize(stmt);
        if (rc == SQLITE_OK && finalized != SQLITE_OK)
            rc = database_error(db, e, e_len, finalized);
    }
    sqlite3_mutex_leave(mutex);
    return rc;
}

static void put_u32(uint8_t *out, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) out[i] = (uint8_t)(value >> (8 * i));
}

static void put_u64(uint8_t *out, uint64_t value) {
    put_u32(out, (uint32_t)value);
    put_u32(out + 4, (uint32_t)(value >> 32));
}

static uint32_t get_u32(const uint8_t *in) {
    return in[0] | (uint32_t)in[1] << 8 | (uint32_t)in[2] << 16 | (uint32_t)in[3] << 24;
}

static uint64_t get_u64(const uint8_t *in) {
    return get_u32(in) | (uint64_t)get_u32(in + 4) << 32;
}

void *hsq_prepare(void *handle, const uint8_t *sql, uint64_t n, uint8_t *e, uint64_t e_len) {
    if (e_len < 260 || sql_input(sql, n, e, e_len) != SQLITE_OK) return NULL;
    Connection *connection = handle;
    sqlite3 *db = connection->db;
    sqlite3_mutex *mutex = sqlite3_db_mutex(db);
    sqlite3_mutex_enter(mutex);
    sqlite3_stmt *first = NULL;
    Statement *statement = NULL;
    bool unbounded = false;
    const char *p = (const char *)sql;
    int len = (int)n;
    while (len > 0) {
        sqlite3_stmt *stmt = NULL;
        if (!first) connection->prepare.unbounded = false;
        int rc = next_statement(db, &p, &len, SQLITE_PREPARE_PERSISTENT, &stmt);
        if (rc != SQLITE_OK) {
            database_error(db, e, e_len, rc);
            sqlite3_finalize(stmt);
            goto finish;
        }
        if (!stmt) continue;
        if (first) {
            sqlite3_finalize(stmt);
            record_error(e, e_len, SQLITE_ERROR, "sqlite: prepare takes one statement");
            goto finish;
        }
        first = stmt;
        unbounded = connection->prepare.unbounded;
    }
    if (!first) {
        record_error(e, e_len, SQLITE_ERROR, "sqlite: no statement");
        goto finish;
    }
    uint32_t columns = (uint32_t)sqlite3_column_count(first);
    statement = malloc(sizeof *statement + columns * sizeof (*statement->column_types));
    if (!statement) {
        database_error(NULL, e, e_len, SQLITE_NOMEM);
        goto finish;
    }
    statement->connection = connection;
    statement->stmt = first;
    statement->columns = columns;
    statement->row = 0;
    statement->steps = statement->wait = statement->refused = 0;
    statement->unbounded = unbounded;
    statement->result = (Result){0};
    put_u32(e, columns);
    put_u32(e + 4, (uint32_t)sqlite3_bind_parameter_count(first));
    atomic_fetch_add_explicit(&connection->refs, 1, memory_order_relaxed);
    first = NULL;
finish:
    sqlite3_finalize(first);
    sqlite3_mutex_leave(mutex);
    return statement;
}

static int bind_range(uint32_t i, uint8_t *e, uint64_t e_len) {
    if (i == 0 || i > INT_MAX)
        return record_error(e, e_len, SQLITE_RANGE, "sqlite: parameter index out of range");
    return SQLITE_OK;
}

#define BIND(NAME, PARAMETERS, OPERATION) \
    int32_t hsq_bind_##NAME PARAMETERS { \
        int code = bind_range(i, e, e_len); \
        if (code != SQLITE_OK) return code; \
        Statement *s = handle; \
        sqlite3 *db = s->connection->db; \
        sqlite3_mutex *mutex = sqlite3_db_mutex(db); \
        sqlite3_mutex_enter(mutex); \
        code = (OPERATION); \
        if (code != SQLITE_OK) code = database_error(db, e, e_len, code); \
        sqlite3_mutex_leave(mutex); \
        return code; \
    }

BIND(i64, (void *handle, uint32_t i, int64_t v, uint8_t *e, uint64_t e_len),
     sqlite3_bind_int64(s->stmt, (int)i, v))
BIND(f64, (void *handle, uint32_t i, double v, uint8_t *e, uint64_t e_len),
     sqlite3_bind_double(s->stmt, (int)i, v))
BIND(blob, (void *handle, uint32_t i, const uint8_t *v, uint64_t n, uint8_t *e, uint64_t e_len),
     sqlite3_bind_blob64(s->stmt, (int)i, v, n, SQLITE_TRANSIENT))
BIND(text, (void *handle, uint32_t i, const uint8_t *v, uint64_t n, uint8_t *e, uint64_t e_len),
     sqlite3_bind_text64(s->stmt, (int)i, (const char *)v, n, SQLITE_TRANSIENT, SQLITE_UTF8))
BIND(null, (void *handle, uint32_t i, uint8_t *e, uint64_t e_len),
     sqlite3_bind_null(s->stmt, (int)i))

static int valid_column(const Statement *s, uint32_t i) {
    return s->row && i < s->columns;
}

int64_t hsq_column_i64(void *handle, uint32_t i) {
    Statement *s = handle;
    return valid_column(s, i) ? sqlite3_column_int64(s->stmt, (int)i) : 0;
}

double hsq_column_f64(void *handle, uint32_t i) {
    Statement *s = handle;
    return valid_column(s, i) ? sqlite3_column_double(s->stmt, (int)i) : 0;
}

static int value_bytes(Statement *s, uint32_t i, const void **bytes, int *len) {
    if (!valid_column(s, i)) return SQLITE_MISUSE;
    int kind = s->column_types[i];
    *bytes = kind == SQLITE_TEXT
        ? sqlite3_column_text(s->stmt, (int)i)
        : sqlite3_column_blob(s->stmt, (int)i);
    *len = sqlite3_column_bytes(s->stmt, (int)i);
    if (sqlite3_errcode(s->connection->db) == SQLITE_NOMEM) return SQLITE_NOMEM;
    if (!*bytes && *len != 0) return SQLITE_NOMEM;
    return SQLITE_OK;
}

int64_t hsq_column_copy(void *handle, uint32_t i, uint8_t *out, uint64_t n,
                        uint64_t start, uint8_t *e, uint64_t e_len) {
    Statement *s = handle;
    sqlite3 *db = s->connection->db;
    sqlite3_mutex *mutex = sqlite3_db_mutex(db);
    sqlite3_mutex_enter(mutex);
    const void *bytes;
    int len;
    int rc = start > n ? SQLITE_MISUSE : value_bytes(s, i, &bytes, &len);
    if (rc != SQLITE_OK) {
        database_error(db, e, e_len, rc);
    } else if (len && (uint64_t)len <= n - start) {
        memcpy(out + start, bytes, (size_t)len);
    }
    sqlite3_mutex_leave(mutex);
    return rc == SQLITE_OK ? len : -1;
}

/* A queued bind is its parameter index, its kind and its 64-bit value, or its
   length followed by that many bytes. */
enum { BIND_HEAD = 16 };

static int bind_queued(Statement *s, int rewind, const uint8_t *p, uint64_t n) {
    if (rewind) sqlite3_reset(s->stmt);
    while (n) {
        if (n < BIND_HEAD) return SQLITE_MISUSE;
        int i = (int)get_u32(p);
        uint32_t kind = get_u32(p + 4);
        uint64_t word = get_u64(p + 8), length = 0;
        p += BIND_HEAD;
        n -= BIND_HEAD;
        int rc = SQLITE_MISUSE;
        double real;
        switch (kind) {
        case SQLITE_INTEGER:
            rc = sqlite3_bind_int64(s->stmt, i, (int64_t)word);
            break;
        case SQLITE_FLOAT:
            memcpy(&real, &word, sizeof real);
            rc = sqlite3_bind_double(s->stmt, i, real);
            break;
        case SQLITE_NULL:
            rc = sqlite3_bind_null(s->stmt, i);
            break;
        case SQLITE_TEXT:
        case SQLITE_BLOB:
            if (word > n) break;
            length = word;
            rc = kind == SQLITE_TEXT
                ? sqlite3_bind_text64(s->stmt, i, (const char *)p, length, SQLITE_TRANSIENT, SQLITE_UTF8)
                : sqlite3_bind_blob64(s->stmt, i, p, length, SQLITE_TRANSIENT);
            break;
        }
        if (rc != SQLITE_OK) return rc;
        p += length;
        n -= length;
    }
    return SQLITE_OK;
}

int32_t hsq_bind_queued(void *handle, uint32_t rewind, const uint8_t *binds, uint64_t n,
                        uint8_t *e, uint64_t e_len) {
    Statement *s = handle;
    sqlite3 *db = s->connection->db;
    sqlite3_mutex *mutex = sqlite3_db_mutex(db);
    sqlite3_mutex_enter(mutex);
    int rc = bind_queued(s, rewind != 0, binds, n);
    if (rc != SQLITE_OK) rc = database_error(db, e, e_len, rc);
    sqlite3_mutex_leave(mutex);
    return rc;
}

/* A row is one cell a column, then the bytes the cells point at. A cell is the
   number's 64 bits, the offset and length of the bytes, the kind, and whether
   the bytes are here, only their length is known, or neither. */
enum { CELL = 24, BYTES_UNKNOWN = 0, BYTES_SIZED = 1, BYTES_HERE = 2 };

static void write_row(Statement *s, int numbers_as_text, uint8_t *out, uint64_t n) {
    uint64_t at = (uint64_t)CELL * s->columns;
    for (uint32_t i = 0; i < s->columns; ++i) {
        uint8_t *cell = out + (uint64_t)CELL * i;
        int kind = s->column_types[i] = sqlite3_column_type(s->stmt, (int)i);
        uint64_t word = 0;
        uint32_t start = 0, length = 0, state = BYTES_UNKNOWN;
        int number = kind == SQLITE_INTEGER || kind == SQLITE_FLOAT;
        if (kind == SQLITE_INTEGER) {
            word = (uint64_t)sqlite3_column_int64(s->stmt, (int)i);
        } else if (kind == SQLITE_FLOAT) {
            double real = sqlite3_column_double(s->stmt, (int)i);
            memcpy(&word, &real, sizeof word);
        } else if (kind == SQLITE_NULL) {
            state = BYTES_HERE;
        } else if (kind == SQLITE_BLOB ||
                   sqlite3_value_encoding(sqlite3_column_value(s->stmt, (int)i)) == SQLITE_UTF8) {
            length = (uint32_t)sqlite3_column_bytes(s->stmt, (int)i);
            state = BYTES_SIZED;
        }
        const void *bytes;
        int len;
        if ((state == BYTES_SIZED && length <= n - at) || (number && numbers_as_text)) {
            if (value_bytes(s, i, &bytes, &len) == SQLITE_OK) {
                length = (uint32_t)len;
                state = BYTES_SIZED;
                if (length <= n - at) {
                    if (length) memcpy(out + at, bytes, length);
                    start = (uint32_t)at;
                    at += length;
                    state = BYTES_HERE;
                }
            } else {
                state = BYTES_UNKNOWN;
            }
        }
        put_u64(cell, word);
        put_u32(cell + 8, start);
        put_u32(cell + 12, length);
        put_u32(cell + 16, (uint32_t)kind);
        put_u32(cell + 20, state);
    }
}

/* Returns the step's code, or a queued bind's code negated when one failed and
   the statement did not step. */
static int step(Statement *s) {
    Prepare *prepare = &s->connection->prepare;
    prepare->unbounded = false;
    int rc = sqlite3_step(s->stmt);
    if (prepare->unbounded) s->unbounded = true;
    return rc;
}

int32_t hsq_step(void *handle, uint32_t rewind, uint32_t numbers_as_text,
                 const uint8_t *binds, uint64_t binds_len, uint8_t *out, uint64_t n) {
    Statement *s = handle;
    if (n < (uint64_t)CELL * s->columns || n > UINT32_MAX)
        return record_error(out, n, SQLITE_MISUSE, sqlite3_errstr(SQLITE_MISUSE));
    sqlite3 *db = s->connection->db;
    sqlite3_mutex *mutex = sqlite3_db_mutex(db);
    sqlite3_mutex_enter(mutex);
    int rc = bind_queued(s, rewind != 0, binds, binds_len);
    if (rc != SQLITE_OK) {
        rc = -database_error(db, out, n, rc);
        goto finish;
    }
    rc = step(s);
    s->row = rc == SQLITE_ROW && sqlite3_column_count(s->stmt) == (int)s->columns;
    if (s->row) {
        write_row(s, numbers_as_text != 0, out, n);
    } else if (rc == SQLITE_ROW) {
        rc = record_error(out, n, SQLITE_SCHEMA, sqlite3_errstr(SQLITE_SCHEMA));
    } else if (rc != SQLITE_DONE) {
        rc = database_error(db, out, n, rc);
    }
finish:
    sqlite3_mutex_leave(mutex);
    return rc;
}

/* A result is one value for each column of each row, from the front of its
   buffer, and the text and blobs, from the back. A value is the number's 64
   bits, or how far before the end of the buffer its bytes start, then its
   length and its kind. So a result keeps its meaning when it is copied into a
   buffer of another size with both ends in place. */
enum { VALUE = 16 };

static void copy_result(const Result *r, uint8_t *out, uint64_t n) {
    if (r->front) memcpy(out, r->data, r->front);
    if (r->back) memcpy(out + n - r->back, r->data + r->size - r->back, r->back);
}

/* Makes room for more bytes, in an allocation of the statement's when the
   caller's buffer is full. */
static int result_room(Statement *s, Result *r, uint64_t more, uint64_t max) {
    uint64_t used = r->front + r->back;
    if (used > max || more > max - used) return SQLITE_TOOBIG;
    if (more <= r->size - used) return SQLITE_OK;
    uint64_t size = r->size > max / 2 ? max : 2 * r->size;
    if (size < used + more) size = used + more;
    uint8_t *data = malloc(size);
    if (!data) return SQLITE_NOMEM;
    copy_result(r, data, size);
    free(s->result.data);
    r->data = data;
    r->size = size;
    s->result = *r;
    return SQLITE_OK;
}

static int result_row(Statement *s, Result *r, uint64_t max) {
    uint64_t at = r->front;
    int rc = result_room(s, r, (uint64_t)VALUE * s->columns, max);
    if (rc != SQLITE_OK) return rc;
    r->front += (uint64_t)VALUE * s->columns;
    for (uint32_t i = 0; i < s->columns; ++i, at += VALUE) {
        int kind = s->column_types[i] = sqlite3_column_type(s->stmt, (int)i);
        uint64_t word = 0;
        int len = 0;
        if (kind == SQLITE_INTEGER) {
            word = (uint64_t)sqlite3_column_int64(s->stmt, (int)i);
        } else if (kind == SQLITE_FLOAT) {
            double real = sqlite3_column_double(s->stmt, (int)i);
            memcpy(&word, &real, sizeof word);
        } else if (kind != SQLITE_NULL) {
            const void *bytes;
            rc = value_bytes(s, i, &bytes, &len);
            if (rc == SQLITE_OK) rc = result_room(s, r, (uint64_t)len, max);
            if (rc != SQLITE_OK) return rc;
            word = r->back += (uint64_t)len;
            if (len) memcpy(r->data + r->size - word, bytes, (size_t)len);
        }
        put_u64(r->data + at, word);
        put_u32(r->data + at + 8, (uint32_t)len);
        put_u32(r->data + at + 12, (uint32_t)kind);
    }
    return SQLITE_OK;
}

static void drop_result(Statement *s) {
    free(s->result.data);
    s->result = (Result){0};
}

static unsigned take_steps(Statement *s) {
    int pages = 0, other = 0;
    sqlite3_db_status(s->connection->db, SQLITE_DBSTATUS_CACHE_HIT, &pages, &other, 1);
    uint64_t steps = (unsigned)sqlite3_stmt_status(s->stmt, SQLITE_STMTSTATUS_VM_STEP, 1)
        + (uint64_t)PAGE_STEPS * (unsigned)pages;
    return steps < UINT_MAX ? (unsigned)steps : UINT_MAX;
}

/* The caller holds the connection's mutex. */
static int collect(Statement *s, uint32_t rewind, const uint8_t *binds, uint64_t binds_len,
                   uint64_t max, uint8_t *out, uint64_t n, uint8_t *e, uint64_t e_len) {
    sqlite3 *db = s->connection->db;
    drop_result(s);
    int rc = bind_queued(s, rewind != 0, binds, binds_len);
    if (rc != SQLITE_OK) return -database_error(db, e, e_len, rc);
    Result r = {.data = out, .size = n};
    uint64_t rows = 0;
    int refused = SQLITE_OK;
    while (refused == SQLITE_OK && (rc = step(s)) == SQLITE_ROW) {
        s->row = sqlite3_column_count(s->stmt) == (int)s->columns;
        refused = s->row ? result_row(s, &r, max) : SQLITE_SCHEMA;
        ++rows;
    }
    s->row = 0;
    if (refused == SQLITE_OK && rc != SQLITE_DONE) {
        rc = database_error(db, e, e_len, rc);
        sqlite3_reset(s->stmt);
    } else {
        /* Ending a statement early can still commit, and so can fail. */
        rc = sqlite3_reset(s->stmt);
        if (rc != SQLITE_OK) {
            rc = database_error(db, e, e_len, rc);
        } else if (refused != SQLITE_OK) {
            rc = record_error(e, e_len, refused, sqlite3_errstr(refused));
        } else {
            put_u64(e, rows);
            put_u64(e + 8, r.front + r.back);
            if (s->result.data) s->result = r;
            rc = s->result.data ? SQLITE_ROW : SQLITE_DONE;
        }
    }
    if (rc != SQLITE_ROW) drop_result(s);
    return rc;
}

/* Runs the statement to its end and resets it. Returns SQLITE_DONE with the
   result in out, SQLITE_ROW when it is larger than out and waits for
   hsq_take_result, the error's code, or a queued bind's code negated as hsq_step
   does. e receives the number of rows, the result's size, and whether
   hsq_collect_now is worth a try next, or the error. */
int32_t hsq_collect(void *handle, uint32_t rewind, const uint8_t *binds, uint64_t binds_len,
                    uint64_t max, uint8_t *out, uint64_t n, uint8_t *e, uint64_t e_len) {
    Statement *s = handle;
    if (e_len < 260) return SQLITE_MISUSE;
    sqlite3 *db = s->connection->db;
    sqlite3_mutex *mutex = sqlite3_db_mutex(db);
    sqlite3_mutex_enter(mutex);
    s->connection->turn = 0;
    take_steps(s);
    int rc = collect(s, rewind, binds, binds_len, max, out, n, e, e_len);
    s->steps = take_steps(s);
    if (s->wait) --s->wait;
    if (rc == SQLITE_DONE)
        put_u32(e + 16, s->connection->dir && !s->unbounded && !s->wait && s->steps <= NOW_STEPS
                            && sqlite3_stmt_readonly(s->stmt) && sqlite3_get_autocommit(db));
    sqlite3_mutex_leave(mutex);
    return rc;
}

static int stop_now(void *unused) {
    (void)unused;
    return 1;
}

/* hsq_collect on the caller's thread, for a statement that only reads and whose
   last run was short. It never waits: not for the connection, a lock or the disk.
   Returns SQLITE_DONE with the result, or SQLITE_OK when it gave up, for any
   reason, and then the statement is as it was and hsq_collect runs it. */
int32_t hsq_collect_now(void *handle, uint32_t rewind, const uint8_t *binds, uint64_t binds_len,
                        uint64_t max, uint8_t *out, uint64_t n, uint8_t *e, uint64_t e_len) {
    Statement *s = handle;
    Connection *connection = s->connection;
    sqlite3 *db = connection->db;
    sqlite3_mutex *mutex = sqlite3_db_mutex(db);
    DirVfs *dir = connection->dir;
    if (e_len < 260 || !dir || sqlite3_mutex_try(mutex) != SQLITE_OK) return SQLITE_OK;
    int rc = SQLITE_OK;
    if (connection->turn + s->steps > NOW_TURN || s->unbounded || !sqlite3_stmt_readonly(s->stmt)
        || !sqlite3_get_autocommit(db))
        goto finish;
    if (max > n) max = n;
    if (max > NOW_BYTES) max = NOW_BYTES;
    dir->now = connection->prepare.refuse = true;
    dir->reads = 0;
    int length = sqlite3_limit(db, SQLITE_LIMIT_LENGTH, NOW_BYTES);
    take_steps(s);
    sqlite3_progress_handler(db, NOW_STEPS, stop_now, NULL);
    rc = collect(s, rewind, binds, binds_len, max, out, n, e, e_len);
    sqlite3_progress_handler(db, 0, NULL, NULL);
    sqlite3_limit(db, SQLITE_LIMIT_LENGTH, length);
    dir->now = connection->prepare.refuse = false;
    s->steps = take_steps(s);
    connection->turn += s->steps;
    if (rc == SQLITE_DONE) {
        s->refused = 0;
        put_u32(e + 16, s->steps <= NOW_STEPS);
    } else {
        rc = SQLITE_OK;
        if (s->refused < 8) ++s->refused;
        s->wait = 1u << s->refused;
    }
finish:
    sqlite3_mutex_leave(mutex);
    return rc;
}

int32_t hsq_take_result(void *handle, uint8_t *out, uint64_t n) {
    Statement *s = handle;
    if (!s->result.data || n < s->result.front + s->result.back) return SQLITE_MISUSE;
    copy_result(&s->result, out, n);
    drop_result(s);
    return SQLITE_OK;
}

int32_t hsq_reset(void *handle, uint8_t *e, uint64_t e_len) {
    Statement *s = handle;
    sqlite3 *db = s->connection->db;
    sqlite3_mutex *mutex = sqlite3_db_mutex(db);
    sqlite3_mutex_enter(mutex);
    int rc = sqlite3_reset(s->stmt);
    s->row = 0;
    if (rc != SQLITE_OK) rc = database_error(db, e, e_len, rc);
    sqlite3_mutex_leave(mutex);
    return rc;
}

int32_t hsq_finalize(void *handle) {
    Statement *s = handle;
    int rc = sqlite3_finalize(s->stmt);
    int closed = release_connection(s->connection);
    drop_result(s);
    free(s);
    return rc == SQLITE_OK ? closed : rc;
}

int32_t hsq_close(void *handle) { return release_connection(handle); }

void hsq_errstr(int32_t code, uint8_t *e, uint64_t e_len) {
    record_error(e, e_len, code, sqlite3_errstr(code));
}

typedef struct {
    Connection *connection;
    uint64_t count;
    sqlite3_stmt *begin, *commit, *rollback;
    Statement *items[];
} Batch;

int32_t hsq_finalize_batch(void *handle) {
    Batch *batch = handle;
    for (uint64_t i = 0; i < batch->count; ++i) hsq_finalize(batch->items[i]);
    sqlite3_finalize(batch->begin);
    sqlite3_finalize(batch->commit);
    sqlite3_finalize(batch->rollback);
    int rc = release_connection(batch->connection);
    free(batch);
    return rc;
}

static int prepare_control(sqlite3 *db, const char *sql, sqlite3_stmt **out) {
    return sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, out, NULL);
}

void *hsq_prepare_batch(void *handle, const uint8_t *sql, uint64_t n, uint64_t count,
                        uint8_t *e, uint64_t e_len) {
    Connection *connection = handle;
    sqlite3 *db = connection->db;
    if (e_len < 260) return NULL;
    if (count > (SIZE_MAX - sizeof(Batch)) / sizeof(Statement *)) {
        database_error(NULL, e, e_len, SQLITE_TOOBIG);
        return NULL;
    }
    Batch *batch = calloc(1, sizeof *batch + count * sizeof *batch->items);
    if (!batch) {
        database_error(NULL, e, e_len, SQLITE_NOMEM);
        return NULL;
    }
    batch->connection = connection;
    atomic_fetch_add_explicit(&connection->refs, 1, memory_order_relaxed);
    sqlite3_mutex *mutex = sqlite3_db_mutex(db);
    sqlite3_mutex_enter(mutex);
    int rc = prepare_control(db, "BEGIN IMMEDIATE", &batch->begin);
    if (!rc) rc = prepare_control(db, "COMMIT", &batch->commit);
    if (!rc) rc = prepare_control(db, "ROLLBACK", &batch->rollback);
    if (rc) database_error(db, e, e_len, rc);
    connection->prepare.batching = true;
    while (!rc && batch->count < count) {
        if (n < 8 || get_u64(sql) > n - 8) {
            rc = database_error(NULL, e, e_len, SQLITE_MISUSE);
            break;
        }
        uint64_t size = get_u64(sql);
        Statement *s = hsq_prepare(handle, sql + 8, size, e, e_len);
        if (!s) {
            rc = SQLITE_ERROR;
            break;
        }
        batch->items[batch->count++] = s;
        sql += 8 + size;
        n -= 8 + size;
    }
    connection->prepare.batching = false;
    sqlite3_mutex_leave(mutex);
    if (!rc) return batch;
    hsq_finalize_batch(batch);
    return NULL;
}

uint32_t hsq_batch_has_rows(void *handle) {
    Batch *batch = handle;
    sqlite3_mutex *mutex = sqlite3_db_mutex(batch->connection->db);
    sqlite3_mutex_enter(mutex);
    uint32_t rows = 0;
    for (uint64_t i = 0; i < batch->count; ++i) {
        if (sqlite3_column_count(batch->items[i]->stmt) != 0) {
            rows = 1;
            break;
        }
    }
    sqlite3_mutex_leave(mutex);
    return rows;
}

static int control(sqlite3_stmt *stmt, uint8_t *e, uint64_t e_len) {
    int rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) database_error(sqlite3_db_handle(stmt), e, e_len, rc);
    sqlite3_reset(stmt);
    return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

/* Each outcome has room for a diagnostic, columns, changes, row count and
   byte count. Compact the two ends of collect's result before the next one. */
enum { OUTCOME_HEADER = 288 };

int32_t hsq_run_batch(void *handle, const uint8_t *p, uint64_t n, uint64_t count,
                      uint8_t *out, uint64_t room, uint8_t *e, uint64_t e_len) {
    Batch *batch = handle;
    Connection *connection = batch->connection;
    sqlite3 *db = connection->db;
    if (e_len < 260 || count > room / OUTCOME_HEADER)
        return database_error(NULL, e, e_len, SQLITE_MISUSE);
    room -= count * OUTCOME_HEADER;
    sqlite3_mutex *mutex = sqlite3_db_mutex(db);
    sqlite3_mutex_enter(mutex);
    connection->turn = 0;
    int rc = control(batch->begin, e, e_len);
    if (rc) goto finish;
    connection->prepare.batching = true;
    for (uint64_t i = 0; i < count; ++i) {
        if (n < 24 || get_u64(p) >= batch->count || get_u64(p + 16) > n - 24) {
            rc = record_error(e, e_len, SQLITE_RANGE, "sqlite: invalid batch statement");
            break;
        }
        Statement *s = batch->items[get_u64(p)];
        if (get_u64(p + 8) != (uint64_t)sqlite3_bind_parameter_count(s->stmt)) {
            rc = record_error(e, e_len, SQLITE_RANGE, "sqlite: wrong batch parameter count");
            break;
        }
        uint64_t size = get_u64(p + 16);
        uint8_t *data = out + OUTCOME_HEADER;
        sqlite3_int64 before = sqlite3_total_changes64(db);
        rc = collect(s, 0, p + 24, size, room, data, room, e, e_len);
        sqlite3_clear_bindings(s->stmt);
        p += 24 + size;
        n -= 24 + size;
        bool changed = sqlite3_total_changes64(db) != before;
        if (rc == SQLITE_DONE) {
            uint64_t rows = get_u64(e), bytes = get_u64(e + 8);
            uint64_t front = rows * s->columns * VALUE;
            uint64_t back = bytes - front;
            if (back) memmove(data + front, data + room - back, back);
            put_u32(out, 0);
            put_u32(out + 260, s->columns);
            put_u64(out + 264, changed ? (uint64_t)sqlite3_changes64(db) : 0);
            put_u64(out + 272, rows);
            put_u64(out + 280, bytes);
            room -= bytes;
            out = data + bytes;
        } else if ((rc & 255) == SQLITE_CONSTRAINT && sqlite3_get_autocommit(db) == 0 &&
                   !changed) {
            memcpy(out, e, 260);
            out = data;
        } else {
            break;
        }
        rc = SQLITE_OK;
    }
    connection->prepare.batching = false;
    if (!rc && n) rc = database_error(NULL, e, e_len, SQLITE_MISUSE);
    if (!rc) rc = control(batch->commit, e, e_len);
    if (rc && !sqlite3_get_autocommit(db)) control(batch->rollback, NULL, 0);
finish:
    sqlite3_mutex_leave(mutex);
    return rc;
}
