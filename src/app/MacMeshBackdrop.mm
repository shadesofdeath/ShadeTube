#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "app/MacMeshBackdrop.h"
#include "core/Log.h"
#include "gfx/Device.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace st::app::mac {

namespace {

struct alignas(16) MeshUniforms {
    float c[5][4];      // linear RGB + pad for colors 0..4
    uint32_t width;
    uint32_t height;
    float timeSec;
    float ditherAmt;
};

static const char* const kMeshShaderSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct Uniforms {
    float4 c[5];
    uint width;
    uint height;
    float timeSec;
    float ditherAmt;
};

inline float3 toSrgb(float3 lin) {
    float3 x = clamp(lin, 0.0f, 1.0f);
    float3 lo = x * 12.92f;
    float3 hi = 1.055f * pow(max(x, float3(1e-6f)), float3(1.0f / 2.4f)) - 0.055f;
    return select(hi, lo, x <= float3(0.0031308f));
}

inline void bernstein3(float t, thread float (&b)[4]) {
    float u = 1.0f - t;
    float u2 = u * u;
    float t2 = t * t;
    b[0] = u2 * u;
    b[1] = 3.0f * u2 * t;
    b[2] = 3.0f * u * t2;
    b[3] = t2 * t;
}

inline float hash21(uint2 p) {
    uint n = p.x * 1664525u + p.y * 1013904223u;
    n ^= (n >> 16);
    n *= 0x85ebca6bu;
    n ^= (n >> 13);
    n *= 0xc2b2ae35u;
    n ^= (n >> 16);
    return float(n & 0xFFFFu) / 65535.0f;
}

kernel void meshBackdrop(device uint* outPixels [[buffer(0)]],
                         constant Uniforms& u [[buffer(1)]],
                         uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= u.width || gid.y >= u.height) return;

    float2 uv = float2((float(gid.x) + 0.5f) / float(u.width),
                       (float(gid.y) + 0.5f) / float(u.height));
    float t = u.timeSec;

    // Gentle organic domain warp so the 4x4 bicubic mesh breathes slowly without hard creases.
    float2 warp = float2(
        0.055f * sin(uv.y * 3.1f + t * 0.17f) + 0.032f * cos(uv.x * 2.7f - t * 0.13f),
        0.055f * cos(uv.x * 3.3f + t * 0.14f) + 0.032f * sin(uv.y * 2.5f - t * 0.19f)
    );
    float2 wuv = clamp(uv + warp * (1.0f - 0.35f * length(uv - 0.5f)), 0.0f, 1.0f);

    float bx[4], by[4];
    bernstein3(wuv.x, bx);
    bernstein3(wuv.y, by);

    // 4x4 mesh vertices: each node mixes ground (c[0]) with drifting weights of c[1..4].
    // Non-negative weights summing to 1.0 keep the entire patch inside the WCAG textBand linear hull.
    float3 accum = float3(0.0f);
    for (int j = 0; j < 4; ++j) {
        for (int i = 0; i < 4; ++i) {
            float phase = float(i * 5 + j * 7) * 0.91f;
            float w0 = 0.28f + 0.10f * sin(t * 0.09f + phase);
            float w1 = max(0.0f, 0.35f + 0.30f * sin(t * 0.11f + phase * 1.1f + float(3 - i) * 0.8f));
            float w2 = max(0.0f, 0.35f + 0.30f * cos(t * 0.08f + phase * 0.8f + float(i) * 0.9f));
            float w3 = max(0.0f, 0.32f + 0.28f * sin(t * 0.13f + phase * 1.4f + float(j) * 0.85f));
            float w4 = max(0.0f, 0.30f + 0.28f * cos(t * 0.07f + phase * 1.3f + float(3 - j) * 0.9f));

            // Bias quadrants so each palette accent has an unmistakable region on entry
            if (i <= 1 && j <= 1) w1 += 0.45f;
            if (i >= 2 && j <= 1) w2 += 0.45f;
            if (i <= 1 && j >= 2) w3 += 0.45f;
            if (i >= 2 && j >= 2) w4 += 0.45f;
            if ((i == 1 || i == 2) && (j == 1 || j == 2)) w0 += 0.22f;

            float inv = 1.0f / (w0 + w1 + w2 + w3 + w4);
            float3 nodeColor = (u.c[0].rgb * w0 + u.c[1].rgb * w1 + u.c[2].rgb * w2 +
                                u.c[3].rgb * w3 + u.c[4].rgb * w4) * inv;
            accum += nodeColor * (bx[i] * by[j]);
        }
    }

