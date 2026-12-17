#include "silt_sys_internal.h"

#include "audio_service.h"
#include "logical_device.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>

#define SND_DSP_MAJOR   14U
#define SND_DSP_MINOR   3U
#define SND_MIXER_MINOR 0U

#define SND_IOC_DIR(nr)  (((nr) >> 30) & 3UL)
#define SND_IOC_TYPE(nr) (((nr) >> 8) & 0xFFUL)
#define SND_IOC_NR(nr)   ((nr) & 0xFFUL)
#define SND_IOC_WRITE    1UL

#define SND_AFMT_QUERY  0x00000000
#define SND_AFMT_U8     0x00000008
#define SND_AFMT_S16_LE 0x00000010

#define SND_DSP_CAP_DUPLEX   0x00000100
#define SND_DSP_CAP_REALTIME 0x00000200
#define SND_DSP_CAP_BATCH    0x00000400
#define SND_DSP_CAP_TRIGGER  0x00001000

#define SND_PCM_ENABLE_INPUT  0x00000001
#define SND_PCM_ENABLE_OUTPUT 0x00000002

#define SNDCTL_NR_RESET       0UL
#define SNDCTL_NR_SYNC        1UL
#define SNDCTL_NR_SPEED       2UL
#define SNDCTL_NR_STEREO      3UL
#define SNDCTL_NR_GETBLKSIZE  4UL
#define SNDCTL_NR_SETFMT      5UL
#define SNDCTL_NR_CHANNELS    6UL
#define SNDCTL_NR_POST        8UL
#define SNDCTL_NR_SUBDIVIDE   9UL
#define SNDCTL_NR_SETFRAGMENT 10UL
#define SNDCTL_NR_GETFMTS     11UL
#define SNDCTL_NR_GETOSPACE   12UL
#define SNDCTL_NR_GETISPACE   13UL
#define SNDCTL_NR_NONBLOCK    14UL
#define SNDCTL_NR_GETCAPS     15UL
#define SNDCTL_NR_TRIGGER     16UL
#define SNDCTL_NR_GETIPTR     17UL
#define SNDCTL_NR_GETOPTR     18UL
#define SNDCTL_NR_SETDUPLEX   22UL
#define SNDCTL_NR_GETODELAY   23UL

#define SND_MIXER_VOLUME   0UL
#define SND_MIXER_PCM      4UL
#define SND_MIXER_MIC      7UL
#define SND_MIXER_IGAIN    12UL
#define SND_MIXER_OUTMASK    0xF9UL
#define SND_MIXER_OUTSRC     0xFAUL
#define SND_MIXER_STEREODEVS 0xFBUL
#define SND_MIXER_CAPS       0xFCUL
#define SND_MIXER_RECMASK  0xFDUL
#define SND_MIXER_DEVMASK  0xFEUL
#define SND_MIXER_RECSRC   0xFFUL
#define SND_MIXER_INFO_NR  101UL

typedef struct {
    int fragments;
    int fragstotal;
    int fragsize;
    int bytes;
} SiltOssBufInfo;

typedef struct {
    int bytes;
    int blocks;
    int ptr;
} SiltOssCountInfo;

typedef struct {
    char id[16];
    char name[32];
    int  modify_counter;
    int  fillers[10];
} SiltOssMixerInfo;

typedef enum {
    SND_PATH_NONE = 0,
    SND_PATH_DSP,
    SND_PATH_MIXER,
    SND_PATH_SNDSTAT,
} SndSynthPath;

static SiltSysLock g_snd_lock;
static int g_snd_probed;
static int g_snd_avail;
static uint32_t g_audio_handle;
static NevaAudioInfoV1 g_audio_info;

static uint32_t g_audio_ready_event;
static uint32_t g_tx_vmo;
static uint8_t* g_tx_map;
static NevaAudioRingHeaderV1* g_tx_hdr;
static uint8_t* g_tx_pcm;

static uint32_t g_rx_vmo;
static uint8_t* g_rx_map;
static NevaAudioRingHeaderV1* g_rx_hdr;
static uint8_t* g_rx_pcm;

static uint64_t g_last_optr_bytes;
static uint64_t g_last_iptr_bytes;
static int g_mixer_mod_count;

void silt_sys_snd_after_fork_child(void) {
    silt_sys_lock_reset(&g_snd_lock);
    if (g_tx_vmo) (void)sys_handle_close(g_tx_vmo);
    if (g_rx_vmo) (void)sys_handle_close(g_rx_vmo);
    if (g_audio_ready_event) (void)sys_handle_close(g_audio_ready_event);
    g_tx_vmo = 0U;
    g_tx_map = NULL;
    g_tx_hdr = NULL;
    g_tx_pcm = NULL;
    g_rx_vmo = 0U;
    g_rx_map = NULL;
    g_rx_hdr = NULL;
    g_rx_pcm = NULL;
    g_audio_ready_event = 0U;
    g_snd_probed = 0;
    g_snd_avail = 0;
    g_audio_handle = NEVA_INVALID_HANDLE;
    memset(&g_audio_info, 0, sizeof(g_audio_info));
    g_last_optr_bytes = 0ULL;
    g_last_iptr_bytes = 0ULL;
}

static SndSynthPath classify_snd_path(const char* norm) {
    if (!norm) return SND_PATH_NONE;
    if (strcmp(norm, "/dev/dsp") == 0
        || strcmp(norm, "/dev/dsp0") == 0
        || strcmp(norm, "/dev/audio") == 0) {
        return SND_PATH_DSP;
    }
    if (strcmp(norm, "/dev/mixer") == 0
        || strcmp(norm, "/dev/mixer0") == 0) {
        return SND_PATH_MIXER;
    }
    if (strcmp(norm, "/dev/sndstat") == 0) {
        return SND_PATH_SNDSTAT;
    }
    return SND_PATH_NONE;
}

