cbuffer Params : register(b0)
{
    uint ScreenWidth;
    uint ScreenHeight;
    float InvScreenWidth;
    float InvScreenHeight;

    uint DepthWidth;
    uint DepthHeight;
    float2 _Pad0;

    float UiDiffThreshold;
    float DepthCutoff;
    float DitherWidthPx;
    uint CutoffExpandPx;

    uint EdgeMode;
    uint ShowStaticElements;
    uint InvertedDepth;
    uint FakeFrame; // need to provide fakePresent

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

    float _Pad2;
    uint LatchSource;       // 0 = mouse, 1 = newest game camera, see reproject_latch.hlsl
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
    float2 _Pad1;

    float4 PivotView; // pivot the 3rd person detection checks, current view space, depth units, w = 1 when there is one
};

Texture2D<float3> Hudless : register(t0);
Texture2D<float3> PresentCopy : register(t1);
Texture2D<float> Depth : register(t2);
Texture2D<float3> FakePresent : register(t3);
Texture2D<float> DepthMask : register(t4);

// Direction cache, see reproject_cache.hlsl
TextureCube<float3> CacheColor : register(t8);
TextureCube<float2> CacheGeo : register(t9);

// Vulkan needs all the components of the format written, the alpha is 1
#ifdef VK_MODE
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> Present : register(u0);
#else
RWTexture2D<float3> Present : register(u0);
#endif

// Transform built once per dispatch by the latch pass, see reproject_latch.hlsl
RWStructuredBuffer<float4> Latched : register(u3);

// Nearest surface the splat moved into each depth texel of the new view, see reproject_splat.hlsl
#ifdef VK_MODE
[[vk::image_format("r32ui")]]
#endif
RWTexture2D<uint> WarpDepth : register(u7);

SamplerState LinearClampSampler : register(s0);
SamplerState BilinearClampSampler : register(s1);

// Relative depth difference up to which the rendered frame counts as having the same surface
#define WARP_DEPTH_TOLERANCE 0.04f

// Results of WarpLookup
#define WARP_VALID 0   // the surface is in the rendered frame
#define WARP_HIDDEN 1  // something nearer covers it in the rendered frame, it was never rendered
#define WARP_OUTSIDE 2 // outside the rendered frame or behind the rendered camera

// Hole search along the parallax direction, single texels first, then growing strides
// The steps reach about 470 texels, the search goes up to a quarter of the depth width
#define HOLE_SEARCH_STEPS 24
#define HOLE_SEARCH_FINE_STEPS 8
#define HOLE_SEARCH_GROWTH 1.35f

static const float3 DebugPink = float3(1.0f, 0.4f, 0.6f);
static const float3 DebugGreen = float3(0.0f, 1.0f, 0.0f);
static const float3 DebugBlue = float3(0.0f, 0.3f, 1.0f);
static const float3 DebugYellow = float3(1.0f, 0.9f, 0.0f);  // cracks, filled with the surface behind them
static const float3 DebugMagenta = float3(1.0f, 0.0f, 1.0f); // disocclusions, filled by extending the background
static const float3 DebugRed = float3(1.0f, 0.0f, 0.0f);     // holes left unwarped, nothing found around them

// The latch pass result, column vector transforms
// renderedViewPos = back * newViewPos + tb, newViewPos = fwd * renderedViewPos + tf
struct WarpTransform
{
    float3x3 back;
    float3 tb;
    float3x3 fwd;
    float3 tf;
};

WarpTransform LoadWarp()
{
    WarpTransform warp;

    float4 rows[6];

    [unroll]
    for (int i = 0; i < 6; ++i)
        rows[i] = Latched[i];

    warp.back = float3x3(rows[0].xyz, rows[1].xyz, rows[2].xyz);
    warp.tb = float3(rows[0].w, rows[1].w, rows[2].w);
    warp.fwd = float3x3(rows[3].xyz, rows[4].xyz, rows[5].xyz);
    warp.tf = float3(rows[3].w, rows[4].w, rows[5].w);

    return warp;
}

float3 ToRendered(WarpTransform warp, float3 newViewPos) { return mul(warp.back, newViewPos) + warp.tb; }

float3 ToNew(WarpTransform warp, float3 renderedViewPos) { return mul(warp.fwd, renderedViewPos) + warp.tf; }

