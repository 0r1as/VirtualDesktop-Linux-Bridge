#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>

#include "enc_ipc.h"
#include "pw_capture.h"
#include "input_audio_bridge.h"
#include "vr_shm.h"

enum VideoCodec {
    CODEC_AUTOMATIC = 0,
    CODEC_H264 = 1,
    CODEC_HEVC = 2,
    CODEC_H264_PLUS = 5,
    CODEC_HEVC_10BIT = 6,
    CODEC_AV1 = 10,
    CODEC_AV1_10BIT = 11
};

#define PACKET_RING_CAP 16
#define PTS_INDEX_MAP_CAP 32

typedef struct OutPacket {
    AVPacket *pkt;
    int32_t buffer_index;
} OutPacket;

#define SWS_THREADS 4

typedef struct SwsSliceArg {
    struct SwsContext *sws;
    const uint8_t *src;
    int src_stride;
    uint8_t *dst_y;
    int dst_y_stride;
    uint8_t *dst_uv;
    int dst_uv_stride;
    int h;
} SwsSliceArg;

static void *sws_slice_worker(void *p)
{
    SwsSliceArg *a = (SwsSliceArg *)p;
    const uint8_t *src_slices[4] = { a->src, NULL, NULL, NULL };
    int src_strides[4] = { a->src_stride, 0, 0, 0 };
    uint8_t *dst_slices[4] = { a->dst_y, a->dst_uv, NULL, NULL };
    int dst_strides[4] = { a->dst_y_stride, a->dst_uv_stride, 0, 0 };
    sws_scale(a->sws, src_slices, src_strides, 0, a->h, dst_slices, dst_strides);
    return NULL;
}

typedef struct VaEncoder {
    AVBufferRef *hw_device_ctx;
    AVBufferRef *hw_frames_ctx;
    AVCodecContext *avctx;
    struct SwsContext *sws;
    struct SwsContext *sws_slices[SWS_THREADS];
    int sws_in_w;
    int sws_in_h;
    int sws_in_fmt;
    uint8_t *pw_scratch;
    size_t pw_scratch_cap;
    AVFrame *sw_frame;
    AVFrame *hw_frame;
    int sw_pix_fmt;
    int32_t codec_id;
    int32_t width;
    int32_t height;
    int64_t bitrate;
    int32_t framerate;
    int32_t config_dirty;
    int32_t monitor_idx;
    int32_t vr_eye; /* -1 = desktop monitor, 0 = VR Left Eye, 1 = VR Right Eye */
    int64_t pts;
    int32_t pts_to_buf[PTS_INDEX_MAP_CAP];

    OutPacket ring[PACKET_RING_CAP];
    int ring_head;
    int ring_tail;
    int ring_count;
} VaEncoder;

static char g_render_node[64] = "/dev/dri/renderD128";
static int g_node_probed = 0;
static pthread_mutex_t g_probe_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t g_stop = 0;
static PwCapture *g_pw_cap = NULL;
static InputAudioBridge *g_input_bridge = NULL;
static uint8_t *g_vr_shm_mem = NULL;
static VdVrShmHeader *g_vr_hdr = NULL;
static int g_vr_shm_fd = -1;
static pthread_mutex_t g_vr_eye_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_vr_next_eye = 0;
static int g_vr_open_count = 0;

static void handle_sig(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int test_vaapi_device(const char *path)
{
    AVBufferRef *dev = NULL;
    if (av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_VAAPI, path, NULL, 0) < 0)
        return 0;
    av_buffer_unref(&dev);
    return 1;
}

static void probe_render_node(void)
{
    pthread_mutex_lock(&g_probe_lock);
    if (g_node_probed) {
        pthread_mutex_unlock(&g_probe_lock);
        return;
    }
    g_node_probed = 1;

    const char *env = getenv("VDLINUX_VAAPI_DEVICE");
    if (env && env[0] && test_vaapi_device(env)) {
        snprintf(g_render_node, sizeof(g_render_node), "%s", env);
        fprintf(stderr, "[vdlinux-encoder] Using VA-API device %s\n", g_render_node);
        pthread_mutex_unlock(&g_probe_lock);
        return;
    }

    for (int i = 128; i < 136; i++) {
        char candidate[64];
        snprintf(candidate, sizeof(candidate), "/dev/dri/renderD%d", i);
        if (access(candidate, R_OK | W_OK) == 0 && test_vaapi_device(candidate)) {
            snprintf(g_render_node, sizeof(g_render_node), "%s", candidate);
            fprintf(stderr, "[vdlinux-encoder] Using VA-API device %s\n", g_render_node);
            pthread_mutex_unlock(&g_probe_lock);
            return;
        }
    }
    pthread_mutex_unlock(&g_probe_lock);
}

