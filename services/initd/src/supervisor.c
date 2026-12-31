#include "initd/supervisor.h"

#include <stddef.h>

static uint64_t add_deadline(uint64_t now_ms, uint32_t duration_ms) {
    if ((uint64_t)duration_ms > UINT64_MAX - now_ms) return UINT64_MAX;
    return now_ms + duration_ms;
}

static uint32_t doubled_backoff(uint32_t current, uint32_t maximum) {
    if (current == 0 || maximum == 0) return current;
    if (current >= maximum) return maximum;
    if (current > maximum - current) return maximum;
    uint32_t doubled = current + current;
    return doubled > maximum ? maximum : doubled;
}

static int result_is_failure(InitUnitResult result) {
    return result != INIT_RESULT_NONE && result != INIT_RESULT_SUCCESS;
}

static int should_restart(const InitUnit* unit, InitUnitResult result) {
    return unit->restart == INIT_RESTART_ALWAYS
        || (unit->restart == INIT_RESTART_ON_FAILURE
            && result_is_failure(result));
}

static void activate_recovery_targets(InitSupervisor* supervisor,
                                      uint16_t failed_unit,
                                      uint64_t now_ms) {
    for (uint16_t index = 0; index < supervisor->manifest->edge_count; index++) {
        const InitEdge* edge = &supervisor->manifest->edges[index];
        if (edge->source != failed_unit || edge->type != INIT_EDGE_ON_FAILURE) {
            continue;
        }
        InitUnitRuntime* recovery = &supervisor->units[edge->target];
        recovery->desired_active = 1;
        recovery->transaction_member = 1;
        if (recovery->state == INIT_STATE_INACTIVE
            || recovery->state == INIT_STATE_FAILED) {
            recovery->state = INIT_STATE_QUEUED;
            recovery->result = INIT_RESULT_NONE;
            recovery->state_since_ms = now_ms;
        }
    }
}

static void publish_terminal_failure(InitSupervisor* supervisor,
                                     uint16_t unit_index,
                                     InitUnitResult result,
                                     uint64_t now_ms) {
    const InitUnit* unit = &supervisor->manifest->units[unit_index];
    activate_recovery_targets(supervisor, unit_index, now_ms);
    if ((unit->flags & INITD_UNIT_FLAG_CRITICAL) != 0
        && unit->critical_action != INIT_CRITICAL_NONE
        && supervisor->terminal_action == INIT_CRITICAL_NONE) {
        supervisor->terminal_action = unit->critical_action;
        if (supervisor->backend.vtable->terminal_action) {
            supervisor->backend.vtable->terminal_action(
                supervisor->backend.context, unit_index,
                unit->critical_action, result);
        }
    }
}

static void schedule_restart(InitUnitRuntime* runtime, const InitUnit* unit,
                             uint64_t now_ms) {
    uint32_t delay = runtime->backoff_ms;
    if (delay == 0) delay = unit->restart_delay_ms;
    runtime->restart_at_ms = add_deadline(now_ms, delay);
    runtime->backoff_ms = doubled_backoff(
        delay, unit->restart_backoff_max_ms);
    runtime->state = INIT_STATE_BACKOFF;
    runtime->state_since_ms = now_ms;
    runtime->deadline_ms = 0;
}

static void complete_failure(InitSupervisor* supervisor, uint16_t unit_index,
                             InitUnitResult result, uint64_t now_ms) {
    InitUnitRuntime* runtime = &supervisor->units[unit_index];
    const InitUnit* unit = &supervisor->manifest->units[unit_index];
    runtime->result = result;
    runtime->process_cookie = 0;
    runtime->deadline_ms = 0;
    runtime->stop_for_failure = 0;
    if (runtime->desired_active && should_restart(unit, result)) {
        schedule_restart(runtime, unit, now_ms);
    } else {
        runtime->state = result == INIT_RESULT_SUCCESS
            ? INIT_STATE_INACTIVE : INIT_STATE_FAILED;
        runtime->state_since_ms = now_ms;
        if (result_is_failure(result)) {
            publish_terminal_failure(supervisor, unit_index, result, now_ms);
        }
    }
}

static int rate_limit_allows(InitUnitRuntime* runtime, const InitUnit* unit,
                             uint64_t now_ms) {
    if (runtime->start_count == 0
        || now_ms < runtime->start_window_ms
        || now_ms - runtime->start_window_ms
            >= unit->start_limit_interval_ms) {
        runtime->start_window_ms = now_ms;
        runtime->start_count = 0;
    }
    if (runtime->start_count >= unit->start_limit_burst) return 0;
    runtime->start_count++;
    return 1;
}

