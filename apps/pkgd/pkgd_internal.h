#ifndef PKGD_INTERNAL_H
#define PKGD_INTERNAL_H

#include "spkg.h"
#include <sqlite3.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PKGD_DB_PATH "/var/lib/pkg/pkg.db"
#define PKGD_KEYS_PATH "/etc/pkg/keys.pub"
#define PKGD_CA_BUNDLE_PATH "/etc/ssl/certs/ca-certificates.crt"
#define PKGD_REPOS_CONF_PATH "/etc/pkg/repos.conf"
#define PKGD_BASE_PKGS_PATH "/etc/pkg/base-packages.json"
#define PKGD_STAGE_DIR "/var/lib/pkg/stage"
#define PKGD_UNDO_DIR "/var/lib/pkg/undo"
#define PKGD_CACHE_DIR "/var/lib/pkg/cache"
#define PKGD_SOLV_CACHE_PATH "/var/lib/pkg/repo.solv"
#define PKGD_SYSROOT_PREFIX "/sysroot"
#define PKGD_UNDO_KEEP 5
#define PKGD_TX_MEM_BUDGET (4U * 1024U * 1024U)

#define SPKG_PARSE_SKIP_FILES  (1U << 0)
#define SPKG_PARSE_NO_RAW_COPY (1U << 1)