static void close_codec(VaEncoder *e)
{
    while (e->ring_count > 0) {
        av_packet_free(&e->ring[e->ring_head].pkt);
        e->ring_head = (e->ring_head + 1) % PACKET_RING_CAP;
        e->ring_count--;
    }
    if (e->sws) {
        sws_freeContext(e->sws);
        e->sws = NULL;
    }
    for (int i = 0; i < SWS_THREADS; i++) {
        if (e->sws_slices[i]) {
            sws_freeContext(e->sws_slices[i]);
            e->sws_slices[i] = NULL;
        }
    }
    e->sws_in_w = 0;
    e->sws_in_h = 0;
    e->sws_in_fmt = -1;
    free(e->pw_scratch);
    e->pw_scratch = NULL;
    e->pw_scratch_cap = 0;
    if (e->sw_frame) av_frame_free(&e->sw_frame);
    if (e->hw_frame) av_frame_free(&e->hw_frame);
    if (e->avctx) avcodec_free_context(&e->avctx);
    if (e->hw_frames_ctx) av_buffer_unref(&e->hw_frames_ctx);
}

static const char *codec_name_for(int32_t codec, int *sw_fmt, int *profile)
{
    *sw_fmt = AV_PIX_FMT_NV12;
    *profile = AV_PROFILE_UNKNOWN;
    switch (codec) {
        case CODEC_H264:
        case CODEC_H264_PLUS:
        case CODEC_AUTOMATIC:
            *profile = AV_PROFILE_H264_HIGH;
            return "h264_vaapi";
        case CODEC_HEVC:
            *profile = AV_PROFILE_HEVC_MAIN;
            return "hevc_vaapi";
        case CODEC_HEVC_10BIT:
            *sw_fmt = AV_PIX_FMT_P010LE;
            *profile = AV_PROFILE_HEVC_MAIN_10;
            return "hevc_vaapi";
        case CODEC_AV1:
            *profile = AV_PROFILE_AV1_MAIN;
            return "av1_vaapi";
        case CODEC_AV1_10BIT:
            *sw_fmt = AV_PIX_FMT_P010LE;
            *profile = AV_PROFILE_AV1_MAIN;
            return "av1_vaapi";
        default:
            return NULL;
    }
}

