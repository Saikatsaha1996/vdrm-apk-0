#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>

#define MAX_DUMB_BUFFERS 32
#define VDRM_WIDTH       1280
#define VDRM_HEIGHT      720
#define VDRM_REFRESH     60

#define VDRM_CRTC_ID      10
#define VDRM_CONN_ID      20
#define VDRM_ENC_ID       30
#define VDRM_PLANE_ID     40
#define VDRM_PROP_EDID_ID 50
#define VDRM_BLOB_EDID_ID 60

typedef struct {
    int in_use;
    uint32_t handle;
    uint32_t width;
    uint32_t height;
    uint32_t bpp;
    uint32_t pitch;
    uint64_t size;
    uint64_t map_offset;
    int mem_fd;
    void *mapped_ptr;
} dumb_buf_t;

typedef struct {
    int in_use;
    uint32_t fb_id;
    uint32_t handle;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
} vdrm_fb_t;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint64_t size;
    uint32_t fb_id;
} vdrm_frame_meta_t;

typedef struct {
    int is_virtual_dir;
    int idx;
} vdrm_dir_t;

static int vdrm_fd = -1;
static int vdrm_event_pipe[2] = { -1, -1 };
static dumb_buf_t buffers[MAX_DUMB_BUFFERS];
static vdrm_fb_t fbs[MAX_DUMB_BUFFERS];
static uint32_t next_handle = 1;
static uint32_t next_fb_id = 100;
static uint32_t active_fb_id = 0;

static pthread_mutex_t latest_lock = PTHREAD_MUTEX_INITIALIZER;
static int latest_screen_fd = -1;
static uint32_t latest_w = VDRM_WIDTH;
static uint32_t latest_h = VDRM_HEIGHT;
static uint32_t latest_pitch = VDRM_WIDTH * 4;
static size_t latest_size = (size_t)VDRM_WIDTH * VDRM_HEIGHT * 4;
static pthread_t rx_thread;
static int rx_started = 0;

static int (*real_open)(const char *, int, ...) = NULL;
static int (*real_open64)(const char *, int, ...) = NULL;
static int (*real_openat)(int, const char *, int, ...) = NULL;
static int (*real___open_2)(const char *, int) = NULL;
static int (*real___openat_2)(int, const char *, int) = NULL;
static FILE *(*real_fopen)(const char *, const char *) = NULL;
static FILE *(*real_fopen64)(const char *, const char *) = NULL;
static int (*real_ioctl)(int, unsigned long, ...) = NULL;
static void *(*real_mmap)(void *, size_t, int, int, int, off_t) = NULL;
static int (*real_munmap)(void *, size_t) = NULL;
static int (*real_close)(int) = NULL;
static int (*real_poll)(struct pollfd *, nfds_t, int) = NULL;
static ssize_t (*real_read)(int, void *, size_t) = NULL;
static int (*real_fstat)(int, struct stat *) = NULL;
static int (*real_stat)(const char *, struct stat *) = NULL;
static int (*real_lstat)(const char *, struct stat *) = NULL;
static DIR *(*real_opendir)(const char *) = NULL;
static struct dirent *(*real_readdir)(DIR *) = NULL;
static int (*real_closedir)(DIR *) = NULL;

static void init_hooks(void) {
    if (real_open) return;
    real_open       = dlsym(RTLD_NEXT, "open");
    real_open64     = dlsym(RTLD_NEXT, "open64");
    real_openat     = dlsym(RTLD_NEXT, "openat");
    real___open_2   = dlsym(RTLD_NEXT, "__open_2");
    real___openat_2 = dlsym(RTLD_NEXT, "__openat_2");
    real_fopen      = dlsym(RTLD_NEXT, "fopen");
    real_fopen64    = dlsym(RTLD_NEXT, "fopen64");
    real_ioctl      = dlsym(RTLD_NEXT, "ioctl");
    real_mmap       = dlsym(RTLD_NEXT, "mmap");
    real_munmap     = dlsym(RTLD_NEXT, "munmap");
    real_close      = dlsym(RTLD_NEXT, "close");
    real_poll       = dlsym(RTLD_NEXT, "poll");
    real_read       = dlsym(RTLD_NEXT, "read");
    real_fstat      = dlsym(RTLD_NEXT, "fstat");
    real_stat       = dlsym(RTLD_NEXT, "stat");
    real_lstat      = dlsym(RTLD_NEXT, "lstat");
    real_opendir    = dlsym(RTLD_NEXT, "opendir");
    real_readdir    = dlsym(RTLD_NEXT, "readdir");
    real_closedir   = dlsym(RTLD_NEXT, "closedir");
}

static int create_anon_memfd(const char *name, size_t size) {
    int fd = (int)syscall(SYS_memfd_create, name, MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) < 0) {
        real_close(fd);
        return -1;
    }
    return fd;
}