static InitStatus begin_unit(InitSupervisor* supervisor, uint16_t unit_index,
                             uint64_t now_ms) {
    InitUnitRuntime* runtime = &supervisor->units[unit_index];
    const InitUnit* unit = &supervisor->manifest->units[unit_index];

    if (unit->kind == INIT_UNIT_TARGET) {
        runtime->generation++;
        if (runtime->generation == 0) runtime->generation = 1;
        runtime->state = INIT_STATE_READY;
        runtime->result = INIT_RESULT_SUCCESS;
        runtime->state_since_ms = now_ms;
        runtime->ready_since_ms = now_ms;
        return INIT_STATUS_OK;
    }

    if (unit->kind == INIT_UNIT_SERVICE
        && !rate_limit_allows(runtime, unit, now_ms)) {
        runtime->state = INIT_STATE_FAILED;
        runtime->result = INIT_RESULT_RATE_LIMIT;
        runtime->state_since_ms = now_ms;
        publish_terminal_failure(
            supervisor, unit_index, INIT_RESULT_RATE_LIMIT, now_ms);
        return INIT_STATUS_RATE_LIMITED;
    }

    runtime->generation++;
    if (runtime->generation == 0) runtime->generation = 1;
    uint64_t process_cookie = 0;
    InitStatus status = supervisor->backend.vtable->start(
        supervisor->backend.context, supervisor->manifest, unit_index,
        runtime->generation, &process_cookie);
    if (status == INIT_STATUS_SKIPPED) {
        runtime->state = INIT_STATE_INACTIVE;
        runtime->result = INIT_RESULT_SUCCESS;
        runtime->process_cookie = 0;
        runtime->deadline_ms = 0;
        runtime->stop_for_failure = 0;
        runtime->state_since_ms = now_ms;
        return INIT_STATUS_OK;
    }
    if (status != INIT_STATUS_OK || process_cookie == 0) {
        complete_failure(supervisor, unit_index, INIT_RESULT_RESOURCE, now_ms);
        return status == INIT_STATUS_OK ? INIT_STATUS_BACKEND : status;
    }

    runtime->process_cookie = process_cookie;
    runtime->result = INIT_RESULT_NONE;
    runtime->state_since_ms = now_ms;
    runtime->stop_for_failure = 0;
    if (unit->kind != INIT_UNIT_SERVICE
        || unit->service_type == INIT_SERVICE_SIMPLE) {
        runtime->state = INIT_STATE_READY;
        runtime->result = INIT_RESULT_SUCCESS;
        runtime->ready_since_ms = now_ms;
        runtime->deadline_ms = unit->watchdog_ms == 0 ? 0
            : add_deadline(now_ms, unit->watchdog_ms);
    } else {
        runtime->state = INIT_STATE_STARTING;
        runtime->deadline_ms = add_deadline(now_ms, unit->start_timeout_ms);
    }
    return INIT_STATUS_OK;
}

// Precompute unit state bitmasks for O(1) ordering checks (SILT-H40).
static void build_state_masks(const InitSupervisor* supervisor,
                              uint64_t* active_members_out,
                              uint64_t* failed_or_inactive_out,
                              uint64_t* in_progress_out) {
    uint64_t members = 0ULL;
    uint64_t satisfied = 0ULL;
    uint64_t failed_or_inactive = 0ULL;
    for (uint16_t u = 0; u < supervisor->manifest->unit_count; u++) {
        const InitUnitRuntime* rt = &supervisor->units[u];
        if (!rt->transaction_member) continue;
        uint64_t bit = 1ULL << u;
        members |= bit;
        if (rt->state == INIT_STATE_READY
            || (rt->state == INIT_STATE_INACTIVE
                && rt->result == INIT_RESULT_SUCCESS)) {
            satisfied |= bit;
        } else if (rt->state == INIT_STATE_FAILED
                   || rt->state == INIT_STATE_INACTIVE) {
            failed_or_inactive |= bit;
        }
    }
    *active_members_out = members;
    *failed_or_inactive_out = failed_or_inactive;
    *in_progress_out = members & ~(satisfied | failed_or_inactive);
}

