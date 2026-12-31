#include "pkgd_internal.h"

#include <ctype.h>
#include "evr.h"
#include "pool.h"
#include "poolarch.h"
#include "queue.h"
#include "repo.h"
#include "repo_solv.h"
#include "repo_write.h"
#include "solvable.h"
#include "solver.h"
#include "transaction.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SOLV_CACHE_MAGIC 0x534C54534F4C5631ULL

typedef struct {
    uint64_t magic;
    int64_t repo_rev;
    int64_t cache_count;
} SolvCacheStamp;

void pkgd_solve_invalidate_cache(void) {
    (void)unlink(PKGD_SOLV_CACHE_PATH);
}

static Id parse_dep_expr(Pool* pool, const char* expr) {
    char name[128];
    char op[8] = {0};
    char evr[128] = {0};

    const char* p = expr;
    while (*p && isspace((unsigned char)*p)) p++;
    size_t ni = 0;
    while (*p && !isspace((unsigned char)*p) && *p != '>' && *p != '<' && *p != '=' && ni + 1 < sizeof(name)) {
        name[ni++] = *p++;
    }
    name[ni] = '\0';
    while (*p && isspace((unsigned char)*p)) p++;
    Id name_id = pool_str2id(pool, name, 1);
    if (*p == '\0') {
        return name_id;
    }
    size_t oi = 0;
    while (*p && (*p == '>' || *p == '<' || *p == '=') && oi + 1 < sizeof(op)) {
        op[oi++] = *p++;
    }
    op[oi] = '\0';
    while (*p && isspace((unsigned char)*p)) p++;
    snprintf(evr, sizeof(evr), "%s", p);
    Id evr_id = pool_str2id(pool, evr, 1);
    int flags = 0;
    if (strcmp(op, ">=") == 0) flags = REL_GT | REL_EQ;
    else if (strcmp(op, "<=") == 0) flags = REL_LT | REL_EQ;
    else if (strcmp(op, "=") == 0 || strcmp(op, "==") == 0) flags = REL_EQ;
    else if (strcmp(op, ">") == 0) flags = REL_GT;
    else if (strcmp(op, "<") == 0) flags = REL_LT;
    else return name_id;
    return pool_rel2id(pool, name_id, evr_id, flags, 1);
}

static void add_pkg_to_repo(Pool* pool, Repo* repo, const PkgPackage* pkg) {
    Id sid = repo_add_solvable(repo);
    Solvable* s = pool_id2solvable(pool, sid);
    char evr_buf[128];
    snprintf(evr_buf, sizeof(evr_buf), "%s-%lld", pkg->version, (long long)pkg->release);
    s->name = pool_str2id(pool, pkg->name, 1);
    s->evr = pool_str2id(pool, evr_buf, 1);
    s->arch = pool_str2id(pool, pkg->arch ? pkg->arch : "aarch64", 1);

    solvable_add_deparray(s, SOLVABLE_PROVIDES, pool_rel2id(pool, s->name, s->evr, REL_EQ, 1), 0);
    for (size_t i = 0; i < pkg->provides_count; i++) {
        Id dep = parse_dep_expr(pool, pkg->provides[i]);
        solvable_add_deparray(s, SOLVABLE_PROVIDES, dep, 0);
    }
    for (size_t i = 0; i < pkg->requires_count; i++) {
        Id dep = parse_dep_expr(pool, pkg->requires[i]);
        solvable_add_deparray(s, SOLVABLE_REQUIRES, dep, 0);
    }
    for (size_t i = 0; i < pkg->conflicts_count; i++) {
        Id dep = parse_dep_expr(pool, pkg->conflicts[i]);
        solvable_add_deparray(s, SOLVABLE_CONFLICTS, dep, 0);
    }
}

static PkgPackage* find_pkg_by_name(PkgPackage* arr, size_t count, const char* name) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(arr[i].name, name) == 0) return &arr[i];
    }
    return NULL;
}

/* Binary search on ORDER BY name installed[] array */
static PkgPackage* find_pkg_by_name_sorted(PkgPackage* arr, size_t count, const char* name) {
    size_t lo = 0;
    size_t hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2U;
        int cmp = strcmp(arr[mid].name, name);
        if (cmp == 0) return &arr[mid];
        if (cmp < 0) lo = mid + 1U;
        else hi = mid;
    }
    return NULL;
}

/* Load @repo from /var/lib/pkg/repo.solv when its stamp matches DB (rev, count);
 * otherwise build from SQLite repo_cache and atomically persist repo.solv.
 * Returns 0 on success, 1 if repo_cache is empty, -1 on error. */