int silt_sys_snd_is_path(const char* norm) {
    return classify_snd_path(norm) != SND_PATH_NONE;
}

static int snd_probe_available(void) {
    silt_sys_lock(&g_snd_lock);
    if (g_snd_probed) {
        int avail = g_snd_avail;
        silt_sys_unlock(&g_snd_lock);
        return avail;
    }
    silt_sys_unlock(&g_snd_lock);

    int avail = 0;
    uint32_t audio_h = NEVA_INVALID_HANDLE;
    NevaAudioInfoV1 info;
    memset(&info, 0, sizeof(info));
    NevaStartupHandleV1 rec;
    memset(&rec, 0, sizeof(rec));
    if (neva_startup_find("audio", &rec) == NEVA_STATUS_OK && rec.handle) {
        NevaServiceResult res = silt_sys_service_call(
            rec.handle, AUDIO_DRIVER_RPC_QUERY,
            (uint64_t)(uintptr_t)&info, 0U, 0U, sizeof(info),
            NEVA_DEADLINE_INFINITE);
        if (res.status == NEVA_STATUS_OK
            && info.magic == NEVA_AUDIO_INFO_MAGIC) {
            avail = 1;
            audio_h = rec.handle;
        }
    }

    silt_sys_lock(&g_snd_lock);
    g_snd_avail = avail;
    g_audio_handle = audio_h;
    g_audio_info = info;
    g_snd_probed = 1;
    silt_sys_unlock(&g_snd_lock);
    return avail;
}

static int ensure_ready_event(void) {
    silt_sys_lock(&g_snd_lock);
    uint32_t existing = g_audio_ready_event;
    silt_sys_unlock(&g_snd_lock);
    if (existing) return 0;

    if (!snd_probe_available()) return -ENODEV;
    NevaServiceResult res = silt_sys_service_call(
        g_audio_handle, AUDIO_DRIVER_RPC_DUP_EVENT, 0U, 0U, 0U, 0U,
        NEVA_DEADLINE_INFINITE);
    if (res.status != NEVA_STATUS_OK || !res.handle) return -EIO;

    silt_sys_lock(&g_snd_lock);
    if (!g_audio_ready_event) {
        g_audio_ready_event = res.handle;
    } else {
        (void)sys_handle_close(res.handle);
    }
    silt_sys_unlock(&g_snd_lock);
    return 0;
}

static int ensure_stream_ring(uint32_t dir) {
    if (ensure_ready_event() < 0) return -ENODEV;

    silt_sys_lock(&g_snd_lock);
    uint8_t* mapped = (dir == NEVA_AUDIO_DIR_CAPTURE) ? g_rx_map : g_tx_map;
    silt_sys_unlock(&g_snd_lock);
    if (mapped) return 0;

    if (dir == NEVA_AUDIO_DIR_CAPTURE && g_audio_info.rx_streams == 0U) {
        return -ENODEV;
    }
    if (dir == NEVA_AUDIO_DIR_PLAYBACK && g_audio_info.tx_streams == 0U) {
        return -ENODEV;
    }

    NevaServiceResult res = silt_sys_service_call(
        g_audio_handle, AUDIO_DRIVER_RPC_OPEN_RING, dir, 0U, 0U, 0U,
        NEVA_DEADLINE_INFINITE);
    if (res.status != NEVA_STATUS_OK || !res.handle) return -EIO;

    void* cpu = sys_shm_map(res.handle);
    if (!cpu || cpu == (void*)-1) {
        (void)sys_handle_close(res.handle);
        return -ENOMEM;
    }

    NevaAudioRingHeaderV1* hdr = (NevaAudioRingHeaderV1*)cpu;
    if (hdr->magic != NEVA_AUDIO_RING_MAGIC) {
        (void)sys_shm_unmap(res.handle);
        (void)sys_handle_close(res.handle);
        return -EIO;
    }

    silt_sys_lock(&g_snd_lock);
    if (dir == NEVA_AUDIO_DIR_CAPTURE) {
        if (!g_rx_map) {
            g_rx_vmo = res.handle;
            g_rx_map = (uint8_t*)cpu;
            g_rx_hdr = hdr;
            g_rx_pcm = g_rx_map + NEVA_AUDIO_RING_HEADER_BYTES;
        } else {
            (void)sys_shm_unmap(res.handle);
            (void)sys_handle_close(res.handle);
        }
    } else {
        if (!g_tx_map) {
            g_tx_vmo = res.handle;
            g_tx_map = (uint8_t*)cpu;
            g_tx_hdr = hdr;
            g_tx_pcm = g_tx_map + NEVA_AUDIO_RING_HEADER_BYTES;
        } else {
            (void)sys_shm_unmap(res.handle);
            (void)sys_handle_close(res.handle);
        }
    }
    silt_sys_unlock(&g_snd_lock);
    return 0;
}

static size_t format_sndstat(char* out, size_t cap) {
    static const char hdr[] =
        "OSS Driver:3.8.16 (Neva Virtual Audio)\n"
        "Card config:\n"
        "virtio-snd PCM audio0\n"
        "Audio devices:\n"
        "0: virtio-snd (DUPLEX)\n"
        "Mixers:\n"
        "0: virtio-snd mixer\n";
    size_t len = sizeof(hdr) - 1U;
    if (out && cap > 0U) {
        size_t take = len < cap ? len : cap;
        memcpy(out, hdr, take);
    }
    return len;
}

size_t silt_sys_snd_stat_size(void) {
    return format_sndstat(NULL, 0U);
}

