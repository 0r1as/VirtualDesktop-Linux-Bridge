#define _GNU_SOURCE
#include "input_audio_bridge.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <linux/uinput.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define VD_PKT_MAGIC 0x5644494Eu

struct InputAudioBridge {
    pthread_t thread;
    int started;
    volatile int stop_flag;
    int sock_fd;
    int uinput_ptr_fd;
    int uinput_kbd_fd;

    /* Monitor geometry for mapping absolute pointer coordinates across multi-monitor Wayland desktops. */
    int mon_x, mon_y, mon_w, mon_h;
    int desk_w, desk_h;
    VdMonitorDesc monitors[VD_MAX_MONITORS];
    int monitor_count;

    /* FIFO queue of monitor indices requested by BeginCapture for binding new VA-API encoders. */
    pthread_mutex_t mon_q_lock;
    int mon_q[16];
    int mon_q_head, mon_q_tail, mon_q_count;

    uint32_t last_buttons;
    uint8_t held_keys[256];

    /* Audio virtual sink state */
    int audio_active;
    char prev_sink[256];
};

static void emit_ev(int fd, uint16_t type, uint16_t code, int32_t val)
{
    if (fd < 0) return;
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.code = code;
    ev.value = val;
    ssize_t unused = write(fd, &ev, sizeof(ev));
    (void)unused;
}

static void emit_syn(int fd)
{
    emit_ev(fd, EV_SYN, SYN_REPORT, 0);
}

static int create_uinput_pointer(void)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "[vdlinux-input] Failed to open /dev/uinput for pointer: %s\n", strerror(errno));
        return -1;
    }

    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_KEYBIT, BTN_LEFT);
    ioctl(fd, UI_SET_KEYBIT, BTN_RIGHT);
    ioctl(fd, UI_SET_KEYBIT, BTN_MIDDLE);
    ioctl(fd, UI_SET_KEYBIT, BTN_SIDE);
    ioctl(fd, UI_SET_KEYBIT, BTN_EXTRA);

    ioctl(fd, UI_SET_EVBIT, EV_REL);
    ioctl(fd, UI_SET_RELBIT, REL_X);
    ioctl(fd, UI_SET_RELBIT, REL_Y);
    ioctl(fd, UI_SET_RELBIT, REL_WHEEL);
    ioctl(fd, UI_SET_RELBIT, REL_HWHEEL);

    ioctl(fd, UI_SET_EVBIT, EV_ABS);
    ioctl(fd, UI_SET_ABSBIT, ABS_X);
    ioctl(fd, UI_SET_ABSBIT, ABS_Y);

    struct uinput_abs_setup abs_x;
    memset(&abs_x, 0, sizeof(abs_x));
    abs_x.code = ABS_X;
    abs_x.absinfo.minimum = 0;
    abs_x.absinfo.maximum = 65535;
    ioctl(fd, UI_ABS_SETUP, &abs_x);

    struct uinput_abs_setup abs_y;
    memset(&abs_y, 0, sizeof(abs_y));
    abs_y.code = ABS_Y;
    abs_y.absinfo.minimum = 0;
    abs_y.absinfo.maximum = 65535;
    ioctl(fd, UI_ABS_SETUP, &abs_y);

    struct uinput_setup setup;
    memset(&setup, 0, sizeof(setup));
    snprintf(setup.name, sizeof(setup.name), "VdLinux Virtual Pointer");
    setup.id.bustype = BUS_VIRTUAL;
    setup.id.vendor = 0x1234;
    setup.id.product = 0x5678;
    setup.id.version = 1;

    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        fprintf(stderr, "[vdlinux-input] UI_DEV_CREATE pointer failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    fprintf(stderr, "[vdlinux-input] Created /dev/uinput virtual pointer (ABS + REL + buttons + wheel)\n");
    return fd;
}

static int create_uinput_keyboard(void)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "[vdlinux-input] Failed to open /dev/uinput for keyboard: %s\n", strerror(errno));
        return -1;
    }

    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    for (int k = 1; k < 248; k++) {
        ioctl(fd, UI_SET_KEYBIT, k);
    }

    struct uinput_setup setup;
    memset(&setup, 0, sizeof(setup));
    snprintf(setup.name, sizeof(setup.name), "VdLinux Virtual Keyboard");
    setup.id.bustype = BUS_VIRTUAL;
    setup.id.vendor = 0x1234;
    setup.id.product = 0x5679;
    setup.id.version = 1;

    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        fprintf(stderr, "[vdlinux-input] UI_DEV_CREATE keyboard failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    fprintf(stderr, "[vdlinux-input] Created /dev/uinput virtual keyboard\n");
    return fd;
}

