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

#ifdef VK_MODE
[[vk::image_format("r8")]]
#endif
RWTexture2D<float> DepthMaskTempOut : register(u1);
#ifdef VK_MODE
[[vk::image_format("r8")]]
#endif
RWTexture2D<float> DepthMaskOut : register(u2);

// Depth mask prepass, horizontal part
// Thresholds depth and expands the cutout by CutoffExpandPx along X
// With CutoffExpandPx == 0 the vertical pass is skipped and the result goes straight to the final mask
[numthreads(16, 16, 1)]
void CSMain(uint3 dispatchThreadID : SV_DispatchThreadID)
{
    int2 pixelCoord = int2(dispatchThreadID.xy);

    if (pixelCoord.x >= int(DepthWidth) || pixelCoord.y >= int(DepthHeight))
        return;

    int radius = int(CutoffExpandPx);
    int maxX = int(DepthWidth) - 1;

    // Cutout if any depth in the window crosses the cutoff, so only min/max is needed
    float minDepth = 1.0f;
    float maxDepth = 0.0f;

    for (int x = -radius; x <= radius; ++x)
    {
        int sampleX = clamp(pixelCoord.x + x, 0, maxX);
        float d = Depth.Load(int3(sampleX, pixelCoord.y, 0));
        minDepth = min(minDepth, d);
        maxDepth = max(maxDepth, d);
    }

    // DepthCutoff is an inverted depth, everything nearer than about CameraNear / DepthCutoff is cut out
    // A standard depth buffer with the same planes stores 1 - the inverted depth, so the threshold is the same distance
    bool isCutout = InvertedDepth ? (maxDepth > DepthCutoff) : (1.0f - minDepth > DepthCutoff);
    float mask = isCutout ? 1.0f : 0.0f;

    if (radius == 0)
        DepthMaskOut[pixelCoord] = mask;
    else
        DepthMaskTempOut[pixelCoord] = mask;
}