static int load_or_build_solv_repo(sqlite3* db,
                                   Pool* pool,
                                   Repo* rem_repo,
                                   char* err,
                                   size_t err_sz) {
    int64_t rev = 0;
    int64_t cache_cnt = 0;
    (void)pkgd_db_get_repo_revision(db, &rev, &cache_cnt);
    if (cache_cnt <= 0) {
        return 1;
    }

    SolvCacheStamp want = {
        .magic = SOLV_CACHE_MAGIC,
        .repo_rev = rev,
        .cache_count = cache_cnt,
    };

    FILE* fp = fopen(PKGD_SOLV_CACHE_PATH, "rb");
    if (fp) {
        unsigned char* ud = NULL;
        int ud_len = 0;
        if (solv_read_userdata(fp, &ud, &ud_len) == 0 &&
            ud != NULL &&
            ud_len == (int)sizeof(SolvCacheStamp) &&
            memcmp(ud, &want, sizeof(SolvCacheStamp)) == 0) {
            solv_free(ud);
            rewind(fp);
            if (repo_add_solv(rem_repo, fp, 0) == 0 && rem_repo->nsolvables > 0) {
                fclose(fp);
                return 0;
            }
            repo_empty(rem_repo, 1);
        } else {
            solv_free(ud);
        }
        fclose(fp);
    }

    /* Cache miss: load repo_cache metadata (skipping files[] and raw_manifest_json) */
    PkgCachedEntry* cached = NULL;
    size_t cached_count = 0;
    if (pkgd_db_load_repo_cache(db, &cached, &cached_count) != 0) {
        snprintf(err, err_sz, "failed loading repository cache");
        return -1;
    }
    if (cached_count == 0) {
        pkgd_cached_entries_free(cached, cached_count);
        return 1;
    }
    for (size_t i = 0; i < cached_count; i++) {
        add_pkg_to_repo(pool, rem_repo, &cached[i].pkg);
    }
    pkgd_cached_entries_free(cached, cached_count);

    /* Persist binary .solv cache atomically for subsequent commands & restarts */
    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", PKGD_SOLV_CACHE_PATH);
    FILE* wfp = fopen(tmp_path, "wb");
    if (wfp) {
        Repowriter* writer = repowriter_create(rem_repo);
        if (writer) {
            repowriter_set_userdata(writer, &want, (int)sizeof(want));
            int wrc = repowriter_write(writer, wfp);
            repowriter_free(writer);
            if (fclose(wfp) == 0 && wrc == 0) {
                (void)rename(tmp_path, PKGD_SOLV_CACHE_PATH);
            } else {
                (void)unlink(tmp_path);
            }
        } else {
            fclose(wfp);
            (void)unlink(tmp_path);
        }
    }
    return 0;
}

static void split_evr(const char* evr, char* out_ver, size_t ver_sz, int64_t* out_rel) {
    *out_rel = 0;
    if (!evr) {
        if (ver_sz > 0) out_ver[0] = '\0';
        return;
    }
    const char* dash = strrchr(evr, '-');
    if (dash && dash > evr) {
        size_t vlen = (size_t)(dash - evr);
        if (vlen >= ver_sz) vlen = ver_sz - 1U;
        memcpy(out_ver, evr, vlen);
        out_ver[vlen] = '\0';
        *out_rel = strtoll(dash + 1, NULL, 10);
    } else {
        snprintf(out_ver, ver_sz, "%s", evr);
    }
}

static PkgPackage* clone_pkg_meta(const PkgPackage* src) {
    PkgPackage* dst = calloc(1, sizeof(PkgPackage));
    if (!dst) return NULL;
    dst->name = strdup(src->name ? src->name : "");
    dst->version = strdup(src->version ? src->version : "");
    dst->release = src->release;
    dst->arch = strdup(src->arch ? src->arch : "aarch64");
    dst->summary = strdup(src->summary ? src->summary : "");
    dst->license = strdup(src->license ? src->license : "");
    if (src->provides_count > 0) {
        dst->provides = calloc(src->provides_count, sizeof(char*));
        if (!dst->provides) { pkg_package_free(dst); free(dst); return NULL; }
        for (size_t i = 0; i < src->provides_count; i++) dst->provides[i] = strdup(src->provides[i]);
        dst->provides_count = src->provides_count;
    }
    if (src->requires_count > 0) {
        dst->requires = calloc(src->requires_count, sizeof(char*));
        if (!dst->requires) { pkg_package_free(dst); free(dst); return NULL; }
        for (size_t i = 0; i < src->requires_count; i++) dst->requires[i] = strdup(src->requires[i]);
        dst->requires_count = src->requires_count;
    }
    if (src->conflicts_count > 0) {
        dst->conflicts = calloc(src->conflicts_count, sizeof(char*));
        if (!dst->conflicts) { pkg_package_free(dst); free(dst); return NULL; }
        for (size_t i = 0; i < src->conflicts_count; i++) dst->conflicts[i] = strdup(src->conflicts[i]);
        dst->conflicts_count = src->conflicts_count;
    }
    if (src->files_count > 0) {
        dst->files = calloc(src->files_count, sizeof(PkgFileEntry));
        if (!dst->files) { pkg_package_free(dst); free(dst); return NULL; }
        for (size_t i = 0; i < src->files_count; i++) {
            dst->files[i].path = strdup(src->files[i].path);
            dst->files[i].mode = src->files[i].mode;
            dst->files[i].size = src->files[i].size;
            dst->files[i].is_config = src->files[i].is_config;
            memcpy(dst->files[i].sha256_hex, src->files[i].sha256_hex, 65);
        }
        dst->files_count = src->files_count;
    }
    return dst;
}

void pkgd_steps_free(PkgdTxStep* steps, size_t count) {
    if (!steps) return;
    for (size_t i = 0; i < count; i++) {
        free(steps[i].pkg_name);
        if (steps[i].old_pkg) {
            pkg_package_free(steps[i].old_pkg);
            free(steps[i].old_pkg);
        }
        /* new_pkg points into caller's incoming array or cloned; caller owns incoming */
    }
    free(steps);
}

