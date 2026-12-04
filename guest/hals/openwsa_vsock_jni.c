/*
 * OpenWSA Direct AF_VSOCK JNI Channel Bridge (libopenwsa_vsock.so)
 * Clean-room open-source replacement for Microsoft librcm.so + windows.services.rcm-V1-ndk.so.
 *
 * Allows OpenWsaSystemUI / OpenWsaCoreApp to open named AF_VSOCK channels directly
 * to RcmServer (CID=2, port=35002) and exchange length-prefixed protobuf frames.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef int64_t  ssize_t;
typedef uint32_t socklen_t;

struct sockaddr_vm {
    uint16_t svm_family;
    uint16_t svm_reserved1;
    uint32_t svm_port;
    uint32_t svm_cid;
    uint8_t  svm_zero[4];
};
struct timeval { long tv_sec; long tv_usec; };

#define AF_VSOCK        40
#define SOCK_STREAM     1
#define SOL_SOCKET      1
#define SO_RCVTIMEO     20
#define SO_SNDTIMEO     21
#define VMADDR_CID_ANY  0xFFFFFFFFu
#define VMADDR_CID_HOST 2u
#define VMADDR_PORT_ANY 0xFFFFFFFFu
#define RCM_HOST_PORT   35002u

extern int __android_log_print(int prio, const char* tag, const char* fmt, ...);
extern void*  malloc(size_t n);
extern void   free(void* p);
extern void*  memcpy(void* d, const void* s, size_t n);
extern void*  memset(void* d, int c, size_t n);
extern size_t strlen(const char* s);
extern int    socket(int domain, int type, int protocol);
extern int    bind(int fd, const void* addr, socklen_t len);
extern int    listen(int fd, int backlog);
extern int    accept(int fd, void* addr, socklen_t* len);
extern int    connect(int fd, const void* addr, socklen_t len);
extern int    getsockname(int fd, void* addr, socklen_t* len);
extern int    setsockopt(int fd, int level, int optname, const void* optval, socklen_t optlen);
extern ssize_t recv(int fd, void* buf, size_t len, int flags);
extern ssize_t send(int fd, const void* buf, size_t len, int flags);
extern int    close(int fd);
extern int    shutdown(int fd, int how);

#define LOG_TAG "OpenWsaVsockJni"
#define LOGI(...) __android_log_print(4, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(5, LOG_TAG, __VA_ARGS__)

/* Minimal standard JNI ABI (exact JVM/ART JNINativeInterface table offsets!) */
typedef uint8_t  jboolean;
typedef int8_t   jbyte;
typedef int32_t  jint;
typedef int32_t  jsize;
typedef void*    jobject;
typedef void*    jclass;
typedef void*    jstring;
typedef void*    jbyteArray;

struct JNINativeInterface_ {
    void* reserved0; void* reserved1; void* reserved2; void* reserved3;
    void* pad1[165]; /* indices 4..168 */
    const char* (*GetStringUTFChars)(void* env, jstring str, jboolean* isCopy);           /* 169 */
    void        (*ReleaseStringUTFChars)(void* env, jstring str, const char* utf);        /* 170 */
    jsize       (*GetArrayLength)(void* env, jobject array);                              /* 171 */
    void* pad2[4]; /* 172..175 */
    jbyteArray  (*NewByteArray)(void* env, jsize length);                                 /* 176 */
    void* pad3[23]; /* 177..199 */
    void        (*GetByteArrayRegion)(void* env, jbyteArray array, jsize start, jsize len, jbyte* buf);       /* 200 */
    void* pad4[7]; /* 201..207 */
    void        (*SetByteArrayRegion)(void* env, jbyteArray array, jsize start, jsize len, const jbyte* buf); /* 208 */
};
typedef const struct JNINativeInterface_* JNIEnv;

