#ifndef VD_ENC_IPC_H
#define VD_ENC_IPC_H

#include <stdint.h>

#define VD_ENC_SHM_OUT_OFFSET   0u
#define VD_ENC_SHM_OUT_SIZE     (4u * 1024u * 1024u)
#define VD_ENC_SHM_IN_OFFSET    (4u * 1024u * 1024u)
#define VD_ENC_SHM_IN_SIZE      (36u * 1024u * 1024u)
#define VD_ENC_SHM_TOTAL_SIZE   (VD_ENC_SHM_IN_OFFSET + VD_ENC_SHM_IN_SIZE)

enum vd_enc_op {
    VD_ENC_OP_INIT = 1,
    VD_ENC_OP_APPLY_CODEC = 2,
    VD_ENC_OP_SET_BITRATE = 3,
    VD_ENC_OP_SET_FRAMERATE = 4,
    VD_ENC_OP_SUBMIT = 5,
    VD_ENC_OP_FLUSH = 6,
    VD_ENC_OP_ACQUIRE = 7,
    VD_ENC_OP_RELEASE = 8,
};

struct vd_enc_req {
    uint32_t op;
    int32_t codec;
    int32_t width;
    int32_t height;
    int32_t row_pitch;
    int32_t buffer_index;
    int32_t force_keyframe;
    int32_t has_bgra;
    int64_t bitrate;
    int32_t framerate;
    int32_t reserved;
};

struct vd_enc_resp {
    int32_t ok;
    int32_t out_size;
    int32_t out_index;
    int32_t reserved;
};

#endif
