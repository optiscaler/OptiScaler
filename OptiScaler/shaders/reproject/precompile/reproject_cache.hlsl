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

Texture2D<float3> Hudless : register(t0);
Texture2D<float> Depth : register(t2);
Texture2D<float> DepthMask : register(t4);
TextureCube<float3> PrevCacheColor : register(t6);
TextureCube<float2> PrevCacheGeo : register(t7);

// Direction cache, a world space cubemap centered on the camera of the newest rendered frame
// Color and distance are premultiplied by the confidence stored in Geo.y,
// so bilinear filtering ignores texels that were never written
// Vulkan needs all the components of the format written, the alpha is 1
#ifdef VK_MODE
[[vk::image_format("rgba16f")]]
RWTexture2DArray<float4> CacheColorOut : register(u4);
#else
RWTexture2DArray<float3> CacheColorOut : register(u4);
#endif
#ifdef VK_MODE
[[vk::image_format("rg16f")]]
#endif
RWTexture2DArray<float2> CacheGeoOut : register(u5);

SamplerState BilinearClampSampler : register(s1);

// Same as reproject.hlsl
bool IsDepthCutout(float2 uv)
{
    int2 maskPixel = clamp(int2(uv * float2(DepthWidth, DepthHeight)), 0, int2(DepthWidth - 1, DepthHeight - 1));
    return DepthMask.Load(int3(maskPixel, 0)) > 0.5f;
}

// Raw depth of the texel at uv, moved by offset texels
float LoadDepth(float2 uv, int2 offset)
{
    int2 texel = int2(uv * float2(DepthWidth, DepthHeight)) + offset;
    return Depth.Load(int3(clamp(texel, int2(0, 0), int2(DepthWidth - 1, DepthHeight - 1)), 0));
}

// Same as reproject.hlsl, the sky at a large finite distance: the reprojection compares its depths with the cache's
float ViewZFromDepth(float d)
{
    float z;

    if (InvertedDepth)
        z = CameraFar <= 0.0f ? CameraNear / d : CameraNear * CameraFar / (CameraNear + d * (CameraFar - CameraNear));
    else if (CameraFar <= 0.0f)
        z = CameraNear / (1.0f - d);
    else
        z = CameraNear * CameraFar / (CameraFar - d * (CameraFar - CameraNear));

    const float sky = CameraNear * 1000000.0f;
    return (z > 0.0f && z < sky) ? z : sky;
}

float LinearViewZ(float2 uv) { return ViewZFromDepth(LoadDepth(uv, int2(0, 0))); }

// Something clearly nearer within 2 depth texels of uv: antialiasing and an upscaler spread the color of its
// silhouette over the background there
bool NearSilhouette(float2 uv)
{
    float own = LoadDepth(uv, int2(0, 0));
    float nearest = own;

    [unroll]
    for (int y = -2; y <= 2; y += 2)
    {
        [unroll]
        for (int x = -2; x <= 2; x += 2)
        {
            float d = LoadDepth(uv, int2(x, y));

            // What the depth cutout takes out stays out of the cache with its own, expanded mask
            if ((InvertedDepth ? d : 1.0f - d) <= DepthCutoff)
                nearest = InvertedDepth ? max(nearest, d) : min(nearest, d);
        }
    }

    return ViewZFromDepth(nearest) < ViewZFromDepth(own) * 0.9f;
}

// D3D cube face layout
float3 CubeTexelDir(uint3 id)
{
    float2 st = (float2(id.xy) + 0.5f) * InvCacheSize * 2.0f - 1.0f;
    float u = st.x;
    float v = st.y;

    float3 dir;
    if (id.z == 0)
        dir = float3(1.0f, -v, -u);
    else if (id.z == 1)
        dir = float3(-1.0f, -v, u);
    else if (id.z == 2)
        dir = float3(u, 1.0f, v);
    else if (id.z == 3)
        dir = float3(u, -1.0f, -v);
    else if (id.z == 4)
        dir = float3(u, -v, 1.0f);
    else
        dir = float3(-u, -v, -1.0f);

    return normalize(dir);
}

bool SamplePrev(float3 dir, out float3 color, out float dist, out float weight)
{
    float2 geo = PrevCacheGeo.SampleLevel(BilinearClampSampler, dir, 0.0f);
    weight = geo.y;

    if (weight < 0.01f)
    {
        color = 0.0f;
        dist = 0.0f;
        return false;
    }

    color = PrevCacheColor.SampleLevel(BilinearClampSampler, dir, 0.0f) / weight;
    dist = geo.x / weight;
    return true;
}

