#include "initd_app_internal.h"

static uint32_t create_user_factory(uint32_t factory) {
    NevaUserFactoryCreateV1 create = {
        .magic = NEVA_USER_FACTORY_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(create),
        .max_domains = 1,
        .max_ports = 1,
        .domain_ceiling = {
            .magic = NEVA_DOMAIN_LIMITS_MAGIC,
            .version = NEVA_SERVICE_ABI_VERSION,
            .size = sizeof(NevaDomainLimitsV1),
            .max_processes = 512,
            .max_handles = NEVA_DOMAIN_MAX_HANDLES,
            .max_reserved_pages = VM_DOMAIN_LIMIT_RESERVED_PAGES,
            .max_committed_private_pages = VM_DOMAIN_LIMIT_COMMITTED_PRIVATE_PAGES,
            .max_resident_pages = VM_DOMAIN_LIMIT_RESIDENT_PAGES,
            .max_shared_mapped_pages = VM_DOMAIN_LIMIT_SHARED_MAPPED_PAGES,
            .max_pinned_pages = 128,
        },
    };
    int64_t result = sys_factory_derive_user(factory, &create);
    return result > 0 && result <= UINT32_MAX ? (uint32_t)result : 0;
}

int initd_provider_handle(InitCapabilityBackend* context,
                          const InitManifest* manifest,
                          const InitCapability* capability,
                          uint32_t* handle) {
    const char* provider = init_manifest_string(manifest, capability->provider);
    if (!provider || !handle) return -1;
    if (init_manifest_string_equals(
            manifest, capability->provider, "bootstrap.console")) {
        *handle = context->console;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "bootstrap.bundle")) {
        *handle = context->bundle;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "bootstrap.credential")) {
        *handle = context->credential;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "bootstrap.system")) {
        *handle = context->system;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "initd.power")) {
        *handle = context->power_remote;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "devmgr.net0")) {
        *handle = context->logical_net;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "devmgr.blk0")) {
        *handle = context->logical_block[0];
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "devmgr.blk1")) {
        *handle = context->logical_block[1];
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "devmgr.blk2")) {
        *handle = context->logical_block[2];
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "devmgr.blk3")) {
        *handle = context->logical_block[3];
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "devmgr.disp0")) {
        *handle = context->logical_display;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "devmgr.gpu0")) {
        *handle = context->logical_gpu;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "devmgr.audio0")) {
        *handle = context->logical_audio;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "devmgr.input0")) {
        *handle = context->logical_input[0];
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "devmgr.input1")) {
        *handle = context->logical_input[1];
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "devmgr.input2")) {
        *handle = context->logical_input[2];
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "devmgr.input3")) {
        *handle = context->logical_input[3];
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "session.factory")) {
        if (!context->user_factory[capability->unit]) {
            context->user_factory[capability->unit] = create_user_factory(
                context->factory);
        }
        *handle = context->user_factory[capability->unit];
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "session.autologin")) {
        if (!context->session_autologin) {
            for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
                if (!initd_unit_executable_is(manifest, unit, "authd")) continue;
                context->session_autologin = initd_mint_remote_v2(
                    context->activation_port[unit],
                    NEVA_OBJECT_TYPE_REMOTE_OBJECT, NEVA_AUTH_INTERFACE_ID,
                    NEVA_SESSION_AUTOLOGIN_OBJECT_ID, 1U, 0);
                break;
            }
        }
        *handle = context->session_autologin;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "auth.autologin")) {
        *handle = context->auth_autologin_remote;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "auth.switch")) {
        *handle = context->auth_switch_remote;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "auth.service")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (initd_unit_executable_is(manifest, unit, "authd")) {
                *handle = context->activation_remote[unit];
                break;
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "tty.service")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (initd_unit_executable_is(manifest, unit, "ttyd")) {
                *handle = context->activation_remote[unit];
                break;
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "tcpip.sshd")) {
        *handle = context->tcpip_sshd_remote;
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "tcpip.service")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (initd_unit_executable_is(manifest, unit, "tcpipd")) {
                *handle = context->activation_remote[unit];
                break;
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "fsd.fat32")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (initd_unit_name_is(manifest, unit, "fat32fs.service")) {
                *handle = context->activation_remote[unit];
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "fsd.ext4")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (initd_unit_name_is(manifest, unit, "ext4fs.service")) {
                *handle = context->activation_remote[unit];
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "fsd.nevfs")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (initd_unit_name_is(manifest, unit, "nevfsfs.service")) {
                *handle = context->activation_remote[unit];
            }
        }
    } else if (init_manifest_string_equals(
                   manifest, capability->provider, "vfsd.namespace")) {
        *handle = NEVA_INVALID_HANDLE;
        for (uint16_t unit = 0; unit < manifest->unit_count; unit++) {
            if (initd_unit_name_is(manifest, unit, "vfsd.service")) {
                *handle = context->activation_remote[unit];
            }
        }
    } else {
        return -1;
    }
    return *handle == NEVA_INVALID_HANDLE ? -1 : 0;
}

InitStatus initd_append_binding(uint8_t* blob, uint16_t* count,
                                uint32_t* name_cursor, uint32_t source,
                                uint32_t rights, uint8_t transfer,
                                const char* name, size_t name_length) {
    if (*count >= NEVA_SPAWN_MAX_HANDLES || name_length == 0
        || name_length > NEVA_BOOTSTRAP_NAME_MAX
        || *name_cursor > NEVA_SPAWN_SPEC_MAX_BYTES - name_length) {
        return INIT_STATUS_BOUNDS;
    }
    NevaSpawnSpecV1* spec = (NevaSpawnSpecV1*)blob;
    NevaSpawnHandleV1 entry = {
        .source_handle = source,
        .requested_rights = rights,
        .transfer = transfer,
        .name_length = (uint16_t)name_length,
        .name_offset = *name_cursor,
    };
    memcpy(blob + *name_cursor, name, name_length);
    memcpy(blob + spec->bindings_offset + (size_t)(*count) * sizeof(entry),
           &entry, sizeof(entry));
    (*count)++;
    *name_cursor += (uint32_t)name_length;
    return INIT_STATUS_OK;
}
