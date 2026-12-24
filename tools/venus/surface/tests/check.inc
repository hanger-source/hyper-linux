// SPDX-License-Identifier: MIT
// The offscreen build alone submits a compute pass. Only its 32-bit error
// counter is read by the CPU. Verify the actual layer, not a separate texture.
static unsigned checks, bad;
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLComputePipelineState> checkPSO;
static id<MTLComputePipelineState> compositePSO;
static id<MTLBuffer> mismatch;
static int setupCheck(void) {
    dev = MTLCreateSystemDefaultDevice();
    queue = [dev newCommandQueue];
    mismatch = [dev newBufferWithLength:12 options:MTLResourceStorageModeShared];
    NSError *err = nil;
    NSString *shader =
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "kernel void check(texture2d<float, access::read> src [[texture(0)]],"
         "device atomic_uint *err [[buffer(0)]],constant uint& f [[buffer(1)]],uint2 p "
         "[[thread_position_in_grid]]){"
         "uint4 color=uint4(round(src.read(p)*255.0f));"
         "uint4 expected=(p.x<src.get_width()/4 && "
         "p.y>=src.get_height()/2)?uint4(0,255,f,255):uint4(f,0,255,255);"
         "if(any(color!=expected))atomic_fetch_add_explicit(err,1u,memory_order_relaxed);}"
         "kernel void composite(texture2d<float, access::read> src [[texture(0)]],"
         "device atomic_uint *err [[buffer(0)]],constant int4 &args [[buffer(1)]],uint2 p "
         "[[thread_position_in_grid]]){"
         "int2 point=int2(p.x,239-p.y);"
         "int2 a=point-int2(10,12),b=point-args.xy;"
         "bool top=all(b>=0)&&all(b<int2(320,192));"
         "int2 q=top?b:a;int f=top?args.w:args.z;"
         "int3 expected=int3(0);"
         "if(all(q>=0)&&all(q<int2(320,192)))expected=(q.x<80&&q.y>=96)?int3(0,255,f):int3(f,0,255);"
         "int3 color=int3(round(src.read(p).rgb*255.0f));"
         "if(p.x>=340&&p.x<348&&p.y<8)expected=int3(255);"
         "if(p.x==344&&p.y==4&&all(color>250))atomic_fetch_add_explicit(err+1,1u,memory_order_relaxed);"
         "if(p.x==344&&p.y==235&&all(color>250))atomic_fetch_add_explicit(err+2,1u,memory_order_relaxed);"
         "if(any(abs(color-expected)>1))atomic_fetch_add_explicit(err,1u,memory_order_relaxed);}";
    id<MTLLibrary> lib = [dev newLibraryWithSource:shader options:nil error:&err];
    if (lib)
        checkPSO = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"check"] error:&err];
    if (lib)
        compositePSO =
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"composite"] error:&err];
    if (!checkPSO || !compositePSO || !queue || !mismatch) {
        fprintf(stderr, "METAL shader %s\n", err.description.UTF8String);
        return -1;
    }
    return 0;
}

