#include "pch.h"
#include "NvngxReprojection_Dx12.h"
#include "FollowUpLists_Dx12.h"
#include "Nvngx_FG.h"

#include <Config.h>
#include <framegen/IFGFeature.h>
#include <low_latency/input/camera_scan.h>
#include <low_latency/input/ue_camera.h>
#include <shaders/format_transfer/FT_Dx12.h>
#include <shaders/reproject/CameraGate_Dx12.h>
#include <shaders/reproject/CameraLatch.h>
#include <shaders/reproject/Reproject_Dx12.h>
#include <shaders/reproject/mouseInputs/InputCollection.h>

#include <magic_enum.hpp>

#include <chrono>
#include <cmath>
#include <numbers>

namespace
{
// States of the DLSSG resources when an evaluate gets them, as Streamline and the flip meter hand them over
constexpr auto BackbufferState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto InputState = D3D12_RESOURCE_STATE_COPY_DEST;
constexpr auto OutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

// A longer gap between sets is a pause of the frame generation, the transform from before it says nothing
constexpr int64_t SetGapUs = 250'000;

// Sets in a row whose follow-up lists didn't run until the frames aren't warped anymore. One can come from a list that
// was thrown away
constexpr uint32_t MaxLostSets = 3;

struct Host
{
    std::mutex mutex;

    // Set while there is any state to clear when the reprojection is turned off
    std::atomic<bool> engaged = false;

    ID3D12Device* device = nullptr; // not owned, the objects below keep it alive
    std::unique_ptr<Reproject_Dx12> reproject;
    std::unique_ptr<FT_Dx12> convert;
    std::unique_ptr<CameraGate_Dx12> cameraGate;

    // For the providers that write their outputs after the evaluate's command list
    std::unique_ptr<FollowUpLists_Dx12> followUps;
    uint32_t lostSets = 0;

    // HUDLess in the backbuffer's format, handed to the providers as DLSSG.Backbuffer. Two of them, a provider can
    // keep the previous set's one for its history. Kept in BackbufferState
    ID3D12Resource* clean[2] = {};
    D3D12_RESOURCE_FLAGS cleanFlags = D3D12_RESOURCE_FLAG_NONE;
    uint32_t cleanIndex = 0;

    // The set in progress
    bool inSet = false;             // index 1 came, the passes of this set run
    bool warping = false;           // the outputs of this set get warped, the providers get the image without UI
    bool blendFromPrevious = false; // the previous set's rendered frame was shown with its latched transform
    uint32_t count = 0;
    uint32_t lastIndex = 0;
    ReprojectionParams params {};
    ID3D12Resource* backbuffer = nullptr;
    ID3D12Resource* hudless = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* velocity = nullptr;
    ID3D12Resource* outputReal = nullptr;

    // How the last completed set ended
    bool previousShown = false;

    // The first frame of a set is recorded as soon as the game has submitted the rendered frame, the last one up to a
    // rendered frame's time later. Whether a newer camera than the rendered one came is seen at the last one
    uint32_t renderedSeq = 0;
    bool cameraHeld = false; // the GPU waits for the newer camera before it runs the set, see CameraGate_Dx12
    int newerSeenLate = -1;  // for the previous set, -1 = not known
    int64_t lastSetUs = 0;

    // Camera of the previous set, for the motion vector statistics and the mouse calibration
    bool hasPrevious = false;
    float prevPosition[3] {};
    float prevUp[3] {};
    float prevRight[3] {};
    float prevForward[3] {};

    D3D12_RESOURCE_DESC lastBackbufferDesc {};
    uint64_t ownFrameId = 0;

    // Logged when they change
    std::string lastReason;
    std::string lastSetup;
    std::string lastFrameSource;

