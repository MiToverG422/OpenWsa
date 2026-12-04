/*
 * OpenWSA Primary Audio HAL 3.0 (audio.primary.openwsa.so)
 * Clean-room open-source replacement for Microsoft /vendor/lib64/hw/audio.primary.windows.so.
 *
 * Implements the frozen AOSP libhardware AUDIO_DEVICE_API_VERSION_3_0 ABI and talks
 * directly to OpenWsaDeviceHost (RcmServer AudioOut / AudioIn / AudioControl) over
 * Linux AF_VSOCK — zero librcm.so, zero libapipipe.so, zero libprotobuf, zero Microsoft code.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ---- Android Bionic libc / liblog declarations (-ffreestanding -nostdlib) ---- */
typedef long ssize_t;
typedef uint32_t socklen_t;

struct timespec {
    long tv_sec;
    long tv_nsec;
};

#define CLOCK_MONOTONIC 1
#define AF_VSOCK        40
#define SOCK_STREAM     1
#define MSG_NOSIGNAL    0x4000
#define VMADDR_CID_HOST 2u
#define VMADDR_CID_ANY  ((uint32_t)-1)
#define VMADDR_PORT_ANY ((uint32_t)-1)

#define EINTR   4
#define ENOMEM  12
#define EINVAL  22
#define ENOSYS  38

struct sockaddr_vm_compat {
    uint16_t svm_family;
    uint16_t svm_reserved1;
    uint32_t svm_port;
    uint32_t svm_cid;
    uint8_t  svm_zero[4];
};

extern int __android_log_print(int prio, const char* tag, const char* fmt, ...);
extern void* calloc(size_t nmemb, size_t size);
extern void* malloc(size_t size);
extern void  free(void* ptr);
extern void* memcpy(void* dst, const void* src, size_t n);
extern void* memset(void* s, int c, size_t n);
extern size_t strlen(const char* s);
extern int   strcmp(const char* a, const char* b);
extern char* strdup(const char* s);
extern int   socket(int domain, int type, int protocol);
extern int   bind(int fd, const void* addr, socklen_t len);
extern int   listen(int fd, int backlog);
extern int   getsockname(int fd, void* addr, socklen_t* len);
extern int   connect(int fd, const void* addr, socklen_t len);
extern int   accept(int fd, void* addr, socklen_t* len);
extern ssize_t send(int fd, const void* buf, size_t len, int flags);
extern ssize_t recv(int fd, void* buf, size_t len, int flags);
extern int   close(int fd);
extern int   clock_gettime(int clk_id, struct timespec* tp);
extern int   nanosleep(const struct timespec* req, struct timespec* rem);
extern int*  __errno(void);
extern int   pthread_mutex_lock(void* m);
extern int   pthread_mutex_unlock(void* m);

#define LOG_TAG "OpenWsaAudioHal"
#define LOGI(...) __android_log_print(4, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(5, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(6, LOG_TAG, __VA_ARGS__)

/* ---- Frozen AOSP hardware.h + audio.h (AUDIO_DEVICE_API_VERSION_3_0) ABI ---- */
#define MAKE_TAG_CONSTANT(A,B,C,D) \
    (((uint32_t)(A) << 24) | ((uint32_t)(B) << 16) | ((uint32_t)(C) << 8) | ((uint32_t)(D)))
#define HARDWARE_MODULE_TAG MAKE_TAG_CONSTANT('H', 'W', 'M', 'T')
#define HARDWARE_DEVICE_TAG MAKE_TAG_CONSTANT('H', 'W', 'D', 'T')

#define AUDIO_MODULE_API_VERSION_0_1 0x0100u
#define AUDIO_DEVICE_API_VERSION_3_0 0x0300u

#define AUDIO_FORMAT_PCM_16_BIT      0x01u
#define AUDIO_CHANNEL_OUT_STEREO     0x03u
#define AUDIO_CHANNEL_IN_MONO        0x10u
#define AUDIO_CHANNEL_IN_STEREO      0x0Cu
#define AUDIO_DEVICE_OUT_SPEAKER     0x02u
#define AUDIO_DEVICE_IN_BUILTIN_MIC  0x80000004u

struct hw_module_t;
struct hw_device_t;

struct hw_module_methods_t {
    int (*open)(const struct hw_module_t* module, const char* id, struct hw_device_t** device);
};

struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char* id;
    const char* name;
    const char* author;
    struct hw_module_methods_t* methods;
    void* dso;
    uintptr_t reserved[32 - 7];
};

struct hw_device_t {
    uint32_t tag;
    uint32_t version;
    struct hw_module_t* module;
    uintptr_t reserved[12];
    int (*close)(struct hw_device_t* device);
};

struct audio_offload_info_t {
    uint16_t version;
    uint16_t size;
    uint32_t sample_rate;
    uint32_t channel_mask;
    uint32_t format;
    int32_t  stream_type;
    uint32_t bit_rate;
    int64_t  duration_us;
    bool     has_video;
    bool     is_streaming;
    uint32_t bit_width;
    uint32_t offload_buffer_size;
    int32_t  usage;
    int32_t  encapsulation_mode;
    int32_t  content_id;
    int32_t  sync_id;
};

struct audio_config {
    uint32_t sample_rate;
    uint32_t channel_mask;
    uint32_t format;
    struct audio_offload_info_t offload_info;
    uint32_t frame_count;
};

