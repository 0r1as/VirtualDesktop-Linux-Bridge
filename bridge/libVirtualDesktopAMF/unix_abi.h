#ifndef VD_AMF_UNIX_ABI_H
#define VD_AMF_UNIX_ABI_H

#include <stdint.h>

enum vd_amf_unix_funcs {
    VD_AMF_UNIX_INIT = 0,
    VD_AMF_UNIX_CREATE_ENCODER,
    VD_AMF_UNIX_RELEASE_ENCODER,
    VD_AMF_UNIX_APPLY_CODEC,
    VD_AMF_UNIX_SET_BITRATE,
    VD_AMF_UNIX_SET_FRAMERATE,
    VD_AMF_UNIX_SUBMIT_FRAME,
    VD_AMF_UNIX_FLUSH,
    VD_AMF_UNIX_ACQUIRE_OUTPUT,
    VD_AMF_UNIX_RELEASE_OUTPUT,
    VD_AMF_UNIX_COUNT
};

struct vd_amf_init_params {
    int32_t ok;
};

struct vd_amf_create_encoder_params {
    uint64_t handle;
};

struct vd_amf_release_encoder_params {
    uint64_t handle;
};

struct vd_amf_apply_codec_params {
    uint64_t handle;
    int32_t codec;
    int32_t width;
    int32_t height;
    int32_t ok;
    int32_t want_readback;
};

struct vd_amf_set_bitrate_params {
    uint64_t handle;
    int64_t bitrate;
};

struct vd_amf_set_framerate_params {
    uint64_t handle;
    int32_t framerate;
};

struct vd_amf_submit_frame_params {
    uint64_t handle;
    uint64_t bgra_ptr;
    int32_t row_pitch;
    int32_t width;
    int32_t height;
    int32_t buffer_index;
    int32_t force_keyframe;
    int32_t ok;
};

struct vd_amf_flush_params {
    uint64_t handle;
};

struct vd_amf_acquire_output_params {
    uint64_t handle;
    uint64_t out_ptr;
    int32_t out_size;
    int32_t out_index;
    int32_t ok;
};

struct vd_amf_release_output_params {
    uint64_t handle;
};

#endif
