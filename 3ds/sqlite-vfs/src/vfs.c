// Copyright: Anki 3DS contributors
// License: GNU AGPL, version 3 or later.
// SD-only SQLite VFS. All database locks are conservative exclusive directory
// locks, including SHARED requests. Stale locks fail closed after an unclean
// exit; only an offline operator may remove them. No shared-memory WAL support.
#include <3ds.h>
#include <sqlite3.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <malloc.h>

#define PATH_LIMIT 512
// Clamshell: any app folder under sdmc:/3ds/ (Clamshell uses sdmc:/3ds/clamshell/)
#define PREFIX "sdmc:/3ds/"
typedef struct {
    sqlite3_file base;
    Handle handle;
    int lock;
    int delete_on_close;
    char path[PATH_LIMIT];
    // Clamshell: writes waiting to go to the card as one (see write_file)
    unsigned char *wbuf;
    sqlite3_int64 woff;
    int wlen;
    int is_wal, commit_pending;
} SdFile;
static FS_Archive archive;
static int archive_open;
static u32 flush_count;
static Result last_result;
static int failed(Result r) { last_result = r; return R_FAILED(r); }

static int missing(Result r) { return R_SUMMARY(r) == RS_NOTFOUND; }

// Clamshell: how many SD operations of each kind, and how long they took,
// since the last clamshell_vfs_stats call: 0 reads, 1 writes, 2 flushes, 3 other.
static u64 io_count[4], io_ticks[4];
#define IO_BEGIN u64 io_t0_ = svcGetSystemTick()
#define IO_END(kind) (io_count[kind]++, io_ticks[kind] += svcGetSystemTick() - io_t0_)
static Result counted(Result r, u64 t0) { io_count[3]++; io_ticks[3] += svcGetSystemTick() - t0; return r; }
#define OTHER(call) counted((call), svcGetSystemTick())
void clamshell_vfs_stats(u64 out[8]) {
    for (int k = 0; k < 4; k++) {
        out[2 * k] = io_count[k];
        out[2 * k + 1] = io_ticks[k] / (SYSCLOCK_ARM11 / 1000);
        io_count[k] = io_ticks[k] = 0;
    }
}

// Clamshell: on real hardware an SD operation failed where the emulator
// succeeds. Record what failed, with Horizon's result code, so it can be
// diagnosed; and retry, in case the card was briefly busy.
static void log_failure(const char *op, const char *path, sqlite3_int64 off, int n, Result r, int attempt) {
    FILE *f = fopen("sdmc:/3ds/clamshell/vfs-errors.txt", "a");
    if (!f) return;
    fprintf(f, "%s %s off=%lld n=%d result=0x%08lx attempt=%d\n", op, path, (long long)off, n, (unsigned long)r,
            attempt);
    fclose(f);
}
#define RETRIES 3
static FS_Path fs_path(const char *s) { return fsMakePath(PATH_ASCII, s + 5); }
static int valid(const char *s) {
    if (!s) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p >= 128) return 0;
    }
    return s && strlen(s) < PATH_LIMIT - 8 &&
        strncmp(s, PREFIX, strlen(PREFIX)) == 0 &&
        !strstr(s, "..") && !strstr(s, "//") && !strchr(s, '\\');
}

static void lock_path(SdFile *f, char *out) { strcpy(out, f->path); strcat(out, ".lock"); }
static int unlock(sqlite3_file *p, int level) {
    SdFile *f = (SdFile *)p;
    if (f->lock && level == SQLITE_LOCK_NONE) {
        char path[PATH_LIMIT]; lock_path(f, path);
        if (failed(OTHER(FSUSER_DeleteDirectory(archive, fs_path(path))))) return SQLITE_IOERR_UNLOCK;
    }
    f->lock = level; return SQLITE_OK;
}
// ---------------------------------------------------------------- raw I/O

