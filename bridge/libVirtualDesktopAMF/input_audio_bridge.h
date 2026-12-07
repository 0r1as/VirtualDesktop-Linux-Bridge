#ifndef VD_INPUT_AUDIO_BRIDGE_H
#define VD_INPUT_AUDIO_BRIDGE_H

#include <stdint.h>
#include "pw_capture.h"

#define VD_INPUT_UDP_PORT 38899

enum vd_bridge_msg_type {
    VD_MSG_POINTER_ABS   = 1, /* payload: int32 x_rel_primary, int32 y_rel_primary, int32 mon_w, int32 mon_h, uint32 buttons */
    VD_MSG_MOUSE_REL     = 2, /* payload: int32 dx, int32 dy, int32 wheel_x, int32 wheel_y, uint32 buttons */
    VD_MSG_SCROLL        = 3, /* payload: int32 sx, int32 sy */
    VD_MSG_KEY_SCANCODE  = 4, /* payload: uint32 scancode, int32 down */
    VD_MSG_KEY_ASCII     = 5, /* payload: uint32 ascii_char */
    VD_MSG_AUDIO_SET     = 6, /* payload: int32 enable (1=switch to Virtual Desktop Audio null sink, 0=restore) */
    VD_MSG_RELEASE_ALL   = 7, /* release all held buttons/keys */
    VD_MSG_BEGIN_CAPTURE = 8, /* payload: int32 monitor_index */
};

struct vd_bridge_pkt {
    uint32_t magic; /* 0x5644494E 'VDIN' */
    uint32_t type;
    int32_t a;
    int32_t b;
    int32_t c;
    int32_t d;
    uint32_t u;
};

typedef struct InputAudioBridge InputAudioBridge;

InputAudioBridge *input_audio_bridge_start(void);
int input_audio_bridge_get_monitors(InputAudioBridge *b, VdMonitorDesc *out, int max_count);
int input_audio_bridge_pop_monitor(InputAudioBridge *b);
void input_audio_bridge_stop(InputAudioBridge *b);

#endif