static void detect_monitor_geometry(InputAudioBridge *b)
{
    b->mon_x = 0; b->mon_y = 0; b->mon_w = 1920; b->mon_h = 1080;
    b->desk_w = 1920; b->desk_h = 1080;
    b->monitor_count = 0;

    typedef struct { VdMonitorDesc desc; int prio; } RawMon;
    RawMon found[VD_MAX_MONITORS];
    int nfound = 0;
    int max_x = 0, max_y = 0;

    FILE *fp = popen("kscreen-doctor -o 2>/dev/null | sed 's/\\x1b\\[[0-9;]*m//g'", "r");
    if (fp) {
        int cur_enabled = 0, cur_prio = 999, cur_hz = 60;
        char cur_name[64] = "Display";
        char line[512];
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "Output:", 7) == 0) {
                cur_enabled = 0;
                cur_prio = 999;
                cur_hz = 60;
                int id_num = 0;
                char nm[64] = { 0 };
                if (sscanf(line, "Output: %d %63s", &id_num, nm) == 2 && nm[0]) {
                    snprintf(cur_name, sizeof(cur_name), "%s", nm);
                } else {
                    snprintf(cur_name, sizeof(cur_name), "Display");
                }
            } else if (strstr(line, "enabled")) {
                cur_enabled = 1;
            } else if (strstr(line, "priority")) {
                int p = 999;
                if (sscanf(strstr(line, "priority"), "priority %d", &p) == 1) cur_prio = p;
            } else if (strstr(line, "Modes:")) {
                const char *star = strchr(line, '*');
                if (star) {
                    const char *at = star;
                    while (at > line && *at != '@') at--;
                    if (*at == '@') {
                        double hz = atof(at + 1);
                        if (hz >= 30.0 && hz <= 240.0) cur_hz = (int)(hz + 0.5);
                    }
                }
            } else if (cur_enabled && strstr(line, "Geometry:")) {
                int gx = 0, gy = 0, gw = 0, gh = 0;
                if (sscanf(strstr(line, "Geometry:"), "Geometry: %d,%d %dx%d", &gx, &gy, &gw, &gh) == 4 && gw > 0 && gh > 0) {
                    if (gx + gw > max_x) max_x = gx + gw;
                    if (gy + gh > max_y) max_y = gy + gh;
                    if (nfound < VD_MAX_MONITORS) {
                        memset(&found[nfound], 0, sizeof(found[nfound]));
                        found[nfound].desc.x = gx;
                        found[nfound].desc.y = gy;
                        found[nfound].desc.width = gw;
                        found[nfound].desc.height = gh;
                        found[nfound].desc.hz = cur_hz;
                        snprintf(found[nfound].desc.name, sizeof(found[nfound].desc.name), "%s", cur_name);
                        found[nfound].prio = cur_prio;
                        nfound++;
                    }
                }
            }
        }
        pclose(fp);
    }

    /* Sort by KDE priority ascending so index 0 is always the primary monitor. */
    for (int i = 0; i < nfound; i++) {
        for (int j = i + 1; j < nfound; j++) {
            if (found[j].prio < found[i].prio) {
                RawMon tmp = found[i];
                found[i] = found[j];
                found[j] = tmp;
            }
        }
    }

    if (nfound > 0) {
        b->monitor_count = nfound;
        for (int i = 0; i < nfound; i++) {
            found[i].desc.is_primary = (i == 0) ? 1 : 0;
            b->monitors[i] = found[i].desc;
        }
        b->mon_x = b->monitors[0].x;
        b->mon_y = b->monitors[0].y;
        b->mon_w = b->monitors[0].width;
        b->mon_h = b->monitors[0].height;
        if (max_x > 0 && max_y > 0) {
            b->desk_w = max_x;
            b->desk_h = max_y;
        }
    } else {
        b->monitor_count = 1;
        b->monitors[0].x = 0; b->monitors[0].y = 0;
        b->monitors[0].width = 1920; b->monitors[0].height = 1080;
        b->monitors[0].hz = 60; b->monitors[0].is_primary = 1;
        snprintf(b->monitors[0].name, sizeof(b->monitors[0].name), "Linux Desktop");
    }

    /* Export monitor layout for VdLinux.WineBridge.exe (coordinates shifted relative to primary = (0,0)). */
    const char *mpath = getenv("VDLINUX_MONITORS_FILE");
    if (!mpath || !mpath[0]) mpath = "/tmp/vdlinux-monitors.txt";
    FILE *mf = fopen(mpath, "w");
    if (mf) {
        for (int i = 0; i < b->monitor_count; i++) {
            int rx = b->monitors[i].x - b->mon_x;
            int ry = b->monitors[i].y - b->mon_y;
            fprintf(mf, "%d|%s|%d|%d|%d|%d|%d|%d\n",
                    i, b->monitors[i].name, rx, ry,
                    b->monitors[i].width, b->monitors[i].height,
                    b->monitors[i].hz, b->monitors[i].is_primary);
        }
        fclose(mf);
    }

    fprintf(stderr, "[vdlinux-input] Detected %d monitor(s) in desktop %dx%d (primary=%s @ %d,%d %dx%d):\n",
            b->monitor_count, b->desk_w, b->desk_h, b->monitors[0].name, b->mon_x, b->mon_y, b->mon_w, b->mon_h);
    for (int i = 0; i < b->monitor_count; i++) {
        fprintf(stderr, "  [%d] %s: kde=(%d,%d) vd=(%d,%d) %dx%d@%dHz primary=%d\n",
                i, b->monitors[i].name,
                b->monitors[i].x, b->monitors[i].y,
                b->monitors[i].x - b->mon_x, b->monitors[i].y - b->mon_y,
                b->monitors[i].width, b->monitors[i].height, b->monitors[i].hz, b->monitors[i].is_primary);
    }
}