void WriteCache(uint3 id, float3 color, float dist, float weight)
{
    // Also catches NaN and inf from the depth linearization
    dist = (dist >= 0.0f && dist < CacheMaxDistance) ? dist : CacheMaxDistance;

#ifdef VK_MODE
    CacheColorOut[id] = float4(color * weight, 1.0f);
#else
    CacheColorOut[id] = color * weight;
#endif
    CacheGeoOut[id] = float2(dist * weight, weight);
}

// Runs once per rendered frame, before the reprojection
// Texels visible in the new frame get its color, the rest is carried over from the previous cache
// and moved to the new camera position using the stored distance.
// The cache is what fills the holes behind things that move across the view (a third person character), so what it
// has behind them is kept while it lasts: a visible surface clearly nearer than the cached one doesn't replace it,
// nor does the background right at a silhouette, whose color has the foreground in it
[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= CacheSize || id.y >= CacheSize)
        return;

    float3 dir = CubeTexelDir(id);

    // Camera basis is orthonormal so this is the inverse of the view to world used by the reprojection
    float3 view = float3(dot(dir, CameraRight.xyz), dot(dir, CameraUp.xyz), dot(dir, CameraForward.xyz));

    if (view.z > 0.0001f)
    {
        float2 ndc = (view.xy / view.z) * float2(InvTanHalfFovX, InvTanHalfFovY);
        float2 uv = ndc * float2(0.5f, -0.5f) + 0.5f;

        // Hands and guns stay out of the cache, the area under them is what we need it for
        // Nor do the outermost pixels of the frame, see FrameBorderPx of reproject.hlsl
        const float2 border = 2.0f * float2(InvScreenWidth, InvScreenHeight);

        if (all(uv > border) && all(uv < 1.0f - border) && !IsDepthCutout(uv))
        {
            const float frameZ = LinearViewZ(uv);
            float frameDist = frameZ / view.z;

            // What moves across the view is the character at the orbit pivot. Anything further away that gets in front
            // of the cached surface is the world itself, seen from a camera that moved, and replaces it
            const bool moves = PivotView.w <= 0.0f || PivotView.z <= 0.0f || frameZ < 2.0f * PivotView.z;

            // Kept until its confidence is about what the reprojection stops trusting
            float2 kept = PrevCacheGeo.SampleLevel(BilinearClampSampler, dir, 0.0f);
            bool keep = false;

            [branch]
            if (CacheReset == 0 && kept.y - CacheDecay > 0.3f)
            {
                float keptDist = kept.x / kept.y;
                keep = moves && frameDist < 0.7f * keptDist;

                [branch]
                if (!keep && keptDist > 0.7f * frameDist)
                    keep = NearSilhouette(uv);
            }

            if (!keep)
            {
                float3 color = Hudless.SampleLevel(BilinearClampSampler, uv, 0.0f);
                WriteCache(id, color, frameDist, 1.0f);
                return;
            }
        }
    }

    if (CacheReset)
    {
        WriteCache(id, 0.0f, 0.0f, 0.0f);
        return;
    }

    float3 color;
    float dist;
    float weight;

    if (!SamplePrev(dir, color, dist, weight))
    {
        WriteCache(id, 0.0f, 0.0f, 0.0f);
        return;
    }

    // Find the surface along dir from the new camera position
    // Start with the distance stored in the same direction, then refine it against the old cache
    float t = dist;
    float3 prevDir = dir;

    [unroll]
    for (int i = 0; i < 3; ++i)
    {
        prevDir = normalize(dir * t + CameraDelta.xyz);

        if (!SamplePrev(prevDir, color, dist, weight))
        {
            WriteCache(id, 0.0f, 0.0f, 0.0f);
            return;
        }

        float3 surface = prevDir * dist - CameraDelta.xyz;
        t = max(dot(surface, dir), CameraNear);
    }

    // Real parallax is tiny between two frames, a big jump means the distance doesn't match the camera units
    // Dropping the texel is better than smearing it somewhere it doesn't belong
    if (dot(prevDir, dir) < 0.996f) // ~5 degrees
    {
        WriteCache(id, 0.0f, 0.0f, 0.0f);
        return;
    }

    WriteCache(id, color, t, saturate(weight - CacheDecay));
}
