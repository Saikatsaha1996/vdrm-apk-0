#define _GNU_SOURCE

#include <jni.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <limits.h>
#include <android/log.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <time.h>

#define VDRM_MAX_DIM 8192
#define VDRM_MAX_SIZE (256ULL * 1024ULL * 1024ULL)

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint64_t size;
    uint32_t fb_id;
} vdrm_frame_meta_t;

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;

static int server_fd = -1;
static int consumer_fd = -1;
static int broker_started = 0;

static pthread_t server_thread;

#define BLOGI(...) __android_log_print(ANDROID_LOG_INFO, "vDRM-Broker", __VA_ARGS__)
#define BLOGE(...) __android_log_print(ANDROID_LOG_ERROR, "vDRM-Broker", __VA_ARGS__)

static pthread_mutex_t stats_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t rx_frames = 0;
static uint64_t tx_frames = 0;
static uint64_t dropped_frames = 0;
static uint64_t last_rx = 0;
static uint64_t last_tx = 0;
static struct timespec stats_time;

static void broker_frame_stat(const vdrm_frame_meta_t *m,
                              int forwarded)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    pthread_mutex_lock(&stats_lock);

    rx_frames++;
    if (forwarded)
        tx_frames++;
    else
        dropped_frames++;

    double elapsed =
        (now.tv_sec - stats_time.tv_sec) +
        (now.tv_nsec - stats_time.tv_nsec) / 1000000000.0;

    if (elapsed >= 1.0) {
        double rx_fps = (rx_frames - last_rx) / elapsed;
        double tx_fps = (tx_frames - last_tx) / elapsed;

        BLOGI("STAT rx=%llu tx=%llu dropped=%llu "
              "rx_fps=%.1f tx_fps=%.1f "
              "resolution=%ux%u pitch=%u",
              (unsigned long long)rx_frames,
              (unsigned long long)tx_frames,
              (unsigned long long)dropped_frames,
              rx_fps, tx_fps,
              m->width, m->height, m->pitch);

        last_rx = rx_frames;
        last_tx = tx_frames;
        stats_time = now;
    }

    pthread_mutex_unlock(&stats_lock);
}


static int valid_frame(const vdrm_frame_meta_t *m, int fd)
{
    struct stat st;

    if (!m || fd < 0)
        return 0;

    if (!m->width || !m->height ||
        m->width > VDRM_MAX_DIM ||
        m->height > VDRM_MAX_DIM)
        return 0;

    if (m->pitch < m->width * 4U)
        return 0;

    uint64_t required = (uint64_t)m->pitch * m->height;

    if (required > VDRM_MAX_SIZE ||
        m->size < required ||
        m->size > VDRM_MAX_SIZE)
        return 0;

    if (fstat(fd, &st) < 0)
        return 0;

    if (st.st_size < 0 || (uint64_t)st.st_size < m->size)
        return 0;

    return 1;
}

static int send_frame(int fd,
                      const vdrm_frame_meta_t *meta,
                      int frame_fd)
{
    struct iovec iov = {
        .iov_base = (void *)meta,
        .iov_len = sizeof(*meta)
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

    memcpy(CMSG_DATA(c), &frame_fd, sizeof(int));

    msg.msg_controllen = CMSG_SPACE(sizeof(int));

    ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);

    return n == (ssize_t)sizeof(*meta) ? 0 : -1;
}

static void *consumer_monitor(void *arg)
{
    int fd = (int)(intptr_t)arg;

    struct pollfd pfd = {
        .fd = fd,
        .events = POLLIN | POLLHUP | POLLERR
    };

    for (;;) {
        int r = poll(&pfd, 1, 1000);

        if (r < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        if (r == 0)
            continue;

        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))
            break;

        if (pfd.revents & POLLIN) {
            char byte;
            ssize_t n = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);

            if (n == 0)
                break;

            if (n > 0)
                break;
        }
    }

    pthread_mutex_lock(&state_lock);

    if (consumer_fd == fd) {
        consumer_fd = -1;
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }

    pthread_mutex_unlock(&state_lock);

    return NULL;
}

static void *producer_worker(void *arg)
{
    int fd = (int)(intptr_t)arg;

    for (;;) {
        vdrm_frame_meta_t meta;

        struct iovec iov = {
            .iov_base = &meta,
            .iov_len = sizeof(meta)
        };

        char control[CMSG_SPACE(sizeof(int) * 2)] = {0};

        struct msghdr msg = {0};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);

        ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);

        if (n <= 0)
            break;

        int frame_fd = -1;

        for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
             c;
             c = CMSG_NXTHDR(&msg, c)) {

            if (c->cmsg_level == SOL_SOCKET &&
                c->cmsg_type == SCM_RIGHTS &&
                c->cmsg_len >= CMSG_LEN(sizeof(int))) {

                memcpy(&frame_fd, CMSG_DATA(c), sizeof(int));
                break;
            }
        }

        if (n != (ssize_t)sizeof(meta) ||
            (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
            frame_fd < 0 ||
            !valid_frame(&meta, frame_fd)) {

            if (frame_fd >= 0)
                close(frame_fd);

            continue;
        }

        pthread_mutex_lock(&state_lock);

        int out = consumer_fd;

        if (out >= 0) {
            if (send_frame(out, &meta, frame_fd) < 0) {
                if (consumer_fd == out) {
                    consumer_fd = -1;
                    shutdown(out, SHUT_RDWR);
                    close(out);
                }
            }
        }

        pthread_mutex_unlock(&state_lock);

        broker_frame_stat(&meta, out >= 0 &&
                          consumer_fd >= 0);

        close(frame_fd);
    }

    BLOGI("Producer DISCONNECTED");
    shutdown(fd, SHUT_RDWR);
    close(fd);

    return NULL;
}