static void update_state_masks_unit(const InitSupervisor* supervisor,
                                    uint16_t u,
                                    uint64_t* active_members,
                                    uint64_t* failed_or_inactive,
                                    uint64_t* in_progress) {
    const InitUnitRuntime* rt = &supervisor->units[u];
    uint64_t bit = 1ULL << u;
    if (!rt->transaction_member) {
        *active_members &= ~bit;
        *failed_or_inactive &= ~bit;
        *in_progress &= ~bit;
        return;
    }
    *active_members |= bit;
    if (rt->state == INIT_STATE_READY
        || (rt->state == INIT_STATE_INACTIVE
            && rt->result == INIT_RESULT_SUCCESS)) {
        *failed_or_inactive &= ~bit;
        *in_progress &= ~bit;
    } else if (rt->state == INIT_STATE_FAILED
               || rt->state == INIT_STATE_INACTIVE) {
        *failed_or_inactive |= bit;
        *in_progress &= ~bit;
    } else {
        *failed_or_inactive &= ~bit;
        *in_progress |= bit;
    }
}

static int ordering_ready_fast(const InitSupervisor* supervisor,
                               uint16_t unit_index,
                               uint64_t active_members,
                               uint64_t failed_or_inactive,
                               uint64_t in_progress,
                               int* dependency_failed) {
    *dependency_failed = 0;
    uint64_t hard = supervisor->hard_pred[unit_index] & active_members;
    uint64_t soft = supervisor->soft_pred[unit_index] & active_members;
    if (((hard | soft) & in_progress) != 0ULL) {
        return 0;
    }
    if ((hard & failed_or_inactive) != 0ULL) {
        *dependency_failed = 1;
        return 0;
    }
    return 1;
}

static void request_forced_stop(InitSupervisor* supervisor,
                                uint16_t unit_index,
                                InitUnitResult reason, uint64_t now_ms) {
    InitUnitRuntime* runtime = &supervisor->units[unit_index];
    const InitUnit* unit = &supervisor->manifest->units[unit_index];
    runtime->result = reason;
    runtime->stop_for_failure = 1;
    runtime->state = INIT_STATE_STOPPING;
    runtime->state_since_ms = now_ms;
    runtime->deadline_ms = add_deadline(now_ms, unit->stop_timeout_ms);
    (void)supervisor->backend.vtable->request_stop(
        supervisor->backend.context, unit_index, runtime->generation,
        runtime->process_cookie, 1);
}

static void handle_binding_loss(InitSupervisor* supervisor, uint64_t now_ms) {
    if (!supervisor->has_binding_edges) return;
    for (uint16_t target_idx = 0;
         target_idx < supervisor->manifest->unit_count; target_idx++) {
        uint64_t bt = supervisor->binds_to_deps[target_idx];
        uint64_t po = supervisor->part_of_deps[target_idx];
        if (bt == 0ULL && po == 0ULL) continue;
        const InitUnitRuntime* target = &supervisor->units[target_idx];
        if (bt != 0ULL && target->state != INIT_STATE_READY) {
            uint64_t mask = bt;
            while (mask != 0ULL) {
                uint16_t src = initd_ctz64(mask);
                mask &= mask - 1ULL;
                InitUnitRuntime* dependent = &supervisor->units[src];
                if (dependent->state == INIT_STATE_READY
                    || dependent->state == INIT_STATE_STARTING) {
                    request_forced_stop(supervisor, src,
                                        INIT_RESULT_DEPENDENCY, now_ms);
                }
            }
        }
        if (po != 0ULL && target->generation > 0
            && (target->state == INIT_STATE_STOPPING
                || target->state == INIT_STATE_INACTIVE
                || target->state == INIT_STATE_FAILED
                || target->state == INIT_STATE_BACKOFF)) {
            uint64_t mask = po;
            while (mask != 0ULL) {
                uint16_t src = initd_ctz64(mask);
                mask &= mask - 1ULL;
                InitUnitRuntime* dependent = &supervisor->units[src];
                if (dependent->state == INIT_STATE_READY
                    || dependent->state == INIT_STATE_STARTING) {
                    request_forced_stop(supervisor, src,
                                        INIT_RESULT_DEPENDENCY, now_ms);
                }
            }
        }
    }
}

