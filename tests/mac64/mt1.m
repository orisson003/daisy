/* tests/mac64 mt1 (batch 5): a Metal program (compute, no window): the device, a library compiled from source by
   Metal's own compiler, a pipeline, buffers the program writes and reads through their contents pointers,
   MTLSize structures by value (24 bytes: SysV in memory, Apple by address), a completion handler block */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void sq(device const float *in [[buffer(0)]], device float *out [[buffer(1)]], constant float &k [[buffer(2)]],"
    " uint i [[thread_position_in_grid]]) { out[i] = in[i] * in[i] + k; }\n";
int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { printf("no Metal device\n"); return 2; }
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { printf("library: %s\n", err.localizedDescription.UTF8String); return 3; }
        id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"sq"] error:&err];
        if (!ps) { printf("pipeline: %s\n", err.localizedDescription.UTF8String); return 4; }
        enum { N = 1024 };
        id<MTLBuffer> in = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> out = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        float *p = in.contents; for (int i = 0; i < N; i++) p[i] = (float)i / 8;
        float k = 0.5f;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        __block int handled = 0;
        [cb addCompletedHandler:^(id<MTLCommandBuffer> b) { handled = b.status == MTLCommandBufferStatusCompleted; }];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:ps];
        [e setBuffer:in offset:0 atIndex:0]; [e setBuffer:out offset:0 atIndex:1]; [e setBytes:&k length:sizeof k atIndex:2];
        [e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
        float *o = out.contents; double sum = 0; for (int i = 0; i < N; i++) sum += o[i];
        printf("out[3] %.4f out[1000] %.4f sum %.1f handler %d\n", o[3], o[1000], sum, handled);
        printf("max threads per group %lu\n", (unsigned long)(ps.maxTotalThreadsPerThreadgroup >= 64));
    }
    return 0;
}