int pkgd_solve_install_or_upgrade(sqlite3* db,
                                  PkgPackage* incoming,
                                  size_t incoming_count,
                                  bool is_upgrade,
                                  PkgdTxStep** out_steps,
                                  size_t* out_step_count,
                                  char* err,
                                  size_t err_sz) {
    *out_steps = NULL;
    *out_step_count = 0;

    PkgPackage* installed = NULL;
    size_t installed_count = 0;
    if (pkgd_db_load_installed_meta(db, &installed, &installed_count) != 0) {
        snprintf(err, err_sz, "failed to load installed packages");
        return -1;
    }

    Pool* pool = pool_create();
    pool_setarch(pool, "aarch64");
    Repo* inst_repo = repo_create(pool, "@System");
    pool_set_installed(pool, inst_repo);
    for (size_t i = 0; i < installed_count; i++) {
        add_pkg_to_repo(pool, inst_repo, &installed[i]);
    }

    Repo* cmd_repo = repo_create(pool, "@commandline");
    Id* incoming_sids = calloc(incoming_count, sizeof(Id));
    for (size_t i = 0; i < incoming_count; i++) {
        Id before = pool->nsolvables;
        add_pkg_to_repo(pool, cmd_repo, &incoming[i]);
        incoming_sids[i] = before;
    }
    pool_createwhatprovides(pool);

    Queue job;
    queue_init(&job);
    for (size_t i = 0; i < incoming_count; i++) {
        PkgPackage* already = find_pkg_by_name_sorted(installed, installed_count, incoming[i].name);
        if (is_upgrade && !already) {
            snprintf(err, err_sz, "package '%s' is not installed (cannot upgrade)", incoming[i].name);
            queue_free(&job);
            free(incoming_sids);
            pool_free(pool);
            for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
            free(installed);
            return -1;
        }
        queue_push2(&job, SOLVER_INSTALL | SOLVER_SOLVABLE, incoming_sids[i]);
    }

    Solver* solv = solver_create(pool);
    int pcnt = solver_solve(solv, &job);
    if (pcnt > 0) {
        const char* pstr = solver_problem2str(solv, 1);
        snprintf(err, err_sz, "dependency resolution failed: %s", pstr ? pstr : "conflict");
        solver_free(solv);
        queue_free(&job);
        free(incoming_sids);
        pool_free(pool);
        for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
        free(installed);
        return -1;
    }

    Transaction* trans = solver_create_transaction(solv);
    transaction_order(trans, 0);

    PkgdTxStep* steps = NULL;
    size_t step_count = 0;
    size_t step_cap = 0;
    for (int i = 0; i < trans->steps.count; i++) {
        Id p = trans->steps.elements[i];
        Id type = transaction_type(trans, p, SOLVER_TRANSACTION_SHOW_ACTIVE);
        Solvable* s = pool_id2solvable(pool, p);
        const char* pname = pool_id2str(pool, s->name);

        PkgdTxStep step;
        memset(&step, 0, sizeof(step));
        step.pkg_name = strdup(pname);
        if (type == SOLVER_TRANSACTION_INSTALL || type == SOLVER_TRANSACTION_UPGRADE ||
            type == SOLVER_TRANSACTION_DOWNGRADE || type == SOLVER_TRANSACTION_REINSTALL) {
            PkgPackage* inc = find_pkg_by_name(incoming, incoming_count, pname);
            PkgPackage* oldp = find_pkg_by_name_sorted(installed, installed_count, pname);
            step.action = oldp ? PKGD_STEP_UPGRADE : PKGD_STEP_INSTALL;
            step.new_pkg = inc;
            if (oldp) {
                step.old_pkg = clone_pkg_meta(oldp);
                if (step.old_pkg) (void)pkgd_db_load_pkg_files(db, step.old_pkg);
            }
        } else if (type == SOLVER_TRANSACTION_ERASE) {
            PkgPackage* oldp = find_pkg_by_name_sorted(installed, installed_count, pname);
            step.action = PKGD_STEP_ERASE;
            if (oldp) {
                step.old_pkg = clone_pkg_meta(oldp);
                if (step.old_pkg) (void)pkgd_db_load_pkg_files(db, step.old_pkg);
            }
        } else {
            free(step.pkg_name);
            continue;
        }
        if (step_count == step_cap) {
            size_t ncap = (step_cap == 0) ? 8 : (step_cap * 2);
            PkgdTxStep* ns = realloc(steps, ncap * sizeof(PkgdTxStep));
            if (!ns) {
                pkgd_steps_free(steps, step_count);
                free(step.pkg_name);
                if (step.old_pkg) {
                    pkg_package_free(step.old_pkg);
                    free(step.old_pkg);
                }
                transaction_free(trans);
                solver_free(solv);
                queue_free(&job);
                free(incoming_sids);
                pool_free(pool);
                for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
                free(installed);
                return -1;
            }
            steps = ns;
            step_cap = ncap;
        }
        steps[step_count++] = step;
    }

    transaction_free(trans);
    solver_free(solv);
    queue_free(&job);
    free(incoming_sids);
    pool_free(pool);
    for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
    free(installed);

    *out_steps = steps;
    *out_step_count = step_count;
    return 0;
}

