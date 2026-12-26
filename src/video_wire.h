/* SPDX-License-Identifier: Apache-2.0 */
#ifndef HL_VIDEO_WIRE_H
#define HL_VIDEO_WIRE_H

#include <stdint.h>

/* One local stream per open file description. Only flat, single-planar
 * V4L2 structures are transferred, never nested pointers. A successful
 * ioctl returns one zero byte followed by _IOC_SIZE bytes for _IOC_READ.
 * An error is one Linux errno byte. MAP returns an anonymous shm fd.
 * READY is a level notification: consume it before the next reply. The
 * server rearms it after that reply if any frames remain available. */
#define HL_VIDEO_READY 255
#define HL_VIDEO_MAP   0
#define HL_VIDEO_DQBUF 0xc0585611u
#define HL_VIDEO_SIZE(cmd) (((cmd) >> 16) & 0x3fffu)
#define HL_VIDEO_READ  0x80000000u
#define HL_VIDEO_WRITE 0x40000000u

typedef struct {
    uint32_t command, reserved;
    union {
        struct { uint64_t offset, length; } map;
        uint8_t data[256];
    };
} hl_video_request;

#endif