/*
 * APK broker protocol:
 *   abstract AF_UNIX SOCK_SEQPACKET
 *   first packet: role 'C'
 *   subsequent packets: vdrm_frame_meta_t + SCM_RIGHTS(memfd)
 */

static int connect_vdrm_consumer(void)
{
    const char *name = getenv("VDRM_BRIDGE_SOCKET");

    if (!name || !name[0])
        name = "vdrm_bridge_v1";

    size_t name_len = strlen(name);

    if (name_len == 0 ||
        name_len >= sizeof(((struct sockaddr_un *)0)->sun_path))
        return -1;

    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, name, name_len);

    socklen_t addr_len =
        (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + name_len);

    if (connect(fd, (struct sockaddr *)&addr, addr_len) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }

    if (send(fd, "C", 1, MSG_NOSIGNAL) != 1) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }

    return fd;
}

static void *bridge_rx_loop(void *arg)
{
    (void)arg;
    init_hooks();

    for (;;) {
        int sfd = connect_vdrm_consumer();

        if (sfd < 0) {
            usleep(500000);
            continue;
        }

        fprintf(stderr, "[vdrm] Connected to APK broker as Consumer\n");

        for (;;) {
            vdrm_frame_meta_t meta;
            memset(&meta, 0, sizeof(meta));

            struct iovec iov = {
                .iov_base = &meta,
                .iov_len = sizeof(meta)
            };

            char cmsg_buf[CMSG_SPACE(sizeof(int) * 4)];
            memset(cmsg_buf, 0, sizeof(cmsg_buf));

            struct msghdr msg;
            memset(&msg, 0, sizeof(msg));
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = cmsg_buf;
            msg.msg_controllen = sizeof(cmsg_buf);

            ssize_t n = recvmsg(sfd, &msg, MSG_CMSG_CLOEXEC);

            if (n < 0 && errno == EINTR)
                continue;

            if (n <= 0)
                break;

            int recv_fd = -1;

            for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
                 cmsg != NULL;
                 cmsg = CMSG_NXTHDR(&msg, cmsg)) {

                if (cmsg->cmsg_level != SOL_SOCKET ||
                    cmsg->cmsg_type != SCM_RIGHTS)
                    continue;

                size_t bytes = cmsg->cmsg_len - CMSG_LEN(0);
                size_t count = bytes / sizeof(int);
                int *fds = (int *)CMSG_DATA(cmsg);

                for (size_t i = 0; i < count; i++) {
                    if (recv_fd < 0)
                        recv_fd = fds[i];
                    else
                        close(fds[i]);
                }
            }

            if (n != (ssize_t)sizeof(meta) ||
                (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
                recv_fd < 0) {
                if (recv_fd >= 0)
                    close(recv_fd);
                continue;
            }

            if (meta.width == 0 || meta.height == 0 ||
                meta.width > 8192 || meta.height > 8192 ||
                meta.pitch < meta.width * 4U ||
                meta.size == 0 ||
                meta.size > 256ULL * 1024ULL * 1024ULL ||
                meta.size < (uint64_t)meta.pitch * meta.height) {
                close(recv_fd);
                continue;
            }

            struct stat st;
            if (fstat(recv_fd, &st) < 0 ||
                st.st_size < 0 ||
                (uint64_t)st.st_size < meta.size) {
                close(recv_fd);
                continue;
            }

            pthread_mutex_lock(&latest_lock);

            int old_fd = latest_screen_fd;
            latest_screen_fd = recv_fd;
            latest_w = meta.width;
            latest_h = meta.height;
            latest_pitch = meta.pitch;
            latest_size = (size_t)meta.size;

            pthread_mutex_unlock(&latest_lock);

            if (old_fd >= 0)
                close(old_fd);

            fprintf(stderr,
                    "[vdrm] Frame received: %ux%u pitch=%u size=%llu\n",
                    meta.width, meta.height, meta.pitch,
                    (unsigned long long)meta.size);
        }

        close(sfd);
        fprintf(stderr, "[vdrm] Broker connection lost; reconnecting\n");
        usleep(300000);
    }

    return NULL;
}

static void ensure_bridge_rx(void)
{
    if (__sync_bool_compare_and_swap(&rx_started, 0, 1)) {
        int rc = pthread_create(&rx_thread, NULL, bridge_rx_loop, NULL);

        if (rc != 0) {
            rx_started = 0;
            fprintf(stderr, "[vdrm] Cannot start receiver thread: %d\n", rc);
            return;
        }

        pthread_detach(rx_thread);
        fprintf(stderr, "[vdrm] Consumer receiver thread started\n");
    }
}