    // For the menu
    std::atomic<bool> reprojectionActive = false;
    std::atomic<uint64_t> timeSinceSimNs = 0;
    std::atomic<int64_t> lastEvaluateUs = 0;
};

// Never destroyed, evaluates can come in while the process exits
Host& GetHost()
{
    static Host* host = new Host();
    return *host;
}

void ReleaseClean(Host& host)
{
    for (auto& clean : host.clean)
        DeferredRelease::Release(clean);
}

void ReleaseAll(Host& host)
{
    host.cameraGate.reset();
    host.followUps.reset();
    host.lostSets = 0;
    host.reproject.reset();
    host.convert.reset();
    ReleaseClean(host);
    host.device = nullptr;
    host.inSet = false;
    host.previousShown = false;
    host.hasPrevious = false;
    host.reprojectionActive = false;
    host.newerSeenLate = -1;
}

// Why the frames aren't warped, logged once per change
void NotFollowed(Host& host, const std::string& reason)
{
    host.reprojectionActive = false;
    host.previousShown = false;

    if (reason != host.lastReason)
    {
        LOG_INFO("Reprojection over Nvngx FG paused: {}", reason);
        host.lastReason = reason;
        host.lastSetup.clear();
    }
}

template <typename T> T GetParameter(NVSDK_NGX_Parameter* parameters, const char* name, T fallback = {})
{
    T value = fallback;

    if (parameters->Get(name, &value) != NVSDK_NGX_Result_Success)
        return fallback;

    return value;
}

ID3D12Resource* GetResource(NVSDK_NGX_Parameter* parameters, const char* name)
{
    ID3D12Resource* resource = nullptr;

    if (parameters->Get(name, &resource) != NVSDK_NGX_Result_Success)
        return nullptr;

    return resource;
}

void GetVector(NVSDK_NGX_Parameter* parameters, const char* name, float out[3])
{
    static const char* axes[] = { "X", "Y", "Z" };

    for (int i = 0; i < 3; i++)
        out[i] = GetParameter<float>(parameters, (std::string(name) + axes[i]).c_str());
}

// Vertical field of view in radians, 0 when the evaluate doesn't give a usable one
float VerticalFov(NVSDK_NGX_Parameter* parameters)
{
    // The projection has it whatever CameraFOV means for the game (Unreal gives its horizontal angle there):
    // rows (a 0 0 0) (0 b 0 0) (0 0 c e) (0 0 d 0) with b = 1 / tan(vfov / 2) and e = +-1
    void* viewToClip = nullptr;

    if (GetParameter<uint32_t>(parameters, "DLSSG.OrthoProjection") == 0 &&
        parameters->Get("DLSSG.CameraViewToClip", &viewToClip) == NVSDK_NGX_Result_Success && viewToClip != nullptr)
    {
        const auto m = static_cast<const float (*)[4]>(viewToClip);

        if (std::abs(m[2][3]) == 1.0f && m[3][3] == 0.0f && m[1][1] != 0.0f && std::isfinite(m[1][1]))
            return 2.0f * std::atan(1.0f / std::abs(m[1][1]));
    }

    // Radians, but some games give degrees
    float fov = GetParameter<float>(parameters, "DLSSG.CameraFOV");

    if (fov > 10.0f)
        fov *= std::numbers::pi_v<float> / 180.0f;

    return (std::isfinite(fov) && fov > 0.0f && fov < std::numbers::pi_v<float>) ? fov : 0.0f;
}

bool SameSize(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b)
{
    return a.Width == b.Width && a.Height == b.Height;
}

void Barrier(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
             D3D12_RESOURCE_STATES after)
{
    if (before == after)
        return;

    auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(resource, before, after);
    cmdList->ResourceBarrier(1, &barrier);
}

void CopyInto(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* target, D3D12_RESOURCE_STATES targetState,
              ID3D12Resource* source, D3D12_RESOURCE_STATES sourceState)
{
    Barrier(cmdList, target, targetState, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(cmdList, source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);

    cmdList->CopyResource(target, source);

    Barrier(cmdList, source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState);
    Barrier(cmdList, target, D3D12_RESOURCE_STATE_COPY_DEST, targetState);
}

// The result of the last warp (in COPY_SOURCE) into a DLSSG resource of the backbuffer's size
bool CopyResult(Host& host, ID3D12GraphicsCommandList* cmdList, ID3D12Resource* target,
                D3D12_RESOURCE_STATES targetState)
{
    auto result = host.reproject->GetSetBuffer();

    if (result == nullptr)
        return false;

    const auto resultDesc = result->GetDesc();
    const auto targetDesc = target->GetDesc();

    if (!SameSize(resultDesc, targetDesc) || !Reproject_Dx12::CopyCompatible(resultDesc.Format, targetDesc.Format))
    {
        LOG_WARN("Can't copy the reprojected frame into {}x{} {}, it is {}x{} {}", targetDesc.Width, targetDesc.Height,
                 magic_enum::enum_name(targetDesc.Format), resultDesc.Width, resultDesc.Height,
                 magic_enum::enum_name(resultDesc.Format));
        return false;
    }

    CopyInto(cmdList, target, targetState, result, D3D12_RESOURCE_STATE_COPY_SOURCE);
    return true;
}

// HUDLess into the next of the backbuffer sized buffers the providers get as DLSSG.Backbuffer
ID3D12Resource* FillClean(Host& host, ID3D12GraphicsCommandList* cmdList)
{
    const auto backbufferDesc = host.backbuffer->GetDesc();
    const auto hudlessDesc = host.hudless->GetDesc();

    // A format CopyResource can't convert goes through a shader, which needs a UAV
    const bool copy = Reproject_Dx12::CopyCompatible(backbufferDesc.Format, hudlessDesc.Format);
    const auto flags = copy ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (flags != host.cleanFlags)
    {
        ReleaseClean(host);
        host.cleanFlags = flags;
    }

    host.cleanIndex = 1 - host.cleanIndex;
    auto& clean = host.clean[host.cleanIndex];

    // Recreated when the backbuffer's size or format changes, a list in flight can still use the old one
    if (clean != nullptr)
    {
        const auto cleanDesc = clean->GetDesc();

        if (!SameSize(cleanDesc, backbufferDesc) || cleanDesc.Format != backbufferDesc.Format)
            DeferredRelease::Release(clean);
    }

    if (clean == nullptr)
    {
        auto desc = CD3DX12_RESOURCE_DESC::Tex2D(backbufferDesc.Format, backbufferDesc.Width, backbufferDesc.Height, 1,
                                                 1, 1, 0, flags);
        auto heapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);

        if (auto result = host.device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc, BackbufferState,
                                                               nullptr, IID_PPV_ARGS(&clean));
            result != S_OK)
        {
            LOG_ERROR("Reprojection over Nvngx FG: CreateCommittedResource error {:X}", (unsigned long) result);
            clean = nullptr;
            return nullptr;
        }

        clean->SetName(L"NvngxReprojection_Hudless");
    }