static int open_codec(VaEncoder *e, int32_t codec_id, int32_t width, int32_t height)
{
    close_codec(e);
    if (width <= 0 || height <= 0) return 0;

    width &= ~1;
    height &= ~1;

    int sw_fmt = AV_PIX_FMT_NV12;
    int profile = AV_PROFILE_UNKNOWN;
    const char *name = codec_name_for(codec_id, &sw_fmt, &profile);
    if (!name) return 0;

    const AVCodec *codec = avcodec_find_encoder_by_name(name);
    if (!codec) {
        fprintf(stderr, "[vdlinux-encoder] Encoder %s not found\n", name);
        return 0;
    }

    if (!e->hw_device_ctx) {
        probe_render_node();
        if (av_hwdevice_ctx_create(&e->hw_device_ctx, AV_HWDEVICE_TYPE_VAAPI, g_render_node, NULL, 0) < 0) {
            fprintf(stderr, "[vdlinux-encoder] Failed to open VA-API device %s\n", g_render_node);
            return 0;
        }
    }

    e->hw_frames_ctx = av_hwframe_ctx_alloc(e->hw_device_ctx);
    if (!e->hw_frames_ctx) return 0;

    AVHWFramesContext *fctx = (AVHWFramesContext *)e->hw_frames_ctx->data;
    fctx->format = AV_PIX_FMT_VAAPI;
    fctx->sw_format = sw_fmt;
    fctx->width = width;
    fctx->height = height;
    fctx->initial_pool_size = 8;
    if (av_hwframe_ctx_init(e->hw_frames_ctx) < 0) {
        close_codec(e);
        return 0;
    }

    e->avctx = avcodec_alloc_context3(codec);
    if (!e->avctx) {
        close_codec(e);
        return 0;
    }

    int fps = (e->framerate >= 15 && e->framerate <= 240) ? e->framerate : 60;
    int64_t max_br = 250000000LL;
    int64_t br = (e->bitrate >= 1000000) ? e->bitrate : 20000000LL;
    if (br > max_br) br = max_br;

    e->avctx->width = width;
    e->avctx->height = height;
    e->avctx->time_base = (AVRational){ 1, fps };
    e->avctx->framerate = (AVRational){ fps, 1 };
    e->avctx->pix_fmt = AV_PIX_FMT_VAAPI;
    e->avctx->hw_frames_ctx = av_buffer_ref(e->hw_frames_ctx);
    e->avctx->bit_rate = br;
    e->avctx->rc_max_rate = br;
    e->avctx->rc_buffer_size = (int)(br / 4);
    e->avctx->gop_size = fps * 4;
    e->avctx->max_b_frames = 0;
    e->avctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    e->avctx->profile = profile;
    if (codec_id == CODEC_H264 || codec_id == CODEC_H264_PLUS || codec_id == CODEC_AUTOMATIC)
        e->avctx->level = 52;
    e->avctx->color_range = AVCOL_RANGE_MPEG;
    e->avctx->colorspace = AVCOL_SPC_BT709;
    e->avctx->color_primaries = AVCOL_PRI_BT709;
    e->avctx->color_trc = AVCOL_TRC_BT709;

    av_opt_set(e->avctx->priv_data, "rc_mode", "CBR", 0);
    av_opt_set_int(e->avctx->priv_data, "quality", 1, 0);

    if (avcodec_open2(e->avctx, codec, NULL) < 0) {
        fprintf(stderr, "[vdlinux-encoder] avcodec_open2 failed for %s %dx%d\n", name, width, height);
        close_codec(e);
        return 0;
    }

    e->sw_frame = av_frame_alloc();
    e->hw_frame = av_frame_alloc();
    e->sw_frame->format = sw_fmt;
    e->sw_frame->width = width;
    e->sw_frame->height = height;
    if (av_frame_get_buffer(e->sw_frame, 32) < 0) {
        close_codec(e);
        return 0;
    }

    e->sws = sws_getContext(width, height, AV_PIX_FMT_BGRA,
                            width, height, sw_fmt,
                            SWS_FAST_BILINEAR, NULL, NULL, NULL);
    if (!e->sws) {
        close_codec(e);
        return 0;
    }
    const int *c709 = sws_getCoefficients(SWS_CS_ITU709);
    sws_setColorspaceDetails(e->sws, c709, 0, c709, 0, 0, 1 << 16, 1 << 16);
    int slice_h = ((height / SWS_THREADS) + 1) & ~1;
    for (int i = 0; i < SWS_THREADS; i++) {
        int y0 = i * slice_h;
        int sh = (i == SWS_THREADS - 1) ? (height - y0) : slice_h;
        if (sh > 0) {
            e->sws_slices[i] = sws_getContext(width, sh, AV_PIX_FMT_BGRA,
                                              width, sh, sw_fmt,
                                              SWS_FAST_BILINEAR, NULL, NULL, NULL);
            if (e->sws_slices[i]) {
                sws_setColorspaceDetails(e->sws_slices[i], c709, 0, c709, 0, 0, 1 << 16, 1 << 16);
            }
        }
    }
    e->sws_in_w = width;
    e->sws_in_h = height;
    e->sws_in_fmt = AV_PIX_FMT_BGRA;

    e->codec_id = codec_id;
    e->width = width;
    e->height = height;
    e->sw_pix_fmt = sw_fmt;
    e->pts = 0;
    e->config_dirty = 0;
    if (width > 512) {
        int popped_mon = -1;
        if (e->vr_eye < 0 && e->monitor_idx < 0 && g_input_bridge) {
            popped_mon = input_audio_bridge_pop_monitor(g_input_bridge);
        }
        if (popped_mon >= 0) {
            e->monitor_idx = popped_mon;
            e->vr_eye = -1;
            if (g_pw_cap) pw_capture_ensure_streaming(g_pw_cap);
        } else if (e->monitor_idx < 0 && g_vr_hdr && (g_vr_hdr->vr_requested || g_vr_hdr->vr_active)) {
            if (e->vr_eye < 0) {
                pthread_mutex_lock(&g_vr_eye_lock);
                e->vr_eye = g_vr_next_eye;
                g_vr_next_eye = (g_vr_next_eye + 1) & 1;
                g_vr_open_count++;
                pthread_mutex_unlock(&g_vr_eye_lock);
            }
        } else {
            if (e->vr_eye >= 0) {
                pthread_mutex_lock(&g_vr_eye_lock);
                if (g_vr_open_count > 0) g_vr_open_count--;
                if (g_vr_open_count == 0) g_vr_next_eye = 0;
                pthread_mutex_unlock(&g_vr_eye_lock);
                e->vr_eye = -1;
            }
            if (e->monitor_idx < 0) e->monitor_idx = 0;
            if (g_pw_cap) pw_capture_ensure_streaming(g_pw_cap);
        }
    }
    fprintf(stderr, "[vdlinux-encoder] Opened %s %dx%d @ %dfps, %lld bps (mon=%d, vr_eye=%d)\n",
            name, width, height, fps, (long long)br, e->monitor_idx, e->vr_eye);
    return 1;
}

