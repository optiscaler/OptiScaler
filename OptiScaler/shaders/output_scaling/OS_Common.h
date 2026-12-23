#pragma once

#include "SysUtils.h"

#include <Config.h>

struct alignas(256) Constants
{
    int32_t srcWidth;
    int32_t srcHeight;
    int32_t destWidth;
    int32_t destHeight;
};

// Picks the shader to use, ratio is the size of the upscaled image divided by the display size.
// The FSR1 shader can only upscale, for downscaling it does a single bilinear sample. That averages at most 2x2 texels,
// so above a ratio of 2.0 it would skip some of them and look pixelated.
inline static Scaler GetScalerForRatio(float ratio)
{
    const auto scaler = Config::Instance()->OutputScalingDownscaler.value_or_default();
    return scaler == Scaler::FSR1 && ratio > 2.0f ? Scaler::Bicubic : scaler;
}

inline static std::string downsampleCodeLanczos3 = R"(
// Lanczos3 downscaler
//
// Every output pixel is a weighted average of the source texels around it. The kernel (the weight by distance)
// is stretched by the downscale ratio, so that all texels under an output pixel count. If some were left out,
// thin lines would break up and fine patterns would turn into moire.
//
// The image is filtered along X first, then along Y. Pixels of an 8x8 group need mostly the same weights and
// the same rows filtered along X, so the group calculates them once and shares them.
//
// A tap is one source texel read by the kernel along one axis.
#ifdef VK_MODE
cbuffer Params : register(b0, space0)
#else
cbuffer Params : register(b0)
#endif
{
    int _SrcWidth;
    int _SrcHeight;
    int _DstWidth;
    int _DstHeight;
};

#ifdef VK_MODE
[[vk::binding(1, 0)]]
#endif
Texture2D<float4> InputTexture : register(t0);

#ifdef VK_MODE
[[vk::binding(2, 0)]]
#endif
RWTexture2D<float4> OutputTexture : register(u0);

#ifdef VK_MODE
[[vk::binding(3, 0)]]
#endif
SamplerState LinearClampSampler : register(s0);

#define GROUP_SIZE 8

// The kernel ends at this distance from its center, before stretching
#define RADIUS 3.0f

// Multiplies the stretching of the kernel. 1.0 removes nearly all detail too fine for the output but looks soft,
// lower values are sharper and let more moire through
#define KERNEL_WIDTH 0.85f

// How far the result can go past the darkest and the brightest tap, as a fraction of their values
#define OVERSHOOT 0.25f

// Highest ratio the kernel is stretched for, same as the limit of the OutputScaling Multiplier setting
#define MAX_SCALE 3.0f

// Array sizes. Taps need at least 2 * RADIUS * MAX_SCALE, rows (GROUP_SIZE - 1) * MAX_SCALE + MAX_TAPS
#define MAX_TAPS 20
#define MAX_ROWS 48

#define AXIS_X 0
#define AXIS_Y 1

// For the 8 columns (AXIS_X) and then the 8 rows (AXIS_Y) of the group: the texel index of the first tap and
// the weights of all taps
groupshared int g_FirstTap[2 * GROUP_SIZE];
groupshared float g_Weight[2 * GROUP_SIZE * MAX_TAPS];

// Source rows already filtered along X, one color for each column of the group
groupshared float3 g_Color[MAX_ROWS * GROUP_SIZE];

static float Sinc(float x)
{
    x *= 3.1415926535f;
    if (abs(x) < 1e-5f)
        return 1.0f;
    return sin(x) / x;
}

// Sinc is the ideal lowpass filter but never ends, multiplying by a wider sinc fades it out at RADIUS
static float Kernel(float x)
{
    if (abs(x) >= RADIUS)
        return 0.0f;

    return Sinc(x) * Sinc(x / RADIUS);
}

// The kernel has negative weights, which make edges overshoot. A little of that looks sharp, but next to bright
// HDR pixels it would be big enough to leave dark halos. The limit scales with the values of the taps and not with
// the difference between them, that way a dark pixel stays dark no matter how bright its neighbour is.
static float3 LimitRinging(float3 color, float3 mn, float3 mx)
{
    return clamp(color, mn - abs(mn) * OVERSHOOT, mx + abs(mx) * OVERSHOOT);
}