InitStatus init_supervisor_init(InitSupervisor* supervisor,
                                const InitManifest* manifest,
                                InitBackend backend) {
    if (!supervisor || !manifest || !backend.vtable
        || !backend.vtable->start || !backend.vtable->request_stop) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    supervisor->manifest = manifest;
    supervisor->backend = backend;
    supervisor->transaction_active = 0;
    supervisor->shutdown_active = 0;
    supervisor->shutdown_cursor = -1;
    supervisor->terminal_action = INIT_CRITICAL_NONE;
    supervisor->transaction_result = INIT_STATUS_OK;
    supervisor->transaction.root_unit = 0;
    supervisor->transaction.job_count = 0;
    supervisor->has_binding_edges = 0;
    for (uint16_t index = 0; index < INITD_MAX_UNITS; index++) {
        supervisor->hard_pred[index] = 0ULL;
        supervisor->soft_pred[index] = 0ULL;
        supervisor->binds_to_deps[index] = 0ULL;
        supervisor->part_of_deps[index] = 0ULL;
        supervisor->transaction.units[index] = 0;
        supervisor->transaction.levels[index] = 0;
        supervisor->transaction.included[index] = 0;
        InitUnitRuntime* runtime = &supervisor->units[index];
        runtime->state = INIT_STATE_INACTIVE;
        runtime->result = INIT_RESULT_NONE;
        runtime->generation = 0;
        runtime->process_cookie = 0;
        runtime->state_since_ms = 0;
        runtime->deadline_ms = 0;
        runtime->restart_at_ms = 0;
        runtime->ready_since_ms = 0;
        runtime->start_window_ms = 0;
        runtime->start_count = 0;
        runtime->backoff_ms = 0;
        runtime->desired_active = 0;
        runtime->transaction_member = 0;
        runtime->stop_for_failure = 0;
        runtime->restart_requested = 0;
    }
    _Static_assert(INITD_MAX_UNITS <= 64U, "bitmask requires <= 64 units");
    for (uint16_t index = 0; index < manifest->edge_count; index++) {
        const InitEdge* edge = &manifest->edges[index];
        if (edge->source >= manifest->unit_count
            || edge->target >= manifest->unit_count) {
            continue;
        }
        if (edge->type == INIT_EDGE_REQUIRES) {
            supervisor->hard_pred[edge->source] |= 1ULL << edge->target;
        } else if (edge->type == INIT_EDGE_AFTER) {
            supervisor->soft_pred[edge->source] |= 1ULL << edge->target;
        } else if (edge->type == INIT_EDGE_BEFORE) {
            supervisor->soft_pred[edge->target] |= 1ULL << edge->source;
        } else if (edge->type == INIT_EDGE_BINDS_TO) {
            supervisor->binds_to_deps[edge->target] |= 1ULL << edge->source;
            supervisor->has_binding_edges = 1;
        } else if (edge->type == INIT_EDGE_PART_OF) {
            supervisor->part_of_deps[edge->target] |= 1ULL << edge->source;
            supervisor->has_binding_edges = 1;
        }
    }
    return INIT_STATUS_OK;
}

InitStatus init_supervisor_start(InitSupervisor* supervisor,
                                 const char* root_name, uint64_t now_ms) {
    if (!supervisor || !root_name) return INIT_STATUS_INVALID_ARGUMENT;
    if (supervisor->transaction_active) return INIT_STATUS_BUSY;

    InitStatus status = init_transaction_plan(
        supervisor->manifest, root_name, &supervisor->transaction);
    if (status != INIT_STATUS_OK) return status;

    for (uint16_t index = 0; index < supervisor->manifest->unit_count; index++) {
        InitUnitRuntime* runtime = &supervisor->units[index];
        runtime->transaction_member = supervisor->transaction.included[index];
        if (!runtime->transaction_member) continue;
        int completed_oneshot = runtime->desired_active
            && runtime->state == INIT_STATE_INACTIVE
            && runtime->result == INIT_RESULT_SUCCESS;
        runtime->desired_active = 1;
        if (!completed_oneshot
            && (runtime->state == INIT_STATE_INACTIVE
                || runtime->state == INIT_STATE_FAILED)) {
            runtime->state = INIT_STATE_QUEUED;
            runtime->result = INIT_RESULT_NONE;
            runtime->state_since_ms = now_ms;
        }
    }
    supervisor->transaction_active = 1;
    supervisor->transaction_result = INIT_STATUS_OK;
    return init_supervisor_step(supervisor, now_ms);
}