float Bayer4x4(uint2 p)
{
    static const float4x4 bayer =
    {
        0.0f / 16.0f, 8.0f / 16.0f, 2.0f / 16.0f, 10.0f / 16.0f,
       12.0f / 16.0f, 4.0f / 16.0f, 14.0f / 16.0f, 6.0f / 16.0f,
        3.0f / 16.0f, 11.0f / 16.0f, 1.0f / 16.0f, 9.0f / 16.0f,
       15.0f / 16.0f, 7.0f / 16.0f, 13.0f / 16.0f, 5.0f / 16.0f
    };

    return bayer[p.y & 3][p.x & 3];
}

float HashNoise(uint2 p)
{
    uint n = p.x * 374761393u + p.y * 668265263u;
    n = (n ^ (n >> 13u)) * 1274126177u;
    n ^= n >> 16u;

    return n * (1.0f / 4294967295.0f);
}

// Depth cutout mask is built by the reproject_mask_h/reproject_mask_v prepass (already expanded by CutoffExpandPx)
bool IsDepthCutout(float2 uv)
{
    int2 maskPixel = clamp(int2(uv * float2(DepthWidth, DepthHeight)), 0, int2(DepthWidth - 1, DepthHeight - 1));
    return DepthMask.Load(int3(maskPixel, 0)) > 0.5f;
}

float3 ViewToWorld(float3 view)
{
    return view.x * CameraRight.xyz + view.y * CameraUp.xyz + view.z * CameraForward.xyz;
}

// Returns how much the cache can be trusted in that direction, color is only valid when > 0
float SampleCache(float3 dir, out float3 color)
{
    color = 0.0f;

    if (CacheEnabled == 0)
        return 0.0f;

    float2 geo = CacheGeo.SampleLevel(BilinearClampSampler, dir, 0.0f);

    if (geo.y < 0.01f)
        return 0.0f;

    color = CacheColor.SampleLevel(BilinearClampSampler, dir, 0.0f) / geo.y;

    // Fades out old data and softens the border of the area the cache knows about
    return smoothstep(0.0f, 0.3f, geo.y);
}

// Distance to the surface the cache knows in that direction, false when it knows none
bool SampleCacheDistance(float3 dir, out float dist)
{
    float2 geo = CacheGeo.SampleLevel(BilinearClampSampler, dir, 0.0f);
    dist = geo.x / max(geo.y, 0.01f);
    return geo.y >= 0.01f;
}

float3 SourcePoint(float2 uv)
{
    float3 color;

    if (FakeFrame == 1)
        color = FakePresent.SampleLevel(LinearClampSampler, uv, 0.0f);
    else
        color = Hudless.SampleLevel(LinearClampSampler, uv, 0.0f);

    return color;
}

float3 SourceBilinear(float2 uv)
{
    float3 color;

    if (FakeFrame == 1)
        color = FakePresent.SampleLevel(BilinearClampSampler, uv, 0.0f);
    else
        color = Hudless.SampleLevel(BilinearClampSampler, uv, 0.0f);

    return color;
}

// Camera ray (un-normalized) through a screen uv
float3 RayFromUV(float2 uv)
{
    float2 ndc = uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f);
    return float3(ndc * float2(TanHalfFovX, TanHalfFovY), 1.0f);
}

// Perspective divide, false when the ray points behind the camera
bool ProjectRay(float3 ray, out float2 uv)
{
    uv = 0.0f;

    if (ray.z <= 0.00001f)
        return false;

    float2 ndc = (ray.xy / ray.z) * float2(InvTanHalfFovX, InvTanHalfFovY);
    uv = ndc * float2(0.5f, -0.5f) + 0.5f;
    return true;
}

bool InFrame(float2 uv) { return all(uv >= 0.0f) && all(uv <= 1.0f); }

// The outermost pixels of the rendered frame aren't shown anywhere else: effects that look at the pixels around
// (outlines, sharpening) often leave a line along the border, which is only seen once the border is moved into view
static const float FrameBorderPx = 2.0f;

float2 FrameBorder() { return FrameBorderPx * float2(InvScreenWidth, InvScreenHeight); }

bool InFrameColor(float2 uv) { return all(uv >= FrameBorder()) && all(uv <= 1.0f - FrameBorder()); }

// Same as reproject_splat.hlsl, view z in depth units with the sky at a large finite distance
float LinearViewZ(float d)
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

float LoadViewZ(int2 texel)
{
    texel = clamp(texel, int2(0, 0), int2(DepthWidth - 1, DepthHeight - 1));
    return LinearViewZ(Depth.Load(int3(texel, 0)));
}

