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
Texture2D<float2> Velocity : register(t10);

// Read back by the CPU: STATS_BINS histogram of log10(parallax scale), STATS_COUNTERS counters, then STATS_PERSON
// values for the 1st / 3rd person detection (persondetect::stats in PersonDetector.h)
RWStructuredBuffer<uint> StatsOut : register(u6);

#define STATS_BINS 128
#define STATS_COUNTERS 12
#define STATS_PERSON 54
#define LOG_SCALE_MIN -3.0f
#define LOG_SCALE_MAX 6.0f

#define GRID_X 128
#define GRID_Y 72
#define THREADS 256

// The camera has to move the scene by at least this much for a sample to say anything about 3rd person
#define MIN_EXPECTED_PX 8.0f

// Counters
#define CENTER_SAMPLES 0 // middle of the screen, without hands and sky
#define CENTER_VALID 1   // of those, the ones the camera moves by at least MIN_EXPECTED_PX
#define CENTER_LOCKED 2  // of those, the ones that barely move, following the camera
#define OUTER_VALID 3    // outside the middle, the ones the camera moves by at least MIN_EXPECTED_PX
#define OUTER_MATCH 4    // of those, the ones whose motion vectors roughly match the camera motion
#define CENTER_AT_PIVOT 5 // middle of the screen, around the distance of PivotView
#define OUTER_X_VALID 6  // outside the middle, the ones the camera moves sideways by at least MIN_EXPECTED_PX
#define OUTER_X_OPPOSITE 7 // of those, the ones moving sideways the other way, the camera's right points left
#define OUTER_Y_VALID 8  // same vertically
#define OUTER_Y_OPPOSITE 9 // the camera's up points down
#define MOVE_ALONG 10    // samples whose parallax follows the camera movement
#define MOVE_AGAINST 11  // samples whose parallax goes the other way, the camera position is turned around

// 1st / 3rd person detection, after the counters
#define T_JTJ 0          // 6 floats xx xy xz yy yz zz, normal equations of the camera translation, inliers
#define T_JTR 6          // 3 floats
#define T_RR 9           // float, sum of the squared residuals of the inliers without translation
#define T_INLIERS 10     // samples of the second pass, 0 when there are too few for a translation
#define T_SAMPLES 11     // samples of the first pass
#define P_SAMPLES 12     // box below the projected pivot, sky included
#define P_NEAR 13        // nearer than half the pivot distance
#define P_AT 14          // 0.5 .. 1.25 of the pivot distance
#define P_FAR 15         // farther, or sky
#define P_LOCK_VALID 16  // in the pivot box, the camera moves them by at least MIN_EXPECTED_PX
#define P_LOCKED 17      // of those, the ones that barely move, following the camera
#define C_LOCK_VALID 18  // same in the middle of the screen
#define C_LOCKED 19
#define O_LOCK_VALID 20  // and in the outer ring
#define O_LOCKED 21
#define D_HIST 22        // D_BINS bins of log2(viewZ / near) * D_PER_OCTAVE in the middle, sky in the last one
#define D_BINS 32
#define D_PER_OCTAVE 1.6f
#define MIN_TRANSLATION_SAMPLES 16

groupshared uint Histogram[STATS_BINS];
groupshared uint Counters[STATS_COUNTERS];
groupshared uint Person[STATS_PERSON];
groupshared float4 ReduceA[THREADS];
groupshared float4 ReduceB[THREADS];
groupshared float2 ReduceC[THREADS];

// Same as reproject.hlsl
bool IsDepthCutout(float2 uv)
{
    int2 maskPixel = clamp(int2(uv * float2(DepthWidth, DepthHeight)), 0, int2(DepthWidth - 1, DepthHeight - 1));
    return DepthMask.Load(int3(maskPixel, 0)) > 0.5f;
}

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

// Loose, the motion vectors roughly go where expected
bool Matches(float2 measuredPx, float2 expectedPx)
{
    float measuredLen = length(measuredPx);
    float expectedLen = length(expectedPx);

    return dot(measuredPx, expectedPx) > 0.7f * measuredLen * expectedLen && measuredLen > 0.5f * expectedLen &&
           measuredLen < 2.0f * expectedLen;
}

