// SPDX-License-Identifier: MIT
#pragma once
#include "present.h"
#include <pthread.h>
#include <xcb/xcb.h>
typedef struct {
    xcb_connection_t *x;
    uint32_t window;
    int stop[2];
    pthread_t thread;
    pthread_mutex_t lock;
    Request state;
    int started, visible, lost;
} Geometry;
int request(const Request *);
int watch(Geometry *, uint32_t, Request);
int show(Geometry *, uint32_t);
void unwatch(Geometry *);