// One FSFILE_Read, retried; *count says how much arrived (short at the end).
static int raw_read(SdFile *f, void *buffer, int n, sqlite3_int64 off, u32 *count) {
    Result r = 0;
    for (int attempt = 1; attempt <= RETRIES; attempt++) {
        *count = 0;
        IO_BEGIN;
        r = FSFILE_Read(f->handle, count, off, buffer, n);
        IO_END(0);
        if (R_SUCCEEDED(r)) return SQLITE_OK;
        log_failure("read", f->path, off, n, r, attempt);
        // reading at or past the end is a short read to SQLite, not an error
        u64 size = 0;
        if (R_SUCCEEDED(FSFILE_GetSize(f->handle, &size)) && (u64)off >= size) {
            *count = 0;
            return SQLITE_OK;
        }
        svcSleepThread(5 * 1000000LL);
    }
    last_result = r;
    return SQLITE_IOERR_READ;
}
static int raw_write(SdFile *f, const void *buffer, int n, sqlite3_int64 off) {
    for (int attempt = 1; attempt <= RETRIES; attempt++) {
        u32 count = 0;
        IO_BEGIN;
        Result r = FSFILE_Write(f->handle, &count, off, buffer, n, 0);
        IO_END(1);
        if (R_SUCCEEDED(r) && count == (u32)n) return SQLITE_OK;
        last_result = r;
        log_failure("write", f->path, off, n, r, attempt);
        svcSleepThread(5 * 1000000LL);
    }
    return SQLITE_IOERR_WRITE;
}

// ---------------------------------------------------------------- read cache
// Clamshell: every FSFILE_Read is a slow request to the system (about 4 ms on
// a New 3DS for one 4 KB page), and SQLite reads a page at a time. Reading 32
// KB blocks and keeping the last 64 of them (2 MB) needs far fewer requests,
// above all when a deck is first opened. Writes update cached blocks, so they
// always match the file.

#define RBLOCK (32 * 1024)
#define RBLOCKS 64
typedef struct {
    const SdFile *owner;
    sqlite3_int64 start;
    int valid;  // bytes read (less near the end of the file)
    u32 used;   // for least-recently-used replacement
    unsigned char *data;
} RBlock;
static RBlock rcache[RBLOCKS];
static u32 rclock;

static void cache_drop(const SdFile *f) {
    for (int i = 0; i < RBLOCKS; i++)
        if (rcache[i].owner == f) rcache[i].owner = NULL;
}
static RBlock *cache_find(const SdFile *f, sqlite3_int64 start) {
    for (int i = 0; i < RBLOCKS; i++)
        if (rcache[i].owner == f && rcache[i].start == start) return &rcache[i];
    return NULL;
}
// copies a write into any cached block it touches
static void cache_update(const SdFile *f, const unsigned char *buf, int n, sqlite3_int64 off) {
    for (int i = 0; i < RBLOCKS; i++) {
        RBlock *b = &rcache[i];
        if (b->owner != f || off >= b->start + RBLOCK || off + n <= b->start) continue;
        sqlite3_int64 lo = off > b->start ? off : b->start;
        sqlite3_int64 hi = off + n < b->start + RBLOCK ? off + n : b->start + RBLOCK;
        if (lo > b->start + b->valid) {  // past what was read: a gap we don't know
            b->owner = NULL;
            continue;
        }
        memcpy(b->data + (lo - b->start), buf + (lo - off), (size_t)(hi - lo));
        if (hi - b->start > b->valid) b->valid = (int)(hi - b->start);
    }
}

// ---------------------------------------------------------------- write buffer
// Clamshell: SQLite writes each write-ahead log frame as a 24-byte header and
// a 4 KB page, two requests of ~15 ms each on a 3DS: about 26 for one answer.
// Consecutive writes are gathered and sent as one. In the log, the frame that
// commits a transaction (its header gives the database size) is sent at once,
// so a saved answer is on the card as soon as SQLite says so.

#define WBUF_CAP (256 * 1024)
static char wal_to_blank[PATH_LIMIT];

static int flush_writes(SdFile *f) {
    if (!f->wlen) return SQLITE_OK;
    int rc = raw_write(f, f->wbuf, f->wlen, f->woff);
    f->wlen = 0;
    return rc;
}