InitStatus init_supervisor_step(InitSupervisor* supervisor, uint64_t now_ms) {
    if (!supervisor) return INIT_STATUS_INVALID_ARGUMENT;

    for (uint16_t index = 0; index < supervisor->manifest->unit_count; index++) {
        InitUnitRuntime* runtime = &supervisor->units[index];
        const InitUnit* unit = &supervisor->manifest->units[index];

        if (runtime->state == INIT_STATE_BACKOFF
            && now_ms >= runtime->restart_at_ms) {
            runtime->state = INIT_STATE_QUEUED;
            runtime->state_since_ms = now_ms;
        } else if (runtime->state == INIT_STATE_STARTING
                   && runtime->deadline_ms != 0
                   && now_ms >= runtime->deadline_ms) {
            request_forced_stop(supervisor, index,
                                INIT_RESULT_START_TIMEOUT, now_ms);
        } else if (runtime->state == INIT_STATE_READY
                   && unit->watchdog_ms != 0
                   && runtime->deadline_ms != 0
                   && now_ms >= runtime->deadline_ms) {
            request_forced_stop(supervisor, index,
                                INIT_RESULT_WATCHDOG, now_ms);
        } else if (runtime->state == INIT_STATE_STOPPING
                   && runtime->deadline_ms != 0
                   && now_ms >= runtime->deadline_ms) {
            if (runtime->result == INIT_RESULT_STOP_TIMEOUT
                && runtime->stop_for_failure) {
                // Bounded forced-termination grace expired (GAP-03): mark
                // unit failed so shutdown never hangs permanently.
                complete_failure(supervisor, index,
                                 INIT_RESULT_STOP_TIMEOUT, now_ms);
            } else {
                runtime->result = INIT_RESULT_STOP_TIMEOUT;
                runtime->stop_for_failure = 1;
                runtime->deadline_ms = add_deadline(now_ms, 1000U);
                (void)supervisor->backend.vtable->request_stop(
                    supervisor->backend.context, index, runtime->generation,
                    runtime->process_cookie, 1);
            }
        } else if (runtime->state == INIT_STATE_READY
                   && runtime->backoff_ms != 0
                   && unit->stable_ready_ms != 0
                   && now_ms >= runtime->ready_since_ms
                   && now_ms - runtime->ready_since_ms
                       >= unit->stable_ready_ms) {
            runtime->backoff_ms = unit->restart_delay_ms;
        }
    }

    // A failed hard dependency is terminal for the dependent activation.
    if (!supervisor->shutdown_active) {
        uint64_t active_members = 0ULL;
        uint64_t failed_or_inactive = 0ULL;
        uint64_t in_progress = 0ULL;
        build_state_masks(supervisor, &active_members,
                          &failed_or_inactive, &in_progress);
        for (uint16_t job = 0; job < supervisor->transaction.job_count; job++) {
            uint16_t unit = supervisor->transaction.units[job];
            InitUnitRuntime* runtime = &supervisor->units[unit];
            if (runtime->state != INIT_STATE_QUEUED) continue;
            int dependency_failed = 0;
            if (!ordering_ready_fast(supervisor, unit, active_members,
                                     failed_or_inactive, in_progress,
                                     &dependency_failed)) {
                if (dependency_failed) {
                    runtime->state = INIT_STATE_FAILED;
                    runtime->result = INIT_RESULT_DEPENDENCY;
                    runtime->state_since_ms = now_ms;
                    update_state_masks_unit(supervisor, unit, &active_members,
                                            &failed_or_inactive, &in_progress);
                }
                continue;
            }
            (void)begin_unit(supervisor, unit, now_ms);
            update_state_masks_unit(supervisor, unit, &active_members,
                                    &failed_or_inactive, &in_progress);
        }

        // OnFailure targets do not pull into the original transaction. Once a
        // terminal failure explicitly activates one, start it under the same
        // deterministic manifest-index ordering.
        for (uint16_t unit = 0; unit < supervisor->manifest->unit_count; unit++) {
            InitUnitRuntime* runtime = &supervisor->units[unit];
            if (runtime->state != INIT_STATE_QUEUED || !runtime->desired_active
                || supervisor->transaction.included[unit]) {
                continue;
            }
            int dependency_failed = 0;
            if (ordering_ready_fast(supervisor, unit, active_members,
                                    failed_or_inactive, in_progress,
                                    &dependency_failed)) {
                (void)begin_unit(supervisor, unit, now_ms);
                update_state_masks_unit(supervisor, unit, &active_members,
                                        &failed_or_inactive, &in_progress);
            }
        }
    }

    handle_binding_loss(supervisor, now_ms);

    if (supervisor->shutdown_active) {
        // Level-parallel reverse-topological shutdown using transaction.levels[]
        // (PERF-SILT-17): stop all active services sharing the highest level.
        int32_t max_active_level = -1;
        for (uint16_t job = 0; job < supervisor->transaction.job_count; job++) {
            uint16_t unit = supervisor->transaction.units[job];
            InitUnitRuntime* runtime = &supervisor->units[unit];
            if (runtime->state == INIT_STATE_INACTIVE
                || runtime->state == INIT_STATE_FAILED) {
                continue;
            }
            if (runtime->state == INIT_STATE_BACKOFF
                || runtime->state == INIT_STATE_QUEUED
                || supervisor->manifest->units[unit].kind
                       != INIT_UNIT_SERVICE) {
                runtime->state = INIT_STATE_INACTIVE;
                runtime->result = INIT_RESULT_SUCCESS;
                runtime->process_cookie = 0;
                runtime->state_since_ms = now_ms;
                continue;
            }
            int32_t lv = (int32_t)supervisor->transaction.levels[job];
            if (lv > max_active_level) max_active_level = lv;
        }
        if (max_active_level >= 0) {
            for (int32_t job = (int32_t)supervisor->transaction.job_count - 1;
                 job >= 0; job--) {
                if ((int32_t)supervisor->transaction.levels[job]
                    != max_active_level) {
                    continue;
                }
                uint16_t unit = supervisor->transaction.units[job];
                InitUnitRuntime* runtime = &supervisor->units[unit];
                if (runtime->state == INIT_STATE_INACTIVE
                    || runtime->state == INIT_STATE_FAILED
                    || runtime->state == INIT_STATE_STOPPING) {
                    continue;
                }
                const InitUnit* definition = &supervisor->manifest->units[unit];
                runtime->state = INIT_STATE_STOPPING;
                runtime->result = INIT_RESULT_NONE;
                runtime->stop_for_failure = 0;
                runtime->state_since_ms = now_ms;
                runtime->deadline_ms = add_deadline(
                    now_ms, definition->stop_timeout_ms);
                (void)supervisor->backend.vtable->request_stop(
                    supervisor->backend.context, unit, runtime->generation,
                    runtime->process_cookie, 0);
            }
        } else {
            // Also stop any active units activated outside the original
            // transaction (e.g., OnFailure= recovery units, GAP-03).
            int pending_extra = 0;
            for (uint16_t u = 0; u < supervisor->manifest->unit_count; u++) {
                InitUnitRuntime* rt = &supervisor->units[u];
                if (rt->state == INIT_STATE_INACTIVE
                    || rt->state == INIT_STATE_FAILED) {
                    continue;
                }
                if (rt->state == INIT_STATE_BACKOFF
                    || rt->state == INIT_STATE_QUEUED
                    || supervisor->manifest->units[u].kind
                           != INIT_UNIT_SERVICE) {
                    rt->state = INIT_STATE_INACTIVE;
                    rt->result = INIT_RESULT_SUCCESS;
                    rt->process_cookie = 0;
                    rt->state_since_ms = now_ms;
                    continue;
                }
                if (rt->state != INIT_STATE_STOPPING) {
                    rt->state = INIT_STATE_STOPPING;
                    rt->result = INIT_RESULT_NONE;
                    rt->stop_for_failure = 0;
                    rt->state_since_ms = now_ms;
                    rt->deadline_ms = add_deadline(
                        now_ms,
                        supervisor->manifest->units[u].stop_timeout_ms);
                    (void)supervisor->backend.vtable->request_stop(
                        supervisor->backend.context, u, rt->generation,
                        rt->process_cookie, 0);
                }
                pending_extra = 1;
            }
            if (!pending_extra) {
                supervisor->shutdown_active = 0;
            }
        }
    }

    if (supervisor->transaction_active) {
        InitUnitRuntime* root =
            &supervisor->units[supervisor->transaction.root_unit];
        if (root->state == INIT_STATE_READY) {
            supervisor->transaction_active = 0;
            supervisor->transaction_result = INIT_STATUS_OK;
        } else if (root->state == INIT_STATE_FAILED) {
            supervisor->transaction_active = 0;
            supervisor->transaction_result = root->result
                    == INIT_RESULT_RATE_LIMIT
                ? INIT_STATUS_RATE_LIMITED : INIT_STATUS_DEPENDENCY;
        }
    }
    return supervisor->transaction_result;
}

