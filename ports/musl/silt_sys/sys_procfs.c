#include "silt_sys_internal.h"

#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/sysinfo.h>
#include <sys/times.h>
#include <unistd.h>

#define PROC_BUF_INIT_CAP USER_PAGE_SIZE
#define PROC_LIST_CAP     256U

typedef struct {
    char* data;
    size_t len;
    size_t cap;
} ProcStrBuf;

typedef struct {
    uint64_t ino;
    uint8_t type;
    uint8_t name_len;
    char name[62];
} ProcDirEntry;

static uint32_t proc_system_handle(void) {
    static uint32_t g_sys = 0;
    if (g_sys) return g_sys;
    NevaStartupHandleV1 rec;
    if (neva_startup_find("system", &rec) == NEVA_STATUS_OK && rec.handle) {
        g_sys = rec.handle;
    }
    return g_sys;
}

static void sb_free(ProcStrBuf* sb) {
    if (sb && sb->data && sb->cap) {
        (void)sys_munmap(sb->data, sb->cap);
    }
    if (sb) *sb = (ProcStrBuf){ 0 };
}

static int sb_reserve(ProcStrBuf* sb, size_t extra) {
    if (sb->len + extra + 1U <= sb->cap) return 0;
    size_t next = sb->cap ? sb->cap : PROC_BUF_INIT_CAP;
    while (next < sb->len + extra + 1U) {
        if (next > (1U << 20)) return -ENOMEM;
        next *= 2U;
    }
    int64_t mapped = sys_mmap_raw(
        NULL, next, VM_PROT_READ | VM_PROT_WRITE,
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_DONTFORK,
        NEVA_INVALID_HANDLE, 0);
    if (mapped < (int64_t)USER_MMAP_BASE) return -ENOMEM;
    char* p = (char*)(uintptr_t)mapped;
    if (sb->data && sb->len > 0) {
        size_t copy_len = sb->len + 1U <= next ? sb->len + 1U : sb->len;
        memcpy(p, sb->data, copy_len);
    } else {
        p[0] = '\0';
    }
    if (sb->data && sb->cap) (void)sys_munmap(sb->data, sb->cap);
    sb->data = p;
    sb->cap = next;
    return 0;
}

static int sb_append_mem(ProcStrBuf* sb, const void* src, size_t n) {
    if (n == 0) return 0;
    if (sb_reserve(sb, n) < 0) return -ENOMEM;
    memcpy(sb->data + sb->len, src, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return 0;
}

static int sb_append_str(ProcStrBuf* sb, const char* s) {
    return sb_append_mem(sb, s, strlen(s));
}

static int sb_append_char(ProcStrBuf* sb, char c) {
    return sb_append_mem(sb, &c, 1U);
}

static int sb_append_u64(ProcStrBuf* sb, uint64_t v) {
    char rev[24];
    size_t r = 0;
    do {
        rev[r++] = (char)('0' + (v % 10ULL));
        v /= 10ULL;
    } while (v != 0);
    if (sb_reserve(sb, r) < 0) return -ENOMEM;
    for (size_t i = 0; i < r; i++) sb->data[sb->len++] = rev[r - i - 1U];
    sb->data[sb->len] = '\0';
    return 0;
}

static int sb_append_u64_width(ProcStrBuf* sb, uint64_t v, size_t width) {
    char rev[24];
    size_t r = 0;
    do {
        rev[r++] = (char)('0' + (v % 10ULL));
        v /= 10ULL;
    } while (v != 0);
    while (r < width) {
        if (sb_append_char(sb, ' ') < 0) return -ENOMEM;
        width--;
    }
    if (sb_reserve(sb, r) < 0) return -ENOMEM;
    for (size_t i = 0; i < r; i++) sb->data[sb->len++] = rev[r - i - 1U];
    sb->data[sb->len] = '\0';
    return 0;
}

static int sb_append_pad2(ProcStrBuf* sb, uint64_t v) {
    char tmp[2] = { (char)('0' + (v / 10ULL) % 10ULL), (char)('0' + (v % 10ULL)) };
    return sb_append_mem(sb, tmp, 2U);
}

static int parse_u32(const char* s, size_t len, uint32_t* out) {
    if (len == 0 || len > 10) return -1;
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10ULL + (uint64_t)(s[i] - '0');
        if (v > UINT32_MAX) return -1;
    }
    if (v == 0) return -1;
    *out = (uint32_t)v;
    return 0;
}

static int fetch_cpu_stats(NevaCpuStatsV1* stats) {
    memset(stats, 0, sizeof(*stats));
    uint32_t sys_h = proc_system_handle();
    if (!sys_h) return -ENOSYS;
    int64_t rc = (int64_t)sys_rpc(
        sys_h, SYSTEM_RPC_CPU_STATS, (uint64_t)(uintptr_t)stats, sizeof(*stats));
    return rc == NEVA_STATUS_OK ? 0 : -EIO;
}

static int fetch_mem_info(uint64_t info[4]) {
    memset(info, 0, sizeof(uint64_t) * 4U);
    uint32_t sys_h = proc_system_handle();
    if (!sys_h) return -ENOSYS;
    return (int64_t)sys_rpc(
               sys_h, SYSTEM_RPC_MEM_INFO, (uint64_t)(uintptr_t)info,
               sizeof(uint64_t) * 4U) == 4
        ? 0 : -EIO;
}

#define PROC_CACHE_TTL_NS 80000000ULL

static SiltSysLock g_proc_cache_lock;
static NevaProcInfoExV1 g_proc_cache[PROC_LIST_CAP];
static size_t g_proc_cache_count;
static uint64_t g_proc_cache_ns;
static uint64_t g_proc_cache_pid;

void silt_sys_procfs_reset_locks_in_child(void) {
    silt_sys_lock_reset(&g_proc_cache_lock);
}

static int fetch_proc_list(NevaProcInfoExV1** out_entries, size_t* out_count) {
    *out_entries = NULL;
    *out_count = 0;
    uint32_t sys_h = proc_system_handle();
    if (!sys_h) return -ENOSYS;

    uint64_t now = silt_sys_now_ns();
    uint64_t cur_pid = (uint64_t)sys_getpid();
    silt_sys_lock(&g_proc_cache_lock);
    if (g_proc_cache_pid == cur_pid
        && g_proc_cache_count > 0
        && now >= g_proc_cache_ns
        && (now - g_proc_cache_ns) < PROC_CACHE_TTL_NS) {
        size_t n = g_proc_cache_count;
        NevaProcInfoExV1* copy = (NevaProcInfoExV1*)malloc(
            n * sizeof(NevaProcInfoExV1));
        if (copy) {
            memcpy(copy, g_proc_cache, n * sizeof(NevaProcInfoExV1));
            silt_sys_unlock(&g_proc_cache_lock);
            *out_entries = copy;
            *out_count = n;
            return 0;
        }
    }
    silt_sys_unlock(&g_proc_cache_lock);

    NevaProcInfoExV1* buf = (NevaProcInfoExV1*)calloc(
        PROC_LIST_CAP, sizeof(NevaProcInfoExV1));
    if (!buf) return -ENOMEM;
    int64_t cnt = (int64_t)sys_rpc(
        sys_h, SYSTEM_RPC_PROC_LIST_EX, (uint64_t)(uintptr_t)buf,
        PROC_LIST_CAP * sizeof(NevaProcInfoExV1));
    if (cnt < 0) {
        free(buf);
        return -EIO;
    }
    size_t n = (size_t)cnt;
    if (n > PROC_LIST_CAP) n = PROC_LIST_CAP;

    silt_sys_lock(&g_proc_cache_lock);
    if (n > 0) memcpy(g_proc_cache, buf, n * sizeof(NevaProcInfoExV1));
    g_proc_cache_count = n;
    g_proc_cache_ns = silt_sys_now_ns();
    g_proc_cache_pid = cur_pid;
    silt_sys_unlock(&g_proc_cache_lock);

    *out_entries = buf;
    *out_count = n;
    return 0;
}