int pkgd_solve_remove(sqlite3* db,
                      const char* const* pkg_names,
                      size_t pkg_count,
                      PkgdTxStep** out_steps,
                      size_t* out_step_count,
                      char* err,
                      size_t err_sz) {
    *out_steps = NULL;
    *out_step_count = 0;
    if (!pkg_names || pkg_count == 0) {
        snprintf(err, err_sz, "no package names specified");
        return -1;
    }

    PkgPackage* installed = NULL;
    size_t installed_count = 0;
    if (pkgd_db_load_installed_meta(db, &installed, &installed_count) != 0) {
        snprintf(err, err_sz, "failed to load installed packages");
        return -1;
    }

    for (size_t i = 0; i < pkg_count; i++) {
        PkgPackage* target = find_pkg_by_name_sorted(installed, installed_count, pkg_names[i]);
        if (!target) {
            snprintf(err, err_sz, "package '%s' is not installed", pkg_names[i]);
            for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
            free(installed);
            return -1;
        }
        if (target->install_reason && strcmp(target->install_reason, "base") == 0) {
            snprintf(err, err_sz, "cannot remove protected base package '%s'", pkg_names[i]);
            for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
            free(installed);
            return -1;
        }
    }

    Pool* pool = pool_create();
    pool_setarch(pool, "aarch64");
    Repo* inst_repo = repo_create(pool, "@System");
    pool_set_installed(pool, inst_repo);
    Id* target_sids = calloc(pkg_count, sizeof(Id));
    if (!target_sids) {
        pool_free(pool);
        for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
        free(installed);
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    for (size_t i = 0; i < installed_count; i++) {
        Id sid = pool->nsolvables;
        add_pkg_to_repo(pool, inst_repo, &installed[i]);
        for (size_t k = 0; k < pkg_count; k++) {
            if (strcmp(installed[i].name, pkg_names[k]) == 0) target_sids[k] = sid;
        }
    }
    pool_createwhatprovides(pool);

    Queue job;
    queue_init(&job);
    for (size_t k = 0; k < pkg_count; k++) {
        queue_push2(&job, SOLVER_ERASE | SOLVER_SOLVABLE, target_sids[k]);
    }
    free(target_sids);

    Solver* solv = solver_create(pool);
    int pcnt = solver_solve(solv, &job);
    if (pcnt > 0) {
        const char* pstr = solver_problem2str(solv, 1);
        snprintf(err, err_sz, "cannot remove: %s", pstr ? pstr : "required by installed package");
        solver_free(solv);
        queue_free(&job);
        pool_free(pool);
        for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
        free(installed);
        return -1;
    }

    Transaction* trans = solver_create_transaction(solv);
    transaction_order(trans, 0);

    PkgdTxStep* steps = NULL;
    size_t step_count = 0;
    size_t step_cap = 0;
    for (int i = 0; i < trans->steps.count; i++) {
        Id p = trans->steps.elements[i];
        Id type = transaction_type(trans, p, SOLVER_TRANSACTION_SHOW_ACTIVE);
        if (type != SOLVER_TRANSACTION_ERASE) continue;
        Solvable* s = pool_id2solvable(pool, p);
        const char* pname = pool_id2str(pool, s->name);
        PkgPackage* oldp = find_pkg_by_name_sorted(installed, installed_count, pname);
        if (oldp && oldp->install_reason && strcmp(oldp->install_reason, "base") == 0) {
            snprintf(err, err_sz, "cannot remove protected base package '%s'", pname);
            pkgd_steps_free(steps, step_count);
            transaction_free(trans);
            solver_free(solv);
            queue_free(&job);
            pool_free(pool);
            for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
            free(installed);
            return -1;
        }
        PkgdTxStep step;
        memset(&step, 0, sizeof(step));
        step.action = PKGD_STEP_ERASE;
        step.pkg_name = strdup(pname);
        if (oldp) {
            step.old_pkg = clone_pkg_meta(oldp);
            if (step.old_pkg) (void)pkgd_db_load_pkg_files(db, step.old_pkg);
        }
        if (step_count == step_cap) {
            size_t ncap = (step_cap == 0) ? 8 : (step_cap * 2);
            PkgdTxStep* ns = realloc(steps, ncap * sizeof(PkgdTxStep));
            if (!ns) {
                pkgd_steps_free(steps, step_count);
                free(step.pkg_name);
                if (step.old_pkg) {
                    pkg_package_free(step.old_pkg);
                    free(step.old_pkg);
                }
                transaction_free(trans);
                solver_free(solv);
                queue_free(&job);
                pool_free(pool);
                for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
                free(installed);
                return -1;
            }
            steps = ns;
            step_cap = ncap;
        }
        steps[step_count++] = step;
    }

    transaction_free(trans);
    solver_free(solv);
    queue_free(&job);
    pool_free(pool);
    for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
    free(installed);

    *out_steps = steps;
    *out_step_count = step_count;
    return 0;
}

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
                      size_t err_sz) {
    *out_steps = NULL;
    *out_step_count = 0;
    *out_step_sources = NULL;

    PkgPackage* installed = NULL;
    size_t installed_count = 0;
    if (pkgd_db_load_installed_meta(db, &installed, &installed_count) != 0) {
        snprintf(err, err_sz, "failed to load installed packages");
        return -1;
    }

    Pool* pool = pool_create();
    pool_setarch(pool, "aarch64");
    Repo* inst_repo = repo_create(pool, "@System");
    pool_set_installed(pool, inst_repo);
    for (size_t i = 0; i < installed_count; i++) {
        add_pkg_to_repo(pool, inst_repo, &installed[i]);
    }

    Repo* rem_repo = repo_create(pool, "@repo");
    Id rem_first = pool->nsolvables;
    for (size_t i = 0; i < cached_count; i++) {
        add_pkg_to_repo(pool, rem_repo, &cached[i].pkg);
    }
    pool_createwhatprovides(pool);

    Queue job;
    queue_init(&job);
    if (is_upgrade && name_count == 0) {
        queue_push2(&job, SOLVER_UPDATE | SOLVER_SOLVABLE_ALL, 0);
    } else {
        for (size_t i = 0; i < name_count; i++) {
            Id nid = pool_str2id(pool, names[i], 0);
            if (!nid) {
                snprintf(err, err_sz, "package '%s' not found in repositories", names[i]);
                queue_free(&job);
                pool_free(pool);
                for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
                free(installed);
                return -1;
            }
            Id flag = is_upgrade ? SOLVER_UPDATE : SOLVER_INSTALL;
            queue_push2(&job, flag | SOLVER_SOLVABLE_NAME, nid);
        }
    }

    Solver* solv = solver_create(pool);
    int pcnt = solver_solve(solv, &job);
    if (pcnt > 0) {
        const char* pstr = solver_problem2str(solv, 1);
        snprintf(err, err_sz, "dependency resolution failed: %s", pstr ? pstr : "conflict");
        solver_free(solv);
        queue_free(&job);
        pool_free(pool);
        for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
        free(installed);
        return -1;
    }

    Transaction* trans = solver_create_transaction(solv);
    transaction_order(trans, 0);

    PkgdTxStep* steps = NULL;
    const PkgCachedEntry** sources = NULL;
    size_t step_count = 0;
    size_t step_cap = 0;
    for (int i = 0; i < trans->steps.count; i++) {
        Id p = trans->steps.elements[i];
        Id type = transaction_type(trans, p, SOLVER_TRANSACTION_SHOW_ACTIVE);
        Solvable* s = pool_id2solvable(pool, p);
        const char* pname = pool_id2str(pool, s->name);

        PkgdTxStep step;
        memset(&step, 0, sizeof(step));
        step.pkg_name = strdup(pname);
        const PkgCachedEntry* src = NULL;

        if (type == SOLVER_TRANSACTION_INSTALL || type == SOLVER_TRANSACTION_UPGRADE ||
            type == SOLVER_TRANSACTION_DOWNGRADE || type == SOLVER_TRANSACTION_REINSTALL) {
            if (p >= rem_first && (size_t)(p - rem_first) < cached_count) {
                src = &cached[(size_t)(p - rem_first)];
            }
            if (!src) {
                free(step.pkg_name);
                continue;
            }
            PkgPackage* oldp = find_pkg_by_name_sorted(installed, installed_count, pname);
            step.action = oldp ? PKGD_STEP_UPGRADE : PKGD_STEP_INSTALL;
            if (oldp) {
                step.old_pkg = clone_pkg_meta(oldp);
                if (step.old_pkg) (void)pkgd_db_load_pkg_files(db, step.old_pkg);
            }
        } else if (type == SOLVER_TRANSACTION_ERASE) {
            PkgPackage* oldp = find_pkg_by_name_sorted(installed, installed_count, pname);
            step.action = PKGD_STEP_ERASE;
            if (oldp) {
                step.old_pkg = clone_pkg_meta(oldp);
                if (step.old_pkg) (void)pkgd_db_load_pkg_files(db, step.old_pkg);
            }
        } else {
            free(step.pkg_name);
            continue;
        }

        if (step_count == step_cap) {
            size_t ncap = (step_cap == 0) ? 8 : (step_cap * 2);
            PkgdTxStep* ns = realloc(steps, ncap * sizeof(PkgdTxStep));
            if (ns) steps = ns;
            const PkgCachedEntry** nsrc = ns ? realloc(sources, ncap * sizeof(PkgCachedEntry*)) : NULL;
            if (nsrc) sources = nsrc;
            if (!ns || !nsrc) {
                free(step.pkg_name);
                if (step.old_pkg) {
                    pkg_package_free(step.old_pkg);
                    free(step.old_pkg);
                }
                pkgd_steps_free(steps, step_count);
                free(sources);
                transaction_free(trans);
                solver_free(solv);
                queue_free(&job);
                pool_free(pool);
                for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
                free(installed);
                return -1;
            }
            step_cap = ncap;
        }
        steps[step_count] = step;
        sources[step_count] = src;
        step_count++;
    }

    transaction_free(trans);
    solver_free(solv);
    queue_free(&job);
    pool_free(pool);
    for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
    free(installed);

    *out_steps = steps;
    *out_step_count = step_count;
    *out_step_sources = sources;
    return 0;
}

