/* Wire format of the raw colour socket (headset/rawcolour.cpp serves it,
 * tools/colour_decode.c reads it; that file repeats these definitions, keep
 * them in step).
 *
 * Abstract unix socket "quest3-ir-raw", SOCK_SEQPACKET. On connect the helper
 * sends one RawHeader, then 2 * per_camera AHardwareBuffers
 * (AHardwareBuffer_sendHandleToUnixSocket): camera slot 0's raw buffers 0..n-1,
 * then slot 1's. Each is an RGBA8 view_width x view_height view of one RAW10
 * buffer (width x height pixels, stride bytes a row, MIPI packed). Then one
 * RawFrame per frame set. Slot 0 is the left colour camera. */
#ifndef QUEST3_IR_RAWCOLOUR_H
#define QUEST3_IR_RAWCOLOUR_H
#include <stdint.h>

#define RAW_SOCKET_NAME "quest3-ir-raw"
#define RAW_MAGIC_HEADER 0x48524951u /* "QIRH" */
#define RAW_MAGIC_FRAME 0x46524951u  /* "QIRF" */
#define RAW_VERSION 2u
#define RAW_WIDTH 4656
#define RAW_HEIGHT 3496
#define RAW_STRIDE 5840
#define VIEW_WIDTH 1280
#define VIEW_HEIGHT 3988
#define RAW_PER_CAMERA 8

typedef struct {
    uint32_t magic, version, per_camera;
    uint32_t width, height, stride, view_width, view_height;
    int32_t camera[2];
    uint32_t reserved[6];
} RawHeader; /* 64 bytes */

typedef struct {
    uint32_t magic, seq;
    uint64_t publish_ns;  /* the sensor service's publish time (CLOCK_MONOTONIC) */
    uint64_t arrival_ns;  /* when the helper got the frame set */
    struct {
        int32_t yuv, raw;     /* buffer indices, -1 if absent */
        uint64_t capture_ns;  /* capture time of this camera's frames */
        float gain, exposure; /* the sensor's: total gain, exposure time in seconds */
    } cam[2];
} RawFrame; /* 72 bytes */

#endif