static void fill_chr_stat(struct stat* st, unsigned minor) {
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFCHR | 0666;
    st->st_rdev = (((dev_t)SND_DSP_MAJOR << 8) | (dev_t)minor);
    st->st_nlink = 1;
    st->st_blksize = 4096;
}

long silt_sys_snd_stat(const char* norm, struct stat* st, int flags) {
    (void)flags;
    if (!st) return -EFAULT;
    SndSynthPath kind = classify_snd_path(norm);
    if (kind == SND_PATH_NONE || !snd_probe_available()) return -ENOENT;
    if (kind == SND_PATH_SNDSTAT) {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFREG | 0444;
        st->st_nlink = 1;
        st->st_size = (off_t)silt_sys_snd_stat_size();
        st->st_blksize = 4096;
        return 0;
    }
    fill_chr_stat(st, kind == SND_PATH_MIXER ? SND_MIXER_MINOR : SND_DSP_MINOR);
    return 0;
}

long silt_sys_snd_fstat(SiltSysDesc* d, struct stat* st) {
    if (!d || !st) return -EFAULT;
    if (d->kind == SILT_SYS_SND_STAT) {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFREG | 0444;
        st->st_nlink = 1;
        st->st_size = (off_t)silt_sys_snd_stat_size();
        st->st_blksize = 4096;
        return 0;
    }
    fill_chr_stat(st, d->kind == SILT_SYS_SND_MIXER ? SND_MIXER_MINOR : SND_DSP_MINOR);
    return 0;
}

long silt_sys_snd_access(const char* norm, int mode) {
    SndSynthPath kind = classify_snd_path(norm);
    if (kind == SND_PATH_NONE || !snd_probe_available()) return -ENOENT;
    if (mode & X_OK) return -EACCES;
    if (kind == SND_PATH_SNDSTAT && (mode & W_OK)) return -EACCES;
    return 0;
}

long silt_sys_snd_open(const char* norm, int flags) {
    SndSynthPath kind = classify_snd_path(norm);
    if (kind == SND_PATH_NONE || !snd_probe_available()) return -ENOENT;
    if (flags & O_DIRECTORY) return -ENOTDIR;
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return -EEXIST;

    int status_flags = flags & (O_ACCMODE | O_APPEND | O_NONBLOCK);
    int fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;

    if (kind == SND_PATH_SNDSTAT) {
        if ((flags & O_ACCMODE) != O_RDONLY) return -EACCES;
        int d = silt_sys_desc_alloc(SILT_SYS_SND_STAT, 0U, HANDLE_RIGHT_READ,
                                    status_flags, norm);
        if (d < 0) return d;
        int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
        if (fd < 0) { silt_sys_desc_release(d); return fd; }
        silt_sys_fd_sync_cloexec(d);
        return fd;
    }

    if (kind == SND_PATH_MIXER) {
        int d = silt_sys_desc_alloc(SILT_SYS_SND_MIXER, g_audio_handle,
                                    HANDLE_RIGHT_RPC | HANDLE_RIGHT_READ
                                        | HANDLE_RIGHT_WRITE,
                                    status_flags, norm);
        if (d < 0) return d;
        int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
        if (fd < 0) { silt_sys_desc_release(d); return fd; }
        silt_sys_fd_sync_cloexec(d);
        return fd;
    }

    int acc = flags & O_ACCMODE;
    if (acc == O_WRONLY || acc == O_RDWR) {
        int rc = ensure_stream_ring(NEVA_AUDIO_DIR_PLAYBACK);
        if (rc < 0) return rc;
    }
    if (acc == O_RDONLY || acc == O_RDWR) {
        if (g_audio_info.rx_streams > 0U) {
            int rc = ensure_stream_ring(NEVA_AUDIO_DIR_CAPTURE);
            if (rc < 0) return rc;
        }
    }

    int d = silt_sys_desc_alloc(SILT_SYS_SND_DSP, g_audio_handle,
                                HANDLE_RIGHT_RPC | HANDLE_RIGHT_READ
                                    | HANDLE_RIGHT_WRITE,
                                status_flags, norm);
    if (d < 0) return d;
    int fd = silt_sys_fd_alloc_from(d, 0, fd_flags);
    if (fd < 0) { silt_sys_desc_release(d); return fd; }
    silt_sys_fd_sync_cloexec(d);
    return fd;
}

static uint32_t tx_free_bytes(void) {
    if (!g_tx_hdr) return 0U;
    uint64_t prod = __atomic_load_n(&g_tx_hdr->producer_bytes, __ATOMIC_ACQUIRE);
    uint64_t cons = __atomic_load_n(&g_tx_hdr->consumer_bytes, __ATOMIC_ACQUIRE);
    uint64_t hw_played = __atomic_load_n(&g_tx_hdr->hw_played_bytes, __ATOMIC_ACQUIRE);
    uint32_t buf_bytes = g_tx_hdr->buffer_bytes;
    uint32_t ring_cap = g_tx_hdr->ring_capacity;

    uint64_t hw_pending = (prod >= hw_played) ? (prod - hw_played) : 0ULL;
    uint64_t ring_used = (prod >= cons) ? (prod - cons) : 0ULL;
    uint64_t hw_free = (buf_bytes > hw_pending) ? (buf_bytes - hw_pending) : 0ULL;
    uint64_t ring_free = (ring_cap > ring_used) ? (ring_cap - ring_used) : 0ULL;
    uint64_t avail = hw_free < ring_free ? hw_free : ring_free;
    return avail > UINT32_MAX ? UINT32_MAX : (uint32_t)avail;
}