    if (copy)
    {
        CopyInto(cmdList, clean, BackbufferState, host.hudless, InputState);
        return clean;
    }

    if (host.convert == nullptr || !host.convert->IsFormatCompatible(backbufferDesc.Format))
        host.convert = std::make_unique<FT_Dx12>("NvngxReprojection_Convert", host.device, backbufferDesc.Format);

    if (!host.convert->IsInit())
        return nullptr;

    Barrier(cmdList, clean, BackbufferState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Barrier(cmdList, host.hudless, InputState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    const bool converted = host.convert->Dispatch(cmdList, host.hudless, clean);

    Barrier(cmdList, host.hudless, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, InputState);
    Barrier(cmdList, clean, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, BackbufferState);

    return converted ? clean : nullptr;
}

// Empty when the resources of the set fit the warp, otherwise why they don't
std::string CheckResources(Host& host, NVSDK_NGX_Parameter* parameters, ID3D12Resource* outputInterpolated)
{
    if (host.backbuffer == nullptr)
        return "no DLSSG.Backbuffer";

    if (host.hudless == nullptr)
        return "no DLSSG.HUDLess, the game or the FG input doesn't give a hudless image";

    if (host.depth == nullptr)
        return "no DLSSG.Depth";

    if (outputInterpolated == nullptr)
        return "no DLSSG.OutputInterpolated";

    const auto backbufferDesc = host.backbuffer->GetDesc();
    const auto hudlessDesc = host.hudless->GetDesc();

    if (backbufferDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || backbufferDesc.SampleDesc.Count != 1)
        return "the backbuffer isn't a plain 2D texture";

    if (!SameSize(backbufferDesc, hudlessDesc))
    {
        return std::format("the hudless image is {}x{}, the backbuffer {}x{}", hudlessDesc.Width, hudlessDesc.Height,
                           backbufferDesc.Width, backbufferDesc.Height);
    }

    // The warp covers the whole backbuffer
    const auto subrectWidth = GetParameter<uint32_t>(parameters, "DLSSG.BackbufferSubrectWidth");
    const auto subrectHeight = GetParameter<uint32_t>(parameters, "DLSSG.BackbufferSubrectHeight");

    if (GetParameter<uint32_t>(parameters, "DLSSG.BackbufferSubrectBaseX") != 0 ||
        GetParameter<uint32_t>(parameters, "DLSSG.BackbufferSubrectBaseY") != 0 ||
        (subrectWidth != 0 && subrectWidth != backbufferDesc.Width) ||
        (subrectHeight != 0 && subrectHeight != backbufferDesc.Height))
    {
        return "the frames are generated for a part of the backbuffer only";
    }

    if (GetParameter<uint32_t>(parameters, "DLSSG.DepthSubrectBaseX") != 0 ||
        GetParameter<uint32_t>(parameters, "DLSSG.DepthSubrectBaseY") != 0)
    {
        return "the depth doesn't start at the corner of its texture";
    }

    for (auto output : { outputInterpolated, host.outputReal })
    {
        if (output == nullptr)
            continue;

        const auto outputDesc = output->GetDesc();

        if (!SameSize(outputDesc, backbufferDesc) ||
            !Reproject_Dx12::CopyCompatible(outputDesc.Format, backbufferDesc.Format))
        {
            return std::format("an output is {}x{} {}, the backbuffer {}x{} {}", outputDesc.Width, outputDesc.Height,
                               magic_enum::enum_name(outputDesc.Format), backbufferDesc.Width, backbufferDesc.Height,
                               magic_enum::enum_name(backbufferDesc.Format));
        }
    }

    return {};
}

// Lets the follow-up lists be tried again, with none left over that wait for a list that never runs
void ForgetLostSets(Host& host)
{
    if (host.lostSets == 0)
        return;

    host.followUps.reset();
    host.lostSets = 0;
}

// Whether the passes for a provider that writes its outputs later still reach the frames, checked when a list is about
// to get the first evaluate of a set
bool FollowUpsRun(Host& host, ID3D12GraphicsCommandList* cmdList)
{
    if (host.lostSets >= MaxLostSets)
        return false;

    if (FollowUpLists_Dx12::Drop(cmdList) == 0)
    {
        host.lostSets = 0;
        return true;
    }

    host.lostSets++;
    LOG_WARN("Reprojection over Nvngx FG: the previous set's command list wasn't seen being executed, {} of {}",
             host.lostSets, MaxLostSets);

    return host.lostSets < MaxLostSets;
}

// First evaluate of a set: sets up the rendered frame's warp and hands the providers the image without UI
void StartSet(Host& host, ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* parameters, uint32_t count,
              bool historyReset, bool outputsWrittenLater)
{
    host.inSet = false;
    host.warping = false;
    host.count = count;
    host.lastIndex = 0;

    const int64_t nowUs = camerawait::NowUs();
    host.blendFromPrevious =
        host.previousShown && !historyReset && host.lastSetUs != 0 && nowUs - host.lastSetUs < SetGapUs;
    host.previousShown = false;
    host.lastSetUs = nowUs;

    host.backbuffer = GetResource(parameters, "DLSSG.Backbuffer");
    host.hudless = GetResource(parameters, "DLSSG.HUDLess");
    host.depth = GetResource(parameters, "DLSSG.Depth");
    host.velocity = GetResource(parameters, "DLSSG.MVecs");
    host.outputReal = GetResource(parameters, "DLSSG.OutputReal");

    if (auto reason = CheckResources(host, parameters, GetResource(parameters, "DLSSG.OutputInterpolated"));
        !reason.empty())
    {
        NotFollowed(host, reason);
        return;
    }

    // The passes run on this list, their objects must be from the same device
    Microsoft::WRL::ComPtr<ID3D12Device> device;

    if (cmdList->GetDevice(IID_PPV_ARGS(&device)) != S_OK || device == nullptr)
    {
        NotFollowed(host, "no device");
        return;
    }

    if (device.Get() != host.device)
    {
        if (host.device != nullptr)
            LOG_INFO("Reprojection over Nvngx FG: new device, starts over");

        ReleaseAll(host);
        host.device = device.Get();
        host.blendFromPrevious = false;
    }

    if (host.reproject == nullptr)
        host.reproject = std::make_unique<Reproject_Dx12>("Reproject", host.device);

    if (!host.reproject->IsInit())
    {
        NotFollowed(host, "the reprojection shaders couldn't be set up");
        return;
    }

    const auto backbufferDesc = host.backbuffer->GetDesc();

    // Its transform was for an image of another size
    if (!SameSize(backbufferDesc, host.lastBackbufferDesc) || backbufferDesc.Format != host.lastBackbufferDesc.Format)
    {
        host.blendFromPrevious = false;
        host.lastBackbufferDesc = backbufferDesc;
    }

    const bool reset = GetParameter<uint32_t>(parameters, "DLSSG.Reset") != 0 || historyReset;

    if (reset)
        host.blendFromPrevious = false;

    const float vFov = VerticalFov(parameters);

    if (vFov <= 0.0f)
    {
        NotFollowed(host, "no field of view in DLSSG.CameraViewToClip or DLSSG.CameraFOV");
        return;
    }

    UeCamera::OnReprojectionFrame();

    FilloutData data {};
    data.diffThreshold = 0.01f;
    data.screenWidth = static_cast<uint32_t>(backbufferDesc.Width);
    data.screenHeight = backbufferDesc.Height;
    data.invertedDepth = GetParameter<uint32_t>(parameters, "DLSSG.DepthInverted") != 0;
    data.cameraVFov = vFov;

    data.cameraAspectRatio = GetParameter<float>(parameters, "DLSSG.CameraAspectRatio");

    if (!(data.cameraAspectRatio > 0.0f) || !std::isfinite(data.cameraAspectRatio))
        data.cameraAspectRatio = (float) backbufferDesc.Width / (float) backbufferDesc.Height;

    GetVector(parameters, "DLSSG.CameraPos", data.cameraPosition);
    GetVector(parameters, "DLSSG.CameraUp", data.cameraUp);
    GetVector(parameters, "DLSSG.CameraRight", data.cameraRight);
    GetVector(parameters, "DLSSG.CameraFwd", data.cameraForward);
    data.cameraNear = GetParameter<float>(parameters, "DLSSG.CameraNear");
    data.cameraFar = GetParameter<float>(parameters, "DLSSG.CameraFar");

    data.hasPrevCamera = host.hasPrevious;
    std::memcpy(data.cameraPrevForward, host.hasPrevious ? host.prevForward : data.cameraForward, sizeof(float) * 3);
    std::memcpy(data.cameraPrevUp, host.hasPrevious ? host.prevUp : data.cameraUp, sizeof(float) * 3);
    std::memcpy(data.cameraPrevRight, host.hasPrevious ? host.prevRight : data.cameraRight, sizeof(float) * 3);
    std::memcpy(data.cameraPrevPosition, host.hasPrevious ? host.prevPosition : data.cameraPosition, sizeof(float) * 3);

    // The mouse deltas are kept by the frame ids of the simulation start markers. An FG output has the presented
    // frame's id like the standalone reprojection, without one the game's present start marker gives it
    std::string frameSource;
    bool mouseValid = true;

    if (auto fg = State::Instance().CurrentFG(); fg != nullptr)
    {
        data.frameId = fg->FrameCount();
        frameSource = "the frame generation output";
    }
    else if (const auto presentFrame = InputCollection::getInstance().lastPresentFrameId(); presentFrame != 0)
    {
        data.frameId = presentFrame;
        frameSource = "the present start marker";
    }
    else
    {
        data.frameId = ++host.ownFrameId;
        frameSource = "nothing, no present start marker, the mouse can't be followed";
        mouseValid = false;
    }

    if (frameSource != host.lastFrameSource)
    {
        LOG_INFO("Reprojection over Nvngx FG: frame ids from {}", frameSource);
        host.lastFrameSource = frameSource;
    }

    auto& input = InputCollection::getInstance();

    if (mouseValid)
    {
        const auto sinceSim = input.readDeltaSinceSim(data.frameId);
        data.mouseDeltaSinceSim = sinceSim;
        data.mouseDeltaSimToSim = input.readSimsDelta(data.frameId);
        data.simStartMouse = input.readCumulativeAtSim(data.frameId);
        data.lateLatch = Config::Instance()->ReprojectionLateLatch.value_or_default();

        if (sinceSim.startTimestampNs != 0)
            host.timeSinceSimNs = Util::GetTimestamp() - sinceSim.startTimestampNs;
    }

    data.reset = reset;

    // The depth is used from its corner, its subrect size is what holds the frame
    const auto depthDesc = host.depth->GetDesc();
    data.depthWidth = GetParameter<uint32_t>(parameters, "DLSSG.DepthSubrectWidth");
    data.depthHeight = GetParameter<uint32_t>(parameters, "DLSSG.DepthSubrectHeight");

    if (data.depthWidth == 0 || data.depthHeight == 0 || data.depthWidth > depthDesc.Width ||
        data.depthHeight > depthDesc.Height)
    {
        data.depthWidth = static_cast<uint32_t>(depthDesc.Width);
        data.depthHeight = depthDesc.Height;
    }

    if (host.velocity != nullptr)
    {
        const auto mvDesc = host.velocity->GetDesc();
        data.hasMotionVectors = true;
        data.mvWidth = GetParameter<uint32_t>(parameters, "DLSSG.MVecsSubrectWidth");
        data.mvHeight = GetParameter<uint32_t>(parameters, "DLSSG.MVecsSubrectHeight");

        if (data.mvWidth == 0 || data.mvHeight == 0)
        {
            data.mvWidth = static_cast<uint32_t>(mvDesc.Width);
            data.mvHeight = mvDesc.Height;
        }

        // The scale to pixels of the motion vector texture, see FlipMeterFG_Dx12::SetFrameParameters
        data.mvScaleX = GetParameter<float>(parameters, "DLSSG.MvecScaleX");
        data.mvScaleY = GetParameter<float>(parameters, "DLSSG.MvecScaleY");
    }

    // Whoever gave the camera published it already (IFGFeature::PublishRenderedCamera), the evaluate only has its
    // values. Not found: no game camera for this frame, the mouse still works
    // The position to compare with the published cameras comes with it, the game's own may not follow the camera
    data.renderedCameraSeq =
        CameraLatch::getInstance().renderedSeq(data.cameraPosition, data.cameraForward, data.cameraPosition);

    if (!host.hasPrevious)
        std::memcpy(data.cameraPrevPosition, data.cameraPosition, sizeof(data.cameraPrevPosition));

    // A newer camera can still come. The latch reads it when the GPU runs it, so the queue that presents waits for it
    // where there is one on this device, the evaluate itself otherwise
    bool cameraHeld = false;
    ID3D12CommandQueue* queue = State::Instance().currentCommandQueue;

    if (queue != nullptr)
    {
        ID3D12Device* queueDevice = nullptr;

        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&queueDevice))) || queueDevice != host.device)
            queue = nullptr;

        if (queueDevice != nullptr)
            queueDevice->Release();
    }

    if (queue == nullptr)
    {
        host.reproject->WaitForNewerCamera(data.renderedCameraSeq);
    }
    else if (host.reproject->WantsGameCamera())
    {
        if (host.cameraGate == nullptr)
            host.cameraGate = std::make_unique<CameraGate_Dx12>(host.device);

        cameraHeld = host.cameraGate->Hold(queue, data.renderedCameraSeq, Reproject::CameraWaitConfigMs());
    }

    data.newestCameraSeq = CameraLatch::getInstance().newestSeq();

    // The warp is set up for the camera the GPU waits for, without it the latch pass leaves the frame as it is
    if (cameraHeld && !camerawait::Newer(data.newestCameraSeq, data.renderedCameraSeq))
        data.newestCameraSeq = camerawait::Next(data.renderedCameraSeq);

    // A set of several frames latches again for its later ones, what counts is what they got
    if (count > 1 && host.blendFromPrevious)
        data.newerCameraSeen = host.newerSeenLate;

    host.renderedSeq = data.renderedCameraSeq;
    host.cameraHeld = cameraHeld;
    host.newerSeenLate = -1;

    host.params = {};
    host.reproject->FilloutStruct(data, host.params);
    CameraScan::OnReprojectionFrame(host.reproject->WantsGameCamera(), host.reproject->NewerCameraReliable());

    std::memcpy(host.prevPosition, data.cameraPosition, sizeof(host.prevPosition));
    std::memcpy(host.prevUp, data.cameraUp, sizeof(host.prevUp));
    std::memcpy(host.prevRight, data.cameraRight, sizeof(host.prevRight));
    std::memcpy(host.prevForward, data.cameraForward, sizeof(host.prevForward));
    host.hasPrevious = true;

    // The analysis passes run also while paused, the 3rd person detection needs the statistics to see it end
    host.inSet = true;
    host.warping = !host.reproject->IsBypassed();
    host.lastReason.clear();

    if (host.warping)
    {
        auto clean = FillClean(host, cmdList);

        if (clean == nullptr)
        {
            host.warping = false;
            NotFollowed(host, std::format("the hudless image ({}) can't be converted to the backbuffer format ({})",
                                          magic_enum::enum_name(host.hudless->GetDesc().Format),
                                          magic_enum::enum_name(backbufferDesc.Format)));
        }
    }

    host.reprojectionActive = host.warping;

    const auto hudlessDesc = host.hudless->GetDesc();
    const auto setup = std::format(
        "backbuffer {}x{} {}, hudless {}, depth {}x{} {} (used {}x{}), motion vectors {}, rendered frame goes into {}, "
        "the passes run {}",
        backbufferDesc.Width, backbufferDesc.Height, magic_enum::enum_name(backbufferDesc.Format),
        magic_enum::enum_name(hudlessDesc.Format), depthDesc.Width, depthDesc.Height,
        magic_enum::enum_name(depthDesc.Format), data.depthWidth, data.depthHeight,
        host.velocity != nullptr ? std::format("{}x{}", data.mvWidth, data.mvHeight) : std::string("none"),
        host.outputReal != nullptr ? "DLSSG.OutputReal" : "DLSSG.Backbuffer",
        outputsWrittenLater ? "after the provider's own command list" : "on the command list of the evaluate");

    if (setup != host.lastSetup)
    {
        LOG_INFO("Reprojection over Nvngx FG: {}", setup);
        host.lastSetup = setup;
    }

    LOG_DEBUG("Set of {}: frame {}, camera {} newest {}, mode {}, {}, blend from the previous one: {}", count,
              data.frameId, data.renderedCameraSeq, data.newestCameraSeq,
              magic_enum::enum_name(host.reproject->ActiveMode()), host.warping ? "warped" : "passed through",
              host.blendFromPrevious);
}
} // namespace