struct audio_stream {
    uint32_t (*get_sample_rate)(const struct audio_stream* stream);
    int      (*set_sample_rate)(struct audio_stream* stream, uint32_t rate);
    size_t   (*get_buffer_size)(const struct audio_stream* stream);
    uint32_t (*get_channels)(const struct audio_stream* stream);
    uint32_t (*get_format)(const struct audio_stream* stream);
    int      (*set_format)(struct audio_stream* stream, uint32_t format);
    int      (*standby)(struct audio_stream* stream);
    int      (*dump)(const struct audio_stream* stream, int fd);
    uint32_t (*get_device)(const struct audio_stream* stream);
    int      (*set_device)(struct audio_stream* stream, uint32_t device);
    int      (*set_parameters)(struct audio_stream* stream, const char* kv_pairs);
    char*    (*get_parameters)(const struct audio_stream* stream, const char* keys);
    int      (*add_audio_effect)(const struct audio_stream* stream, void* effect);
    int      (*remove_audio_effect)(const struct audio_stream* stream, void* effect);
};

struct audio_stream_out {
    struct audio_stream common;
    uint32_t (*get_latency)(const struct audio_stream_out* stream);
    int      (*set_volume)(struct audio_stream_out* stream, float left, float right);
    ssize_t  (*write)(struct audio_stream_out* stream, const void* buffer, size_t bytes);
    int      (*get_render_position)(const struct audio_stream_out* stream, uint32_t* dsp_frames);
    int      (*get_next_write_timestamp)(const struct audio_stream_out* stream, int64_t* timestamp);
    int      (*set_callback)(struct audio_stream_out* stream, void* callback, void* cookie);
    int      (*pause)(struct audio_stream_out* stream);
    int      (*resume)(struct audio_stream_out* stream);
    int      (*drain)(struct audio_stream_out* stream, int type);
    int      (*flush)(struct audio_stream_out* stream);
    int      (*get_presentation_position)(const struct audio_stream_out* stream,
                                          uint64_t* frames, struct timespec* timestamp);
    int      (*start)(const struct audio_stream_out* stream);
    int      (*stop)(const struct audio_stream_out* stream);
    int      (*create_mmap_buffer)(const struct audio_stream_out* stream, int32_t min_size, void* info);
    int      (*get_mmap_position)(const struct audio_stream_out* stream, void* pos);
    void     (*update_source_metadata)(struct audio_stream_out* stream, const void* meta);
    int      (*set_event_callback)(struct audio_stream_out* stream, void* cb, void* cookie);
    void     (*update_source_metadata_v7)(struct audio_stream_out* stream, const void* meta);
    int      (*get_dual_mono_mode)(struct audio_stream_out* stream, int* mode);
    int      (*set_dual_mono_mode)(struct audio_stream_out* stream, int mode);
    int      (*get_audio_description_mix_level)(struct audio_stream_out* stream, float* db);
    int      (*set_audio_description_mix_level)(struct audio_stream_out* stream, float db);
    int      (*get_playback_rate_parameters)(struct audio_stream_out* stream, void* rate);
    int      (*set_playback_rate_parameters)(struct audio_stream_out* stream, const void* rate);
    int      (*set_latency_mode)(struct audio_stream_out* stream, int mode);
    int      (*get_recommended_latency_modes)(struct audio_stream_out* stream, void* modes, size_t* n);
    int      (*set_latency_mode_callback)(struct audio_stream_out* stream, void* cb, void* cookie);
};

struct audio_stream_in {
    struct audio_stream common;
    int      (*set_gain)(struct audio_stream_in* stream, float gain);
    ssize_t  (*read)(struct audio_stream_in* stream, void* buffer, size_t bytes);
    uint32_t (*get_input_frames_lost)(struct audio_stream_in* stream);
    int      (*get_capture_position)(const struct audio_stream_in* stream, int64_t* frames, int64_t* time);
    int      (*start)(const struct audio_stream_in* stream);
    int      (*stop)(const struct audio_stream_in* stream);
    int      (*create_mmap_buffer)(const struct audio_stream_in* stream, int32_t min_size, void* info);
    int      (*get_mmap_position)(const struct audio_stream_in* stream, void* pos);
    int      (*get_active_microphones)(const struct audio_stream_in* stream, void* arr, size_t* n);
    int      (*set_microphone_direction)(const struct audio_stream_in* stream, int dir);
    int      (*set_microphone_field_dimension)(const struct audio_stream_in* stream, float zoom);
    void     (*update_sink_metadata)(struct audio_stream_in* stream, const void* meta);
    void     (*update_sink_metadata_v7)(struct audio_stream_in* stream, const void* meta);
};