static uint32_t rx_avail_bytes(void) {
    if (!g_rx_hdr) return 0U;
    uint64_t prod = __atomic_load_n(&g_rx_hdr->producer_bytes, __ATOMIC_ACQUIRE);
    uint64_t cons = __atomic_load_n(&g_rx_hdr->consumer_bytes, __ATOMIC_ACQUIRE);
    uint64_t avail = (prod >= cons) ? (prod - cons) : 0ULL;
    return avail > UINT32_MAX ? UINT32_MAX : (uint32_t)avail;
}

static int control_stream(uint32_t dir, uint32_t command) {
    NevaAudioControlV1 ctl = {
        .magic = NEVA_AUDIO_CTL_MAGIC,
        .version = NEVA_AUDIO_SERVICE_ABI_VERSION,
        .size = sizeof(ctl),
        .direction = dir,
        .command = command,
    };
    NevaServiceResult res = silt_sys_service_call(
        g_audio_handle, AUDIO_DRIVER_RPC_CONTROL,
        (uint64_t)(uintptr_t)&ctl, 0U, 0U, sizeof(ctl),
        NEVA_DEADLINE_INFINITE);
    return res.status == NEVA_STATUS_OK ? 0 : -EIO;
}

static void kick_streams(uint32_t dir_mask) {
    if (!g_audio_handle) return;
    (void)silt_sys_service_call(
        g_audio_handle, AUDIO_DRIVER_RPC_KICK, dir_mask, 0U, 0U, 0U,
        NEVA_DEADLINE_INFINITE);
}

static int wait_audio_event(uint64_t epoch) {
    if (!g_audio_ready_event) {
        (void)sys_sleep(5);
        return (sys_signal_epoch() != epoch) ? -EINTR : 0;
    }
    uint64_t dl = silt_sys_now_ns() + 25000000ULL;
    NevaStatus st = sys_event_wait(g_audio_ready_event, dl, 0);
    if (st == NEVA_STATUS_INTERRUPTED || sys_signal_epoch() != epoch) {
        return -EINTR;
    }
    return 0;
}

long silt_sys_snd_read(SiltSysDesc* d, void* buf, size_t count, off_t* off_ov) {
    if (!d) return -EBADF;
    if (d->kind == SILT_SYS_SND_STAT) {
        char text[256];
        size_t len = format_sndstat(text, sizeof(text));
        off_t pos = off_ov ? *off_ov : (off_t)d->offset;
        if (pos < 0) return -EINVAL;
        if ((size_t)pos >= len) return 0;
        size_t avail = len - (size_t)pos;
        size_t take = count < avail ? count : avail;
        memcpy(buf, text + pos, take);
        if (!off_ov) d->offset += (uint64_t)take;
        return (long)take;
    }
    if (d->kind != SILT_SYS_SND_DSP) return -EBADF;
    if (ensure_stream_ring(NEVA_AUDIO_DIR_CAPTURE) < 0) return -ENODEV;
    if (g_rx_hdr->running == 0U) {
        (void)control_stream(NEVA_AUDIO_DIR_CAPTURE, NEVA_AUDIO_CMD_START);
    }

    uint64_t epoch = sys_signal_epoch();
    uint8_t* dst = (uint8_t*)buf;
    size_t got = 0U;

    while (got < count) {
        uint32_t avail = rx_avail_bytes();
        if (avail == 0U) {
            if (got > 0U) return (long)got;
            if (d->status_flags & O_NONBLOCK) return -EAGAIN;
            int wrc = wait_audio_event(epoch);
            if (wrc < 0) return wrc;
            continue;
        }
        uint32_t take = (count - got) < avail ? (uint32_t)(count - got) : avail;
        uint64_t cons = __atomic_load_n(&g_rx_hdr->consumer_bytes, __ATOMIC_ACQUIRE);
        uint32_t cap = g_rx_hdr->ring_capacity;
        uint32_t pos = (uint32_t)(cons % cap);
        uint32_t first = cap - pos;
        if (first >= take) {
            memcpy(dst + got, g_rx_pcm + pos, take);
        } else {
            memcpy(dst + got, g_rx_pcm + pos, first);
            memcpy(dst + got + first, g_rx_pcm, take - first);
        }
        __atomic_store_n(&g_rx_hdr->consumer_bytes, cons + take, __ATOMIC_RELEASE);
        got += take;
        if (d->status_flags & O_NONBLOCK) break;
    }
    return (long)got;
}

long silt_sys_snd_write(SiltSysDesc* d, const void* buf, size_t count) {
    if (!d || d->kind != SILT_SYS_SND_DSP) return -EBADF;
    if (count == 0U) return 0;
    if (ensure_stream_ring(NEVA_AUDIO_DIR_PLAYBACK) < 0) return -ENODEV;

    uint64_t epoch = sys_signal_epoch();
    const uint8_t* src = (const uint8_t*)buf;
    size_t written = 0U;

    while (written < count) {
        uint32_t avail = tx_free_bytes();
        if (avail == 0U) {
            kick_streams(1U << NEVA_AUDIO_DIR_PLAYBACK);
            if (written > 0U) return (long)written;
            if (d->status_flags & O_NONBLOCK) return -EAGAIN;
            int wrc = wait_audio_event(epoch);
            if (wrc < 0) return wrc;
            continue;
        }
        uint32_t take = (count - written) < avail ? (uint32_t)(count - written) : avail;
        uint64_t prod = __atomic_load_n(&g_tx_hdr->producer_bytes, __ATOMIC_ACQUIRE);
        uint32_t cap = g_tx_hdr->ring_capacity;
        uint32_t pos = (uint32_t)(prod % cap);
        uint32_t first = cap - pos;
        if (first >= take) {
            memcpy(g_tx_pcm + pos, src + written, take);
        } else {
            memcpy(g_tx_pcm + pos, src + written, first);
            memcpy(g_tx_pcm, src + written + first, take - first);
        }
        __atomic_store_n(&g_tx_hdr->producer_bytes, prod + take, __ATOMIC_RELEASE);
        written += take;

        uint64_t cons = __atomic_load_n(&g_tx_hdr->consumer_bytes, __ATOMIC_ACQUIRE);
        if ((prod + take - cons) >= g_tx_hdr->period_bytes || written == count) {
            kick_streams(1U << NEVA_AUDIO_DIR_PLAYBACK);
        }
        if (d->status_flags & O_NONBLOCK) break;
    }
    return (long)written;
}

