#define _GNU_SOURCE
#include "pw_capture.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <systemd/sd-bus.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <libavutil/pixfmt.h>

typedef struct PwStreamSlot {
    PwCapture *cap;
    int mon_idx;
    uint32_t node_id;
    int pos_x, pos_y;
    int hint_w, hint_h;

    struct pw_stream *stream;
    struct spa_hook listener;
    struct spa_video_info_raw video_info;
    int format_ready;
    volatile int is_streaming;

    pthread_mutex_t frame_lock;
    uint8_t *frame_buf;
    size_t frame_cap;
    int width;
    int height;
    int stride;
    int av_pix_fmt;
    uint64_t frame_seq;
} PwStreamSlot;

struct PwCapture {
    pthread_t thread;
    int started;
    volatile int stop_flag;
    volatile int reconnect_flag;
    volatile int active_streams;

    VdMonitorDesc monitors[VD_MAX_MONITORS];
    int monitor_count;

    pthread_mutex_t loop_lock;
    sd_bus *bus;
    struct pw_main_loop *pw_loop;
    struct pw_context *pw_ctx;
    struct pw_core *pw_core;

    PwStreamSlot slots[VD_MAX_MONITORS];
};

static void token_file_path(char *out, size_t cap)
{
    const char *home = getenv("HOME");
    if (!home || !home[0]) home = "/tmp";
    snprintf(out, cap, "%s/.config/vdlinux/screencast_multi_token", home);
}

static int load_restore_token(char *out, size_t cap)
{
    char path[512];
    token_file_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    if (!fgets(out, (int)cap, f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) out[--len] = '\0';
    return len > 0;
}

static void save_restore_token(const char *token)
{
    if (!token || !token[0]) return;
    const char *home = getenv("HOME");
    if (!home || !home[0]) return;
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/.config", home);
    mkdir(dir, 0700);
    snprintf(dir, sizeof(dir), "%s/.config/vdlinux", home);
    mkdir(dir, 0700);

    char path[512];
    token_file_path(path, sizeof(path));
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%s\n", token);
    fclose(f);
}

struct portal_stream_info {
    uint32_t node_id;
    int has_pos;
    int pos_x, pos_y;
    int has_size;
    int w, h;
};

struct portal_wait {
    int done;
    uint32_t response;
    char session_handle[256];
    char restore_token[256];
    struct portal_stream_info streams[VD_MAX_MONITORS];
    int stream_count;
};

static int on_portal_response(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
    (void)err;
    struct portal_wait *w = (struct portal_wait *)userdata;
    uint32_t resp = 2;
    if (sd_bus_message_read(m, "u", &resp) < 0) {
        w->done = 1;
        w->response = 2;
        return 0;
    }
    w->response = resp;

    if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            const char *key = NULL;
            if (sd_bus_message_read(m, "s", &key) < 0) break;

            if (strcmp(key, "session_handle") == 0) {
                const char *s = NULL;
                if (sd_bus_message_enter_container(m, 'v', "s") >= 0) {
                    if (sd_bus_message_read(m, "s", &s) >= 0 && s) {
                        snprintf(w->session_handle, sizeof(w->session_handle), "%s", s);
                    }
                    sd_bus_message_exit_container(m);
                }
            } else if (strcmp(key, "restore_token") == 0) {
                const char *s = NULL;
                if (sd_bus_message_enter_container(m, 'v', "s") >= 0) {
                    if (sd_bus_message_read(m, "s", &s) >= 0 && s) {
                        snprintf(w->restore_token, sizeof(w->restore_token), "%s", s);
                    }
                    sd_bus_message_exit_container(m);
                }
            } else if (strcmp(key, "streams") == 0) {
                if (sd_bus_message_enter_container(m, 'v', "a(ua{sv})") >= 0) {
                    if (sd_bus_message_enter_container(m, 'a', "(ua{sv})") >= 0) {
                        while (sd_bus_message_enter_container(m, 'r', "ua{sv}") > 0) {
                            uint32_t nid = 0;
                            sd_bus_message_read(m, "u", &nid);
                            struct portal_stream_info info;
                            memset(&info, 0, sizeof(info));
                            info.node_id = nid;

                            if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
                                while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
                                    const char *pk = NULL;
                                    if (sd_bus_message_read(m, "s", &pk) < 0) break;
                                    if (strcmp(pk, "position") == 0) {
                                        if (sd_bus_message_enter_container(m, 'v', "(ii)") >= 0) {
                                            int32_t px = 0, py = 0;
                                            if (sd_bus_message_read(m, "(ii)", &px, &py) >= 0) {
                                                info.has_pos = 1;
                                                info.pos_x = px;
                                                info.pos_y = py;
                                            }
                                            sd_bus_message_exit_container(m);
                                        }
                                    } else if (strcmp(pk, "size") == 0) {
                                        if (sd_bus_message_enter_container(m, 'v', "(ii)") >= 0) {
                                            int32_t sw = 0, sh = 0;
                                            if (sd_bus_message_read(m, "(ii)", &sw, &sh) >= 0) {
                                                info.has_size = 1;
                                                info.w = sw;
                                                info.h = sh;
                                            }
                                            sd_bus_message_exit_container(m);
                                        }
                                    } else {
                                        sd_bus_message_skip(m, "v");
                                    }
                                    sd_bus_message_exit_container(m);
                                }
                                sd_bus_message_exit_container(m);
                            }

                            if (nid > 0 && w->stream_count < VD_MAX_MONITORS) {
                                w->streams[w->stream_count++] = info;
                            }
                            sd_bus_message_exit_container(m);
                        }
                        sd_bus_message_exit_container(m);
                    }
                    sd_bus_message_exit_container(m);
                }
            } else {
                sd_bus_message_skip(m, "v");
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
    }

    w->done = 1;
    return 0;
}