struct audio_hw_device {
    struct hw_device_t common;
    uint32_t (*get_supported_devices)(const struct audio_hw_device* dev);
    int      (*init_check)(const struct audio_hw_device* dev);
    int      (*set_voice_volume)(struct audio_hw_device* dev, float volume);
    int      (*set_master_volume)(struct audio_hw_device* dev, float volume);
    int      (*get_master_volume)(struct audio_hw_device* dev, float* volume);
    int      (*set_mode)(struct audio_hw_device* dev, int mode);
    int      (*set_mic_mute)(struct audio_hw_device* dev, bool state);
    int      (*get_mic_mute)(const struct audio_hw_device* dev, bool* state);
    int      (*set_parameters)(struct audio_hw_device* dev, const char* kv_pairs);
    char*    (*get_parameters)(const struct audio_hw_device* dev, const char* keys);
    size_t   (*get_input_buffer_size)(const struct audio_hw_device* dev, const struct audio_config* config);
    int      (*open_output_stream)(struct audio_hw_device* dev, int handle, uint32_t devices,
                                   int flags, struct audio_config* config,
                                   struct audio_stream_out** stream_out, const char* address);
    void     (*close_output_stream)(struct audio_hw_device* dev, struct audio_stream_out* stream_out);
    int      (*open_input_stream)(struct audio_hw_device* dev, int handle, uint32_t devices,
                                  struct audio_config* config, struct audio_stream_in** stream_in,
                                  int flags, const char* address, int source);
    void     (*close_input_stream)(struct audio_hw_device* dev, struct audio_stream_in* stream_in);
    int      (*get_microphones)(const struct audio_hw_device* dev, void* arr, size_t* n);
    int      (*dump)(const struct audio_hw_device* dev, int fd);
    int      (*set_master_mute)(struct audio_hw_device* dev, bool mute);
    int      (*get_master_mute)(struct audio_hw_device* dev, bool* mute);
    int      (*create_audio_patch)(struct audio_hw_device* dev, unsigned int num_sources,
                                   const void* sources, unsigned int num_sinks,
                                   const void* sinks, int* handle);
    int      (*release_audio_patch)(struct audio_hw_device* dev, int handle);
    int      (*get_audio_port)(struct audio_hw_device* dev, void* port);
    int      (*set_audio_port_config)(struct audio_hw_device* dev, const void* config);
    int      (*add_device_effect)(struct audio_hw_device* dev, int device, void* effect);
    int      (*remove_device_effect)(struct audio_hw_device* dev, int device, void* effect);
    int      (*get_audio_port_v7)(struct audio_hw_device* dev, void* port);
    int      (*set_device_connected_state_v7)(struct audio_hw_device* dev, void* port, bool connected);
};

struct audio_module {
    struct hw_module_t common;
};

/* ---- Direct AF_VSOCK channel client to OpenWsaDeviceHost RcmServer (port 35002) ---- */
static const uint32_t kHostRcmControlPort = 35002u;

static int send_exact(int fd, const void* buf, size_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && *__errno() == EINTR) continue;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int recv_exact(int fd, void* buf, size_t len) {
    uint8_t* p = (uint8_t*)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n <= 0) {
            if (n < 0 && *__errno() == EINTR) continue;
            return -1;
        }
        got += (size_t)n;
    }
    return 0;
}

static int open_vsock_channel(const char* name, int* out_ctrl_fd) {
    int srv = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (srv < 0) return -1;

    struct sockaddr_vm_compat bind_sa;
    memset(&bind_sa, 0, sizeof(bind_sa));
    bind_sa.svm_family = AF_VSOCK;
    bind_sa.svm_cid    = VMADDR_CID_ANY;
    bind_sa.svm_port   = VMADDR_PORT_ANY;
    if (bind(srv, &bind_sa, sizeof(bind_sa)) != 0 || listen(srv, 4) != 0) {
        close(srv);
        return -1;
    }
    socklen_t slen = sizeof(bind_sa);
    if (getsockname(srv, &bind_sa, &slen) != 0) {
        close(srv);
        return -1;
    }

    int ctrl = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (ctrl < 0) {
        close(srv);
        return -1;
    }
    struct sockaddr_vm_compat host_sa;
    memset(&host_sa, 0, sizeof(host_sa));
    host_sa.svm_family = AF_VSOCK;
    host_sa.svm_cid    = VMADDR_CID_HOST;
    host_sa.svm_port   = kHostRcmControlPort;
    if (connect(ctrl, &host_sa, sizeof(host_sa)) != 0) {
        close(ctrl);
        close(srv);
        return -1;
    }

    uint32_t name_len = (uint32_t)strlen(name);
    uint32_t total_size = 24u + name_len + 1u;
    uint8_t pkt[96];
    uint32_t hdr[6] = { total_size, 1u, 0u, bind_sa.svm_port, name_len, 0u };
    memcpy(pkt, hdr, 24);
    memcpy(pkt + 24, name, name_len + 1);
    if (send_exact(ctrl, pkt, total_size) != 0) {
        close(ctrl);
        close(srv);
        return -1;
    }

    int ch = accept(srv, NULL, NULL);
    close(srv);
    if (ch < 0) {
        close(ctrl);
        return -1;
    }
    *out_ctrl_fd = ctrl;
    return ch;
}

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static void sleep_ns(int64_t ns) {
    if (ns <= 0) return;
    struct timespec req;
    req.tv_sec  = (long)(ns / 1000000000LL);
    req.tv_nsec = (long)(ns % 1000000000LL);
    nanosleep(&req, NULL);
}

/* ---- OpenWSA Audio Device / Streams ---- */
struct openwsa_audio_device {
    struct audio_hw_device dev;
    uint64_t lock[8];
    int ctrl_ch_fd;
    int ctrl_peer_fd;
    int out_ch_fd;
    int out_peer_fd;
    int in_ch_fd;
    int in_peer_fd;
    uint32_t ctrl_req_id;
    bool mic_mute;
    bool master_mute;
    float master_volume;
    int next_patch_handle;
};