static int build_stat_text(ProcStrBuf* sb) {
    NevaCpuStatsV1 st;
    if (fetch_cpu_stats(&st) < 0) {
        st.cpu_count = 1;
        st.procs_total = 1;
        st.procs_running = 1;
    }
    uint64_t total_busy = st.total_busy_ns / 10000000ULL;
    uint64_t total_idle = st.total_idle_ns / 10000000ULL;
    uint64_t total_user = (total_busy * 3ULL) / 4ULL;
    uint64_t total_sys = total_busy - total_user;

    if (sb_append_str(sb, "cpu  ") < 0
        || sb_append_u64(sb, total_user) < 0
        || sb_append_str(sb, " 0 ") < 0
        || sb_append_u64(sb, total_sys) < 0
        || sb_append_char(sb, ' ') < 0
        || sb_append_u64(sb, total_idle) < 0
        || sb_append_str(sb, " 0 0 0 0 0 0\n") < 0) {
        return -ENOMEM;
    }
    uint32_t cpus = st.cpu_count ? st.cpu_count : 1U;
    if (cpus > 8U) cpus = 8U;
    for (uint32_t c = 0; c < cpus; c++) {
        uint64_t cb = st.per_cpu_busy_ns[c] / 10000000ULL;
        uint64_t ci = st.per_cpu_idle_ns[c] / 10000000ULL;
        uint64_t cu = (cb * 3ULL) / 4ULL;
        uint64_t cs = cb - cu;
        if (sb_append_str(sb, "cpu") < 0
            || sb_append_u64(sb, c) < 0
            || sb_append_char(sb, ' ') < 0
            || sb_append_u64(sb, cu) < 0
            || sb_append_str(sb, " 0 ") < 0
            || sb_append_u64(sb, cs) < 0
            || sb_append_char(sb, ' ') < 0
            || sb_append_u64(sb, ci) < 0
            || sb_append_str(sb, " 0 0 0 0 0 0\n") < 0) {
            return -ENOMEM;
        }
    }

    struct timespec rt = { 0 };
    (void)silt_sys_clock_gettime(CLOCK_REALTIME, &rt);
    uint64_t up_ms = 0;
    uint32_t sys_h = proc_system_handle();
    if (sys_h) up_ms = sys_rpc(sys_h, SYSTEM_RPC_UPTIME, 0, 0);
    uint64_t btime = (uint64_t)rt.tv_sec > (up_ms / 1000ULL)
        ? (uint64_t)rt.tv_sec - (up_ms / 1000ULL) : 1796601600ULL;

    if (sb_append_str(sb, "intr 0\nctxt ") < 0
        || sb_append_u64(sb, st.context_switches) < 0
        || sb_append_str(sb, "\nbtime ") < 0
        || sb_append_u64(sb, btime) < 0
        || sb_append_str(sb, "\nprocesses ") < 0
        || sb_append_u64(sb, st.total_forks) < 0
        || sb_append_str(sb, "\nprocs_running ") < 0
        || sb_append_u64(sb, st.procs_running ? st.procs_running : 1U) < 0
        || sb_append_str(sb, "\nprocs_blocked ") < 0
        || sb_append_u64(sb, st.procs_blocked) < 0
        || sb_append_str(sb, "\nsoftirq 0\n") < 0) {
        return -ENOMEM;
    }
    return 0;
}

static int build_meminfo_text(ProcStrBuf* sb) {
    uint64_t info[4] = { 0 };
    (void)fetch_mem_info(info);
    uint64_t total_kb = info[3] * 4ULL;
    uint64_t free_kb = info[2] * 4ULL;
    uint64_t used_kb = total_kb >= free_kb ? (total_kb - free_kb) : 0;
    uint64_t slab_kb = (info[1] + 1023ULL) / 1024ULL;
    if (total_kb == 0) {
        total_kb = 1024ULL * 1024ULL;
        free_kb = 512ULL * 1024ULL;
        used_kb = 512ULL * 1024ULL;
    }

    struct {
        const char* key;
        uint64_t kb;
    } rows[] = {
        { "MemTotal:       ", total_kb },
        { "MemFree:        ", free_kb },
        { "MemAvailable:   ", free_kb },
        { "Buffers:        ", 0 },
        { "Cached:         ", 0 },
        { "SwapCached:     ", 0 },
        { "Active:         ", used_kb },
        { "Inactive:       ", 0 },
        { "Active(anon):   ", used_kb },
        { "Inactive(anon): ", 0 },
        { "Active(file):   ", 0 },
        { "Inactive(file): ", 0 },
        { "Unevictable:    ", 0 },
        { "Mlocked:        ", 0 },
        { "SwapTotal:      ", 0 },
        { "SwapFree:       ", 0 },
        { "Dirty:          ", 0 },
        { "Writeback:      ", 0 },
        { "AnonPages:      ", used_kb },
        { "Mapped:         ", 0 },
        { "Shmem:          ", 0 },
        { "KReclaimable:   ", 0 },
        { "Slab:           ", slab_kb },
        { "SReclaimable:   ", 0 },
        { "SUnreclaim:     ", slab_kb },
        { "KernelStack:    ", 512 },
        { "PageTables:     ", 1024 },
        { "CommitLimit:    ", total_kb },
        { "Committed_AS:   ", used_kb },
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        if (sb_append_str(sb, rows[i].key) < 0
            || sb_append_u64_width(sb, rows[i].kb, 8U) < 0
            || sb_append_str(sb, " kB\n") < 0) {
            return -ENOMEM;
        }
    }
    return 0;
}

static int build_uptime_text(ProcStrBuf* sb) {
    NevaCpuStatsV1 st;
    (void)fetch_cpu_stats(&st);
    uint64_t up_ms = 0;
    uint32_t sys_h = proc_system_handle();
    if (sys_h) up_ms = sys_rpc(sys_h, SYSTEM_RPC_UPTIME, 0, 0);
    uint64_t idle_cs = st.total_idle_ns / 10000000ULL;
    if (sb_append_u64(sb, up_ms / 1000ULL) < 0
        || sb_append_char(sb, '.') < 0
        || sb_append_pad2(sb, (up_ms % 1000ULL) / 10ULL) < 0
        || sb_append_char(sb, ' ') < 0
        || sb_append_u64(sb, idle_cs / 100ULL) < 0
        || sb_append_char(sb, '.') < 0
        || sb_append_pad2(sb, idle_cs % 100ULL) < 0
        || sb_append_char(sb, '\n') < 0) {
        return -ENOMEM;
    }
    return 0;
}