static int validate(HLPlane *item) {
    IOSurfaceRef io = item->current;
    const Layout *l = &item->req.layout;
    if (!l->count || !item->bound || !item.clip.superlayer || item.clip.hidden ||
        item.pixels.contents != (__bridge id)io)
        return -1;
    NSView *view = [windows objectForKey:@(item->bound)];
    if (view.window.isVisible || view.layer != item.clip.superlayer || l->count < 2 ||
        item->bound != l->parents[1].xid)
        return -2;
    const Parent *p = &l->parents[1];
    CGFloat sx = view.layer.bounds.size.width / p->width;
    if (fabs(item.clip.frame.origin.x - p->left * sx) > 0.01 ||
        fabs(item.clip.frame.size.width - (p->right - p->left) * sx) > 0.01)
        return -3;
    unsigned WIDTH = item->req.width, HEIGHT = item->req.height;
    unsigned serial = (l->parents[0].xid % 127) + item->frames + (p->x == 160 || p->x == -32 ? 100 : 0);
    MTLTextureDescriptor *desc =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:WIDTH
                                                          height:HEIGHT
                                                       mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [dev newTextureWithDescriptor:desc iosurface:io plane:0];
    if (!texture || IOSurfaceGetID(texture.iosurface) != IOSurfaceGetID(io))
        return -4;
    *(uint32_t *)mismatch.contents = 0;
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cmd computeCommandEncoder];
    [e setComputePipelineState:checkPSO];
    [e setTexture:texture atIndex:0];
    [e setBuffer:mismatch offset:0 atIndex:0];
    [e setBytes:&serial length:sizeof(serial) atIndex:1];
    [e dispatchThreads:MTLSizeMake(WIDTH, HEIGHT, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [e endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.status != MTLCommandBufferStatusCompleted)
        return -8;
    unsigned errors = *(uint32_t *)mismatch.contents;

    return (int)errors;
}
// Exercise Core Animation with the real clip and contents layers, temporarily
// attached to an offscreen renderer at the Xpra client's 2x display scale.
static int composite(HLPlane *top) {
    CALayer *host = top.clip.superlayer;
    HLPlane *back = nil;
    for (HLPlane *p in planes)
        if (p != top && p->bound == top->bound)
            back = p;
    if (!back || !host || top.clip.zPosition <= back.clip.zPosition)
        return -11;
    CGSize size = host.bounds.size;
    if (!size.width || !size.height)
        return -12;
    MTLTextureDescriptor *d =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:368
                                                          height:240
                                                       mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [dev newTextureWithDescriptor:d];
    CARenderer *renderer =
        [CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue : queue}];
    if (!renderer)
        return -13;
    begin();
    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, 368, 240);
    root.backgroundColor = NSColor.blackColor.CGColor;
    CALayer *group = [CALayer layer];
    group.bounds = host.bounds;
    group.position = CGPointMake(184, 120);
    group.geometryFlipped = host.geometryFlipped;
    group.transform = CATransform3DMakeScale(368 / size.width, 240 / size.height, 1);
    [root addSublayer:group];
    CALayer *mark = [CALayer layer];
    mark.frame = CGRectMake(340, 0, 8, 8);
    mark.backgroundColor = NSColor.whiteColor.CGColor;
    [root addSublayer:mark];
    [group addSublayer:back.clip];
    [group addSublayer:top.clip];
    renderer.layer = root;
    renderer.bounds = root.bounds;
    commit();
    [renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
    [renderer addUpdateRect:root.bounds];
    [renderer render];
    [renderer endFrame];
    const Parent *p = top->req.layout.parents;
    int params[] = {p[1].x, p[1].y, back->req.layout.parents[0].xid % 127 + back->frames,
                    p[0].xid % 127 + 100 + top->frames};
    // The white marker is at y=0 in the unflipped Core Animation root.
    // It pins Metal row zero to the bottom edge independently of both planes.
    memset(mismatch.contents, 0, 12);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cmd computeCommandEncoder];
    [e setComputePipelineState:compositePSO];
    [e setTexture:target atIndex:0];
    [e setBuffer:mismatch offset:0 atIndex:0];
    [e setBytes:params length:sizeof(params) atIndex:1];
    [e dispatchThreads:MTLSizeMake(368, 240, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [e endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    begin();
    renderer.layer = nil;
    [host addSublayer:back.clip];
    [host addSublayer:top.clip];
    commit();
    uint32_t *stats = mismatch.contents;
    fprintf(stderr, "HL surface test size=%.1fx%.1f flipped=%d marker(row4,row235)=%u,%u\n", size.width,
            size.height, host.geometryFlipped, stats[1], stats[2]);
    if (cmd.status != MTLCommandBufferStatusCompleted || stats[1] != 1 || stats[2])
        return -14;
    return (int)stats[0];
}
static void check(HLPlane *item) {
    int r = validate(item);
    checks++;
    if (r)
        bad++;
    const Parent *p = &item->req.layout.parents[1];
    if ((p->x == 160 && item->frames == 4) || (p->x == -32 && item->frames == 9)) {
        int rc = composite(item);
        fprintf(stderr, "HL surface composite x=%d errors=%d\n", p->x, rc);
        if (rc)
            bad++;
    }
    if (r || item->frames == 1 || item->frames == 8 || item->frames == 12)
        fprintf(stderr,
                "HL surface check chain=%llu xid=%u parent=%u view=%u size=%ux%u x=%d clip=%d frame=%u "
                "errors=%d\n",
                item->req.chain, item->req.layout.parents[0].xid, p->xid, item->bound, item->req.width,
                item->req.height, p->x, p->right - p->left, item->frames, r);
}