bool NvngxReprojection_Dx12::Enabled()
{
    return Config::Instance()->FGReprojectionEnabled.value_or_default() &&
           State::Instance().activeFgOutput != FGOutput::Reprojection;
}

bool NvngxReprojection_Dx12::WantsRenderedCameras()
{
    const auto& state = State::Instance();
    return Enabled() && state.activeFgInput == FGInput::NvngxFG && state.CurrentFG() == nullptr;
}

NvngxReprojection_Dx12::Evaluate::Evaluate(ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* parameters,
                                           uint32_t frameIndex, bool historyReset, bool interpolationTime,
                                           bool outputsWrittenLater, bool allowed)
    : _cmdList(cmdList), _parameters(parameters), _frameIndex(frameIndex), _interpolationTime(interpolationTime),
      _outputsWrittenLater(outputsWrittenLater)
{
    auto& host = GetHost();

    // Turned on and off between sets, a set in progress is finished
    if (!allowed || cmdList == nullptr || parameters == nullptr || (!Enabled() && !host.engaged))
        return;

    _lock = std::unique_lock(host.mutex);
    host.lastEvaluateUs = camerawait::NowUs();

    uint32_t count = std::max(GetParameter<uint32_t>(parameters, "DLSSG.MultiFrameCount", 1u), 1u);

    if (frameIndex == 1)
    {
        if (!Enabled())
        {
            host.inSet = false;
            host.previousShown = false;
            host.reprojectionActive = false;
            host.engaged = false;
            ForgetLostSets(host);
            _lock.unlock();
            return;
        }

        host.engaged = true;

        if (!outputsWrittenLater)
            ForgetLostSets(host);

        if (!outputsWrittenLater || FollowUpsRun(host, cmdList))
        {
            StartSet(host, cmdList, parameters, count, historyReset, outputsWrittenLater);
        }
        else
        {
            // The provider's frames would be shown without UI
            host.inSet = false;
            NotFollowed(host, "nothing can be run after the provider writes its frames");
        }
    }
    else if (host.inSet && (frameIndex != host.lastIndex + 1 || count != host.count))
    {
        LOG_DEBUG("Evaluate {} of {} doesn't follow {} of {}, the set isn't warped", frameIndex, count, host.lastIndex,
                  host.count);
        host.inSet = false;
        host.previousShown = false;
    }

    if (!host.inSet)
    {
        _lock.unlock();
        return;
    }

    host.lastIndex = frameIndex;

    if (host.warping)
    {
        _backbuffer = GetResource(parameters, "DLSSG.Backbuffer");
        _ui = GetResource(parameters, "DLSSG.UI");

        // The provider generates from the image without UI, a UI image would be put back over it
        parameters->Set("DLSSG.Backbuffer", host.clean[host.cleanIndex]);
        parameters->Set("DLSSG.UI", (ID3D12Resource*) nullptr);
        _swapped = true;
    }
}