static int build_loadavg_text(ProcStrBuf* sb) {
    NevaCpuStatsV1 st;
    (void)fetch_cpu_stats(&st);
    uint32_t run = st.procs_running ? st.procs_running : 1U;
    uint32_t tot = st.procs_total ? st.procs_total : 1U;
    uint32_t load_cs = (run > 1U ? (run - 1U) * 100U : 12U);
    if (load_cs > 9900U) load_cs = 9900U;
    for (int i = 0; i < 3; i++) {
        uint32_t v = i == 0 ? load_cs : (i == 1 ? (load_cs * 3U) / 4U : load_cs / 2U);
        if (sb_append_u64(sb, v / 100U) < 0
            || sb_append_char(sb, '.') < 0
            || sb_append_pad2(sb, v % 100U) < 0
            || sb_append_char(sb, ' ') < 0) {
            return -ENOMEM;
        }
    }
    if (sb_append_u64(sb, run) < 0
        || sb_append_char(sb, '/') < 0
        || sb_append_u64(sb, tot) < 0
        || sb_append_str(sb, " 999\n") < 0) {
        return -ENOMEM;
    }
    return 0;
}

static int build_cpuinfo_text(ProcStrBuf* sb) {
    NevaCpuStatsV1 st;
    (void)fetch_cpu_stats(&st);
    uint32_t cpus = st.cpu_count ? st.cpu_count : 1U;
    if (cpus > 8U) cpus = 8U;
    for (uint32_t c = 0; c < cpus; c++) {
        if (sb_append_str(sb, "processor\t: ") < 0
            || sb_append_u64(sb, c) < 0
            || sb_append_str(sb,
                             "\nBogoMIPS\t: 125.00\n"
                             "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 cpuid\n"
                             "CPU implementer\t: 0x41\n"
                             "CPU architecture: 8\n"
                             "CPU variant\t: 0x0\n"
                             "CPU part\t: 0xd08\n"
                             "CPU revision\t: 3\n\n") < 0) {
            return -ENOMEM;
        }
    }
    return 0;
}

static char neva_state_to_linux(uint32_t state) {
    switch (state) {
        case 0: // THREAD_READY
        case 1: // THREAD_RUNNING
            return 'R';
        case 2: // THREAD_BLOCKED
            return 'S';
        case 3: // THREAD_STOPPED
            return 'T';
        default: // DYING / ZOMBIE / REAPABLE
            return 'Z';
    }
}

static int find_proc_entry_ex(uint32_t pid, int sum_group_cpu,
                              NevaProcInfoExV1* out_entry,
                              uint32_t* out_threads) {
    NevaProcInfoExV1* list = NULL;
    size_t count = 0;
    int rc = fetch_proc_list(&list, &count);
    if (rc < 0) return rc;
    int found = 0;
    uint32_t threads = 0;
    uint64_t group_cpu_ns = 0;
    uint32_t target_tgid = pid;
    for (size_t i = 0; i < count; i++) {
        if (list[i].pid == pid) {
            *out_entry = list[i];
            target_tgid = list[i].tgid ? list[i].tgid : pid;
            found = 1;
            break;
        }
    }
    if (found) {
        for (size_t i = 0; i < count; i++) {
            uint32_t tgid = list[i].tgid ? list[i].tgid : list[i].pid;
            if (tgid == target_tgid) {
                threads++;
                group_cpu_ns += list[i].cpu_time_ns;
            }
        }
        if (sum_group_cpu) out_entry->cpu_time_ns = group_cpu_ns;
    }
    free(list);
    if (!found) return -ENOENT;
    if (out_threads) *out_threads = threads ? threads : 1U;
    return 0;
}

static int find_proc_entry(uint32_t pid, NevaProcInfoExV1* out_entry,
                           uint32_t* out_threads) {
    return find_proc_entry_ex(pid, 0, out_entry, out_threads);
}