/* Fast remote solve backed by /var/lib/pkg/repo.solv: avoids full repo_cache JSON
 * loading and returns ONLY the selected step_count PkgCachedEntry records (owned).
 * Returns 0 on success, 1 if repo_cache is empty, -1 on error. */
int pkgd_solve_remote_fast(sqlite3* db,
                           char** names,
                           size_t name_count,
                           bool is_upgrade,
                           PkgdTxStep** out_steps,
                           size_t* out_step_count,
                           PkgCachedEntry** out_step_sources_owned,
                           char* err,
                           size_t err_sz) {
    *out_steps = NULL;
    *out_step_count = 0;
    *out_step_sources_owned = NULL;

    Pool* pool = pool_create();
    pool_setarch(pool, "aarch64");
    Repo* inst_repo = repo_create(pool, "@System");
    pool_set_installed(pool, inst_repo);

    PkgPackage* installed = NULL;
    size_t installed_count = 0;
    if (pkgd_db_load_installed_meta(db, &installed, &installed_count) != 0) {
        pool_free(pool);
        snprintf(err, err_sz, "failed to load installed packages");
        return -1;
    }
    for (size_t i = 0; i < installed_count; i++) {
        add_pkg_to_repo(pool, inst_repo, &installed[i]);
    }

    Repo* rem_repo = repo_create(pool, "@repo");
    int lrc = load_or_build_solv_repo(db, pool, rem_repo, err, err_sz);
    if (lrc != 0) {
        pool_free(pool);
        for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
        free(installed);
        return lrc; /* 1 = empty cache, -1 = error */
    }
    pool_createwhatprovides(pool);

    Queue job;
    queue_init(&job);
    if (is_upgrade && name_count == 0) {
        queue_push2(&job, SOLVER_UPDATE | SOLVER_SOLVABLE_ALL, 0);
    } else {
        for (size_t i = 0; i < name_count; i++) {
            Id nid = pool_str2id(pool, names[i], 0);
            if (!nid) {
                snprintf(err, err_sz, "package '%s' not found in repositories", names[i]);
                queue_free(&job);
                pool_free(pool);
                for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
                free(installed);
                return -1;
            }
            Id flag = is_upgrade ? SOLVER_UPDATE : SOLVER_INSTALL;
            queue_push2(&job, flag | SOLVER_SOLVABLE_NAME, nid);
        }
    }

    Solver* solv = solver_create(pool);
    int pcnt = solver_solve(solv, &job);
    if (pcnt > 0) {
        const char* pstr = solver_problem2str(solv, 1);
        snprintf(err, err_sz, "dependency resolution failed: %s", pstr ? pstr : "conflict");
        solver_free(solv);
        queue_free(&job);
        pool_free(pool);
        for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
        free(installed);
        return -1;
    }

    Transaction* trans = solver_create_transaction(solv);
    transaction_order(trans, 0);

    PkgdTxStep* steps = NULL;
    PkgCachedEntry* owned_sources = NULL;
    size_t step_count = 0;
    size_t step_cap = 0;
    for (int i = 0; i < trans->steps.count; i++) {
        Id p = trans->steps.elements[i];
        Id type = transaction_type(trans, p, SOLVER_TRANSACTION_SHOW_ACTIVE);
        Solvable* s = pool_id2solvable(pool, p);
        const char* pname = pool_id2str(pool, s->name);

        PkgdTxStep step;
        PkgCachedEntry ce;
        memset(&step, 0, sizeof(step));
        memset(&ce, 0, sizeof(ce));
        step.pkg_name = strdup(pname);
        if (!step.pkg_name) goto fail_fast;

        if (type == SOLVER_TRANSACTION_INSTALL || type == SOLVER_TRANSACTION_UPGRADE ||
            type == SOLVER_TRANSACTION_DOWNGRADE || type == SOLVER_TRANSACTION_REINSTALL) {
            if (s->repo != rem_repo) {
                free(step.pkg_name);
                continue;
            }
            char ver_buf[128];
            int64_t rel = 0;
            split_evr(pool_id2str(pool, s->evr), ver_buf, sizeof(ver_buf), &rel);
            if (pkgd_db_lookup_repo_entry(db, pname, ver_buf, rel, &ce) != 0) {
                free(step.pkg_name);
                snprintf(err, err_sz, "repository entry missing for %s-%s-%lld",
                         pname, ver_buf, (long long)rel);
                goto fail_fast;
            }
            PkgPackage* oldp = find_pkg_by_name_sorted(installed, installed_count, pname);
            step.action = oldp ? PKGD_STEP_UPGRADE : PKGD_STEP_INSTALL;
            if (oldp) {
                step.old_pkg = clone_pkg_meta(oldp);
                if (step.old_pkg) (void)pkgd_db_load_pkg_files(db, step.old_pkg);
            }
        } else if (type == SOLVER_TRANSACTION_ERASE) {
            PkgPackage* oldp = find_pkg_by_name_sorted(installed, installed_count, pname);
            step.action = PKGD_STEP_ERASE;
            if (oldp) {
                step.old_pkg = clone_pkg_meta(oldp);
                if (step.old_pkg) (void)pkgd_db_load_pkg_files(db, step.old_pkg);
            }
        } else {
            free(step.pkg_name);
            continue;
        }

        if (step_count == step_cap) {
            size_t ncap = (step_cap == 0) ? 8 : (step_cap * 2);
            PkgdTxStep* ns = realloc(steps, ncap * sizeof(PkgdTxStep));
            if (ns) steps = ns;
            PkgCachedEntry* nsrc = ns ? realloc(owned_sources, ncap * sizeof(PkgCachedEntry)) : NULL;
            if (nsrc) owned_sources = nsrc;
            if (!ns || !nsrc) {
                free(step.pkg_name);
                if (step.old_pkg) {
                    pkg_package_free(step.old_pkg);
                    free(step.old_pkg);
                }
                pkgd_cached_entry_free(&ce);
                snprintf(err, err_sz, "out of memory");
                goto fail_fast;
            }
            step_cap = ncap;
        }
        steps[step_count] = step;
        owned_sources[step_count] = ce;
        step_count++;
    }

    transaction_free(trans);
    solver_free(solv);
    queue_free(&job);
    pool_free(pool);
    for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
    free(installed);

    *out_steps = steps;
    *out_step_count = step_count;
    *out_step_sources_owned = owned_sources;
    return 0;

fail_fast:
    pkgd_steps_free(steps, step_count);
    pkgd_cached_entries_free(owned_sources, step_count);
    transaction_free(trans);
    solver_free(solv);
    queue_free(&job);
    pool_free(pool);
    for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
    free(installed);
    return -1;
}

