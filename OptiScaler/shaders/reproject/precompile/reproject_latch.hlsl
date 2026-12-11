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

struct LiveCamera
{
    float3 Position;
    uint Seq; // CameraLatch sequence number, 0 = none
    float4 Right;
    float4 Up;
    float4 Forward;
};

// Written by the CPU on every mouse event and every camera the game gives
cbuffer LiveInput : register(b1)
{
    int2 LiveMouse; // running mouse total
    uint LiveCameraSlot; // the one of LiveCameras with the newest camera, the other one can be in the middle of a write
    uint _LivePad;
    LiveCamera LiveCameras[2];
};

// Written once per dispatch, read by the splat and the reprojection
// View space is x = right, y = up, z = forward, positions are in depth units
// [0..2] rows of the backward rotation, w = backward translation: renderedViewPos = Back * newViewPos + tb
// [3..5] rows of the forward rotation, w = forward translation: newViewPos = Fwd * renderedViewPos + tf
// [6] debugging: xy = mouse delta used, z = 1 when a newer camera was latched, w = how many cameras newer
RWStructuredBuffer<float4> Latched : register(u3);

// A newer camera rotated further than this is something else than camera movement, a cut or a respawn
#define MAX_CAMERA_ROTATION_COS 0.819f // 35 degrees

// Same as XMMatrixRotationNormal, row vector convention
float3x3 RotationNormal(float3 n, float angle)
{
    float s, c;
    sincos(angle, s, c);
    float c2 = 1.0f - c;

    return float3x3(
        n.x * n.x * c2 + c,       n.x * n.y * c2 + n.z * s, n.x * n.z * c2 - n.y * s,
        n.x * n.y * c2 - n.z * s, n.y * n.y * c2 + c,       n.y * n.z * c2 + n.x * s,
        n.x * n.z * c2 + n.y * s, n.y * n.z * c2 - n.x * s, n.z * n.z * c2 + c
    );
}

// The float3x3s are column vector transforms, their rows are the rows of the layout above
void WriteTransform(float3x3 back, float3 tb, float3x3 fwd, float3 tf, float4 debug)
{
    Latched[0] = float4(back[0], tb.x);
    Latched[1] = float4(back[1], tb.y);
    Latched[2] = float4(back[2], tb.z);
    Latched[3] = float4(fwd[0], tf.x);
    Latched[4] = float4(fwd[1], tf.y);
    Latched[5] = float4(fwd[2], tf.z);
    Latched[6] = debug;
}

// Finite and roughly orthonormal after normalizing, a game that gives no camera leaves zeros
bool BasisValid(float3 right, float3 up, float3 forward)
{
    float3 dots = abs(float3(dot(right, up), dot(right, forward), dot(up, forward)));
    float3 lengths = float3(dot(right, right), dot(up, up), dot(forward, forward));

    // NaN fails every comparison
    return all(dots < 0.1f) && all(abs(lengths - 1.0f) < 0.01f);
}

// Rotation from the mouse movement since the simulation start of the rendered frame
void LatchMouse()
{
    // int subtraction wraps around just like the running total on the CPU
    int2 delta = LateLatch != 0 ? LiveMouse - SimStartMouse : MouseDelta;

    float2 mouse = float2(delta) * PixelAngle;
    float yaw = mouse.x * Calibration.x + mouse.y * Calibration.y;
    float pitch = mouse.x * Calibration.z + mouse.y * Calibration.w;

    float3x3 viewToWorld = float3x3(CameraRight.xyz, CameraUp.xyz, CameraForward.xyz);
    float3x3 rotPitch = RotationNormal(CameraRight.xyz, pitch * PitchSign);
    float3x3 rotYaw = RotationNormal(float3(0.0f, 0.0f, 1.0f), yaw * YawSign);

    // Row vector convention: renderedRay = mul(newRay, rotation), so as a column vector transform
    // Back = transpose(rotation) and Fwd = rotation
    float3x3 rotation = mul(mul(mul(viewToWorld, rotPitch), rotYaw), transpose(viewToWorld));

    WriteTransform(transpose(rotation), 0.0f, rotation, 0.0f, float4(float2(delta), 0.0f, 0.0f));
}

// Rotation and movement from the rendered camera to the newest one the game has given
void LatchCamera()
{
    const float3x3 identity = float3x3(1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f);

    LiveCamera live = LiveCameras[LiveCameraSlot & 1];

    // Every frame is warped to the camera of the frame after it, a later one would warp this frame further
    // ahead than the ones around it. The camera before the newest one is still in the other slot
    if (TargetCameraSeq != 0 && int(live.Seq - TargetCameraSeq) > 0)
    {
        LiveCamera before = LiveCameras[(LiveCameraSlot + 1) & 1];

        if (before.Seq == TargetCameraSeq)
            live = before;
    }

    // Sequence numbers wrap around
    int newer = int(live.Seq - RenderedCameraSeq);

    // Turned around like the rendered camera, the CPU does the same to it
    float3 rightN = normalize(live.Right.xyz) * LiveRightSign;
    float3 upN = normalize(live.Up.xyz) * LiveUpSign;
    float3 forwardN = normalize(live.Forward.xyz);
    float3 positionN = live.Position * LivePositionSign;

    // Rows are the camera axes, so B * worldVector = view vector
    float3x3 bn = float3x3(rightN, upN, forwardN);
    float3x3 br = float3x3(CameraRight.xyz, CameraUp.xyz, CameraForward.xyz);

    // newView = Bn * (world - Cn), renderedView = Br * (world - Cr)
    // => newView = Bn * Br^T * renderedView + Bn * (Cr - Cn)
    float3x3 fwd = mul(bn, transpose(br));
    float3 move = positionN - CameraPosition.xyz; // Cn - Cr, world units

    // trace = 1 + 2 cos(angle)
    float rotationCos = (fwd[0][0] + fwd[1][1] + fwd[2][2] - 1.0f) * 0.5f;
    bool tooFar = MaxCameraMove > 0.0f && !(length(move) <= MaxCameraMove);

    bool plausible = rotationCos >= MAX_CAMERA_ROTATION_COS && !tooFar;

    if (newer <= 0 || live.Seq == 0 || !BasisValid(rightN, upN, forwardN) || !plausible)
    {
        WriteTransform(identity, 0.0f, identity, 0.0f, float4(0.0f, 0.0f, 0.0f, float(newer)));
        return;
    }

    // An orbit camera moves with its rotation around the pivot, the offset from the pivot stays the same
    // in its own axes: C = pivot + B^T * offset, so Cn - Cr = (Bn^T - Br^T) * offset
    // The offset can be known in depth units only, OrbitOffset.w converts whichever it is
    // Everything else is in world units, to depth units
    if (CameraTranslation == 2 && OrbitOffset.w > 0.0f)
        move = mul(transpose(bn) - transpose(br), OrbitOffset.xyz) * OrbitOffset.w;
    else if (CameraTranslation == 0)
        move = 0.0f;
    else
        move *= CameraPosition.w;

    float3 tb = mul(br, move);  // Br * (Cn - Cr)
    float3 tf = -mul(bn, move); // Bn * (Cr - Cn)

    WriteTransform(transpose(fwd), tb, fwd, tf, float4(0.0f, 0.0f, 1.0f, float(newer)));
}

// Late latch pass, runs right before the reprojection so that it can use the newest mouse movement or camera
// that has reached the GPU, and builds the transform once so the whole image uses the same one
[numthreads(1, 1, 1)]
void CSMain(uint3 dispatchThreadID : SV_DispatchThreadID)
{
    if (LatchSource == 1)
        LatchCamera();
    else
        LatchMouse();
}
