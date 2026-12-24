// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
// A private control connection per Venus instance. No pixels, device
// pointers, guest virtual addresses or global IOSurface IDs cross this link.
#define HL_ENGINE "HL-X11/"
enum {
    HL_RESERVE = 1,
    HL_CHECK,
    HL_ACQUIRE,
    HL_PRESENT,
    HL_LAYOUT,
    HL_RETIRE,
    HL_EXIT,
    HL_MAX_IMAGES = 8,
    HL_MAX_PARENTS = 12
};
typedef struct {
    uint32_t xid, width, height, order;
    int32_t x, y;
    int32_t left, top, right, bottom;
} Parent;
typedef struct {
    uint32_t count, mapped;
    Parent parents[HL_MAX_PARENTS];
} Layout;
typedef struct {
    uint64_t chain;
    uint32_t op, slot, width, height, format, opaque;
    Layout layout;
} Request;
#ifdef __APPLE__
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <IOSurface/IOSurface.h>
enum { HL_MSG = 0x484c31 };
typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t surface;
    uint64_t client;
    Request req;
} Message;
#endif
