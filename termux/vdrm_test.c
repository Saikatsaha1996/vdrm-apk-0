#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

typedef struct {
    struct drm_mode_create_dumb creq;
    uint32_t fb_id;
    uint8_t *map;
} dumb_target_t;

static volatile int flip_pending = 0;

static void page_flip_handler(int fd, unsigned int frame, unsigned int sec,
                              unsigned int usec, void *data) {
    (void)fd; (void)frame; (void)sec; (void)usec; (void)data;
    flip_pending = 0;
}

static int create_target(int fd, uint32_t w, uint32_t h, dumb_target_t *t) {
    memset(t, 0, sizeof(*t));
    t->creq.width = w;
    t->creq.height = h;
    t->creq.bpp = 32;
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &t->creq) < 0) return -1;
    if (drmModeAddFB(fd, w, h, 24, 32, t->creq.pitch, t->creq.handle, &t->fb_id) < 0) return -1;

    struct drm_mode_map_dumb mreq = { .handle = t->creq.handle };
    if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) return -1;

    t->map = mmap(0, t->creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
    return (t->map == MAP_FAILED) ? -1 : 0;
}

static void save_ppm(const char *path, uint8_t *map, uint32_t w, uint32_t h, uint32_t pitch) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return;
    fprintf(fp, "P6\n%u %u\n255\n", w, h);
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *row = map + (size_t)y * pitch;
        for (uint32_t x = 0; x < w; x++) {
            uint8_t rgb[3] = { row[x * 4 + 2], row[x * 4 + 1], row[x * 4 + 0] };
            fwrite(rgb, 1, 3, fp);
        }
    }
    fclose(fp);
}

int main(void) {
    int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        perror("open /dev/dri/card0");
        return 1;
    }

    drmVersionPtr ver = drmGetVersion(fd);
    if (ver) {
        printf("Driver: %s v%d.%d.%d (%s)\n",
               ver->name, ver->version_major, ver->version_minor,
               ver->version_patchlevel, ver->desc);
        drmFreeVersion(ver);
    }

    drmModeRes *res = drmModeGetResources(fd);
    if (!res || res->count_connectors < 1 || res->count_crtcs < 1) {
        fprintf(stderr, "Failed to get DRM resources\n");
        return 1;
    }

    drmModeConnector *conn = drmModeGetConnector(fd, res->connectors[0]);
    uint32_t w = conn->modes[0].hdisplay;
    uint32_t h = conn->modes[0].vdisplay;

    dumb_target_t buf[2];
    if (create_target(fd, w, h, &buf[0]) < 0 || create_target(fd, w, h, &buf[1]) < 0) {
        perror("create_target");
        return 1;
    }

    drmModeSetCrtc(fd, res->crtcs[0], buf[0].fb_id, 0, 0,
                   &conn->connector_id, 1, &conn->modes[0]);

    drmEventContext evctx;
    memset(&evctx, 0, sizeof(evctx));
    evctx.version = DRM_EVENT_CONTEXT_VERSION;
    evctx.page_flip_handler = page_flip_handler;

    const char *tmpdir = getenv("TMPDIR");
    char out_ppm[300];
    snprintf(out_ppm, sizeof(out_ppm), "%s/vdrm_screen_capture.ppm", tmpdir ? tmpdir : ".");

    int front = 0;
    for (uint32_t frame = 1; frame <= 10; frame++) {
        int back = 1 - front;
        flip_pending = 1;
        if (drmModePageFlip(fd, res->crtcs[0], buf[back].fb_id,
                            DRM_MODE_PAGE_FLIP_EVENT, NULL) < 0) {
            perror("drmModePageFlip");
            break;
        }
        while (flip_pending) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            if (poll(&pfd, 1, 1000) > 0 && (pfd.revents & POLLIN)) {
                drmHandleEvent(fd, &evctx);
            }
        }
        save_ppm(out_ppm, buf[back].map, w, h, buf[back].creq.pitch);
        front = back;
        usleep(100000);
    }

    printf("Captured latest frame to %s\n", out_ppm);

    for (int i = 0; i < 2; i++) {
        munmap(buf[i].map, buf[i].creq.size);
        drmModeRmFB(fd, buf[i].fb_id);
        struct drm_mode_destroy_dumb dreq = { .handle = buf[i].creq.handle };
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    }
    drmModeFreeConnector(conn);
    drmModeFreeResources(res);
    close(fd);
    return 0;
}