static uint16_t ps2_scancode_to_evdev(uint32_t sc)
{
    if (sc < 0x80) return (uint16_t)sc;
    if ((sc & 0xFF00u) == 0xE000u) {
        switch (sc & 0xFFu) {
            case 0x1C: return KEY_KPENTER;
            case 0x1D: return KEY_RIGHTCTRL;
            case 0x35: return KEY_KPSLASH;
            case 0x38: return KEY_RIGHTALT;
            case 0x47: return KEY_HOME;
            case 0x48: return KEY_UP;
            case 0x49: return KEY_PAGEUP;
            case 0x4B: return KEY_LEFT;
            case 0x4D: return KEY_RIGHT;
            case 0x4F: return KEY_END;
            case 0x50: return KEY_DOWN;
            case 0x51: return KEY_PAGEDOWN;
            case 0x52: return KEY_INSERT;
            case 0x53: return KEY_DELETE;
            case 0x5B: return KEY_LEFTMETA;
            case 0x5C: return KEY_RIGHTMETA;
            case 0x5D: return KEY_COMPOSE;
            default: return 0;
        }
    }
    return 0;
}

static void emit_ascii_char(InputAudioBridge *b, uint32_t ch)
{
    if (b->uinput_kbd_fd < 0) return;
    uint16_t key = 0;
    int shift = 0;

    if (ch >= 'a' && ch <= 'z') {
        static const uint16_t map[26] = {
            KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M,
            KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z
        };
        key = map[ch - 'a'];
    } else if (ch >= 'A' && ch <= 'Z') {
        static const uint16_t map[26] = {
            KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M,
            KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z
        };
        key = map[ch - 'A'];
        shift = 1;
    } else if (ch >= '1' && ch <= '9') {
        key = (uint16_t)(KEY_1 + (ch - '1'));
    } else {
        switch (ch) {
            case '0': key = KEY_0; break;
            case ' ': key = KEY_SPACE; break;
            case '\r': case '\n': key = KEY_ENTER; break;
            case '\b': key = KEY_BACKSPACE; break;
            case '\t': key = KEY_TAB; break;
            case 27:  key = KEY_ESC; break;
            case '-': key = KEY_MINUS; break;
            case '_': key = KEY_MINUS; shift = 1; break;
            case '=': key = KEY_EQUAL; break;
            case '+': key = KEY_EQUAL; shift = 1; break;
            case '[': key = KEY_LEFTBRACE; break;
            case '{': key = KEY_LEFTBRACE; shift = 1; break;
            case ']': key = KEY_RIGHTBRACE; break;
            case '}': key = KEY_RIGHTBRACE; shift = 1; break;
            case '\\': key = KEY_BACKSLASH; break;
            case '|': key = KEY_BACKSLASH; shift = 1; break;
            case ';': key = KEY_SEMICOLON; break;
            case ':': key = KEY_SEMICOLON; shift = 1; break;
            case '\'': key = KEY_APOSTROPHE; break;
            case '"': key = KEY_APOSTROPHE; shift = 1; break;
            case '`': key = KEY_GRAVE; break;
            case '~': key = KEY_GRAVE; shift = 1; break;
            case ',': key = KEY_COMMA; break;
            case '<': key = KEY_COMMA; shift = 1; break;
            case '.': key = KEY_DOT; break;
            case '>': key = KEY_DOT; shift = 1; break;
            case '/': key = KEY_SLASH; break;
            case '?': key = KEY_SLASH; shift = 1; break;
            case '!': key = KEY_1; shift = 1; break;
            case '@': key = KEY_2; shift = 1; break;
            case '#': key = KEY_3; shift = 1; break;
            case '$': key = KEY_4; shift = 1; break;
            case '%': key = KEY_5; shift = 1; break;
            case '^': key = KEY_6; shift = 1; break;
            case '&': key = KEY_7; shift = 1; break;
            case '*': key = KEY_8; shift = 1; break;
            case '(': key = KEY_9; shift = 1; break;
            case ')': key = KEY_0; shift = 1; break;
            default: return;
        }
    }

    if (shift) { emit_ev(b->uinput_kbd_fd, EV_KEY, KEY_LEFTSHIFT, 1); emit_syn(b->uinput_kbd_fd); }
    emit_ev(b->uinput_kbd_fd, EV_KEY, key, 1); emit_syn(b->uinput_kbd_fd);
    emit_ev(b->uinput_kbd_fd, EV_KEY, key, 0); emit_syn(b->uinput_kbd_fd);
    if (shift) { emit_ev(b->uinput_kbd_fd, EV_KEY, KEY_LEFTSHIFT, 0); emit_syn(b->uinput_kbd_fd); }
}

