
#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <stdarg.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/poll.h>

#define DEFAULT_SOCKET_NAME "vdrm_bridge_v1"

#define MAX_DIM 8192U
#define MAX_SIZE (256ULL * 1024ULL * 1024ULL)

#define LOG_TAG "[vdrm-daemon]"

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint64_t size;
    uint32_t fb_id;
} vdrm_frame_meta_t;

/* Keep this layout identical to screen_bridge.c and libvdrm.c. */

static int server_fd = -1;
static volatile sig_atomic_t running = 1;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static int consumer_fd = -1;

static uint64_t total_frames = 0;
static uint64_t total_forwarded = 0;
static uint64_t total_send_failed = 0;

static void log_message(const char *fmt, ...)
{
    va_list ap;

    fprintf(stderr, LOG_TAG " ");

    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);

    fprintf(stderr, "\n");
    fflush(stderr);
}

#define LOG(...) log_message(__VA_ARGS__)

static void signal_handler(int sig)
{
    (void)sig;
    running = 0;

    if (server_fd >= 0) {
        close(server_fd);
        server_fd = -1;
    }
}

static int valid_frame(
        const vdrm_frame_meta_t *meta,
        int fd)
{
    struct stat st;

    if (!meta || fd < 0)
        return 0;

    if (meta->width == 0 ||
        meta->height == 0 ||
        meta->width > MAX_DIM ||
        meta->height > MAX_DIM)
        return 0;

    if (meta->pitch < meta->width * 4U)
        return 0;

    uint64_t required =
        (uint64_t)meta->pitch * meta->height;

    if (required > MAX_SIZE ||
        meta->size < required ||
        meta->size > MAX_SIZE)
        return 0;

    if (fstat(fd, &st) < 0)
        return 0;

    if (st.st_size < 0 ||
        (uint64_t)st.st_size < meta->size)
        return 0;

    return 1;
}

/*
 * Send frame metadata and memfd to Consumer.
 *
 * Protocol:
 *   SOCK_SEQPACKET
 *   packet = vdrm_frame_meta_t
 *   ancillary = SCM_RIGHTS(memfd)
 */

static int forward_frame(
        int fd,
        const vdrm_frame_meta_t *meta,
        int frame_fd)
{
    struct iovec iov = {
        .iov_base = (void *)meta,
        .iov_len = sizeof(*meta)
    };

    char control[CMSG_SPACE(sizeof(int))];
    memset(control, 0, sizeof(control));

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));

    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);

    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);

    if (!c)
        return -1;

    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));

    memcpy(CMSG_DATA(c), &frame_fd, sizeof(int));

    ssize_t n;

    do {
        n = sendmsg(fd, &msg, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);

    if (n != (ssize_t)sizeof(*meta)) {
        if (n >= 0)
            errno = EIO;

        return -1;
    }

    return 0;
}

/*
 * Install a new Consumer.
 *
 * No monitor thread is used here.
 * A readable Consumer socket means incoming frame data,
 * not a disconnect.
 */

static void register_consumer(int fd)
{
    struct timeval tv = {
        .tv_sec = 1,
        .tv_usec = 0
    };

    setsockopt(
        fd,
        SOL_SOCKET,
        SO_SNDTIMEO,
        &tv,
        sizeof(tv)
    );

    pthread_mutex_lock(&lock);

    int old = consumer_fd;
    consumer_fd = fd;

    pthread_mutex_unlock(&lock);

    if (old >= 0) {
        shutdown(old, SHUT_RDWR);
        close(old);
    }

    LOG("Consumer connected");
}

/*
 * Producer worker.
 *
 * Receives:
 *   vdrm_frame_meta_t
 *   SCM_RIGHTS(memfd)
 *
 * Then forwards the same memfd to Consumer.
 */

