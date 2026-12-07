#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "unix_abi.h"
#include "enc_ipc.h"

typedef int32_t NTSTATUS;
#define STATUS_SUCCESS 0
typedef NTSTATUS (*unixlib_entry_t)(void *args);

typedef struct EncClient {
    pthread_mutex_t lock;
    int fd;
    uint8_t *shm;
} EncClient;

static void get_sock_path(char *out, size_t cap)
{
    const char *env = getenv("VDLINUX_ENC_SOCK");
    if (env && env[0]) {
        snprintf(out, cap, "%s", env);
    } else {
        snprintf(out, cap, "/tmp/vdlinux-enc-%u.sock", (unsigned)getuid());
    }
}

static int recv_shm_fd(int sock_fd)
{
    char byte = 0;
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } u;
    memset(&u, 0, sizeof(u));

    struct msghdr msg = { 0 };
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = u.buf;
    msg.msg_controllen = sizeof(u.buf);

    if (recvmsg(sock_fd, &msg, 0) != 1) return -1;
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) return -1;
    int fd = -1;
    memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
    return fd;
}

static EncClient *connect_daemon(void)
{
    char path[108];
    get_sock_path(path, sizeof(path));

    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return NULL;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[vdlinux-amf] Failed to connect to %s: %s\n", path, strerror(errno));
        close(fd);
        return NULL;
    }

    int shm_fd = recv_shm_fd(fd);
    if (shm_fd < 0) {
        close(fd);
        return NULL;
    }

    uint8_t *shm = mmap(NULL, VD_ENC_SHM_TOTAL_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    close(shm_fd);
    if (shm == MAP_FAILED) {
        close(fd);
        return NULL;
    }

    EncClient *c = (EncClient *)calloc(1, sizeof(EncClient));
    if (!c) {
        munmap(shm, VD_ENC_SHM_TOTAL_SIZE);
        close(fd);
        return NULL;
    }
    pthread_mutex_init(&c->lock, NULL);
    c->fd = fd;
    c->shm = shm;
    return c;
}

static void disconnect_daemon(EncClient *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    if (c->shm) {
        munmap(c->shm, VD_ENC_SHM_TOTAL_SIZE);
        c->shm = NULL;
    }
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    pthread_mutex_unlock(&c->lock);
    pthread_mutex_destroy(&c->lock);
    free(c);
}

static int rpc_call_locked(EncClient *c, const struct vd_enc_req *req, struct vd_enc_resp *resp)
{
    if (!c || c->fd < 0) return 0;
    if (send(c->fd, req, sizeof(*req), MSG_NOSIGNAL) != (ssize_t)sizeof(*req)) return 0;
    if (recv(c->fd, resp, sizeof(*resp), 0) != (ssize_t)sizeof(*resp)) return 0;
    return 1;
}

static NTSTATUS u_init(void *args)
{
    struct vd_amf_init_params *p = (struct vd_amf_init_params *)args;
    EncClient *c = connect_daemon();
    if (!c) {
        p->ok = 0;
        return STATUS_SUCCESS;
    }
    struct vd_enc_req req = { .op = VD_ENC_OP_INIT };
    struct vd_enc_resp resp = { 0 };
    pthread_mutex_lock(&c->lock);
    int ok = rpc_call_locked(c, &req, &resp) && resp.ok;
    pthread_mutex_unlock(&c->lock);
    disconnect_daemon(c);
    p->ok = ok;
    fprintf(stderr, "[vdlinux-amf] AMFInitialize() -> %d (daemon IPC)\n", p->ok);
    return STATUS_SUCCESS;
}

static NTSTATUS u_create_encoder(void *args)
{
    struct vd_amf_create_encoder_params *p = (struct vd_amf_create_encoder_params *)args;
    EncClient *c = connect_daemon();
    p->handle = (uint64_t)(uintptr_t)c;
    return STATUS_SUCCESS;
}

static NTSTATUS u_release_encoder(void *args)
{
    struct vd_amf_release_encoder_params *p = (struct vd_amf_release_encoder_params *)args;
    EncClient *c = (EncClient *)(uintptr_t)p->handle;
    disconnect_daemon(c);
    return STATUS_SUCCESS;
}