// Source landed on the hands, take the nearest scene pixel past them along the reprojection
bool StepPastCutout(float2 src, float2 uv, out float3 color)
{
    color = 0.0f;

    const float2 screenSize = float2(ScreenWidth, ScreenHeight);
    const float2 away = normalize((src - uv) * screenSize + float2(0.001f, 0.0f)) / screenSize;
    const float stepPx = max(2.0f, ScreenHeight / 540.0f);

    [loop]
    for (int k = 1; k <= 48; ++k)
    {
        [unroll]
        for (int side = 0; side < 2; ++side)
        {
            float2 q = src + away * (side ? -k : k) * stepPx;

            if (all(q >= 0.0f) && all(q <= 1.0f) && !IsDepthCutout(q))
            {
                color = SourcePoint(q);
                return true;
            }
        }
    }

    return false;
}

// Outside the rendered frame, a blur of the pixels along the edge that widens with the distance past it
// Neighbouring rows get mixed so there are no streaks, hands are mostly left out so they don't smear into the edge
float3 SoftEdge(float2 src)
{
    const float2 px = float2(ScreenWidth, ScreenHeight);
    const float2 halfPx = (FrameBorderPx + 0.5f) / px;
    const float2 inside = clamp(src, halfPx, 1.0f - halfPx);

    float2 beyond = (src - inside) * px;
    float d = length(beyond);
    float2 inward = -beyond / max(d, 0.001f);
    float2 along = float2(-inward.y, inward.x);
    float spread = min(4.0f + 0.6f * d, 192.0f);

    float3 color = 0.0f;
    float total = 0.0f;

    [unroll]
    for (int i = -3; i <= 3; ++i)
    {
        [unroll]
        for (int j = 0; j < 3; ++j)
        {
            float2 q = inside + (along * (float(i) * spread / 3.0f) + inward * (float(j) * spread * 0.5f + 0.5f)) / px;
            q = clamp(q, halfPx, 1.0f - halfPx);

            float w = 1.0f / (1.0f + 0.25f * float(i * i) + float(j));
            w *= IsDepthCutout(q) ? 0.01f : 1.0f;

            color += SourceBilinear(q) * w;
            total += w;
        }
    }

    return color / total;
}

// How well the cache covers the strip past an edge of the rendered frame around beyond, along is one pixel along the edge
// The least covered spot counts and only solid coverage does, the border of what the cache knows is patchy
// and following it closely would make the dithering come and go in streaks along the edge
float CacheCoverage(float2 beyond, float2 along)
{
    float coverage = 1.0f;

    [unroll]
    for (int i = -2; i <= 2; ++i)
    {
        float3 ray = RayFromUV(beyond + along * (float(i) * 0.5f * DitherWidthPx));
        float3 dir = normalize(ray.x * CameraRight.xyz + ray.y * CameraUp.xyz + ray.z * CameraForward.xyz);

        float3 color;
        coverage = min(coverage, SampleCache(dir, color));
    }

    return smoothstep(0.5f, 1.0f, coverage);
}

// Fill for the parts of the screen the rendered frame doesn't cover, the direction cache goes over it where it can
float3 EdgeFill(float2 src, float3 hudless)
{
    if (EdgeMode == 0) // Debug
        return float3(0.0f, 1.0f, 0.0f);

    if (EdgeMode == 1) // Strech
        return SourcePoint(clamp(src, FrameBorder(), 1.0f - FrameBorder()));

    if (EdgeMode == 4) // Soft edge
        return SoftEdge(src);

    // Dithering and noise, the unprojected image
    return hudless;
}

// Cache direction of a pixel's ray from the new camera
// The cache is centered on the rendered camera while the ray starts at the new one, tb in the rendered view.
// The surface along the ray is found from the distances the cache stores, starting with the direction it would have
// far away, like the cache update does it
float3 CacheViewDirFromNewCamera(WarpTransform warp, float3 newRay)
{
    float3 dir = normalize(mul(warp.back, newRay));
    float3 lookup = dir;

    [unroll]
    for (int i = 0; i < 2; ++i)
    {
        float dist;
        if (!SampleCacheDistance(normalize(ViewToWorld(lookup)), dist))
            break;

        // Where the ray reaches the surface the cache knows in that direction
        float t = max(dot(lookup * dist - warp.tb, dir), CameraNear);
        lookup = normalize(warp.tb + dir * t);
    }

    return lookup;
}