struct openwsa_stream_out {
    struct audio_stream_out stream;
    struct openwsa_audio_device* adev;
    uint64_t lock[8];
    uint32_t sample_rate;
    uint32_t channel_mask;
    uint32_t format;
    size_t   buffer_frames;
    uint64_t written_frames;
    int64_t  next_write_ns;
    bool     standby;
};

struct openwsa_stream_in {
    struct audio_stream_in stream;
    struct openwsa_audio_device* adev;
    uint64_t lock[8];
    uint32_t sample_rate;
    uint32_t channel_mask;
    uint32_t format;
    size_t   buffer_frames;
    int64_t  read_frames;
    int64_t  next_read_ns;
    uint32_t cookie;
    bool     capturing;
};

static void send_audio_control(struct openwsa_audio_device* adev, uint8_t code) {
    pthread_mutex_lock(adev->lock);
    if (adev->ctrl_ch_fd < 0) {
        adev->ctrl_ch_fd = open_vsock_channel("AudioControl", &adev->ctrl_peer_fd);
    }
    if (adev->ctrl_ch_fd >= 0) {
        uint8_t id = (uint8_t)((++adev->ctrl_req_id) & 0x7Fu);
        if (id == 0) id = 1;
        /* [uint32 len=10] AudioControlMessage { 1:type=1, 2:id, 3:req{1:code, 2:0} } */
        uint8_t pkt[14] = {
            10, 0, 0, 0,
            0x08, 0x01, 0x10, id, 0x1A, 0x04, 0x08, code, 0x10, 0x00
        };
        if (send_exact(adev->ctrl_ch_fd, pkt, sizeof(pkt)) == 0) {
            uint32_t rlen = 0;
            uint8_t rbuf[64];
            if (recv_exact(adev->ctrl_ch_fd, &rlen, 4) != 0 || rlen > sizeof(rbuf) ||
                recv_exact(adev->ctrl_ch_fd, rbuf, rlen) != 0) {
                close(adev->ctrl_ch_fd); adev->ctrl_ch_fd = -1;
                if (adev->ctrl_peer_fd >= 0) { close(adev->ctrl_peer_fd); adev->ctrl_peer_fd = -1; }
            }
        } else {
            close(adev->ctrl_ch_fd); adev->ctrl_ch_fd = -1;
            if (adev->ctrl_peer_fd >= 0) { close(adev->ctrl_peer_fd); adev->ctrl_peer_fd = -1; }
        }
    }
    pthread_mutex_unlock(adev->lock);
}

/* ---- Output stream methods ---- */
static uint32_t out_get_sample_rate(const struct audio_stream* s) {
    return ((const struct openwsa_stream_out*)s)->sample_rate;
}
static int out_set_sample_rate(struct audio_stream* s, uint32_t r) { (void)s; (void)r; return -ENOSYS; }
static size_t out_get_buffer_size(const struct audio_stream* s) {
    return ((const struct openwsa_stream_out*)s)->buffer_frames * 4u; /* 2ch * 16bit */
}
static uint32_t out_get_channels(const struct audio_stream* s) {
    return ((const struct openwsa_stream_out*)s)->channel_mask;
}
static uint32_t out_get_format(const struct audio_stream* s) {
    return ((const struct openwsa_stream_out*)s)->format;
}
static int out_set_format(struct audio_stream* s, uint32_t f) { (void)s; (void)f; return -ENOSYS; }
static int out_standby(struct audio_stream* s) {
    struct openwsa_stream_out* out = (struct openwsa_stream_out*)s;
    pthread_mutex_lock(out->lock);
    out->standby = true;
    out->next_write_ns = 0;
    pthread_mutex_unlock(out->lock);
    return 0;
}
static int out_dump(const struct audio_stream* s, int fd) { (void)s; (void)fd; return 0; }
static uint32_t out_get_device(const struct audio_stream* s) { (void)s; return AUDIO_DEVICE_OUT_SPEAKER; }
static int out_set_device(struct audio_stream* s, uint32_t d) { (void)s; (void)d; return 0; }
static int out_set_parameters(struct audio_stream* s, const char* kv) { (void)s; (void)kv; return 0; }
static char* out_get_parameters(const struct audio_stream* s, const char* keys) {
    (void)s; (void)keys;
    return strdup("");
}
static int out_add_effect(const struct audio_stream* s, void* e) { (void)s; (void)e; return 0; }
static int out_rem_effect(const struct audio_stream* s, void* e) { (void)s; (void)e; return 0; }
static uint32_t out_get_latency(const struct audio_stream_out* s) { (void)s; return 20u; }
static int out_set_volume(struct audio_stream_out* s, float l, float r) {
    (void)s; (void)l; (void)r;
    return -ENOSYS; /* Let AudioFlinger apply exact per-stream + master volume scaling */
}
static int out_get_render_position(const struct audio_stream_out* s, uint32_t* dsp_frames) {
    const struct openwsa_stream_out* out = (const struct openwsa_stream_out*)s;
    if (!dsp_frames) return -EINVAL;
    *dsp_frames = (uint32_t)(out->written_frames & 0xFFFFFFFFu);
    return 0;
}
static int out_get_next_write_ts(const struct audio_stream_out* s, int64_t* ts) {
    (void)s; (void)ts; return -ENOSYS;
}
static int out_get_presentation_position(
    const struct audio_stream_out* s, uint64_t* frames, struct timespec* ts) {
    const struct openwsa_stream_out* out = (const struct openwsa_stream_out*)s;
    if (!frames || !ts) return -EINVAL;
    *frames = out->written_frames;
    clock_gettime(CLOCK_MONOTONIC, ts);
    return 0;
}