static void copy_latest_screen_to_dumb(dumb_buf_t *buf) {
    pthread_mutex_lock(&latest_lock);
    int src_fd = latest_screen_fd;
    uint32_t sw = latest_w;
    uint32_t sh = latest_h;
    uint32_t spitch = latest_pitch;
    size_t ssize = latest_size;
    if (src_fd >= 0) src_fd = dup(src_fd);
    pthread_mutex_unlock(&latest_lock);

    if (src_fd < 0 || !buf || buf->mem_fd < 0) {
        if (src_fd >= 0) real_close(src_fd);
        return;
    }

    uint8_t *src = real_mmap(NULL, ssize, PROT_READ, MAP_SHARED, src_fd, 0);
    uint8_t *dst = real_mmap(NULL, (size_t)buf->size, PROT_READ | PROT_WRITE, MAP_SHARED, buf->mem_fd, 0);
    if (src != MAP_FAILED && dst != MAP_FAILED) {
        uint32_t copy_w = (sw < buf->width) ? sw : buf->width;
        uint32_t copy_h = (sh < buf->height) ? sh : buf->height;
        size_t row_bytes = (size_t)copy_w * 4;
        for (uint32_t y = 0; y < copy_h; y++) {
            memcpy(dst + (size_t)y * buf->pitch, src + (size_t)y * spitch, row_bytes);
        }
    }
    if (src != MAP_FAILED) real_munmap(src, ssize);
    if (dst != MAP_FAILED) real_munmap(dst, (size_t)buf->size);
    real_close(src_fd);
}

static int is_vdrm_dev_path(const char *path) {
    if (!path) return 0;
    return (strcmp(path, "/dev/dri/card0") == 0 ||
            strcmp(path, "/dev/dri/renderD128") == 0);
}

static const char *lookup_sysfs_content(const char *path) {
    if (!path) return NULL;
    if (strcmp(path, "/sys/class/drm/card0/device/uevent") == 0) {
        return "DRIVER=vdrm\nPCI_ID=0000:0000\nMODALIAS=platform:vdrm\n";
    }
    if (strcmp(path, "/sys/class/drm/card0/device/vendor") == 0) {
        return "0x1af4\n";
    }
    if (strcmp(path, "/sys/class/drm/card0/device/device") == 0) {
        return "0x1050\n";
    }
    if (strcmp(path, "/sys/class/drm/card0-Virtual-1/status") == 0) {
        return "connected\n";
    }
    if (strcmp(path, "/sys/class/drm/card0-Virtual-1/enabled") == 0) {
        return "enabled\n";
    }
    if (strcmp(path, "/sys/class/drm/card0-Virtual-1/modes") == 0) {
        return "1280x720\n";
    }
    if (strcmp(path, "/sys/class/drm/card0-Virtual-1/dpms") == 0) {
        return "On\n";
    }
    return NULL;
}

static int is_sysfs_dir(const char *path) {
    if (!path) return 0;
    return (strcmp(path, "/sys/class/drm") == 0 ||
            strcmp(path, "/sys/class/drm/") == 0 ||
            strcmp(path, "/sys/class/drm/card0") == 0 ||
            strcmp(path, "/sys/class/drm/card0-Virtual-1") == 0);
}

static int open_sysfs_mem_file(const char *content) {
    size_t len = strlen(content);
    int mfd = create_anon_memfd("vdrm_sysfs", len ? len : 1);
    if (mfd < 0) return -1;
    if (len > 0) {
        ssize_t w = write(mfd, content, len);
        (void)w;
    }
    lseek(mfd, 0, SEEK_SET);
    return mfd;
}

static int handle_virtual_open(const char *pathname) {
    if (is_vdrm_dev_path(pathname)) {
        ensure_bridge_rx();
        if (vdrm_fd < 0) {
            if (pipe2(vdrm_event_pipe, O_NONBLOCK | O_CLOEXEC) < 0) return -1;
            vdrm_fd = vdrm_event_pipe[0];
            fprintf(stderr, "[vdrm] Virtual %s opened (fd=%d)\n", pathname, vdrm_fd);
        }
        return vdrm_fd;
    }

    const char *sys_txt = lookup_sysfs_content(pathname);
    if (sys_txt) {
        return open_sysfs_mem_file(sys_txt);
    }

    return -2;
}

static void fill_fake_mode(struct drm_mode_modeinfo *m) {
    memset(m, 0, sizeof(*m));
    m->clock = 74250;
    m->hdisplay = VDRM_WIDTH;
    m->hsync_start = VDRM_WIDTH + 110;
    m->hsync_end = VDRM_WIDTH + 150;
    m->htotal = VDRM_WIDTH + 370;
    m->vdisplay = VDRM_HEIGHT;
    m->vsync_start = VDRM_HEIGHT + 5;
    m->vsync_end = VDRM_HEIGHT + 10;
    m->vtotal = VDRM_HEIGHT + 30;
    m->vrefresh = VDRM_REFRESH;
    m->flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC;
    m->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
    snprintf(m->name, DRM_DISPLAY_MODE_LEN, "%dx%d", VDRM_WIDTH, VDRM_HEIGHT);
}