static void draw_test_pattern_nv12(VaEncoder *e)
{
    int bar_x = (int)((e->pts * 12) % e->width);
    uint8_t *y_plane = e->sw_frame->data[0];
    int y_stride = e->sw_frame->linesize[0];
    for (int y = 0; y < e->height; y++) {
        uint8_t *row = y_plane + y * y_stride;
        uint8_t base_y = (uint8_t)(32 + (y * 180) / e->height);
        int hgrid = (y % 120) < 2;
        for (int x = 0; x < e->width; x++) {
            if (abs(x - bar_x) < 28) row[x] = 235;
            else if (hgrid || (x % 120) < 2) row[x] = 200;
            else row[x] = base_y;
        }
    }
    uint8_t *uv_plane = e->sw_frame->data[1];
    int uv_stride = e->sw_frame->linesize[1];
    for (int y = 0; y < e->height / 2; y++) {
        uint8_t *row = uv_plane + y * uv_stride;
        for (int x = 0; x < e->width / 2; x++) {
            row[2 * x] = (uint8_t)(64 + (x * 128) / (e->width / 2));
            row[2 * x + 1] = (uint8_t)(192 - (y * 128) / (e->height / 2));
        }
    }
}

static void draw_test_pattern_p010(VaEncoder *e)
{
    int bar_x = (int)((e->pts * 12) % e->width);
    uint8_t *y_plane = e->sw_frame->data[0];
    int y_stride = e->sw_frame->linesize[0];
    for (int y = 0; y < e->height; y++) {
        uint16_t *row = (uint16_t *)(y_plane + y * y_stride);
        uint16_t base_y = (uint16_t)((32 + (y * 180) / e->height) << 8);
        int hgrid = (y % 120) < 2;
        for (int x = 0; x < e->width; x++) {
            if (abs(x - bar_x) < 28) row[x] = 235 << 8;
            else if (hgrid || (x % 120) < 2) row[x] = 200 << 8;
            else row[x] = base_y;
        }
    }
    uint8_t *uv_plane = e->sw_frame->data[1];
    int uv_stride = e->sw_frame->linesize[1];
    for (int y = 0; y < e->height / 2; y++) {
        uint16_t *row = (uint16_t *)(uv_plane + y * uv_stride);
        for (int x = 0; x < e->width / 2; x++) {
            row[2 * x] = (uint16_t)((64 + (x * 128) / (e->width / 2)) << 8);
            row[2 * x + 1] = (uint16_t)((192 - (y * 128) / (e->height / 2)) << 8);
        }
    }
}

