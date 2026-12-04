/*
 * OpenWSA Clean-Room Android 15 Stable-C AIMapper V5 Passthrough HAL
 * Replaces Microsoft /vendor/lib{,64}/hw/android.hardware.graphics.mapper@4.0-impl.windows.so.
 *
 * Compiled for BOTH x86_64 (/vendor/lib64/hw/mapper.openwsa.so) and
 * i686 (/vendor/lib/hw/mapper.openwsa.so).
 * Links ONLY libc.so and liblog.so (ZERO HIDL, ZERO libdrm, ZERO libc++, ZERO libprotobuf).
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "openwsa_gralloc_common.h"

/* Minimal Bionic libc / POSIX declarations (freestanding build for x86_64 & i686) */
extern int    __android_log_print(int prio, const char* tag, const char* fmt, ...);
extern int    open(const char* pathname, int flags, ...);
extern int    close(int fd);
extern int    dup(int oldfd);
extern int    ioctl(int fd, unsigned long request, ...);
extern void*  mmap64(void* addr, size_t length, int prot, int flags, int fd, int64_t offset);
extern int    munmap(void* addr, size_t length);
extern void*  malloc(size_t size);
extern void*  calloc(size_t nmemb, size_t size);
extern void*  realloc(void* ptr, size_t size);
extern void   free(void* ptr);
extern void*  memcpy(void* dest, const void* src, size_t n);
extern void*  memset(void* s, int c, size_t n);
extern int    memcmp(const void* s1, const void* s2, size_t n);
extern int    strcmp(const char* s1, const char* s2);
extern size_t strlen(const char* s);
extern int    pthread_mutex_lock(void* m);
extern int    pthread_mutex_unlock(void* m);
extern int*   __errno(void);

struct pollfd {
    int   fd;
    short events;
    short revents;
};
extern int poll(struct pollfd* fds, unsigned long nfds, int timeout);

#define ANDROID_LOG_INFO  4
#define ANDROID_LOG_WARN  5
#define ANDROID_LOG_ERROR 6

#define O_RDWR     2
#define O_CLOEXEC  02000000
#define PROT_READ  1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_FAILED ((void*)(-1))
#define POLLIN     0x0001
#define EINTR      4
#define EAGAIN     11

#define LOG_TAG "OpenWsaMapper5"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN,  LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

/* ---- Stable-C AIMapper V5 ABI (exact match to Android 15 libui.so) ---- */
typedef int32_t AIMapper_Error;
#define AIMAPPER_ERROR_NONE           0
#define AIMAPPER_ERROR_BAD_DESCRIPTOR 1
#define AIMAPPER_ERROR_BAD_BUFFER     2
#define AIMAPPER_ERROR_BAD_VALUE      3
#define AIMAPPER_ERROR_NO_RESOURCES   5
#define AIMAPPER_ERROR_UNSUPPORTED    7

#define AIMAPPER_VERSION_5            5u

typedef struct native_handle {
    int version;
    int numFds;
    int numInts;
    int data[0];
} native_handle_t;
typedef const native_handle_t* buffer_handle_t;

typedef struct ARect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
} ARect;

typedef struct AIMapper_MetadataType {
    const char* name;
    int64_t     value;
} AIMapper_MetadataType;

typedef struct AIMapper_MetadataTypeDescription {
    AIMapper_MetadataType metadataType;
    const char*           description;
    bool                  isGettable;
    bool                  isSettable;
    uint8_t               reserved[32];
} AIMapper_MetadataTypeDescription;

typedef void (*AIMapper_DumpBufferCallback)(
    void* context, AIMapper_MetadataType metadataType, const void* value, size_t valueSize);
typedef void (*AIMapper_BeginDumpBufferCallback)(void* context);

typedef struct AIMapperV5 {
    AIMapper_Error (*importBuffer)(const native_handle_t* handle, buffer_handle_t* outBufferHandle);
    AIMapper_Error (*freeBuffer)(buffer_handle_t buffer);
    AIMapper_Error (*getTransportSize)(buffer_handle_t buffer, uint32_t* outNumFds, uint32_t* outNumInts);
    AIMapper_Error (*lock)(buffer_handle_t buffer, uint64_t cpuUsage, ARect accessRegion, int acquireFence, void** outData);
    AIMapper_Error (*unlock)(buffer_handle_t buffer, int* releaseFence);
    AIMapper_Error (*flushLockedBuffer)(buffer_handle_t buffer);
    AIMapper_Error (*rereadLockedBuffer)(buffer_handle_t buffer);
    int32_t        (*getMetadata)(buffer_handle_t buffer, AIMapper_MetadataType metadataType, void* outData, size_t outDataSize);
    int32_t        (*getStandardMetadata)(buffer_handle_t buffer, int64_t standardMetadataType, void* outData, size_t outDataSize);
    AIMapper_Error (*setMetadata)(buffer_handle_t buffer, AIMapper_MetadataType metadataType, const void* metadata, size_t metadataSize);
    AIMapper_Error (*setStandardMetadata)(buffer_handle_t buffer, int64_t standardMetadataType, const void* metadata, size_t metadataSize);
    AIMapper_Error (*listSupportedMetadataTypes)(const AIMapper_MetadataTypeDescription** outDescriptionList, size_t* outNumberOfDescriptions);
    AIMapper_Error (*dumpBuffer)(buffer_handle_t buffer, AIMapper_DumpBufferCallback dumpBufferCallback, void* context);
    AIMapper_Error (*dumpAllBuffers)(AIMapper_BeginDumpBufferCallback beginDumpCallback, AIMapper_DumpBufferCallback dumpBufferCallback, void* context);
    AIMapper_Error (*getReservedRegion)(buffer_handle_t buffer, void** outReservedRegion, uint64_t* outReservedSize);
} AIMapperV5;

typedef struct AIMapper {
    uint32_t   version;
    AIMapperV5 v5;
} AIMapper;