[numthreads(GROUP_SIZE, GROUP_SIZE, 1)]
void CSMain(uint3 id : SV_DispatchThreadID, uint3 groupId : SV_GroupID, uint3 threadId : SV_GroupThreadID,
            uint threadIndex : SV_GroupIndex)
{
    float2 scale = float2((float) _SrcWidth / (float) _DstWidth, (float) _SrcHeight / (float) _DstHeight);
    float2 kernelScale = clamp(scale * KERNEL_WIDTH, 1.0f, MAX_SCALE);
    uint2 tapCount = min((uint2) ceil(2.0f * RADIUS * kernelScale), MAX_TAPS);
    int2 srcLast = int2(_SrcWidth, _SrcHeight) - 1;
    uint i;

    // The work of each step is split between the 64 threads of the group, every thread takes each 64th item

    // Step 1: weights. The array has room for the highest ratio, unused taps are outside of the kernel and get 0
    for (i = threadIndex; i < 2 * GROUP_SIZE * MAX_TAPS; i += GROUP_SIZE * GROUP_SIZE)
    {
        uint tap = i % MAX_TAPS;
        uint slot = i / MAX_TAPS;
        uint axis = slot / GROUP_SIZE;

        // Center of the output pixel in source texels, where whole numbers are texel centers
        float srcPos = ((float) (groupId[axis] * GROUP_SIZE + slot % GROUP_SIZE) + 0.5f) * scale[axis] - 0.5f;
        int firstTap = (int) ceil(srcPos - RADIUS * kernelScale[axis]);

        g_Weight[i] = Kernel(((float) (firstTap + (int) tap) - srcPos) / kernelScale[axis]);

        if (tap == 0)
            g_FirstTap[slot] = firstTap;
    }

    GroupMemoryBarrierWithGroupSync();

    // Step 2: filter along X all source rows needed by the group. Past the borders the edge texels are repeated
    int firstRow = g_FirstTap[AXIS_Y * GROUP_SIZE];
    int lastRow = g_FirstTap[AXIS_Y * GROUP_SIZE + GROUP_SIZE - 1] + (int) tapCount.y - 1;
    uint rowCount = min((uint) (lastRow - firstRow + 1), MAX_ROWS);

    for (i = threadIndex; i < rowCount * GROUP_SIZE; i += GROUP_SIZE * GROUP_SIZE)
    {
        uint column = i % GROUP_SIZE;
        int y = clamp(firstRow + (int) (i / GROUP_SIZE), 0, srcLast.y);

        float3 color = 0.0f;
        float3 mn = 1e30f;
        float3 mx = -1e30f;
        float weightSum = 0.0f;

        for (uint tap = 0; tap < tapCount.x; ++tap)
        {
            int x = clamp(g_FirstTap[AXIS_X * GROUP_SIZE + column] + (int) tap, 0, srcLast.x);
            float3 s = InputTexture.Load(int3(x, y, 0)).rgb;
            float w = g_Weight[(AXIS_X * GROUP_SIZE + column) * MAX_TAPS + tap];

            color += s * w;
            weightSum += w;
            mn = min(mn, s);
            mx = max(mx, s);
        }

        g_Color[i] = LimitRinging(color / weightSum, mn, mx);
    }

    GroupMemoryBarrierWithGroupSync();

    if (id.x >= (uint) _DstWidth || id.y >= (uint) _DstHeight)
        return;

    // Step 3: filter those rows along Y
    uint rowOffset = (uint) (g_FirstTap[AXIS_Y * GROUP_SIZE + threadId.y] - firstRow);

    float3 color = 0.0f;
    float3 mn = 1e30f;
    float3 mx = -1e30f;
    float weightSum = 0.0f;

    for (uint tap = 0; tap < tapCount.y; ++tap)
    {
        float3 s = g_Color[min(rowOffset + tap, MAX_ROWS - 1) * GROUP_SIZE + threadId.x];
        float w = g_Weight[(AXIS_Y * GROUP_SIZE + threadId.y) * MAX_TAPS + tap];

        color += s * w;
        weightSum += w;
        mn = min(mn, s);
        mx = max(mx, s);
    }

    OutputTexture[id.xy] = float4(LimitRinging(color / weightSum, mn, mx), 1.0f);
}
)";