static ssize_t out_write(struct audio_stream_out* s, const void* buffer, size_t bytes) {
    struct openwsa_stream_out* out = (struct openwsa_stream_out*)s;
    if (!buffer || bytes == 0) return 0;

    pthread_mutex_lock(out->lock);
    struct openwsa_audio_device* adev = out->adev;

    /* Send AudioOut packet: [uint32 totalLen=12+bytes][uint32 msgType=1][uint32 res=0][uint32 bytes][pcm] */
    pthread_mutex_lock(adev->lock);
    if (adev->out_ch_fd < 0) {
        adev->out_ch_fd = open_vsock_channel("AudioOut", &adev->out_peer_fd);
        if (adev->out_ch_fd >= 0) {
            LOGI("Connected AudioOut direct AF_VSOCK channel");
        }
    }
    if (adev->out_ch_fd >= 0 && !adev->master_mute) {
        uint32_t hdr[4] = { (uint32_t)(12u + bytes), 1u, 0u, (uint32_t)bytes };
        if (send_exact(adev->out_ch_fd, hdr, sizeof(hdr)) != 0 ||
            send_exact(adev->out_ch_fd, buffer, bytes) != 0) {
            close(adev->out_ch_fd); adev->out_ch_fd = -1;
            if (adev->out_peer_fd >= 0) { close(adev->out_peer_fd); adev->out_peer_fd = -1; }
        }
    }
    pthread_mutex_unlock(adev->lock);

    /* Real-time pacing at 48kHz stereo 16-bit (4 bytes/frame) */
    uint64_t frames = bytes / 4u;
    out->written_frames += frames;
    out->standby = false;
    int64_t dur_ns = (int64_t)((frames * 1000000000ULL) / out->sample_rate);
    int64_t cur = now_ns();
    if (out->next_write_ns == 0 || cur > out->next_write_ns + 40000000LL) {
        out->next_write_ns = cur + dur_ns;
    } else {
        out->next_write_ns += dur_ns;
        int64_t wait_ns = out->next_write_ns - cur - 2000000LL; /* 2ms headroom */
        if (wait_ns > 0 && wait_ns < 50000000LL) {
            sleep_ns(wait_ns);
        }
    }
    pthread_mutex_unlock(out->lock);
    return (ssize_t)bytes;
}

/* ---- Input stream methods ---- */
static uint32_t in_get_sample_rate(const struct audio_stream* s) {
    return ((const struct openwsa_stream_in*)s)->sample_rate;
}
static int in_set_sample_rate(struct audio_stream* s, uint32_t r) { (void)s; (void)r; return -ENOSYS; }
static size_t in_get_buffer_size(const struct audio_stream* s) {
    const struct openwsa_stream_in* in = (const struct openwsa_stream_in*)s;
    size_t bpf = (in->channel_mask == AUDIO_CHANNEL_IN_STEREO) ? 4u : 2u;
    return in->buffer_frames * bpf;
}
static uint32_t in_get_channels(const struct audio_stream* s) {
    return ((const struct openwsa_stream_in*)s)->channel_mask;
}
static uint32_t in_get_format(const struct audio_stream* s) {
    return ((const struct openwsa_stream_in*)s)->format;
}
static int in_set_format(struct audio_stream* s, uint32_t f) { (void)s; (void)f; return -ENOSYS; }
static int in_standby(struct audio_stream* s) {
    struct openwsa_stream_in* in = (struct openwsa_stream_in*)s;
    pthread_mutex_lock(in->lock);
    if (in->capturing) {
        in->capturing = false;
        send_audio_control(in->adev, 16); /* StopInputCapture */
    }
    in->next_read_ns = 0;
    pthread_mutex_unlock(in->lock);
    return 0;
}
static int in_dump(const struct audio_stream* s, int fd) { (void)s; (void)fd; return 0; }
static uint32_t in_get_device(const struct audio_stream* s) { (void)s; return AUDIO_DEVICE_IN_BUILTIN_MIC; }
static int in_set_device(struct audio_stream* s, uint32_t d) { (void)s; (void)d; return 0; }
static int in_set_parameters(struct audio_stream* s, const char* kv) { (void)s; (void)kv; return 0; }
static char* in_get_parameters(const struct audio_stream* s, const char* keys) {
    (void)s; (void)keys;
    return strdup("");
}
static int in_add_effect(const struct audio_stream* s, void* e) { (void)s; (void)e; return 0; }
static int in_rem_effect(const struct audio_stream* s, void* e) { (void)s; (void)e; return 0; }
static int in_set_gain(struct audio_stream_in* s, float g) { (void)s; (void)g; return 0; }
static uint32_t in_get_frames_lost(struct audio_stream_in* s) { (void)s; return 0; }
static int in_get_capture_position(const struct audio_stream_in* s, int64_t* frames, int64_t* time) {
    const struct openwsa_stream_in* in = (const struct openwsa_stream_in*)s;
    if (!frames || !time) return -EINVAL;
    *frames = in->read_frames;
    *time = now_ns();
    return 0;
}