// Direction cache for the pixel, with the blue tint of the debug mode
// sourceRay is the ray in the rendered view for the homography, the depth warp follows newRay from the new camera
float CacheForPixel(WarpTransform warp, float3 sourceRay, float3 newRay, out float3 color)
{
    float3 viewDir = sourceRay;

    if (DepthWarp != 0 && CacheEnabled != 0)
        viewDir = CacheViewDirFromNewCamera(warp, newRay);

    // World direction of the pixel that we want
    float3 worldDir = normalize(viewDir.x * CameraRight.xyz + viewDir.y * CameraUp.xyz + viewDir.z * CameraForward.xyz);

    float weight = SampleCache(worldDir, color);

    // Tint cache fills in debug mode
    if (EdgeMode == 0)
        color = lerp(color, DebugBlue, 0.3f);

    return weight;
}

// The pixel shows what is at src in the rendered frame, valid is false when that is behind the rendered camera
// Outside the rendered frame and on the depth cutout the edge fill modes and the direction cache take over
float3 ShadeSource(WarpTransform warp, bool valid, float2 src, float2 uv, uint2 pixelCoord, float3 hudless,
                   float3 sourceRay, float3 newRay, bool bilinear)
{
    // Dithering and noise blend the reprojection into the unprojected image around the edges
    bool modeWithBackground = EdgeMode == 2 || EdgeMode == 3;

    float3 reprojectedGame = 0.0f; // Black
    float3 cacheColor = 0.0f;
    float cacheWeight = 0.0f;

    if (!valid)
    {
        // Behind the rendered camera
        cacheWeight = CacheForPixel(warp, sourceRay, newRay, cacheColor);
        reprojectedGame = lerp(EdgeMode == 0 ? DebugGreen : reprojectedGame, cacheColor, cacheWeight);
    }
    else if (InFrameColor(src))
    {
        if (!IsDepthCutout(src))
        {
            // the fun part
            reprojectedGame = bilinear ? SourceBilinear(src) : SourcePoint(src);

            if (modeWithBackground)
            {
                // Only measure distance to reprojected edges that fall inside the screen bounds
                float distLeft = (src.x < uv.x) ? src.x * ScreenWidth : DitherWidthPx;
                float distRight = (src.x > uv.x) ? (1.0f - src.x) * ScreenWidth : DitherWidthPx;
                float distTop = (src.y < uv.y) ? src.y * ScreenHeight : DitherWidthPx;
                float distBottom = (src.y > uv.y) ? (1.0f - src.y) * ScreenHeight : DitherWidthPx;

                float edgeDistancePx = min(min(distLeft, distRight), min(distTop, distBottom));
                float projectedProbability = smoothstep(0.0f, DitherWidthPx, edgeDistancePx);

                // Where the cache continues the image past that edge there is no seam to hide
                // The cache at this pixel itself is no help, it always holds the same view as the reprojection
                if (edgeDistancePx < DitherWidthPx && CacheEnabled != 0)
                {
                    const float past = 0.125f * DitherWidthPx;

                    float2 beyond = src;
                    float2 along;
                    if (edgeDistancePx == distLeft)
                    {
                        beyond.x = -past * InvScreenWidth;
                        along = float2(0.0f, InvScreenHeight);
                    }
                    else if (edgeDistancePx == distRight)
                    {
                        beyond.x = 1.0f + past * InvScreenWidth;
                        along = float2(0.0f, InvScreenHeight);
                    }
                    else if (edgeDistancePx == distTop)
                    {
                        beyond.y = -past * InvScreenHeight;
                        along = float2(InvScreenWidth, 0.0f);
                    }
                    else
                    {
                        beyond.y = 1.0f + past * InvScreenHeight;
                        along = float2(InvScreenWidth, 0.0f);
                    }

                    projectedProbability = lerp(projectedProbability, 1.0f, CacheCoverage(beyond, along));
                }

                float pattern = EdgeMode == 2 ? Bayer4x4(pixelCoord) : HashNoise(pixelCoord);
                reprojectedGame = pattern < projectedProbability ? reprojectedGame : hudless;
            }
        }
        else
        {
            // Landed on the hands, what's behind them was never rendered
            float3 fill = DebugGreen;
            if (EdgeMode != 0 && (modeWithBackground || !StepPastCutout(src, uv, fill)))
                fill = hudless;

            cacheWeight = CacheForPixel(warp, sourceRay, newRay, cacheColor);
            reprojectedGame = lerp(fill, cacheColor, cacheWeight);
        }
    }
    else
    {
        // Outside the rendered frame
        cacheWeight = CacheForPixel(warp, sourceRay, newRay, cacheColor);
        reprojectedGame = lerp(EdgeFill(src, hudless), cacheColor, cacheWeight);
    }

    return reprojectedGame;
}