static void make_request_path(sd_bus *bus, const char *token, char *out, size_t cap)
{
    const char *uniq = NULL;
    sd_bus_get_unique_name(bus, &uniq);
    char sender[128] = { 0 };
    if (uniq && uniq[0] == ':') uniq++;
    size_t j = 0;
    for (size_t i = 0; uniq && uniq[i] && j + 1 < sizeof(sender); i++) {
        sender[j++] = (uniq[i] == '.') ? '_' : uniq[i];
    }
    sender[j] = '\0';
    snprintf(out, cap, "/org/freedesktop/portal/desktop/request/%s/%s", sender, token);
}

static int wait_for_portal(sd_bus *bus, struct portal_wait *w, volatile int *stop_flag)
{
    while (!w->done && !(*stop_flag)) {
        int r = sd_bus_process(bus, NULL);
        if (r < 0) return -1;
        if (r > 0) continue;
        r = sd_bus_wait(bus, 200000);
        if (r < 0 && r != -EINTR) return -1;
    }
    return w->done ? 0 : -1;
}

static int portal_start_screencast(PwCapture *cap, struct portal_stream_info *out_streams, int *out_count, int *out_pw_fd)
{
    int r = sd_bus_open_user(&cap->bus);
    if (r < 0) {
        fprintf(stderr, "[vdlinux-pw] sd_bus_open_user failed: %s\n", strerror(-r));
        return -1;
    }

    char token[64], req_path[256];
    char session_handle[256] = { 0 };
    static unsigned seq = 0;
    unsigned tag = ((unsigned)getpid() << 8) ^ (++seq);

    /* 1. CreateSession */
    {
        snprintf(token, sizeof(token), "vdlinux_cs_%u", tag);
        make_request_path(cap->bus, token, req_path, sizeof(req_path));
        struct portal_wait w;
        memset(&w, 0, sizeof(w));
        sd_bus_slot *slot = NULL;
        sd_bus_match_signal(cap->bus, &slot,
            "org.freedesktop.portal.Desktop", req_path,
            "org.freedesktop.portal.Request", "Response",
            on_portal_response, &w);

        char sess_tok[64];
        snprintf(sess_tok, sizeof(sess_tok), "vdlinux_sess_%u", tag);
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        r = sd_bus_call_method(cap->bus,
            "org.freedesktop.portal.Desktop",
            "/org/freedesktop/portal/desktop",
            "org.freedesktop.portal.ScreenCast",
            "CreateSession",
            &err, &reply,
            "a{sv}", 2,
            "handle_token", "s", token,
            "session_handle_token", "s", sess_tok);
        sd_bus_message_unref(reply);
        if (r < 0) {
            fprintf(stderr, "[vdlinux-pw] CreateSession failed: %s\n", err.message ? err.message : strerror(-r));
            sd_bus_error_free(&err);
            sd_bus_slot_unref(slot);
            return -1;
        }
        sd_bus_error_free(&err);
        r = wait_for_portal(cap->bus, &w, &cap->stop_flag);
        sd_bus_slot_unref(slot);
        if (r < 0 || w.response != 0 || !w.session_handle[0]) {
            fprintf(stderr, "[vdlinux-pw] CreateSession response=%u\n", w.response);
            return -1;
        }
        snprintf(session_handle, sizeof(session_handle), "%s", w.session_handle);
    }

    /* 2. SelectSources (multiple = true so user can select all monitors!) */
    {
        snprintf(token, sizeof(token), "vdlinux_ss_%u", tag);
        make_request_path(cap->bus, token, req_path, sizeof(req_path));
        struct portal_wait w;
        memset(&w, 0, sizeof(w));
        sd_bus_slot *slot = NULL;
        sd_bus_match_signal(cap->bus, &slot,
            "org.freedesktop.portal.Desktop", req_path,
            "org.freedesktop.portal.Request", "Response",
            on_portal_response, &w);

        char restore_tok[256] = { 0 };
        int has_restore = load_restore_token(restore_tok, sizeof(restore_tok));

        sd_bus_message *call = NULL;
        r = sd_bus_message_new_method_call(cap->bus, &call,
            "org.freedesktop.portal.Desktop",
            "/org/freedesktop/portal/desktop",
            "org.freedesktop.portal.ScreenCast",
            "SelectSources");
        if (r < 0) { sd_bus_slot_unref(slot); return -1; }

        sd_bus_message_append(call, "o", session_handle);
        sd_bus_message_open_container(call, 'a', "{sv}");
        sd_bus_message_append(call, "{sv}", "handle_token", "s", token);
        sd_bus_message_append(call, "{sv}", "types", "u", (uint32_t)1);       /* MONITOR */
        sd_bus_message_append(call, "{sv}", "multiple", "b", 1);              /* MULTI-MONITOR */
        sd_bus_message_append(call, "{sv}", "cursor_mode", "u", (uint32_t)2); /* EMBEDDED */
        sd_bus_message_append(call, "{sv}", "persist_mode", "u", (uint32_t)2);/* PERSIST */
        if (has_restore) {
            sd_bus_message_append(call, "{sv}", "restore_token", "s", restore_tok);
        }
        sd_bus_message_close_container(call);

        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        r = sd_bus_call(cap->bus, call, 0, &err, &reply);
        sd_bus_message_unref(call);
        sd_bus_message_unref(reply);
        if (r < 0) {
            fprintf(stderr, "[vdlinux-pw] SelectSources failed: %s\n", err.message ? err.message : strerror(-r));
            sd_bus_error_free(&err);
            sd_bus_slot_unref(slot);
            return -1;
        }
        sd_bus_error_free(&err);
        r = wait_for_portal(cap->bus, &w, &cap->stop_flag);
        sd_bus_slot_unref(slot);
        if (r < 0 || w.response != 0) {
            fprintf(stderr, "[vdlinux-pw] SelectSources response=%u\n", w.response);
            return -1;
        }
    }

    /* 3. Start */
    {
        snprintf(token, sizeof(token), "vdlinux_st_%u", tag);
        make_request_path(cap->bus, token, req_path, sizeof(req_path));
        struct portal_wait w;
        memset(&w, 0, sizeof(w));
        sd_bus_slot *slot = NULL;
        sd_bus_match_signal(cap->bus, &slot,
            "org.freedesktop.portal.Desktop", req_path,
            "org.freedesktop.portal.Request", "Response",
            on_portal_response, &w);

        fprintf(stderr, "[vdlinux-pw] Requesting multi-monitor Wayland ScreenCast via xdg-desktop-portal...\n");
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        r = sd_bus_call_method(cap->bus,
            "org.freedesktop.portal.Desktop",
            "/org/freedesktop/portal/desktop",
            "org.freedesktop.portal.ScreenCast",
            "Start",
            &err, &reply,
            "osa{sv}",
            session_handle, "",
            1, "handle_token", "s", token);
        sd_bus_message_unref(reply);
        if (r < 0) {
            fprintf(stderr, "[vdlinux-pw] Start failed: %s\n", err.message ? err.message : strerror(-r));
            sd_bus_error_free(&err);
            sd_bus_slot_unref(slot);
            return -1;
        }
        sd_bus_error_free(&err);
        r = wait_for_portal(cap->bus, &w, &cap->stop_flag);
        sd_bus_slot_unref(slot);
        if (r < 0 || w.response != 0 || w.stream_count <= 0) {
            fprintf(stderr, "[vdlinux-pw] Start failed or cancelled (response=%u, streams=%d)\n",
                    w.response, w.stream_count);
            return -1;
        }
        if (w.restore_token[0]) {
            save_restore_token(w.restore_token);
            fprintf(stderr, "[vdlinux-pw] Saved multi-monitor portal restore_token\n");
        }
        *out_count = w.stream_count;
        for (int i = 0; i < w.stream_count; i++) {
            out_streams[i] = w.streams[i];
            fprintf(stderr, "[vdlinux-pw] Portal stream[%d]: node_id=%u pos=(%d,%d) size=%dx%d\n",
                    i, w.streams[i].node_id, w.streams[i].pos_x, w.streams[i].pos_y, w.streams[i].w, w.streams[i].h);
        }
    }

    /* 4. OpenPipeWireRemote */
    {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        r = sd_bus_call_method(cap->bus,
            "org.freedesktop.portal.Desktop",
            "/org/freedesktop/portal/desktop",
            "org.freedesktop.portal.ScreenCast",
            "OpenPipeWireRemote",
            &err, &reply,
            "oa{sv}", session_handle, 0);
        if (r < 0) {
            fprintf(stderr, "[vdlinux-pw] OpenPipeWireRemote failed: %s\n", err.message ? err.message : strerror(-r));
            sd_bus_error_free(&err);
            sd_bus_message_unref(reply);
            return -1;
        }
        int fd = -1;
        r = sd_bus_message_read(reply, "h", &fd);
        if (r >= 0 && fd >= 0) {
            *out_pw_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        } else {
            *out_pw_fd = -1;
        }
        sd_bus_error_free(&err);
        sd_bus_message_unref(reply);
        if (*out_pw_fd < 0) return -1;
    }

    return 0;
}