static int build_pid_file_text(uint32_t pid, int sum_group_cpu,
                               const char* leaf, ProcStrBuf* sb) {
    NevaProcInfoExV1 e = { 0 };
    uint32_t num_threads = 1U;
    int rc = find_proc_entry_ex(pid, sum_group_cpu, &e, &num_threads);
    if (rc < 0) return rc;

    const char* comm = e.comm[0] ? e.comm : "neva";
    uint64_t ticks = e.cpu_time_ns / 10000000ULL;
    uint64_t utime = (ticks * 3ULL) / 4ULL;
    uint64_t stime = ticks - utime;
    uint64_t start_ticks = e.start_time_ns / 10000000ULL;
    uint64_t rss_pages = e.rss_pages;
    if (pid == (uint32_t)sys_getpid() && rss_pages == 0) {
        rss_pages = (uint64_t)silt_sys_mem_estimated_pages();
    }
    uint64_t vsize_pages = e.vsize_pages >= rss_pages
        ? e.vsize_pages : rss_pages + 1024ULL;
    uint64_t vsize_bytes = vsize_pages * USER_PAGE_SIZE;
    char lstate = neva_state_to_linux(e.state);

    if (strcmp(leaf, "comm") == 0) {
        if (sb_append_str(sb, comm) < 0 || sb_append_char(sb, '\n') < 0) {
            return -ENOMEM;
        }
        return 0;
    }
    if (strcmp(leaf, "cmdline") == 0) {
        if (sb_append_mem(sb, comm, strlen(comm) + 1U) < 0) return -ENOMEM;
        return 0;
    }
    if (strcmp(leaf, "statm") == 0) {
        uint64_t shared_pages = rss_pages / 4ULL;
        uint64_t text_pages = rss_pages > 128ULL ? 128ULL : rss_pages;
        uint64_t data = vsize_pages > shared_pages
            ? vsize_pages - shared_pages : vsize_pages;
        if (sb_append_u64(sb, vsize_pages) < 0
            || sb_append_char(sb, ' ') < 0
            || sb_append_u64(sb, rss_pages) < 0
            || sb_append_char(sb, ' ') < 0
            || sb_append_u64(sb, shared_pages) < 0
            || sb_append_char(sb, ' ') < 0
            || sb_append_u64(sb, text_pages) < 0
            || sb_append_str(sb, " 0 ") < 0
            || sb_append_u64(sb, data) < 0
            || sb_append_str(sb, " 0\n") < 0) {
            return -ENOMEM;
        }
        return 0;
    }
    if (strcmp(leaf, "stat") == 0) {
        uint32_t tgid = e.tgid ? e.tgid : e.pid;
        if (sb_append_u64(sb, e.pid) < 0
            || sb_append_str(sb, " (") < 0
            || sb_append_str(sb, comm) < 0
            || sb_append_str(sb, ") ") < 0
            || sb_append_char(sb, lstate) < 0
            || sb_append_char(sb, ' ') < 0
            || sb_append_u64(sb, e.parent_pid) < 0
            || sb_append_char(sb, ' ') < 0
            || sb_append_u64(sb, tgid) < 0
            || sb_append_char(sb, ' ') < 0
            || sb_append_u64(sb, tgid) < 0
            || sb_append_str(sb, " 0 -1 4194304 0 0 0 0 ") < 0
            || sb_append_u64(sb, utime) < 0
            || sb_append_char(sb, ' ') < 0
            || sb_append_u64(sb, stime) < 0
            || sb_append_str(sb, " 0 0 20 0 ") < 0
            || sb_append_u64(sb, num_threads) < 0
            || sb_append_str(sb, " 0 ") < 0
            || sb_append_u64(sb, start_ticks) < 0
            || sb_append_char(sb, ' ') < 0
            || sb_append_u64(sb, vsize_bytes) < 0
            || sb_append_char(sb, ' ') < 0
            || sb_append_u64(sb, rss_pages) < 0
            || sb_append_str(sb,
                             " 18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n") < 0) {
            return -ENOMEM;
        }
        return 0;
    }
    if (strcmp(leaf, "status") == 0) {
        uint32_t tgid = e.tgid ? e.tgid : e.pid;
        uint64_t rss_kb = rss_pages * 4ULL;
        uint64_t vsize_kb = vsize_pages * 4ULL;
        const char* st_word = lstate == 'R' ? " (running)"
            : lstate == 'T' ? " (stopped)"
            : lstate == 'Z' ? " (zombie)" : " (sleeping)";
        if (sb_append_str(sb, "Name:\t") < 0
            || sb_append_str(sb, comm) < 0
            || sb_append_str(sb, "\nUmask:\t0022\nState:\t") < 0
            || sb_append_char(sb, lstate) < 0
            || sb_append_str(sb, st_word) < 0
            || sb_append_str(sb, "\nTgid:\t") < 0
            || sb_append_u64(sb, tgid) < 0
            || sb_append_str(sb, "\nNgid:\t0\nPid:\t") < 0
            || sb_append_u64(sb, e.pid) < 0
            || sb_append_str(sb, "\nPPid:\t") < 0
            || sb_append_u64(sb, e.parent_pid) < 0
            || sb_append_str(sb, "\nTracerPid:\t0\nUid:\t") < 0
            || sb_append_u64(sb, e.uid) < 0 || sb_append_char(sb, '\t') < 0
            || sb_append_u64(sb, e.uid) < 0 || sb_append_char(sb, '\t') < 0
            || sb_append_u64(sb, e.uid) < 0 || sb_append_char(sb, '\t') < 0
            || sb_append_u64(sb, e.uid) < 0
            || sb_append_str(sb, "\nGid:\t") < 0
            || sb_append_u64(sb, e.gid) < 0 || sb_append_char(sb, '\t') < 0
            || sb_append_u64(sb, e.gid) < 0 || sb_append_char(sb, '\t') < 0
            || sb_append_u64(sb, e.gid) < 0 || sb_append_char(sb, '\t') < 0
            || sb_append_u64(sb, e.gid) < 0
            || sb_append_str(sb, "\nFDSize:\t128\nGroups:\t\nVmPeak:\t") < 0
            || sb_append_u64(sb, vsize_kb) < 0
            || sb_append_str(sb, " kB\nVmSize:\t") < 0
            || sb_append_u64(sb, vsize_kb) < 0
            || sb_append_str(sb, " kB\nVmLck:\t0 kB\nVmPin:\t0 kB\nVmHWM:\t") < 0
            || sb_append_u64(sb, rss_kb) < 0
            || sb_append_str(sb, " kB\nVmRSS:\t") < 0
            || sb_append_u64(sb, rss_kb) < 0
            || sb_append_str(sb, " kB\nRssAnon:\t") < 0
            || sb_append_u64(sb, rss_kb) < 0
            || sb_append_str(sb, " kB\nRssFile:\t0 kB\nRssShmem:\t0 kB\nVmData:\t") < 0
            || sb_append_u64(sb, vsize_kb) < 0
            || sb_append_str(sb, " kB\nVmStk:\t132 kB\nVmExe:\t128 kB\nVmLib:\t2048 kB\nVmPTE:\t32 kB\nVmSwap:\t0 kB\nThreads:\t") < 0
            || sb_append_u64(sb, num_threads) < 0
            || sb_append_str(sb,
                             "\nSigPnd:\t0000000000000000\n"
                             "SigBlk:\t0000000000000000\n"
                             "SigIgn:\t0000000000000000\n"
                             "SigCgt:\t0000000000000000\n"
                             "voluntary_ctxt_switches:\t0\n"
                             "nonvoluntary_ctxt_switches:\t0\n") < 0) {
            return -ENOMEM;
        }
        return 0;
    }
    if (strcmp(leaf, "io") == 0) {
        if (sb_append_str(sb,
                          "rchar: 0\nwchar: 0\nsyscr: 0\nsyscw: 0\n"
                          "read_bytes: 0\nwrite_bytes: 0\ncancelled_write_bytes: 0\n") < 0) {
            return -ENOMEM;
        }
        return 0;
    }
    return -ENOENT;
}

typedef enum {
    PROC_NODE_NONE = 0,
    PROC_NODE_DIR,
    PROC_NODE_FILE,
    PROC_NODE_SYMLINK,
} ProcNodeKind;

typedef struct {
    ProcNodeKind kind;
    uint32_t pid;
    uint32_t tid;
    const char* leaf;
    char norm_dir[NEVA_FS_PATH_MAX + 1U];
} ProcTarget;