int pkgd_solve_autoremove(sqlite3* db,
                          PkgdTxStep** out_steps,
                          size_t* out_step_count,
                          char* err,
                          size_t err_sz) {
    *out_steps = NULL;
    *out_step_count = 0;

    PkgPackage* installed = NULL;
    size_t installed_count = 0;
    if (pkgd_db_load_installed_meta(db, &installed, &installed_count) != 0) {
        snprintf(err, err_sz, "failed to load installed packages");
        return -1;
    }
    if (installed_count == 0) {
        free(installed);
        return 0;
    }

    Pool* pool = pool_create();
    pool_setarch(pool, "aarch64");
    Repo* inst_repo = repo_create(pool, "@System");
    pool_set_installed(pool, inst_repo);
    Id* sids = calloc(installed_count, sizeof(Id));
    for (size_t i = 0; i < installed_count; i++) {
        Id sid = pool->nsolvables;
        add_pkg_to_repo(pool, inst_repo, &installed[i]);
        sids[i] = sid;
    }
    pool_createwhatprovides(pool);

    /* O(1) solvable-ID -> installed index lookup table */
    int* sid_to_idx = malloc((size_t)pool->nsolvables * sizeof(int));
    if (sid_to_idx) {
        for (int s_i = 0; s_i < pool->nsolvables; s_i++) sid_to_idx[s_i] = -1;
        for (size_t i = 0; i < installed_count; i++) {
            if (sids[i] >= 0 && sids[i] < pool->nsolvables) sid_to_idx[sids[i]] = (int)i;
        }
    }

    /* BFS from explicit and base packages following SOLVABLE_REQUIRES */
    uint8_t* reachable = calloc(installed_count, 1);
    size_t* bfs_q = calloc(installed_count, sizeof(size_t));
    size_t qh = 0, qt = 0;
    for (size_t i = 0; i < installed_count; i++) {
        const char* rsn = installed[i].install_reason ? installed[i].install_reason : "explicit";
        if (strcmp(rsn, "dep") != 0) {
            reachable[i] = 1;
            bfs_q[qt++] = i;
        }
    }
    Queue reqs;
    queue_init(&reqs);
    while (qh < qt) {
        size_t idx = bfs_q[qh++];
        Solvable* s = pool_id2solvable(pool, sids[idx]);
        queue_empty(&reqs);
        solvable_lookup_idarray(s, SOLVABLE_REQUIRES, &reqs);
        for (int r = 0; r < reqs.count; r++) {
            Id dep = reqs.elements[r];
            Id p, pp;
            FOR_PROVIDES(p, pp, dep) {
                if (sid_to_idx) {
                    if (p >= 0 && p < pool->nsolvables) {
                        int k = sid_to_idx[p];
                        if (k >= 0 && !reachable[k]) {
                            reachable[k] = 1;
                            bfs_q[qt++] = (size_t)k;
                        }
                    }
                } else {
                    for (size_t k = 0; k < installed_count; k++) {
                        if (!reachable[k] && sids[k] == p) {
                            reachable[k] = 1;
                            bfs_q[qt++] = k;
                        }
                    }
                }
            }
        }
    }
    queue_free(&reqs);
    free(sid_to_idx);

    Queue job;
    queue_init(&job);
    int orphan_cnt = 0;
    for (size_t i = 0; i < installed_count; i++) {
        if (!reachable[i]) {
            queue_push2(&job, SOLVER_ERASE | SOLVER_SOLVABLE, sids[i]);
            orphan_cnt++;
        }
    }
    free(reachable);
    free(bfs_q);
    free(sids);

    if (orphan_cnt == 0) {
        queue_free(&job);
        pool_free(pool);
        for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
        free(installed);
        return 0;
    }

    Solver* solv = solver_create(pool);
    int pcnt = solver_solve(solv, &job);
    if (pcnt > 0) {
        const char* pstr = solver_problem2str(solv, 1);
        snprintf(err, err_sz, "autoremove solve failed: %s", pstr ? pstr : "conflict");
        solver_free(solv);
        queue_free(&job);
        pool_free(pool);
        for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
        free(installed);
        return -1;
    }

    Transaction* trans = solver_create_transaction(solv);
    transaction_order(trans, 0);

    PkgdTxStep* steps = NULL;
    size_t step_count = 0;
    size_t step_cap = 0;
    for (int i = 0; i < trans->steps.count; i++) {
        Id p = trans->steps.elements[i];
        Id type = transaction_type(trans, p, SOLVER_TRANSACTION_SHOW_ACTIVE);
        if (type != SOLVER_TRANSACTION_ERASE) continue;
        Solvable* s = pool_id2solvable(pool, p);
        const char* pname = pool_id2str(pool, s->name);
        PkgPackage* oldp = find_pkg_by_name_sorted(installed, installed_count, pname);
        PkgdTxStep step;
        memset(&step, 0, sizeof(step));
        step.action = PKGD_STEP_ERASE;
        step.pkg_name = strdup(pname);
        if (oldp) {
            step.old_pkg = clone_pkg_meta(oldp);
            if (step.old_pkg) (void)pkgd_db_load_pkg_files(db, step.old_pkg);
        }
        if (step_count == step_cap) {
            size_t ncap = (step_cap == 0) ? 8 : (step_cap * 2);
            PkgdTxStep* ns = realloc(steps, ncap * sizeof(PkgdTxStep));
            if (!ns) {
                pkgd_steps_free(steps, step_count);
                free(step.pkg_name);
                if (step.old_pkg) {
                    pkg_package_free(step.old_pkg);
                    free(step.old_pkg);
                }
                transaction_free(trans);
                solver_free(solv);
                queue_free(&job);
                pool_free(pool);
                for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
                free(installed);
                return -1;
            }
            steps = ns;
            step_cap = ncap;
        }
        steps[step_count++] = step;
    }

    transaction_free(trans);
    solver_free(solv);
    queue_free(&job);
    pool_free(pool);
    for (size_t j = 0; j < installed_count; j++) pkg_package_free(&installed[j]);
    free(installed);

    *out_steps = steps;
    *out_step_count = step_count;
    return 0;
}