static int spa_to_av_pix_fmt(enum spa_video_format fmt)
{
    switch (fmt) {
        case SPA_VIDEO_FORMAT_BGRA: return AV_PIX_FMT_BGRA;
        case SPA_VIDEO_FORMAT_BGRx: return AV_PIX_FMT_BGR0;
        case SPA_VIDEO_FORMAT_RGBA: return AV_PIX_FMT_RGBA;
        case SPA_VIDEO_FORMAT_RGBx: return AV_PIX_FMT_RGB0;
        default: return AV_PIX_FMT_BGR0;
    }
}

static void on_stream_param_changed(void *userdata, uint32_t id, const struct spa_pod *param)
{
    PwStreamSlot *slot = (PwStreamSlot *)userdata;
    if (!param || id != SPA_PARAM_Format) return;

    struct spa_video_info_raw info;
    memset(&info, 0, sizeof(info));
    if (spa_format_video_raw_parse(param, &info) < 0) return;

    slot->video_info = info;
    slot->format_ready = 1;
    fprintf(stderr, "[vdlinux-pw] Monitor[%d] negotiated: %ux%u spa_fmt=%u\n",
            slot->mon_idx, info.size.width, info.size.height, info.format);

    uint8_t buffer[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[1];
    params[0] = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
    pw_stream_update_params(slot->stream, params, 1);
}

static void on_stream_process(void *userdata)
{
    PwStreamSlot *slot = (PwStreamSlot *)userdata;
    struct pw_buffer *b = NULL;
    struct pw_buffer *latest = NULL;

    while ((b = pw_stream_dequeue_buffer(slot->stream)) != NULL) {
        if (latest) pw_stream_queue_buffer(slot->stream, latest);
        latest = b;
    }
    if (!latest) return;

    struct spa_buffer *buf = latest->buffer;
    if (!slot->format_ready || buf->n_datas < 1 || !buf->datas[0].data) {
        pw_stream_queue_buffer(slot->stream, latest);
        return;
    }

    int w = (int)slot->video_info.size.width;
    int h = (int)slot->video_info.size.height;
    int stride = buf->datas[0].chunk->stride;
    if (stride <= 0) stride = w * 4;
    uint32_t offset = buf->datas[0].chunk->offset;
    uint32_t avail = buf->datas[0].chunk->size;
    size_t needed = (size_t)stride * (size_t)h;

    if (w > 0 && h > 0 && needed > 0 && avail >= needed) {
        pthread_mutex_lock(&slot->frame_lock);
        if (slot->frame_cap < needed) {
            uint8_t *nb = (uint8_t *)realloc(slot->frame_buf, needed);
            if (nb) {
                slot->frame_buf = nb;
                slot->frame_cap = needed;
            }
        }
        if (slot->frame_buf && slot->frame_cap >= needed) {
            memcpy(slot->frame_buf, (const uint8_t *)buf->datas[0].data + offset, needed);
            slot->width = w;
            slot->height = h;
            slot->stride = stride;
            slot->av_pix_fmt = spa_to_av_pix_fmt(slot->video_info.format);
            slot->frame_seq++;
            if (slot->frame_seq == 1) {
                fprintf(stderr, "[vdlinux-pw] Monitor[%d] first live frame captured (%dx%d, stride=%d)!\n",
                        slot->mon_idx, w, h, stride);
            }
        }
        pthread_mutex_unlock(&slot->frame_lock);
    }

    pw_stream_queue_buffer(slot->stream, latest);
}

static void on_stream_state_changed(void *userdata, enum pw_stream_state old,
                                    enum pw_stream_state state, const char *error)
{
    PwStreamSlot *slot = (PwStreamSlot *)userdata;
    PwCapture *cap = slot->cap;
    fprintf(stderr, "[vdlinux-pw] Monitor[%d] stream: %s -> %s%s%s\n",
            slot->mon_idx,
            pw_stream_state_as_string(old),
            pw_stream_state_as_string(state),
            error ? " error=" : "",
            error ? error : "");
    slot->is_streaming = (state == PW_STREAM_STATE_STREAMING);
    if ((old == PW_STREAM_STATE_STREAMING && state == PW_STREAM_STATE_PAUSED) ||
        state == PW_STREAM_STATE_ERROR ||
        (old != PW_STREAM_STATE_UNCONNECTED && state == PW_STREAM_STATE_UNCONNECTED)) {
        fprintf(stderr, "[vdlinux-pw] Monitor[%d] interrupted; scheduling PipeWire reconnect...\n", slot->mon_idx);
        cap->reconnect_flag = 1;
        if (cap->pw_loop) pw_main_loop_quit(cap->pw_loop);
    }
}

static const struct pw_stream_events g_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_stream_state_changed,
    .param_changed = on_stream_param_changed,
    .process = on_stream_process,
};