void silt_sys_snd_close(SiltSysDesc* d) {
    if (!d) return;
    if (d->kind == SILT_SYS_SND_DSP
        && (d->status_flags & O_ACCMODE) != O_RDONLY
        && g_tx_hdr && g_audio_handle) {
        uint64_t prod = __atomic_load_n(&g_tx_hdr->producer_bytes, __ATOMIC_ACQUIRE);
        uint64_t hw = __atomic_load_n(&g_tx_hdr->hw_played_bytes, __ATOMIC_ACQUIRE);
        if (prod > hw) {
            (void)control_stream(NEVA_AUDIO_DIR_PLAYBACK, NEVA_AUDIO_CMD_DRAIN);
        }
    }
}

static int configure_from_dsp(uint32_t fmt, uint32_t channels, uint32_t rate,
                              uint32_t period_bytes, uint32_t buffer_bytes,
                              int acc, NevaAudioConfigureV1* out_cfg) {
    uint32_t dirs[2];
    int ndirs = 0;
    if (acc == O_WRONLY || acc == O_RDWR) {
        if (ensure_stream_ring(NEVA_AUDIO_DIR_PLAYBACK) == 0) {
            dirs[ndirs++] = NEVA_AUDIO_DIR_PLAYBACK;
        }
    }
    if ((acc == O_RDONLY || acc == O_RDWR) && g_audio_info.rx_streams > 0U) {
        if (ensure_stream_ring(NEVA_AUDIO_DIR_CAPTURE) == 0) {
            dirs[ndirs++] = NEVA_AUDIO_DIR_CAPTURE;
        }
    }
    if (ndirs == 0) return -ENODEV;

    for (int i = 0; i < ndirs; i++) {
        const NevaAudioRingHeaderV1* hdr = (dirs[i] == NEVA_AUDIO_DIR_CAPTURE)
            ? g_rx_hdr : g_tx_hdr;
        NevaAudioConfigureV1 cfg = {
            .magic = NEVA_AUDIO_CFG_MAGIC,
            .version = NEVA_AUDIO_SERVICE_ABI_VERSION,
            .size = sizeof(cfg),
            .direction = dirs[i],
            .format = fmt ? fmt : hdr->format,
            .channels = channels ? channels : hdr->channels,
            .rate_hz = rate ? rate : hdr->rate_hz,
            .period_bytes = period_bytes ? period_bytes : hdr->period_bytes,
            .buffer_bytes = buffer_bytes ? buffer_bytes : hdr->buffer_bytes,
        };
        NevaServiceResult res = silt_sys_service_call(
            g_audio_handle, AUDIO_DRIVER_RPC_CONFIGURE,
            (uint64_t)(uintptr_t)&cfg, 0U, 0U, sizeof(cfg),
            NEVA_DEADLINE_INFINITE);
        if (res.status != NEVA_STATUS_OK) return -EIO;
        if (i == 0 && out_cfg) *out_cfg = cfg;
    }
    if (dirs[0] == NEVA_AUDIO_DIR_PLAYBACK) g_last_optr_bytes = 0ULL;
    else g_last_iptr_bytes = 0ULL;
    return 0;
}

static uint32_t neva_fmt_to_oss(uint32_t fmt) {
    if (fmt == NEVA_AUDIO_FMT_U8) return SND_AFMT_U8;
    return SND_AFMT_S16_LE;
}

static uint32_t oss_fmt_to_neva(int oss_fmt) {
    if (oss_fmt == SND_AFMT_U8) return NEVA_AUDIO_FMT_U8;
    return NEVA_AUDIO_FMT_S16_LE;
}

static const NevaAudioRingHeaderV1* primary_hdr(const SiltSysDesc* d) {
    if ((d->status_flags & O_ACCMODE) == O_RDONLY && g_rx_hdr) return g_rx_hdr;
    return g_tx_hdr ? g_tx_hdr : g_rx_hdr;
}

