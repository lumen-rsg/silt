#pragma once

#include "libneva.h"

#include "named.h"
#include "session_control.h"

#define AUTH_SESSION_AUTOLOGIN 2U
#define INITD_CONTROL_READY 1U

extern uint32_t g_foreground_group;
extern uint32_t g_tty_controller;

// spawn.c
uint32_t sessiond_startup_handle(const char* name, uint32_t type);
NevaDomainLimitsV1 sessiond_limits(uint32_t flags);
int sessiond_apply_autologin(uint32_t activation, uint32_t proof);
uint32_t sessiond_create_catalog(uint32_t factory);
uint32_t sessiond_bind_catalog(uint32_t port, uint32_t manager_domain,
                               uint32_t expected_generation);
uint32_t sessiond_mint_catalog(uint32_t port);
int64_t sessiond_spawn_shell(uint32_t factory, uint32_t executable,
                             uint32_t domain, uint32_t console,
                             uint32_t system, uint32_t root,
                             uint32_t catalog, uint32_t tty, uint32_t ready,
                             uint32_t tcpip);
int64_t sessiond_spawn_sshd_launcher(uint32_t factory, uint32_t executable,
                                     uint32_t domain, uint32_t console,
                                     uint32_t system, uint32_t root,
                                     uint32_t catalog, uint32_t tcpip,
                                     uint32_t auth);
int64_t sessiond_foreign_domain_probe(uint32_t factory, uint32_t executable,
                                      uint32_t manager_domain);

// catalog.c
uint32_t sessiond_duplicate_tty_state_event(uint32_t tty);
int sessiond_restore_tty_after_restart(uint32_t tty,
                                       uint32_t* tty_state_event);
int sessiond_serve_catalog(uint32_t binding, uint32_t catalog, uint32_t system,
                           uint32_t group, uint32_t job_control, uint32_t tty,
                           const NevaProcessInfoV1* info,
                           const NevaProcessGroupInfoV1* group_info);

// recovery.c
int sessiond_recover_live_session(uint32_t job_control, uint32_t manager_domain,
                                  uint32_t system, uint32_t tty);
void sessiond_run_sshd_service(void);