static void cleanup_pw_session(PwCapture *cap)
{
    struct pw_stream *streams[VD_MAX_MONITORS] = { 0 };
    pthread_mutex_lock(&cap->loop_lock);
    for (int i = 0; i < VD_MAX_MONITORS; i++) {
        streams[i] = cap->slots[i].stream;
        cap->slots[i].stream = NULL;
        cap->slots[i].format_ready = 0;
        cap->slots[i].is_streaming = 0;
    }
    struct pw_core *co = cap->pw_core; cap->pw_core = NULL;
    struct pw_context *cx = cap->pw_ctx; cap->pw_ctx = NULL;
    struct pw_main_loop *lp = cap->pw_loop; cap->pw_loop = NULL;
    sd_bus *bus = cap->bus; cap->bus = NULL;
    cap->active_streams = 0;
    pthread_mutex_unlock(&cap->loop_lock);

    for (int i = 0; i < VD_MAX_MONITORS; i++) {
        if (streams[i]) pw_stream_destroy(streams[i]);
    }
    if (co) pw_core_disconnect(co);
    if (cx) pw_context_destroy(cx);
    if (lp) pw_main_loop_destroy(lp);
    if (bus) sd_bus_unref(bus);
}

static int find_monitor_slot_for_stream(PwCapture *cap, const struct portal_stream_info *si, int used[VD_MAX_MONITORS])
{
    if (si->has_pos) {
        for (int m = 0; m < cap->monitor_count; m++) {
            if (!used[m] && cap->monitors[m].x == si->pos_x && cap->monitors[m].y == si->pos_y) {
                return m;
            }
        }
    }
    for (int m = 0; m < VD_MAX_MONITORS; m++) {
        if (!used[m]) return m;
    }
    return 0;
}

