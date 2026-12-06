#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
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

static int create_memfd_sz(const char *name, size_t size) {
    int fd = (int)syscall(SYS_memfd_create, name, MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void push_frame_fd(const char *sock_path, int mem_fd,
                          uint32_t w, uint32_t h, uint32_t pitch, uint64_t size) {
    int sfd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sfd < 0) return;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);

    vdrm_frame_meta_t meta = {
        .width = w,
        .height = h,
        .pitch = pitch,
        .size = size,
        .fb_id = 100,
    };

    struct iovec iov = { .iov_base = &meta, .iov_len = sizeof(meta) };
    char cmsg_buf[CMSG_SPACE(sizeof(int))];
    memset(cmsg_buf, 0, sizeof(cmsg_buf));

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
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
    memcpy(CMSG_DATA(cmsg), &mem_fd, sizeof(int));

    sendmsg(sfd, &msg, MSG_DONTWAIT);
    close(sfd);
}

JNIEXPORT void JNICALL
Java_com_example_vdrmbridge_ScreenCaptureService_nativeSendRgbaFrame(
        JNIEnv *env, jobject thiz,
        jstring jSockPath, jobject jByteBuffer,
        jint width, jint height, jint rowStride, jint pixelStride) {
    (void)thiz;
    if (!jSockPath || !jByteBuffer || width <= 0 || height <= 0) return;

    const char *sock_path = (*env)->GetStringUTFChars(env, jSockPath, NULL);
    uint8_t *src = (uint8_t *)(*env)->GetDirectBufferAddress(env, jByteBuffer);
    if (!sock_path || !src) {
        if (sock_path) (*env)->ReleaseStringUTFChars(env, jSockPath, sock_path);
        return;
    }

    uint32_t w = (uint32_t)width;
    uint32_t h = (uint32_t)height;
    uint32_t out_pitch = w * 4;
    size_t out_size = (size_t)out_pitch * h;

    int mfd = create_memfd_sz("vdrm_screen_fb", out_size);
    if (mfd >= 0) {
        uint8_t *dst = mmap(NULL, out_size, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
        if (dst != MAP_FAILED) {
            int pstride = (pixelStride > 0) ? pixelStride : 4;
            for (uint32_t y = 0; y < h; y++) {
                const uint8_t *srow = src + (size_t)y * (size_t)rowStride;
                uint32_t *drow = (uint32_t *)(dst + (size_t)y * out_pitch);
                for (uint32_t x = 0; x < w; x++) {
                    const uint8_t *px = srow + (size_t)x * (size_t)pstride;
                    uint8_t r = px[0];
                    uint8_t g = px[1];
                    uint8_t b = px[2];
                    drow[x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
                }
            }
            munmap(dst, out_size);
            push_frame_fd(sock_path, mfd, w, h, out_pitch, (uint64_t)out_size);
        }
        close(mfd);
    }

    (*env)->ReleaseStringUTFChars(env, jSockPath, sock_path);
}