// Used for Scaler::Bicubic, Catmull-Rom is one of the bicubic filters
inline static std::string downsampleCodeCatmull = R"(
// Catmull-Rom downscaler
//
// Every output pixel is a weighted average of the source texels around it. The kernel (the weight by distance)
// is stretched by the downscale ratio, so that all texels under an output pixel count. If some were left out,
// thin lines would break up and fine patterns would turn into moire.
//
// The image is filtered along X first, then along Y. Pixels of an 8x8 group need mostly the same weights and
// the same rows filtered along X, so the group calculates them once and shares them.
//
// A tap is one source texel read by the kernel along one axis.
#ifdef VK_MODE
cbuffer Params : register(b0, space0)
#else
cbuffer Params : register(b0)
#endif
{
    int _SrcWidth;
    int _SrcHeight;
    int _DstWidth;
    int _DstHeight;
};

#ifdef VK_MODE
[[vk::binding(1, 0)]]
#endif
Texture2D<float4> InputTexture : register(t0);

#ifdef VK_MODE
[[vk::binding(2, 0)]]
#endif
RWTexture2D<float4> OutputTexture : register(u0);

#ifdef VK_MODE
[[vk::binding(3, 0)]]
#endif
SamplerState LinearClampSampler : register(s0);

#define GROUP_SIZE 8

// The kernel ends at this distance from its center, before stretching
#define RADIUS 2.0f

// Highest ratio the kernel is stretched for, same as the limit of the OutputScaling Multiplier setting
#define MAX_SCALE 3.0f

// Array sizes. Taps need at least 2 * RADIUS * MAX_SCALE, rows (GROUP_SIZE - 1) * MAX_SCALE + MAX_TAPS
#define MAX_TAPS 14
#define MAX_ROWS 40

#define AXIS_X 0
#define AXIS_Y 1

// For the 8 columns (AXIS_X) and then the 8 rows (AXIS_Y) of the group: the texel index of the first tap and
// the weights of all taps
groupshared int g_FirstTap[2 * GROUP_SIZE];
groupshared float g_Weight[2 * GROUP_SIZE * MAX_TAPS];

// Source rows already filtered along X, one color for each column of the group
groupshared float3 g_Color[MAX_ROWS * GROUP_SIZE];

// Catmull-Rom spline, also known as the Keys bicubic with A = -0.5
static float Kernel(float x)
{
    x = abs(x);

    if (x < 1.0f)
        return (1.5f * x - 2.5f) * x * x + 1.0f;

    if (x < 2.0f)
        return ((-0.5f * x + 2.5f) * x - 4.0f) * x + 2.0f;

    return 0.0f;
}

