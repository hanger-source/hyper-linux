// SPDX-License-Identifier: MIT
// Independently check final composited pixel values on the GPU.
static int checkSharedFrame(id<MTLTexture> t, uint32_t xid, DamageRect r, NSUInteger count) {
    static id<MTLComputePipelineState> check;
    static id<MTLBuffer> result;
    id<MTLDevice> gpu = paintQueue.device;
    if (!check) {
        result = [gpu newBufferWithLength:8 options:MTLResourceStorageModeShared];
        NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
                         "kernel void test(texture2d<float,access::read> src [[texture(0)]],"
                         "device atomic_uint *err [[buffer(0)]],constant uint& odd [[buffer(1)]],uint2 p "
                         "[[thread_position_in_grid]]){"
                         "uint4 rgb=uint4(round(src.read(p)*255.0));"
                         "uint color=rgb.r*65536u+rgb.g*256u+rgb.b;"
                         "uint base=odd?0x1759e2u:0x57ba10u;uint painted=odd?0xe13200u:0x62ec00u;"
                         "bool inside=p.x>=2&&p.x<832&&p.y>=91&&p.y<1579;"
                         "uint4 sample=uint4(round(src.read(uint2(31,287))*255.0));"
                         "uint center=sample.r*65536u+sample.g*256u+sample.b;"
                         "bool valid=center==base||(center>painted&&center<=painted+28u);"
                         "bool corner=p.x>=7&&p.x<134&&p.y>=4&&p.y<57;"
                         "uint4 patch=uint4(round(src.read(uint2(23,31))*255.0));"
                         "uint small=patch.r*65536u+patch.g*256u+patch.b;"
                         "valid=valid&&(small==base||(small>=0x5920d0u && small<=0x5920d5u));"
                         "if(!valid||color!=(corner?small:(inside?center:base))||rgb.a!=255)atomic_fetch_add_"
                         "explicit(err,1u,memory_order_relaxed);"
                         "if(!p.x&&!p.y)atomic_store_explicit(err+1,center==base?0:center-painted,memory_"
                         "order_relaxed);}";
        NSError *error = nil;
        id<MTLLibrary> lib = [gpu newLibraryWithSource:src options:nil error:&error];
        check = [gpu newComputePipelineStateWithFunction:[lib newFunctionWithName:@"test"] error:&error];
        if (!check) {
            fprintf(stderr, "HL surface test Metal %s\n", error.description.UTF8String);
            return -28;
        }
    }
    if (t.width != 834 || t.height != 1582 || !t.iosurface)
        return -29;
    uint32_t *status = result.contents;
    status[0] = status[1] = 0;
    uint32_t odd = xid & 1;
    id<MTLCommandBuffer> cmd = [paintQueue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cmd computeCommandEncoder];
    [e setComputePipelineState:check];
    [e setTexture:t atIndex:0];
    [e setBuffer:result offset:0 atIndex:0];
    [e setBytes:&odd length:4 atIndex:1];
    [e dispatchThreads:MTLSizeMake(t.width, t.height, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [e endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    fprintf(stderr, "HL surface result xid=%u frame=%lu value=%u damage=%ux%u+%u+%u errors=%u\n", xid, count,
            status[1], r.width, r.height, r.x, r.y, status[0]);
    return (cmd.status == MTLCommandBufferStatusCompleted && !status[0]) ? 0 : -30;
}