static void update_mouse_buttons(InputAudioBridge *b, uint32_t buttons)
{
    static const uint16_t codes[5] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA };
    uint32_t diff = buttons ^ b->last_buttons;
    for (int i = 0; i < 5; i++) {
        if (diff & (1u << i)) {
            emit_ev(b->uinput_ptr_fd, EV_KEY, codes[i], (buttons & (1u << i)) ? 1 : 0);
        }
    }
    b->last_buttons = buttons;
}

static void ensure_virtual_sink_exists(void)
{
    /* Remove any stale vdlinux_audio sink with wrong description. */
    int has_good = (system("pactl list sinks 2>/dev/null | grep -A2 'Name: vdlinux_audio' | grep -q 'Virtual Desktop Audio'") == 0);
    if (has_good) return;

    int has_any = (system("pactl list short sinks 2>/dev/null | grep -q vdlinux_audio") == 0);
    if (has_any) {
        int r = system("pactl list short modules 2>/dev/null | grep vdlinux_audio | awk '{print $1}' | "
                       "while read m; do pactl unload-module \"$m\" >/dev/null 2>&1; done");
        (void)r;
    }

    int r = system("pactl load-module module-null-sink sink_name=vdlinux_audio "
                   "sink_properties='device.description=\"Virtual Desktop Audio\"' "
                   "format=s16le rate=48000 channels=2 >/dev/null 2>&1");
    (void)r;
    fprintf(stderr, "[vdlinux-audio] Ensured PipeWire sink 'vdlinux_audio' (Virtual Desktop Audio)\n");
}