[numthreads(GROUP_SIZE, GROUP_SIZE, 1)]
void CSMain(uint3 id : SV_DispatchThreadID, uint3 groupId : SV_GroupID, uint3 threadId : SV_GroupThreadID,
            uint threadIndex : SV_GroupIndex)
{
    float2 scale = float2((float) _SrcWidth / (float) _DstWidth, (float) _SrcHeight / (float) _DstHeight);
    float2 kernelScale = clamp(scale, 1.0f, MAX_SCALE);
    uint2 tapCount = min((uint2) ceil(2.0f * RADIUS * kernelScale), MAX_TAPS);
    int2 srcLast = int2(_SrcWidth, _SrcHeight) - 1;
    uint i;

    // The work of each step is split between the 64 threads of the group, every thread takes each 64th item

    // Step 1: weights. The array has room for the highest ratio, unused taps are outside of the kernel and get 0
    for (i = threadIndex; i < 2 * GROUP_SIZE * MAX_TAPS; i += GROUP_SIZE * GROUP_SIZE)
    {
        uint tap = i % MAX_TAPS;
        uint slot = i / MAX_TAPS;
        uint axis = slot / GROUP_SIZE;

        // Center of the output pixel in source texels, where whole numbers are texel centers
        float srcPos = ((float) (groupId[axis] * GROUP_SIZE + slot % GROUP_SIZE) + 0.5f) * scale[axis] - 0.5f;
        int firstTap = (int) ceil(srcPos - RADIUS * kernelScale[axis]);

        g_Weight[i] = Kernel(((float) (firstTap + (int) tap) - srcPos) / kernelScale[axis]);

        if (tap == 0)
            g_FirstTap[slot] = firstTap;
    }

    GroupMemoryBarrierWithGroupSync();

    // Step 2: filter along X all source rows needed by the group. Past the borders the edge texels are repeated
    int firstRow = g_FirstTap[AXIS_Y * GROUP_SIZE];
    int lastRow = g_FirstTap[AXIS_Y * GROUP_SIZE + GROUP_SIZE - 1] + (int) tapCount.y - 1;
    uint rowCount = min((uint) (lastRow - firstRow + 1), MAX_ROWS);

    for (i = threadIndex; i < rowCount * GROUP_SIZE; i += GROUP_SIZE * GROUP_SIZE)
    {
        uint column = i % GROUP_SIZE;
        int y = clamp(firstRow + (int) (i / GROUP_SIZE), 0, srcLast.y);

        float3 color = 0.0f;
        float3 mn = 1e30f;
        float3 mx = -1e30f;
        float weightSum = 0.0f;

        for (uint tap = 0; tap < tapCount.x; ++tap)
        {
            int x = clamp(g_FirstTap[AXIS_X * GROUP_SIZE + column] + (int) tap, 0, srcLast.x);
            float3 s = InputTexture.Load(int3(x, y, 0)).rgb;
            float w = g_Weight[(AXIS_X * GROUP_SIZE + column) * MAX_TAPS + tap];

            color += s * w;
            weightSum += w;
            mn = min(mn, s);
            mx = max(mx, s);
        }

        // The kernel has negative weights, next to bright HDR pixels they can push the result below zero.
        // Keeping it between the darkest and the brightest tap prevents dark halos there.
        g_Color[i] = clamp(color / weightSum, mn, mx);
    }

    GroupMemoryBarrierWithGroupSync();

    if (id.x >= (uint) _DstWidth || id.y >= (uint) _DstHeight)
        return;

    // Step 3: filter those rows along Y
    uint rowOffset = (uint) (g_FirstTap[AXIS_Y * GROUP_SIZE + threadId.y] - firstRow);

    float3 color = 0.0f;
    float3 mn = 1e30f;
    float3 mx = -1e30f;
    float weightSum = 0.0f;

    for (uint tap = 0; tap < tapCount.y; ++tap)
    {
        float3 s = g_Color[min(rowOffset + tap, MAX_ROWS - 1) * GROUP_SIZE + threadId.x];
        float w = g_Weight[(AXIS_Y * GROUP_SIZE + threadId.y) * MAX_TAPS + tap];

        color += s * w;
        weightSum += w;
        mn = min(mn, s);
        mx = max(mx, s);
    }

    OutputTexture[id.xy] = float4(clamp(color / weightSum, mn, mx), 1.0f);
}
)";

// Magic kernel
inline static std::string downsampleCodeMAGIC = R"(
// MAGIC downscaler
//
// Every output pixel is a weighted average of the source texels around it. The kernel (the weight by distance)
// is stretched by the downscale ratio, so that all texels under an output pixel count. If some were left out,
// thin lines would break up and fine patterns would turn into moire.
//
// The image is filtered along X first, then along Y. Pixels of an 8x8 group need mostly the same weights and
// the same rows filtered along X, so the group calculates them once and shares them.
//
// A tap is one source texel read by the kernel along one axis.
#ifdef VK_MODE
cbuffer Params : register(b0, space0)
#else
cbuffer Params : register(b0)
#endif
{
    int _SrcWidth;
    int _SrcHeight;
    int _DstWidth;
    int _DstHeight;
};

#ifdef VK_MODE
[[vk::binding(1, 0)]]
#endif
Texture2D<float4> InputTexture : register(t0);

#ifdef VK_MODE
[[vk::binding(2, 0)]]
#endif
RWTexture2D<float4> OutputTexture : register(u0);

#ifdef VK_MODE
[[vk::binding(3, 0)]]
#endif
SamplerState LinearClampSampler : register(s0);

#define GROUP_SIZE 8

// The kernel ends at this distance from its center, before stretching
#define RADIUS 1.5f