// ---------------------------------------------------------------------------------------------------------------------
// Depth warp: the rendered frame moved to the new camera with depth, see reproject_splat.hlsl for the first half
// Positions on WarpDepth are in its texels, with texel centers at .5
// ---------------------------------------------------------------------------------------------------------------------

float2 DepthSize() { return float2(DepthWidth, DepthHeight); }

// 0 outside
uint WarpKeyAt(float2 pos)
{
    if (any(pos < 0.0f) || any(pos >= DepthSize()))
        return 0;

    return WarpDepth[int2(pos)];
}

// Inside WarpDepth and nothing landed there
bool IsEmptyTexel(int2 texel)
{
    return all(texel >= 0) && all(texel < int2(DepthWidth, DepthHeight)) && WarpDepth[texel] == 0;
}

float ViewZFromKey(uint key) { return CameraNear / asfloat(key); }

// Is the rendered frame's surface at src at about the depth z, compared against the depth texels bilinear filtering
// at src would use, so that depth edges and slopes between texels don't count as a mismatch
// Returns -1 when the rendered frame has something nearer there, 1 when everything there is further away
// clean: nothing nearer in those texels either, the color there has no foreground blended into it
int CompareSourceDepth(float2 src, float z, out float nearestZ, out bool clean)
{
    float2 g = src * DepthSize() - 0.5f;
    int2 base = int2(floor(g));

    float z00 = LoadViewZ(base);
    float z10 = LoadViewZ(base + int2(1, 0));
    float z01 = LoadViewZ(base + int2(0, 1));
    float z11 = LoadViewZ(base + int2(1, 1));

    nearestZ = LoadViewZ(int2(src * DepthSize()));

    float zMin = min(min(z00, z10), min(z01, z11));
    float zMax = max(max(z00, z10), max(z01, z11));

    clean = zMin >= z * (1.0f - WARP_DEPTH_TOLERANCE);

    if (z > zMax * (1.0f + WARP_DEPTH_TOLERANCE))
        return -1;

    if (z < zMin * (1.0f - WARP_DEPTH_TOLERANCE))
        return 1;

    return 0;
}

// Where the surface seen along newRay at view z of the new camera is in the rendered frame
// A depth that came from a nearer surface spread over the pixel by the splat finds a rendered frame that is further
// away everywhere around src, it gets one more try with the depth the rendered frame has there
uint WarpLookup(WarpTransform warp, float3 newRay, float newZ, out float2 src, out bool inFront, out bool clean)
{
    clean = false;

    float3 rendered = ToRendered(warp, newRay * newZ);
    inFront = ProjectRay(rendered, src);

    if (!inFront || !InFrame(src))
        return WARP_OUTSIDE;

    float nearestZ;
    int compare = CompareSourceDepth(src, rendered.z, nearestZ, clean);

    if (compare < 0)
        return WARP_HIDDEN;

    if (compare == 0)
        return WARP_VALID;

    // Where the rendered frame's surface at src is in the new view, its depth is the background's at the pixel
    float3 background = ToNew(warp, RayFromUV(src) * nearestZ);

    if (background.z <= 0.00001f)
        return WARP_HIDDEN;

    rendered = ToRendered(warp, newRay * background.z);
    inFront = ProjectRay(rendered, src);

    if (!inFront || !InFrame(src))
        return WARP_OUTSIDE;

    return CompareSourceDepth(src, rendered.z, nearestZ, clean) == 0 ? WARP_VALID : WARP_HIDDEN;
}

// Color of the background at pos on WarpDepth, false when the surface there is nearer than maxKey, isn't visible in
// the rendered frame, or (with needClean) is but next to a silhouette of something nearer
// The splat spreads every surface over its bilinear footprint, and antialiasing and the bilinear filter blend the
// foreground into the background along a silhouette, so the texels right at the border of a hole often aren't clean
bool BackgroundColorAt(WarpTransform warp, float2 pos, float maxKey, bool needClean, out float3 color)
{
    color = 0.0f;

    uint key = WarpKeyAt(pos);

    if (key == 0 || asfloat(key) > maxKey)
        return false;

    float3 rendered = ToRendered(warp, RayFromUV(pos / DepthSize()) * ViewZFromKey(key));

    float2 src;
    if (!ProjectRay(rendered, src) || !InFrame(src))
        return false;

    float nearestZ;
    bool clean;
    if (CompareSourceDepth(src, rendered.z, nearestZ, clean) != 0 || (needClean && !clean) || IsDepthCutout(src))
        return false;

    color = SourceBilinear(src);
    return true;
}