static NTSTATUS u_apply_codec(void *args)
{
    struct vd_amf_apply_codec_params *p = (struct vd_amf_apply_codec_params *)args;
    EncClient *c = (EncClient *)(uintptr_t)p->handle;
    if (!c) { p->ok = 0; return STATUS_SUCCESS; }
    struct vd_enc_req req = {
        .op = VD_ENC_OP_APPLY_CODEC,
        .codec = p->codec,
        .width = p->width,
        .height = p->height,
    };
    struct vd_enc_resp resp = { 0 };
    pthread_mutex_lock(&c->lock);
    p->ok = rpc_call_locked(c, &req, &resp) && resp.ok;
    p->want_readback = resp.out_index;
    pthread_mutex_unlock(&c->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS u_set_bitrate(void *args)
{
    struct vd_amf_set_bitrate_params *p = (struct vd_amf_set_bitrate_params *)args;
    EncClient *c = (EncClient *)(uintptr_t)p->handle;
    if (!c || p->bitrate <= 0) return STATUS_SUCCESS;
    struct vd_enc_req req = { .op = VD_ENC_OP_SET_BITRATE, .bitrate = p->bitrate };
    struct vd_enc_resp resp = { 0 };
    pthread_mutex_lock(&c->lock);
    rpc_call_locked(c, &req, &resp);
    pthread_mutex_unlock(&c->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS u_set_framerate(void *args)
{
    struct vd_amf_set_framerate_params *p = (struct vd_amf_set_framerate_params *)args;
    EncClient *c = (EncClient *)(uintptr_t)p->handle;
    if (!c || p->framerate <= 0) return STATUS_SUCCESS;
    struct vd_enc_req req = { .op = VD_ENC_OP_SET_FRAMERATE, .framerate = p->framerate };
    struct vd_enc_resp resp = { 0 };
    pthread_mutex_lock(&c->lock);
    rpc_call_locked(c, &req, &resp);
    pthread_mutex_unlock(&c->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS u_submit_frame(void *args)
{
    struct vd_amf_submit_frame_params *p = (struct vd_amf_submit_frame_params *)args;
    EncClient *c = (EncClient *)(uintptr_t)p->handle;
    if (!c) { p->ok = 0; return STATUS_SUCCESS; }

    pthread_mutex_lock(&c->lock);
    int has_bgra = 0;
    int out_pitch = p->width * 4;
    if (p->bgra_ptr && p->row_pitch > 0 && p->width > 0 && p->height > 0 && !getenv("VDLINUX_TEST_PATTERN")) {
        size_t row_bytes = (size_t)p->width * 4u;
        size_t total_bytes = row_bytes * (size_t)p->height;
        if (total_bytes <= VD_ENC_SHM_IN_SIZE) {
            const uint8_t *src = (const uint8_t *)(uintptr_t)p->bgra_ptr;
            uint8_t *dst = c->shm + VD_ENC_SHM_IN_OFFSET;
            if (p->row_pitch == (int32_t)row_bytes) {
                memcpy(dst, src, total_bytes);
            } else {
                for (int y = 0; y < p->height; y++) {
                    memcpy(dst + (size_t)y * row_bytes, src + (size_t)y * (size_t)p->row_pitch, row_bytes);
                }
            }
            has_bgra = 1;
        }
    }

    struct vd_enc_req req = {
        .op = VD_ENC_OP_SUBMIT,
        .width = p->width,
        .height = p->height,
        .row_pitch = out_pitch,
        .buffer_index = p->buffer_index,
        .force_keyframe = p->force_keyframe,
        .has_bgra = has_bgra,
    };
    struct vd_enc_resp resp = { 0 };
    p->ok = rpc_call_locked(c, &req, &resp) && resp.ok;
    pthread_mutex_unlock(&c->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS u_flush(void *args)
{
    struct vd_amf_flush_params *p = (struct vd_amf_flush_params *)args;
    EncClient *c = (EncClient *)(uintptr_t)p->handle;
    if (!c) return STATUS_SUCCESS;
    struct vd_enc_req req = { .op = VD_ENC_OP_FLUSH };
    struct vd_enc_resp resp = { 0 };
    pthread_mutex_lock(&c->lock);
    rpc_call_locked(c, &req, &resp);
    pthread_mutex_unlock(&c->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS u_acquire_output(void *args)
{
    struct vd_amf_acquire_output_params *p = (struct vd_amf_acquire_output_params *)args;
    EncClient *c = (EncClient *)(uintptr_t)p->handle;
    if (!c) { p->ok = 0; return STATUS_SUCCESS; }

    struct vd_enc_req req = { .op = VD_ENC_OP_ACQUIRE };
    struct vd_enc_resp resp = { 0 };
    pthread_mutex_lock(&c->lock);
    if (rpc_call_locked(c, &req, &resp) && resp.ok && resp.out_size > 0) {
        p->out_ptr = (uint64_t)(uintptr_t)(c->shm + VD_ENC_SHM_OUT_OFFSET);
        p->out_size = resp.out_size;
        p->out_index = resp.out_index;
        p->ok = 1;
    } else {
        p->out_ptr = 0;
        p->out_size = 0;
        p->out_index = -1;
        p->ok = 0;
    }
    pthread_mutex_unlock(&c->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS u_release_output(void *args)
{
    struct vd_amf_release_output_params *p = (struct vd_amf_release_output_params *)args;
    EncClient *c = (EncClient *)(uintptr_t)p->handle;
    if (!c) return STATUS_SUCCESS;
    struct vd_enc_req req = { .op = VD_ENC_OP_RELEASE };
    struct vd_enc_resp resp = { 0 };
    pthread_mutex_lock(&c->lock);
    rpc_call_locked(c, &req, &resp);
    pthread_mutex_unlock(&c->lock);
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] = {
    u_init,
    u_create_encoder,
    u_release_encoder,
    u_apply_codec,
    u_set_bitrate,
    u_set_framerate,
    u_submit_frame,
    u_flush,
    u_acquire_output,
    u_release_output,
};