static int parse_proc_target(const char* norm, ProcTarget* out) {
    memset(out, 0, sizeof(*out));
    if (strcmp(norm, "/etc/mtab") == 0) {
        out->kind = PROC_NODE_FILE;
        out->leaf = "mounts";
        return 0;
    }
    if (strcmp(norm, "/proc") == 0) {
        out->kind = PROC_NODE_DIR;
        out->leaf = "root";
        strcpy(out->norm_dir, "/proc");
        return 0;
    }
    if (strncmp(norm, "/proc/", 6U) != 0) return -ENOENT;
    const char* rel = norm + 6U;

    // Top-level directories / files under /proc
    if (strcmp(rel, "net") == 0) {
        out->kind = PROC_NODE_DIR;
        out->leaf = "net";
        strcpy(out->norm_dir, norm);
        return 0;
    }
    if (strcmp(rel, "net/dev") == 0) {
        out->kind = PROC_NODE_FILE;
        out->leaf = "net/dev";
        return 0;
    }
    if (strcmp(rel, "sys") == 0 || strcmp(rel, "sys/kernel") == 0) {
        out->kind = PROC_NODE_DIR;
        out->leaf = strcmp(rel, "sys") == 0 ? "sys" : "sys/kernel";
        strcpy(out->norm_dir, norm);
        return 0;
    }
    if (strcmp(rel, "stat") == 0 || strcmp(rel, "meminfo") == 0
        || strcmp(rel, "uptime") == 0 || strcmp(rel, "loadavg") == 0
        || strcmp(rel, "cpuinfo") == 0 || strcmp(rel, "mounts") == 0
        || strcmp(rel, "filesystems") == 0
        || strcmp(rel, "diskstats") == 0 || strcmp(rel, "version") == 0
        || strcmp(rel, "sys/kernel/pid_max") == 0
        || strcmp(rel, "sys/kernel/threads-max") == 0
        || strcmp(rel, "sys/kernel/ostype") == 0) {
        out->kind = PROC_NODE_FILE;
        out->leaf = rel;
        return 0;
    }

    // Parse "self..." or "<pid>..."
    const char* slash = strchr(rel, '/');
    size_t seg_len = slash ? (size_t)(slash - rel) : strlen(rel);
    uint32_t pid = 0;
    int is_self = (seg_len == 4U && memcmp(rel, "self", 4U) == 0);
    if (is_self) {
        pid = (uint32_t)sys_getpid();
    } else if (parse_u32(rel, seg_len, &pid) < 0) {
        return -ENOENT;
    }

    if (!slash) {
        out->kind = is_self ? PROC_NODE_SYMLINK : PROC_NODE_DIR;
        out->pid = pid;
        out->leaf = is_self ? "self" : "pid";
        strcpy(out->norm_dir, norm);
        return 0;
    }

    const char* sub = slash + 1;
    if (strcmp(sub, "exe") == 0) {
        out->kind = PROC_NODE_SYMLINK;
        out->pid = pid;
        out->leaf = "exe";
        return 0;
    }
    if (strcmp(sub, "mounts") == 0) {
        out->kind = PROC_NODE_FILE;
        out->leaf = "mounts";
        return 0;
    }
    if (strcmp(sub, "mountinfo") == 0) {
        out->kind = PROC_NODE_FILE;
        out->leaf = "mountinfo";
        return 0;
    }
    if (strcmp(sub, "stat") == 0 || strcmp(sub, "status") == 0
        || strcmp(sub, "statm") == 0 || strcmp(sub, "comm") == 0
        || strcmp(sub, "cmdline") == 0 || strcmp(sub, "io") == 0) {
        out->kind = PROC_NODE_FILE;
        out->pid = pid;
        out->leaf = sub;
        return 0;
    }
    if (strcmp(sub, "fd") == 0) {
        out->kind = PROC_NODE_DIR;
        out->pid = pid;
        out->leaf = "fd";
        strcpy(out->norm_dir, norm);
        return 0;
    }
    if (strncmp(sub, "fd/", 3U) == 0 && sub[3] != '\0') {
        uint32_t fd_num = 0;
        if (parse_u32(sub + 3U, strlen(sub + 3U), &fd_num) < 0) return -ENOENT;
        out->kind = PROC_NODE_SYMLINK;
        out->pid = pid;
        out->tid = fd_num;
        out->leaf = "fd_item";
        return 0;
    }
    if (strcmp(sub, "task") == 0) {
        out->kind = PROC_NODE_DIR;
        out->pid = pid;
        out->leaf = "task";
        strcpy(out->norm_dir, norm);
        return 0;
    }
    if (strncmp(sub, "task/", 5U) == 0) {
        const char* tsub = sub + 5U;
        const char* tslash = strchr(tsub, '/');
        size_t tid_len = tslash ? (size_t)(tslash - tsub) : strlen(tsub);
        uint32_t tid = 0;
        if (parse_u32(tsub, tid_len, &tid) < 0) return -ENOENT;
        if (!tslash) {
            out->kind = PROC_NODE_DIR;
            out->pid = pid;
            out->tid = tid;
            out->leaf = "tid";
            strcpy(out->norm_dir, norm);
            return 0;
        }
        const char* tleaf = tslash + 1;
        if (strcmp(tleaf, "stat") == 0 || strcmp(tleaf, "status") == 0
            || strcmp(tleaf, "statm") == 0 || strcmp(tleaf, "comm") == 0
            || strcmp(tleaf, "cmdline") == 0 || strcmp(tleaf, "io") == 0) {
            out->kind = PROC_NODE_FILE;
            out->pid = tid;
            out->tid = tid;
            out->leaf = tleaf;
            return 0;
        }
    }
    return -ENOENT;
}

