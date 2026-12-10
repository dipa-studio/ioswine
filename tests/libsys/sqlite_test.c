/* Host-independent test program for libsqlite3 via dyld shared cache. */
#include <stddef.h>
#include <stdint.h>

typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;

#define SQLITE_OK          0
#define SQLITE_BUSY        5
#define SQLITE_ROW         100
#define SQLITE_DONE        101

#define SQLITE_OPEN_READONLY         0x00000001
#define SQLITE_OPEN_READWRITE        0x00000002
#define SQLITE_OPEN_CREATE           0x00000004
#define SQLITE_OPEN_FILEPROTECTION_COMPLETEUNTILFIRSTUSERAUTHENTICATION 0x00300000

int sqlite3_open_v2(const char *filename, sqlite3 **ppDb, int flags, const char *zVfs);
int sqlite3_close_v2(sqlite3 *db);
int sqlite3_close(sqlite3 *db);
int sqlite3_exec(sqlite3 *db, const char *sql, int (*callback)(void *, int, char **, char **), void *arg, char **errmsg);
int sqlite3_prepare_v2(sqlite3 *db, const char *zSql, int nByte, sqlite3_stmt **ppStmt, const char **pzTail);
int sqlite3_step(sqlite3_stmt *pStmt);
int sqlite3_finalize(sqlite3_stmt *pStmt);
const unsigned char *sqlite3_column_text(sqlite3_stmt *pStmt, int iCol);
int sqlite3_column_int(sqlite3_stmt *pStmt, int iCol);
const char *sqlite3_errmsg(sqlite3 *db);
int sqlite3_extended_errcode(sqlite3 *db);
int sqlite3_system_errno(sqlite3 *db);

int puts(const char *s);
int printf(const char *fmt, ...);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
int open(const char *path, int flags, ...);
int close(int fd);
int fcntl(int fd, int cmd, ...);
int *__error(void);
struct timebase_info { uint32_t numer, denom; };
int mach_timebase_info(struct timebase_info *info);
uint64_t mach_absolute_time(void);
int unlink(const char *pathname);
void exit(int status);

/* arm64 Darwin struct flocktimeout: flock followed by a relative timespec. */
struct lock_request {
    int64_t start, len;
    int32_t pid;
    int16_t type, whence;
    int64_t sec, nsec;
};

#define CHECK_LOCK(expr) do { if (!(expr)) { \
    printf("sqlite_test:%d: %s (errno %d)\n", __LINE__, #expr, *__error()); \
    exit(1); \
} } while (0)

static void test_timed_lock(const char *path) {
    enum { OFD_SETLK = 90, OFD_SETLKWTIMEOUT = 93, WRLCK = 3, UNLCK = 2 };
    int holder = open(path, 2 /* O_RDWR */);
    int other = open(path, 2);
    CHECK_LOCK(holder >= 0 && other >= 0);

    /* The command, range and 30-second uncontended request from Core Data. */
    struct lock_request req = { .start = 120, .len = 1, .type = WRLCK, .sec = 30 };
    CHECK_LOCK(fcntl(holder, OFD_SETLKWTIMEOUT, &req) == 0);
    req.sec = 0;
    req.nsec = 10000000;
    struct timebase_info tb;
    CHECK_LOCK(mach_timebase_info(&tb) == 0 && tb.denom != 0);
    uint64_t start = mach_absolute_time();
    CHECK_LOCK(fcntl(other, OFD_SETLKWTIMEOUT, &req) == -1 && *__error() == 60 /* ETIMEDOUT */);
    CHECK_LOCK((mach_absolute_time() - start) * tb.numer >= (uint64_t)req.nsec * tb.denom);
    req.type = UNLCK;
    CHECK_LOCK(fcntl(holder, OFD_SETLK, &req) == 0);
    req.type = WRLCK;
    CHECK_LOCK(fcntl(other, OFD_SETLKWTIMEOUT, &req) == 0);
    CHECK_LOCK(fcntl(-1, OFD_SETLKWTIMEOUT, &req) == -1 && *__error() == 9 /* EBADF */);
    CHECK_LOCK(fcntl(holder, OFD_SETLKWTIMEOUT, (void *)1) == -1 && *__error() == 14 /* EFAULT */);
    req.nsec = 1000000000;
    CHECK_LOCK(fcntl(holder, OFD_SETLKWTIMEOUT, &req) == -1 && *__error() == 22 /* EINVAL */);
    CHECK_LOCK(close(other) == 0 && close(holder) == 0);
}