static long mixer_ioctl(unsigned long req, long arg) {
    if (!snd_probe_available()) return -ENODEV;
    unsigned long nr = SND_IOC_NR(req);
    unsigned long dir = SND_IOC_DIR(req);

    if (nr == SND_MIXER_INFO_NR) {
        SiltOssMixerInfo* info = (SiltOssMixerInfo*)(uintptr_t)arg;
        if (!info) return -EFAULT;
        memset(info, 0, sizeof(*info));
        memcpy(info->id, "VIRTIOSND", 10U);
        memcpy(info->name, "virtio-snd mixer", 17U);
        info->modify_counter = g_mixer_mod_count;
        return 0;
    }

    int* val = (int*)(uintptr_t)arg;
    if (!val) return -EFAULT;

    if (nr == SND_MIXER_DEVMASK) {
        *val = (1 << SND_MIXER_VOLUME) | (1 << SND_MIXER_PCM)
            | (g_audio_info.rx_streams ? ((1 << SND_MIXER_MIC) | (1 << SND_MIXER_IGAIN)) : 0);
        return 0;
    }
    if (nr == SND_MIXER_STEREODEVS) {
        *val = (1 << SND_MIXER_VOLUME) | (1 << SND_MIXER_PCM)
            | (g_audio_info.rx_streams ? ((1 << SND_MIXER_MIC) | (1 << SND_MIXER_IGAIN)) : 0);
        return 0;
    }
    if (nr == SND_MIXER_RECMASK || nr == SND_MIXER_RECSRC) {
        *val = g_audio_info.rx_streams ? (1 << SND_MIXER_MIC) : 0;
        return 0;
    }
    if (nr == SND_MIXER_OUTMASK || nr == SND_MIXER_OUTSRC) {
        *val = (1 << SND_MIXER_PCM);
        return 0;
    }
    if (nr == SND_MIXER_CAPS) {
        *val = 0;
        return 0;
    }

    if (nr != SND_MIXER_VOLUME && nr != SND_MIXER_PCM
        && nr != SND_MIXER_MIC && nr != SND_MIXER_IGAIN) {
        return -EINVAL;
    }

    NevaAudioVolumeV1 vol = {
        .magic = NEVA_AUDIO_VOL_MAGIC,
        .version = NEVA_AUDIO_SERVICE_ABI_VERSION,
        .size = sizeof(vol),
        .set = 0U,
    };
    NevaServiceResult res = silt_sys_service_call(
        g_audio_handle, AUDIO_DRIVER_RPC_VOLUME,
        (uint64_t)(uintptr_t)&vol, 0U, 0U, sizeof(vol),
        NEVA_DEADLINE_INFINITE);
    if (res.status != NEVA_STATUS_OK) return -EIO;

    int is_rec = (nr == SND_MIXER_MIC || nr == SND_MIXER_IGAIN);
    if ((dir & SND_IOC_WRITE) != 0UL) {
        int raw = *val;
        int l = raw & 0xFF;
        int r = (raw >> 8) & 0xFF;
        if (l < 0) l = 0;
        if (l > 100) l = 100;
        if (r < 0) r = 0;
        if (r > 100) r = 100;
        vol.set = 1U;
        if (is_rec) {
            vol.rx_left = (uint8_t)l;
            vol.rx_right = (uint8_t)r;
            vol.rx_muted = (l == 0 && r == 0) ? 1U : 0U;
        } else {
            vol.tx_left = (uint8_t)l;
            vol.tx_right = (uint8_t)r;
            vol.tx_muted = (l == 0 && r == 0) ? 1U : 0U;
        }
        res = silt_sys_service_call(
            g_audio_handle, AUDIO_DRIVER_RPC_VOLUME,
            (uint64_t)(uintptr_t)&vol, 0U, 0U, sizeof(vol),
            NEVA_DEADLINE_INFINITE);
        if (res.status != NEVA_STATUS_OK) return -EIO;
        g_mixer_mod_count++;
        *val = l | (r << 8);
        return 0;
    }

    uint8_t l = is_rec ? (vol.rx_muted ? 0U : vol.rx_left)
                       : (vol.tx_muted ? 0U : vol.tx_left);
    uint8_t r = is_rec ? (vol.rx_muted ? 0U : vol.rx_right)
                       : (vol.tx_muted ? 0U : vol.tx_right);
    *val = (int)l | ((int)r << 8);
    return 0;
}