static int generate_proc_file(const ProcTarget* pt, ProcStrBuf* sb) {
    if (pt->pid != 0) {
        return build_pid_file_text(pt->pid, pt->tid == 0, pt->leaf, sb);
    }
    if (strcmp(pt->leaf, "stat") == 0) return build_stat_text(sb);
    if (strcmp(pt->leaf, "meminfo") == 0) return build_meminfo_text(sb);
    if (strcmp(pt->leaf, "uptime") == 0) return build_uptime_text(sb);
    if (strcmp(pt->leaf, "loadavg") == 0) return build_loadavg_text(sb);
    if (strcmp(pt->leaf, "cpuinfo") == 0) return build_cpuinfo_text(sb);
    if (strcmp(pt->leaf, "filesystems") == 0) {
        return sb_append_str(
            sb,
            "nodev\tproc\n"
            "nodev\tdevtmpfs\n"
            "nodev\ttmpfs\n"
            "\tnevfs\n");
    }
    if (strcmp(pt->leaf, "mounts") == 0) {
        return sb_append_str(
            sb,
            "/dev/vda / nevfs rw,relatime 0 0\n"
            "proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n");
    }
    if (strcmp(pt->leaf, "mountinfo") == 0) {
        return sb_append_str(
            sb,
            "1 1 254:0 / / rw,relatime - nevfs /dev/vda rw\n"
            "2 1 0:4 / /proc rw,nosuid,nodev,noexec,relatime - proc proc rw\n");
    }
    if (strcmp(pt->leaf, "diskstats") == 0) {
        return sb_append_str(
            sb, " 254       0 vda 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    }
    if (strcmp(pt->leaf, "net/dev") == 0) {
        return sb_append_str(
            sb,
            "Inter-|   Receive                                                |  Transmit\n"
            " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n"
            "    lo:       0       0    0    0    0     0          0         0        0       0    0    0    0     0       0          0\n"
            "  eth0:       0       0    0    0    0     0          0         0        0       0    0    0    0     0       0          0\n");
    }
    if (strcmp(pt->leaf, "version") == 0) {
        return sb_append_str(
            sb,
            "Linux version 6.12.0-silt (neva@silt) (aarch64-linux-musl-clang) #1 SMP PREEMPT\n");
    }
    if (strcmp(pt->leaf, "sys/kernel/pid_max") == 0) {
        return sb_append_str(sb, "32768\n");
    }
    if (strcmp(pt->leaf, "sys/kernel/threads-max") == 0) {
        return sb_append_str(sb, "1024\n");
    }
    if (strcmp(pt->leaf, "sys/kernel/ostype") == 0) {
        return sb_append_str(sb, "Linux\n");
    }
    return -ENOENT;
}

static int dir_add(ProcStrBuf* sb, uint64_t ino, uint8_t type, const char* name) {
    ProcDirEntry e = { 0 };
    e.ino = ino;
    e.type = type;
    size_t len = strlen(name);
    if (len >= sizeof(e.name)) len = sizeof(e.name) - 1U;
    e.name_len = (uint8_t)len;
    memcpy(e.name, name, len);
    return sb_append_mem(sb, &e, sizeof(e));
}

static int dir_add_u32(ProcStrBuf* sb, uint64_t ino, uint8_t type, uint32_t v) {
    char buf[16];
    char rev[16];
    size_t r = 0;
    do {
        rev[r++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v != 0);
    for (size_t i = 0; i < r; i++) buf[i] = rev[r - i - 1U];
    buf[r] = '\0';
    return dir_add(sb, ino, type, buf);
}

static int generate_proc_dir(const ProcTarget* pt, ProcStrBuf* sb) {
    if (dir_add(sb, 1, DT_DIR, ".") < 0 || dir_add(sb, 1, DT_DIR, "..") < 0) {
        return -ENOMEM;
    }
    if (strcmp(pt->leaf, "root") == 0) {
        static const struct {
            const char* name;
            uint8_t type;
        } fixed[] = {
            { "cpuinfo", DT_REG },
            { "diskstats", DT_REG },
            { "filesystems", DT_REG },
            { "loadavg", DT_REG },
            { "meminfo", DT_REG },
            { "mounts", DT_REG },
            { "net", DT_DIR },
            { "self", DT_LNK },
            { "stat", DT_REG },
            { "sys", DT_DIR },
            { "uptime", DT_REG },
            { "version", DT_REG },
        };
        for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) {
            if (dir_add(sb, 100U + i, fixed[i].type, fixed[i].name) < 0) {
                return -ENOMEM;
            }
        }
        NevaProcInfoExV1* list = NULL;
        size_t count = 0;
        if (fetch_proc_list(&list, &count) == 0) {
            for (size_t i = 0; i < count; i++) {
                uint32_t tgid = list[i].tgid ? list[i].tgid : list[i].pid;
                if (tgid != list[i].pid) continue;
                if (dir_add_u32(sb, 10000ULL + list[i].pid, DT_DIR,
                                list[i].pid) < 0) {
                    free(list);
                    return -ENOMEM;
                }
            }
            free(list);
        }
        return 0;
    }
    if (strcmp(pt->leaf, "net") == 0) {
        return dir_add(sb, 200, DT_REG, "dev");
    }
    if (strcmp(pt->leaf, "sys") == 0) {
        return dir_add(sb, 201, DT_DIR, "kernel");
    }
    if (strcmp(pt->leaf, "sys/kernel") == 0) {
        if (dir_add(sb, 202, DT_REG, "pid_max") < 0
            || dir_add(sb, 203, DT_REG, "threads-max") < 0
            || dir_add(sb, 204, DT_REG, "ostype") < 0) {
            return -ENOMEM;
        }
        return 0;
    }
    if (strcmp(pt->leaf, "pid") == 0 || strcmp(pt->leaf, "self") == 0) {
        NevaProcInfoExV1 entry = { 0 };
        int rc = find_proc_entry(pt->pid, &entry, NULL);
        if (rc < 0) return rc;
        static const struct {
            const char* name;
            uint8_t type;
        } items[] = {
            { "cmdline", DT_REG },
            { "comm", DT_REG },
            { "exe", DT_LNK },
            { "fd", DT_DIR },
            { "io", DT_REG },
            { "mountinfo", DT_REG },
            { "mounts", DT_REG },
            { "stat", DT_REG },
            { "statm", DT_REG },
            { "status", DT_REG },
            { "task", DT_DIR },
        };
        for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
            if (dir_add(sb, 100000ULL + pt->pid * 32ULL + i,
                        items[i].type, items[i].name) < 0) {
                return -ENOMEM;
            }
        }
        return 0;
    }
    if (strcmp(pt->leaf, "tid") == 0) {
        NevaProcInfoExV1 entry = { 0 };
        int rc = find_proc_entry(pt->tid, &entry, NULL);
        if (rc < 0) return rc;
        static const char* items[] = {
            "cmdline", "comm", "io", "stat", "statm", "status",
        };
        for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
            if (dir_add(sb, 200000ULL + pt->tid * 16ULL + i,
                        DT_REG, items[i]) < 0) {
                return -ENOMEM;
            }
        }
        return 0;
    }
    if (strcmp(pt->leaf, "task") == 0) {
        NevaProcInfoExV1* list = NULL;
        size_t count = 0;
        int rc = fetch_proc_list(&list, &count);
        if (rc < 0) return rc;
        int found = 0;
        for (size_t i = 0; i < count; i++) {
            uint32_t tgid = list[i].tgid ? list[i].tgid : list[i].pid;
            if (tgid != pt->pid && list[i].pid != pt->pid) continue;
            found = 1;
            if (dir_add_u32(sb, 300000ULL + list[i].pid, DT_DIR,
                            list[i].pid) < 0) {
                free(list);
                return -ENOMEM;
            }
        }
        free(list);
        return found ? 0 : -ENOENT;
    }
    if (strcmp(pt->leaf, "fd") == 0) {
        if (pt->pid == (uint32_t)sys_getpid()) {
            for (int fd = 0; fd < SILT_SYS_FD_MAX; fd++) {
                if (silt_sys_fd_desc_index(fd) < 0) continue;
                if (dir_add_u32(sb, 400000ULL + (uint64_t)fd, DT_LNK,
                                (uint32_t)fd) < 0) {
                    return -ENOMEM;
                }
            }
            return 0;
        }
        NevaProcInfoExV1 entry = { 0 };
        int rc = find_proc_entry(pt->pid, &entry, NULL);
        if (rc < 0) return rc;
        return 0;
    }
    return -ENOTDIR;
}

int silt_sys_proc_is_path(const char* norm) {
    return strcmp(norm, "/proc") == 0 || strncmp(norm, "/proc/", 6U) == 0
        || strcmp(norm, "/etc/mtab") == 0;
}

