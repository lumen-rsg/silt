#include "initd/transaction.h"

static int pulls_unit(InitEdgeType type) {
    return type == INIT_EDGE_REQUIRES || type == INIT_EDGE_WANTS;
}

InitStatus init_transaction_plan(const InitManifest* manifest,
                                 const char* root_name,
                                 InitTransaction* transaction) {
    if (!manifest || !root_name || !transaction) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }

    int root = init_manifest_find_unit(manifest, root_name);
    if (root < 0) return INIT_STATUS_NOT_FOUND;

    transaction->root_unit = (uint16_t)root;
    transaction->job_count = 0;
    for (uint16_t unit = 0; unit < INITD_MAX_UNITS; unit++) {
        transaction->included[unit] = 0;
        transaction->units[unit] = 0;
        transaction->levels[unit] = 0;
    }
    transaction->included[root] = 1;

    // Compute the complete Requires/Wants closure using O(E + U) 64-bit
    // bitset reachability without recursion (SILT-H40 / PERF-SILT-18).
    _Static_assert(INITD_MAX_UNITS <= 64U, "bitmask requires <= 64 units");
    uint64_t pull_mask[INITD_MAX_UNITS] = { 0 };
    for (uint16_t index = 0; index < manifest->edge_count; index++) {
        const InitEdge* edge = &manifest->edges[index];
        if (pulls_unit(edge->type) && edge->source < manifest->unit_count
            && edge->target < manifest->unit_count) {
            pull_mask[edge->source] |= (1ULL << edge->target);
        }
    }
    uint64_t included_mask = 1ULL << (uint16_t)root;
    uint64_t frontier = included_mask;
    while (frontier != 0ULL) {
        uint16_t u = initd_ctz64(frontier);
        frontier &= frontier - 1ULL;
        uint64_t next = pull_mask[u] & ~included_mask;
        included_mask |= next;
        frontier |= next;
    }
    uint16_t included_count = 0;
    for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
        if ((included_mask & (1ULL << unit)) != 0ULL) {
            transaction->included[unit] = 1;
            included_count++;
        }
    }

    for (uint16_t index = 0; index < manifest->edge_count; index++) {
        const InitEdge* edge = &manifest->edges[index];
        if (edge->type == INIT_EDGE_CONFLICTS
            && transaction->included[edge->source]
            && transaction->included[edge->target]) {
            return INIT_STATUS_CONFLICT;
        }
    }

    // Build compact O(E) precedence bitset adjacency (PERF-06):
    // adj_mask[before] has bit `after` set when `before` must precede `after`.
    uint64_t adj_mask[INITD_MAX_UNITS] = { 0 };
    uint16_t indegree[INITD_MAX_UNITS] = { 0 };
    uint16_t level[INITD_MAX_UNITS] = { 0 };

    for (uint16_t index = 0; index < manifest->edge_count; index++) {
        const InitEdge* edge = &manifest->edges[index];
        uint16_t before = UINT16_MAX;
        uint16_t after = UINT16_MAX;
        if (edge->type == INIT_EDGE_BEFORE) {
            before = edge->source;
            after = edge->target;
        } else if (edge->type == INIT_EDGE_REQUIRES
                   || edge->type == INIT_EDGE_AFTER) {
            before = edge->target;
            after = edge->source;
        } else {
            continue;
        }
        if (before >= manifest->unit_count || after >= manifest->unit_count
            || !transaction->included[before]
            || !transaction->included[after]) {
            continue;
        }
        uint64_t bit = 1ULL << after;
        if ((adj_mask[before] & bit) == 0ULL) {
            adj_mask[before] |= bit;
            indegree[after]++;
        }
    }

    uint64_t ready_mask = 0;
    for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
        if (transaction->included[unit] && indegree[unit] == 0) {
            ready_mask |= 1ULL << unit;
        }
    }

    while (transaction->job_count < included_count) {
        if (ready_mask == 0ULL) return INIT_STATUS_CYCLE;
        uint16_t unit = initd_ctz64(ready_mask);
        ready_mask &= ready_mask - 1ULL;

        uint16_t job = transaction->job_count++;
        transaction->units[job] = unit;
        transaction->levels[job] = level[unit];

        uint64_t outgoing = adj_mask[unit];
        while (outgoing != 0ULL) {
            uint16_t successor = initd_ctz64(outgoing);
            outgoing &= outgoing - 1ULL;
            if (indegree[successor] == 0) return INIT_STATUS_CORRUPT;
            indegree[successor]--;
            if (level[successor] <= level[unit]) {
                level[successor] = (uint16_t)(level[unit] + 1U);
            }
            if (indegree[successor] == 0) {
                ready_mask |= 1ULL << successor;
            }
        }
    }

    return INIT_STATUS_OK;
}

int init_transaction_contains(const InitTransaction* transaction,
                              uint16_t unit) {
    return transaction && unit < INITD_MAX_UNITS
        && transaction->included[unit] != 0;
}