// Screen direction, in WarpDepth texels, in which what the pixel shows moves when its depth gets nearer
// A disocclusion opens up along it: nearer surfaces move further than the ones behind them.
// A point of the rendered frame lands at the projection of (Fwd * ray) * z + tf, with Fwd * ray about the pixel's
// ray b (b.z = 1) that is b + tf / z, so as 1 / z grows it moves along tf.xy - b.xy * tf.z on the view plane
float2 ParallaxDirection(WarpTransform warp, float3 newRay)
{
    float2 plane = warp.tf.xy - newRay.xy * warp.tf.z;

    // uv goes down where view y goes up
    float2 texels = plane * float2(InvTanHalfFovX, -InvTanHalfFovY) * DepthSize();
    float len = length(texels);

    return len > 1e-6f ? texels / len : float2(1.0f, 0.0f);
}

// Distance from start along dir to the first texel with a surface, 0 when there is none within maxDist
uint SearchSurface(float2 start, float2 dir, float maxDist, out float dist)
{
    dist = 0.0f;

    float empty = 0.0f; // furthest distance known to be empty
    float d = 1.0f;
    float stride = 1.0f;
    uint key = 0;

    const int2 startTexel = int2(start);

    [loop]
    for (int i = 0; i < HOLE_SEARCH_STEPS && d <= maxDist; ++i)
    {
        float2 pos = start + dir * d;

        if (any(pos < 0.0f) || any(pos >= DepthSize()))
            return 0;

        // A diagonal step can stay in the pixel's own texel, that one is the hole
        if (any(int2(pos) != startTexel))
            key = WarpDepth[int2(pos)];

        if (key != 0)
            break;

        empty = d;

        if (i >= HOLE_SEARCH_FINE_STEPS - 1)
            stride *= HOLE_SEARCH_GROWTH;

        d += stride;
    }

    if (key == 0)
        return 0;

    // A long stride overshoots the border, bisect back to it
    [loop]
    for (int j = 0; j < 4 && d - empty > 1.0f; ++j)
    {
        float mid = 0.5f * (empty + d);
        int2 midTexel = int2(start + dir * mid);
        uint midKey = any(midTexel != startTexel) ? WarpDepth[midTexel] : 0;

        if (midKey != 0)
        {
            d = mid;
            key = midKey;
        }
        else
        {
            empty = mid;
        }
    }

    dist = d;
    return key;
}

// Disocclusion fill: a blur of the background next to the hole, growing with the distance into it, never the
// foreground. The rendered frame shows the foreground at the pixel, and around a silhouette the background is blended
// with it (antialiasing, bilinear filtering), so only clean background is used.
// dir: unit direction towards the background side, dist/key: its border and surface, otherDist/otherKey: the same
// for the opposite side, key 0 when nothing was found there
float3 FillDisocclusion(WarpTransform warp, float2 pos, float2 dir, float dist, uint key, float otherDist, uint otherKey,
                        float maxDist, float3 hudless)
{
    const float sameKey = asfloat(key) * (1.0f + WARP_DEPTH_TOLERANCE);

    // Anything clearly further away than the foreground on the other side is background
    const bool otherIsBackground = otherKey != 0 && asfloat(otherKey) <= sameKey;
    const float maxKey = (otherKey != 0 && !otherIsBackground)
                             ? max(asfloat(otherKey) * (1.0f - WARP_DEPTH_TOLERANCE), sameKey)
                             : sameKey;

    // The first clean background texel, 4 tries each:
    // 0-3 at the border and past it
    // 4-7 the other side, when the hole is between two background surfaces and this one is only a sliver (sky between
    //     the hole and a thin object)
    // 8-11 past the next hole, when the background is only a sliver between it and this one
    // 12 the border even if it isn't clean, still nearer to the background than hudless, which shows the foreground
    float3 color = hudless;
    float2 toward = dir;
    float start = dist;
    float at = dist;
    float aside = 0.0f;
    bool found = false;
    bool clean = true;

    [loop]
    for (int k = 0; k < 13; ++k)
    {
        if (k == 4)
        {
            if (otherIsBackground)
            {
                toward = -dir;
                start = otherDist;
            }
            else
            {
                k = 8;
            }
        }

        if (k == 8)
        {
            float jump;
            toward = dir;

            if (SearchSurface(pos + dir * (dist + 3.0f), dir, maxDist, jump) != 0)
                start = dist + 3.0f + jump;
            else
                k = 12;
        }

        if (k == 12)
        {
            toward = dir;
            start = dist;
            clean = false;
        }

        // Along the direction, then also to both sides, for a silhouette about parallel to it
        int probe = k & 3;
        at = start + float(min(probe, 2));
        aside = probe < 2 ? 0.0f : (probe == 2 ? 2.0f : -2.0f);

        if (BackgroundColorAt(warp, pos + toward * at + float2(-toward.y, toward.x) * aside, maxKey, clean, color))
        {
            found = true;
            break;
        }
    }

    if (!found || !clean)
        return color;

    // Taps along (x) and across (y) the direction towards the background with weights (z), spread by the distance from
    // the pixel to the clean texel: next to the border it's the background as it is, deep in the hole a wide blur
    static const float3 taps[6] = { float3(0.3f, -0.5f, 1.0f), float3(0.3f, 0.5f, 1.0f), float3(0.65f, 0.0f, 1.0f),
                                    float3(0.9f, -0.8f, 0.7f), float3(0.9f, 0.8f, 0.7f), float3(1.2f, 0.0f, 0.6f) };

    const float2 across = float2(-toward.y, toward.x);
    const float2 anchor = pos + toward * at + across * aside;

    float3 total = color;
    float weightSum = 1.0f;

    [loop]
    for (int i = 0; i < 6; ++i)
    {
        float3 sampled;
        if (BackgroundColorAt(warp, anchor + (toward * taps[i].x + across * taps[i].y) * at, maxKey, true, sampled))
        {
            total += sampled * taps[i].z;
            weightSum += taps[i].z;
        }
    }

    return total / weightSum;
}