static int close_file(sqlite3_file *p) {
    SdFile *f = (SdFile *)p;
    int frc = flush_writes(f);
    if (frc == SQLITE_OK && f->is_wal && wal_to_blank[0] && strcmp(f->path, wal_to_blank) == 0) {
        static const unsigned char zeros[32];
        frc = raw_write(f, zeros, sizeof zeros, 0);  // checkpointed: blank the header (see control)
        wal_to_blank[0] = 0;
    }
    cache_drop(f);
    free(f->wbuf);
    f->wbuf = NULL;
    int rc = failed(FSFILE_Close(f->handle)) ? SQLITE_IOERR_CLOSE : SQLITE_OK;
    if (rc == SQLITE_OK) rc = frc;
    // A failed close keeps the lock in place; do not permit another writer.
    if (rc == SQLITE_OK) rc = unlock(p, SQLITE_LOCK_NONE);
    if (rc == SQLITE_OK && f->delete_on_close && failed(FSUSER_DeleteFile(archive, fs_path(f->path)))) rc = SQLITE_IOERR_DELETE;
    p->pMethods = NULL; return rc;
}
static int read_file(sqlite3_file *p, void *buffer, int n, sqlite3_int64 off) {
    SdFile *f = (SdFile *)p;
    if (off < 0) return SQLITE_IOERR_READ;
    unsigned char *out = buffer;
    while (n > 0) {
        sqlite3_int64 start = off - off % RBLOCK;
        RBlock *b = cache_find(f, start);
        if (!b) {
            // pending writes go out first, so the block read matches the file
            if (f->wlen && f->woff < start + RBLOCK && f->woff + f->wlen > start) {
                int rc = flush_writes(f);
                if (rc != SQLITE_OK) return rc;
            }
            int victim = 0;
            for (int i = 1; i < RBLOCKS; i++)
                if (!rcache[i].owner || (rcache[victim].owner && rcache[i].used < rcache[victim].used)) victim = i;
            b = &rcache[victim];
            if (!b->data) b->data = malloc(RBLOCK);
            if (!b->data) {  // no memory for the cache: read directly
                u32 count = 0;
                int rc = raw_read(f, out, n, off, &count);
                if (rc != SQLITE_OK) return rc;
                if (count != (u32)n) { memset(out + count, 0, n - count); return SQLITE_IOERR_SHORT_READ; }
                return SQLITE_OK;
            }
            u32 count = 0;
            b->owner = NULL;
            int rc = raw_read(f, b->data, RBLOCK, start, &count);
            if (rc != SQLITE_OK) return rc;
            b->owner = f;
            b->start = start;
            b->valid = (int)count;
        }
        b->used = ++rclock;
        int in_block = (int)(off - start);
        int take = RBLOCK - in_block < n ? RBLOCK - in_block : n;
        if (in_block + take > b->valid) {  // the file ends here
            int have = b->valid > in_block ? b->valid - in_block : 0;
            if (have) memcpy(out, b->data + in_block, have);
            memset(out + have, 0, n - have);
            return SQLITE_IOERR_SHORT_READ;
        }
        memcpy(out, b->data + in_block, take);
        out += take;
        off += take;
        n -= take;
    }
    return SQLITE_OK;
}
static int write_file(sqlite3_file *p, const void *buffer, int n, sqlite3_int64 off) {
    SdFile *f = (SdFile *)p;
    if (off < 0) return SQLITE_IOERR_WRITE;
    const unsigned char *in = buffer;
    cache_update(f, in, n, off);
    if (!f->wbuf) f->wbuf = malloc(WBUF_CAP);
    if (!f->wbuf || n > WBUF_CAP) {
        int rc = flush_writes(f);
        return rc != SQLITE_OK ? rc : raw_write(f, in, n, off);
    }
    if (f->wlen && (off != f->woff + f->wlen || f->wlen + n > WBUF_CAP)) {
        int rc = flush_writes(f);
        if (rc != SQLITE_OK) return rc;
    }
    if (!f->wlen) f->woff = off;
    memcpy(f->wbuf + f->wlen, in, n);
    f->wlen += n;
    if (f->is_wal) {
        if (f->commit_pending) {  // the committing frame's page: send the transaction now
            f->commit_pending = 0;
            return flush_writes(f);
        }
        // a frame header whose "database size after commit" field is set
        if (n == 24 && (in[4] | in[5] | in[6] | in[7])) f->commit_pending = 1;
    }
    return SQLITE_OK;
}
static int truncate_file(sqlite3_file *p, sqlite3_int64 n) {
    SdFile *f = (SdFile *)p;
    int rc = flush_writes(f);
    if (rc != SQLITE_OK) return rc;
    cache_drop(f);
    return n < 0 || failed(OTHER(FSFILE_SetSize(f->handle, n))) ? SQLITE_IOERR_TRUNCATE : SQLITE_OK;
}
static int sync_file(sqlite3_file *p, int flags) {
    (void)flags;
    SdFile *f = (SdFile *)p;
    int rc = flush_writes(f);
    if (rc != SQLITE_OK) return rc;
    for (int attempt = 1; attempt <= RETRIES; attempt++) {
        IO_BEGIN;
        Result r = FSFILE_Flush(f->handle);
        IO_END(2);
        if (R_SUCCEEDED(r)) { ++flush_count; return SQLITE_OK; }
        last_result = r;
        log_failure("flush", f->path, 0, 0, r, attempt);
        svcSleepThread(5 * 1000000LL);
    }
    return SQLITE_IOERR_FSYNC;
}
static int size_file(sqlite3_file *p, sqlite3_int64 *n) {
    SdFile *f = (SdFile *)p;
    u64 size;
    if (failed(OTHER(FSFILE_GetSize(f->handle, &size)))) {
        log_failure("size", f->path, 0, 0, last_result, 1);
        return SQLITE_IOERR_FSTAT;
    }
    *n = (sqlite3_int64)size;
    if (f->wlen && f->woff + f->wlen > *n) *n = f->woff + f->wlen;  // writes not sent yet
    return SQLITE_OK;
}
static int lock_file(sqlite3_file *p, int level) {
    SdFile *f = (SdFile *)p;
    // SQLITE_LOCK_NONE is a request to release, not acquire. It reaches here
    // whenever a transaction ends, so it must not take the lock marker.
    if (level <= f->lock) return SQLITE_OK;
    if (level > SQLITE_LOCK_NONE) {
        char path[PATH_LIMIT]; lock_path(f, path);
        Result created = OTHER(FSUSER_CreateDirectory(archive, fs_path(path), 0));
        if (R_FAILED(created)) {
            Handle dir;
            Result probed = OTHER(FSUSER_OpenDirectory(&dir, archive, fs_path(path)));
            int owned_by_this_file = R_SUCCEEDED(probed) && f->lock;
            if (R_SUCCEEDED(probed)) FSDIR_Close(dir);
            if (!owned_by_this_file) {
                last_result = created;
                return SQLITE_BUSY;
            }
        }
    }
    f->lock = level; return SQLITE_OK;
}
static int reserved(sqlite3_file *p, int *out) {
    SdFile *f = (SdFile *)p;
    if (f->lock) { *out = f->lock >= SQLITE_LOCK_RESERVED; return SQLITE_OK; }
    char path[PATH_LIMIT]; lock_path(f, path);
    Handle dir; Result r = OTHER(FSUSER_OpenDirectory(&dir, archive, fs_path(path)));
    if (R_SUCCEEDED(r)) { FSDIR_Close(dir); *out = 1; return SQLITE_OK; }
    if (missing(r)) { *out = 0; return SQLITE_OK; }
    last_result = r; return SQLITE_IOERR_CHECKRESERVEDLOCK;
}
// Clamshell: growing a file is very slow on the 3DS's FAT (each new cluster
// costs a search of the table): a fresh write-ahead log made the first saves
// of every session take 2.3 s each. So the log file is kept between sessions.
// SQLite asks whether to keep it (SQLITE_FCNTL_PERSIST_WAL) only once a
// closing checkpoint has succeeded; then the log's header is blanked as it
// closes, so a later session - or a downloaded collection put in place of
// this one - never replays it. After a crash the header is intact and SQLite
// recovers from the log as usual.
static int control(sqlite3_file *p, int op, void *arg) {
    if (op == SQLITE_FCNTL_LOCKSTATE) { *(int *)arg = ((SdFile *)p)->lock; return SQLITE_OK; }
    if (op == SQLITE_FCNTL_PERSIST_WAL) {
        int *v = arg;
        if (*v < 0) {  // the question SQLite asks when closing, after a good checkpoint
            *v = 1;
            snprintf(wal_to_blank, sizeof wal_to_blank, "%s-wal", ((SdFile *)p)->path);
        }
        return SQLITE_OK;
    }
    return SQLITE_NOTFOUND;
}
static int sector(sqlite3_file *p) { (void)p; return 4096; }
static int characteristics(sqlite3_file *p) { (void)p; return 0; }
static const sqlite3_io_methods methods = {
    .iVersion = 1, .xClose = close_file, .xRead = read_file, .xWrite = write_file,
    .xTruncate = truncate_file, .xSync = sync_file, .xFileSize = size_file,
    .xLock = lock_file, .xUnlock = unlock, .xCheckReservedLock = reserved,
    .xFileControl = control, .xSectorSize = sector, .xDeviceCharacteristics = characteristics
};
static int open_file(sqlite3_vfs *v, const char *path, sqlite3_file *p, int flags, int *out) {
    (void)v;
    memset(p, 0, sizeof(SdFile));
    if (!valid(path)) return SQLITE_CANTOPEN;
    SdFile *f = (SdFile *)p;
    u32 mode = FS_OPEN_READ;
    if (flags & SQLITE_OPEN_READWRITE) mode |= FS_OPEN_WRITE;
    if (flags & SQLITE_OPEN_CREATE) mode |= FS_OPEN_CREATE;
    if (flags & SQLITE_OPEN_EXCLUSIVE) {
        if (failed(OTHER(FSUSER_CreateFile(archive, fs_path(path), 0, 0)))) return SQLITE_CANTOPEN;
    }
    if (failed(OTHER(FSUSER_OpenFile(&f->handle, archive, fs_path(path), mode, 0)))) return SQLITE_CANTOPEN;
    strcpy(f->path, path);
    f->delete_on_close = flags & SQLITE_OPEN_DELETEONCLOSE;
    size_t len = strlen(path);
    f->is_wal = len > 4 && strcmp(path + len - 4, "-wal") == 0;
    p->pMethods = &methods;
    if (out) *out = flags;
    return SQLITE_OK;
}
static int delete_file(sqlite3_vfs *v, const char *path, int sync_dir) {
    (void)v; (void)sync_dir;
    if (!valid(path)) return SQLITE_IOERR_DELETE;
    Result r = OTHER(FSUSER_DeleteFile(archive, fs_path(path)));
    if (R_SUCCEEDED(r) || missing(r)) return SQLITE_OK;
    last_result = r; return SQLITE_IOERR_DELETE;
}
static int access_file(sqlite3_vfs *v, const char *path, int flags, int *out) {
    (void)v;
    if (!valid(path)) return SQLITE_IOERR_ACCESS;
    Handle h;
    Result r = OTHER(FSUSER_OpenFile(&h, archive, fs_path(path), FS_OPEN_READ | (flags == SQLITE_ACCESS_READWRITE ? FS_OPEN_WRITE : 0), 0));
    if (R_SUCCEEDED(r)) { FSFILE_Close(h); *out = 1; return SQLITE_OK; }
    if (missing(r)) { *out = 0; return SQLITE_OK; }
    last_result = r; return SQLITE_IOERR_ACCESS;
}
static int full_path(sqlite3_vfs *v, const char *path, int n, char *out) {
    (void)v;
    if (!valid(path) || strlen(path) >= (size_t)n) return SQLITE_CANTOPEN;
    strcpy(out, path); return SQLITE_OK;
}
static int randomness(sqlite3_vfs *v, int n, char *out) {
    (void)v;
    if (failed(psInit())) return 0;
    Result r = PS_GenerateRandomBytes(out, n);
    psExit();
    if (failed(r)) return 0;
    return n;
}
static int sleep_us(sqlite3_vfs *v, int n) { (void)v; svcSleepThread((s64)n * 1000); return n; }
static int current_time(sqlite3_vfs *v, double *out) {
    (void)v; *out = (double)time(NULL) / 86400.0 + 2440587.5; return SQLITE_OK;
}
static int last_error(sqlite3_vfs *v, int n, char *out) {
    (void)v; snprintf(out, n, "Horizon FS result 0x%08lx", (unsigned long)last_result); return (int)last_result;
}
static sqlite3_vfs vfs = {
    .iVersion = 1, .szOsFile = sizeof(SdFile), .mxPathname = PATH_LIMIT,
    .zName = "anki-3ds-sd", .xOpen = open_file, .xDelete = delete_file,
    .xAccess = access_file, .xFullPathname = full_path, .xRandomness = randomness,
    .xSleep = sleep_us, .xCurrentTime = current_time, .xGetLastError = last_error
};
int sqlite3_os_init(void) {
    if (!archive_open) {
        if (failed(FSUSER_OpenArchive(&archive, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) return SQLITE_CANTOPEN;
        archive_open = 1;
    }
    return sqlite3_vfs_register(&vfs, 1);
}
int sqlite3_os_end(void) {
    if (archive_open) FSUSER_CloseArchive(archive);
    archive_open = 0; return SQLITE_OK;
}
// SQLite's OS_OTHER default mutex is a no-op. Override it before initialization
// with libctru recursive locks. Do not call pthread from C: pthread-3ds exports
// the Rust libc layout (40 bytes), while newlib's C pthread_mutex_t differs.
struct sqlite3_mutex { RecursiveLock mutex; int dynamic; };
static sqlite3_mutex static_mutexes[12];
static int mutex_init(void) {
    for (int i = 0; i < 12; ++i) RecursiveLock_Init(&static_mutexes[i].mutex);
    return SQLITE_OK;
}
static int mutex_end(void) { return SQLITE_OK; }
static sqlite3_mutex *mutex_alloc(int kind) {
    if (kind >= 2) return kind < 14 ? &static_mutexes[kind - 2] : NULL;
    sqlite3_mutex *m = malloc(sizeof(*m));
    if (!m) return NULL;
    m->dynamic = 1;
    RecursiveLock_Init(&m->mutex);
    return m;
}
static void mutex_free(sqlite3_mutex *m) { if (m && m->dynamic) free(m); }
static void mutex_enter(sqlite3_mutex *m) { if (m) RecursiveLock_Lock(&m->mutex); }
static int mutex_try(sqlite3_mutex *m) { return !m || RecursiveLock_TryLock(&m->mutex) == 0 ? SQLITE_OK : SQLITE_BUSY; }
static void mutex_leave(sqlite3_mutex *m) { if (m) RecursiveLock_Unlock(&m->mutex); }
int anki_3ds_vfs_register(void) {
    static int configured;
    static sqlite3_mutex_methods mutexes = { mutex_init, mutex_end, mutex_alloc,
        mutex_free, mutex_enter, mutex_try, mutex_leave, NULL, NULL };
    if (!configured) {
        int rc = sqlite3_config(SQLITE_CONFIG_MUTEX, &mutexes);
        if (rc != SQLITE_OK) return rc;
        configured = 1;
    }
    return sqlite3_initialize();
}
u32 anki_3ds_vfs_flushes(void) { return flush_count; }
u32 anki_3ds_vfs_last_result(void) { return last_result; }
u32 anki_3ds_heap_used(void) { return mallinfo().uordblks; }