/* StandardMetadataType IDs (android.hardware.graphics.common.StandardMetadataType) */
#define SMT_BUFFER_ID              1
#define SMT_NAME                   2
#define SMT_WIDTH                  3
#define SMT_HEIGHT                 4
#define SMT_LAYER_COUNT            5
#define SMT_PIXEL_FORMAT_REQUESTED 6
#define SMT_PIXEL_FORMAT_FOURCC    7
#define SMT_PIXEL_FORMAT_MODIFIER  8
#define SMT_USAGE                  9
#define SMT_ALLOCATION_SIZE        10
#define SMT_PROTECTED_CONTENT      11
#define SMT_COMPRESSION            12
#define SMT_INTERLACED             13
#define SMT_CHROMA_SITING          14
#define SMT_PLANE_LAYOUTS          15
#define SMT_CROP                   16
#define SMT_DATASPACE              17
#define SMT_BLEND_MODE             18
#define SMT_STRIDE                 23

/* PlaneLayoutComponentType values (android.hardware.graphics.common.PlaneLayoutComponentType) */
#define PLCT_Y   (1LL << 0)   /* 1 */
#define PLCT_CB  (1LL << 1)   /* 2 */
#define PLCT_CR  (1LL << 2)   /* 4 */
#define PLCT_R   (1LL << 10)  /* 1024 */
#define PLCT_G   (1LL << 11)  /* 2048 */
#define PLCT_B   (1LL << 12)  /* 4096 */
#define PLCT_RAW (1LL << 20)  /* 1048576 */
#define PLCT_A   (1LL << 30)  /* 1073741824 */

static const char kSmtName[]         = "android.hardware.graphics.common.StandardMetadataType"; /* 53 bytes */
static const char kCompressionName[] = "android.hardware.graphics.common.Compression";          /* 44 bytes */
static const char kInterlacedName[]  = "android.hardware.graphics.common.Interlaced";           /* 43 bytes */
static const char kChromaName[]      = "android.hardware.graphics.common.ChromaSiting";         /* 45 bytes */
static const char kPlctName[]        = "android.hardware.graphics.common.PlaneLayoutComponentType"; /* 57 bytes */

/* ---- Process-local DRM fd & imported buffer table ---- */
static uint64_t g_drm_lock[8];
static int      g_drm_fd = -1;

static int drm_ioctl_retry(int fd, unsigned long req, void* arg) {
    int r;
    do {
        r = ioctl(fd, req, arg);
    } while (r == -1 && (*__errno() == EINTR || *__errno() == EAGAIN));
    return r;
}

static int get_drm_fd(void) {
    pthread_mutex_lock(g_drm_lock);
    if (g_drm_fd >= 0) {
        int fd = g_drm_fd;
        pthread_mutex_unlock(g_drm_lock);
        return fd;
    }
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        LOGE("open(/dev/dri/renderD128) failed errno=%d", *__errno());
        pthread_mutex_unlock(g_drm_lock);
        return -1;
    }
    struct drm_virtgpu_context_set_param param;
    param.param = 1ULL;
    param.value = 3ULL;
    struct drm_virtgpu_context_init cinit;
    cinit.num_params = 1;
    cinit.pad = 0;
    cinit.ctx_set_params = (uint64_t)(uintptr_t)&param;
    (void)drm_ioctl_retry(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &cinit);
    g_drm_fd = fd;
    pthread_mutex_unlock(g_drm_lock);
    return fd;
}

typedef struct buf_entry {
    wsa_gralloc_handle_t* handle;
    uint32_t              bo_handle;
    uint32_t              bo_size;
    void*                 mapped;
    void*                 encoder_readback;
    uint32_t              lock_count;
    uint64_t              locked_usage;
    int32_t               dataspace;
    int32_t               blend_mode;
    bool                  name_cached;
    uint32_t              name_len;
    char                  name[128];
} buf_entry_t;

static uint64_t     g_tbl_lock[8];
static buf_entry_t* g_entries = NULL;
static size_t       g_entry_count = 0;
static size_t       g_entry_cap = 0;

static bool is_valid_handle(const native_handle_t* nh) {
    if (!nh) return false;
    if (nh->numFds != 1 || nh->numInts != 21) return false;
    const wsa_gralloc_handle_t* h = (const wsa_gralloc_handle_t*)nh;
    return h->magic == WSA_GRALLOC_MAGIC;
}

/* Caller must hold g_tbl_lock */
static buf_entry_t* find_entry_locked(buffer_handle_t buf) {
    for (size_t i = 0; i < g_entry_count; ++i) {
        if ((buffer_handle_t)g_entries[i].handle == buf) {
            return &g_entries[i];
        }
    }
    return NULL;
}

static int virtgpu_wait(int drm_fd, uint32_t bo_handle) {
    struct drm_virtgpu_3d_wait w;
    w.handle = bo_handle;
    w.flags  = 0;
    return drm_ioctl_retry(drm_fd, DRM_IOCTL_VIRTGPU_WAIT, &w);
}

static int virtgpu_transfer_to_host(int drm_fd, uint32_t bo_handle) {
    struct drm_virtgpu_3d_transfer_to_host xfer;
    memset(&xfer, 0, sizeof(xfer));
    xfer.bo_handle = bo_handle;
    int r = drm_ioctl_retry(drm_fd, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &xfer);
    if (r == 0) virtgpu_wait(drm_fd, bo_handle);
    return r;
}

static int virtgpu_transfer_from_host(int drm_fd, uint32_t bo_handle) {
    virtgpu_wait(drm_fd, bo_handle);
    struct drm_virtgpu_3d_transfer_from_host xfer;
    memset(&xfer, 0, sizeof(xfer));
    xfer.bo_handle = bo_handle;
    int r = drm_ioctl_retry(drm_fd, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &xfer);
    if (r == 0) virtgpu_wait(drm_fd, bo_handle);
    return r;
}