// Same as reproject_cache.hlsl, in units of the near plane distance
float LinearViewZ(float d)
{
    if (InvertedDepth)
    {
        if (CameraFar <= 0.0f)
            return CameraNear / d;

        return CameraNear * CameraFar / (CameraNear + d * (CameraFar - CameraNear));
    }

    if (CameraFar <= 0.0f)
        return CameraNear / (1.0f - d);

    return CameraNear * CameraFar / (CameraFar - d * (CameraFar - CameraNear));
}

struct Sample
{
    float2 uv;
    bool cutout;
    bool sky;
    float viewZ;
    float2 measured;  // where the motion vectors say it was in the previous frame, uv
    float3 rotated;   // view ray turned into the previous view
    bool rotatedValid;
    float2 rotatedUV; // where it was if only the camera rotated
};

Sample LoadSample(uint s)
{
    Sample x;
    x.uv = (float2(s % GRID_X, s / GRID_X) + 0.5f) / float2(GRID_X, GRID_Y);
    x.cutout = IsDepthCutout(x.uv);

    int2 depthPixel = min(int2(x.uv * float2(DepthWidth, DepthHeight)), int2(DepthWidth - 1, DepthHeight - 1));
    float d = Depth.Load(int3(depthPixel, 0));

    // Sky often has no motion vectors
    x.sky = InvertedDepth ? d <= 0.0f : d >= 1.0f;
    x.viewZ = LinearViewZ(d);

    int2 mvPixel = min(int2(x.uv * float2(MvWidth, MvHeight)), int2(MvWidth - 1, MvHeight - 1));
    x.measured = x.uv + Velocity.Load(int3(mvPixel, 0)) * MvToUv;

    float3 ray = RayFromUV(x.uv);
    x.rotated = float3(dot(ray, PrevViewX.xyz), dot(ray, PrevViewY.xyz), dot(ray, PrevViewZ.xyz));
    x.rotatedValid = ProjectRay(x.rotated, x.rotatedUV);
    return x;
}

// Camera translation t since the previous frame, depth units in the previous view, from one sample: the sample is at
// a + t there, a = rotated * viewZ, and projects to the measured position m: invTan * (a.xy + t.xy) = m * (a.z + t.z).
// Linear in t, divided by a.z the residuals are in ndc: rows j * t = r, r = m - where the rotation alone puts it
bool TranslationRows(Sample x, float2 screenPx, out float3 jx, out float3 jy, out float2 r)
{
    jx = 0.0f;
    jy = 0.0f;
    r = 0.0f;

    if (x.cutout || x.sky || !x.rotatedValid || !(x.viewZ < 1e30f))
        return false;

    float az = x.rotated.z * x.viewZ;
    if (!(az > 0.0f))
        return false;

    // Something that stays in place while the rotation alone would move it (hands, a cockpit, the character the
    // camera orbits) is near and would dominate, the rest of the scene decides
    float rotationLen = length((x.rotatedUV - x.uv) * screenPx);
    float measuredLen = length((x.measured - x.uv) * screenPx);
    if (rotationLen >= MIN_EXPECTED_PX && measuredLen < 0.25f * rotationLen)
        return false;

    float2 m = x.measured * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f);
    float2 rotatedNdc = x.rotatedUV * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f);
    float iz = 1.0f / az;

    jx = float3(InvTanHalfFovX, 0.0f, -m.x) * iz;
    jy = float3(0.0f, InvTanHalfFovY, -m.y) * iz;
    r = m - rotatedNdc;

    // NaN fails every comparison
    return all(abs(jx) < 1e30f) && all(abs(jy) < 1e30f) && all(abs(r) < 1e30f);
}

// Normal equations of the translation in the order of the readback: J'J xx xy xz yy | yz zz, J'r x y | z, r.r
struct TranslationSums
{
    float4 a;
    float4 b;
    float2 c;
};