long silt_sys_snd_ioctl(SiltSysDesc* d, unsigned long req, long arg) {
    if (!d) return -EBADF;
    if (d->kind == SILT_SYS_SND_STAT) return -ENOTTY;

    unsigned long type = SND_IOC_TYPE(req);
    if (type == (unsigned long)'M' || d->kind == SILT_SYS_SND_MIXER) {
        if (type != (unsigned long)'M') return -ENOTTY;
        return mixer_ioctl(req, arg);
    }
    if (type != (unsigned long)'P') return -ENOTTY;

    int acc = d->status_flags & O_ACCMODE;
    if (acc == O_RDONLY && ensure_stream_ring(NEVA_AUDIO_DIR_CAPTURE) < 0) {
        return -ENODEV;
    }
    if (acc != O_RDONLY && ensure_stream_ring(NEVA_AUDIO_DIR_PLAYBACK) < 0) {
        return -ENODEV;
    }

    unsigned long nr = SND_IOC_NR(req);
    unsigned long dir = SND_IOC_DIR(req);
    int* ival = (int*)(uintptr_t)arg;

    switch (nr) {
        case SNDCTL_NR_RESET:
            if (acc != O_RDONLY) {
                (void)control_stream(NEVA_AUDIO_DIR_PLAYBACK, NEVA_AUDIO_CMD_RESET);
            }
            if ((acc == O_RDONLY || acc == O_RDWR) && g_rx_hdr) {
                (void)control_stream(NEVA_AUDIO_DIR_CAPTURE, NEVA_AUDIO_CMD_RESET);
            }
            return 0;
        case SNDCTL_NR_SYNC:
            if (acc != O_RDONLY) {
                return control_stream(NEVA_AUDIO_DIR_PLAYBACK, NEVA_AUDIO_CMD_DRAIN);
            }
            return 0;
        case SNDCTL_NR_POST:
            if (acc != O_RDONLY) {
                (void)control_stream(NEVA_AUDIO_DIR_PLAYBACK, NEVA_AUDIO_CMD_START);
                kick_streams(1U << NEVA_AUDIO_DIR_PLAYBACK);
            }
            return 0;
        case SNDCTL_NR_NONBLOCK:
            d->status_flags |= O_NONBLOCK;
            return 0;
        case SNDCTL_NR_SETDUPLEX:
            return g_audio_info.rx_streams > 0U ? 0 : -EOPNOTSUPP;
        case SNDCTL_NR_GETCAPS:
            if (!ival) return -EFAULT;
            *ival = SND_DSP_CAP_REALTIME | SND_DSP_CAP_TRIGGER | SND_DSP_CAP_BATCH
                | (g_audio_info.rx_streams > 0U ? SND_DSP_CAP_DUPLEX : 0);
            return 0;
        case SNDCTL_NR_GETFMTS:
            if (!ival) return -EFAULT;
            *ival = SND_AFMT_U8 | SND_AFMT_S16_LE;
            return 0;
        case SNDCTL_NR_SETFMT: {
            if (!ival) return -EFAULT;
            const NevaAudioRingHeaderV1* cur = primary_hdr(d);
            if (*ival == SND_AFMT_QUERY || (dir & SND_IOC_WRITE) == 0UL) {
                *ival = (int)neva_fmt_to_oss(cur->format);
                return 0;
            }
            NevaAudioConfigureV1 cfg = { 0 };
            int rc = configure_from_dsp(oss_fmt_to_neva(*ival), 0U, 0U, 0U, 0U,
                                        acc, &cfg);
            if (rc < 0) return rc;
            *ival = (int)neva_fmt_to_oss(cfg.format);
            return 0;
        }
        case SNDCTL_NR_CHANNELS: {
            if (!ival) return -EFAULT;
            const NevaAudioRingHeaderV1* cur = primary_hdr(d);
            if ((dir & SND_IOC_WRITE) == 0UL) {
                *ival = (int)cur->channels;
                return 0;
            }
            uint32_t ch = (*ival <= 1) ? 1U : 2U;
            NevaAudioConfigureV1 cfg = { 0 };
            int rc = configure_from_dsp(0U, ch, 0U, 0U, 0U, acc, &cfg);
            if (rc < 0) return rc;
            *ival = (int)cfg.channels;
            return 0;
        }
        case SNDCTL_NR_STEREO: {
            if (!ival) return -EFAULT;
            uint32_t ch = (*ival != 0) ? 2U : 1U;
            NevaAudioConfigureV1 cfg = { 0 };
            int rc = configure_from_dsp(0U, ch, 0U, 0U, 0U, acc, &cfg);
            if (rc < 0) return rc;
            *ival = (cfg.channels >= 2U) ? 1 : 0;
            return 0;
        }
        case SNDCTL_NR_SPEED: {
            if (!ival) return -EFAULT;
            const NevaAudioRingHeaderV1* cur = primary_hdr(d);
            if ((dir & SND_IOC_WRITE) == 0UL) {
                *ival = (int)cur->rate_hz;
                return 0;
            }
            uint32_t req_rate = *ival > 0 ? (uint32_t)(*ival) : 48000U;
            NevaAudioConfigureV1 cfg = { 0 };
            int rc = configure_from_dsp(0U, 0U, req_rate, 0U, 0U, acc, &cfg);
            if (rc < 0) return rc;
            *ival = (int)cfg.rate_hz;
            return 0;
        }
        case SNDCTL_NR_GETBLKSIZE: {
            if (!ival) return -EFAULT;
            const NevaAudioRingHeaderV1* cur = primary_hdr(d);
            *ival = (int)cur->period_bytes;
            return 0;
        }
        case SNDCTL_NR_SUBDIVIDE:
            if (!ival) return -EFAULT;
            *ival = 1;
            return 0;
        case SNDCTL_NR_SETFRAGMENT: {
            if (!ival) return -EFAULT;
            uint32_t raw = (uint32_t)(*ival);
            uint32_t nfrags = (raw >> 16) & 0x7FFFU;
            uint32_t pow2 = raw & 0xFFFFU;
            if (pow2 < 9U) pow2 = 9U;
            if (pow2 > 13U) pow2 = 13U;
            uint32_t fsz = 1U << pow2;
            if (nfrags < 2U || nfrags == 0x7FFFU) nfrags = 4U;
            if (nfrags > 8U) nfrags = 8U;
            NevaAudioConfigureV1 cfg = { 0 };
            int rc = configure_from_dsp(0U, 0U, 0U, fsz, nfrags * fsz, acc, &cfg);
            if (rc < 0) return rc;
            uint32_t out_frags = cfg.period_bytes
                ? (cfg.buffer_bytes / cfg.period_bytes) : 4U;
            uint32_t out_pow2 = 0U;
            uint32_t v = cfg.period_bytes;
            while (v > 1U) { v >>= 1; out_pow2++; }
            *ival = (int)((out_frags << 16) | out_pow2);
            return 0;
        }
        case SNDCTL_NR_GETOSPACE: {
            SiltOssBufInfo* info = (SiltOssBufInfo*)(uintptr_t)arg;
            if (!info) return -EFAULT;
            if (!g_tx_hdr) return -EINVAL;
            uint32_t fsz = g_tx_hdr->period_bytes ? g_tx_hdr->period_bytes : 4096U;
            uint32_t free_b = tx_free_bytes();
            info->fragsize = (int)fsz;
            info->fragstotal = (int)(g_tx_hdr->buffer_bytes / fsz);
            info->fragments = (int)(free_b / fsz);
            info->bytes = (int)free_b;
            return 0;
        }
        case SNDCTL_NR_GETISPACE: {
            SiltOssBufInfo* info = (SiltOssBufInfo*)(uintptr_t)arg;
            if (!info) return -EFAULT;
            if (!g_rx_hdr) return -EINVAL;
            uint32_t fsz = g_rx_hdr->period_bytes ? g_rx_hdr->period_bytes : 4096U;
            uint32_t avail_b = rx_avail_bytes();
            info->fragsize = (int)fsz;
            info->fragstotal = (int)(g_rx_hdr->buffer_bytes / fsz);
            info->fragments = (int)(avail_b / fsz);
            info->bytes = (int)avail_b;
            return 0;
        }
        case SNDCTL_NR_GETODELAY: {
            if (!ival) return -EFAULT;
            if (!g_tx_hdr) return -EINVAL;
            uint64_t prod = __atomic_load_n(&g_tx_hdr->producer_bytes, __ATOMIC_ACQUIRE);
            uint64_t hw = __atomic_load_n(&g_tx_hdr->hw_played_bytes, __ATOMIC_ACQUIRE);
            uint64_t dly = (prod > hw) ? (prod - hw) : 0ULL;
            *ival = dly > (uint64_t)0x7FFFFFFFU ? 0x7FFFFFFF : (int)dly;
            return 0;
        }
        case SNDCTL_NR_TRIGGER: {
            if (!ival) return -EFAULT;
            if ((dir & SND_IOC_WRITE) == 0UL) {
                int bits = 0;
                if (g_rx_hdr && g_rx_hdr->running) bits |= SND_PCM_ENABLE_INPUT;
                if (g_tx_hdr && g_tx_hdr->running) bits |= SND_PCM_ENABLE_OUTPUT;
                *ival = bits;
                return 0;
            }
            int bits = *ival;
            if (acc != O_RDONLY && g_tx_hdr) {
                if (bits & SND_PCM_ENABLE_OUTPUT) {
                    (void)control_stream(NEVA_AUDIO_DIR_PLAYBACK, NEVA_AUDIO_CMD_START);
                    kick_streams(1U << NEVA_AUDIO_DIR_PLAYBACK);
                } else {
                    (void)control_stream(NEVA_AUDIO_DIR_PLAYBACK, NEVA_AUDIO_CMD_STOP);
                }
            }
            if ((acc == O_RDONLY || acc == O_RDWR) && g_rx_hdr) {
                if (bits & SND_PCM_ENABLE_INPUT) {
                    (void)control_stream(NEVA_AUDIO_DIR_CAPTURE, NEVA_AUDIO_CMD_START);
                    kick_streams(1U << NEVA_AUDIO_DIR_CAPTURE);
                } else {
                    (void)control_stream(NEVA_AUDIO_DIR_CAPTURE, NEVA_AUDIO_CMD_STOP);
                }
            }
            return 0;
        }
        case SNDCTL_NR_GETOPTR: {
            SiltOssCountInfo* ci = (SiltOssCountInfo*)(uintptr_t)arg;
            if (!ci) return -EFAULT;
            if (!g_tx_hdr) return -EINVAL;
            uint64_t hw = __atomic_load_n(&g_tx_hdr->hw_played_bytes, __ATOMIC_ACQUIRE);
            uint32_t fsz = g_tx_hdr->period_bytes ? g_tx_hdr->period_bytes : 4096U;
            uint64_t delta = hw >= g_last_optr_bytes ? hw - g_last_optr_bytes : 0ULL;
            g_last_optr_bytes = hw;
            ci->bytes = (int)(hw & 0x7FFFFFFFULL);
            ci->blocks = (int)(delta / fsz);
            ci->ptr = (int)(hw % (g_tx_hdr->buffer_bytes ? g_tx_hdr->buffer_bytes : 16384U));
            return 0;
        }
        case SNDCTL_NR_GETIPTR: {
            SiltOssCountInfo* ci = (SiltOssCountInfo*)(uintptr_t)arg;
            if (!ci) return -EFAULT;
            if (!g_rx_hdr) return -EINVAL;
            uint64_t prod = __atomic_load_n(&g_rx_hdr->producer_bytes, __ATOMIC_ACQUIRE);
            uint32_t fsz = g_rx_hdr->period_bytes ? g_rx_hdr->period_bytes : 4096U;
            uint64_t delta = prod >= g_last_iptr_bytes ? prod - g_last_iptr_bytes : 0ULL;
            g_last_iptr_bytes = prod;
            ci->bytes = (int)(prod & 0x7FFFFFFFULL);
            ci->blocks = (int)(delta / fsz);
            ci->ptr = (int)(prod % (g_rx_hdr->buffer_bytes ? g_rx_hdr->buffer_bytes : 16384U));
            return 0;
        }
        default:
            return -EINVAL;
    }
}