static int submit_frame(VaEncoder *e, const struct vd_enc_req *req, const uint8_t *shm_base)
{
    if (e->config_dirty && e->codec_id >= 0 && e->width > 0 && e->height > 0) {
        open_codec(e, e->codec_id, e->width, e->height);
    }
    if (!e->avctx || !e->sws || !e->sw_frame || !e->hw_frame) {
        return 0;
    }

    if (e->pts == 0) {
        fprintf(stderr, "[vdlinux-encoder] first submit: %dx%d pitch=%d buf=%d kf=%d has_bgra=%d\n",
                req->width, req->height, req->row_pitch, req->buffer_index, req->force_keyframe, req->has_bgra);
    }

    av_frame_make_writable(e->sw_frame);
    int used_live = 0;
    if (e->vr_eye >= 0 && g_vr_hdr && g_vr_shm_mem && !req->has_bgra) {
        int sw = g_vr_hdr->submit_w;
        int sh = g_vr_hdr->submit_h;
        int sstride = g_vr_hdr->submit_stride;
        uint32_t off = g_vr_hdr->eye_offset[e->vr_eye & 1];
        int src_fmt = (g_vr_hdr->submit_format == 1) ? AV_PIX_FMT_RGBA : AV_PIX_FMT_BGRA;
        if (sw > 0 && sh > 0 && sstride > 0 && off >= VD_VR_HDR_SIZE &&
            (uint64_t)off + (uint64_t)sstride * (uint64_t)sh <= VD_VR_SHM_TOTAL) {
            if (!e->sws || e->sws_in_w != sw || e->sws_in_h != sh || e->sws_in_fmt != src_fmt) {
                if (e->sws) sws_freeContext(e->sws);
                e->sws = sws_getContext(sw, sh, src_fmt,
                                        e->width, e->height, e->sw_pix_fmt,
                                        SWS_FAST_BILINEAR, NULL, NULL, NULL);
                e->sws_in_w = sw;
                e->sws_in_h = sh;
                e->sws_in_fmt = src_fmt;
            }
            if (e->sws) {
                const uint8_t *src_slices[4] = { g_vr_shm_mem + off, NULL, NULL, NULL };
                int src_strides[4] = { sstride, 0, 0, 0 };
                sws_scale(e->sws, src_slices, src_strides, 0, sh, e->sw_frame->data, e->sw_frame->linesize);
                used_live = 1;
            }
        }
    } else if (!req->has_bgra && !getenv("VDLINUX_TEST_PATTERN") && g_pw_cap) {
        int pw_w = 0, pw_h = 0, pw_stride = 0, pw_fmt = AV_PIX_FMT_BGR0;
        uint64_t seq = 0;
        int mon = (e->monitor_idx >= 0) ? e->monitor_idx : 0;
        if (pw_capture_copy_latest(g_pw_cap, mon, &e->pw_scratch, &e->pw_scratch_cap,
                                   &pw_w, &pw_h, &pw_stride, &pw_fmt, &seq)) {
            if (!e->sws || e->sws_in_w != pw_w || e->sws_in_h != pw_h || e->sws_in_fmt != pw_fmt) {
                if (e->sws) sws_freeContext(e->sws);
                e->sws = sws_getContext(pw_w, pw_h, pw_fmt,
                                        e->width, e->height, e->sw_pix_fmt,
                                        SWS_FAST_BILINEAR, NULL, NULL, NULL);
                e->sws_in_w = pw_w;
                e->sws_in_h = pw_h;
                e->sws_in_fmt = pw_fmt;
            }
            if (e->sws) {
                const uint8_t *src_slices[4] = { e->pw_scratch, NULL, NULL, NULL };
                int src_strides[4] = { pw_stride, 0, 0, 0 };
                sws_scale(e->sws, src_slices, src_strides, 0, pw_h, e->sw_frame->data, e->sw_frame->linesize);
                used_live = 1;
            }
        }
    }

    if (!used_live) {
        if (!req->has_bgra || getenv("VDLINUX_TEST_PATTERN")) {
            if (e->sw_pix_fmt == AV_PIX_FMT_P010LE) draw_test_pattern_p010(e);
            else draw_test_pattern_nv12(e);
        } else {
            if (e->sws_slices[0] && e->sws_in_w == e->width && e->sws_in_h == e->height && e->sws_in_fmt == AV_PIX_FMT_BGRA) {
                int slice_h = ((e->height / SWS_THREADS) + 1) & ~1;
                SwsSliceArg args[SWS_THREADS];
                pthread_t th[SWS_THREADS];
                int nthreads = 0;
                for (int i = 0; i < SWS_THREADS; i++) {
                    int y0 = i * slice_h;
                    int sh = (i == SWS_THREADS - 1) ? (e->height - y0) : slice_h;
                    if (sh <= 0 || !e->sws_slices[i]) continue;
                    args[nthreads].sws = e->sws_slices[i];
                    args[nthreads].src = shm_base + VD_ENC_SHM_IN_OFFSET + (size_t)y0 * (size_t)req->row_pitch;
                    args[nthreads].src_stride = req->row_pitch;
                    args[nthreads].dst_y = e->sw_frame->data[0] + (size_t)y0 * (size_t)e->sw_frame->linesize[0];
                    args[nthreads].dst_y_stride = e->sw_frame->linesize[0];
                    args[nthreads].dst_uv = e->sw_frame->data[1] + (size_t)(y0 / 2) * (size_t)e->sw_frame->linesize[1];
                    args[nthreads].dst_uv_stride = e->sw_frame->linesize[1];
                    args[nthreads].h = sh;
                    if (nthreads > 0) {
                        pthread_create(&th[nthreads], NULL, sws_slice_worker, &args[nthreads]);
                    }
                    nthreads++;
                }
                if (nthreads > 0) sws_slice_worker(&args[0]);
                for (int i = 1; i < nthreads; i++) pthread_join(th[i], NULL);
            } else {
                if (!e->sws || e->sws_in_w != e->width || e->sws_in_h != e->height || e->sws_in_fmt != AV_PIX_FMT_BGRA) {
                    if (e->sws) sws_freeContext(e->sws);
                    e->sws = sws_getContext(e->width, e->height, AV_PIX_FMT_BGRA,
                                            e->width, e->height, e->sw_pix_fmt,
                                            SWS_FAST_BILINEAR, NULL, NULL, NULL);
                    const int *c709 = sws_getCoefficients(SWS_CS_ITU709);
                    if (e->sws) sws_setColorspaceDetails(e->sws, c709, 0, c709, 0, 0, 1 << 16, 1 << 16);
                    e->sws_in_w = e->width;
                    e->sws_in_h = e->height;
                    e->sws_in_fmt = AV_PIX_FMT_BGRA;
                }
                const uint8_t *src_slices[4] = { shm_base + VD_ENC_SHM_IN_OFFSET, NULL, NULL, NULL };
                int src_strides[4] = { req->row_pitch, 0, 0, 0 };
                sws_scale(e->sws, src_slices, src_strides, 0, e->height, e->sw_frame->data, e->sw_frame->linesize);
            }
        }
    }

    av_frame_unref(e->hw_frame);
    if (av_hwframe_get_buffer(e->hw_frames_ctx, e->hw_frame, 0) < 0 ||
        av_hwframe_transfer_data(e->hw_frame, e->sw_frame, 0) < 0) {
        fprintf(stderr, "[vdlinux-encoder] hwframe transfer failed\n");
        return 0;
    }

    int64_t frame_pts = e->pts++;
    e->pts_to_buf[frame_pts % PTS_INDEX_MAP_CAP] = req->buffer_index;
    e->hw_frame->pts = frame_pts;
    e->hw_frame->pict_type = (req->force_keyframe || frame_pts == 0) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

    int ret = avcodec_send_frame(e->avctx, e->hw_frame);
    if (ret < 0) {
        fprintf(stderr, "[vdlinux-encoder] avcodec_send_frame failed: %d\n", ret);
        return 0;
    }

    while (1) {
        AVPacket *pkt = av_packet_alloc();
        int r = avcodec_receive_packet(e->avctx, pkt);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF || r < 0) {
            av_packet_free(&pkt);
            break;
        }
        int32_t out_idx = req->buffer_index;
        if (pkt->pts >= 0) {
            out_idx = e->pts_to_buf[pkt->pts % PTS_INDEX_MAP_CAP];
        }
        if (e->pts <= 5 || (e->pts % 120) == 0) {
            fprintf(stderr, "[vdlinux-encoder] encoded pts=%lld: %d bytes (idx=%d, flags=0x%x)\n",
                    (long long)pkt->pts, pkt->size, out_idx, pkt->flags);
        }
        if (e->ring_count == PACKET_RING_CAP) {
            av_packet_free(&e->ring[e->ring_head].pkt);
            e->ring_head = (e->ring_head + 1) % PACKET_RING_CAP;
            e->ring_count--;
        }
        e->ring[e->ring_tail].pkt = pkt;
        e->ring[e->ring_tail].buffer_index = out_idx;
        e->ring_tail = (e->ring_tail + 1) % PACKET_RING_CAP;
        e->ring_count++;
    }
    return 1;
}

