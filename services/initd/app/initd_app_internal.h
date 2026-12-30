#pragma once

#include "capability_backend.h"

#include "initd/manifest.h"
#include "initd/supervisor.h"
#include "libneva.h"
#include "block_service.h"
#include "device_service.h"
#include "filesystem_service.h"
#include "named.h"
#include "tty.h"

#include <stddef.h>
#include <stdint.h>

#define INITD_CONTROL_READY        1U
#define INITD_CONTROL_WATCHDOG     2U
#define INITD_CONTROL_POWEROFF     3U
#define INITD_CONTROL_REBOOT       4U
#define INITD_CONTROL_HALT         5U
#define INITD_CONTROL_UNIT_STATUS  6U
#define INITD_CONTROL_UNIT_START   7U
#define INITD_CONTROL_UNIT_STOP    8U
#define INITD_CONTROL_UNIT_RESTART 9U
#define INITD_POWER_FLAG_FORCE     1U
#define INITD_CONTROL_INTERFACE 0x494E495444435452ULL

#define VM_FAILURE_METADATA 1U
#define VM_FAILURE_PAGE_TABLE 3U
#define VM_FAILURE_RESOURCE 5U
#define SYSTEM_RPC_VM_FAILURE_ARM 0xF100U
#define SYSTEM_RPC_VM_FAILURE_STATE 0xF101U
#define AUTH_LOGIN 1U
#define AUTH_CHANGE_PASSWORD 4U

extern InitManifest g_manifest;
extern InitSupervisor g_supervisor;
extern InitCapabilityBackend g_backend;

// backend_objects.c
int initd_unit_executable_is(const InitManifest* manifest, uint16_t unit,
                             const char* expected);
int initd_unit_name_is(const InitManifest* manifest, uint16_t unit,
                       const char* expected);
uint32_t initd_startup_handle(const char* name, uint32_t type);
uint32_t initd_create_domain(uint32_t factory, uint32_t flags,
                             uint32_t max_processes);
uint32_t initd_mint_remote_v2(uint32_t port, uint32_t object_type,
                              uint64_t interface_id, uint64_t object_id,
                              uint32_t methods, uint32_t flags);

// backend_bindings.c
int initd_provider_handle(InitCapabilityBackend* context,
                          const InitManifest* manifest,
                          const InitCapability* capability,
                          uint32_t* handle);
InitStatus initd_append_binding(uint8_t* blob, uint16_t* count,
                                uint32_t* name_cursor, uint32_t source,
                                uint32_t rights, uint8_t transfer,
                                const char* name, size_t name_length);

// verify_restart.c
uint64_t initd_now_ms(void);
void initd_poll_runtime(uint64_t current);
int initd_wait_unit_stopped(int unit, uint64_t deadline_ms);
int initd_wait_unit_restarted(int unit, uint32_t generation,
                              uint64_t deadline_ms);
int initd_terminate_and_restart(int unit);
int initd_verify_bundle_object(void);
int initd_verify_activation_restart(void);

// verify_namespaces.c
int initd_read_namespace_path(const char* path, const char* expected);
int initd_read_namespace_path_at(const char* path, uint64_t offset,
                                 const char* expected);
int initd_verify_empty_namespace_restart(void);
int initd_verify_system_ro_namespace_restart(void);
int initd_verify_account_namespace_restart(void);
int initd_verify_auth_account_consumer(void);

// verify_devices.c
int initd_verify_filesystem_restarts(void);
int initd_verify_tty_restart(void);
int initd_run_vm_failure_service(void);

// initd_log.c
#define INITD_LOG_OK   0
#define INITD_LOG_WARN 1
#define INITD_LOG_ERR  2
#define INITD_LOG_INFO 3

void initd_log_emit(int level, const char* msg);
void initd_log_kv(int level, const char* key, const char* val);
void initd_log_u64(int level, const char* prefix, uint64_t val);
void initd_log_kv_i64(int level, const char* k1, const char* v1,
                      const char* k2, int64_t v2);
void initd_log_terminal_action(uint16_t unit_num, uint64_t action,
                                 uint64_t result);
void initd_log_ok(const char* msg);
void initd_log_warn(const char* msg);
void initd_log_err(const char* msg);
void initd_log_info(const char* msg);