void NvngxReprojection_Dx12::Evaluate::Restore()
{
    if (!_swapped)
        return;

    _parameters->Set("DLSSG.Backbuffer", _backbuffer);
    _parameters->Set("DLSSG.UI", _ui);
    _swapped = false;
}

void NvngxReprojection_Dx12::Evaluate::Done(bool evaluated, bool succeeded)
{
    const bool providerGotClean = _swapped && evaluated;
    Restore();

    if (!_lock.owns_lock())
        return;

    auto& host = GetHost();

    if (!host.inSet || host.reproject == nullptr)
        return;

    // While nothing is warped the passes only read the inputs, which are there on the evaluate's list
    if (!_outputsWrittenLater || !host.warping)
    {
        Record(_cmdList, providerGotClean, succeeded);
        return;
    }

    if (host.followUps == nullptr)
        host.followUps = std::make_unique<FollowUpLists_Dx12>(host.device);

    auto followUp = host.followUps->Begin(_cmdList);

    if (followUp == nullptr)
    {
        host.lostSets = MaxLostSets;
        host.inSet = false;
        host.previousShown = false;
        return;
    }

    // Where the rendered frame goes doesn't change within a set, the generated ones can each have their own output
    const FollowUpLists_Dx12::Resource resources[] = {
        { host.backbuffer, BackbufferState }, { host.hudless, InputState },
        { host.depth, InputState },           { host.velocity, InputState },
        { host.outputReal, OutputState },     { GetResource(_parameters, "DLSSG.OutputInterpolated"), OutputState },
    };

    Record(followUp, providerGotClean, succeeded);

    if (!host.followUps->End(resources))
    {
        host.lostSets = MaxLostSets;
        host.inSet = false;
        host.previousShown = false;
    }
}

