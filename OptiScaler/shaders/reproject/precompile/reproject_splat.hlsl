cbuffer Params : register(b0)
{
    uint ScreenWidth;
    uint ScreenHeight;
    float InvScreenWidth;
    float InvScreenHeight;

    uint DepthWidth;
    uint DepthHeight;
    float BlendTime; // LatchSource 2: how far the generated frame is from the previous rendered frame, 0..1
    uint BlendPrev;  // LatchSource 2: first Latched row of the previous rendered frame's transform, 0 = none

    float UiDiffThreshold;
    float DepthCutoff;
    float DitherWidthPx;
    uint CutoffExpandPx;

    uint EdgeMode;
    uint ShowStaticElements;
    uint InvertedDepth;
    uint FakeFrame; // 1 = fake frame on its own, 2 = generated frame that comes with its rendered frame, in FakePresent

    float TanHalfFovX;
    float TanHalfFovY;
    float InvTanHalfFovX;
    float InvTanHalfFovY;

    // Rendered camera, with the flips found by the motion vector statistics applied
    float4 CameraRight;
    float4 CameraUp;
    float4 CameraForward;
    float4 Calibration; // yawFromX, yawFromY, pitchFromX, pitchFromY

    float PixelAngle;
    float YawSign;
    float PitchSign;
    uint LateLatch;

    int2 MouseDelta;
    int2 SimStartMouse;

    float4 CameraDelta; // xyz = camera position - cache origin, zero when parallax correction is off

    float CameraNear;
    float CameraFar; // 0 = infinite
    uint CacheSize;
    float InvCacheSize;

    uint CacheEnabled;
    uint CacheReset;
    float CacheDecay;
    float CacheMaxDistance;

    // Motion vector statistics, see reproject_stats.hlsl
    float4 PrevViewX; // rows of the rotation from the current view to the view of the previous rendered frame
    float4 PrevViewY;
    float4 PrevViewZ;
    float4 PrevViewMove; // xyz = camera movement since the previous rendered frame in its view space, world units
                         // w = world units -> depth units (1 / parallax scale), 0 when not known

    float2 MvToUv; // motion vector -> uv offset to the previous frame
    uint MvWidth;
    uint MvHeight;

    uint InfillRow;         // LatchSource 2: first Latched row of the rotation to the rendered frame, 0 = none
    uint LatchSource;       // 0 = mouse, 1 = newest game camera, 2 = blend, see reproject_latch.hlsl
    uint CameraTranslation; // 0 = none, 1 = full, 2 = only the movement the rotation around the orbit pivot causes
    uint DepthWarp;         // 1 = forward splat of the depth and gather with infill, 0 = rotation only homography

    float4 CameraPosition; // xyz = rendered camera position, world units
                           // w = world units -> depth units (1 / parallax scale), 0 when not known
    float4 OrbitOffset;    // xyz = camera position relative to the orbit pivot in (right, up, forward)
                           // w = xyz units -> depth units, 0 when not known

    float LiveRightSign; // the cameras in LiveInput are raw, these turn them around like the rendered one
    float LiveUpSign;
    float LivePositionSign;
    uint RenderedCameraSeq; // CameraLatch sequence number of the rendered camera

    float MaxCameraMove; // world units, a newer camera further away than this is ignored, 0 = no limit
    uint TargetCameraSeq; // the camera after the rendered one, 0 = it was not there when the frame was presented
    uint BlendCur; // LatchSource 2: first Latched row of the rendered frame's transform
    uint EdgeBlend; // how the sources of the image meet: 0 = hard, 1 = dithering, 2 = noise, 3 = crossfade

    float4 PivotView; // pivot the 3rd person detection checks, current view space, depth units, w = 1 when there is one
};

Texture2D<float> Depth : register(t2);
Texture2D<float> DepthMask : register(t4);

// Transform built by the latch pass, see reproject_latch.hlsl
RWStructuredBuffer<float4> Latched : register(u3);

// Nearest surface that lands in each depth texel of the new view, asuint(CameraNear / view z) so that nearer is larger
// 0 = nothing landed there, cleared by reproject_clear.hlsl
#ifdef VK_MODE
[[vk::image_format("r32ui")]]
#endif
RWTexture2D<uint> WarpDepth : register(u7);

// A texel only gets a surface that covers a fair part of it, a surface that lands exactly on a texel
// shouldn't spread onto the neighbours
#define SPLAT_MIN_WEIGHT 0.05f

// Same as reproject.hlsl
float3 RayFromUV(float2 uv)
{
    float2 ndc = uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f);
    return float3(ndc * float2(TanHalfFovX, TanHalfFovY), 1.0f);
}

bool ProjectRay(float3 ray, out float2 uv)
{
    uv = 0.0f;

    if (ray.z <= 0.00001f)
        return false;

    float2 ndc = (ray.xy / ray.z) * float2(InvTanHalfFovX, InvTanHalfFovY);
    uv = ndc * float2(0.5f, -0.5f) + 0.5f;
    return true;
}

float LinearViewZ(float d)
{
    float z;

    if (InvertedDepth)
        z = CameraFar <= 0.0f ? CameraNear / d : CameraNear * CameraFar / (CameraNear + d * (CameraFar - CameraNear));
    else if (CameraFar <= 0.0f)
        z = CameraNear / (1.0f - d);
    else
        z = CameraNear * CameraFar / (CameraFar - d * (CameraFar - CameraNear));

    // Sky at infinity, still has to move with the rotation
    const float sky = CameraNear * 1000000.0f;
    return (z > 0.0f && z < sky) ? z : sky;
}

// Forward splat, runs over the depth of the rendered frame
// Every depth texel is moved to where the new camera sees it and keeps the nearest surface of the texels it lands on.
// It goes to the up to 4 texels its bilinear footprint covers, so a surface magnified up to 2x has no cracks
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= DepthWidth || id.y >= DepthHeight)
        return;

    // Hands and guns are shown as they are, like the UI
    if (DepthMask.Load(int3(id.xy, 0)) > 0.5f)
        return;

    const float2 depthSize = float2(DepthWidth, DepthHeight);
    float2 uv = (float2(id.xy) + 0.5f) / depthSize;

    float3 renderedPos = RayFromUV(uv) * LinearViewZ(Depth.Load(int3(id.xy, 0)));

    // newViewPos = Fwd * renderedViewPos + tf
    const float4 row0 = Latched[3];
    const float4 row1 = Latched[4];
    const float4 row2 = Latched[5];
    float3 newPos = float3(dot(row0.xyz, renderedPos), dot(row1.xyz, renderedPos), dot(row2.xyz, renderedPos)) +
                    float3(row0.w, row1.w, row2.w);

    float2 newUv;
    if (!ProjectRay(newPos, newUv))
        return;

    // Texel centers are at integers
    float2 g = newUv * depthSize - 0.5f;

    if (any(g <= -1.0f) || any(g >= depthSize))
        return;

    int2 base = int2(floor(g));
    float2 f = g - float2(base);

    uint key = asuint(clamp(CameraNear / newPos.z, 1e-30f, 1.0f));

    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        int2 offset = int2(i & 1, i >> 1);
        float weight = (offset.x != 0 ? f.x : 1.0f - f.x) * (offset.y != 0 ? f.y : 1.0f - f.y);
        int2 texel = base + offset;

        if (weight > SPLAT_MIN_WEIGHT && all(texel >= 0) && all(texel < int2(DepthWidth, DepthHeight)))
            InterlockedMax(WarpDepth[texel], key);
    }
}
