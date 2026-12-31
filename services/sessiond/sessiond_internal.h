#pragma once

#include "libneva.h"

#include "byte_stream.h"
#include "named.h"
#include "session_control.h"

#define AUTH_SESSION_AUTOLOGIN 2U
#define INITD_CONTROL_READY 1U
#define NEVA_TTY_EVENT_LIFECYCLE 1U

#ifndef SILT_SESSIOND_SELFTEST
#if NEVA_SILT_MINIMAL
#define SILT_SESSIOND_SELFTEST 0
#else
#define SILT_SESSIOND_SELFTEST 1
#endif
#endif

extern uint32_t g_foreground_group;
extern uint32_t g_foreground_group_gen;
extern uint32_t g_tty_controller;
extern int g_sessiond_selftest;
extern volatile uint32_t g_sessiond_sigterm;

// spawn.c
uint32_t sessiond_startup_handle(const char* name, uint32_t type);
NevaDomainLimitsV1 sessiond_limits(uint32_t flags);
int sessiond_apply_autologin(uint32_t activation, uint32_t proof);
uint32_t sessiond_create_catalog(uint32_t factory);
uint32_t sessiond_bind_catalog(uint32_t port, uint32_t manager_domain,
                               uint32_t expected_generation,
                               uint32_t receive_event);
uint32_t sessiond_mint_catalog(uint32_t port);
int64_t sessiond_spawn_shell(uint32_t factory, uint32_t executable,
                             uint32_t domain, uint32_t console,
                             uint32_t system, uint32_t root,
                             uint32_t catalog, uint32_t tty, uint32_t ready,
                             uint32_t tcpip, uint32_t auth,
                             uint32_t gpu, uint32_t audio, const char* argv0);
int64_t sessiond_spawn_sshd_launcher(uint32_t factory, uint32_t executable,
                                     uint32_t domain, uint32_t console,
                                     uint32_t system, uint32_t root,
                                     uint32_t catalog, uint32_t tcpip,
                                     uint32_t auth);
int64_t sessiond_foreign_domain_probe(uint32_t factory, uint32_t executable,
                                      uint32_t manager_domain);

// catalog.c
typedef struct {
    uint32_t process;
    uint32_t exit_event;
    uint32_t stop_event;
    uint32_t reload_event;
    uint32_t wake_event;
    uint32_t done_event;
    uint32_t system;
    uint32_t started;
    volatile uint32_t tty_peer_stream;
    volatile uint32_t tty_event;
    volatile uint32_t tty_needs_restore;
    volatile uint32_t stopping;
    volatile uint32_t exited;
    volatile uint32_t done;
    volatile int32_t exit_status;
} SessionExitWatcher;

void sessiond_install_sigterm_handler(uint32_t wake_event);
void sessiond_audit_log(uint32_t system, int warn, const char* event,
                        uint32_t pid, uint32_t uid, const char* status);

int sessiond_watcher_init(SessionExitWatcher* watcher, uint32_t system);
int sessiond_watcher_start(SessionExitWatcher* watcher, uint32_t process,
                           uint32_t exit_event, uint32_t tty_peer_stream,
                           uint32_t tty_event, uint8_t* stack,
                           size_t stack_size);
void sessiond_watcher_set_tty_lifecycle(SessionExitWatcher* watcher,
                                        uint32_t tty_peer_stream,
                                        uint32_t tty_event);
void sessiond_watcher_stop(SessionExitWatcher* watcher);

int sessiond_open_tty_lifecycle(uint32_t tty, uint32_t* peer_stream,
                                uint32_t* tty_event);
int sessiond_restore_tty_after_restart(uint32_t tty, uint32_t* peer_stream,
                                       uint32_t* tty_event);
NevaStatus sessiond_set_tty_foreground(uint32_t tty, uint32_t group,
                                       uint32_t group_gen, uint64_t session_id);
int sessiond_serve_catalog(uint32_t binding, uint32_t catalog, uint32_t system,
                           uint32_t group, uint32_t job_control, uint32_t tty,
                           const NevaProcessInfoV1* info,
                           const NevaProcessGroupInfoV1* group_info,
                           uint64_t deadline);

// recovery.c
int sessiond_recover_live_session(uint32_t job_control, uint32_t manager_domain,
                                  uint32_t system, uint32_t tty);
void sessiond_run_sshd_service(void);