// Highest ratio the kernel is stretched for, same as the limit of the OutputScaling Multiplier setting
#define MAX_SCALE 3.0f

// Array sizes. Taps need at least 2 * RADIUS * MAX_SCALE, rows (GROUP_SIZE - 1) * MAX_SCALE + MAX_TAPS
#define MAX_TAPS 11
#define MAX_ROWS 40

#define AXIS_X 0
#define AXIS_Y 1

// For the 8 columns (AXIS_X) and then the 8 rows (AXIS_Y) of the group: the texel index of the first tap and
// the weights of all taps
groupshared int g_FirstTap[2 * GROUP_SIZE];
groupshared float g_Weight[2 * GROUP_SIZE * MAX_TAPS];

// Source rows already filtered along X, one color for each column of the group
groupshared float3 g_Color[MAX_ROWS * GROUP_SIZE];

// Quadratic B-spline. It has no negative weights, so edges get no halos and the result needs no clamping
static float Kernel(float x)
{
    x = abs(x);

    if (x < 0.5f)
        return 0.75f - x * x;

    if (x < RADIUS)
        return 0.5f * (x - RADIUS) * (x - RADIUS);

    return 0.0f;
}

[numthreads(GROUP_SIZE, GROUP_SIZE, 1)]
void CSMain(uint3 id : SV_DispatchThreadID, uint3 groupId : SV_GroupID, uint3 threadId : SV_GroupThreadID,
            uint threadIndex : SV_GroupIndex)
{
    float2 scale = float2((float) _SrcWidth / (float) _DstWidth, (float) _SrcHeight / (float) _DstHeight);
    float2 kernelScale = clamp(scale, 1.0f, MAX_SCALE);
    uint2 tapCount = min((uint2) ceil(2.0f * RADIUS * kernelScale), MAX_TAPS);
    int2 srcLast = int2(_SrcWidth, _SrcHeight) - 1;
    uint i;

    // The work of each step is split between the 64 threads of the group, every thread takes each 64th item

    // Step 1: weights. The array has room for the highest ratio, unused taps are outside of the kernel and get 0
    for (i = threadIndex; i < 2 * GROUP_SIZE * MAX_TAPS; i += GROUP_SIZE * GROUP_SIZE)
    {
        uint tap = i % MAX_TAPS;
        uint slot = i / MAX_TAPS;
        uint axis = slot / GROUP_SIZE;

        // Center of the output pixel in source texels, where whole numbers are texel centers
        float srcPos = ((float) (groupId[axis] * GROUP_SIZE + slot % GROUP_SIZE) + 0.5f) * scale[axis] - 0.5f;
        int firstTap = (int) ceil(srcPos - RADIUS * kernelScale[axis]);

        g_Weight[i] = Kernel(((float) (firstTap + (int) tap) - srcPos) / kernelScale[axis]);

        if (tap == 0)
            g_FirstTap[slot] = firstTap;
    }

    GroupMemoryBarrierWithGroupSync();

    // Step 2: filter along X all source rows needed by the group. Past the borders the edge texels are repeated
    int firstRow = g_FirstTap[AXIS_Y * GROUP_SIZE];
    int lastRow = g_FirstTap[AXIS_Y * GROUP_SIZE + GROUP_SIZE - 1] + (int) tapCount.y - 1;
    uint rowCount = min((uint) (lastRow - firstRow + 1), MAX_ROWS);

    for (i = threadIndex; i < rowCount * GROUP_SIZE; i += GROUP_SIZE * GROUP_SIZE)
    {
        uint column = i % GROUP_SIZE;
        int y = clamp(firstRow + (int) (i / GROUP_SIZE), 0, srcLast.y);

        float3 color = 0.0f;
        float weightSum = 0.0f;

        for (uint tap = 0; tap < tapCount.x; ++tap)
        {
            int x = clamp(g_FirstTap[AXIS_X * GROUP_SIZE + column] + (int) tap, 0, srcLast.x);
            float3 s = InputTexture.Load(int3(x, y, 0)).rgb;
            float w = g_Weight[(AXIS_X * GROUP_SIZE + column) * MAX_TAPS + tap];

            color += s * w;
            weightSum += w;
        }

        g_Color[i] = color / weightSum;
    }

    GroupMemoryBarrierWithGroupSync();

    if (id.x >= (uint) _DstWidth || id.y >= (uint) _DstHeight)
        return;

    // Step 3: filter those rows along Y
    uint rowOffset = (uint) (g_FirstTap[AXIS_Y * GROUP_SIZE + threadId.y] - firstRow);

    float3 color = 0.0f;
    float weightSum = 0.0f;

    for (uint tap = 0; tap < tapCount.y; ++tap)
    {
        float3 s = g_Color[min(rowOffset + tap, MAX_ROWS - 1) * GROUP_SIZE + threadId.x];
        float w = g_Weight[(AXIS_Y * GROUP_SIZE + threadId.y) * MAX_TAPS + tap];

        color += s * w;
        weightSum += w;
    }

    OutputTexture[id.xy] = float4(color / weightSum, 1.0f);
}
)";

