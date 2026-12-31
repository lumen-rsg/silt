#include "fsd_internal.h"

static uint32_t g_journal_crc32_table[256];
static uint8_t g_journal_crc32_ready;

static uint32_t crc32_bytes(const uint8_t* bytes, size_t length) {
    if (!g_journal_crc32_ready) {
        for (uint32_t i = 0; i < 256U; i++) {
            uint32_t c = i;
            for (uint32_t bit = 0; bit < 8U; bit++) {
                c = (c >> 1) ^ (0xEDB88320U & (0U - (c & 1U)));
            }
            g_journal_crc32_table[i] = c;
        }
        g_journal_crc32_ready = 1;
    }
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < length; i++) {
        crc = (crc >> 8) ^ g_journal_crc32_table[(crc ^ bytes[i]) & 0xFFU];
    }
    return ~crc;
}

int fsd_journal_flush(FsdState* state) {
    NevaBlockFlushV1 flush = {
        .magic = NEVA_BLOCK_FLUSH_MAGIC,
        .version = NEVA_BLOCK_ABI_VERSION,
        .size = sizeof(flush),
        .expected_volume_generation = state->volume_generation,
    };
    return sys_service_call(
        state->volume, BLOCK_VOLUME_RPC_FLUSH,
        (uint64_t)(uintptr_t)&flush, 0, 0, sizeof(flush),
        NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK ? 0 : -1;
}

static uint32_t overlay_checksum(FsdOverlay* overlay) {
    uint32_t saved = overlay->checksum;
    overlay->checksum = 0;
    uint32_t checksum = crc32_bytes((const uint8_t*)overlay, sizeof(*overlay));
    overlay->checksum = saved;
    return checksum;
}

static uint32_t journal_header_checksum(FsdJournalHeader* header) {
    uint32_t saved = header->header_checksum;
    header->header_checksum = 0;
    uint32_t checksum = crc32_bytes((const uint8_t*)header, sizeof(*header));
    header->header_checksum = saved;
    return checksum;
}

int fsd_journal_stage(FsdState* state) {
    FsdJournalHeader header = { 0 };
    state->overlay.magic = FSD_OVERLAY_MAGIC;
    state->overlay.generation++;
    state->overlay.checksum = overlay_checksum(&state->overlay);
    header.magic = FSD_JOURNAL_MAGIC;
    header.generation = state->overlay.generation;
    header.payload_checksum = state->overlay.checksum;
    header.header_checksum = journal_header_checksum(&header);
    return fsd_block_extent_flags(
               state, NEVA_BLOCK_OP_WRITE, FSD_JOURNAL_PAYLOAD_SECTOR,
               FSD_OVERLAY_SECTORS,
               (uint8_t*)&state->overlay, 0) < 0
            || fsd_journal_flush(state) < 0
            || fsd_block_write_nofua(state, FSD_JOURNAL_HEADER_SECTOR, 1,
                                     (uint8_t*)&header) < 0
            || fsd_journal_flush(state) < 0
        ? -1 : 0;
}

int fsd_journal_finish(FsdState* state) {
    FsdJournalHeader clear = { 0 };
    return fsd_block_extent_flags(
               state, NEVA_BLOCK_OP_WRITE, FSD_JOURNAL_HOME_SECTOR,
               FSD_OVERLAY_SECTORS,
               (uint8_t*)&state->overlay, 0) < 0
            || fsd_journal_flush(state) < 0
            || fsd_block_write_nofua(state, FSD_JOURNAL_HEADER_SECTOR, 1,
                                     (uint8_t*)&clear) < 0
            || fsd_journal_flush(state) < 0
        ? -1 : 0;
}

int fsd_journal_commit(FsdState* state) {
    return fsd_journal_stage(state) < 0 || fsd_journal_finish(state) < 0 ? -1 : 0;
}

int fsd_journal_load(FsdState* state) {
    FsdJournalHeader header;
    if (fsd_block_submit(state, FSD_JOURNAL_HEADER_SECTOR, 1,
                     (uint8_t*)&header) < 0
        || fsd_block_extent(
               state, NEVA_BLOCK_OP_READ, FSD_JOURNAL_HOME_SECTOR,
               FSD_OVERLAY_SECTORS,
               (uint8_t*)&state->journal_home) < 0) return -1;
    if (state->journal_home.magic == FSD_OVERLAY_MAGIC
        && state->journal_home.checksum
               == overlay_checksum(&state->journal_home)) {
        state->overlay = state->journal_home;
    }
    if (header.magic != FSD_JOURNAL_MAGIC) return 0;
    if (header.header_checksum != journal_header_checksum(&header)
        || fsd_block_extent(
               state, NEVA_BLOCK_OP_READ, FSD_JOURNAL_PAYLOAD_SECTOR,
               FSD_OVERLAY_SECTORS,
               (uint8_t*)&state->journal_payload) < 0
        || state->journal_payload.magic != FSD_OVERLAY_MAGIC
        || state->journal_payload.generation != header.generation
        || state->journal_payload.checksum != header.payload_checksum
        || state->journal_payload.checksum
               != overlay_checksum(&state->journal_payload)) {
        return -1;
    }
    state->overlay = state->journal_payload;
    if (fsd_journal_finish(state) < 0) return -1;
    neva_println("JOURNAL_RECOVERY: committed replay PASS");
    return 0;
}

int fsd_tree_transfer(void* context, int write, uint64_t sector, uint32_t count, void* bytes) {
    return fsd_block_extent_flags(context,
                                  write ? NEVA_BLOCK_OP_WRITE : NEVA_BLOCK_OP_READ,
                                  sector, count, bytes, 0);
}

int fsd_tree_flush(void* context) { return fsd_journal_flush(context); }

int fsd_tree_directory(void* context, uint32_t node) {
    FsdState* state = context;
    return node < FSD_TREE_NODE_BASE && state->nodes[node].active
        && state->nodes[node].kind == NEVA_FS_KIND_DIRECTORY;
}

void fsd_tree_publish(FsdState* state) {
    for (uint32_t i = 0; i < FSD_TREE_NODES; i++) {
        FsdTreeNode* stored = &state->tree.current.nodes[i];
        state->nodes[FSD_TREE_NODE_BASE + i] = (FsdNode){
            .name = stored->name, .name_length = stored->kind ? (uint8_t)strlen(stored->name) : 0,
            .parent = (uint8_t)stored->parent, .kind = stored->kind,
            .active = stored->kind != 0, .size = stored->length,
            .mode = stored->mode, .generation = stored->generation,
        };
    }
}


int fsd_overlay_name_equal(const char stored[32], uint8_t stored_length,
                              const uint8_t* name, uint16_t length) {
    return stored_length == length && fsd_bytes_equal(name, stored, length);
}

int fsd_overlay_lookup(FsdState* state, uint32_t parent, const uint8_t* name,
                          uint16_t length) {
    return state->overlay.parent == parent
        && ((state->overlay.primary_present
            && fsd_overlay_name_equal(state->overlay.primary,
                                  state->overlay.primary_length, name, length))
        || (state->overlay.link_present
            && fsd_overlay_name_equal(state->overlay.link,
                                  state->overlay.link_length, name, length)));
}

