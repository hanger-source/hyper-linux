// SPDX-License-Identifier: MIT
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#include <bsm/libbsm.h>
#include "present.h"

// All AppKit and Core Animation mutations run on the main queue. The port
// descriptor pins the buffer until we've taken a local IOSurface use count.
@interface HLPlane : NSObject {
  @public
    Request req;
    uint64_t client;
    IOSurfaceRef current;
    unsigned frames;
    uint32_t bound;
}
@property(nonatomic, strong) CALayer *clip;
@property(nonatomic, strong) CALayer *pixels;
@property(nonatomic, strong) dispatch_source_t exitWatch;
@end

static void releaseFrame(IOSurfaceRef io) {
    if (!io)
        return;
    IOSurfaceDecrementUseCount(io);
    CFRelease(io);
}
@implementation HLPlane
- (instancetype)init {
    if ((self = [super init])) {
        _clip = [CALayer layer];
        _clip.masksToBounds = YES;
        _pixels = [CALayer layer];
        [_clip addSublayer:_pixels];
    }
    return self;
}
- (void)dealloc {
    releaseFrame(current);
}
@end

static mach_port_t port;
static dispatch_source_t receiver;
static NSMapTable<NSNumber *, NSView *> *windows;
static NSMutableArray<HLPlane *> *planes;
static BOOL trace;
static unsigned presented;

static void commit(void) {
    [CATransaction commit];
    [CATransaction flush];
}
static void begin(void) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
}
#ifdef HL_TEST
#include "../tests/check.inc"
#endif
#include "frames.inc"

static void position(HLPlane *item) {
    const Layout *layout = &item->req.layout;
    NSView *view = nil;
    const Parent *p = NULL;
    for (unsigned i = 0; i < layout->count; i++) {
        p = &layout->parents[i];
        view = [windows objectForKey:@(p->xid)];
        if (view)
            break;
    }
    if (!view || !p || !p->width || !p->height) {
        [item.clip removeFromSuperlayer];
        item->bound = 0;
        return;
    }
    if (!view.layer || item.clip.superlayer != view.layer) {
        [item.clip removeFromSuperlayer];
        if (!view.layer)
            view.wantsLayer = YES;
        if (!view.layer) {
            item->bound = 0;
            return;
        }
        [view.layer addSublayer:item.clip];
    }
    item->bound = p->xid;
    item.clip.hidden = !layout->mapped || p->right <= p->left || p->bottom <= p->top;
    if (item.clip.hidden)
        return;
    item.clip.zPosition = 1.0 + p->order;
    CGRect bounds = view.layer.bounds;
    CGFloat sx = bounds.size.width / p->width, sy = bounds.size.height / p->height;
    BOOL flipped = view.layer.geometryFlipped;
    CGFloat y = flipped ? p->top : p->height - p->bottom;
    item.clip.frame = CGRectMake(bounds.origin.x + p->left * sx, bounds.origin.y + y * sy,
                                 (p->right - p->left) * sx, (p->bottom - p->top) * sy);
    item.pixels.frame = CGRectMake((p->x - p->left) * sx,
                                   (flipped ? p->y - p->top : p->bottom - p->y - (int)item->req.height) * sy,
                                   item->req.width * sx, item->req.height * sy);
    item.pixels.opaque = item->req.opaque;
}