// Direction cache for a hole of the depth warp, with the blue tint of the debug mode. Only when what it remembers there
// is as far away as the background (backgroundZ, view depth): behind the depth cutout it has what the hands and the
// weapon covered, behind anything else it has the foreground that moved away
float CacheForDisocclusion(WarpTransform warp, float3 newRay, float backgroundZ, out float3 color)
{
    color = 0.0f;

    if (CacheEnabled == 0)
        return 0.0f;

    float3 lookup = CacheViewDirFromNewCamera(warp, newRay);
    float3 worldDir = normalize(ViewToWorld(lookup));
    float dist;

    if (!SampleCacheDistance(worldDir, dist) || dist * lookup.z < 0.7f * min(backgroundZ, CacheMaxDistance))
        return 0.0f;

    float weight = SampleCache(worldDir, color);

    if (EdgeMode == 0)
        color = lerp(color, DebugBlue, 0.3f);

    return weight;
}

// One pixel of the depth warp
// True when the pixel's surface was found in the rendered frame (or outside of it), ShadeSource takes it from src.
// False when it was filled here, the color is in color. tint is the debug mode marking of the hole, a = amount
bool DepthWarpPixel(WarpTransform warp, float2 uv, float3 hudless, out bool inFront, out float2 src, out float3 color,
                    out float4 tint)
{
    float3 ray = RayFromUV(uv);
    float2 pos = uv * DepthSize();
    uint key = WarpKeyAt(min(pos, DepthSize() - 0.5f));

    src = 0.0f;
    inFront = false;
    color = 0.0f;
    tint = 0.0f;

    uint status = WARP_HIDDEN;
    bool clean = true;

    if (key != 0)
        status = WarpLookup(warp, ray, ViewZFromKey(key), src, inFront, clean);

    // The background right at the border of a hole: its source is next to the silhouette of the foreground that moved
    // away, and the color there has the foreground blended into it (antialiasing, bilinear filtering). Filled like the
    // hole, from the clean background behind it. The splat spreads the background a texel into the hole, so the empty
    // texels can be 2 away
    bool rim = false;

    if (status == WARP_VALID && !clean)
    {
        int2 texel = int2(min(pos, DepthSize() - 0.5f));

        [unroll]
        for (int i = 1; i <= 2; ++i)
        {
            rim = rim || IsEmptyTexel(texel + int2(i, 0)) || IsEmptyTexel(texel - int2(i, 0)) ||
                  IsEmptyTexel(texel + int2(0, i)) || IsEmptyTexel(texel - int2(0, i));
        }
    }

    if (status != WARP_HIDDEN && !rim)
        return true;

    // A hole: nothing landed here, or what did isn't what the rendered frame shows there
    // The surfaces on both sides along the parallax direction are the foreground that moved away and the background
    // that was behind it, the one further away is the background
    float2 dir = ParallaxDirection(warp, ray);
    float maxDist = DepthWidth / 4.0f;

    float distA, distB;
    uint keyA = SearchSurface(pos, dir, maxDist, distA);
    uint keyB = SearchSurface(pos, -dir, maxDist, distB);

    if (keyA == 0 && keyB == 0)
    {
        if (rim)
            return true;

        // Far from any surface, outside of the rendered frame it's the screen edge, the rotation alone tells where
        inFront = ProjectRay(mul(warp.back, ray), src);

        if (!inFront || !InFrame(src))
            return true;

        color = hudless;
        tint = float4(DebugRed, 0.5f);
        return false;
    }

    // Smaller key is further away
    bool sideA = keyB == 0 || (keyA != 0 && keyA <= keyB);
    uint borderKey = sideA ? keyA : keyB;
    float borderDist = sideA ? distA : distB;
    float2 borderDir = sideA ? dir : -dir;

    // A crack between texels of the same surface, the background depth finds it in the rendered frame
    // Next to a silhouette there it's the rim of a hole, a rim found above is known to be at one
    if (!rim)
    {
        status = WarpLookup(warp, ray, ViewZFromKey(borderKey), src, inFront, clean);
        rim = status == WARP_VALID && !clean;
    }

    if (status != WARP_HIDDEN && !rim)
    {
        if (status == WARP_VALID)
            tint = float4(DebugYellow, 0.4f);

        return true;
    }

    // Was behind the foreground in the rendered frame
    // What the cache has seen there before is better than a guess from the background around the hole
    float3 cached;
    float cacheWeight = CacheForDisocclusion(warp, ray, ViewZFromKey(borderKey), cached);

    if (cacheWeight < 1.0f)
    {
        color = FillDisocclusion(warp, pos, borderDir, borderDist, borderKey, sideA ? distB : distA,
                                 sideA ? keyB : keyA, maxDist, hudless);
    }

    color = lerp(color, cached, cacheWeight);
    tint = float4(DebugMagenta, 0.5f * (1.0f - cacheWeight));
    return false;
}