static void solve_sb_append(char** buf, size_t* len, size_t* cap, const char* s) {
    size_t slen = strlen(s);
    if (*len + slen + 1 > *cap) {
        size_t ncap = (*cap == 0) ? 512 : *cap;
        while (ncap < *len + slen + 1) ncap *= 2;
        char* nb = realloc(*buf, ncap);
        if (!nb) return;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, slen + 1);
    *len += slen;
}

static void emit_update_row(char** buf,
                            size_t* len,
                            size_t* cap,
                            int as_json,
                            int* updates,
                            const char* name,
                            const char* inst_evr,
                            const char* best_evr,
                            const char* best_repo) {
    if (as_json) {
        if (*updates > 0) solve_sb_append(buf, len, cap, ",");
        solve_sb_append(buf, len, cap, "{\"name\":");
        pkgd_json_append_escaped(buf, len, cap, name);
        solve_sb_append(buf, len, cap, ",\"installed\":");
        pkgd_json_append_escaped(buf, len, cap, inst_evr);
        solve_sb_append(buf, len, cap, ",\"available\":");
        pkgd_json_append_escaped(buf, len, cap, best_evr);
        solve_sb_append(buf, len, cap, ",\"repo\":");
        pkgd_json_append_escaped(buf, len, cap, best_repo);
        solve_sb_append(buf, len, cap, "}");
    } else {
        if (*updates == 0) {
            solve_sb_append(buf, len, cap, "Package              | Installed       | Available       | Repository\n");
            solve_sb_append(buf, len, cap, "---------------------+-----------------+-----------------+-----------\n");
        }
        char line[512];
        snprintf(line, sizeof(line), "%-20s | %-15s | %-15s | %s\n",
                 name, inst_evr, best_evr, best_repo);
        solve_sb_append(buf, len, cap, line);
    }
    (*updates)++;
}

