#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint64_t size;
    uint32_t fb_id;
} vdrm_frame_meta_t;

int main(void) {
    const char *sock_path = getenv("VDRM_SOCK_PATH");
    if (!sock_path || !sock_path[0]) {
        fprintf(stderr, "Set VDRM_SOCK_PATH first\n");
        return 1;
    }

    uint32_t w = 1280, h = 720, pitch = 1280 * 4;
    size_t sz = (size_t)pitch * h;
    int mfd = (int)syscall(SYS_memfd_create, "sim_screen", MFD_CLOEXEC);
    ftruncate(mfd, (off_t)sz);

    uint8_t *px = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    for (uint32_t y = 0; y < h; y++) {
        uint32_t *row = (uint32_t *)(px + (size_t)y * pitch);
        for (uint32_t x = 0; x < w; x++) {
            uint8_t r = (uint8_t)((x * 255) / w);
            uint8_t g = (uint8_t)((y * 255) / h);
            uint8_t b = 200;
            row[x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        }
    }
    munmap(px, sz);

    int sfd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);

    vdrm_frame_meta_t meta = { .width = w, .height = h, .pitch = pitch, .size = sz, .fb_id = 100 };
    struct iovec iov = { .iov_base = &meta, .iov_len = sizeof(meta) };
    char cmsg_buf[CMSG_SPACE(sizeof(int))] = {0};

    struct msghdr msg = {0};
    msg.msg_name = &addr;
    msg.msg_namelen = sizeof(addr);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &mfd, sizeof(int));

    for (int i = 0; i < 15; i++) {
        sendmsg(sfd, &msg, MSG_DONTWAIT);
        usleep(80000);
    }
    close(sfd);
    close(mfd);
    printf("Sent simulated screen frames to %s\n", sock_path);
    return 0;
}
