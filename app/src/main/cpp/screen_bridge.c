#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <android/log.h>
#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <time.h>

#define VDRM_MAX_SIZE (256ULL * 1024ULL * 1024ULL)
#define VDRM_MAX_DIM 8192

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint64_t size;
    uint32_t fb_id;
} vdrm_frame_meta_t;

static pthread_mutex_t producer_lock = PTHREAD_MUTEX_INITIALIZER;
static int producer_fd = -1;

#define PLOGI(...) __android_log_print(ANDROID_LOG_INFO, "vDRM-Producer", __VA_ARGS__)
#define PLOGE(...) __android_log_print(ANDROID_LOG_ERROR, "vDRM-Producer", __VA_ARGS__)

static pthread_mutex_t producer_stats_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t producer_frames = 0;
static uint64_t producer_failures = 0;
static uint64_t producer_last_frames = 0;
static struct timespec producer_stats_time;

static void producer_frame_stat(int success, int width, int height)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    pthread_mutex_lock(&producer_stats_lock);

    if (success)
        producer_frames++;
    else
        producer_failures++;

    double elapsed =
        (now.tv_sec - producer_stats_time.tv_sec) +
        (now.tv_nsec - producer_stats_time.tv_nsec) / 1000000000.0;

    if (elapsed >= 1.0) {
        double fps = (producer_frames - producer_last_frames) / elapsed;

        PLOGI("STAT frames=%llu failures=%llu fps=%.1f resolution=%dx%d",
              (unsigned long long)producer_frames,
              (unsigned long long)producer_failures,
              fps, width, height);

        producer_last_frames = producer_frames;
        producer_stats_time = now;
    }

    pthread_mutex_unlock(&producer_stats_lock);
}


static int make_memfd(size_t size)
{
    int fd = (int)syscall(
        SYS_memfd_create,
        "vdrm_screen_fb",
        MFD_CLOEXEC
    );

    if (fd < 0)
        return -1;

    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }

    return fd;
}
/*
JNIEXPORT jint JNICALL
Java_com_example_vdrmbridge_ScreenCaptureService_nativeConnectProducer(
        JNIEnv *env, jclass clazz, jstring socket_name)
{
    (void)clazz;

    if (!socket_name)
        return -EINVAL;

    const char *name =
        (*env)->GetStringUTFChars(env, socket_name, NULL);

    if (!name)
        return -ENOMEM;

    size_t len = strlen(name);

    if (!len || len >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        (*env)->ReleaseStringUTFChars(env, socket_name, name);
        return -EINVAL;
    }

    int fd = socket(
        AF_UNIX,
        SOCK_SEQPACKET | SOCK_CLOEXEC,
        0
    );

    if (fd < 0) {
        int e = -errno;
        (*env)->ReleaseStringUTFChars(env, socket_name, name);
        return e;
    }

    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';

    memcpy(addr.sun_path + 1, name, len);

    socklen_t addrlen =
        (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + len);

    (*env)->ReleaseStringUTFChars(env, socket_name, name);

    if (connect(fd, (struct sockaddr *)&addr, addrlen) < 0) {
        int e = -errno;
        close(fd);
        return e;
    }

    char role = 'P';

    if (send(fd, &role, 1, MSG_NOSIGNAL) != 1) {
        int e = errno ? -errno : -EIO;
        close(fd);
        return e;
    }

    pthread_mutex_lock(&producer_lock);

    if (producer_fd >= 0) {
        shutdown(producer_fd, SHUT_RDWR);
        close(producer_fd);
    }

    producer_fd = fd;

    pthread_mutex_unlock(&producer_lock);
    clock_gettime(CLOCK_MONOTONIC, &producer_stats_time);
    PLOGI("Producer CONNECTED to abstract socket: %s", name);

    return 0;
}
*/