static void audio_set_virtual_sink(InputAudioBridge *b, int enable)
{
    if (enable) {
        ensure_virtual_sink_exists();
        if (!b->audio_active) {
            /* Remember current default sink so we can restore it on disconnect. */
            FILE *fp = popen("pactl get-default-sink 2>/dev/null", "r");
            if (fp) {
                if (fgets(b->prev_sink, sizeof(b->prev_sink), fp)) {
                    size_t len = strlen(b->prev_sink);
                    while (len > 0 && (b->prev_sink[len - 1] == '\n' || b->prev_sink[len - 1] == '\r'))
                        b->prev_sink[--len] = '\0';
                }
                pclose(fp);
            }
        }

        /* Switch default sink and move active playback streams onto vdlinux_audio. */
        int r1 = system("pactl set-default-sink vdlinux_audio >/dev/null 2>&1");
        int r2 = system("pactl list short sink-inputs 2>/dev/null | awk '{print $1}' | "
                        "while read id; do pactl move-sink-input \"$id\" vdlinux_audio >/dev/null 2>&1; done");
        (void)r1; (void)r2;
        b->audio_active = 1;
        fprintf(stderr, "[vdlinux-audio] Switched default PipeWire sink -> vdlinux_audio (saved prev='%s')\n",
                b->prev_sink);
    } else {
        if (!b->audio_active) return;
        b->audio_active = 0;
        if (b->prev_sink[0] && strcmp(b->prev_sink, "vdlinux_audio") != 0) {
            char cmd[1024];
            snprintf(cmd, sizeof(cmd),
                     "pactl set-default-sink '%s' >/dev/null 2>&1; "
                     "pactl list short sink-inputs 2>/dev/null | awk '{print $1}' | "
                     "while read id; do pactl move-sink-input \"$id\" '%s' >/dev/null 2>&1; done",
                     b->prev_sink, b->prev_sink);
            int r = system(cmd);
            (void)r;
            fprintf(stderr, "[vdlinux-audio] Restored default PipeWire sink -> %s\n", b->prev_sink);
        }
    }
}

static void release_all_input(InputAudioBridge *b)
{
    if (b->uinput_ptr_fd >= 0 && b->last_buttons != 0) {
        update_mouse_buttons(b, 0);
        emit_syn(b->uinput_ptr_fd);
    }
    if (b->uinput_kbd_fd >= 0) {
        int any = 0;
        for (int i = 1; i < 248; i++) {
            if (b->held_keys[i]) {
                emit_ev(b->uinput_kbd_fd, EV_KEY, (uint16_t)i, 0);
                b->held_keys[i] = 0;
                any = 1;
            }
        }
        if (any) emit_syn(b->uinput_kbd_fd);
    }
}