    float3 srgb = toSrgb(accum);
    if (u.ditherAmt > 0.0f) {
        float tri = hash21(gid) - hash21(gid + uint2(17u, 53u));
        srgb = clamp(srgb + tri * (u.ditherAmt / 255.0f), 0.0f, 1.0f);
    }
    uint r = uint(rint(srgb.r * 255.0f));
    uint g = uint(rint(srgb.g * 255.0f));
    uint b = uint(rint(srgb.b * 255.0f));
    outPixels[gid.y * u.width + gid.x] = 0xFF000000u | (r << 16) | (g << 8) | b;
}
)MSL";

struct MetalState {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLComputePipelineState> pipeline = nil;
    id<MTLBuffer> outBuf = nil;
    size_t outBytes = 0;
    bool initialized = false;
    bool failed = false;

    void releaseBuffers() {
        outBuf = nil;
        outBytes = 0;
    }

    bool ensure() {
        static const int hook = gfx::Device::get().addReleaseHook([this] { releaseBuffers(); });
        (void)hook;
        if (failed) return false;
        if (!initialized) {
            initialized = true;
            device = MTLCreateSystemDefaultDevice();
            if (!device) {
                failed = true;
                return false;
            }
            queue = [device newCommandQueue];
            if (!queue) {
                failed = true;
                return false;
            }
            NSError* err = nil;
            MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
            NSString* src = [NSString stringWithUTF8String:kMeshShaderSource];
            id<MTLLibrary> lib = [device newLibraryWithSource:src options:opts error:&err];
            if (!lib) {
                ST_LOG_WARN("macmesh", "Metal shader compile failed: {}",
                            err ? err.localizedDescription.UTF8String : "unknown");
                failed = true;
                return false;
            }
            id<MTLFunction> fn = [lib newFunctionWithName:@"meshBackdrop"];
            if (!fn) {
                failed = true;
                return false;
            }
            pipeline = [device newComputePipelineStateWithFunction:fn error:&err];
            if (!pipeline) {
                ST_LOG_WARN("macmesh", "Metal pipeline failed: {}",
                            err ? err.localizedDescription.UTF8String : "unknown");
                failed = true;
                return false;
            }
        }
        return pipeline != nil && queue != nil;
    }

    id<MTLBuffer> ensureBuffer(size_t bytes) {
        if (!outBuf || outBytes < bytes) {
            outBytes = std::max(bytes, size_t(64 * 1024));
            outBuf = [device newBufferWithLength:outBytes options:MTLResourceStorageModeShared];
        }
        return outBuf;
    }
};

MetalState& state() {
    static MetalState s;
    return s;
}

} // namespace

bool renderMeshBackdrop(uint32_t* outBgra, int width, int height, const cover::Fitted& colors, double driftT, bool dither) {
    if (!outBgra || width <= 0 || height <= 0) return false;
    @autoreleasepool {
        auto& st = state();
        if (!st.ensure()) return false;
        const size_t needBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * sizeof(uint32_t);
        id<MTLBuffer> buf = st.ensureBuffer(needBytes);
        if (!buf) return false;

        MeshUniforms u{};
        for (int i = 0; i < cover::kPaletteSize; ++i) {
            u.c[i][0] = colors.c[i].r;
            u.c[i][1] = colors.c[i].g;
            u.c[i][2] = colors.c[i].b;
            u.c[i][3] = 1.f;
        }
        u.width = static_cast<uint32_t>(width);
        u.height = static_cast<uint32_t>(height);
        u.timeSec = static_cast<float>(std::fmod(driftT, 10000.0));
        u.ditherAmt = dither ? 0.85f : 0.f;

        id<MTLCommandBuffer> cmd = [st.queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        if (!cmd || !enc) return false;
        [enc setComputePipelineState:st.pipeline];
        [enc setBuffer:buf offset:0 atIndex:0];
        [enc setBytes:&u length:sizeof(u) atIndex:1];
        const MTLSize tg = MTLSizeMake(8, 8, 1);
        const MTLSize grid = MTLSizeMake((static_cast<NSUInteger>(width) + 7) / 8,
                                         (static_cast<NSUInteger>(height) + 7) / 8, 1);
        [enc dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        if (cmd.status != MTLCommandBufferStatusCompleted) return false;

        std::memcpy(outBgra, [buf contents], needBytes);
        return true;
    }
}

} // namespace st::app::mac