inline static std::string upsampleCode = R"(
//
// Copyright (c) Microsoft. All rights reserved.
// This code is licensed under the MIT License (MIT).
// THIS CODE IS PROVIDED *AS IS* WITHOUT WARRANTY OF
// ANY KIND, EITHER EXPRESS OR IMPLIED, INCLUDING ANY
// IMPLIED WARRANTIES OF FITNESS FOR A PARTICULAR
// PURPOSE, MERCHANTABILITY, OR NON-INFRINGEMENT.
//
// Developed by Minigraph
//
// Author(s):  James Stanard
//

#ifdef VK_MODE
[[vk::binding(1, 0)]]
#endif
Texture2D<float3> Source : register(t0);

#ifdef VK_MODE
[[vk::binding(2, 0)]]
#endif
RWTexture2D<float3> Dest : register(u0);

#ifdef VK_MODE
cbuffer Params : register(b0, space0)
#else
cbuffer Params : register(b0)
#endif
{
    int _SrcWidth;
    int _SrcHeight;
    int _DstWidth;
    int _DstHeight;
};

#define TILE_DIM_X 16
#define TILE_DIM_Y 16

#define GROUP_COUNT (TILE_DIM_X * TILE_DIM_Y)

#define SAMPLES_X (TILE_DIM_X + 3)
#define SAMPLES_Y (TILE_DIM_Y + 3)

#define TOTAL_SAMPLES (SAMPLES_X * SAMPLES_Y)

// De-interleaved to avoid LDS bank conflicts
groupshared float g_R[TOTAL_SAMPLES];
groupshared float g_G[TOTAL_SAMPLES];
groupshared float g_B[TOTAL_SAMPLES];

float W1(float x, float A)
{
    return x * x * ((A + 2) * x - (A + 3)) + 1.0;
}

float W2(float x, float A)
{
    return A * (x * (x * (x - 5) + 8) - 4);
}

float4 ComputeWeights(float d1, float A)
{
    return float4(W2(1.0 + d1, A), W1(d1, A), W1(1.0 - d1, A), W2(2.0 - d1, A));
}

float4 GetBicubicFilterWeights(float offset, float A)
{
	//return ComputeWeights(offset, A);

	// Precompute weights for 16 discrete offsets
    static const float4 FilterWeights[16] =
    {
        ComputeWeights(0.5 / 16.0, -0.5),
		ComputeWeights(1.5 / 16.0, -0.5),
		ComputeWeights(2.5 / 16.0, -0.5),
		ComputeWeights(3.5 / 16.0, -0.5),
		ComputeWeights(4.5 / 16.0, -0.5),
		ComputeWeights(5.5 / 16.0, -0.5),
		ComputeWeights(6.5 / 16.0, -0.5),
		ComputeWeights(7.5 / 16.0, -0.5),
		ComputeWeights(8.5 / 16.0, -0.5),
		ComputeWeights(9.5 / 16.0, -0.5),
		ComputeWeights(10.5 / 16.0, -0.5),
		ComputeWeights(11.5 / 16.0, -0.5),
		ComputeWeights(12.5 / 16.0, -0.5),
		ComputeWeights(13.5 / 16.0, -0.5),
		ComputeWeights(14.5 / 16.0, -0.5),
		ComputeWeights(15.5 / 16.0, -0.5)
    };

    return FilterWeights[(uint) (offset * 16.0)];
}

