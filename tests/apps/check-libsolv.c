#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "pool.h"
#include "poolarch.h"
#include "repo.h"
#include "solvable.h"
#include "solver.h"
#include "transaction.h"

static Id make_pkg(Repo* repo, const char* name, const char* evr,
                   const char* arch) {
    Pool* pool = repo->pool;
    Id sid = repo_add_solvable(repo);
    Solvable* s = pool_id2solvable(pool, sid);
    s->name = pool_str2id(pool, name, 1);
    s->evr = pool_str2id(pool, evr, 1);
    s->arch = pool_str2id(pool, arch, 1);
    s->provides = repo_addid_dep(
        repo, s->provides,
        pool_rel2id(pool, s->name, s->evr, REL_EQ, 1), 0);
    return sid;
}

static void add_req(Repo* repo, Id sid, const char* dep_name, int flags,
                    const char* dep_evr) {
    Pool* pool = repo->pool;
    Solvable* s = pool_id2solvable(pool, sid);
    Id dep = pool_str2id(pool, dep_name, 1);
    if (dep_evr) {
        dep = pool_rel2id(pool, dep, pool_str2id(pool, dep_evr, 1), flags, 1);
    }
    s->requires = repo_addid_dep(repo, s->requires, dep, 0);
}

static void add_conflict(Repo* repo, Id sid, const char* dep_name) {
    Pool* pool = repo->pool;
    Solvable* s = pool_id2solvable(pool, sid);
    Id dep = pool_str2id(pool, dep_name, 1);
    s->conflicts = repo_addid_dep(repo, s->conflicts, dep, 0);
}

int main(void) {
    Pool* pool = pool_create();
    pool_setarch(pool, "aarch64");

    Repo* installed = repo_create(pool, "@System");
    pool_set_installed(pool, installed);
    Repo* remote = repo_create(pool, "silt-base");

    /* Remote packages: libcrypto-4.4, libhttp-2.1 (req libcrypto >= 4.0), app-web-1.0 (req libhttp >= 2.0) */
    Id r_crypto = make_pkg(remote, "libcrypto", "4.4.1-1", "aarch64");
    Id r_http21 = make_pkg(remote, "libhttp", "2.1.0-1", "aarch64");
    add_req(remote, r_http21, "libcrypto", REL_GT | REL_EQ, "4.0.0-1");
    Id r_web10 = make_pkg(remote, "app-web", "1.0.0-1", "aarch64");
    add_req(remote, r_web10, "libhttp", REL_GT | REL_EQ, "2.0.0-1");

    /* Conflicting package */
    Id r_bad = make_pkg(remote, "app-conflict", "1.0.0-1", "aarch64");
    add_conflict(remote, r_bad, "libhttp");

    pool_createwhatprovides(pool);

    /* 1. Install app-web -> transitive dependencies + topological order */
    Queue job;
    queue_init(&job);
    queue_push2(&job, SOLVER_INSTALL | SOLVER_SOLVABLE_NAME,
                pool_str2id(pool, "app-web", 1));

    Solver* solv = solver_create(pool);
    int pcnt = solver_solve(solv, &job);
    assert(pcnt == 0);

    Transaction* trans = solver_create_transaction(solv);
    assert(trans != NULL);
    transaction_order(trans, 0);
    assert(trans->steps.count == 3);

    /* Verify topological order: libcrypto before libhttp before app-web */
    const char* order[3];
    for (int i = 0; i < 3; i++) {
        Id p = trans->steps.elements[i];
        assert(transaction_type(trans, p, SOLVER_TRANSACTION_RPM_ONLY)
               == SOLVER_TRANSACTION_INSTALL);
        order[i] = pool_id2str(pool, pool_id2solvable(pool, p)->name);
    }
    assert(strcmp(order[0], "libcrypto") == 0);
    assert(strcmp(order[1], "libhttp") == 0);
    assert(strcmp(order[2], "app-web") == 0);
    transaction_free(trans);
    solver_free(solv);

    /* 2. Conflict detection: app-web + app-conflict must report a SAT problem */
    queue_push2(&job, SOLVER_INSTALL | SOLVER_SOLVABLE_NAME,
                pool_str2id(pool, "app-conflict", 1));
    solv = solver_create(pool);
    pcnt = solver_solve(solv, &job);
    assert(pcnt > 0);
    solver_free(solv);
    queue_free(&job);

    /* 3. Upgrade scenario: mark v1 installed, publish v2 in remote, run SOLVER_UPDATE */
    Id i_crypto = make_pkg(installed, "libcrypto", "4.4.1-1", "aarch64");
    Id i_http = make_pkg(installed, "libhttp", "2.1.0-1", "aarch64");
    add_req(installed, i_http, "libcrypto", REL_GT | REL_EQ, "4.0.0-1");
    Id i_web = make_pkg(installed, "app-web", "1.0.0-1", "aarch64");
    add_req(installed, i_web, "libhttp", REL_GT | REL_EQ, "2.0.0-1");
    (void)r_crypto;
    (void)i_crypto;

    Id r_http25 = make_pkg(remote, "libhttp", "2.5.0-1", "aarch64");
    add_req(remote, r_http25, "libcrypto", REL_GT | REL_EQ, "4.0.0-1");
    Id r_web20 = make_pkg(remote, "app-web", "2.0.0-1", "aarch64");
    add_req(remote, r_web20, "libhttp", REL_GT | REL_EQ, "2.5.0-1");

    pool_createwhatprovides(pool);
    queue_init(&job);
    queue_push2(&job, SOLVER_UPDATE | SOLVER_SOLVABLE_ALL, 0);
    solv = solver_create(pool);
    pcnt = solver_solve(solv, &job);
    assert(pcnt == 0);
    trans = solver_create_transaction(solv);
    assert(trans != NULL);
    int upgrades = 0;
    for (int i = 0; i < trans->steps.count; i++) {
        Id p = trans->steps.elements[i];
        Id t = transaction_type(trans, p, SOLVER_TRANSACTION_SHOW_ACTIVE);
        if (t == SOLVER_TRANSACTION_UPGRADE) upgrades++;
    }
    assert(upgrades == 2); /* libhttp 2.1->2.5 and app-web 1.0->2.0 */
    transaction_free(trans);
    solver_free(solv);
    queue_free(&job);

    /* 4. Clean removal with reverse-dependency check */
    queue_init(&job);
    queue_push2(&job, SOLVER_ERASE | SOLVER_SOLVABLE_NAME,
                pool_str2id(pool, "libcrypto", 1));
    solv = solver_create(pool);
    pcnt = solver_solve(solv, &job);
    assert(pcnt > 0); /* cannot erase libcrypto while app-web & libhttp depend on it */
    solver_free(solv);
    queue_free(&job);

    pool_free(pool);
    puts("check-libsolv: PASS");
    return 0;
}