static void *pw_thread_main(void *arg)
{
    PwCapture *cap = (PwCapture *)arg;
    pw_init(NULL, NULL);

    while (!cap->stop_flag) {
        cap->reconnect_flag = 0;
        struct portal_stream_info pstreams[VD_MAX_MONITORS];
        int pcount = 0;
        int pw_fd = -1;

        if (portal_start_screencast(cap, pstreams, &pcount, &pw_fd) < 0) {
            fprintf(stderr, "[vdlinux-pw] Portal ScreenCast unavailable; retrying in 2s...\n");
            cleanup_pw_session(cap);
            for (int i = 0; i < 20 && !cap->stop_flag; i++) usleep(100000);
            continue;
        }

        pthread_mutex_lock(&cap->loop_lock);
        cap->pw_loop = pw_main_loop_new(NULL);
        cap->pw_ctx = pw_context_new(pw_main_loop_get_loop(cap->pw_loop), NULL, 0);
        cap->pw_core = pw_context_connect_fd(cap->pw_ctx, pw_fd, NULL, 0);
        pthread_mutex_unlock(&cap->loop_lock);

        if (!cap->pw_core) {
            fprintf(stderr, "[vdlinux-pw] pw_context_connect_fd failed\n");
            close(pw_fd);
            cleanup_pw_session(cap);
            usleep(500000);
            continue;
        }

        int used[VD_MAX_MONITORS] = { 0 };
        int connected = 0;
        for (int i = 0; i < pcount; i++) {
            int slot_idx = find_monitor_slot_for_stream(cap, &pstreams[i], used);
            used[slot_idx] = 1;

            PwStreamSlot *slot = &cap->slots[slot_idx];
            slot->node_id = pstreams[i].node_id;
            slot->pos_x = pstreams[i].pos_x;
            slot->pos_y = pstreams[i].pos_y;
            slot->hint_w = pstreams[i].w;
            slot->hint_h = pstreams[i].h;

            char sname[64];
            snprintf(sname, sizeof(sname), "vdlinux-monitor-%d", slot_idx);
            struct pw_properties *props = pw_properties_new(
                PW_KEY_MEDIA_TYPE, "Video",
                PW_KEY_MEDIA_CATEGORY, "Capture",
                PW_KEY_MEDIA_ROLE, "Screen",
                NULL);
            slot->stream = pw_stream_new(cap->pw_core, sname, props);
            pw_stream_add_listener(slot->stream, &slot->listener, &g_stream_events, slot);

            uint8_t buffer[1024];
            struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
            const struct spa_pod *params[1];
            struct spa_rectangle def_size = SPA_RECTANGLE(1920, 1080);
            struct spa_rectangle min_size = SPA_RECTANGLE(1, 1);
            struct spa_rectangle max_size = SPA_RECTANGLE(8192, 4320);
            struct spa_fraction def_fps = SPA_FRACTION(60, 1);
            struct spa_fraction min_fps = SPA_FRACTION(0, 1);
            struct spa_fraction max_fps = SPA_FRACTION(240, 1);

            params[0] = spa_pod_builder_add_object(&b,
                SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
                SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5,
                    SPA_VIDEO_FORMAT_BGRx,
                    SPA_VIDEO_FORMAT_BGRx,
                    SPA_VIDEO_FORMAT_BGRA,
                    SPA_VIDEO_FORMAT_RGBx,
                    SPA_VIDEO_FORMAT_RGBA),
                SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size),
                SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps));

            int r = pw_stream_connect(slot->stream,
                PW_DIRECTION_INPUT,
                slot->node_id,
                PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
                params, 1);
            if (r == 0) {
                connected++;
                fprintf(stderr, "[vdlinux-pw] Connected node %u -> Monitor[%d] (%s)\n",
                        slot->node_id, slot_idx,
                        slot_idx < cap->monitor_count ? cap->monitors[slot_idx].name : "Monitor");
            } else {
                fprintf(stderr, "[vdlinux-pw] pw_stream_connect node %u failed: %d\n", slot->node_id, r);
            }
        }

        cap->active_streams = connected;
        if (connected == 0) {
            cleanup_pw_session(cap);
            usleep(500000);
            continue;
        }

        pw_main_loop_run(cap->pw_loop);
        cleanup_pw_session(cap);
        if (!cap->stop_flag) {
            usleep(250000);
        }
    }
    return NULL;
}