#ifdef open
#undef open
#endif
int open(const char *pathname, int flags, ...) {
    init_hooks();
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    int vfd = handle_virtual_open(pathname);
    if (vfd != -2) return vfd;
    return (flags & O_CREAT) ? real_open(pathname, flags, mode) : real_open(pathname, flags);
}

#ifdef open64
#undef open64
#endif
int open64(const char *pathname, int flags, ...) {
    init_hooks();
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    int vfd = handle_virtual_open(pathname);
    if (vfd != -2) return vfd;
    if (real_open64) {
        return (flags & O_CREAT) ? real_open64(pathname, flags, mode) : real_open64(pathname, flags);
    }
    return (flags & O_CREAT) ? real_open(pathname, flags, mode) : real_open(pathname, flags);
}

int __open_2(const char *pathname, int flags) {
    init_hooks();
    int vfd = handle_virtual_open(pathname);
    if (vfd != -2) return vfd;
    if (real___open_2) return real___open_2(pathname, flags);
    return real_open(pathname, flags);
}

#ifdef openat
#undef openat
#endif
int openat(int dirfd, const char *pathname, int flags, ...) {
    init_hooks();
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    int vfd = handle_virtual_open(pathname);
    if (vfd != -2) return vfd;
    return (flags & O_CREAT) ? real_openat(dirfd, pathname, flags, mode)
                             : real_openat(dirfd, pathname, flags);
}

int __openat_2(int dirfd, const char *pathname, int flags) {
    init_hooks();
    int vfd = handle_virtual_open(pathname);
    if (vfd != -2) return vfd;
    if (real___openat_2) return real___openat_2(dirfd, pathname, flags);
    return real_openat(dirfd, pathname, flags);
}

#ifdef fopen
#undef fopen
#endif
FILE *fopen(const char *pathname, const char *mode) {
    init_hooks();
    const char *sys_txt = lookup_sysfs_content(pathname);
    if (sys_txt) {
        int mfd = open_sysfs_mem_file(sys_txt);
        if (mfd >= 0) {
            FILE *fp = fdopen(mfd, mode ? mode : "r");
            if (fp) return fp;
            real_close(mfd);
        }
    }
    return real_fopen(pathname, mode);
}

#ifdef fopen64
#undef fopen64
#endif
FILE *fopen64(const char *pathname, const char *mode) {
    init_hooks();
    const char *sys_txt = lookup_sysfs_content(pathname);
    if (sys_txt) {
        int mfd = open_sysfs_mem_file(sys_txt);
        if (mfd >= 0) {
            FILE *fp = fdopen(mfd, mode ? mode : "r");
            if (fp) return fp;
            real_close(mfd);
        }
    }
    return real_fopen64 ? real_fopen64(pathname, mode) : real_fopen(pathname, mode);
}

static int fill_stat_for_path(const char *pathname, struct stat *st) {
    if (!st) return -1;
    if (is_vdrm_dev_path(pathname)) {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFCHR | 0666;
        st->st_rdev = (226 << 8) | 0;
        return 0;
    }
    if (is_sysfs_dir(pathname)) {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFDIR | 0755;
        st->st_nlink = 2;
        return 0;
    }
    const char *sys_txt = lookup_sysfs_content(pathname);
    if (sys_txt) {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFREG | 0444;
        st->st_nlink = 1;
        st->st_size = (off_t)strlen(sys_txt);
        return 0;
    }
    return 1;
}

int stat(const char *pathname, struct stat *statbuf) {
    init_hooks();
    int r = fill_stat_for_path(pathname, statbuf);
    if (r == 0) return 0;
    return real_stat(pathname, statbuf);
}

int lstat(const char *pathname, struct stat *statbuf) {
    init_hooks();
    int r = fill_stat_for_path(pathname, statbuf);
    if (r == 0) return 0;
    return real_lstat(pathname, statbuf);
}

int fstat(int fd, struct stat *statbuf) {
    init_hooks();
    if (fd == vdrm_fd && vdrm_fd >= 0 && statbuf) {
        memset(statbuf, 0, sizeof(*statbuf));
        statbuf->st_mode = S_IFCHR | 0666;
        statbuf->st_rdev = (226 << 8) | 0;
        return 0;
    }
    return real_fstat(fd, statbuf);
}

DIR *opendir(const char *name) {
    init_hooks();
    if (is_sysfs_dir(name)) {
        vdrm_dir_t *d = calloc(1, sizeof(vdrm_dir_t));
        if (!d) return NULL;
        d->is_virtual_dir = 1;
        d->idx = 0;
        return (DIR *)d;
    }
    return real_opendir(name);
}