static int send_shm_fd(int sock_fd, int shm_fd)
{
    char byte = 'K';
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

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &shm_fd, sizeof(int));

    return sendmsg(sock_fd, &msg, MSG_NOSIGNAL) == 1 ? 0 : -1;
}

static void *client_thread(void *arg)
{
    int cfd = (int)(intptr_t)arg;

    int shm_fd = memfd_create("vdlinux-enc-shm", MFD_CLOEXEC);
    if (shm_fd < 0 || ftruncate(shm_fd, VD_ENC_SHM_TOTAL_SIZE) < 0) {
        perror("[vdlinux-encoder] memfd_create");
        if (shm_fd >= 0) close(shm_fd);
        close(cfd);
        return NULL;
    }

    uint8_t *shm = mmap(NULL, VD_ENC_SHM_TOTAL_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (shm == MAP_FAILED) {
        perror("[vdlinux-encoder] mmap");
        close(shm_fd);
        close(cfd);
        return NULL;
    }

    if (send_shm_fd(cfd, shm_fd) < 0) {
        munmap(shm, VD_ENC_SHM_TOTAL_SIZE);
        close(shm_fd);
        close(cfd);
        return NULL;
    }
    close(shm_fd);

    VaEncoder enc;
    memset(&enc, 0, sizeof(enc));
    enc.framerate = 60;
    enc.bitrate = 20000000;
    enc.codec_id = -1;
    enc.monitor_idx = -1;
    enc.vr_eye = -1;

    while (1) {
        struct vd_enc_req req;
        ssize_t n = recv(cfd, &req, sizeof(req), 0);
        if (n <= 0) break;
        if ((size_t)n < sizeof(req)) break;

        struct vd_enc_resp resp;
        memset(&resp, 0, sizeof(resp));

        switch (req.op) {
            case VD_ENC_OP_INIT:
                probe_render_node();
                resp.ok = test_vaapi_device(g_render_node);
                fprintf(stderr, "[vdlinux-encoder] INIT -> %d (%s)\n", resp.ok, g_render_node);
                break;

            case VD_ENC_OP_APPLY_CODEC:
                resp.ok = open_codec(&enc, req.codec, req.width, req.height);
                /* For VR eyes, request D3D11 readback so OculusStreamer's official
                 * Effects\Foveation + Gamma + Sharpening shader output is encoded directly. */
                resp.out_index = (enc.vr_eye >= 0) ? 1 : 0;
                break;

            case VD_ENC_OP_SET_BITRATE:
                if (req.bitrate > 0 && enc.bitrate != req.bitrate) {
                    enc.bitrate = req.bitrate;
                    if (enc.pts == 0) enc.config_dirty = 1;
                    fprintf(stderr, "[vdlinux-encoder] SetBitrate(%lld)\n", (long long)req.bitrate);
                }
                resp.ok = 1;
                break;

            case VD_ENC_OP_SET_FRAMERATE:
                if (req.framerate > 0 && enc.framerate != req.framerate) {
                    enc.framerate = req.framerate;
                    if (enc.pts == 0) enc.config_dirty = 1;
                    fprintf(stderr, "[vdlinux-encoder] SetFramerate(%d)\n", req.framerate);
                }
                resp.ok = 1;
                break;

            case VD_ENC_OP_SUBMIT:
                resp.ok = submit_frame(&enc, &req, shm);
                break;

            case VD_ENC_OP_FLUSH:
                if (enc.avctx) avcodec_flush_buffers(enc.avctx);
                resp.ok = 1;
                break;

            case VD_ENC_OP_ACQUIRE:
                if (enc.ring_count > 0) {
                    OutPacket item = enc.ring[enc.ring_head];
                    enc.ring_head = (enc.ring_head + 1) % PACKET_RING_CAP;
                    enc.ring_count--;
                    if (item.pkt->size > 0 && (uint32_t)item.pkt->size <= VD_ENC_SHM_OUT_SIZE) {
                        memcpy(shm + VD_ENC_SHM_OUT_OFFSET, item.pkt->data, (size_t)item.pkt->size);
                        resp.ok = 1;
                        resp.out_size = item.pkt->size;
                        resp.out_index = item.buffer_index;
                    }
                    av_packet_free(&item.pkt);
                }
                break;

            case VD_ENC_OP_RELEASE:
                resp.ok = 1;
                break;

            default:
                resp.ok = 0;
                break;
        }

        if (send(cfd, &resp, sizeof(resp), MSG_NOSIGNAL) != (ssize_t)sizeof(resp)) {
            break;
        }
    }

    close_codec(&enc);
    if (enc.vr_eye >= 0) {
        pthread_mutex_lock(&g_vr_eye_lock);
        if (g_vr_open_count > 0) g_vr_open_count--;
        if (g_vr_open_count == 0) g_vr_next_eye = 0;
        pthread_mutex_unlock(&g_vr_eye_lock);
    }
    if (enc.hw_device_ctx) av_buffer_unref(&enc.hw_device_ctx);
    munmap(shm, VD_ENC_SHM_TOTAL_SIZE);
    close(cfd);
    return NULL;
}

int main(void)
{
    setvbuf(stderr, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* No SA_RESTART so poll/accept wake immediately on SIGINT/SIGTERM */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    char sock_path[108];
    const char *env = getenv("VDLINUX_ENC_SOCK");
    if (env && env[0]) {
        snprintf(sock_path, sizeof(sock_path), "%s", env);
    } else {
        snprintf(sock_path, sizeof(sock_path), "/tmp/vdlinux-enc-%u.sock", (unsigned)getuid());
    }

    unlink(sock_path);
    int sfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
        perror("[vdlinux-encoder] socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("[vdlinux-encoder] bind");
        close(sfd);
        return 1;
    }
    chmod(sock_path, 0600);
    if (listen(sfd, 16) < 0) {
        perror("[vdlinux-encoder] listen");
        close(sfd);
        unlink(sock_path);
        return 1;
    }

    probe_render_node();

    /* Create shared memory for SteamVR / OpenXR stereo VR bridge (/dev/shm/vdlinux-vr.shm). */
    g_vr_shm_fd = open(VD_VR_SHM_FILE, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (g_vr_shm_fd >= 0 && ftruncate(g_vr_shm_fd, VD_VR_SHM_TOTAL) == 0) {
        void *m = mmap(NULL, VD_VR_SHM_TOTAL, PROT_READ | PROT_WRITE, MAP_SHARED, g_vr_shm_fd, 0);
        if (m != MAP_FAILED) {
            g_vr_shm_mem = (uint8_t *)m;
            g_vr_hdr = (VdVrShmHeader *)m;
            memset(g_vr_hdr, 0, sizeof(*g_vr_hdr));
            g_vr_hdr->magic = VD_VR_SHM_MAGIC;
            g_vr_hdr->version = 1;
            g_vr_hdr->eye_offset[0] = VD_VR_EYE0_OFF;
            g_vr_hdr->eye_offset[1] = VD_VR_EYE1_OFF;
            fprintf(stderr, "[vdlinux-vr] Initialized %s (%u MB sparse)\n",
                    VD_VR_SHM_FILE, (unsigned)(VD_VR_SHM_TOTAL / (1024u * 1024u)));
        }
    }

    g_input_bridge = input_audio_bridge_start();
    if (!getenv("VDLINUX_TEST_PATTERN")) {
        VdMonitorDesc mons[VD_MAX_MONITORS];
        int mcnt = input_audio_bridge_get_monitors(g_input_bridge, mons, VD_MAX_MONITORS);
        g_pw_cap = pw_capture_start(mons, mcnt);
    }
    fprintf(stderr, "[vdlinux-encoder] Listening on %s (VA-API: %s, capture: %s)\n",
            sock_path, g_render_node, g_pw_cap ? "PipeWire ScreenCast" : "test-pattern");

    while (!g_stop) {
        struct pollfd pfd = { .fd = sfd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 250);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0 || !(pfd.revents & POLLIN)) continue;
        int cfd = accept4(sfd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        pthread_t th;
        if (pthread_create(&th, NULL, client_thread, (void *)(intptr_t)cfd) == 0) {
            pthread_detach(th);
        } else {
            close(cfd);
        }
    }

    if (g_input_bridge) input_audio_bridge_stop(g_input_bridge);
    if (g_pw_cap) pw_capture_stop(g_pw_cap);
    if (g_vr_shm_mem) munmap(g_vr_shm_mem, VD_VR_SHM_TOTAL);
    if (g_vr_shm_fd >= 0) close(g_vr_shm_fd);
    close(sfd);
    unlink(sock_path);
    return 0;
}