typedef struct {
    char* path;
    uint32_t mode;
    uint64_t size;
    char sha256_hex[65];
    uint8_t is_config;
    uint8_t save_pkgnew; /* set during backup phase when modified live config is preserved */
    uint8_t* data; /* populated for .spkg payload extraction */
    char* staged_path; /* non-NULL when streamed to disk during multi-pkg download */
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
    char* install_reason;
    int64_t installed_at;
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

typedef struct {
    char* name;
    char* url;
    int64_t synced_at;
} PkgRepoEntry;

typedef struct {
    PkgPackage pkg;
    char* repo_name;
    char* repo_url;
    char* filename;
    char pkg_sha256[65];
    uint64_t comp_size;
    uint64_t raw_size;
} PkgCachedEntry;

typedef struct {
    int has_expires_at;
    int64_t expires_at;
    int has_serial;
    int64_t serial;
} PkgRepoIndexMeta;

/* spkg_verify.c */
void pkg_package_free(PkgPackage* pkg);
int spkg_verify_ed25519_detached(const char* keys_path,
                                 const uint8_t* data,
                                 size_t data_len,
                                 const uint8_t sig[64]);
int spkg_parse_manifest_json(const char* json, size_t json_len, PkgPackage* out_pkg, char* err, size_t err_sz);
int spkg_parse_manifest_json_ex(const char* json,
                                size_t json_len,
                                uint32_t flags,
                                PkgPackage* out_pkg,
                                char* err,
                                size_t err_sz);
int spkg_parse_repo_index_json(const char* repo_name,
                               const char* repo_url,
                               const uint8_t* idx_buf,
                               size_t idx_len,
                               PkgCachedEntry** out_entries,
                               size_t* out_count,
                               PkgRepoIndexMeta* out_meta,
                               char* err,
                               size_t err_sz);
int spkg_load_and_verify(const uint8_t* blob,
                         size_t blob_len,
                         const char* keys_path,
                         PkgPackage* out_pkg,
                         char* err,
                         size_t err_sz);
int spkg_load_and_verify_ex(const uint8_t* blob,
                            size_t blob_len,
                            const char* keys_path,
                            int verify_only,
                            const char* dl_stage_dir,
                            size_t step_idx,
                            size_t* tx_mem_budget,
                            PkgPackage* out_pkg,
                            char* err,
                            size_t err_sz);
int spkg_load_and_verify_file(const char* spkg_path,
                              const char* keys_path,
                              const char* dl_stage_dir,
                              size_t step_idx,
                              PkgPackage* out_pkg,
                              char* err,
                              size_t err_sz);
int spkg_load_and_verify_file_ex(const char* spkg_path,
                                 const char* keys_path,
                                 const char* dl_stage_dir,
                                 size_t step_idx,
                                 const char* expected_file_sha256,
                                 size_t* tx_mem_budget,
                                 PkgPackage* out_pkg,
                                 char* err,
                                 size_t err_sz);
int sha256_hex_buf(const uint8_t* data, size_t len, char out_hex[65]);
int sha256_hex_file(const char* path, char out_hex[65], uint64_t* out_size);
void* pkgd_sha256_ctx_new(void);
void pkgd_sha256_ctx_free(void* ctx);
int sha256_hex_file_reusable(const char* path,
                             char out_hex[65],
                             uint64_t* out_size,
                             void* md_ctx,
                             uint8_t* io_buf,
                             size_t io_buf_sz);

/* pkgd_db.c */
int pkgd_db_open(sqlite3** out_db, char* err, size_t err_sz);
int pkgd_db_open_readonly(sqlite3** out_db, char* err, size_t err_sz);
int pkgd_db_is_wal_mode(void);
void pkgd_db_close(sqlite3* db);
uint64_t pkgd_db_get_installed_gen(void);
uint64_t pkgd_db_get_repo_gen(void);
int pkgd_db_get_repo_revision(sqlite3* db, int64_t* out_rev, int64_t* out_cache_count);
int pkgd_db_load_installed(sqlite3* db, PkgPackage** out_pkgs, size_t* out_count);
int pkgd_db_load_installed_meta(sqlite3* db, PkgPackage** out_pkgs, size_t* out_count);
int pkgd_db_load_pkg_files(sqlite3* db, PkgPackage* pkg);
int pkgd_db_get_package(sqlite3* db, const char* name, PkgPackage* out_pkg);
int pkgd_db_find_file_owner(sqlite3* db, const char* path, char* out_owner, size_t out_sz);
int pkgd_db_begin_tx(sqlite3* db, const char* op, const char* summary, const char* state, int64_t* out_tx_id);
int pkgd_db_begin_tx_batch(sqlite3* db,
                           const char* op,
                           const char* summary,
                           const char* state,
                           const PkgdTxStep* steps,
                           size_t step_count,
                           char* const* old_jsons,
                           char* const* new_jsons,
                           int64_t* out_tx_id);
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
int pkgd_db_apply_pkg_changes_and_commit_tx(sqlite3* db,
                                            int64_t tx_id,
                                            const PkgdTxStep* steps,
                                            size_t step_count);
int pkgd_db_apply_undo_changes(sqlite3* db,
                               int64_t target_tx_id,
                               int64_t new_tx_id,
                               const PkgdTxStep* steps,
                               size_t step_count);
int pkgd_db_format_list(sqlite3* db, int as_json, char** out_text);
int pkgd_db_format_info(sqlite3* db, const char* name, int as_json, char** out_text);
int pkgd_db_format_search(sqlite3* db, const char* query, int as_json, char** out_text);
int pkgd_db_format_provides(sqlite3* db, const char* target, char** out_text);
int pkgd_db_format_history(sqlite3* db, int as_json, char** out_text);
int pkgd_db_format_history_info(sqlite3* db, int64_t tx_id, char** out_text);

void pkgd_format_size(uint64_t bytes, char* buf, size_t sz);
void pkgd_format_signed_size(int64_t bytes, char* buf, size_t sz);
void pkgd_json_append_escaped(char** buf, size_t* len, size_t* cap, const char* s);
int pkgd_format_tx_preview(const char* op_name,
                           const PkgdTxStep* steps,
                           size_t step_count,
                           const PkgCachedEntry* const* sources,
                           int dry_run,
                           int as_json,
                           char** out_text);
int pkgd_db_seed_base_packages(sqlite3* db);
int pkgd_db_repo_add(sqlite3* db, const char* name, const char* url);
int pkgd_db_repo_remove(sqlite3* db, const char* name, int* out_deleted);
int pkgd_db_load_repos(sqlite3* db, PkgRepoEntry** out_repos, size_t* out_count);
void pkgd_repos_free(PkgRepoEntry* repos, size_t count);
int pkgd_db_replace_repo_cache(sqlite3* db,
                               const char* repo_name,
                               const char* repo_url,
                               const PkgCachedEntry* entries,
                               size_t count,
                               int64_t serial);
int pkgd_db_replace_repo_cache_ex(sqlite3* db,
                                  const char* repo_name,
                                  const char* repo_url,
                                  const PkgCachedEntry* entries,
                                  size_t count,
                                  int64_t serial,
                                  int64_t expires_at,
                                  const char* etag,
                                  const char* sig_etag);
int pkgd_db_touch_repo_sync(sqlite3* db,
                            const char* repo_name,
                            const char* repo_url,
                            int64_t serial,
                            int64_t expires_at,
                            const char* etag,
                            const char* sig_etag,
                            size_t* out_cached_count);
int pkgd_db_get_repo_sync_meta(sqlite3* db,
                               const char* repo_name,
                               int64_t* out_serial,
                               int64_t* out_expires_at,
                               char* out_url,
                               size_t url_sz,
                               char* out_etag,
                               size_t etag_sz,
                               char* out_sig_etag,
                               size_t sig_etag_sz);
int pkgd_db_get_repo_synced_at(sqlite3* db, const char* repo_name, int64_t* out_synced_at);
int pkgd_db_fill_repos_synced_at(sqlite3* db, PkgRepoEntry* repos, size_t count);
int pkgd_db_get_repo_serial(sqlite3* db, const char* repo_name, int64_t* out_serial);
int pkgd_db_load_repo_cache(sqlite3* db, PkgCachedEntry** out_entries, size_t* out_count);
int pkgd_db_lookup_repo_entry(sqlite3* db,
                              const char* name,
                              const char* version,
                              int64_t release,
                              PkgCachedEntry* out_entry);
void pkgd_cached_entry_free(PkgCachedEntry* entry);
void pkgd_cached_entries_free(PkgCachedEntry* entries, size_t count);

/* pkgd_http.c */
int pkgd_valid_repo_url(const char* url);
int pkgd_http_get(const char* url, uint8_t** out_buf, size_t* out_len, char* err, size_t err_sz);
int pkgd_http_get_conditional(const char* url,
                              const char* if_none_match,
                              int accept_gzip,
                              uint8_t** out_buf,
                              size_t* out_len,
                              char* out_etag,
                              size_t out_etag_sz,
                              int* out_not_modified,
                              char* err,
                              size_t err_sz);
int pkgd_http_get_to_file(const char* url, const char* dst_path, char* err, size_t err_sz);
int pkgd_http_get_to_file_capped(const char* url,
                                 const char* dst_path,
                                 uint64_t max_bytes,
                                 char* err,
                                 size_t err_sz);
int pkgd_http_get_to_file_ex(const char* url,
                             const char* dst_path,
                             uint64_t max_bytes,
                             char out_sha256[65],
                             char* err,
                             size_t err_sz);

/* pkgd_repo.c */
int pkgd_repo_valid_filename(const char* name);
int pkgd_repo_list_effective(sqlite3* db, PkgRepoEntry** out_repos, size_t* out_count);
int pkgd_repo_format_list(sqlite3* db, int as_json, char** out_text);
int pkgd_repo_update_all(sqlite3* db, char** out_text, char* err, size_t err_sz);
int pkgd_download_and_verify_spkg(const PkgCachedEntry* entry, PkgPackage* out_pkg, char* err, size_t err_sz);
int pkgd_download_and_verify_spkg_to_dir(const PkgCachedEntry* entry,
                                         const char* dl_stage_dir,
                                         size_t step_idx,
                                         PkgPackage* out_pkg,
                                         char* err,
                                         size_t err_sz);
int pkgd_download_and_verify_spkg_to_dir_budget(const PkgCachedEntry* entry,
                                                const char* dl_stage_dir,
                                                size_t step_idx,
                                                size_t* tx_mem_budget,
                                                PkgPackage* out_pkg,
                                                char* err,
                                                size_t err_sz);

/* pkgd_solve.c */
void pkgd_solve_invalidate_cache(void);
int pkgd_solve_install_or_upgrade(sqlite3* db,
                                  PkgPackage* incoming,
                                  size_t incoming_count,
                                  bool is_upgrade,
                                  PkgdTxStep** out_steps,
                                  size_t* out_step_count,
                                  char* err,
                                  size_t err_sz);
int pkgd_solve_remove(sqlite3* db,
                      const char* const* pkg_names,
                      size_t pkg_count,
                      PkgdTxStep** out_steps,
                      size_t* out_step_count,
                      char* err,
                      size_t err_sz);
int pkgd_solve_check_update(sqlite3* db,
                            int as_json,
                            char** out_text,
                            char* err,
                            size_t err_sz);
int pkgd_solve_remote(sqlite3* db,
                      const PkgCachedEntry* cached,
                      size_t cached_count,
                      char** names,
                      size_t name_count,
                      bool is_upgrade,
                      PkgdTxStep** out_steps,
                      size_t* out_step_count,
                      const PkgCachedEntry*** out_step_sources,
                      char* err,
                      size_t err_sz);
int pkgd_solve_remote_fast(sqlite3* db,
                           char** names,
                           size_t name_count,
                           bool is_upgrade,
                           PkgdTxStep** out_steps,
                           size_t* out_step_count,
                           PkgCachedEntry** out_step_sources_owned,
                           char* err,
                           size_t err_sz);
int pkgd_solve_autoremove(sqlite3* db,
                          PkgdTxStep** out_steps,
                          size_t* out_step_count,
                          char* err,
                          size_t err_sz);
void pkgd_steps_free(PkgdTxStep* steps, size_t count);

/* pkgd_tx.c */
int pkgd_ensure_dir(const char* path);
int pkgd_sysroot_path(const char* pkg_path, char* out, size_t out_sz);
int pkgd_stage_pkg_files(PkgPackage* pkg, const char* dl_stage_dir, size_t step_idx, char* err, size_t err_sz);
void pkgd_remove_dir_tree(const char* path);
int pkgd_check_disk_space(const PkgdTxStep* steps,
                          size_t step_count,
                          const PkgCachedEntry* const* sources,
                          char* err,
                          size_t err_sz);
int pkgd_execute_tx(sqlite3* db,
                    const char* op_name,
                    const PkgdTxStep* steps,
                    size_t step_count,
                    int64_t* out_tx_id,
                    char* notes,
                    size_t notes_sz,
                    char* err,
                    size_t err_sz);
int pkgd_execute_tx_ex(sqlite3* db,
                       const char* op_name,
                       const PkgdTxStep* steps,
                       size_t step_count,
                       int skip_space_check,
                       int64_t* out_tx_id,
                       char* notes,
                       size_t notes_sz,
                       char* err,
                       size_t err_sz);
int pkgd_undo_tx(sqlite3* db, int64_t target_tx_id, char* err, size_t err_sz);
int pkgd_recover_incomplete(sqlite3* db, char* err, size_t err_sz);
int pkgd_verify_installed(sqlite3* db, const char* pkg_name, char** out_text, int* out_ok);
int pkgd_clean_cache(sqlite3* db, int clean_all, char** out_text);

#endif /* PKGD_INTERNAL_H */