void AddRows(inout TranslationSums sums, float3 jx, float3 jy, float2 r)
{
    sums.a += float4(jx.x * jx.xyz, jx.y * jx.y) + float4(jy.x * jy.xyz, jy.y * jy.y);
    sums.b += float4(jx.y * jx.z, jx.z * jx.z, jx.xy * r.x) + float4(jy.y * jy.z, jy.z * jy.z, jy.xy * r.y);
    sums.c += float2(jx.z * r.x + jy.z * r.y, dot(r, r));
}

// Sums over the whole group, every thread gets them
void ReduceSums(uint groupIndex, inout TranslationSums sums)
{
    ReduceA[groupIndex] = sums.a;
    ReduceB[groupIndex] = sums.b;
    ReduceC[groupIndex] = sums.c;

    GroupMemoryBarrierWithGroupSync();

    [loop]
    for (uint stride = THREADS / 2; stride > 0; stride >>= 1)
    {
        if (groupIndex < stride)
        {
            ReduceA[groupIndex] += ReduceA[groupIndex + stride];
            ReduceB[groupIndex] += ReduceB[groupIndex + stride];
            ReduceC[groupIndex] += ReduceC[groupIndex + stride];
        }

        GroupMemoryBarrierWithGroupSync();
    }

    sums.a = ReduceA[0];
    sums.b = ReduceB[0];
    sums.c = ReduceC[0];

    GroupMemoryBarrierWithGroupSync();
}

// Normal equations with a small ridge, scaled to about 1 first, the units of depth can be anything
float3 SolveTranslation(TranslationSums sums)
{
    float trace = sums.a.x + sums.a.w + sums.b.y;
    if (!(trace > 0.0f) || !(trace < 1e30f))
        return 0.0f;

    float scale = 3.0f / trace;
    float ridge = 1e-6f * 3.0f;
    float3 r0 = float3(sums.a.x * scale + ridge, sums.a.y * scale, sums.a.z * scale);
    float3 r1 = float3(sums.a.y * scale, sums.a.w * scale + ridge, sums.b.x * scale);
    float3 r2 = float3(sums.a.z * scale, sums.b.x * scale, sums.b.y * scale + ridge);
    float3 b = float3(sums.b.zw, sums.c.x) * scale;

    // Symmetric, the cofactor rows are the inverse times the determinant
    float3 c0 = cross(r1, r2);
    float det = dot(r0, c0);
    if (!(abs(det) > 1e-20f))
        return 0.0f;

    float3 t = float3(dot(c0, b), dot(cross(r2, r0), b), dot(cross(r0, r1), b)) / det;
    return all(abs(t) < 1e30f) ? t : 0.0f;
}