long silt_sys_proc_open(const char* norm, int flags) {
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return -EEXIST;
    int acc = flags & O_ACCMODE;
    if ((flags & O_TRUNC) != 0) return -EACCES;

    ProcTarget pt;
    int rc = parse_proc_target(norm, &pt);
    if (rc < 0) return rc;

    if (pt.kind == PROC_NODE_SYMLINK && strcmp(pt.leaf, "fd_item") == 0) {
        if ((flags & O_DIRECTORY) != 0) return -ENOTDIR;
        if (pt.pid != (uint32_t)sys_getpid() || pt.tid >= SILT_SYS_FD_MAX) {
            return -ENOENT;
        }
        int src_idx = -1;
        SiltSysDesc* src = silt_sys_fd_acquire((int)pt.tid, &src_idx, NULL);
        if (!src) return -ENOENT;
        SiltSysKind src_kind = src->kind;
        uint32_t src_handle = src->handle;
        uint32_t src_rights = src->rights;
        uint64_t src_aux = src->aux_value;
        uint16_t src_seals = src->shm_seals;
        char src_path[NEVA_FS_PATH_MAX + 1U];
        strcpy(src_path, src->path);

        if (src_kind == SILT_SYS_SHM && src_handle != 0) {
            if (acc != O_RDONLY && (src_rights & HANDLE_RIGHT_WRITE) == 0) {
                silt_sys_fd_release(src_idx);
                return -EACCES;
            }
            uint32_t new_rights = (acc == O_RDONLY)
                ? (src_rights & ~(uint32_t)HANDLE_RIGHT_WRITE) : src_rights;
            uint32_t dup_h = sys_handle_dup(src_handle, new_rights);
            silt_sys_fd_release(src_idx);
            if (!dup_h) return -ENOMEM;
            int status_flags = flags & (O_ACCMODE | O_APPEND | O_NONBLOCK);
            int d = silt_sys_desc_alloc(
                SILT_SYS_SHM, dup_h, new_rights, status_flags, src_path);
            if (d < 0) {
                (void)sys_handle_close(dup_h);
                return d;
            }
            g_silt_sys_descs[d].aux_value = src_aux;
            g_silt_sys_descs[d].shm_seals = src_seals;
            int fd = silt_sys_fd_alloc_from(
                d, 0, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
            if (fd < 0) {
                silt_sys_desc_release(d);
                return fd;
            }
            silt_sys_fd_sync_cloexec(d);
            return fd;
        }
        silt_sys_fd_release(src_idx);
        if (src_kind == SILT_SYS_FILE && src_path[0] != '\0') {
            return silt_sys_openat(AT_FDCWD, src_path, flags, 0);
        }
        return -ENOENT;
    }

    if (acc != O_RDONLY) return -EACCES;

    int is_dir = (pt.kind == PROC_NODE_DIR)
        || (pt.kind == PROC_NODE_SYMLINK && strcmp(pt.leaf, "self") == 0);
    if ((flags & O_DIRECTORY) != 0 && !is_dir) return -ENOTDIR;

    ProcStrBuf sb = { 0 };
    if (is_dir) {
        rc = generate_proc_dir(&pt, &sb);
    } else if (pt.kind == PROC_NODE_SYMLINK && strcmp(pt.leaf, "exe") == 0) {
        sb_free(&sb);
        return -EACCES;
    } else {
        rc = generate_proc_file(&pt, &sb);
    }
    if (rc < 0) {
        sb_free(&sb);
        return rc;
    }

    int fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
    int status_flags = flags & (O_ACCMODE | O_APPEND | O_NONBLOCK);
    int d = silt_sys_desc_alloc(
        is_dir ? SILT_SYS_PROC_DIR : SILT_SYS_PROC_FILE,
        0, HANDLE_RIGHT_READ, status_flags,
        is_dir ? pt.norm_dir : norm);
    if (d < 0) {
        sb_free(&sb);
        return d;
    }
    g_silt_sys_descs[d].proc_buf = sb.data;
    g_silt_sys_descs[d].proc_len = sb.len;
    g_silt_sys_descs[d].proc_cap = sb.cap;
    int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
    if (fd < 0) {
        silt_sys_desc_release(d);
        return fd;
    }
    return fd;
}

long silt_sys_proc_stat(const char* norm, struct stat* st, int flags) {
    ProcTarget pt;
    int rc = parse_proc_target(norm, &pt);
    if (rc < 0) return rc;

    memset(st, 0, sizeof(*st));
    st->st_nlink = 1;
    st->st_blksize = 4096;

    if (pt.kind == PROC_NODE_SYMLINK && (flags & AT_SYMLINK_NOFOLLOW) != 0) {
        st->st_ino = 500000ULL + pt.pid;
        st->st_mode = S_IFLNK | 0777;
        return 0;
    }

    if (pt.kind == PROC_NODE_DIR
        || (pt.kind == PROC_NODE_SYMLINK && strcmp(pt.leaf, "self") == 0)) {
        if (pt.pid != 0) {
            NevaProcInfoExV1 e = { 0 };
            rc = find_proc_entry(pt.tid ? pt.tid : pt.pid, &e, NULL);
            if (rc < 0) return rc;
            st->st_uid = (uid_t)e.uid;
            st->st_gid = (gid_t)e.gid;
        }
        st->st_ino = 10000ULL + pt.pid;
        st->st_mode = S_IFDIR | 0555;
        st->st_nlink = 2;
        return 0;
    }

    if (pt.kind == PROC_NODE_SYMLINK) {
        NevaProcInfoExV1 e = { 0 };
        rc = find_proc_entry(pt.pid, &e, NULL);
        if (rc < 0) return rc;
        st->st_ino = 600000ULL + pt.pid;
        st->st_mode = S_IFREG | 0755;
        st->st_uid = (uid_t)e.uid;
        st->st_gid = (gid_t)e.gid;
        return 0;
    }

    ProcStrBuf sb = { 0 };
    rc = generate_proc_file(&pt, &sb);
    size_t len = sb.len;
    sb_free(&sb);
    if (rc < 0) return rc;

    st->st_ino = 20000ULL + pt.pid;
    st->st_mode = S_IFREG | 0444;
    st->st_size = (off_t)len;
    return 0;
}

long silt_sys_proc_fstat(SiltSysDesc* d, struct stat* st) {
    memset(st, 0, sizeof(*st));
    st->st_nlink = 1;
    st->st_blksize = 4096;
    st->st_ino = (ino_t)(uintptr_t)d->proc_buf;
    if (d->kind == SILT_SYS_PROC_DIR) {
        st->st_mode = S_IFDIR | 0555;
        st->st_nlink = 2;
    } else {
        st->st_mode = S_IFREG | 0444;
        st->st_size = (off_t)d->proc_len;
    }
    return 0;
}

long silt_sys_proc_access(const char* norm, int mode) {
    struct stat st;
    long rc = silt_sys_proc_stat(norm, &st, 0);
    if (rc < 0) return rc;
    if (mode & W_OK) return -EACCES;
    if ((mode & X_OK) && S_ISREG(st.st_mode) && (st.st_mode & 0111) == 0) {
        return -EACCES;
    }
    return 0;
}

long silt_sys_proc_readlink(const char* norm, char* buf, size_t bufsiz) {
    ProcTarget pt;
    int rc = parse_proc_target(norm, &pt);
    if (rc < 0) return rc;
    if (pt.kind != PROC_NODE_SYMLINK) return -EINVAL;

    char target[NEVA_FS_PATH_MAX + 1U];
    if (strcmp(pt.leaf, "self") == 0) {
        char rev[16];
        size_t r = 0;
        uint64_t v = pt.pid;
        do {
            rev[r++] = (char)('0' + (v % 10ULL));
            v /= 10ULL;
        } while (v != 0ULL);
        for (size_t i = 0; i < r; i++) target[i] = rev[r - 1U - i];
        target[r] = '\0';
    } else if (strcmp(pt.leaf, "exe") == 0) {
        const char* self_exe = (pt.pid == (uint32_t)sys_getpid())
            ? silt_sys_get_self_exe() : NULL;
        if (self_exe && self_exe[0] == '/') {
            size_t len = strnlen(self_exe, sizeof(target) - 1U);
            memcpy(target, self_exe, len);
            target[len] = '\0';
        } else {
            NevaProcInfoExV1 e = { 0 };
            rc = find_proc_entry(pt.pid, &e, NULL);
            if (rc < 0) return rc;
            const char* comm = e.comm[0] ? e.comm : "neva";
            memcpy(target, "/bin/", 5U);
            size_t clen = strnlen(comm, sizeof(target) - 6U);
            memcpy(target + 5U, comm, clen);
            target[5U + clen] = '\0';
        }
    } else {
        return -EINVAL;
    }

    size_t len = strlen(target);
    size_t out = len > bufsiz ? bufsiz : len;
    if (out > 0) memcpy(buf, target, out);
    return (long)out;
}

long silt_sys_proc_read(SiltSysDesc* d, void* buf, size_t count, off_t* off_ov) {
    if (!buf && count > 0) return -EFAULT;
    if (count == 0) return 0;
    uint64_t off = off_ov ? (uint64_t)*off_ov : d->offset;
    if (!d->proc_buf || off >= d->proc_len) return 0;
    size_t n = d->proc_len - (size_t)off;
    if (n > count) n = count;
    memcpy(buf, d->proc_buf + off, n);
    if (!off_ov) d->offset = off + n;
    return (long)n;
}

long silt_sys_proc_getdents(SiltSysDesc* d, void* dirp, unsigned int count) {
    if (!dirp && count > 0) return -EFAULT;
    if (d->kind != SILT_SYS_PROC_DIR) return -ENOTDIR;
    if (!d->proc_buf) return 0;

    size_t total_entries = d->proc_len / sizeof(ProcDirEntry);
    const ProcDirEntry* entries = (const ProcDirEntry*)d->proc_buf;
    size_t idx = (size_t)d->offset;
    unsigned int written = 0;
    while (idx < total_entries) {
        const ProcDirEntry* e = &entries[idx];
        size_t hdr_size = offsetof(struct dirent, d_name);
        size_t rec_len = (hdr_size + e->name_len + 1U + 7U) & ~7U;
        if (written + rec_len > count) {
            if (written == 0) return -EINVAL;
            break;
        }
        struct dirent* out = (struct dirent*)((uint8_t*)dirp + written);
        memset(out, 0, rec_len);
        out->d_ino = e->ino;
        out->d_off = (off_t)(idx + 1U);
        out->d_reclen = (unsigned short)rec_len;
        out->d_type = e->type;
        memcpy(out->d_name, e->name, e->name_len);
        out->d_name[e->name_len] = '\0';
        written += (unsigned int)rec_len;
        idx++;
    }
    d->offset = (uint64_t)idx;
    return (long)written;
}

void silt_sys_proc_close(SiltSysDesc* d) {
    if (d && d->proc_buf) {
        if (d->proc_cap) (void)sys_munmap(d->proc_buf, d->proc_cap);
        d->proc_buf = NULL;
        d->proc_len = 0;
        d->proc_cap = 0;
    }
}

int silt_sys_proc_set_comm(const char* name, size_t len) {
    if (!name || len == 0) return 0;
    if (len > 15U) len = 15U;
    uint32_t sys_h = proc_system_handle();
    if (!sys_h) return 0;
    (void)sys_rpc(sys_h, SYSTEM_RPC_SET_COMM, (uint64_t)(uintptr_t)name, len);
    return 0;
}

long silt_sys_sysinfo(struct sysinfo* info) {
    if (!info) return -EFAULT;
    memset(info, 0, sizeof(*info));

    uint64_t mem[4] = { 0 };
    (void)fetch_mem_info(mem);
    NevaCpuStatsV1 st;
    (void)fetch_cpu_stats(&st);

    uint64_t up_ms = 0;
    uint32_t sys_h = proc_system_handle();
    if (sys_h) up_ms = sys_rpc(sys_h, SYSTEM_RPC_UPTIME, 0, 0);

    info->uptime = (unsigned long)(up_ms / 1000ULL);
    unsigned long load = st.procs_running > 1U ? (st.procs_running - 1U) : 0;
    info->loads[0] = (load << SI_LOAD_SHIFT) + (1U << 13);
    info->loads[1] = info->loads[0];
    info->loads[2] = info->loads[0];
    info->mem_unit = USER_PAGE_SIZE;
    info->totalram = mem[3] ? (unsigned long)mem[3] : (256UL * 1024UL);
    info->freeram = mem[2] ? (unsigned long)mem[2] : (128UL * 1024UL);
    info->procs = (unsigned short)(st.procs_total ? st.procs_total : 1U);
    return 0;
}

long silt_sys_sched_getaffinity(pid_t pid, size_t cpusetsize, unsigned char* mask) {
    (void)pid;
    if (!mask) return -EFAULT;
    if (cpusetsize == 0) return -EINVAL;

    NevaCpuStatsV1 st;
    (void)fetch_cpu_stats(&st);
    uint32_t cpus = st.cpu_count ? st.cpu_count : 1U;
    if (cpus > 8U) cpus = 8U;

    memset(mask, 0, cpusetsize);
    for (uint32_t c = 0; c < cpus && (c / 8U) < cpusetsize; c++) {
        mask[c / 8U] |= (unsigned char)(1U << (c % 8U));
    }
    return (long)(cpusetsize < sizeof(unsigned long) ? cpusetsize : sizeof(unsigned long));
}

long silt_sys_getrusage(int who, struct rusage* ru) {
    (void)who;
    if (!ru) return -EFAULT;
    NevaProcInfoExV1 e = { 0 };
    int have = find_proc_entry((uint32_t)sys_getpid(), &e, NULL) == 0;
    uint64_t us = have ? (e.cpu_time_ns / 1000ULL) : 0ULL;
    uint64_t user_us = (us * 3ULL) / 4ULL;
    uint64_t sys_us = us - user_us;
    if (sizeof(time_t) > sizeof(long)) {
        long* kru = (long*)ru;
        memset(kru, 0, 18U * sizeof(long));
        if (have) {
            kru[0] = (long)(user_us / 1000000ULL);
            kru[1] = (long)(user_us % 1000000ULL);
            kru[2] = (long)(sys_us / 1000000ULL);
            kru[3] = (long)(sys_us % 1000000ULL);
            kru[4] = (long)(e.rss_pages * 4ULL);
        }
        return 0;
    }
    memset(ru, 0, sizeof(*ru));
    if (have) {
        ru->ru_utime.tv_sec = (time_t)(user_us / 1000000ULL);
        ru->ru_utime.tv_usec = (suseconds_t)(user_us % 1000000ULL);
        ru->ru_stime.tv_sec = (time_t)(sys_us / 1000000ULL);
        ru->ru_stime.tv_usec = (suseconds_t)(sys_us % 1000000ULL);
        ru->ru_maxrss = (long)(e.rss_pages * 4ULL);
    }
    return 0;
}

long silt_sys_times(struct tms* buf) {
    if (buf) {
        memset(buf, 0, sizeof(*buf));
        NevaProcInfoExV1 e = { 0 };
        if (find_proc_entry((uint32_t)sys_getpid(), &e, NULL) == 0) {
            uint64_t ticks = e.cpu_time_ns / 10000000ULL;
            buf->tms_utime = (clock_t)((ticks * 3ULL) / 4ULL);
            buf->tms_stime = (clock_t)(ticks - (uint64_t)buf->tms_utime);
        }
    }
    uint64_t up_ms = 0;
    uint32_t sys_h = proc_system_handle();
    if (sys_h) up_ms = sys_rpc(sys_h, SYSTEM_RPC_UPTIME, 0, 0);
    return (long)(up_ms / 10ULL);
}