static ssize_t in_read(struct audio_stream_in* s, void* buffer, size_t bytes) {
    struct openwsa_stream_in* in = (struct openwsa_stream_in*)s;
    if (!buffer || bytes == 0) return 0;

    pthread_mutex_lock(in->lock);
    struct openwsa_audio_device* adev = in->adev;
    bool is_mono = (in->channel_mask != AUDIO_CHANNEL_IN_STEREO);
    size_t frames = is_mono ? (bytes / 2u) : (bytes / 4u);
    uint32_t host_bytes = (uint32_t)(frames * 4u); /* host AudioInHost always captures 48kHz stereo 16-bit */

    if (!in->capturing) {
        in->capturing = true;
        send_audio_control(adev, 15); /* StartInputCapture */
    }

    int got_host = 0;
    pthread_mutex_lock(adev->lock);
    if (adev->in_ch_fd < 0) {
        adev->in_ch_fd = open_vsock_channel("AudioIn", &adev->in_peer_fd);
    }
    if (adev->in_ch_fd >= 0 && host_bytes > 0 && host_bytes <= 262144u) {
        uint32_t req[5] = { 16u, 1u, 1u, host_bytes, ++in->cookie };
        if (send_exact(adev->in_ch_fd, req, sizeof(req)) == 0) {
            uint32_t resp_len = 0;
            uint32_t resp_hdr[4] = {0, 0, 0, 0};
            if (recv_exact(adev->in_ch_fd, &resp_len, 4) == 0 && resp_len >= 16u &&
                recv_exact(adev->in_ch_fd, resp_hdr, 16) == 0) {
                uint32_t pcm_len = resp_len - 16u;
                uint8_t* tmp = (uint8_t*)malloc(pcm_len ? pcm_len : 4u);
                if (tmp && (pcm_len == 0 || recv_exact(adev->in_ch_fd, tmp, pcm_len) == 0)) {
                    if (adev->mic_mute) {
                        memset(buffer, 0, bytes);
                    } else if (!is_mono) {
                        size_t cp = pcm_len < bytes ? pcm_len : bytes;
                        memcpy(buffer, tmp, cp);
                        if (cp < bytes) memset((uint8_t*)buffer + cp, 0, bytes - cp);
                    } else {
                        const int16_t* stereo = (const int16_t*)tmp;
                        int16_t* mono = (int16_t*)buffer;
                        size_t avail_frames = pcm_len / 4u;
                        for (size_t i = 0; i < frames; ++i) {
                            if (i < avail_frames) {
                                int32_t avg = ((int32_t)stereo[i * 2] + (int32_t)stereo[i * 2 + 1]) / 2;
                                mono[i] = (int16_t)avg;
                            } else {
                                mono[i] = 0;
                            }
                        }
                    }
                    got_host = 1;
                }
                free(tmp);
            } else {
                close(adev->in_ch_fd); adev->in_ch_fd = -1;
                if (adev->in_peer_fd >= 0) { close(adev->in_peer_fd); adev->in_peer_fd = -1; }
            }
        } else {
            close(adev->in_ch_fd); adev->in_ch_fd = -1;
            if (adev->in_peer_fd >= 0) { close(adev->in_peer_fd); adev->in_peer_fd = -1; }
        }
    }
    pthread_mutex_unlock(adev->lock);

    if (!got_host) {
        memset(buffer, 0, bytes);
        sleep_ns((int64_t)((frames * 1000000000ULL) / in->sample_rate));
    }
    in->read_frames += (int64_t)frames;
    pthread_mutex_unlock(in->lock);
    return (ssize_t)bytes;
}

/* ---- audio_hw_device methods ---- */
static uint32_t adev_get_supported_devices(const struct audio_hw_device* dev) {
    (void)dev;
    return AUDIO_DEVICE_OUT_SPEAKER | AUDIO_DEVICE_IN_BUILTIN_MIC;
}
static int adev_init_check(const struct audio_hw_device* dev) { (void)dev; return 0; }
static int adev_set_voice_volume(struct audio_hw_device* dev, float v) { (void)dev; (void)v; return 0; }
static int adev_set_master_volume(struct audio_hw_device* dev, float v) {
    ((struct openwsa_audio_device*)dev)->master_volume = v;
    return -ENOSYS;
}
static int adev_get_master_volume(struct audio_hw_device* dev, float* v) {
    if (!v) return -EINVAL;
    *v = ((struct openwsa_audio_device*)dev)->master_volume;
    return -ENOSYS;
}
static int adev_set_mode(struct audio_hw_device* dev, int mode) { (void)dev; (void)mode; return 0; }
static int adev_set_mic_mute(struct audio_hw_device* dev, bool state) {
    ((struct openwsa_audio_device*)dev)->mic_mute = state;
    return 0;
}
static int adev_get_mic_mute(const struct audio_hw_device* dev, bool* state) {
    if (!state) return -EINVAL;
    *state = ((const struct openwsa_audio_device*)dev)->mic_mute;
    return 0;
}
static int adev_set_parameters(struct audio_hw_device* dev, const char* kv) { (void)dev; (void)kv; return 0; }
static char* adev_get_parameters(const struct audio_hw_device* dev, const char* keys) {
    (void)dev; (void)keys;
    return strdup("");
}
static size_t adev_get_input_buffer_size(const struct audio_hw_device* dev, const struct audio_config* cfg) {
    (void)dev;
    size_t bpf = (cfg && cfg->channel_mask == AUDIO_CHANNEL_IN_STEREO) ? 4u : 2u;
    return 1024u * bpf;
}
static int adev_set_master_mute(struct audio_hw_device* dev, bool mute) {
    ((struct openwsa_audio_device*)dev)->master_mute = mute;
    return -ENOSYS;
}
static int adev_get_master_mute(struct audio_hw_device* dev, bool* mute) {
    if (!mute) return -EINVAL;
    *mute = ((struct openwsa_audio_device*)dev)->master_mute;
    return -ENOSYS;
}
static int adev_create_audio_patch(
    struct audio_hw_device* dev, unsigned int ns, const void* s,
    unsigned int nd, const void* d, int* handle) {
    (void)ns; (void)s; (void)nd; (void)d;
    struct openwsa_audio_device* adev = (struct openwsa_audio_device*)dev;
    if (handle) *handle = ++adev->next_patch_handle;
    return 0;
}
static int adev_release_audio_patch(struct audio_hw_device* dev, int handle) {
    (void)dev; (void)handle;
    return 0;
}
static int adev_get_audio_port(struct audio_hw_device* dev, void* port) {
    (void)dev; (void)port; return 0;
}
static int adev_set_audio_port_config(struct audio_hw_device* dev, const void* cfg) {
    (void)dev; (void)cfg; return 0;
}
static int adev_dump(const struct audio_hw_device* dev, int fd) { (void)dev; (void)fd; return 0; }