// Runs once per rendered frame on a sparse grid, compares the game's motion vectors with the camera motion
//
// The outer part of the screen tells whether the motion vectors match the camera at all and whether its right, up and
// movement point the way the game says. That can't depend on the parallax scale, it's estimated from these same
// motion vectors only while they match.
//
// Parallax scale: depth is linearized in units of the near plane which don't always match the units of the camera
// position. The part of the motion that the rotation doesn't explain comes from the camera movement, and its size
// against the depth gives the ratio between the two for every sample. The CPU picks the most common one.
//
// 1st / 3rd person, see PersonDetector.h: the camera translation the motion vectors give, in depth units, so the
// CPU can tell from it whether the camera swings around a pivot in front of it, without the parallax scale or camera
// positions. A robust least squares over the samples in two passes, the second one only with the samples the first
// solution explains. A third pass counts what stays in place against the camera motion with that translation, in the
// middle, around the pivot the CPU currently suspects and in the outer ring, and whether there is something at the
// pivot distance where the pivot projects. A depth histogram of the middle gives the distance of what is in front.
[numthreads(16, 16, 1)]
void CSMain(uint groupIndex : SV_GroupIndex)
{
    for (uint i = groupIndex; i < STATS_BINS; i += THREADS)
        Histogram[i] = 0;

    if (groupIndex < STATS_COUNTERS)
        Counters[groupIndex] = 0;

    for (uint p = groupIndex; p < STATS_PERSON; p += THREADS)
        Person[p] = 0;

    GroupMemoryBarrierWithGroupSync();

    const float2 screenPx = float2(ScreenWidth, ScreenHeight);
    const float2 invTan = float2(InvTanHalfFovX, InvTanHalfFovY);
    const bool parallax = CameraNear > 0.0f && dot(PrevViewMove.xyz, PrevViewMove.xyz) > 0.0f;
    const bool knownScale = CameraNear > 0.0f && PrevViewMove.w > 0.0f;
    const float binsPerDecade = STATS_BINS / (LOG_SCALE_MAX - LOG_SCALE_MIN);

    // Below and around where the pivot projects, a character's body or a vehicle
    const bool pivotValid = PivotView.w > 0.0f && PivotView.z > 0.0f;
    const float pivotDepth = pivotValid ? PivotView.z : 0.0f;
    const float2 pivotUV = pivotValid ? (PivotView.xy / PivotView.z) * invTan * float2(0.5f, -0.5f) + 0.5f : -10.0f;
    const float2 pivotBoxMin = pivotUV - float2(0.06f * InvTanHalfFovX, 0.04f * InvTanHalfFovY);
    const float2 pivotBoxMax = pivotUV + float2(0.06f * InvTanHalfFovX, 0.2f * InvTanHalfFovY);

    TranslationSums sums = (TranslationSums) 0;
    uint samples = 0;

    [loop]
    for (uint s = groupIndex; s < GRID_X * GRID_Y; s += THREADS)
    {
        Sample x = LoadSample(s);

        if (x.cutout)
            continue;

        if (all(x.uv > float2(0.4f, 0.35f)) && all(x.uv < float2(0.6f, 0.7f)))
        {
            float octaves = log2(x.viewZ / CameraNear) * D_PER_OCTAVE;
            int bin = (x.sky || !(abs(octaves) < 1e30f)) ? D_BINS - 1 : clamp(int(floor(octaves)), 0, D_BINS - 1);
            InterlockedAdd(Person[D_HIST + bin], 1);
        }

        if (pivotValid && abs(x.uv.x - pivotUV.x) < 0.06f * InvTanHalfFovX && x.uv.y > pivotBoxMin.y &&
            x.uv.y < pivotBoxMax.y)
        {
            InterlockedAdd(Person[P_SAMPLES], 1);

            if (!x.sky && x.viewZ < 0.5f * pivotDepth)
                InterlockedAdd(Person[P_NEAR], 1);
            else if (!x.sky && x.viewZ <= 1.25f * pivotDepth)
                InterlockedAdd(Person[P_AT], 1);
            else
                InterlockedAdd(Person[P_FAR], 1);
        }

        if (x.sky)
            continue;

        float3 jx, jy;
        float2 r;
        if (TranslationRows(x, screenPx, jx, jy, r))
        {
            samples++;
            AddRows(sums, jx, jy, r);
        }

        if (!x.rotatedValid)
            continue;

        float viewZ = x.viewZ;
        float3 rotated = x.rotated;
        float2 rotatedUV = x.rotatedUV;
        float2 measured = x.measured;
        float2 uv = x.uv;

        // And with the camera movement too, as far as the parallax scale is known
        float2 expectedUV = rotatedUV;
        if (knownScale && !ProjectRay(rotated * viewZ + PrevViewMove.xyz * PrevViewMove.w, expectedUV))
            continue;

        float2 expectedPx = (expectedUV - uv) * screenPx;
        float2 rotationPx = (rotatedUV - uv) * screenPx;
        float2 measuredPx = (measured - uv) * screenPx;
        float expectedLen = length(expectedPx);
        float measuredLen = length(measuredPx);

        bool center = all(uv > float2(0.3f, 0.3f)) && all(uv < float2(0.7f, 0.9f));

        if (center)
        {
            // Without the camera movement a circling camera can't be told apart from a 3rd person character
            if (knownScale)
            {
                InterlockedAdd(Counters[CENTER_SAMPLES], 1);

                if (viewZ > 0.5f * pivotDepth && viewZ < 1.3f * pivotDepth)
                    InterlockedAdd(Counters[CENTER_AT_PIVOT], 1);

                if (expectedLen >= MIN_EXPECTED_PX)
                {
                    InterlockedAdd(Counters[CENTER_VALID], 1);

                    if (measuredLen < 0.25f * expectedLen)
                        InterlockedAdd(Counters[CENTER_LOCKED], 1);
                }
            }
        }
        else if (max(expectedLen, length(rotationPx)) >= MIN_EXPECTED_PX)
        {
            InterlockedAdd(Counters[OUTER_VALID], 1);

            // The rotation alone explains the far away samples and those of a camera that only turns, with a wrong
            // parallax scale the movement would explain neither
            if (Matches(measuredPx, expectedPx) || Matches(measuredPx, rotationPx))
                InterlockedAdd(Counters[OUTER_MATCH], 1);

            // Right and up only affect the rotation, each axis on its own and only by direction,
            // the motion vectors' scale can differ between them
            // The camera movement adds parallax that can go either way, walking down stairs moves the scene up while
            // the view barely pitches. Once its scale is known it's taken out, and samples where it would still
            // decide the direction are left out, a slightly wrong scale shouldn't turn an axis around
            float2 movePx = knownScale ? expectedPx - rotationPx : 0.0f;
            float2 rotationOnlyPx = measuredPx - movePx;

            [unroll]
            for (int a = 0; a < 2; ++a)
            {
                if (abs(rotationPx[a]) >= MIN_EXPECTED_PX && abs(movePx[a]) < 0.5f * abs(rotationPx[a]) &&
                    abs(rotationOnlyPx[a]) >= 1.0f)
                {
                    InterlockedAdd(Counters[OUTER_X_VALID + 2 * a], 1);

                    if (rotationOnlyPx[a] * rotationPx[a] < 0.0f)
                        InterlockedAdd(Counters[OUTER_X_OPPOSITE + 2 * a], 1);
                }
            }
        }

        // Parallax scale estimate, always against the rotation only
        if (!parallax || length(measuredPx - rotationPx) < 1.5f)
            continue;

        // Previous view position of the sample in depth units is a + b * k, k being world units -> depth units
        // Solving the projection of it for the measured position gives k * c = e
        float3 a = rotated * viewZ;
        float3 b = PrevViewMove.xyz;
        float2 ndc = measured * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f);

        float2 c = invTan * b.xy - ndc * b.z;
        float2 e = ndc * a.z - invTan * a.xy;

        float cc = dot(c, c);
        if (!(cc > 1e-20f))
            continue;

        float k = dot(c, e) / cc;
        if (!(abs(k) > 0.0f))
            continue;

        // Moving on its own instead of with the camera movement
        if (length(e - k * c) > 0.35f * length(e))
            continue;

        if (k < 0.0f)
        {
            InterlockedAdd(Counters[MOVE_AGAINST], 1);
            continue;
        }

        InterlockedAdd(Counters[MOVE_ALONG], 1);

        int bin = int(floor((-log10(k) - LOG_SCALE_MIN) * binsPerDecade));
        if (bin >= 0 && bin < STATS_BINS)
            InterlockedAdd(Histogram[bin], 1);
    }

    InterlockedAdd(Person[T_SAMPLES], samples);
    ReduceSums(groupIndex, sums);

    const float3 firstTranslation = SolveTranslation(sums);

    // Second pass, the samples the first solution explains: moving objects, wrong motion vectors and the rest of
    // what follows the camera are left out
    sums = (TranslationSums) 0;

    uint inliers = 0;

    [loop]
    for (uint s2 = groupIndex; s2 < GRID_X * GRID_Y; s2 += THREADS)
    {
        Sample x = LoadSample(s2);

        float3 jx, jy;
        float2 r;
        if (!TranslationRows(x, screenPx, jx, jy, r))
            continue;

        float2 errorPx = float2(dot(jx, firstTranslation) - r.x, dot(jy, firstTranslation) - r.y) * 0.5f * screenPx;
        float motionPx = length((x.measured - x.rotatedUV) * screenPx);

        if (!(length(errorPx) < max(2.0f, 0.3f * motionPx)))
            continue;

        inliers++;
        AddRows(sums, jx, jy, r);
    }

    InterlockedAdd(Person[T_INLIERS], inliers);
    ReduceSums(groupIndex, sums);

    // The barriers of ReduceSums have made both counts complete
    const bool solved = Person[T_SAMPLES] >= MIN_TRANSLATION_SAMPLES && Person[T_INLIERS] >= MIN_TRANSLATION_SAMPLES;
    const float3 translation = solved ? SolveTranslation(sums) : 0.0f;

    // Third pass, what stays in place against the camera motion with that translation
    [loop]
    for (uint s3 = groupIndex; s3 < GRID_X * GRID_Y; s3 += THREADS)
    {
        Sample x = LoadSample(s3);

        if (x.cutout || x.sky || !x.rotatedValid || !(x.viewZ < 1e30f))
            continue;

        float3 a = x.rotated * x.viewZ;

        // The same samples as the counters above
        float2 expectedUV;
        if (knownScale && !ProjectRay(a + PrevViewMove.xyz * PrevViewMove.w, expectedUV))
            continue;

        float2 movedUV;
        if (!ProjectRay(a + translation, movedUV))
            continue;

        float movedLen = length((movedUV - x.uv) * screenPx);
        if (movedLen < MIN_EXPECTED_PX)
            continue;

        const bool locked = length((x.measured - x.uv) * screenPx) < 0.25f * movedLen;
        const bool inPivotBox = pivotValid && abs(x.uv.x - pivotUV.x) < 0.06f * InvTanHalfFovX &&
                                x.uv.y > pivotBoxMin.y && x.uv.y < pivotBoxMax.y;
        const bool inCenter = all(x.uv > float2(0.35f, 0.35f)) && all(x.uv < float2(0.65f, 0.85f));
        const bool inOuter = !(all(x.uv > float2(0.25f, 0.2f)) && all(x.uv < float2(0.75f, 0.95f)));

        if (inPivotBox)
        {
            InterlockedAdd(Person[P_LOCK_VALID], 1);
            if (locked)
                InterlockedAdd(Person[P_LOCKED], 1);
        }

        if (inCenter)
        {
            InterlockedAdd(Person[C_LOCK_VALID], 1);
            if (locked)
                InterlockedAdd(Person[C_LOCKED], 1);
        }

        if (inOuter)
        {
            InterlockedAdd(Person[O_LOCK_VALID], 1);
            if (locked)
                InterlockedAdd(Person[O_LOCKED], 1);
        }
    }

    GroupMemoryBarrierWithGroupSync();

    for (uint j = groupIndex; j < STATS_BINS; j += THREADS)
        StatsOut[j] = Histogram[j];

    if (groupIndex < STATS_COUNTERS)
        StatsOut[STATS_BINS + groupIndex] = Counters[groupIndex];

    const uint personBase = STATS_BINS + STATS_COUNTERS;

    // The sums are the same in every thread
    if (groupIndex == 0)
    {
        const uint4 a = solved ? asuint(sums.a) : 0;
        const uint4 b = solved ? asuint(sums.b) : 0;
        const uint2 c = solved ? asuint(sums.c) : 0;

        StatsOut[personBase + T_JTJ + 0] = a.x;
        StatsOut[personBase + T_JTJ + 1] = a.y;
        StatsOut[personBase + T_JTJ + 2] = a.z;
        StatsOut[personBase + T_JTJ + 3] = a.w;
        StatsOut[personBase + T_JTJ + 4] = b.x;
        StatsOut[personBase + T_JTJ + 5] = b.y;
        StatsOut[personBase + T_JTR + 0] = b.z;
        StatsOut[personBase + T_JTR + 1] = b.w;
        StatsOut[personBase + T_JTR + 2] = c.x;
        StatsOut[personBase + T_RR] = c.y;
    }

    for (uint q = T_INLIERS + groupIndex; q < STATS_PERSON; q += THREADS)
        StatsOut[personBase + q] = (q == T_INLIERS && !solved) ? 0 : Person[q];
}