InitStatus init_supervisor_shutdown(InitSupervisor* supervisor,
                                    uint64_t now_ms) {
    if (!supervisor) return INIT_STATUS_INVALID_ARGUMENT;
    if (supervisor->shutdown_active) return INIT_STATUS_BUSY;
    supervisor->transaction_active = 0;
    for (uint16_t index = 0; index < supervisor->manifest->unit_count; index++) {
        supervisor->units[index].desired_active = 0;
        supervisor->units[index].restart_requested = 0;
    }
    supervisor->shutdown_active = 1;
    supervisor->shutdown_cursor = (int16_t)supervisor->transaction.job_count - 1;
    return init_supervisor_step(supervisor, now_ms);
}

InitStatus init_supervisor_notify_ready(InitSupervisor* supervisor,
                                        uint16_t unit, uint32_t generation,
                                        uint64_t now_ms) {
    if (!supervisor || unit >= supervisor->manifest->unit_count) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    InitUnitRuntime* runtime = &supervisor->units[unit];
    const InitUnit* definition = &supervisor->manifest->units[unit];
    if (runtime->generation != generation) return INIT_STATUS_STALE;
    if (runtime->state != INIT_STATE_STARTING
        || definition->kind != INIT_UNIT_SERVICE
        || definition->service_type != INIT_SERVICE_NOTIFY) {
        return INIT_STATUS_BAD_STATE;
    }
    runtime->state = INIT_STATE_READY;
    runtime->result = INIT_RESULT_SUCCESS;
    runtime->state_since_ms = now_ms;
    runtime->ready_since_ms = now_ms;
    runtime->deadline_ms = definition->watchdog_ms == 0 ? 0
        : add_deadline(now_ms, definition->watchdog_ms);
    return init_supervisor_step(supervisor, now_ms);
}