PwCapture *pw_capture_start(const VdMonitorDesc *monitors, int monitor_count)
{
    PwCapture *cap = (PwCapture *)calloc(1, sizeof(PwCapture));
    if (!cap) return NULL;
    pthread_mutex_init(&cap->loop_lock, NULL);
    cap->monitor_count = (monitor_count > VD_MAX_MONITORS) ? VD_MAX_MONITORS : monitor_count;
    for (int i = 0; i < cap->monitor_count; i++) {
        cap->monitors[i] = monitors[i];
    }
    for (int i = 0; i < VD_MAX_MONITORS; i++) {
        cap->slots[i].cap = cap;
        cap->slots[i].mon_idx = i;
        pthread_mutex_init(&cap->slots[i].frame_lock, NULL);
    }
    if (pthread_create(&cap->thread, NULL, pw_thread_main, cap) == 0) {
        cap->started = 1;
    }
    return cap;
}

void pw_capture_ensure_streaming(PwCapture *cap)
{
    if (!cap) return;
    int any_streaming = 0;
    for (int i = 0; i < VD_MAX_MONITORS; i++) {
        if (cap->slots[i].is_streaming) any_streaming = 1;
    }
    if (any_streaming) return;
    pthread_mutex_lock(&cap->loop_lock);
    if (cap->pw_loop) {
        cap->reconnect_flag = 1;
        pw_main_loop_quit(cap->pw_loop);
    }
    pthread_mutex_unlock(&cap->loop_lock);
}