static int adev_open_output_stream(
    struct audio_hw_device* dev, int handle, uint32_t devices, int flags,
    struct audio_config* config, struct audio_stream_out** stream_out, const char* address) {
    (void)handle; (void)devices; (void)flags; (void)address;
    if (!stream_out) return -EINVAL;

    struct openwsa_stream_out* out = (struct openwsa_stream_out*)calloc(1, sizeof(*out));
    if (!out) return -ENOMEM;

    out->adev          = (struct openwsa_audio_device*)dev;
    out->sample_rate   = 48000u;
    out->channel_mask  = AUDIO_CHANNEL_OUT_STEREO;
    out->format        = AUDIO_FORMAT_PCM_16_BIT;
    out->buffer_frames = 960u; /* 20 ms @ 48kHz */
    out->standby       = true;

    if (config) {
        config->sample_rate  = out->sample_rate;
        config->channel_mask = out->channel_mask;
        config->format       = out->format;
        config->frame_count  = (uint32_t)out->buffer_frames;
    }

    out->stream.common.get_sample_rate     = out_get_sample_rate;
    out->stream.common.set_sample_rate     = out_set_sample_rate;
    out->stream.common.get_buffer_size     = out_get_buffer_size;
    out->stream.common.get_channels        = out_get_channels;
    out->stream.common.get_format          = out_get_format;
    out->stream.common.set_format          = out_set_format;
    out->stream.common.standby             = out_standby;
    out->stream.common.dump                = out_dump;
    out->stream.common.get_device          = out_get_device;
    out->stream.common.set_device          = out_set_device;
    out->stream.common.set_parameters      = out_set_parameters;
    out->stream.common.get_parameters      = out_get_parameters;
    out->stream.common.add_audio_effect    = out_add_effect;
    out->stream.common.remove_audio_effect = out_rem_effect;
    out->stream.get_latency                = out_get_latency;
    out->stream.set_volume                 = out_set_volume;
    out->stream.write                      = out_write;
    out->stream.get_render_position        = out_get_render_position;
    out->stream.get_next_write_timestamp   = out_get_next_write_ts;
    out->stream.get_presentation_position  = out_get_presentation_position;

    *stream_out = &out->stream;
    LOGI("Opened primary output stream (48kHz stereo PCM16, 960 frames)");
    return 0;
}

static void adev_close_output_stream(struct audio_hw_device* dev, struct audio_stream_out* s) {
    (void)dev;
    free(s);
}

static int adev_open_input_stream(
    struct audio_hw_device* dev, int handle, uint32_t devices, struct audio_config* config,
    struct audio_stream_in** stream_in, int flags, const char* address, int source) {
    (void)handle; (void)devices; (void)flags; (void)address; (void)source;
    if (!stream_in) return -EINVAL;

    struct openwsa_stream_in* in = (struct openwsa_stream_in*)calloc(1, sizeof(*in));
    if (!in) return -ENOMEM;

    in->adev          = (struct openwsa_audio_device*)dev;
    in->sample_rate   = 48000u;
    in->channel_mask  = (config && config->channel_mask == AUDIO_CHANNEL_IN_STEREO)
                            ? AUDIO_CHANNEL_IN_STEREO : AUDIO_CHANNEL_IN_MONO;
    in->format        = AUDIO_FORMAT_PCM_16_BIT;
    in->buffer_frames = 1024u;

    if (config) {
        config->sample_rate  = in->sample_rate;
        config->channel_mask = in->channel_mask;
        config->format       = in->format;
        config->frame_count  = (uint32_t)in->buffer_frames;
    }

    in->stream.common.get_sample_rate     = in_get_sample_rate;
    in->stream.common.set_sample_rate     = in_set_sample_rate;
    in->stream.common.get_buffer_size     = in_get_buffer_size;
    in->stream.common.get_channels        = in_get_channels;
    in->stream.common.get_format          = in_get_format;
    in->stream.common.set_format          = in_set_format;
    in->stream.common.standby             = in_standby;
    in->stream.common.dump                = in_dump;
    in->stream.common.get_device          = in_get_device;
    in->stream.common.set_device          = in_set_device;
    in->stream.common.set_parameters      = in_set_parameters;
    in->stream.common.get_parameters      = in_get_parameters;
    in->stream.common.add_audio_effect    = in_add_effect;
    in->stream.common.remove_audio_effect = in_rem_effect;
    in->stream.set_gain                   = in_set_gain;
    in->stream.read                       = in_read;
    in->stream.get_input_frames_lost      = in_get_frames_lost;
    in->stream.get_capture_position       = in_get_capture_position;

    *stream_in = &in->stream;
    LOGI("Opened primary input stream (48kHz chMask=0x%x PCM16)", in->channel_mask);
    return 0;
}