struct dirent *readdir(DIR *dirp) {
    init_hooks();
    vdrm_dir_t *d = (vdrm_dir_t *)dirp;
    if (d && d->is_virtual_dir) {
        static struct dirent entry;
        static const char *entries[] = {
            ".", "..", "card0", "card0-Virtual-1", NULL
        };
        if (!entries[d->idx]) return NULL;
        memset(&entry, 0, sizeof(entry));
        entry.d_ino = (ino_t)(d->idx + 1);
        entry.d_type = DT_DIR;
        strncpy(entry.d_name, entries[d->idx], sizeof(entry.d_name) - 1);
        d->idx++;
        return &entry;
    }
    return real_readdir(dirp);
}

int closedir(DIR *dirp) {
    init_hooks();
    vdrm_dir_t *d = (vdrm_dir_t *)dirp;
    if (d && d->is_virtual_dir) {
        free(d);
        return 0;
    }
    return real_closedir(dirp);
}

static int vdrm_ioctl_impl(int fd, unsigned long req, void *arg) {
    if (fd != vdrm_fd || vdrm_fd < 0) {
        return real_ioctl(fd, req, arg);
    }

    switch (req) {
        case DRM_IOCTL_VERSION: {
            struct drm_version *v = (struct drm_version *)arg;
            const char *name = "vdrm";
            const char *date = "20261206";
            const char *desc = "Rootless Virtual DRM/KMS (Screen Bridge)";
            v->version_major = 1;
            v->version_minor = 2;
            v->version_patchlevel = 0;
            if (v->name && v->name_len > 0) strncpy(v->name, name, v->name_len);
            v->name_len = strlen(name);
            if (v->date && v->date_len > 0) strncpy(v->date, date, v->date_len);
            v->date_len = strlen(date);
            if (v->desc && v->desc_len > 0) strncpy(v->desc, desc, v->desc_len);
            v->desc_len = strlen(desc);
            return 0;
        }

        case DRM_IOCTL_GET_MAGIC: {
            struct drm_auth *auth = (struct drm_auth *)arg;
            auth->magic = 1;
            return 0;
        }

        case DRM_IOCTL_AUTH_MAGIC:
            return 0;

        case DRM_IOCTL_GET_CAP: {
            struct drm_get_cap *cap = (struct drm_get_cap *)arg;
            switch (cap->capability) {
                case DRM_CAP_DUMB_BUFFER:
                case DRM_CAP_TIMESTAMP_MONOTONIC:
                    cap->value = 1;
                    break;
                case DRM_CAP_PRIME:
                    cap->value = DRM_PRIME_CAP_EXPORT | DRM_PRIME_CAP_IMPORT;
                    break;
                case DRM_CAP_CURSOR_WIDTH:
                case DRM_CAP_CURSOR_HEIGHT:
                    cap->value = 64;
                    break;
                default:
                    cap->value = 0;
                    break;
            }
            return 0;
        }

        case DRM_IOCTL_SET_CLIENT_CAP:
            return 0;

        case DRM_IOCTL_MODE_GETRESOURCES: {
            struct drm_mode_card_res *res = (struct drm_mode_card_res *)arg;
            if (res->count_fbs >= 1 && res->fb_id_ptr) {
                uint32_t *fb_ptr = (uint32_t *)(uintptr_t)res->fb_id_ptr;
                fb_ptr[0] = active_fb_id ? active_fb_id : 100;
            }
            res->count_fbs = 1;
            if (res->count_crtcs >= 1 && res->crtc_id_ptr) {
                uint32_t *crtc_ptr = (uint32_t *)(uintptr_t)res->crtc_id_ptr;
                crtc_ptr[0] = VDRM_CRTC_ID;
            }
            res->count_crtcs = 1;
            if (res->count_connectors >= 1 && res->connector_id_ptr) {
                uint32_t *conn_ptr = (uint32_t *)(uintptr_t)res->connector_id_ptr;
                conn_ptr[0] = VDRM_CONN_ID;
            }
            res->count_connectors = 1;
            if (res->count_encoders >= 1 && res->encoder_id_ptr) {
                uint32_t *enc_ptr = (uint32_t *)(uintptr_t)res->encoder_id_ptr;
                enc_ptr[0] = VDRM_ENC_ID;
            }
            res->count_encoders = 1;
            res->min_width = 64;
            res->max_width = 4096;
            res->min_height = 64;
            res->max_height = 4096;
            return 0;
        }

        case DRM_IOCTL_MODE_GETPLANERESOURCES: {
            struct drm_mode_get_plane_res *pres = (struct drm_mode_get_plane_res *)arg;
            if (pres->count_planes >= 1 && pres->plane_id_ptr) {
                uint32_t *pptr = (uint32_t *)(uintptr_t)pres->plane_id_ptr;
                pptr[0] = VDRM_PLANE_ID;
            }
            pres->count_planes = 1;
            return 0;
        }

        case DRM_IOCTL_MODE_GETPLANE: {
            struct drm_mode_get_plane *p = (struct drm_mode_get_plane *)arg;
            p->plane_id = VDRM_PLANE_ID;
            p->crtc_id = VDRM_CRTC_ID;
            p->fb_id = active_fb_id;
            p->possible_crtcs = 1;
            p->gamma_size = 0;
            if (p->count_format_types >= 1 && p->format_type_ptr) {
                uint32_t *fmts = (uint32_t *)(uintptr_t)p->format_type_ptr;
                fmts[0] = 0x34325258;
            }
            p->count_format_types = 1;
            return 0;
        }

        case DRM_IOCTL_MODE_GETCONNECTOR: {
            struct drm_mode_get_connector *conn = (struct drm_mode_get_connector *)arg;
            conn->encoder_id = VDRM_ENC_ID;
            conn->connector_type = DRM_MODE_CONNECTOR_VIRTUAL;
            conn->connector_type_id = 1;
            conn->connection = 1;
            conn->mm_width = 300;
            conn->mm_height = 170;
            conn->subpixel = 1;
            if (conn->count_modes >= 1 && conn->modes_ptr) {
                struct drm_mode_modeinfo *modes = (struct drm_mode_modeinfo *)(uintptr_t)conn->modes_ptr;
                fill_fake_mode(&modes[0]);
            }
            conn->count_modes = 1;
            if (conn->count_encoders >= 1 && conn->encoders_ptr) {
                uint32_t *encs = (uint32_t *)(uintptr_t)conn->encoders_ptr;
                encs[0] = VDRM_ENC_ID;
            }
            conn->count_encoders = 1;
            if (conn->count_props >= 1 && conn->props_ptr && conn->prop_values_ptr) {
                uint32_t *props = (uint32_t *)(uintptr_t)conn->props_ptr;
                uint64_t *vals = (uint64_t *)(uintptr_t)conn->prop_values_ptr;
                props[0] = VDRM_PROP_EDID_ID;
                vals[0] = VDRM_BLOB_EDID_ID;
            }
            conn->count_props = 1;
            return 0;
        }

        case DRM_IOCTL_MODE_GETENCODER: {
            struct drm_mode_get_encoder *enc = (struct drm_mode_get_encoder *)arg;
            enc->encoder_type = DRM_MODE_ENCODER_VIRTUAL;
            enc->crtc_id = VDRM_CRTC_ID;
            enc->possible_crtcs = 1;
            enc->possible_clones = 0;
            return 0;
        }

        case DRM_IOCTL_MODE_GETCRTC: {
            struct drm_mode_crtc *crtc = (struct drm_mode_crtc *)arg;
            crtc->fb_id = active_fb_id;
            crtc->x = 0;
            crtc->y = 0;
            crtc->mode_valid = 1;
            fill_fake_mode(&crtc->mode);
            return 0;
        }

        case DRM_IOCTL_MODE_OBJ_GETPROPERTIES: {
            struct drm_mode_obj_get_properties *gp = (struct drm_mode_obj_get_properties *)arg;
            if (gp->count_props >= 1 && gp->props_ptr && gp->prop_values_ptr) {
                uint32_t *props = (uint32_t *)(uintptr_t)gp->props_ptr;
                uint64_t *vals = (uint64_t *)(uintptr_t)gp->prop_values_ptr;
                props[0] = VDRM_PROP_EDID_ID;
                vals[0] = VDRM_BLOB_EDID_ID;
            }
            gp->count_props = 1;
            return 0;
        }

        case DRM_IOCTL_MODE_GETPROPBLOB: {
            static const uint8_t dummy_edid[128] = {
                0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00
            };
            struct drm_mode_get_blob *b = (struct drm_mode_get_blob *)arg;
            if (b->data && b->length >= sizeof(dummy_edid)) {
                memcpy((void *)(uintptr_t)b->data, dummy_edid, sizeof(dummy_edid));
            }
            b->length = sizeof(dummy_edid);
            return 0;
        }

        case DRM_IOCTL_PRIME_HANDLE_TO_FD: {
            struct drm_prime_handle *p = (struct drm_prime_handle *)arg;
            for (int i = 0; i < MAX_DUMB_BUFFERS; i++) {
                if (buffers[i].in_use && buffers[i].handle == p->handle && buffers[i].mem_fd >= 0) {
                    int dup_fd = dup(buffers[i].mem_fd);
                    if (dup_fd < 0) {
                        errno = EMFILE;
                        return -1;
                    }
                    p->fd = dup_fd;
                    return 0;
                }
            }
            errno = EINVAL;
            return -1;
        }

        case DRM_IOCTL_PRIME_FD_TO_HANDLE: {
            struct drm_prime_handle *p = (struct drm_prime_handle *)arg;
            if (p->fd < 0) {
                errno = EBADF;
                return -1;
            }
            struct stat st;
            if (fstat(p->fd, &st) < 0) {
                errno = EBADF;
                return -1;
            }
            for (int i = 0; i < MAX_DUMB_BUFFERS; i++) {
                if (!buffers[i].in_use) {
                    buffers[i].in_use = 1;
                    buffers[i].handle = next_handle++;
                    buffers[i].width = VDRM_WIDTH;
                    buffers[i].height = VDRM_HEIGHT;
                    buffers[i].bpp = 32;
                    buffers[i].pitch = VDRM_WIDTH * 4;
                    buffers[i].size = (uint64_t)(st.st_size > 0 ? st.st_size : VDRM_WIDTH * VDRM_HEIGHT * 4);
                    buffers[i].mem_fd = dup(p->fd);
                    buffers[i].map_offset = ((uint64_t)(i + 1)) << 32;
                    p->handle = buffers[i].handle;
                    return 0;
                }
            }
            errno = ENOSPC;
            return -1;
        }

        case DRM_IOCTL_MODE_CREATE_DUMB: {
            struct drm_mode_create_dumb *d = (struct drm_mode_create_dumb *)arg;
            for (int i = 0; i < MAX_DUMB_BUFFERS; i++) {
                if (!buffers[i].in_use) {
                    uint32_t pitch = d->width * ((d->bpp + 7) / 8);
                    uint64_t size = (uint64_t)pitch * d->height;
                    int mfd = create_anon_memfd("vdrm_dumb", size);
                    if (mfd < 0) {
                        errno = ENOMEM;
                        return -1;
                    }
                    buffers[i].in_use = 1;
                    buffers[i].handle = next_handle++;
                    buffers[i].width = d->width;
                    buffers[i].height = d->height;
                    buffers[i].bpp = d->bpp;
                    buffers[i].pitch = pitch;
                    buffers[i].size = size;
                    buffers[i].mem_fd = mfd;
                    buffers[i].map_offset = ((uint64_t)(i + 1)) << 32;

                    copy_latest_screen_to_dumb(&buffers[i]);

                    d->handle = buffers[i].handle;
                    d->pitch = pitch;
                    d->size = size;
                    return 0;
                }
            }
            errno = ENOSPC;
            return -1;
        }

        case DRM_IOCTL_MODE_MAP_DUMB: {
            struct drm_mode_map_dumb *m = (struct drm_mode_map_dumb *)arg;
            for (int i = 0; i < MAX_DUMB_BUFFERS; i++) {
                if (buffers[i].in_use && buffers[i].handle == m->handle) {
                    copy_latest_screen_to_dumb(&buffers[i]);
                    m->offset = buffers[i].map_offset;
                    return 0;
                }
            }
            errno = EINVAL;
            return -1;
        }

        case DRM_IOCTL_MODE_ADDFB: {
            struct drm_mode_fb_cmd *fb = (struct drm_mode_fb_cmd *)arg;
            for (int i = 0; i < MAX_DUMB_BUFFERS; i++) {
                if (!fbs[i].in_use) {
                    fbs[i].in_use = 1;
                    fbs[i].fb_id = next_fb_id++;
                    fbs[i].handle = fb->handle;
                    fbs[i].width = fb->width;
                    fbs[i].height = fb->height;
                    fbs[i].pitch = fb->pitch;
                    fbs[i].bpp = fb->bpp;
                    fb->fb_id = fbs[i].fb_id;
                    return 0;
                }
            }
            errno = ENOSPC;
            return -1;
        }

        case DRM_IOCTL_MODE_ADDFB2: {
            struct drm_mode_fb_cmd2 *fb = (struct drm_mode_fb_cmd2 *)arg;
            for (int i = 0; i < MAX_DUMB_BUFFERS; i++) {
                if (!fbs[i].in_use) {
                    fbs[i].in_use = 1;
                    fbs[i].fb_id = next_fb_id++;
                    fbs[i].handle = fb->handles[0];
                    fbs[i].width = fb->width;
                    fbs[i].height = fb->height;
                    fbs[i].pitch = fb->pitches[0];
                    fbs[i].bpp = 32;
                    fb->fb_id = fbs[i].fb_id;
                    return 0;
                }
            }
            errno = ENOSPC;
            return -1;
        }

        case DRM_IOCTL_MODE_SETCRTC: {
            struct drm_mode_crtc *crtc = (struct drm_mode_crtc *)arg;
            active_fb_id = crtc->fb_id;
            return 0;
        }

        case DRM_IOCTL_MODE_DIRTYFB:
            return 0;

        case DRM_IOCTL_MODE_PAGE_FLIP: {
            struct drm_mode_crtc_page_flip *flip = (struct drm_mode_crtc_page_flip *)arg;
            active_fb_id = flip->fb_id;
            for (int i = 0; i < MAX_DUMB_BUFFERS; i++) {
                if (fbs[i].in_use && fbs[i].fb_id == active_fb_id) {
                    for (int j = 0; j < MAX_DUMB_BUFFERS; j++) {
                        if (buffers[j].in_use && buffers[j].handle == fbs[i].handle) {
                            copy_latest_screen_to_dumb(&buffers[j]);
                        }
                    }
                }
            }
            if (flip->flags & DRM_MODE_PAGE_FLIP_EVENT) {
                struct drm_event_vblank ev;
                memset(&ev, 0, sizeof(ev));
                ev.base.type = DRM_EVENT_FLIP_COMPLETE;
                ev.base.length = sizeof(ev);
                ev.user_data = flip->user_data;
                ev.crtc_id = flip->crtc_id;
                write(vdrm_event_pipe[1], &ev, sizeof(ev));
            }
            return 0;
        }

        case DRM_IOCTL_MODE_ATOMIC: {
            struct drm_mode_atomic *at = (struct drm_mode_atomic *)arg;
            if (!(at->flags & DRM_MODE_ATOMIC_TEST_ONLY) && (at->flags & DRM_MODE_PAGE_FLIP_EVENT)) {
                struct drm_event_vblank ev;
                memset(&ev, 0, sizeof(ev));
                ev.base.type = DRM_EVENT_FLIP_COMPLETE;
                ev.base.length = sizeof(ev);
                ev.user_data = at->user_data;
                ev.crtc_id = VDRM_CRTC_ID;
                write(vdrm_event_pipe[1], &ev, sizeof(ev));
            }
            return 0;
        }

        case DRM_IOCTL_MODE_RMFB: {
            uint32_t fb_id = *(uint32_t *)arg;
            for (int i = 0; i < MAX_DUMB_BUFFERS; i++) {
                if (fbs[i].in_use && fbs[i].fb_id == fb_id) {
                    fbs[i].in_use = 0;
                    return 0;
                }
            }
            return 0;
        }

        case DRM_IOCTL_MODE_DESTROY_DUMB: {
            struct drm_mode_destroy_dumb *d = (struct drm_mode_destroy_dumb *)arg;
            for (int i = 0; i < MAX_DUMB_BUFFERS; i++) {
                if (buffers[i].in_use && buffers[i].handle == d->handle) {
                    if (buffers[i].mem_fd >= 0) real_close(buffers[i].mem_fd);
                    memset(&buffers[i], 0, sizeof(buffers[i]));
                    return 0;
                }
            }
            return 0;
        }

        case DRM_IOCTL_DROP_MASTER:
        case DRM_IOCTL_SET_MASTER:
            return 0;

        default:
            fprintf(stderr, "[vdrm] Unhandled ioctl: 0x%lx\n", req);
            errno = ENOTTY;
            return -1;
    }
}

