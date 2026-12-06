#ifndef PKGD_INTERNAL_H
#define PKGD_INTERNAL_H

#include "spkg.h"
#include <sqlite3.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PKGD_DB_PATH "/var/lib/pkg/pkg.db"
#define PKGD_KEYS_PATH "/etc/pkg/keys.pub"
#define PKGD_STAGE_DIR "/var/lib/pkg/stage"
#define PKGD_UNDO_DIR "/var/lib/pkg/undo"
#define PKGD_SYSROOT_PREFIX "/sysroot"

typedef struct {
    char* path;
    uint32_t mode;
    uint64_t size;
    char sha256_hex[65];
    uint8_t* data; /* populated for .spkg payload extraction */
} PkgFileEntry;

typedef struct {
    char* name;
    char* version;
    int64_t release;
    char* arch;
    char* summary;
    char* license;
    char** provides;
    size_t provides_count;
    char** requires;
    size_t requires_count;
    char** conflicts;
    size_t conflicts_count;
    PkgFileEntry* files;
    size_t files_count;
    char* raw_manifest_json;
} PkgPackage;

typedef enum {
    PKGD_STEP_INSTALL = 1,
    PKGD_STEP_UPGRADE = 2,
    PKGD_STEP_ERASE = 3,
} PkgdStepAction;

typedef struct {
    PkgdStepAction action;
    char* pkg_name;
    PkgPackage* new_pkg; /* non-NULL for INSTALL / UPGRADE */
    PkgPackage* old_pkg; /* non-NULL for UPGRADE / ERASE */
} PkgdTxStep;

/* spkg_verify.c */
void pkg_package_free(PkgPackage* pkg);
int spkg_parse_manifest_json(const char* json, size_t json_len, PkgPackage* out_pkg, char* err, size_t err_sz);
int spkg_load_and_verify(const uint8_t* blob,
                         size_t blob_len,
                         const char* keys_path,
                         PkgPackage* out_pkg,
                         char* err,
                         size_t err_sz);
int sha256_hex_buf(const uint8_t* data, size_t len, char out_hex[65]);
int sha256_hex_file(const char* path, char out_hex[65], uint64_t* out_size);

/* pkgd_db.c */
int pkgd_db_open(sqlite3** out_db, char* err, size_t err_sz);
void pkgd_db_close(sqlite3* db);
int pkgd_db_load_installed(sqlite3* db, PkgPackage** out_pkgs, size_t* out_count);
int pkgd_db_get_package(sqlite3* db, const char* name, PkgPackage* out_pkg);
int pkgd_db_find_file_owner(sqlite3* db, const char* path, char* out_owner, size_t out_sz);
int pkgd_db_begin_tx(sqlite3* db, const char* op, const char* summary, const char* state, int64_t* out_tx_id);
int pkgd_db_set_tx_state(sqlite3* db, int64_t tx_id, const char* state);
int pkgd_db_record_tx_op(sqlite3* db,
                         int64_t tx_id,
                         int seq,
                         const char* action,
                         const char* pkg_name,
                         const char* old_ver,
                         const char* new_ver,
                         const char* old_meta_json,
                         const char* new_meta_json);
int pkgd_db_record_backup(sqlite3* db,
                          int64_t tx_id,
                          const char* path,
                          int existed,
                          const char* backup_path,
                          uint32_t old_mode,
                          uint64_t old_size,
                          const char* old_sha256);
int pkgd_db_apply_pkg_changes(sqlite3* db, const PkgdTxStep* steps, size_t step_count);
int pkgd_db_format_list(sqlite3* db, char** out_text);
int pkgd_db_format_info(sqlite3* db, const char* name, char** out_text);
int pkgd_db_format_search(sqlite3* db, const char* query, char** out_text);
int pkgd_db_format_provides(sqlite3* db, const char* target, char** out_text);
int pkgd_db_format_history(sqlite3* db, char** out_text);

/* pkgd_solve.c */
int pkgd_solve_install_or_upgrade(sqlite3* db,
                                  PkgPackage* incoming,
                                  size_t incoming_count,
                                  bool is_upgrade,
                                  PkgdTxStep** out_steps,
                                  size_t* out_step_count,
                                  char* err,
                                  size_t err_sz);
int pkgd_solve_remove(sqlite3* db,
                      const char* pkg_name,
                      PkgdTxStep** out_steps,
                      size_t* out_step_count,
                      char* err,
                      size_t err_sz);
void pkgd_steps_free(PkgdTxStep* steps, size_t count);

/* pkgd_tx.c */
int pkgd_ensure_dir(const char* path);
int pkgd_sysroot_path(const char* pkg_path, char* out, size_t out_sz);
int pkgd_execute_tx(sqlite3* db,
                    const char* op_name,
                    const PkgdTxStep* steps,
                    size_t step_count,
                    int64_t* out_tx_id,
                    char* err,
                    size_t err_sz);
int pkgd_undo_tx(sqlite3* db, int64_t target_tx_id, char* err, size_t err_sz);
int pkgd_recover_incomplete(sqlite3* db, char* err, size_t err_sz);
int pkgd_verify_installed(sqlite3* db, const char* pkg_name, char** out_text, int* out_ok);

#endif /* PKGD_INTERNAL_H */