void NvngxReprojection_Dx12::Evaluate::Record(ID3D12GraphicsCommandList* cmdList, bool providerGotClean, bool succeeded)
{
    auto& host = GetHost();

    // The rendered frame's analysis and latch, before the first generated frame is warped
    if (_frameIndex == 1)
    {
        if (!host.reproject->PrepareSet(cmdList, host.params, host.backbuffer, BackbufferState, host.hudless,
                                        InputState, host.depth, InputState, host.velocity, InputState))
        {
            LOG_WARN("Reprojection over Nvngx FG: the rendered frame's passes failed, the set isn't warped");
            // The rest of the set is generated from the image with UI again
            host.warping = false;
            host.reprojectionActive = false;
        }
    }

    // The first frame of the set has the transform PrepareSet latched just now
    if (host.warping && _frameIndex > 1 &&
        !host.reproject->LatchSet(cmdList, host.params, host.backbuffer, BackbufferState, host.hudless, InputState,
                                  host.depth, InputState))
    {
        LOG_WARN("Reprojection over Nvngx FG: frame {} of {} keeps the transform latched before it", _frameIndex,
                 host.count);
    }

    if (host.warping && providerGotClean && succeeded)
    {
        // The flip meter gives each generated frame its own buffer
        auto output = GetResource(_parameters, "DLSSG.OutputInterpolated");

        // The provider's own index and count, Nvngx_FG can give it fewer frames than the caller asks for
        const auto providerIndex = GetParameter<uint32_t>(_parameters, "DLSSG.MultiFrameIndex", _frameIndex);
        const auto providerCount = GetParameter<uint32_t>(_parameters, "DLSSG.MultiFrameCount", host.count);
        float t = (float) providerIndex / (float) (providerCount + 1);
        const char* tSource = "index";

        if (_interpolationTime)
        {
            const float time = GetParameter<float>(_parameters, "FrameInterpolation.InterpolationTime");

            if (time > 0.0f && time < 1.0f)
            {
                t = time;
                tSource = "FrameInterpolation.InterpolationTime";
            }
        }

        if (output != nullptr &&
            host.reproject->WarpGenerated(cmdList, host.params, t, host.blendFromPrevious, output, OutputState,
                                          host.backbuffer, BackbufferState, host.hudless, InputState, host.depth,
                                          InputState) &&
            CopyResult(host, cmdList, output, OutputState))
        {
            LOG_DEBUG("Generated frame {} of {} ({} of {} for the provider) warped at {:.3f} from the {}", _frameIndex,
                      host.count, providerIndex, providerCount, t, tSource);
        }
        else
        {
            LOG_WARN("Reprojection over Nvngx FG: generated frame {} of {} wasn't warped", _frameIndex, host.count);
        }
    }

    if (_frameIndex != host.count)
    {
        // A provider that fills DLSSG.OutputReal copied the image without UI there. Should the set end early, the
        // rendered frame is shown from it, so it gets the UI back after every evaluate
        if (providerGotClean && host.outputReal != nullptr)
            CopyInto(cmdList, host.outputReal, OutputState, host.backbuffer, BackbufferState);

        return;
    }

    // All the evaluates of a set can be recorded at once, before a camera the GPU waits for has come. It counts like in
    // StartSet, a camera that keeps missing the wait ends the waiting
    if (host.count > 1 && host.renderedSeq != 0)
    {
        const bool newer =
            host.cameraHeld || camerawait::Newer(CameraLatch::getInstance().newestSeq(), host.renderedSeq);
        host.newerSeenLate = newer ? 1 : 0;
    }

    // The last evaluate of the set: the rendered frame goes where it is shown from
    auto target = host.outputReal != nullptr ? host.outputReal : host.backbuffer;
    auto targetState = host.outputReal != nullptr ? OutputState : BackbufferState;

    if (host.warping &&
        host.reproject->WarpReal(cmdList, host.params, host.backbuffer, BackbufferState, host.hudless, InputState,
                                 host.depth, InputState) &&
        CopyResult(host, cmdList, target, targetState))
    {
        host.previousShown = true;
    }
    else if (host.warping && host.outputReal != nullptr)
    {
        // The provider copied the image without UI there
        CopyInto(cmdList, host.outputReal, OutputState, host.backbuffer, BackbufferState);
    }

    host.inSet = false;
}