InitStatus init_supervisor_notify_watchdog(InitSupervisor* supervisor,
                                           uint16_t unit, uint32_t generation,
                                           uint64_t now_ms) {
    if (!supervisor || unit >= supervisor->manifest->unit_count) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    InitUnitRuntime* runtime = &supervisor->units[unit];
    const InitUnit* definition = &supervisor->manifest->units[unit];
    if (runtime->generation != generation) return INIT_STATUS_STALE;
    if (runtime->state != INIT_STATE_READY || definition->watchdog_ms == 0) {
        return INIT_STATUS_BAD_STATE;
    }
    runtime->deadline_ms = add_deadline(now_ms, definition->watchdog_ms);
    return INIT_STATUS_OK;
}

InitStatus init_supervisor_notify_exit(InitSupervisor* supervisor,
                                       uint16_t unit, uint32_t generation,
                                       InitUnitResult result,
                                       uint64_t now_ms) {
    if (!supervisor || unit >= supervisor->manifest->unit_count
        || result == INIT_RESULT_NONE) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    InitUnitRuntime* runtime = &supervisor->units[unit];
    const InitUnit* definition = &supervisor->manifest->units[unit];
    if (runtime->generation != generation) return INIT_STATUS_STALE;
    if (runtime->state != INIT_STATE_STARTING
        && runtime->state != INIT_STATE_READY
        && runtime->state != INIT_STATE_STOPPING) {
        return INIT_STATUS_BAD_STATE;
    }

    if (runtime->state == INIT_STATE_READY && definition->stable_ready_ms != 0
        && now_ms >= runtime->ready_since_ms
        && now_ms - runtime->ready_since_ms
            >= definition->stable_ready_ms) {
        runtime->backoff_ms = definition->restart_delay_ms;
    }
    if (runtime->restart_requested && runtime->desired_active
        && !supervisor->shutdown_active) {
        runtime->restart_requested = 0;
        runtime->stop_for_failure = 0;
        runtime->process_cookie = 0;
        runtime->deadline_ms = 0;
        runtime->state = INIT_STATE_QUEUED;
        runtime->result = INIT_RESULT_NONE;
        runtime->state_since_ms = now_ms;
        return init_supervisor_step(supervisor, now_ms);
    }
    InitUnitResult terminal = runtime->stop_for_failure
        ? runtime->result
        : (runtime->state == INIT_STATE_STOPPING && !runtime->desired_active)
            ? INIT_RESULT_SUCCESS : result;
    complete_failure(supervisor, unit, terminal, now_ms);
    return init_supervisor_step(supervisor, now_ms);
}

InitStatus init_supervisor_start_unit(InitSupervisor* supervisor,
                                      uint16_t unit, uint64_t now_ms) {
    if (!supervisor || unit >= supervisor->manifest->unit_count) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    if (supervisor->shutdown_active) return INIT_STATUS_BUSY;
    const InitUnit* definition = &supervisor->manifest->units[unit];
    if (definition->kind != INIT_UNIT_SERVICE) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    InitUnitRuntime* runtime = &supervisor->units[unit];
    if (runtime->state == INIT_STATE_READY
        || runtime->state == INIT_STATE_STARTING) {
        runtime->desired_active = 1;
        return INIT_STATUS_OK;
    }
    if (runtime->state == INIT_STATE_STOPPING) {
        runtime->desired_active = 1;
        runtime->restart_requested = 1;
        return INIT_STATUS_OK;
    }
    runtime->desired_active = 1;
    runtime->restart_requested = 0;
    runtime->stop_for_failure = 0;
    runtime->start_count = 0;
    runtime->backoff_ms = 0;
    runtime->restart_at_ms = 0;
    runtime->state = INIT_STATE_QUEUED;
    runtime->result = INIT_RESULT_NONE;
    runtime->state_since_ms = now_ms;
    return init_supervisor_step(supervisor, now_ms);
}