#ifdef ioctl
#undef ioctl
#endif

int ioctl(int fd, int request, ...) {
    init_hooks();
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    return vdrm_ioctl_impl(fd, (unsigned long)(unsigned int)request, arg);
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    init_hooks();
    if (fd == vdrm_fd && vdrm_fd >= 0) {
        for (int i = 0; i < MAX_DUMB_BUFFERS; i++) {
            if (buffers[i].in_use && buffers[i].map_offset == (uint64_t)offset) {
                void *ptr = real_mmap(addr, length, prot, flags, buffers[i].mem_fd, 0);
                buffers[i].mapped_ptr = ptr;
                return ptr;
            }
        }
        errno = EINVAL;
        return MAP_FAILED;
    }
    return real_mmap(addr, length, prot, flags, fd, offset);
}

int poll(struct pollfd *fds, nfds_t nfds, int timeout) {
    init_hooks();
    for (nfds_t i = 0; i < nfds; i++) {
        if (fds[i].fd == vdrm_fd && vdrm_fd >= 0) {
            fds[i].fd = vdrm_event_pipe[0];
        }
    }
    int ret = real_poll(fds, nfds, timeout);
    for (nfds_t i = 0; i < nfds; i++) {
        if (fds[i].fd == vdrm_event_pipe[0] && vdrm_fd >= 0) {
            fds[i].fd = vdrm_fd;
        }
    }
    return ret;
}

ssize_t read(int fd, void *buf, size_t count) {
    init_hooks();
    if (fd == vdrm_fd && vdrm_fd >= 0) {
        return real_read(vdrm_event_pipe[0], buf, count);
    }
    return real_read(fd, buf, count);
}

int close(int fd) {
    init_hooks();
    if (fd == vdrm_fd && vdrm_fd >= 0) {
        real_close(vdrm_event_pipe[0]);
        real_close(vdrm_event_pipe[1]);
        vdrm_fd = -1;
        return 0;
    }
    return real_close(fd);
}
