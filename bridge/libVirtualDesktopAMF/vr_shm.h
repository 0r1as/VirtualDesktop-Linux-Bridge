#ifndef VD_VR_SHM_H
#define VD_VR_SHM_H

#include <stdint.h>

#define VD_VR_SHM_FILE   "/dev/shm/vdlinux-vr.shm"
#define VD_VR_SHM_MAGIC  0x56445652u /* 'VDVR' */

#define VD_VR_MAX_EYE_W  3200u
#define VD_VR_MAX_EYE_H  3200u
#define VD_VR_EYE_MAX_BYTES (VD_VR_MAX_EYE_W * VD_VR_MAX_EYE_H * 4u)
#define VD_VR_HDR_SIZE   4096u
#define VD_VR_EYE0_OFF   VD_VR_HDR_SIZE
#define VD_VR_EYE1_OFF   (VD_VR_HDR_SIZE + VD_VR_EYE_MAX_BYTES)
#define VD_VR_SLOT1_EYE0_OFF (VD_VR_HDR_SIZE + VD_VR_EYE_MAX_BYTES * 2u)
#define VD_VR_SLOT1_EYE1_OFF (VD_VR_HDR_SIZE + VD_VR_EYE_MAX_BYTES * 3u)
#define VD_VR_SHM_TOTAL  (VD_VR_HDR_SIZE + VD_VR_EYE_MAX_BYTES * 4u)

typedef struct VdVrShmHeader {
    uint32_t magic;
    uint32_t version;

    /* Session control (written by SteamVR driver, observed by WineBridge & encoder) */
    volatile uint32_t vr_requested;
    volatile uint32_t vr_active;

    /* Display geometry (written by WineBridge from OculusDriverData) */
    int32_t eye_width;
    int32_t eye_height;
    float refresh_rate;
    float ipd;
    float fov_left[4];   /* UpTan, DownTan, LeftTan, RightTan */
    float fov_right[4];

    /* Live 90Hz tracking (written by WineBridge on PoseUpdatedEvent) */
    volatile uint64_t pose_seq;
    int32_t frame_index;
    int32_t pad0;
    int64_t pose_timestamp;

    float hmd_quat[4];   /* x, y, z, w */
    float hmd_pos[3];
    float hmd_vel[3];
    float hmd_angvel[3];
    uint32_t hmd_valid;

    float hand_quat[2][4]; /* [0]=Left, [1]=Right */
    float hand_pos[2][3];
    float hand_vel[2][3];
    float hand_angvel[2][3];
    uint32_t hand_valid[2];

    int16_t ctrl_buttons;
    int16_t ctrl_touches;
    uint8_t left_trigger;
    uint8_t right_trigger;
    uint8_t left_grip;
    uint8_t right_grip;
    int16_t left_thumb_x;
    int16_t left_thumb_y;
    int16_t right_thumb_x;
    int16_t right_thumb_y;

    /* Frame submission (written by SteamVR driver, read by WineBridge & vdlinux-encoder) */
    volatile uint64_t present_seq;
    volatile uint64_t rendered_seq;
    int32_t present_frame_index;
    int32_t submit_format; /* 0 = BGRA8, 1 = RGBA8 */
    int64_t present_pose_timestamp;
    int32_t submit_w;
    int32_t submit_h;
    int32_t submit_stride;
    int32_t pad1;
    uint32_t eye_offset[2];

    /* Haptics (written by SteamVR driver, forwarded by WineBridge) */
    float haptic_amp[2];

    /* Calibrated floor/eye height in meters (written by WineBridge from OculusDriverData) */
    float floor_height;
    /* Connected headset model ID from Virtual Desktop Streamer */
    int32_t hmd_model;

    /* Per-slot atomic frame metadata + upload completion counter (prevents frameIdx/pixel race!) */
    volatile uint64_t uploaded_seq;
    int32_t slot_frame_index[2];
    int64_t slot_pose_timestamp[2];
    int32_t slot_w[2];
    int32_t slot_h[2];
    int32_t slot_stride[2];
} VdVrShmHeader;

#endif