int pkgd_solve_check_update(sqlite3* db,
                            int as_json,
                            char** out_text,
                            char* err,
                            size_t err_sz) {
    /* Single indexed SQL JOIN: zero pkg_files N+1 reads and zero meta_json parsing */
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT p.name, p.version, p.release, r.version, r.release, r.repo_name "
            "FROM packages p "
            "JOIN repo_cache r ON r.name = p.name "
            "ORDER BY p.name",
            -1, &st, NULL) != SQLITE_OK) {
        snprintf(err, err_sz, "failed querying package updates");
        return -1;
    }

    Pool* pool = pool_create();
    pool_setarch(pool, "aarch64");
    char* buf = NULL;
    size_t len = 0, cap = 0;
    int updates = 0;
    if (as_json) solve_sb_append(&buf, &len, &cap, "[");

    char cur_name[256] = {0};
    char cur_inst_evr[128] = {0};
    char best_evr[128] = {0};
    char best_repo[128] = {0};
    int have_best = 0;

    while (sqlite3_step(st) == SQLITE_ROW) {
        const char* name = (const char*)sqlite3_column_text(st, 0);
        const char* iver = (const char*)sqlite3_column_text(st, 1);
        int64_t irel = sqlite3_column_int64(st, 2);
        const char* rver = (const char*)sqlite3_column_text(st, 3);
        int64_t rrel = sqlite3_column_int64(st, 4);
        const char* rrepo = (const char*)sqlite3_column_text(st, 5);
        if (!name) continue;

        if (cur_name[0] != '\0' && strcmp(cur_name, name) != 0) {
            if (have_best) {
                emit_update_row(&buf, &len, &cap, as_json, &updates,
                                cur_name, cur_inst_evr, best_evr, best_repo);
            }
            have_best = 0;
            cur_name[0] = '\0';
        }
        if (cur_name[0] == '\0') {
            snprintf(cur_name, sizeof(cur_name), "%s", name);
            snprintf(cur_inst_evr, sizeof(cur_inst_evr), "%s-%lld",
                     iver ? iver : "0", (long long)irel);
        }

        char cand_evr[128];
        snprintf(cand_evr, sizeof(cand_evr), "%s-%lld", rver ? rver : "0", (long long)rrel);
        const char* cmp_against = have_best ? best_evr : cur_inst_evr;
        if (pool_evrcmp_str(pool, cand_evr, cmp_against, EVRCMP_COMPARE) > 0) {
            snprintf(best_evr, sizeof(best_evr), "%s", cand_evr);
            snprintf(best_repo, sizeof(best_repo), "%s", rrepo ? rrepo : "");
            have_best = 1;
        }
    }
    if (cur_name[0] != '\0' && have_best) {
        emit_update_row(&buf, &len, &cap, as_json, &updates,
                        cur_name, cur_inst_evr, best_evr, best_repo);
    }

    sqlite3_finalize(st);
    pool_free(pool);

    if (as_json) {
        solve_sb_append(&buf, &len, &cap, "]\n");
    } else if (updates == 0) {
        solve_sb_append(&buf, &len, &cap, "All packages are up to date.\n");
    }
    *out_text = buf ? buf : strdup("");
    return 0;
}