[numthreads(16, 16, 1)]
void CSMain(uint3 dispatchThreadID : SV_DispatchThreadID)
{
    uint2 pixelCoord = dispatchThreadID.xy;

    if (pixelCoord.x >= ScreenWidth || pixelCoord.y >= ScreenHeight)
        return;

    // Screen UV calculation
    float2 uv = (float2(pixelCoord) + 0.5f) * float2(InvScreenWidth, InvScreenHeight);

    // UI Mask extraction
    float3 hudless = Hudless.Load(int3(pixelCoord, 0));
    float3 present = PresentCopy.Load(int3(pixelCoord, 0));
    float3 diff = abs(hudless - present);
    float delta = max(diff.x, max(diff.y, diff.z));
    float uiMask = smoothstep(UiDiffThreshold, UiDiffThreshold * 2.0f, delta);

    // Add depth cutout mask to the uiMask
    bool isCutout = IsDepthCutout(uv);
    uiMask = max(uiMask, isCutout ? 1.0f : 0.0f);

    if (FakeFrame == 1)
        hudless = FakePresent.Load(int3(pixelCoord, 0));

    WarpTransform warp = LoadWarp();

    float3 ray = RayFromUV(uv);
    float3 sourceRay = ray;
    float2 src = 0.0f;
    bool valid = false;
    bool shade = true;
    float3 reprojectedGame = 0.0f;
    float4 holeTint = 0.0f;

    if (DepthWarp != 0)
    {
        shade = DepthWarpPixel(warp, uv, hudless, valid, src, reprojectedGame, holeTint);
    }
    else
    {
        // src is the reprojected position of the pixel that we want
        // Back * ray, written as the sum of Back's columns, which are Fwd's rows
        sourceRay = ray.x * warp.fwd[0] + ray.y * warp.fwd[1] + ray.z * warp.fwd[2];
        valid = ProjectRay(sourceRay, src);
    }

    if (shade)
        reprojectedGame = ShadeSource(warp, valid, src, uv, pixelCoord, hudless, sourceRay, ray, DepthWarp != 0);

    if (EdgeMode == 0 && holeTint.a > 0.0f)
        reprojectedGame = lerp(reprojectedGame, holeTint.rgb, holeTint.a);

    // Final UI Blend
    float3 composedImage = lerp(reprojectedGame, present, uiMask);

    // Pink line on fake frames
    if (FakeFrame == 1 && EdgeMode == 0)
        composedImage = lerp(composedImage, DebugPink, uv.x < 0.02);

    float3 output = lerp(composedImage, DebugPink, uiMask * 0.6f * ShowStaticElements);

#ifdef VK_MODE
    Present[pixelCoord] = float4(output, 1.0f);
#else
    Present[pixelCoord] = output;
#endif
}