static void adev_close_input_stream(struct audio_hw_device* dev, struct audio_stream_in* s) {
    (void)dev;
    if (s) {
        in_standby(&s->common);
        free(s);
    }
}

static int adev_close(struct hw_device_t* device) {
    struct openwsa_audio_device* adev = (struct openwsa_audio_device*)device;
    if (adev) {
        if (adev->out_ch_fd   >= 0) close(adev->out_ch_fd);
        if (adev->out_peer_fd >= 0) close(adev->out_peer_fd);
        if (adev->in_ch_fd    >= 0) close(adev->in_ch_fd);
        if (adev->in_peer_fd  >= 0) close(adev->in_peer_fd);
        if (adev->ctrl_ch_fd  >= 0) close(adev->ctrl_ch_fd);
        if (adev->ctrl_peer_fd>= 0) close(adev->ctrl_peer_fd);
        free(adev);
    }
    return 0;
}

static int openwsa_adev_open(
    const struct hw_module_t* module, const char* name, struct hw_device_t** device) {
    if (!name || strcmp(name, "audio_hw_if") != 0 || !device) {
        return -EINVAL;
    }

    struct openwsa_audio_device* adev = (struct openwsa_audio_device*)calloc(1, sizeof(*adev));
    if (!adev) return -ENOMEM;

    adev->ctrl_ch_fd   = -1;
    adev->ctrl_peer_fd = -1;
    adev->out_ch_fd    = -1;
    adev->out_peer_fd  = -1;
    adev->in_ch_fd     = -1;
    adev->in_peer_fd   = -1;
    adev->master_volume = 1.0f;

    adev->dev.common.tag     = HARDWARE_DEVICE_TAG;
    adev->dev.common.version = AUDIO_DEVICE_API_VERSION_3_0;
    adev->dev.common.module  = (struct hw_module_t*)module;
    adev->dev.common.close   = adev_close;

    adev->dev.get_supported_devices = adev_get_supported_devices;
    adev->dev.init_check            = adev_init_check;
    adev->dev.set_voice_volume      = adev_set_voice_volume;
    adev->dev.set_master_volume     = adev_set_master_volume;
    adev->dev.get_master_volume     = adev_get_master_volume;
    adev->dev.set_mode              = adev_set_mode;
    adev->dev.set_mic_mute          = adev_set_mic_mute;
    adev->dev.get_mic_mute          = adev_get_mic_mute;
    adev->dev.set_parameters        = adev_set_parameters;
    adev->dev.get_parameters        = adev_get_parameters;
    adev->dev.get_input_buffer_size = adev_get_input_buffer_size;
    adev->dev.open_output_stream    = adev_open_output_stream;
    adev->dev.close_output_stream   = adev_close_output_stream;
    adev->dev.open_input_stream     = adev_open_input_stream;
    adev->dev.close_input_stream    = adev_close_input_stream;
    adev->dev.dump                  = adev_dump;
    adev->dev.set_master_mute       = adev_set_master_mute;
    adev->dev.get_master_mute       = adev_get_master_mute;
    adev->dev.create_audio_patch    = adev_create_audio_patch;
    adev->dev.release_audio_patch   = adev_release_audio_patch;
    adev->dev.get_audio_port        = adev_get_audio_port;
    adev->dev.set_audio_port_config = adev_set_audio_port_config;

    /* Pre-connect AudioControl + AudioOut + AudioIn channels on open */
    adev->ctrl_ch_fd = open_vsock_channel("AudioControl", &adev->ctrl_peer_fd);
    adev->out_ch_fd  = open_vsock_channel("AudioOut",     &adev->out_peer_fd);
    adev->in_ch_fd   = open_vsock_channel("AudioIn",      &adev->in_peer_fd);

    LOGI("OpenWSA open-source Audio HAL 3.0 initialized (ctrl=%d out=%d in=%d)",
         adev->ctrl_ch_fd >= 0 ? 1 : 0,
         adev->out_ch_fd  >= 0 ? 1 : 0,
         adev->in_ch_fd   >= 0 ? 1 : 0);

    *device = &adev->dev.common;
    return 0;
}

static struct hw_module_methods_t g_hal_module_methods = {
    .open = openwsa_adev_open,
};

__attribute__((visibility("default")))
struct audio_module HMI = {
    .common = {
        .tag                = HARDWARE_MODULE_TAG,
        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
        .hal_api_version    = 0,
        .id                 = "audio",
        .name               = "OpenWSA Primary Audio HAL",
        .author             = "OpenWSA Project",
        .methods            = &g_hal_module_methods,
    },
};