InitStatus init_supervisor_stop_unit(InitSupervisor* supervisor,
                                     uint16_t unit, int force,
                                     uint64_t now_ms) {
    if (!supervisor || unit >= supervisor->manifest->unit_count) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    const InitUnit* definition = &supervisor->manifest->units[unit];
    if (definition->kind != INIT_UNIT_SERVICE) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    InitUnitRuntime* runtime = &supervisor->units[unit];
    runtime->desired_active = 0;
    runtime->restart_requested = 0;
    if (runtime->state == INIT_STATE_INACTIVE
        || runtime->state == INIT_STATE_FAILED) {
        return INIT_STATUS_OK;
    }
    if (runtime->state == INIT_STATE_QUEUED
        || runtime->state == INIT_STATE_BACKOFF) {
        runtime->state = INIT_STATE_INACTIVE;
        runtime->result = INIT_RESULT_SUCCESS;
        runtime->deadline_ms = 0;
        runtime->restart_at_ms = 0;
        runtime->state_since_ms = now_ms;
        return init_supervisor_step(supervisor, now_ms);
    }
    if (runtime->state == INIT_STATE_STOPPING) {
        if (force) {
            runtime->deadline_ms = add_deadline(now_ms, 1000U);
            (void)supervisor->backend.vtable->request_stop(
                supervisor->backend.context, unit, runtime->generation,
                runtime->process_cookie, 1);
        }
        return INIT_STATUS_OK;
    }
    runtime->state = INIT_STATE_STOPPING;
    runtime->result = INIT_RESULT_NONE;
    runtime->stop_for_failure = 0;
    runtime->state_since_ms = now_ms;
    runtime->deadline_ms = add_deadline(
        now_ms, force ? 1000U : definition->stop_timeout_ms);
    (void)supervisor->backend.vtable->request_stop(
        supervisor->backend.context, unit, runtime->generation,
        runtime->process_cookie, force ? 1 : 0);
    return init_supervisor_step(supervisor, now_ms);
}

InitStatus init_supervisor_restart_unit(InitSupervisor* supervisor,
                                        uint16_t unit, uint64_t now_ms) {
    if (!supervisor || unit >= supervisor->manifest->unit_count) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    if (supervisor->shutdown_active) return INIT_STATUS_BUSY;
    const InitUnit* definition = &supervisor->manifest->units[unit];
    if (definition->kind != INIT_UNIT_SERVICE) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    InitUnitRuntime* runtime = &supervisor->units[unit];
    runtime->desired_active = 1;
    runtime->start_count = 0;
    runtime->backoff_ms = 0;
    runtime->restart_at_ms = 0;
    if (runtime->state == INIT_STATE_INACTIVE
        || runtime->state == INIT_STATE_FAILED
        || runtime->state == INIT_STATE_BACKOFF
        || runtime->state == INIT_STATE_QUEUED) {
        runtime->restart_requested = 0;
        runtime->stop_for_failure = 0;
        runtime->state = INIT_STATE_QUEUED;
        runtime->result = INIT_RESULT_NONE;
        runtime->state_since_ms = now_ms;
        return init_supervisor_step(supervisor, now_ms);
    }
    runtime->restart_requested = 1;
    if (runtime->state == INIT_STATE_STOPPING) {
        return INIT_STATUS_OK;
    }
    runtime->state = INIT_STATE_STOPPING;
    runtime->result = INIT_RESULT_NONE;
    runtime->stop_for_failure = 0;
    runtime->state_since_ms = now_ms;
    runtime->deadline_ms = add_deadline(now_ms, definition->stop_timeout_ms);
    (void)supervisor->backend.vtable->request_stop(
        supervisor->backend.context, unit, runtime->generation,
        runtime->process_cookie, 0);
    return init_supervisor_step(supervisor, now_ms);
}

int init_supervisor_find_cookie(const InitSupervisor* supervisor,
                                uint64_t process_cookie) {
    if (!supervisor || process_cookie == 0) return -1;
    for (uint16_t index = 0; index < supervisor->manifest->unit_count; index++) {
        if (supervisor->units[index].process_cookie == process_cookie) {
            return (int)index;
        }
    }
    return -1;
}