NvngxReprojection_Dx12::Evaluate::~Evaluate() { Restore(); }

void NvngxReprojection_Dx12::DeviceDestroyed(IUnknown* device)
{
    auto& host = GetHost();
    std::scoped_lock lock(host.mutex);

    if (device == nullptr || device != host.device)
        return;

    LOG_INFO("Reprojection over Nvngx FG: device destroyed");
    ReleaseAll(host);
}

void NvngxReprojection_Dx12::FeatureReleased()
{
    auto& host = GetHost();

    if (!host.engaged)
        return;

    std::scoped_lock lock(host.mutex);
    host.inSet = false;
    host.previousShown = false;
    host.reprojectionActive = false;
}

bool NvngxReprojection_Dx12::Available()
{
    const auto& state = State::Instance();

    return state.activeFgOutput != FGOutput::Reprojection && Nvngx_FG::Managed() &&
           (state.api == API::DX12 || state.swapchainApi == API::DX12);
}

bool NvngxReprojection_Dx12::IsRunning()
{
    return Enabled() && camerawait::NowUs() - GetHost().lastEvaluateUs.load() < 1'000'000;
}

bool NvngxReprojection_Dx12::IsReprojectionActive() { return IsRunning() && GetHost().reprojectionActive; }

const Reproject* NvngxReprojection_Dx12::GetReproject() { return GetHost().reproject.get(); }

uint64_t NvngxReprojection_Dx12::TimeSinceSimStartNs() { return GetHost().timeSinceSimNs; }
