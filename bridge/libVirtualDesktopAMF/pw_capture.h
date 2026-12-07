#ifndef VD_PW_CAPTURE_H
#define VD_PW_CAPTURE_H

#include <stdint.h>
#include <stddef.h>

#define VD_MAX_MONITORS 4

typedef struct VdMonitorDesc {
    int x;        /* KDE desktop X */
    int y;        /* KDE desktop Y */
    int width;
    int height;
    int hz;
    int is_primary;
    char name[64];
} VdMonitorDesc;

typedef struct PwCapture PwCapture;

/* Starts xdg-desktop-portal ScreenCast (multi-monitor) + PipeWire capture asynchronously. */
PwCapture *pw_capture_start(const VdMonitorDesc *monitors, int monitor_count);

/* Copies the latest captured frame for monitor_idx (0..VD_MAX_MONITORS-1).
 * Returns 1 if a frame is available, 0 if no frame has arrived yet for that monitor.
 */
int pw_capture_copy_latest(PwCapture *cap, int monitor_idx,
                           uint8_t **buf_inout, size_t *cap_inout,
                           int *out_width, int *out_height, int *out_stride,
                           int *out_av_pix_fmt, uint64_t *out_seq);

/* If any PipeWire stream was paused/disconnected by the compositor, trigger an automatic reconnect. */
void pw_capture_ensure_streaming(PwCapture *cap);

void pw_capture_stop(PwCapture *cap);

#endif