static int write_all(int fd, const void* buf, size_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void* buf, size_t len) {
    uint8_t* p = (uint8_t*)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

static int open_rcm_channel(const char* name) {
    int lfd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (lfd < 0) return -1;
    struct sockaddr_vm lsa;
    memset(&lsa, 0, sizeof(lsa));
    lsa.svm_family = AF_VSOCK;
    lsa.svm_cid    = VMADDR_CID_ANY;
    lsa.svm_port   = VMADDR_PORT_ANY;
    if (bind(lfd, &lsa, sizeof(lsa)) != 0 || listen(lfd, 1) != 0) {
        close(lfd);
        return -1;
    }
    socklen_t slen = sizeof(lsa);
    if (getsockname(lfd, &lsa, &slen) != 0) {
        close(lfd);
        return -1;
    }
    uint32_t local_port = lsa.svm_port;

    int cfd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (cfd < 0) { close(lfd); return -1; }
    struct sockaddr_vm hsa;
    memset(&hsa, 0, sizeof(hsa));
    hsa.svm_family = AF_VSOCK;
    hsa.svm_cid    = VMADDR_CID_HOST;
    hsa.svm_port   = RCM_HOST_PORT;
    if (connect(cfd, &hsa, sizeof(hsa)) != 0) {
        close(cfd);
        close(lfd);
        return -1;
    }

    uint32_t name_len = (uint32_t)strlen(name);
    if (name_len > 60) { close(cfd); close(lfd); return -1; }
    uint8_t pkt[96];
    uint32_t total = 24u + name_len + 1u;
    uint32_t hdr[6] = { total, 1u, 0u, local_port, name_len, 0u };
    memcpy(pkt, hdr, 24);
    memcpy(pkt + 24, name, name_len + 1u);
    int wrc = write_all(cfd, pkt, total);
    close(cfd);
    if (wrc != 0) { close(lfd); return -1; }

    struct timeval tv;
    tv.tv_sec = 5; tv.tv_usec = 0;
    setsockopt(lfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_vm peer = {0};
    socklen_t peer_len = sizeof(peer);
    int ch = accept(lfd, &peer, &peer_len);
    if (ch >= 0 && (peer_len < sizeof(peer) || peer.svm_family != AF_VSOCK ||
                    peer.svm_cid != VMADDR_CID_HOST)) {
        close(ch);
        ch = -1;
    }
    close(lfd);
    if (ch >= 0) {
        LOGI("Opened direct AF_VSOCK channel '%s' fd=%d", name, ch);
    } else {
        LOGW("Accept failed for AF_VSOCK channel '%s'", name);
    }
    return ch;
}

__attribute__((visibility("default")))
jint Java_com_android_systemui_openwsa_OpenWsaVsockChannel_nativeOpenChannel(
    JNIEnv* env, jclass clazz, jstring jname) {
    (void)clazz;
    if (!jname) return -1;
    const char* name = (*env)->GetStringUTFChars(env, jname, NULL);
    if (!name) return -1;
    int fd = open_rcm_channel(name);
    (*env)->ReleaseStringUTFChars(env, jname, name);
    return (jint)fd;
}

__attribute__((visibility("default")))
jbyteArray Java_com_android_systemui_openwsa_OpenWsaVsockChannel_nativeReadFrame(
    JNIEnv* env, jclass clazz, jint fd) {
    (void)clazz;
    if (fd < 0) return NULL;
    uint32_t flen = 0;
    if (read_all(fd, &flen, 4) != 0) return NULL;
    if (flen == 0 || flen > (16u * 1024u * 1024u)) return NULL;
    uint8_t* buf = (uint8_t*)malloc(flen);
    if (!buf) return NULL;
    if (read_all(fd, buf, flen) != 0) {
        free(buf);
        return NULL;
    }
    jbyteArray arr = (*env)->NewByteArray(env, (jsize)flen);
    if (arr) {
        (*env)->SetByteArrayRegion(env, arr, 0, (jsize)flen, (const jbyte*)buf);
    }
    free(buf);
    return arr;
}

__attribute__((visibility("default")))
jboolean Java_com_android_systemui_openwsa_OpenWsaVsockChannel_nativeWriteFrame(
    JNIEnv* env, jclass clazz, jint fd, jbyteArray jdata) {
    (void)clazz;
    if (fd < 0 || !jdata) return 0;
    jsize len = (*env)->GetArrayLength(env, jdata);
    if (len < 0 || len > (16 * 1024 * 1024)) return 0;
    uint8_t* buf = (uint8_t*)malloc((size_t)len + 4u);
    if (!buf) return 0;
    uint32_t ulen = (uint32_t)len;
    memcpy(buf, &ulen, 4);
    if (len > 0) {
        (*env)->GetByteArrayRegion(env, jdata, 0, len, (jbyte*)(buf + 4));
    }
    int rc = write_all(fd, buf, (size_t)len + 4u);
    free(buf);
    return (rc == 0) ? 1 : 0;
}

__attribute__((visibility("default")))
void Java_com_android_systemui_openwsa_OpenWsaVsockChannel_nativeShutdown(
    JNIEnv* env, jclass clazz, jint fd) {
    (void)env; (void)clazz;
    if (fd >= 0) shutdown(fd, 2 /* SHUT_RDWR */);
}

__attribute__((visibility("default")))
void Java_com_android_systemui_openwsa_OpenWsaVsockChannel_nativeClose(
    JNIEnv* env, jclass clazz, jint fd) {
    (void)env; (void)clazz;
    if (fd >= 0) close(fd);
}