// Store pixel to LDS (local data store)
void StoreLDS(uint LdsIdx, float3 rgb)
{
    g_R[LdsIdx] = rgb.r;
    g_G[LdsIdx] = rgb.g;
    g_B[LdsIdx] = rgb.b;
}

// Load four pixel samples from LDS.  Stride determines horizontal or vertical groups.
float3x4 LoadSamples(uint idx, uint Stride)
{
    uint i0 = idx, i1 = idx + Stride, i2 = idx + 2 * Stride, i3 = idx + 3 * Stride;
    return float3x4(
		g_R[i0], g_R[i1], g_R[i2], g_R[i3],
		g_G[i0], g_G[i1], g_G[i2], g_G[i3],
		g_B[i0], g_B[i1], g_B[i2], g_B[i3]);
}

[numthreads(TILE_DIM_X, TILE_DIM_Y, 1)]
void CSMain(uint3 DTid : SV_DispatchThreadID, uint3 GTid : SV_GroupThreadID, uint3 Gid : SV_GroupID, uint GI : SV_GroupIndex)
{
    float scaleX = (float) _SrcWidth / (float) _DstWidth;
    float scaleY = (float) _SrcHeight / (float) _DstHeight;
    const float2 kRcpScale = float2(scaleX, scaleY);
    const float kA = 0.3f;
	
	// Number of samples needed from the source buffer to generate the output tile dimensions.
    const uint2 SampleSpace = ceil(float2(TILE_DIM_X, TILE_DIM_Y) * kRcpScale + 3.0);
	
	// Pre-Load source pixels. The kernel reaches past the borders, where loads return 0 and would darken the
	// edges, so the edge pixels are repeated there.
    int2 UpperLeft = floor((Gid.xy * uint2(TILE_DIM_X, TILE_DIM_Y) + 0.5) * kRcpScale - 1.5);

    for (uint i = GI; i < TOTAL_SAMPLES; i += GROUP_COUNT)
        StoreLDS(i, Source[clamp(UpperLeft + int2(i % SAMPLES_X, i / SAMPLES_Y), int2(0, 0), int2(_SrcWidth, _SrcHeight) - 1)]);

    GroupMemoryBarrierWithGroupSync();

	// The coordinate of the top-left sample from the 4x4 kernel (offset by -0.5
	// so that whole numbers land on a pixel center.)  This is in source texture space.
    float2 TopLeftSample = (DTid.xy + 0.5) * kRcpScale - 1.5;

	// Position of samples relative to pixels used to evaluate the Sinc function.
    float2 Phase = frac(TopLeftSample);

	// LDS tile coordinate for the top-left sample (for this thread)
    uint2 TileST = int2(floor(TopLeftSample)) - UpperLeft;

	// Convolution weights, one per sample (in each dimension)
    float4 xWeights = GetBicubicFilterWeights(Phase.x, kA);
    float4 yWeights = GetBicubicFilterWeights(Phase.y, kA);

	// Horizontally convolve the first N rows
    uint ReadIdx = TileST.x + GTid.y * SAMPLES_X;

    uint WriteIdx = GTid.x + GTid.y * SAMPLES_X;
    StoreLDS(WriteIdx, mul(LoadSamples(ReadIdx, 1), xWeights));

	// If the source tile plus border is larger than the destination tile, we
	// have to convolve a few more rows.
    if (GI + GROUP_COUNT < SampleSpace.y * TILE_DIM_X)
    {
        ReadIdx += TILE_DIM_Y * SAMPLES_X;
        WriteIdx += TILE_DIM_Y * SAMPLES_X;
        StoreLDS(WriteIdx, mul(LoadSamples(ReadIdx, 1), xWeights));
    }

    GroupMemoryBarrierWithGroupSync();

	// Convolve vertically N columns
    ReadIdx = GTid.x + TileST.y * SAMPLES_X;
    float3 Result = mul(LoadSamples(ReadIdx, SAMPLES_X), yWeights);

	// Transform to display settings
	// Result = RemoveDisplayProfile(Result, LDR_COLOR_FORMAT);
	// Dest[DTid.xy] = ApplyDisplayProfile(Result, DISPLAY_PLANE_FORMAT);
    Dest[DTid.xy] = Result;
}
)";