static void *producer_worker(void *arg)
{
    int fd = (int)(intptr_t)arg;

    LOG("Producer connected");

    for (;;) {
        vdrm_frame_meta_t meta;
        memset(&meta, 0, sizeof(meta));

        struct iovec iov = {
            .iov_base = &meta,
            .iov_len = sizeof(meta)
        };

        char control[CMSG_SPACE(sizeof(int) * 4)];
        memset(control, 0, sizeof(control));

        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));

        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);

        ssize_t n;

        do {
            n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
        } while (n < 0 && errno == EINTR);

        if (n <= 0)
            break;

        int frame_fd = -1;

        /*
         * Extract the first received FD.
         * Close any additional descriptors.
         */

        for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
             c != NULL;
             c = CMSG_NXTHDR(&msg, c)) {

            if (c->cmsg_level != SOL_SOCKET ||
                c->cmsg_type != SCM_RIGHTS)
                continue;

            if (c->cmsg_len < CMSG_LEN(0))
                continue;

            size_t bytes =
                c->cmsg_len - CMSG_LEN(0);

            size_t count = bytes / sizeof(int);

            int *fds = (int *)CMSG_DATA(c);

            for (size_t i = 0; i < count; i++) {
                if (frame_fd < 0)
                    frame_fd = fds[i];
                else
                    close(fds[i]);
            }
        }

        if (n != (ssize_t)sizeof(meta) ||
            (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
            frame_fd < 0 ||
            !valid_frame(&meta, frame_fd)) {

            if (frame_fd >= 0)
                close(frame_fd);

            LOG("Invalid producer frame rejected");
            continue;
        }

        int forwarded = 0;

        /*
         * Lock protects Consumer replacement and send.
         * Consumer cannot be closed while sendmsg is active.
         */

        pthread_mutex_lock(&lock);

        int out = consumer_fd;

        if (out >= 0) {
            if (forward_frame(out, &meta, frame_fd) == 0) {
                forwarded = 1;
                total_forwarded++;
            } else {
                int saved_errno = errno;

                consumer_fd = -1;

                shutdown(out, SHUT_RDWR);
                close(out);

                total_send_failed++;

                LOG(
                    "Consumer send failed: %s",
                    strerror(saved_errno)
                );
            }
        }

        total_frames++;

        pthread_mutex_unlock(&lock);

        if (total_frames % 60 == 0) {
            LOG(
                "Frames received=%llu forwarded=%s "
                "resolution=%ux%u",
                (unsigned long long)total_frames,
                forwarded ? "yes" : "no",
                meta.width,
                meta.height
            );
        }

        close(frame_fd);
    }

    shutdown(fd, SHUT_RDWR);
    close(fd);

    LOG("Producer disconnected");

    return NULL;
}

/*
 * Each accepted client gets its own handshake thread.
 *
 * Role:
 *   P = Producer
 *   C = Consumer
 */

static void *client_handshake(void *arg)
{
    int client = (int)(intptr_t)arg;

    char role = 0;

    ssize_t n;

    do {
        n = recv(client, &role, 1, MSG_WAITALL);
    } while (n < 0 && errno == EINTR);

    if (n != 1) {
        close(client);
        return NULL;
    }

    LOG("Client connected role=%c", role);

    if (role == 'P') {
        pthread_t tid;

        if (pthread_create(
                &tid,
                NULL,
                producer_worker,
                (void *)(intptr_t)client) == 0) {

            pthread_detach(tid);

        } else {
            LOG("Cannot create Producer worker");
            close(client);
        }

    } else if (role == 'C') {

        register_consumer(client);

    } else {

        LOG("Unknown client role: %c", role);
        close(client);
    }

    return NULL;
}

/*
 * Abstract Unix domain socket listener.
 */

static int create_server(const char *name)
{
    if (!name || !name[0]) {
        errno = EINVAL;
        return -1;
    }

    size_t name_len = strlen(name);

    if (name_len >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    int fd = socket(
        AF_UNIX,
        SOCK_SEQPACKET | SOCK_CLOEXEC,
        0
    );

    if (fd < 0)
        return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));

    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';

    memcpy(
        addr.sun_path + 1,
        name,
        name_len
    );

    socklen_t addr_len =
        (socklen_t)(
            offsetof(struct sockaddr_un, sun_path)
            + 1
            + name_len
        );

    if (bind(
            fd,
            (struct sockaddr *)&addr,
            addr_len) < 0) {

        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }

    if (listen(fd, 16) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }

    return fd;
}

static void accept_loop(void)
{
    while (running) {
        int client = accept4(
            server_fd,
            NULL,
            NULL,
            SOCK_CLOEXEC
        );

        if (client < 0) {
            if (errno == EINTR)
                continue;

            if (!running)
                break;

            if (errno == EBADF || errno == EINVAL)
                break;

            LOG("accept failed: %s", strerror(errno));
            continue;
        }

        pthread_t tid;

        if (pthread_create(
                &tid,
                NULL,
                client_handshake,
                (void *)(intptr_t)client) == 0) {

            pthread_detach(tid);

        } else {
            LOG("Cannot create handshake thread");
            close(client);
        }
    }
}

int main(int argc, char **argv)
{
    const char *socket_name = DEFAULT_SOCKET_NAME;

    if (argc > 1)
        socket_name = argv[1];

    signal(SIGPIPE, SIG_IGN);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));

    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);

    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    server_fd = create_server(socket_name);

    if (server_fd < 0) {
        LOG(
            "Cannot create socket '%s': %s",
            socket_name,
            strerror(errno)
        );
        return 1;
    }

    LOG("Listening on abstract socket: %s", socket_name);

    accept_loop();

    if (server_fd >= 0) {
        close(server_fd);
        server_fd = -1;
    }

    pthread_mutex_lock(&lock);

    if (consumer_fd >= 0) {
        shutdown(consumer_fd, SHUT_RDWR);
        close(consumer_fd);
        consumer_fd = -1;
    }

    pthread_mutex_unlock(&lock);

    LOG(
        "Stopped. Frames=%llu forwarded=%llu send_failed=%llu",
        (unsigned long long)total_frames,
        (unsigned long long)total_forwarded,
        (unsigned long long)total_send_failed
    );

    return 0;
}