static void *server_worker(void *unused)
{
    (void)unused;
    clock_gettime(CLOCK_MONOTONIC, &stats_time);
    BLOGI("Broker server thread started");

    for (;;) {
        int client = accept4(server_fd, NULL, NULL, SOCK_CLOEXEC);

        if (client < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        char role = 0;
        ssize_t n = recv(client, &role, 1, MSG_WAITALL);

        if (n != 1) {
            close(client);
            continue;
        }

        BLOGI("Client connected role=%c", role);

        if (role == 'C') {
            struct timeval tv = {
                .tv_sec = 1,
                .tv_usec = 0
            };

            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                       &tv, sizeof(tv));

            pthread_mutex_lock(&state_lock);

            int old = consumer_fd;
            consumer_fd = client;

            pthread_mutex_unlock(&state_lock);
            BLOGI("Consumer CONNECTED");

            if (old >= 0) {
                shutdown(old, SHUT_RDWR);
                close(old);
            }

        } else if (role == 'P') {
            BLOGI("Producer CONNECTED");
            pthread_t tid;

            if (pthread_create(&tid, NULL, producer_worker,
                               (void *)(intptr_t)client) == 0) {
                pthread_detach(tid);
            } else {
                close(client);
            }

        } else {
            close(client);
        }
    }

    return NULL;
}

/*
static void *server_worker(void *unused)
{
    (void)unused;

    for (;;) {
        int client = accept4(server_fd, NULL, NULL, SOCK_CLOEXEC);

        if (client < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        char role = 0;

        ssize_t n = recv(client, &role, 1, MSG_WAITALL);

        if (n != 1) {
            close(client);
            continue;
        }

        if (role == 'C') {
            struct timeval tv = {
                .tv_sec = 1,
                .tv_usec = 0
            };

            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                       &tv, sizeof(tv));

            pthread_mutex_lock(&state_lock);

            int old = consumer_fd;
            consumer_fd = client;

            pthread_mutex_unlock(&state_lock);

            if (old >= 0) {
                shutdown(old, SHUT_RDWR);
                close(old);
            }
        } else if (role == 'P') {

            pthread_t tid;

            if (pthread_create(&tid, NULL, consumer_monitor,
                               (void *)(intptr_t)client) == 0) {
                pthread_detach(tid);
            } else {
                pthread_mutex_lock(&state_lock);

                if (consumer_fd == client)
                    consumer_fd = -1;

                pthread_mutex_unlock(&state_lock);

                close(client);
            }

        } else if (role == 'P') {
            pthread_t tid;

            if (pthread_create(&tid, NULL, producer_worker,
                               (void *)(intptr_t)client) == 0) {
                pthread_detach(tid);
            } else {
                close(client);
            }

        } else {
            close(client);
        }
    }

    return NULL;
}*/

JNIEXPORT jint JNICALL
Java_com_example_vdrmbridge_Loader_nativeStartBroker(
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

    pthread_mutex_lock(&state_lock);

    if (broker_started) {
        pthread_mutex_unlock(&state_lock);
        (*env)->ReleaseStringUTFChars(env, socket_name, name);
        return 0;
    }

    int fd = socket(AF_UNIX,
                    SOCK_SEQPACKET | SOCK_CLOEXEC,
                    0);

    if (fd < 0) {
        int e = -errno;
        pthread_mutex_unlock(&state_lock);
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

    if (bind(fd, (struct sockaddr *)&addr, addrlen) < 0) {
        int e = -errno;
        close(fd);
        pthread_mutex_unlock(&state_lock);
        return e;
    }

    if (listen(fd, 8) < 0) {
        int e = -errno;
        close(fd);
        pthread_mutex_unlock(&state_lock);
        return e;
    }

    server_fd = fd;
    broker_started = 1;

    if (pthread_create(&server_thread, NULL, server_worker, NULL) != 0) {
        close(server_fd);
        server_fd = -1;
        broker_started = 0;
        pthread_mutex_unlock(&state_lock);
        return -EAGAIN;
    }

    pthread_detach(server_thread);

    pthread_mutex_unlock(&state_lock);

    return 0;
}

JNIEXPORT void JNICALL
Java_com_example_vdrmbridge_Loader_nativeStopBroker(
        JNIEnv *env, jclass clazz)
{
    (void)env;
    (void)clazz;

    pthread_mutex_lock(&state_lock);

    broker_started = 0;

    if (server_fd >= 0) {
        shutdown(server_fd, SHUT_RDWR);
        close(server_fd);
        server_fd = -1;
    }

    if (consumer_fd >= 0) {
        shutdown(consumer_fd, SHUT_RDWR);
        close(consumer_fd);
        consumer_fd = -1;
    }

    pthread_mutex_unlock(&state_lock);
}