static void handle_pkt(InputAudioBridge *b, const struct vd_bridge_pkt *p,
                       const struct sockaddr_in *peer, socklen_t peer_len)
{
    if (p->magic != VD_PKT_MAGIC) return;

    switch (p->type) {
        case VD_MSG_POINTER_ABS: {
            if (b->uinput_ptr_fd < 0) break;
            /* p->a, p->b are in Virtual Desktop desktop coords where primary monitor = (0,0).
             * Shift by (b->mon_x, b->mon_y) to recover full KDE multi-monitor desktop coords. */
            int gx = p->a + b->mon_x;
            int gy = p->b + b->mon_y;
            if (gx < 0) gx = 0;
            if (gy < 0) gy = 0;
            if (gx >= b->desk_w) gx = b->desk_w - 1;
            if (gy >= b->desk_h) gy = b->desk_h - 1;

            int abs_x = (b->desk_w > 1) ? (int)(((int64_t)gx * 65535LL) / (b->desk_w - 1)) : 0;
            int abs_y = (b->desk_h > 1) ? (int)(((int64_t)gy * 65535LL) / (b->desk_h - 1)) : 0;
            if (abs_x < 0) abs_x = 0;
            if (abs_x > 65535) abs_x = 65535;
            if (abs_y < 0) abs_y = 0;
            if (abs_y > 65535) abs_y = 65535;

            emit_ev(b->uinput_ptr_fd, EV_ABS, ABS_X, abs_x);
            emit_ev(b->uinput_ptr_fd, EV_ABS, ABS_Y, abs_y);
            update_mouse_buttons(b, p->u);
            emit_syn(b->uinput_ptr_fd);
            break;
        }
        case VD_MSG_MOUSE_REL: {
            if (b->uinput_ptr_fd < 0) break;
            if (p->a != 0) emit_ev(b->uinput_ptr_fd, EV_REL, REL_X, p->a);
            if (p->b != 0) emit_ev(b->uinput_ptr_fd, EV_REL, REL_Y, p->b);
            if (p->c != 0) emit_ev(b->uinput_ptr_fd, EV_REL, REL_HWHEEL, p->c);
            if (p->d != 0) emit_ev(b->uinput_ptr_fd, EV_REL, REL_WHEEL, p->d);
            update_mouse_buttons(b, p->u);
            emit_syn(b->uinput_ptr_fd);
            break;
        }
        case VD_MSG_SCROLL: {
            if (b->uinput_ptr_fd < 0) break;
            if (p->a != 0) emit_ev(b->uinput_ptr_fd, EV_REL, REL_HWHEEL, p->a);
            if (p->b != 0) emit_ev(b->uinput_ptr_fd, EV_REL, REL_WHEEL, p->b);
            emit_syn(b->uinput_ptr_fd);
            break;
        }
        case VD_MSG_KEY_SCANCODE: {
            if (b->uinput_kbd_fd < 0) break;
            uint16_t kc = ps2_scancode_to_evdev(p->u);
            if (kc > 0 && kc < 248) {
                int down = p->a ? 1 : 0;
                if (b->held_keys[kc] != (uint8_t)down) {
                    b->held_keys[kc] = (uint8_t)down;
                    emit_ev(b->uinput_kbd_fd, EV_KEY, kc, down);
                    emit_syn(b->uinput_kbd_fd);
                }
            }
            break;
        }
        case VD_MSG_KEY_ASCII: {
            emit_ascii_char(b, p->u);
            break;
        }
        case VD_MSG_AUDIO_SET: {
            audio_set_virtual_sink(b, p->a != 0);
            if (peer && peer_len > 0) {
                const char ack[4] = { 'O', 'K', 0, 0 };
                sendto(b->sock_fd, ack, sizeof(ack), MSG_NOSIGNAL, (const struct sockaddr *)peer, peer_len);
            }
            break;
        }
        case VD_MSG_RELEASE_ALL: {
            release_all_input(b);
            break;
        }
        case VD_MSG_BEGIN_CAPTURE: {
            int mon_idx = p->a;
            if (mon_idx < 0 || mon_idx >= VD_MAX_MONITORS) mon_idx = 0;
            pthread_mutex_lock(&b->mon_q_lock);
            if (b->mon_q_count == 16) {
                b->mon_q_head = (b->mon_q_head + 1) % 16;
                b->mon_q_count--;
            }
            b->mon_q[b->mon_q_tail] = mon_idx;
            b->mon_q_tail = (b->mon_q_tail + 1) % 16;
            b->mon_q_count++;
            pthread_mutex_unlock(&b->mon_q_lock);
            fprintf(stderr, "[vdlinux-input] Queued BeginCapture monitor_idx=%d\n", mon_idx);
            if (peer && peer_len > 0) {
                const char ack[4] = { 'O', 'K', 0, 0 };
                sendto(b->sock_fd, ack, sizeof(ack), MSG_NOSIGNAL, (const struct sockaddr *)peer, peer_len);
            }
            break;
        }
        default:
            break;
    }
}

