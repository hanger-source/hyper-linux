// SPDX-License-Identifier: MIT
// Xpra owns the ring. The paint acknowledgement is the only permission for
// Xorg to overwrite a slot. Use the mapped bytes as GPU input, never as an
// IOSurface texture: either the stride or the offset may be unaligned.
typedef struct {
    uint32_t x, y, width, height, stride, opaque, hasPrevious;
} DamageRect;

@interface HLFrameSet : NSObject {
  @public
    id<MTLTexture> images[4];
    id<MTLTexture> latest;
    CALayer *layer;
    NSUInteger count;
}
@end
@implementation HLFrameSet
- (void)dealloc {
    [layer removeFromSuperlayer];
}
@end

static NSMutableDictionary<NSNumber *, HLFrameSet *> *frameSets;
static id<MTLCommandQueue> paintQueue;
static id<MTLComputePipelineState> paintPipeline;
static id<MTLBuffer> sharedRing;
static id<MTLTexture> emptyImage;
static unsigned painted;
#ifdef HL_FRAME_TEST
#include "../tests/shared.inc"
#endif

static BOOL initPaint(void) {
    if (paintPipeline)
        return YES;
    id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
    paintQueue = [gpu newCommandQueue];
    NSString *source =
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "struct Rect{uint x,y,w,h,pitch,opaque,previous;};"
         "kernel void paint(device const uchar4 *data [[buffer(0)]],constant Rect& r [[buffer(1)]],"
         "texture2d<float,access::read> prev [[texture(0)]],texture2d<float,access::write> out "
         "[[texture(1)]],"
         "uint2 p [[thread_position_in_grid]]){"
         "uint2 q=p-uint2(r.x,r.y);"
         "float4 color=float4(0);"
         "if(q.x<r.w && q.y<r.h){"
         "uchar4 pix=data[q.y*r.pitch+q.x];"
         "color=float4(pix.bgra)*(1.0f/255.0f);if(r.opaque)color.a=1.0f;"
         "}else if(r.previous && p.x<prev.get_width() && p.y<prev.get_height())color=prev.read(p);"
         "out.write(color,p);}";
    NSError *error = nil;
    id<MTLLibrary> lib = [gpu newLibraryWithSource:source options:nil error:&error];
    if (lib)
        paintPipeline =
            [gpu newComputePipelineStateWithFunction:[lib newFunctionWithName:@"paint"] error:&error];
    if (!paintPipeline || !paintQueue) {
        fprintf(stderr, "HL surface Metal initialization failed %ld\n", (long)error.code);
        return NO;
    }
    MTLTextureDescriptor *d =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:1
                                                          height:1
                                                       mipmapped:NO];
    emptyImage = [gpu newTextureWithDescriptor:d];
    frameSets = [NSMutableDictionary dictionary];
    return YES;
}

static id<MTLTexture> nextImage(HLFrameSet *f, unsigned w, unsigned h) {
    for (unsigned i = 0; i < 4; i++) {
        id<MTLTexture> texture = f->images[i];
        if (texture && (texture == f->latest || IOSurfaceIsInUse(texture.iosurface)))
            continue;
        if (texture && texture.width == w && texture.height == h)
            return texture;
        IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef) @{
            (id)kIOSurfaceWidth : @(w),
            (id)kIOSurfaceHeight : @(h),
            (id)kIOSurfaceBytesPerElement : @4,
            (id)kIOSurfacePixelFormat : @(0x42475241)
        });
        if (!io)
            return nil;
        MTLTextureDescriptor *d =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:w
                                                              height:h
                                                           mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        texture = [paintQueue.device newTextureWithDescriptor:d iosurface:io plane:0];
        CFRelease(io);
        f->images[i] = texture;
        return texture;
    }
    return nil;
}

static void detachFrames(uint32_t xid) {
    HLFrameSet *f = frameSets[@(xid)];
    if (!f)
        return;
    begin();
    [f->layer removeFromSuperlayer];
    f->layer.contents = nil;
    commit();
    [frameSets removeObjectForKey:@(xid)];
}
static void resizeFrames(uint32_t xid) {
    HLFrameSet *f = frameSets[@(xid)];
    if (f && f->layer.superlayer)
        f->layer.frame = f->layer.superlayer.bounds;
}

int surface_paint(uint32_t xid, void *base, size_t size, size_t offset, uint32_t w, uint32_t h, uint32_t x,
                  uint32_t y, uint32_t width, uint32_t height, uint32_t pitch, uint32_t opaque) {
    @autoreleasepool {
        NSView *view = [windows objectForKey:@(xid)];
        if (!view || ![NSThread isMainThread])
            return -1;
        if (!w || !h || w > 16384 || h > 16384 || !width || !height || x >= w || y >= h || width > w - x ||
            height > h - y || !base || offset >= size || offset % 4 || pitch % 4 || pitch < width * 4 ||
            (size_t)(height - 1) * pitch + width * 4 > size - offset)
            return -2;
        if (!initPaint())
            return -3;
        NSUInteger page = (NSUInteger)getpagesize();
        if ((uintptr_t)base % page || size > INT32_MAX)
            return -4;
        NSUInteger span = (size + page - 1) & ~(page - 1);
        if (!sharedRing || sharedRing.contents != base || sharedRing.length != span) {
            sharedRing = [paintQueue.device newBufferWithBytesNoCopy:base
                                                              length:span
                                                             options:MTLResourceStorageModeShared
                                                         deallocator:nil];
            if (!sharedRing || sharedRing.contents != base)
                return -5;
        }
        HLFrameSet *f = frameSets[@(xid)];
        if (!f) {
            f = [HLFrameSet new];
            f->layer = [CALayer layer];
            f->layer.zPosition = 0.5;
            f->layer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
            frameSets[@(xid)] = f;
        }
        id<MTLTexture> dst = nextImage(f, w, h);
        if (!dst)
            return -6;
        DamageRect rect = {x, y, width, height, pitch / 4, opaque, !!f->latest};
        id<MTLCommandBuffer> cmd = [paintQueue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        [enc setComputePipelineState:paintPipeline];
        [enc setBuffer:sharedRing offset:offset atIndex:0];
        [enc setBytes:&rect length:sizeof(rect) atIndex:1];
        [enc setTexture:f->latest ?: emptyImage atIndex:0];
        [enc setTexture:dst atIndex:1];
        [enc dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];
        [cmd commit];
        // The mmap pointer must never outlive the Python paint callbacks.
        [cmd waitUntilCompleted];
        if (!cmd || cmd.status != MTLCommandBufferStatusCompleted)
            return -7;
        begin();
        if (!view.layer)
            view.wantsLayer = YES;
        if (f->layer.superlayer != view.layer)
            [view.layer addSublayer:f->layer];
        resizeFrames(xid);
        f->layer.opaque = opaque != 0;
        f->layer.contents = (__bridge id)dst.iosurface;
        commit();
        if (!f->layer.superlayer || f->layer.contents != (__bridge id)dst.iosurface)
            return -8;
        f->latest = dst;
        ++f->count;
        ++painted;
        if (!(painted & (painted - 1)))
            fprintf(stderr, "HL surface Metal mmap %u\n", painted);
#ifdef HL_FRAME_TEST
        return checkSharedFrame(f->latest, xid, rect, f->count);
#else
        return 0;
#endif
    }
}
static void stopFrames(void) {
    for (NSNumber *xid in [frameSets.allKeys copy])
        detachFrames(xid.unsignedIntValue);
    frameSets = nil;
    sharedRing = nil;
    emptyImage = nil;
    paintPipeline = nil;
    paintQueue = nil;
}