JNIEXPORT jint JNICALL
Java_com_example_vdrmbridge_ScreenCaptureService_nativeSetProducerFd(
        JNIEnv *env, jclass clazz, jint received_fd)
{
    (void)env;
    (void)clazz;

    int fd = received_fd;

    if (fd < 0)
        return -EBADF;

    /*
     * Validate descriptor.
     */
    int descriptor_flags = fcntl(fd, F_GETFD);

    if (descriptor_flags < 0) {
        int e = errno;
        close(fd);
        return -e;
    }

    if (fcntl(fd, F_SETFD, descriptor_flags | FD_CLOEXEC) < 0) {
        int e = errno;
        close(fd);
        return -e;
    }

    /*
     * Ensure this is an AF_UNIX SOCK_SEQPACKET socket.
     */
    int socket_type = 0;
    socklen_t type_length = sizeof(socket_type);

    if (getsockopt(
            fd,
            SOL_SOCKET,
            SO_TYPE,
            &socket_type,
            &type_length
        ) < 0) {

        int e = errno;
        close(fd);
        return -e;
    }

    if (socket_type != SOCK_SEQPACKET) {
        close(fd);
        return -EPROTOTYPE;
    }

    /*
     * Verify connected socket.
     */
    struct sockaddr_un peer = {0};
    socklen_t peer_length = sizeof(peer);

    if (getpeername(
            fd,
            (struct sockaddr *)&peer,
            &peer_length
        ) < 0) {

        int e = errno;
        close(fd);
        return -e;
    }

    if (peer.sun_family != AF_UNIX) {
        close(fd);
        return -EAFNOSUPPORT;
    }

    /*
     * Send Producer role handshake.
     *
     * Daemon's per-client handshake thread
     * is waiting for this byte.
     */
    const char role = 'P';

    ssize_t sent;

    do {
        sent = send(fd, &role, 1, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);

    if (sent != 1) {
        int e = sent < 0 ? errno : EIO;
        close(fd);
        return -e;
    }

    /*
     * Install producer socket.
     */
    pthread_mutex_lock(&producer_lock);

    if (producer_fd >= 0) {
        shutdown(producer_fd, SHUT_RDWR);
        close(producer_fd);
    }

    producer_fd = fd;

    pthread_mutex_unlock(&producer_lock);

    clock_gettime(CLOCK_MONOTONIC, &producer_stats_time);

    PLOGI(
        "Producer FD adopted successfully: fd=%d type=SOCK_SEQPACKET",
        fd
    );

    return 0;
}

JNIEXPORT void JNICALL
Java_com_example_vdrmbridge_ScreenCaptureService_nativeDisconnectProducer(
        JNIEnv *env, jclass clazz)
{
    (void)env;
    (void)clazz;

    pthread_mutex_lock(&producer_lock);

    if (producer_fd >= 0) {
        shutdown(producer_fd, SHUT_RDWR);
        close(producer_fd);
        producer_fd = -1;
    }

    pthread_mutex_unlock(&producer_lock);
}

JNIEXPORT jboolean JNICALL
Java_com_example_vdrmbridge_ScreenCaptureService_nativeSendRgbaFrame(
        JNIEnv *env, jclass clazz, jobject buffer,
        jint width, jint height, jint row_stride, jint pixel_stride)
{
    (void)clazz;

    if (!buffer ||
        width <= 0 || height <= 0 ||
        width > VDRM_MAX_DIM || height > VDRM_MAX_DIM ||
        row_stride <= 0 || pixel_stride < 4)
        return JNI_FALSE;

    uint8_t *src = (*env)->GetDirectBufferAddress(env, buffer);
    jlong capacity = (*env)->GetDirectBufferCapacity(env, buffer);

    if (!src || capacity <= 0)
        return JNI_FALSE;

    uint64_t last_pixel =
        (uint64_t)(height - 1) * (uint32_t)row_stride +
        (uint64_t)(width - 1) * (uint32_t)pixel_stride + 4ULL;

    uint64_t min_row =
        (uint64_t)(width - 1) * (uint32_t)pixel_stride + 4ULL;

    if ((uint64_t)row_stride < min_row ||
        last_pixel > (uint64_t)capacity)
        return JNI_FALSE;

    uint32_t pitch = (uint32_t)width * 4U;
    uint64_t size = (uint64_t)pitch * (uint32_t)height;

    if (size > VDRM_MAX_SIZE)
        return JNI_FALSE;

    int memfd = make_memfd((size_t)size);

    if (memfd < 0)
        return JNI_FALSE;

    uint8_t *dst = mmap(
        NULL,
        (size_t)size,
        PROT_READ | PROT_WRITE,
        MAP_SHARED,
        memfd,
        0
    );

    if (dst == MAP_FAILED) {
        close(memfd);
        return JNI_FALSE;
    }

    /*
     * Little-endian XRGB8888:
     * memory bytes = B, G, R, X
     */
    for (int y = 0; y < height; y++) {
        const uint8_t *srow =
            src + (size_t)y * (size_t)row_stride;

        uint8_t *drow =
            dst + (size_t)y * pitch;

        for (int x = 0; x < width; x++) {
            const uint8_t *px =
                srow + (size_t)x * (size_t)pixel_stride;

            drow[x * 4 + 0] = px[2];
            drow[x * 4 + 1] = px[1];
            drow[x * 4 + 2] = px[0];
            drow[x * 4 + 3] = 0xff;
        }
    }

    munmap(dst, (size_t)size);

    vdrm_frame_meta_t meta = {
        .width = (uint32_t)width,
        .height = (uint32_t)height,
        .pitch = pitch,
        .size = size,
        .fb_id = 100
    };

    struct iovec iov = {
        .iov_base = &meta,
        .iov_len = sizeof(meta)
    };

    char control[CMSG_SPACE(sizeof(int))] = {0};

    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);

    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);

    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));

    memcpy(CMSG_DATA(c), &memfd, sizeof(int));

    pthread_mutex_lock(&producer_lock);

    int fd = producer_fd;
    ssize_t sent = -1;

    if (fd >= 0)
        sent = sendmsg(fd, &msg, MSG_NOSIGNAL);

    if (fd >= 0 && sent < 0 &&
        (errno == EPIPE || errno == ECONNRESET ||
         errno == ENOTCONN || errno == EBADF)) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
        producer_fd = -1;
    }

    pthread_mutex_unlock(&producer_lock);

    close(memfd);

    int success = sent == (ssize_t)sizeof(meta);
    producer_frame_stat(success, width, height);

    return success ? JNI_TRUE : JNI_FALSE;
}