/* Caller must hold g_tbl_lock */
static void* ensure_mapped_locked(buf_entry_t* e) {
    if (e->mapped) return e->mapped;
    int drm_fd = get_drm_fd();
    if (drm_fd < 0) return NULL;

    struct drm_virtgpu_map vmap;
    memset(&vmap, 0, sizeof(vmap));
    vmap.handle = e->bo_handle;
    if (drm_ioctl_retry(drm_fd, DRM_IOCTL_VIRTGPU_MAP, &vmap) != 0) {
        LOGE("VIRTGPU_MAP(bo=%u) failed errno=%d", e->bo_handle, *__errno());
        return NULL;
    }

    size_t sz = e->bo_size;
    if (sz == 0) {
        uint64_t need = (uint64_t)e->handle->nameOffset + (uint64_t)e->handle->nameSize;
        if (need == 0) need = 4096;
        sz = (size_t)((need + 4095ULL) & ~4095ULL);
        e->bo_size = (uint32_t)sz;
    }

    void* ptr = mmap64(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd, (int64_t)vmap.offset);
    if (ptr == MAP_FAILED) {
        LOGE("mmap64(bo=%u sz=%zu off=0x%llx) failed errno=%d",
             e->bo_handle, sz, (unsigned long long)vmap.offset, *__errno());
        return NULL;
    }
    e->mapped = ptr;
    return ptr;
}

/* ---- AIMapper V5 Implementation ---- */