int silt_sys_snd_poll_ready(SiltSysDesc* d, short events, short* revents_out,
                            int* waitable_out) {
    if (!d) return -EBADF;
    short rev = 0;
    if (d->kind == SILT_SYS_SND_STAT) {
        rev = (short)(events & POLLIN);
        if (revents_out) *revents_out = rev;
        if (waitable_out) *waitable_out = 0;
        return 0;
    }
    if (d->kind == SILT_SYS_SND_MIXER) {
        rev = (short)(events & (POLLIN | POLLOUT));
        if (revents_out) *revents_out = rev;
        if (waitable_out) *waitable_out = 0;
        return 0;
    }
    if (d->kind != SILT_SYS_SND_DSP) return -EBADF;

    int acc = d->status_flags & O_ACCMODE;
    if ((events & POLLOUT) && acc != O_RDONLY && g_tx_hdr) {
        uint32_t fsz = g_tx_hdr->period_bytes ? g_tx_hdr->period_bytes : 4096U;
        if (tx_free_bytes() >= fsz) rev |= POLLOUT;
    }
    if ((events & POLLIN) && (acc == O_RDONLY || acc == O_RDWR) && g_rx_hdr) {
        if (rx_avail_bytes() > 0U) rev |= POLLIN;
    }
    if (revents_out) *revents_out = rev;
    if (waitable_out) *waitable_out = 1;
    return 0;
}

uint32_t silt_sys_snd_dup_wait_event(void) {
    if (ensure_ready_event() < 0 || !g_audio_ready_event) {
        return NEVA_INVALID_HANDLE;
    }
    return sys_handle_dup(g_audio_ready_event, HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC);
}