int pw_capture_copy_latest(PwCapture *cap, int monitor_idx,
                           uint8_t **buf_inout, size_t *cap_inout,
                           int *out_width, int *out_height, int *out_stride,
                           int *out_av_pix_fmt, uint64_t *out_seq)
{
    if (!cap) return 0;
    if (monitor_idx < 0 || monitor_idx >= VD_MAX_MONITORS) monitor_idx = 0;

    PwStreamSlot *slot = &cap->slots[monitor_idx];
    pthread_mutex_lock(&slot->frame_lock);
    if (!slot->frame_buf || slot->frame_seq == 0 || slot->width <= 0 || slot->height <= 0) {
        pthread_mutex_unlock(&slot->frame_lock);
        return 0;
    }
    size_t needed = (size_t)slot->stride * (size_t)slot->height;
    if (*cap_inout < needed) {
        uint8_t *nb = (uint8_t *)realloc(*buf_inout, needed);
        if (!nb) {
            pthread_mutex_unlock(&slot->frame_lock);
            return 0;
        }
        *buf_inout = nb;
        *cap_inout = needed;
    }
    memcpy(*buf_inout, slot->frame_buf, needed);
    *out_width = slot->width;
    *out_height = slot->height;
    *out_stride = slot->stride;
    *out_av_pix_fmt = slot->av_pix_fmt;
    if (out_seq) *out_seq = slot->frame_seq;
    pthread_mutex_unlock(&slot->frame_lock);
    return 1;
}

void pw_capture_stop(PwCapture *cap)
{
    if (!cap) return;
    cap->stop_flag = 1;
    pthread_mutex_lock(&cap->loop_lock);
    if (cap->pw_loop) pw_main_loop_quit(cap->pw_loop);
    pthread_mutex_unlock(&cap->loop_lock);
    if (cap->started) pthread_join(cap->thread, NULL);
    cleanup_pw_session(cap);
    for (int i = 0; i < VD_MAX_MONITORS; i++) {
        free(cap->slots[i].frame_buf);
        pthread_mutex_destroy(&cap->slots[i].frame_lock);
    }
    pthread_mutex_destroy(&cap->loop_lock);
    free(cap);
}