static int journal_mode(void *arg, int cols, char **values, char **names) {
    (void)names;
    *(int *)arg = cols == 1 && values[0] && strcmp(values[0], "wal") == 0;
    return 0;
}

static void expect_sql(sqlite3 *db, const char *sql, int expected) {
    int rc = sqlite3_exec(db, sql, 0, 0, 0);
    if (rc != expected) {
        printf("%s: expected %d, got %d (extended %d, OS errno %d: %s)\n", sql, expected, rc,
               sqlite3_extended_errcode(db), sqlite3_system_errno(db), sqlite3_errmsg(db));
        exit(1);
    }
}

static sqlite3 *open_db(const char *path) {
    sqlite3 *db = 0;
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FILEPROTECTION_COMPLETEUNTILFIRSTUSERAUTHENTICATION;
    int rc = sqlite3_open_v2(path, &db, flags, 0);
    if (rc != SQLITE_OK) {
        printf("sqlite3_open_v2 failed: %d (errmsg: %s)\n", rc, db ? sqlite3_errmsg(db) : "null db");
        exit(1);
    }
    return db;
}

int main(int argc, char **argv) {
    const char *db_path = "/data/local/tmp/ioswine/sqltest.db";
    if (argc > 2) {
        puts("usage: sqlite_test [new-database-path]");
        return 1;
    }
    if (argc == 2) {
        db_path = argv[1];
        if (strncmp(db_path, "file:", 5) == 0 || strcmp(db_path, ":memory:") == 0) {
            puts("sqlite_test requires a filesystem path");
            return 1;
        }
        int fd = open(db_path, 0x0200 | 0x0800 | 2 /* Darwin O_CREAT | O_EXCL | O_RDWR */, 0600);
        if (fd < 0 || close(fd) != 0) {
            printf("cannot create new database: %s\n", db_path);
            return 1;
        }
    } else {
        unlink(db_path);
    }

    sqlite3 *db = open_db(db_path);
    test_timed_lock(db_path);
    expect_sql(db, "CREATE TABLE test_tab (id INTEGER PRIMARY KEY, msg TEXT);", SQLITE_OK);
    int wal = 0;
    int rc = sqlite3_exec(db, "PRAGMA journal_mode=WAL", journal_mode, &wal, 0);
    if (rc != SQLITE_OK || !wal) {
        printf("WAL mode unavailable: %d (%s)\n", rc, sqlite3_errmsg(db));
        exit(1);
    }

    sqlite3 *writer = open_db(db_path);
    expect_sql(db, "BEGIN IMMEDIATE", SQLITE_OK);
    expect_sql(writer, "PRAGMA busy_timeout=20", SQLITE_OK);
    expect_sql(writer, "BEGIN IMMEDIATE", SQLITE_BUSY);
    expect_sql(db, "ROLLBACK", SQLITE_OK);
    expect_sql(writer, "BEGIN IMMEDIATE", SQLITE_OK);
    expect_sql(writer, "INSERT INTO test_tab (id, msg) VALUES (1, 'sqlite_test: OK');", SQLITE_OK);
    expect_sql(writer, "COMMIT", SQLITE_OK);

    sqlite3_stmt *stmt = 0;
    rc = sqlite3_prepare_v2(db, "SELECT msg FROM test_tab WHERE id = 1;", -1, &stmt, 0);
    if (rc != SQLITE_OK) {
        printf("PREPARE failed: %d (errmsg: %s)\n", rc, sqlite3_errmsg(db));
        exit(1);
    }

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        printf("STEP failed: %d (errmsg: %s)\n", rc, sqlite3_errmsg(db));
        exit(1);
    }

    const unsigned char *text = sqlite3_column_text(stmt, 0);
    if (!text) {
        puts("column_text returned NULL");
        exit(1);
    }

    puts((const char *)text);

    sqlite3_finalize(stmt);
    sqlite3_close_v2(writer);
    sqlite3_close_v2(db);

    return 0;
}