static void *bridge_thread_main(void *arg)
{
    InputAudioBridge *b = (InputAudioBridge *)arg;
    ensure_virtual_sink_exists();
    b->uinput_ptr_fd = create_uinput_pointer();
    b->uinput_kbd_fd = create_uinput_keyboard();

    b->sock_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (b->sock_fd < 0) {
        perror("[vdlinux-input] socket");
        return NULL;
    }
    int reuse = 1;
    setsockopt(b->sock_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
    setsockopt(b->sock_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(VD_INPUT_UDP_PORT);

    if (bind(b->sock_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("[vdlinux-input] bind 127.0.0.1:38899");
        close(b->sock_fd);
        b->sock_fd = -1;
        return NULL;
    }
    fprintf(stderr, "[vdlinux-input] Listening for Wine bridge input/audio on 127.0.0.1:%d\n", VD_INPUT_UDP_PORT);

    while (!b->stop_flag) {
        uint8_t raw[1024];
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        ssize_t n = recvfrom(b->sock_fd, raw, sizeof(raw) - 1, 0, (struct sockaddr *)&peer, &peer_len);
        if (n == (ssize_t)sizeof(struct vd_bridge_pkt)) {
            struct vd_bridge_pkt pkt;
            memcpy(&pkt, raw, sizeof(pkt));
            handle_pkt(b, &pkt, &peer, peer_len);
        } else if (n > 6 && memcmp(raw, "VDURL:", 6) == 0) {
            raw[n] = '\0';
            char url_buf[1024];
            snprintf(url_buf, sizeof(url_buf), "%s", (const char *)(raw + 6));
            if (strncmp(url_buf, "steam://", 8) == 0) {
                /* Map SteamVR install/launch probes straight to native Linux SteamVR */
                if (strncmp(url_buf, "steam://install/250820", 22) == 0) {
                    snprintf(url_buf, sizeof(url_buf), "steam://rungameid/250820");
                }
                int is_vr_game = (strstr(url_buf, "/vr") != NULL);
                int is_steamvr = (strstr(url_buf, "/250820") != NULL);
                fprintf(stderr, "[vdlinux-steam] Launching Linux Steam URL: %s (vr_game=%d steamvr=%d)\n",
                        url_buf, is_vr_game, is_steamvr);
                pid_t pid = fork();
                if (pid == 0) {
                    if (fork() == 0) {
                        setsid();
                        if (is_vr_game && !is_steamvr) {
                            /* Ensure native Linux SteamVR is running BEFORE launching the VR game
                             * so Proton/native titles start in VR mode rather than 2D flatscreen. */
                            if (system("pgrep -x vrcompositor >/dev/null 2>&1") != 0) {
                                fprintf(stderr, "[vdlinux-steam] Starting SteamVR first before VR game...\n");
                                if (fork() == 0) {
                                    execlp("steam", "steam", "steam://rungameid/250820", (char *)NULL);
                                    _exit(1);
                                }
                                for (int i = 0; i < 40; i++) {
                                    usleep(250000);
                                    if (system("pgrep -x vrcompositor >/dev/null 2>&1") == 0) {
                                        usleep(1500000);
                                        break;
                                    }
                                }
                            }
                        }
                        execlp("steam", "steam", url_buf, (char *)NULL);
                        execlp("xdg-open", "xdg-open", url_buf, (char *)NULL);
                        _exit(1);
                    }
                    _exit(0);
                } else if (pid > 0) {
                    waitpid(pid, NULL, 0);
                }
            }
        }
    }

    release_all_input(b);
    audio_set_virtual_sink(b, 0);
    return NULL;
}

InputAudioBridge *input_audio_bridge_start(void)
{
    InputAudioBridge *b = (InputAudioBridge *)calloc(1, sizeof(InputAudioBridge));
    if (!b) return NULL;
    b->sock_fd = -1;
    b->uinput_ptr_fd = -1;
    b->uinput_kbd_fd = -1;
    pthread_mutex_init(&b->mon_q_lock, NULL);
    detect_monitor_geometry(b);
    if (pthread_create(&b->thread, NULL, bridge_thread_main, b) == 0) {
        b->started = 1;
    }
    return b;
}

int input_audio_bridge_get_monitors(InputAudioBridge *b, VdMonitorDesc *out, int max_count)
{
    if (!b || !out || max_count <= 0) return 0;
    int n = (b->monitor_count < max_count) ? b->monitor_count : max_count;
    for (int i = 0; i < n; i++) out[i] = b->monitors[i];
    return n;
}

int input_audio_bridge_pop_monitor(InputAudioBridge *b)
{
    if (!b) return -1;
    int idx = -1;
    pthread_mutex_lock(&b->mon_q_lock);
    if (b->mon_q_count > 0) {
        idx = b->mon_q[b->mon_q_head];
        b->mon_q_head = (b->mon_q_head + 1) % 16;
        b->mon_q_count--;
    }
    pthread_mutex_unlock(&b->mon_q_lock);
    return idx;
}

void input_audio_bridge_stop(InputAudioBridge *b)
{
    if (!b) return;
    b->stop_flag = 1;
    if (b->started) pthread_join(b->thread, NULL);
    if (b->sock_fd >= 0) close(b->sock_fd);
    if (b->uinput_ptr_fd >= 0) {
        ioctl(b->uinput_ptr_fd, UI_DEV_DESTROY);
        close(b->uinput_ptr_fd);
    }
    if (b->uinput_kbd_fd >= 0) {
        ioctl(b->uinput_kbd_fd, UI_DEV_DESTROY);
        close(b->uinput_kbd_fd);
    }
    pthread_mutex_destroy(&b->mon_q_lock);
    free(b);
}
