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
