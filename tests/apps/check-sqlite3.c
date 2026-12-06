#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sqlite3.h"

static void exec_ok(sqlite3* db, const char* sql) {
    char* err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "sqlite3_exec failed (%d): %s\nSQL: %s\n",
                rc, err ? err : "", sql);
        sqlite3_free(err);
        abort();
    }
}

static int query_int(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt = NULL;
    assert(sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    int val = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return val;
}

static void check_integrity(sqlite3* db) {
    sqlite3_stmt* stmt = NULL;
    assert(sqlite3_prepare_v2(db, "PRAGMA integrity_check;", -1, &stmt, NULL)
           == SQLITE_OK);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    const unsigned char* text = sqlite3_column_text(stmt, 0);
    assert(text != NULL && strcmp((const char*)text, "ok") == 0);
    sqlite3_finalize(stmt);
}

static void do_write_db(const char* db_path) {
    sqlite3* db = NULL;
    assert(sqlite3_open_v2(db_path, &db,
                           SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL)
           == SQLITE_OK);

    exec_ok(db,
            "PRAGMA foreign_keys = ON;"
            "CREATE TABLE IF NOT EXISTS packages ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  name TEXT NOT NULL UNIQUE,"
            "  version TEXT NOT NULL,"
            "  release INTEGER NOT NULL,"
            "  installed INTEGER NOT NULL DEFAULT 1"
            ");"
            "CREATE TABLE IF NOT EXISTS pkg_files ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  pkg_id INTEGER NOT NULL REFERENCES packages(id) ON DELETE CASCADE,"
            "  path TEXT NOT NULL UNIQUE,"
            "  sha256 TEXT NOT NULL"
            ");"
            "CREATE INDEX IF NOT EXISTS idx_pkg_files_pkg ON pkg_files(pkg_id);");

    exec_ok(db, "BEGIN IMMEDIATE;");
    sqlite3_stmt* ins = NULL;
    assert(sqlite3_prepare_v2(
               db,
               "INSERT INTO packages(name, version, release) VALUES(?, ?, ?);",
               -1, &ins, NULL)
           == SQLITE_OK);
    for (int i = 0; i < 50; i++) {
        char name[32];
        snprintf(name, sizeof(name), "pkg-%02d", i);
        assert(sqlite3_bind_text(ins, 1, name, -1, SQLITE_TRANSIENT) == SQLITE_OK);
        assert(sqlite3_bind_text(ins, 2, "1.2.3", -1, SQLITE_STATIC) == SQLITE_OK);
        assert(sqlite3_bind_int(ins, 3, i + 1) == SQLITE_OK);
        assert(sqlite3_step(ins) == SQLITE_DONE);
        sqlite3_reset(ins);
    }
    sqlite3_finalize(ins);
    exec_ok(db,
            "INSERT INTO pkg_files(pkg_id, path, sha256) "
            "SELECT id, '/bin/' || name, 'deadbeef' FROM packages WHERE id <= 10;");
    exec_ok(db, "COMMIT;");

    /* Verify ROLLBACK leaves committed count unchanged */
    exec_ok(db, "BEGIN IMMEDIATE;");
    exec_ok(db, "INSERT INTO packages(name, version, release) VALUES('rolled-back', '9.9.9', 1);");
    exec_ok(db, "DELETE FROM packages WHERE name = 'pkg-00';");
    exec_ok(db, "ROLLBACK;");

    assert(query_int(db, "SELECT COUNT(*) FROM packages;") == 50);
    assert(query_int(db, "SELECT COUNT(*) FROM packages WHERE name='rolled-back';") == 0);
    assert(query_int(db, "SELECT COUNT(*) FROM pkg_files;") == 10);

    /* Update and delete inside transaction */
    exec_ok(db, "BEGIN IMMEDIATE;");
    exec_ok(db, "UPDATE packages SET version='2.0.0' WHERE name='pkg-05';");
    exec_ok(db, "DELETE FROM packages WHERE name='pkg-09';");
    exec_ok(db, "COMMIT;");

    assert(query_int(db, "SELECT COUNT(*) FROM packages;") == 49);
    assert(query_int(db, "SELECT COUNT(*) FROM pkg_files;") == 9);
    check_integrity(db);
    assert(sqlite3_close(db) == SQLITE_OK);
}

static void do_verify_db(const char* db_path) {
    sqlite3* db = NULL;
    assert(sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    check_integrity(db);
    assert(query_int(db, "SELECT COUNT(*) FROM packages;") == 49);
    assert(query_int(db, "SELECT COUNT(*) FROM pkg_files;") == 9);
    assert(query_int(db, "SELECT COUNT(*) FROM packages WHERE name='pkg-05' AND version='2.0.0';") == 1);
    assert(query_int(db, "SELECT COUNT(*) FROM packages WHERE name='pkg-09';") == 0);
    assert(sqlite3_close(db) == SQLITE_OK);
}

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <--self-test|--write|--verify> <db>\n", argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "--self-test") == 0) {
        remove(argv[2]);
        do_write_db(argv[2]);
        do_verify_db(argv[2]);
        remove(argv[2]);
        puts("check-sqlite3: self-test PASS");
        return 0;
    }
    if (strcmp(argv[1], "--write") == 0) {
        remove(argv[2]);
        do_write_db(argv[2]);
        puts("check-sqlite3: write PASS");
        return 0;
    }
    if (strcmp(argv[1], "--verify") == 0) {
        do_verify_db(argv[2]);
        puts("check-sqlite3: verify PASS");
        return 0;
    }
    return 2;
}
