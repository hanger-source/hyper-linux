// SPDX-License-Identifier: MIT
// A private XCB connection keeps structure events out of the application's event queue.
// No pixel subscription. Reparenting, clipping and hide still work on idle surfaces.
#include "geometry.h"
#include <poll.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
static int readLayout(Geometry *g, Layout *out) {
    uint32_t window = g->window, child = 0;
    const uint32_t events = XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
    Parent p = {.right = g->state.width, .bottom = g->state.height};
    Layout l = {.mapped = 1};
    for (int i = 0; i < HL_MAX_PARENTS; i++) {
        xcb_change_window_attributes(g->x, window, XCB_CW_EVENT_MASK, &events);
        xcb_query_tree_cookie_t tc = xcb_query_tree(g->x, window);
        xcb_get_geometry_cookie_t gc = xcb_get_geometry(g->x, window);
        xcb_get_window_attributes_cookie_t ac = xcb_get_window_attributes(g->x, window);
        xcb_query_tree_reply_t *t = xcb_query_tree_reply(g->x, tc, NULL);
        xcb_get_geometry_reply_t *r = xcb_get_geometry_reply(g->x, gc, NULL);
        xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(g->x, ac, NULL);
        if (!t || !a || !r) {
            free(t);
            free(r);
            free(a);
            return -1;
        }
        if (a->map_state != XCB_MAP_STATE_VIEWABLE)
            l.mapped = 0;
        p.xid = window;
        p.width = r->width;
        p.height = r->height;
        if (p.left < 0)
            p.left = 0;
        if (p.top < 0)
            p.top = 0;
        if (p.right > r->width)
            p.right = r->width;
        if (p.bottom > r->height)
            p.bottom = r->height;
        if (child) {
            xcb_window_t *children = xcb_query_tree_children(t);
            for (int k = 0; k < xcb_query_tree_children_length(t); k++)
                if (children[k] == child) {
                    p.order = k;
                    break;
                }
        }
        l.parents[l.count++] = p;
        int dx = r->x + r->border_width, dy = r->y + r->border_width;
        p.x += dx;
        p.left += dx;
        p.right += dx;
        p.y += dy;
        p.top += dy;
        p.bottom += dy;
        child = window;
        window = t->parent;
        int done = window == t->root || !window;
        free(r);
        free(a);
        free(t);
        if (done) {
            *out = l;
            return 0;
        }
    }
    return -1;
}
static void *monitor(void *arg) {
    Geometry *g = arg;
    struct pollfd fds[] = {{xcb_get_file_descriptor(g->x), POLLIN, 0}, {g->stop[0], POLLIN, 0}};
    for (;;) {
        int dirty = 0;
        xcb_generic_event_t *e;
        while ((e = xcb_poll_for_event(g->x))) {
            unsigned type = e->response_type & 127;
            if (type >= XCB_CREATE_NOTIFY && type <= XCB_CIRCULATE_NOTIFY)
                dirty = 1;
            free(e);
        }
        if (dirty || xcb_connection_has_error(g->x)) {
            Layout next = {0};
            int lost = readLayout(g, &next);
            pthread_mutex_lock(&g->lock);
            if (lost || memcmp(&g->state.layout, &next, sizeof(next))) {
                g->state.layout = next;
                g->state.op = HL_LAYOUT;
                if (g->visible && request(&g->state) < 0)
                    lost = -1;
                g->lost = lost;
            }
            pthread_mutex_unlock(&g->lock);
            if (lost)
                break;
            continue;
        }
        int rc = poll(fds, 2, -1);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc < 0 || fds[1].revents)
            break;
    }
    return NULL;
}
int watch(Geometry *g, uint32_t window, Request q) {
    g->window = window;
    g->state = q;
    g->x = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(g->x) || readLayout(g, &g->state.layout) || pipe2(g->stop, O_CLOEXEC))
        goto fail;
    pthread_mutex_init(&g->lock, NULL);
    if (!pthread_create(&g->thread, NULL, monitor, g)) {
        g->started = 1;
        return 0;
    }
    pthread_mutex_destroy(&g->lock);
    close(g->stop[0]);
    close(g->stop[1]);
fail:
    xcb_disconnect(g->x);
    return -1;
}
int show(Geometry *g, uint32_t slot) {
    pthread_mutex_lock(&g->lock);
    g->state.op = HL_PRESENT;
    g->state.slot = slot;
    const Parent *p = g->state.layout.parents;
    int result = g->lost                                                        ? VK_ERROR_SURFACE_LOST_KHR
                 : (g->state.width != p->width || g->state.height != p->height) ? VK_ERROR_OUT_OF_DATE_KHR
                 : request(&g->state) < 0                                       ? VK_ERROR_SURFACE_LOST_KHR
                                                                                : VK_SUCCESS;
    if (!result)
        g->visible = 1;
    pthread_mutex_unlock(&g->lock);
    return result;
}
void unwatch(Geometry *g) {
    if (!g->started)
        return;
    close(g->stop[1]);
    pthread_join(g->thread, NULL);
    close(g->stop[0]);
    pthread_mutex_destroy(&g->lock);
    xcb_disconnect(g->x);
    if (g->visible)
        request(&(Request){.op = HL_RETIRE, .chain = g->state.chain});
}
