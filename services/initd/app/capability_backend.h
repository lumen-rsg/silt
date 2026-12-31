#pragma once

#include "initd/supervisor.h"

#include <stdint.h>

typedef struct {
    uint32_t factory;
    uint32_t bundle;
    uint32_t console;
    uint32_t system;
    uint32_t credential;
    uint32_t devmgr;
    uint32_t init_domain;
    uint32_t process[INITD_MAX_UNITS];
    uint32_t process_pid[INITD_MAX_UNITS];
    uint32_t domain[INITD_MAX_UNITS];
    uint32_t exit_event[INITD_MAX_UNITS];
    uint8_t fs_flushed[INITD_MAX_UNITS];
    uint32_t control_port;
    uint32_t control_event;
    uint32_t control_remote;
    uint32_t control_binding;
    uint32_t power_remote;
    uint32_t admin_remote;
    uint8_t power_action;
    uint8_t power_force;
    uint8_t shutting_down;
    uint32_t catalog_port[3];
    uint32_t catalog_remote[3];
    uint32_t activation_port[INITD_MAX_UNITS];
    uint32_t activation_remote[INITD_MAX_UNITS];
    uint32_t auth_autologin_remote;
    uint32_t auth_switch_remote;
    uint32_t tcpip_sshd_remote;
    uint32_t user_factory[INITD_MAX_UNITS];
    uint32_t session_autologin;
    uint32_t job_control[INITD_MAX_UNITS];
    uint32_t boot_ready;
    uint32_t unit_namespace[INITD_MAX_UNITS];
    uint32_t logical_net;
    uint32_t logical_block[4];
    uint32_t logical_block_count;
    uint32_t logical_display;
    uint32_t logical_gpu;
    uint32_t logical_audio;
    uint32_t logical_input[4];
    uint32_t logical_input_count;
    uint32_t rescue_process;
    uint32_t rescue_domain;
    uint32_t virtual_cookie;
    int16_t authd_unit;
    int16_t ttyd_unit;
    int16_t tcpipd_unit;
    int16_t vfsd_unit;
    int16_t fsd_fat32_unit;
    int16_t fsd_ext4_unit;
    int16_t fsd_nevfs_unit;
    uint16_t cap_start[INITD_MAX_UNITS];
    uint16_t cap_count[INITD_MAX_UNITS];
    uint8_t cap_contiguous;
} InitCapabilityBackend;

InitStatus initd_capability_backend_init(InitCapabilityBackend* context,
                                         const InitManifest* manifest);
InitBackend initd_capability_backend(InitCapabilityBackend* context);
void initd_capability_wait_until(InitCapabilityBackend* context,
                                 InitSupervisor* supervisor,
                                 uint64_t max_deadline_ms,
                                 uint64_t fallback_ms);
void initd_capability_wait_runtime(InitCapabilityBackend* context,
                                   InitSupervisor* supervisor,
                                   uint64_t fallback_ms);
void initd_capability_poll_controls_timeout(InitCapabilityBackend* context,
                                            InitSupervisor* supervisor,
                                            uint64_t now_ms,
                                            uint64_t timeout_ms);
void initd_capability_poll_controls(InitCapabilityBackend* context,
                                    InitSupervisor* supervisor,
                                    uint64_t now_ms);
void initd_capability_poll_processes(InitCapabilityBackend* context,
                                     InitSupervisor* supervisor,
                                     uint64_t now_ms);
void initd_capability_execute_power_action(InitCapabilityBackend* context,
                                           InitSupervisor* supervisor);
