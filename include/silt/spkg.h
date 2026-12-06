#ifndef SILT_SPKG_H
#define SILT_SPKG_H

#include <stdint.h>

#define SPKG_MAGIC "SPKG0001"
#define SPKG_MAGIC_LEN 8U
#define SPKG_VERSION_1 1U

#define SPKG_COMP_NONE 0U
#define SPKG_COMP_ZLIB 1U

#define PKGD_SOCK_PATH "/var/lib/pkg/pkgd.sock"
#define PKGD_PROTO_MAGIC 0x504B4744U /* "PKGD" */

enum {
    PKGD_CMD_INSTALL_LOCAL = 1U,
    PKGD_CMD_UPGRADE_LOCAL = 2U,
    PKGD_CMD_REMOVE = 3U,
    PKGD_CMD_LIST = 4U,
    PKGD_CMD_INFO = 5U,
    PKGD_CMD_SEARCH = 6U,
    PKGD_CMD_PROVIDES = 7U,
    PKGD_CMD_VERIFY = 8U,
    PKGD_CMD_HISTORY = 9U,
    PKGD_CMD_HISTORY_UNDO = 10U,
    PKGD_CMD_UPDATE = 11U,
    PKGD_CMD_INSTALL_REMOTE = 12U,
    PKGD_CMD_UPGRADE_REMOTE = 13U,
    PKGD_CMD_REPO_LIST = 14U,
    PKGD_CMD_REPO_ADD = 15U,
    PKGD_CMD_REPO_REMOVE = 16U,
    PKGD_CMD_AUTOREMOVE = 17U,
    PKGD_CMD_HISTORY_INFO = 18U,
    PKGD_CMD_CLEAN = 19U,
    PKGD_CMD_CHECK_UPDATE = 20U,
};

#define PKGD_REQ_FLAG_DRY_RUN  (1U << 0)
#define PKGD_REQ_FLAG_JSON     (1U << 1)
#define PKGD_REQ_FLAG_PREVIEW  (1U << 2)
#define PKGD_REQ_FLAG_ALL      (1U << 3)

#define PKGD_RESP_FLAG_NOOP     (1U << 0)
#define PKGD_RESP_FLAG_PROGRESS (1U << 1)

typedef struct __attribute__((packed)) {
    uint8_t magic[SPKG_MAGIC_LEN];
    uint16_t version;
    uint16_t comp_type;
    uint32_t manifest_size;
    uint64_t payload_comp_size;
    uint64_t payload_raw_size;
    uint8_t payload_sha256[32];
    uint8_t signature[64];
} SpkgHeaderV1;

_Static_assert(sizeof(SpkgHeaderV1) == 128U, "SpkgHeaderV1 must be 128 bytes");

typedef struct __attribute__((packed)) {
    uint32_t path_len;
    uint32_t mode;
    uint64_t data_len;
} SpkgFileRecHeader;

_Static_assert(sizeof(SpkgFileRecHeader) == 16U, "SpkgFileRecHeader must be 16 bytes");

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t cmd;
    uint32_t flags;
    uint32_t payload_len;
} PkgdReqHeader;

_Static_assert(sizeof(PkgdReqHeader) == 16U, "PkgdReqHeader must be 16 bytes");

typedef struct __attribute__((packed)) {
    uint32_t magic;
    int32_t status;
    uint32_t flags;
    uint32_t payload_len;
} PkgdRespHeader;

_Static_assert(sizeof(PkgdRespHeader) == 16U, "PkgdRespHeader must be 16 bytes");

#endif /* SILT_SPKG_H */