static AIMapper_Error m5_importBuffer(const native_handle_t* handle, buffer_handle_t* outBufferHandle) {
    if (!outBufferHandle || !is_valid_handle(handle)) return AIMAPPER_ERROR_BAD_BUFFER;
    const wsa_gralloc_handle_t* src = (const wsa_gralloc_handle_t*)handle;

    int drm_fd = get_drm_fd();
    if (drm_fd < 0) return AIMAPPER_ERROR_NO_RESOURCES;

    int dup_fd = dup(src->fd);
    if (dup_fd < 0) {
        LOGE("importBuffer: dup(fd=%d) failed errno=%d", src->fd, *__errno());
        return AIMAPPER_ERROR_NO_RESOURCES;
    }

    struct drm_prime_handle ph;
    ph.handle = 0;
    ph.flags  = 0;
    ph.fd     = dup_fd;
    if (drm_ioctl_retry(drm_fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph) != 0) {
        LOGE("importBuffer: PRIME_FD_TO_HANDLE(fd=%d) failed errno=%d", dup_fd, *__errno());
        close(dup_fd);
        return AIMAPPER_ERROR_NO_RESOURCES;
    }

    struct drm_virtgpu_resource_info rinfo;
    memset(&rinfo, 0, sizeof(rinfo));
    rinfo.bo_handle = ph.handle;
    if (drm_ioctl_retry(drm_fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &rinfo) != 0) {
        LOGW("importBuffer: RESOURCE_INFO(bo=%u) errno=%d (using handle size)", ph.handle, *__errno());
        uint64_t need = (uint64_t)src->nameOffset + (uint64_t)src->nameSize;
        if (need == 0) need = 4096;
        rinfo.size = (uint32_t)((need + 4095ULL) & ~4095ULL);
    }

    wsa_gralloc_handle_t* copy = (wsa_gralloc_handle_t*)malloc(sizeof(wsa_gralloc_handle_t));
    if (!copy) {
        struct drm_gem_close gc = { ph.handle, 0 };
        drm_ioctl_retry(drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
        close(dup_fd);
        return AIMAPPER_ERROR_NO_RESOURCES;
    }
    memcpy(copy, src, sizeof(wsa_gralloc_handle_t));
    copy->fd = dup_fd;

    pthread_mutex_lock(g_tbl_lock);
    if (g_entry_count == g_entry_cap) {
        size_t new_cap = g_entry_cap ? g_entry_cap * 2 : 64;
        buf_entry_t* new_arr = (buf_entry_t*)realloc(g_entries, new_cap * sizeof(buf_entry_t));
        if (!new_arr) {
            pthread_mutex_unlock(g_tbl_lock);
            free(copy);
            struct drm_gem_close gc = { ph.handle, 0 };
            drm_ioctl_retry(drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
            close(dup_fd);
            return AIMAPPER_ERROR_NO_RESOURCES;
        }
        g_entries = new_arr;
        g_entry_cap = new_cap;
    }
    buf_entry_t* e = &g_entries[g_entry_count++];
    memset(e, 0, sizeof(*e));
    e->handle    = copy;
    e->bo_handle = ph.handle;
    e->bo_size   = rinfo.size;
    pthread_mutex_unlock(g_tbl_lock);

    *outBufferHandle = (buffer_handle_t)copy;
    return AIMAPPER_ERROR_NONE;
}

static AIMapper_Error m5_freeBuffer(buffer_handle_t buffer) {
    if (!is_valid_handle(buffer)) return AIMAPPER_ERROR_BAD_BUFFER;

    buf_entry_t removed;
    bool found = false;

    pthread_mutex_lock(g_tbl_lock);
    for (size_t i = 0; i < g_entry_count; ++i) {
        if ((buffer_handle_t)g_entries[i].handle == buffer) {
            removed = g_entries[i];
            g_entries[i] = g_entries[--g_entry_count];
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(g_tbl_lock);

    if (!found) return AIMAPPER_ERROR_BAD_BUFFER;

    if (removed.mapped && removed.bo_size > 0) {
        munmap(removed.mapped, removed.bo_size);
    }
    int drm_fd = get_drm_fd();
    if (drm_fd >= 0 && removed.bo_handle != 0) {
        struct drm_gem_close gc = { removed.bo_handle, 0 };
        drm_ioctl_retry(drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
    }
    if (removed.handle->fd >= 0) {
        close(removed.handle->fd);
    }
    free(removed.handle);
    free(removed.encoder_readback);
    return AIMAPPER_ERROR_NONE;
}

static AIMapper_Error m5_getTransportSize(buffer_handle_t buffer, uint32_t* outNumFds, uint32_t* outNumInts) {
    if (!is_valid_handle(buffer) || !outNumFds || !outNumInts) return AIMAPPER_ERROR_BAD_BUFFER;
    *outNumFds  = 1u;
    *outNumInts = 21u;
    return AIMAPPER_ERROR_NONE;
}

#ifdef __x86_64__
static bool is_encoder_read(const wsa_gralloc_handle_t* h, uint64_t cpu_usage) {
    uint32_t stride = h->stride ? h->stride : h->width;
    return (h->usage & 0x10000u /* VIDEO_ENCODER */) && !(cpu_usage & 0xf0u) &&
           (h->format == HAL_PF_RGBA_8888 || h->format == HAL_PF_RGBX_8888) &&
           h->width && h->height && stride >= h->width &&
           (uint64_t)stride * h->height <= h->pixelBufSize / 4u;
}

/* The encoder repeatedly reads RGB components from a Hyper-V MMIO mapping.
 * Stream each aligned cache line once into ordinary RAM before color conversion.
 * Android's x86_64 ABI includes SSE4.1. mmap supplies a page-aligned source. */
__attribute__((target("sse4.1")))
static void copy_encoder_pixels(buf_entry_t* e) {
    typedef long long vector128 __attribute__((vector_size(16)));
    const char* src = e->mapped;
    char* dst = e->encoder_readback;
    size_t bytes = e->handle->pixelBufSize;
    size_t offset = 0;
    for (; offset + sizeof(vector128) <= bytes; offset += sizeof(vector128)) {
        vector128 block = __builtin_nontemporal_load((const vector128*)(src + offset));
        __builtin_memcpy(dst + offset, &block, sizeof(block));
    }
    memcpy(dst + offset, src + offset, bytes - offset);
}
#endif

static AIMapper_Error m5_lock(
    buffer_handle_t buffer, uint64_t cpuUsage, ARect accessRegion, int acquireFence, void** outData) {
    /* AIMapper V5 contract: lock always takes ownership of acquireFence */
    if (acquireFence >= 0) {
        struct pollfd pfd;
        pfd.fd = acquireFence;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int r;
        do {
            r = poll(&pfd, 1, -1);
        } while (r == -1 && *__errno() == EINTR);
        close(acquireFence);
    }

    if (!outData || !is_valid_handle(buffer)) return AIMAPPER_ERROR_BAD_BUFFER;

    int drm_fd = get_drm_fd();
    if (drm_fd < 0) return AIMAPPER_ERROR_NO_RESOURCES;

    uint32_t bo_handle = 0;
    void* ptr = NULL;

    pthread_mutex_lock(g_tbl_lock);
    buf_entry_t* e = find_entry_locked(buffer);
    if (!e) {
        pthread_mutex_unlock(g_tbl_lock);
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    ptr = ensure_mapped_locked(e);
    if (!ptr) {
        pthread_mutex_unlock(g_tbl_lock);
        return AIMAPPER_ERROR_NO_RESOURCES;
    }
    bo_handle = e->bo_handle;
    e->lock_count++;
    e->locked_usage |= cpuUsage;
    e->handle->lockedUsage = (uint32_t)(e->locked_usage & 0xFFFFFFFFULL);
    e->handle->lockLeft    = accessRegion.left;
    e->handle->lockTop     = accessRegion.top;
    e->handle->lockWidth   = accessRegion.right - accessRegion.left;
    e->handle->lockHeight  = accessRegion.bottom - accessRegion.top;
    pthread_mutex_unlock(g_tbl_lock);

    if ((cpuUsage & 0x0FULL) != 0ULL) {
        virtgpu_transfer_from_host(drm_fd, bo_handle);
#ifdef __x86_64__
        const wsa_gralloc_handle_t* h = (const wsa_gralloc_handle_t*)buffer;
        if (is_encoder_read(h, cpuUsage)) {
            pthread_mutex_lock(g_tbl_lock);
            e = find_entry_locked(buffer);
            if (e && !(e->locked_usage & 0xf0u) && h->pixelBufSize && h->pixelBufSize <= e->bo_size) {
                if (!e->encoder_readback && e->lock_count == 1) {
                    e->encoder_readback = malloc(h->pixelBufSize);
                    if (e->encoder_readback) copy_encoder_pixels(e);
                }
                if (e->encoder_readback) ptr = e->encoder_readback;
            }
            pthread_mutex_unlock(g_tbl_lock);
        }
#endif
    }

    *outData = ptr;
    return AIMAPPER_ERROR_NONE;
}

static AIMapper_Error m5_unlock(buffer_handle_t buffer, int* releaseFence) {
    if (releaseFence) *releaseFence = -1;
    if (!is_valid_handle(buffer)) return AIMAPPER_ERROR_BAD_BUFFER;

    int drm_fd = get_drm_fd();
    uint32_t bo_handle = 0;
    bool need_flush = false;

    pthread_mutex_lock(g_tbl_lock);
    buf_entry_t* e = find_entry_locked(buffer);
    if (!e) {
        pthread_mutex_unlock(g_tbl_lock);
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    bo_handle = e->bo_handle;
    need_flush = ((e->locked_usage & 0xF0ULL) != 0ULL);
    if (e->lock_count > 0) e->lock_count--;
    if (e->lock_count == 0) {
        free(e->encoder_readback);
        e->encoder_readback = NULL;
        e->locked_usage = 0;
        e->handle->lockedUsage = 0;
        e->handle->lockLeft = e->handle->lockTop = e->handle->lockWidth = e->handle->lockHeight = 0;
    }
    pthread_mutex_unlock(g_tbl_lock);

    if (need_flush && drm_fd >= 0) {
        virtgpu_transfer_to_host(drm_fd, bo_handle);
    }
    return AIMAPPER_ERROR_NONE;
}

static AIMapper_Error m5_flushLockedBuffer(buffer_handle_t buffer) {
    if (!is_valid_handle(buffer)) return AIMAPPER_ERROR_BAD_BUFFER;
    int drm_fd = get_drm_fd();
    if (drm_fd < 0) return AIMAPPER_ERROR_NO_RESOURCES;

    pthread_mutex_lock(g_tbl_lock);
    buf_entry_t* e = find_entry_locked(buffer);
    uint32_t bo = e ? e->bo_handle : 0;
    pthread_mutex_unlock(g_tbl_lock);
    if (!bo) return AIMAPPER_ERROR_BAD_BUFFER;

    virtgpu_transfer_to_host(drm_fd, bo);
    return AIMAPPER_ERROR_NONE;
}

static AIMapper_Error m5_rereadLockedBuffer(buffer_handle_t buffer) {
    if (!is_valid_handle(buffer)) return AIMAPPER_ERROR_BAD_BUFFER;
    int drm_fd = get_drm_fd();
    if (drm_fd < 0) return AIMAPPER_ERROR_NO_RESOURCES;

    pthread_mutex_lock(g_tbl_lock);
    buf_entry_t* e = find_entry_locked(buffer);
    uint32_t bo = e ? e->bo_handle : 0;
    pthread_mutex_unlock(g_tbl_lock);
    if (!bo) return AIMAPPER_ERROR_BAD_BUFFER;

    virtgpu_transfer_from_host(drm_fd, bo);
#ifdef __x86_64__
    pthread_mutex_lock(g_tbl_lock);
    e = find_entry_locked(buffer);
    if (e && e->encoder_readback) copy_encoder_pixels(e);
    pthread_mutex_unlock(g_tbl_lock);
#endif
    return AIMAPPER_ERROR_NONE;
}

/* ---- Gralloc4/5 StandardMetadata Binary Wire Encoder ---- */
typedef struct {
    uint8_t* dst;
    size_t   cap;
    size_t   pos;
} mwriter_t;

static void mw_bytes(mwriter_t* w, const void* src, size_t n) {
    if (w->dst && w->pos + n <= w->cap) {
        memcpy(w->dst + w->pos, src, n);
    }
    w->pos += n;
}
static void mw_u32(mwriter_t* w, uint32_t v) { mw_bytes(w, &v, 4); }
static void mw_i32(mwriter_t* w, int32_t v)  { mw_bytes(w, &v, 4); }
static void mw_u64(mwriter_t* w, uint64_t v) { mw_bytes(w, &v, 8); }
static void mw_i64(mwriter_t* w, int64_t v)  { mw_bytes(w, &v, 8); }
static void mw_str(mwriter_t* w, const char* s, size_t len) {
    mw_i64(w, (int64_t)len);
    if (len > 0) mw_bytes(w, s, len);
}
static void mw_ext_type(mwriter_t* w, const char* name, size_t name_len, int64_t value) {
    mw_str(w, name, name_len);
    mw_i64(w, value);
}
static void mw_smt_header(mwriter_t* w, int64_t smt_id) {
    mw_ext_type(w, kSmtName, sizeof(kSmtName) - 1, smt_id);
}

typedef struct {
    int64_t type;
    int64_t offset_bits;
    int64_t size_bits;
} comp_def_t;

static void mw_plane(mwriter_t* w,
                     const comp_def_t* comps, int ncomps,
                     int64_t offset_bytes, int64_t sample_inc_bits,
                     int64_t stride_bytes, int64_t width_samples, int64_t height_samples,
                     int64_t total_bytes, int64_t h_sub, int64_t v_sub) {
    mw_i64(w, ncomps);
    for (int i = 0; i < ncomps; ++i) {
        mw_ext_type(w, kPlctName, sizeof(kPlctName) - 1, comps[i].type);
        mw_i64(w, comps[i].offset_bits);
        mw_i64(w, comps[i].size_bits);
    }
    mw_i64(w, offset_bytes);
    mw_i64(w, sample_inc_bits);
    mw_i64(w, stride_bytes);
    mw_i64(w, width_samples);
    mw_i64(w, height_samples);
    mw_i64(w, total_bytes);
    mw_i64(w, h_sub);
    mw_i64(w, v_sub);
}

static void encode_plane_layouts(mwriter_t* w, const wsa_gralloc_handle_t* h) {
    int64_t width  = h->width;
    int64_t height = h->height;
    int64_t stride_px = h->stride ? h->stride : h->width;

    switch (h->format) {
        case HAL_PF_RGBA_8888: {
            const comp_def_t c[4] = { {PLCT_R,0,8}, {PLCT_G,8,8}, {PLCT_B,16,8}, {PLCT_A,24,8} };
            mw_i64(w, 1);
            mw_plane(w, c, 4, 0, 32, stride_px * 4, width, height, stride_px * 4 * height, 1, 1);
            return;
        }
        case HAL_PF_RGBX_8888: {
            const comp_def_t c[3] = { {PLCT_R,0,8}, {PLCT_G,8,8}, {PLCT_B,16,8} };
            mw_i64(w, 1);
            mw_plane(w, c, 3, 0, 32, stride_px * 4, width, height, stride_px * 4 * height, 1, 1);
            return;
        }
        case HAL_PF_BGRA_8888: {
            const comp_def_t c[4] = { {PLCT_B,0,8}, {PLCT_G,8,8}, {PLCT_R,16,8}, {PLCT_A,24,8} };
            mw_i64(w, 1);
            mw_plane(w, c, 4, 0, 32, stride_px * 4, width, height, stride_px * 4 * height, 1, 1);
            return;
        }
        case HAL_PF_RGB_888: {
            const comp_def_t c[3] = { {PLCT_R,0,8}, {PLCT_G,8,8}, {PLCT_B,16,8} };
            mw_i64(w, 1);
            mw_plane(w, c, 3, 0, 24, stride_px * 3, width, height, stride_px * 3 * height, 1, 1);
            return;
        }
        case HAL_PF_RGB_565: {
            const comp_def_t c[3] = { {PLCT_R,11,5}, {PLCT_G,5,6}, {PLCT_B,0,5} };
            mw_i64(w, 1);
            mw_plane(w, c, 3, 0, 16, stride_px * 2, width, height, stride_px * 2 * height, 1, 1);
            return;
        }
        case HAL_PF_RGBA_FP16: {
            const comp_def_t c[4] = { {PLCT_R,0,16}, {PLCT_G,16,16}, {PLCT_B,32,16}, {PLCT_A,48,16} };
            mw_i64(w, 1);
            mw_plane(w, c, 4, 0, 64, stride_px * 8, width, height, stride_px * 8 * height, 1, 1);
            return;
        }
        case HAL_PF_RGBA_1010102: {
            const comp_def_t c[4] = { {PLCT_R,0,10}, {PLCT_G,10,10}, {PLCT_B,20,10}, {PLCT_A,30,2} };
            mw_i64(w, 1);
            mw_plane(w, c, 4, 0, 32, stride_px * 4, width, height, stride_px * 4 * height, 1, 1);
            return;
        }
        case HAL_PF_YCbCr_420_888: {
            /* Planar I420: Y then Cb (U) then Cr (V) */
            int64_t y_stride = stride_px;
            int64_t y_size   = y_stride * height;
            int64_t c_stride = y_stride >> 1;
            int64_t cw = width >> 1;
            int64_t ch = height >> 1;
            int64_t c_size = c_stride * ch;
            const comp_def_t cy[1]  = { {PLCT_Y,  0, 8} };
            const comp_def_t ccb[1] = { {PLCT_CB, 0, 8} };
            const comp_def_t ccr[1] = { {PLCT_CR, 0, 8} };
            mw_i64(w, 3);
            mw_plane(w, cy,  1, 0,               8, y_stride, width, height, y_size, 1, 1);
            mw_plane(w, ccb, 1, y_size,          8, c_stride, cw,    ch,     c_size, 2, 2);
            mw_plane(w, ccr, 1, y_size + c_size, 8, c_stride, cw,    ch,     c_size, 2, 2);
            return;
        }
        case HAL_PF_YV12: {
            /* Planar YV12: Y then Cr (V) then Cb (U), 16-byte aligned chroma stride */
            int64_t y_stride = (stride_px + 15) & ~15LL;
            int64_t y_size   = y_stride * height;
            int64_t c_stride = ((y_stride >> 1) + 15) & ~15LL;
            int64_t cw = width >> 1;
            int64_t ch = height >> 1;
            int64_t c_size = c_stride * ch;
            const comp_def_t cy[1]  = { {PLCT_Y,  0, 8} };
            const comp_def_t ccr[1] = { {PLCT_CR, 0, 8} };
            const comp_def_t ccb[1] = { {PLCT_CB, 0, 8} };
            mw_i64(w, 3);
            mw_plane(w, cy,  1, 0,               8, y_stride, width, height, y_size, 1, 1);
            mw_plane(w, ccr, 1, y_size,          8, c_stride, cw,    ch,     c_size, 2, 2);
            mw_plane(w, ccb, 1, y_size + c_size, 8, c_stride, cw,    ch,     c_size, 2, 2);
            return;
        }
        case HAL_PF_YCrCb_420_SP: {
            /* Semi-planar NV21: Y plane + interleaved Cr/Cb plane */
            int64_t y_stride = stride_px;
            int64_t y_size   = y_stride * height;
            int64_t cw = width >> 1;
            int64_t ch = height >> 1;
            const comp_def_t cy[1]   = { {PLCT_Y, 0, 8} };
            const comp_def_t cvu[2]  = { {PLCT_CR, 0, 8}, {PLCT_CB, 8, 8} };
            mw_i64(w, 2);
            mw_plane(w, cy,  1, 0,      8,  y_stride, width, height, y_size,      1, 1);
            mw_plane(w, cvu, 2, y_size, 16, y_stride, cw,    ch,     y_stride*ch, 2, 2);
            return;
        }
        case HAL_PF_Y16: {
            const comp_def_t c[1] = { {PLCT_Y, 0, 16} };
            mw_i64(w, 1);
            mw_plane(w, c, 1, 0, 16, stride_px * 2, width, height, stride_px * 2 * height, 1, 1);
            return;
        }
        default: {
            /* BLOB or RAW */
            const comp_def_t c[1] = { {PLCT_RAW, 0, 8} };
            mw_i64(w, 1);
            mw_plane(w, c, 1, 0, 8, stride_px, width, height, h->pixelBufSize, 1, 1);
            return;
        }
    }
}

static int32_t m5_getStandardMetadata(
    buffer_handle_t buffer, int64_t standardMetadataType, void* outData, size_t outDataSize) {
    if (!is_valid_handle(buffer)) return -AIMAPPER_ERROR_BAD_BUFFER;
    const wsa_gralloc_handle_t* h = (const wsa_gralloc_handle_t*)buffer;

    mwriter_t w;
    w.dst = (uint8_t*)outData;
    w.cap = outDataSize;
    w.pos = 0;

    switch (standardMetadataType) {
        case SMT_BUFFER_ID:
            mw_smt_header(&w, SMT_BUFFER_ID);
            mw_u64(&w, (uint64_t)h->hostHandle);
            return (int32_t)w.pos;

        case SMT_NAME: {
            char name_buf[128];
            uint32_t nlen = 0;
            pthread_mutex_lock(g_tbl_lock);
            buf_entry_t* e = find_entry_locked(buffer);
            if (e) {
                if (!e->name_cached) {
                    const uint32_t size = h->nameSize;
                    const uint32_t offset = h->nameOffset;
                    if (size > 0 && size <= sizeof(e->name)) {
                        const volatile uint8_t* ptr = ensure_mapped_locked(e);
                        if (ptr && (uint64_t)offset + size <= e->bo_size) {
                            // Virtio GPU host-visible memory can require scalar MMIO reads.
                            for (uint32_t i = 0; i < size; ++i) {
                                e->name[i] = (char)ptr[(size_t)offset + i];
                            }
                            e->name_len = size;
                        }
                    }
                    e->name_cached = true;
                }
                nlen = e->name_len;
                if (nlen > 0) memcpy(name_buf, e->name, nlen);
            }
            pthread_mutex_unlock(g_tbl_lock);
            mw_smt_header(&w, SMT_NAME);
            mw_str(&w, name_buf, nlen);
            return (int32_t)w.pos;
        }

        case SMT_WIDTH:
            mw_smt_header(&w, SMT_WIDTH);
            mw_u64(&w, (uint64_t)h->width);
            return (int32_t)w.pos;

        case SMT_HEIGHT:
            mw_smt_header(&w, SMT_HEIGHT);
            mw_u64(&w, (uint64_t)h->height);
            return (int32_t)w.pos;

        case SMT_LAYER_COUNT:
            mw_smt_header(&w, SMT_LAYER_COUNT);
            mw_u64(&w, 1ULL);
            return (int32_t)w.pos;

        case SMT_PIXEL_FORMAT_REQUESTED:
            mw_smt_header(&w, SMT_PIXEL_FORMAT_REQUESTED);
            mw_i32(&w, (int32_t)h->format);
            return (int32_t)w.pos;

        case SMT_PIXEL_FORMAT_FOURCC:
            mw_smt_header(&w, SMT_PIXEL_FORMAT_FOURCC);
            mw_u32(&w, openwsa_drm_fourcc_from_hal(h->format));
            return (int32_t)w.pos;

        case SMT_PIXEL_FORMAT_MODIFIER:
            mw_smt_header(&w, SMT_PIXEL_FORMAT_MODIFIER);
            mw_u64(&w, 0ULL);
            return (int32_t)w.pos;

        case SMT_USAGE:
            mw_smt_header(&w, SMT_USAGE);
            mw_u64(&w, (uint64_t)h->usage);
            return (int32_t)w.pos;

        case SMT_ALLOCATION_SIZE:
            mw_smt_header(&w, SMT_ALLOCATION_SIZE);
            mw_u64(&w, (uint64_t)h->pixelBufSize);
            return (int32_t)w.pos;

        case SMT_PROTECTED_CONTENT:
            mw_smt_header(&w, SMT_PROTECTED_CONTENT);
            mw_u64(&w, 0ULL);
            return (int32_t)w.pos;

        case SMT_COMPRESSION:
            mw_smt_header(&w, SMT_COMPRESSION);
            mw_ext_type(&w, kCompressionName, sizeof(kCompressionName) - 1, 0);
            return (int32_t)w.pos;

        case SMT_INTERLACED:
            mw_smt_header(&w, SMT_INTERLACED);
            mw_ext_type(&w, kInterlacedName, sizeof(kInterlacedName) - 1, 0);
            return (int32_t)w.pos;

        case SMT_CHROMA_SITING:
            mw_smt_header(&w, SMT_CHROMA_SITING);
            mw_ext_type(&w, kChromaName, sizeof(kChromaName) - 1, 0);
            return (int32_t)w.pos;

        case SMT_PLANE_LAYOUTS:
            mw_smt_header(&w, SMT_PLANE_LAYOUTS);
            encode_plane_layouts(&w, h);
            return (int32_t)w.pos;

        case SMT_CROP:
            mw_smt_header(&w, SMT_CROP);
            mw_i64(&w, 1); /* 1 crop rect */
            mw_i32(&w, 0);
            mw_i32(&w, 0);
            mw_i32(&w, (int32_t)h->width);
            mw_i32(&w, (int32_t)h->height);
            return (int32_t)w.pos;

        case SMT_DATASPACE: {
            int32_t ds = 0;
            pthread_mutex_lock(g_tbl_lock);
            buf_entry_t* e = find_entry_locked(buffer);
            if (e) ds = e->dataspace;
            pthread_mutex_unlock(g_tbl_lock);
            mw_smt_header(&w, SMT_DATASPACE);
            mw_i32(&w, ds);
            return (int32_t)w.pos;
        }

        case SMT_BLEND_MODE: {
            int32_t bm = 0;
            pthread_mutex_lock(g_tbl_lock);
            buf_entry_t* e = find_entry_locked(buffer);
            if (e) bm = e->blend_mode;
            pthread_mutex_unlock(g_tbl_lock);
            mw_smt_header(&w, SMT_BLEND_MODE);
            mw_i32(&w, bm);
            return (int32_t)w.pos;
        }

        case SMT_STRIDE:
            mw_smt_header(&w, SMT_STRIDE);
            mw_u32(&w, h->stride ? h->stride : h->width);
            return (int32_t)w.pos;

        default:
            return -AIMAPPER_ERROR_UNSUPPORTED;
    }
}

static int32_t m5_getMetadata(
    buffer_handle_t buffer, AIMapper_MetadataType metadataType, void* outData, size_t outDataSize) {
    if (metadataType.name && strcmp(metadataType.name, kSmtName) == 0) {
        return m5_getStandardMetadata(buffer, metadataType.value, outData, outDataSize);
    }
    return -AIMAPPER_ERROR_UNSUPPORTED;
}

static AIMapper_Error m5_setStandardMetadata(
    buffer_handle_t buffer, int64_t standardMetadataType, const void* metadata, size_t metadataSize) {
    if (!is_valid_handle(buffer)) return AIMAPPER_ERROR_BAD_BUFFER;
    if (!metadata) return AIMAPPER_ERROR_BAD_VALUE;

    /* Standard header is 8 + 53 + 8 = 69 bytes */
    const size_t hdr_len = 8 + (sizeof(kSmtName) - 1) + 8;
    if (standardMetadataType == SMT_DATASPACE || standardMetadataType == SMT_BLEND_MODE) {
        int32_t val = 0;
        if (metadataSize >= hdr_len + 4) {
            memcpy(&val, (const uint8_t*)metadata + hdr_len, 4);
        } else if (metadataSize == 4) {
            memcpy(&val, metadata, 4);
        } else {
            return AIMAPPER_ERROR_BAD_VALUE;
        }
        pthread_mutex_lock(g_tbl_lock);
        buf_entry_t* e = find_entry_locked(buffer);
        if (e) {
            if (standardMetadataType == SMT_DATASPACE) e->dataspace = val;
            else e->blend_mode = val;
        }
        pthread_mutex_unlock(g_tbl_lock);
        return e ? AIMAPPER_ERROR_NONE : AIMAPPER_ERROR_BAD_BUFFER;
    }
    return AIMAPPER_ERROR_UNSUPPORTED;
}

static AIMapper_Error m5_setMetadata(
    buffer_handle_t buffer, AIMapper_MetadataType metadataType, const void* metadata, size_t metadataSize) {
    if (metadataType.name && strcmp(metadataType.name, kSmtName) == 0) {
        return m5_setStandardMetadata(buffer, metadataType.value, metadata, metadataSize);
    }
    return AIMAPPER_ERROR_UNSUPPORTED;
}

static const AIMapper_MetadataTypeDescription kSupportedMeta[] = {
    { { kSmtName, SMT_BUFFER_ID },              "", true,  false, {0} },
    { { kSmtName, SMT_NAME },                   "", true,  false, {0} },
    { { kSmtName, SMT_WIDTH },                  "", true,  false, {0} },
    { { kSmtName, SMT_HEIGHT },                 "", true,  false, {0} },
    { { kSmtName, SMT_LAYER_COUNT },            "", true,  false, {0} },
    { { kSmtName, SMT_PIXEL_FORMAT_REQUESTED }, "", true,  false, {0} },
    { { kSmtName, SMT_PIXEL_FORMAT_FOURCC },    "", true,  false, {0} },
    { { kSmtName, SMT_PIXEL_FORMAT_MODIFIER },  "", true,  false, {0} },
    { { kSmtName, SMT_USAGE },                  "", true,  false, {0} },
    { { kSmtName, SMT_ALLOCATION_SIZE },        "", true,  false, {0} },
    { { kSmtName, SMT_PROTECTED_CONTENT },      "", true,  false, {0} },
    { { kSmtName, SMT_COMPRESSION },            "", true,  false, {0} },
    { { kSmtName, SMT_INTERLACED },             "", true,  false, {0} },
    { { kSmtName, SMT_CHROMA_SITING },          "", true,  false, {0} },
    { { kSmtName, SMT_PLANE_LAYOUTS },          "", true,  false, {0} },
    { { kSmtName, SMT_CROP },                   "", true,  false, {0} },
    { { kSmtName, SMT_DATASPACE },              "", true,  true,  {0} },
    { { kSmtName, SMT_BLEND_MODE },             "", true,  true,  {0} },
    { { kSmtName, SMT_STRIDE },                 "", true,  false, {0} },
};

static AIMapper_Error m5_listSupportedMetadataTypes(
    const AIMapper_MetadataTypeDescription** outDescriptionList, size_t* outNumberOfDescriptions) {
    if (!outDescriptionList || !outNumberOfDescriptions) return AIMAPPER_ERROR_BAD_VALUE;
    *outDescriptionList      = kSupportedMeta;
    *outNumberOfDescriptions = sizeof(kSupportedMeta) / sizeof(kSupportedMeta[0]);
    return AIMAPPER_ERROR_NONE;
}

static AIMapper_Error m5_dumpBuffer(
    buffer_handle_t buffer, AIMapper_DumpBufferCallback dumpBufferCallback, void* context) {
    if (!is_valid_handle(buffer)) return AIMAPPER_ERROR_BAD_BUFFER;
    if (!dumpBufferCallback) return AIMAPPER_ERROR_NONE;
    uint8_t tmp[512];
    const int64_t ids[] = {
        SMT_BUFFER_ID, SMT_NAME, SMT_WIDTH, SMT_HEIGHT,
        SMT_PIXEL_FORMAT_REQUESTED, SMT_USAGE, SMT_ALLOCATION_SIZE
    };
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        int32_t sz = m5_getStandardMetadata(buffer, ids[i], tmp, sizeof(tmp));
        if (sz > 0 && (size_t)sz <= sizeof(tmp)) {
            AIMapper_MetadataType mt = { kSmtName, ids[i] };
            dumpBufferCallback(context, mt, tmp, (size_t)sz);
        }
    }
    return AIMAPPER_ERROR_NONE;
}

static AIMapper_Error m5_dumpAllBuffers(
    AIMapper_BeginDumpBufferCallback beginDumpCallback,
    AIMapper_DumpBufferCallback dumpBufferCallback,
    void* context) {
    pthread_mutex_lock(g_tbl_lock);
    size_t n = g_entry_count;
    buffer_handle_t* list = NULL;
    if (n > 0) {
        list = (buffer_handle_t*)malloc(n * sizeof(buffer_handle_t));
        if (list) {
            for (size_t i = 0; i < n; ++i) list[i] = (buffer_handle_t)g_entries[i].handle;
        }
    }
    pthread_mutex_unlock(g_tbl_lock);
    if (list) {
        for (size_t i = 0; i < n; ++i) {
            if (beginDumpCallback) beginDumpCallback(context);
            m5_dumpBuffer(list[i], dumpBufferCallback, context);
        }
        free(list);
    }
    return AIMAPPER_ERROR_NONE;
}

static AIMapper_Error m5_getReservedRegion(
    buffer_handle_t buffer, void** outReservedRegion, uint64_t* outReservedSize) {
    if (!is_valid_handle(buffer) || !outReservedRegion || !outReservedSize) return AIMAPPER_ERROR_BAD_BUFFER;
    const wsa_gralloc_handle_t* h = (const wsa_gralloc_handle_t*)buffer;
    if (h->reservedSize == 0) {
        *outReservedRegion = NULL;
        *outReservedSize   = 0;
        return AIMAPPER_ERROR_UNSUPPORTED;
    }
    pthread_mutex_lock(g_tbl_lock);
    buf_entry_t* e = find_entry_locked(buffer);
    void* ptr = e ? ensure_mapped_locked(e) : NULL;
    uint32_t bo_sz = e ? e->bo_size : 0;
    pthread_mutex_unlock(g_tbl_lock);
    if (!ptr || (uint64_t)h->pixelBufSize + (uint64_t)h->reservedSize > (uint64_t)bo_sz) {
        return AIMAPPER_ERROR_NO_RESOURCES;
    }
    *outReservedRegion = (uint8_t*)ptr + h->pixelBufSize;
    *outReservedSize   = h->reservedSize;
    return AIMAPPER_ERROR_NONE;
}

static AIMapper g_mapper = {
    .version = AIMAPPER_VERSION_5,
    .v5 = {
        .importBuffer               = m5_importBuffer,
        .freeBuffer                 = m5_freeBuffer,
        .getTransportSize           = m5_getTransportSize,
        .lock                       = m5_lock,
        .unlock                     = m5_unlock,
        .flushLockedBuffer          = m5_flushLockedBuffer,
        .rereadLockedBuffer         = m5_rereadLockedBuffer,
        .getMetadata                = m5_getMetadata,
        .getStandardMetadata        = m5_getStandardMetadata,
        .setMetadata                = m5_setMetadata,
        .setStandardMetadata        = m5_setStandardMetadata,
        .listSupportedMetadataTypes = m5_listSupportedMetadataTypes,
        .dumpBuffer                 = m5_dumpBuffer,
        .dumpAllBuffers             = m5_dumpAllBuffers,
        .getReservedRegion          = m5_getReservedRegion,
    }
};

__attribute__((visibility("default")))
AIMapper_Error AIMapper_loadIMapper(AIMapper** outImplementation) {
    if (!outImplementation) return AIMAPPER_ERROR_BAD_VALUE;
    *outImplementation = &g_mapper;
    return AIMAPPER_ERROR_NONE;
}