static void relayout(void) {
    begin();
    for (HLPlane *p in planes)
        position(p);
    commit();
}
int surface_attach(void *ptr, uint32_t xid) {
    NSView *view = (__bridge NSView *)ptr;
    if (!xid || !view || !windows)
        return -1;
    [windows setObject:view forKey:@(xid)];
    relayout();
    return 0;
}
void surface_resize(uint32_t xid) {
    if (frameSets[@(xid)]) {
        begin();
        resizeFrames(xid);
        commit();
    }
    if ([windows objectForKey:@(xid)])
        relayout();
}
static void removePlane(HLPlane *item) {
    if (item.exitWatch)
        dispatch_source_cancel(item.exitWatch);
    item.exitWatch = nil;
    begin();
    [item.clip removeFromSuperlayer];
    item.pixels.contents = nil;
    commit();
    [planes removeObjectIdenticalTo:item];
    releaseFrame(item->current);
    item->current = NULL;
    if (trace)
        fprintf(stderr, "HL surface retired chain=%llu frames=%u remaining=%lu\n", item->req.chain,
                item->frames, (unsigned long)planes.count);
}
void surface_detach(void *ptr, uint32_t xid) {
    if ([windows objectForKey:@(xid)] != (__bridge NSView *)ptr)
        return;
    [windows removeObjectForKey:@(xid)];
    detachFrames(xid);
    for (HLPlane *item in [planes copy])
        if (item->bound == xid)
            removePlane(item);
}
static void acceptFrame(Message *m, IOSurfaceRef io, pid_t pid) {
    const Request *q = &m->req;
    HLPlane *item = nil;
    for (HLPlane *it in [planes copy]) {
        if (it->client != m->client)
            continue;
        if (q->op == HL_EXIT) {
            removePlane(it);
            continue;
        }
        if (it->req.chain == q->chain) {
            item = it;
            break;
        }
    }
    if (q->op == HL_EXIT)
        return;
    if (q->op == HL_RETIRE) {
        if (item)
            removePlane(item);
        return;
    }
    if (q->op == HL_LAYOUT) {
        if (item) {
            item->req.layout = q->layout;
            begin();
            position(item);
            commit();
            if (trace)
                fprintf(stderr, "HL surface layout chain=%llu bound=%u hidden=%d\n", q->chain, item->bound,
                        item.clip.hidden);
        }
        return;
    }
    if (!io)
        return;
    // The old chain may be destroyed several frames after a resize.
    // A late retirement must never detach its replacement.
    for (HLPlane *it in [planes copy]) {
        if (it == item || it->client != m->client ||
            it->req.layout.parents[0].xid != q->layout.parents[0].xid)
            continue;
        if (it->req.chain > q->chain) {
            releaseFrame(io);
            return;
        }
        removePlane(it);
    }
    if (!item) {
        item = [HLPlane new];
        item->client = m->client;
        [planes addObject:item];
        // A dying vtest worker may not get to send HL_EXIT. The PID comes
        // from the kernel's Mach audit trailer, never from a guest message.
        item.exitWatch = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, pid, DISPATCH_PROC_EXIT,
                                                dispatch_get_main_queue());
        if (item.exitWatch) {
            __weak HLPlane *weak = item;
            dispatch_source_set_event_handler(item.exitWatch, ^{
                HLPlane *p = weak;
                if (p && p.exitWatch)
                    removePlane(p);
            });
            dispatch_resume(item.exitWatch);
        }
    }
    IOSurfaceRef prev = item->current;
    BOOL moved =
        !item->bound || !item.clip.superlayer || memcmp(&item->req.layout, &q->layout, sizeof(Layout)) != 0;
    item->current = io;
    item->req = *q;
    ++item->frames;
    begin();
    if (moved)
        position(item);
    item.pixels.contents = (__bridge id)io;
    commit();
    releaseFrame(prev);
    if (item->bound && item.clip.superlayer && !item.clip.hidden && item.pixels.contents == (__bridge id)io) {
        ++presented;
        if (!(presented & (presented - 1)))
            fprintf(stderr, "HL surface attached %u\n", presented);
    }
#ifdef HL_TEST
    check(item);
#endif
}
static int receiveOne(void) {
    struct {
        Message m;
        mach_msg_max_trailer_t trailer;
    } buf = {0};
    Message *m = &buf.m;
    kern_return_t r = mach_msg(
        &m->header, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT), 0,
        sizeof(buf), port, 0, 0);
    if (r)
        return 0;
    const Request *q = &m->req;
    BOOL complex = (m->header.msgh_bits & MACH_MSGH_BITS_COMPLEX) != 0;
    mach_msg_audit_trailer_t *audit = (void *)((char *)m + sizeof(*m));
    if (m->header.msgh_id == HL_MSG && m->header.msgh_size == sizeof(*m) && m->client &&
        audit->msgh_trailer_size >= sizeof(*audit) && audit_token_to_euid(audit->msgh_audit) == geteuid() &&
        q->layout.count <= HL_MAX_PARENTS && q->slot < HL_MAX_IMAGES) {
        if (complex && q->op == HL_PRESENT && q->layout.count && m->body.msgh_descriptor_count == 1 &&
            m->surface.type == MACH_MSG_PORT_DESCRIPTOR) {
            IOSurfaceRef io = IOSurfaceLookupFromMachPort(m->surface.name);
            if (io && IOSurfaceGetWidth(io) == q->width && IOSurfaceGetHeight(io) == q->height &&
                IOSurfaceGetPixelFormat(io) == 0x42475241) {
                IOSurfaceIncrementUseCount(io);
                acceptFrame(m, io, audit_token_to_pid(audit->msgh_audit));
            } else if (io)
                CFRelease(io);
        } else if (!complex)
            acceptFrame(m, NULL, 0);
    }
    mach_msg_destroy(&m->header);
    return 1;
}
int surface_start(char *name) {
    trace = getenv("HL_SURFACE_TRACE") != NULL;
#ifdef HL_TEST
    if (setupCheck())
        return -1;
#endif
    kern_return_t r = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    if (!r)
        r = mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
    if (!r)
        r = bootstrap_register(bootstrap_port, name, port);
    if (r) {
        if (port)
            mach_port_destroy(mach_task_self(), port);
        port = 0;
        return r;
    }
    windows = [NSMapTable strongToWeakObjectsMapTable];
    planes = [NSMutableArray array];
    receiver = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, port, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(receiver, ^{
        @autoreleasepool {
            for (int i = 0; i < 16 && receiveOne(); i++) {
            }
        }
    });
    mach_port_t captured = port;
    dispatch_source_set_cancel_handler(receiver, ^{
        mach_port_destroy(mach_task_self(), captured);
    });
    dispatch_resume(receiver);
    return 0;
}
void surface_stop(void) {
    stopFrames();
    if (!receiver)
        return;
    dispatch_source_cancel(receiver);
    receiver = nil;
    for (HLPlane *it in [planes copy])
        removePlane(it);
    planes = nil;
    windows = nil;
#ifdef HL_TEST
    fprintf(stderr, "HL surface complete checks=%u failed=%u\n", checks, bad);
#endif
}
