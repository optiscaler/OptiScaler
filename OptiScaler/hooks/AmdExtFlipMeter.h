#pragma once

// AMD driver flip metering ("Driver Frame Pacing") extension for DX12.
//
// Usage:
//   1. AmdExtD3DCreateInterface(device, IAmdExtD3DFactory), then its CreateInterface(realSwapChain, IAmdExtFlipMeter),
//      one flip meter per swapchain. With vkd3d-proton realSwapChain->GetDevice(IAmdExtFlipMeter) instead
//   2. GetCaps, then SetConfig with the mode to use while the swapchain is exclusive fullscreen or its window covers
//      the whole output, with mode Off otherwise, before a resize and before the release
//   3. Present on the flip meter right before every IDXGISwapChain::Present, for generated and real frames

#include <Unknwn.h>
#include <cstdint>

struct ID3D12Resource;

typedef HRESULT(__cdecl* PFN_AmdExtD3DCreateInterface)(IUnknown* pOuter, REFIID riid, void** ppvObject);

MIDL_INTERFACE("014937EC-9288-446F-A9AC-D75A8E3A984F")
IAmdExtD3DFactory : public IUnknown
{
  public:
    virtual HRESULT CreateInterface(IUnknown * pOuter, REFIID riid, void** ppvObject) = 0;
};

enum AmdExtFlipMeterMode : uint32_t
{
    AmdExtFlipMeterMode_Off = 0,
    // Later presents of a game frame are spaced by the last time between first presents, the first is never held
    AmdExtFlipMeterMode_FrameIndex = 1,
    // Every present goes to a slot of a schedule made from the average frame time, about 2 ms more latency
    AmdExtFlipMeterMode_Adaptive = 2,
    AmdExtFlipMeterMode_FixedRate = 3, // Not among the modes drivers support by default
};

// AmdExtFlipMeterCaps::supportedModes bits
enum AmdExtFlipMeterCapsBits : uint32_t
{
    AmdExtFlipMeterCaps_FrameIndex = 1u << 0,
    AmdExtFlipMeterCaps_Adaptive = 1u << 1,
    AmdExtFlipMeterCaps_FixedRate = 1u << 2,
    AmdExtFlipMeterCaps_DoNotEnable = 1u << 3, // Metering must stay off
    AmdExtFlipMeterCaps_Bit5 = 1u << 5,        // Goes to AmdExtFlipMeterConfig_Bit1
    AmdExtFlipMeterCaps_Bit6 = 1u << 6,        // Goes to AmdExtFlipMeterConfig_Bit2
    AmdExtFlipMeterCaps_HwFlipQueue = 1u << 7, // Goes to AmdExtFlipMeterConfig_AllowHwFlipQueue
};

// AmdExtFlipMeterConfig::flags bits
enum AmdExtFlipMeterConfigFlags : uint32_t
{
    AmdExtFlipMeterConfig_AllowHwFlipQueue = 1u << 0, // Without it the driver holds the flips with a timer
    AmdExtFlipMeterConfig_Bit1 = 1u << 1,
    AmdExtFlipMeterConfig_Bit2 = 1u << 2,
    AmdExtFlipMeterConfig_FlipHistory = 1u << 3, // Records the flips for GetFlipHistory
};

// AmdExtFlipMeterConfig::pacerType, who holds the flips. It's what was requested, the driver can still use its timer
// with the hardware flip queue.
enum AmdExtFlipMeterPacer : uint32_t
{
    AmdExtFlipMeterPacer_HwFlipQueue = 0,
    AmdExtFlipMeterPacer_DriverTimer = 1, // Holds one flip at a time
};

// Status fields, initialize them to NotAvailable before a call.
// Present reports on the flip before. S_OK means that flip was eligible for pacing, not that it was paced on time.
enum AmdExtFlipMeterStatus : uint32_t
{
    AmdExtFlipMeterStatus_Ok = 0,

    // SetConfig
    AmdExtFlipMeterStatus_Disabled = 4, // Pacing is disabled or not supported
    AmdExtFlipMeterStatus_TooManyGeneratedFrames = 5,
    AmdExtFlipMeterStatus_ModeNotSupported = 6,

    // Present: the window isn't flipped to the display as a fullscreen app, e.g. it's composed by DWM
    AmdExtFlipMeterStatus_WindowNotEligible = 7,

    // Present: the flip came without usable pacing info: no Present call for it, targetQpc 0, or framesLeft above the
    // configured generated frames or repeated within one presentId
    AmdExtFlipMeterStatus_NoPacingInfo = 8,

    // SetConfig: there is one session per adapter, another swapchain or app has it
    AmdExtFlipMeterStatus_NoFreeSession = 9,

    // Present: metering isn't configured (mode Off)
    AmdExtFlipMeterStatus_Retry = 10,

    // Present: nothing is known about the flips yet, e.g. right after SetConfig or a buffer resize, or the flips
    // aren't eligible with the window in the right state, e.g. with VSync forced in the driver's settings
    AmdExtFlipMeterStatus_NotAvailable = 11,
};

struct AmdExtFlipMeterCaps
{
    uint32_t supportedModes;     // AmdExtFlipMeterCapsBits, bit (mode - 1) = mode supported
    uint32_t maxGeneratedFrames; // Registry Gmx_DriverFramePacingMaxGenFrames in the adapter's driver key, default 1
    uint32_t flipHistorySize;    // Most flips GetFlipHistory can return, 0 without a history
    uint32_t status;             // AmdExtFlipMeterStatus
};
static_assert(sizeof(AmdExtFlipMeterCaps) == 0x10);

struct AmdExtFlipMeterConfig
{
    uint32_t mode;            // AmdExtFlipMeterMode
    uint32_t targetRate;      // Leave it 0
    uint32_t generatedFrames; // Generated frames per real frame, 1..maxGeneratedFrames
    uint32_t flags;           // AmdExtFlipMeterConfigFlags
    uint32_t pacerType;       // Out: AmdExtFlipMeterPacer
    uint32_t status;          // Out: AmdExtFlipMeterStatus
    uint32_t reserved18[10];
};
static_assert(sizeof(AmdExtFlipMeterConfig) == 0x40);

// AmdExtFlipMeterPresentInfo::flags bits
enum AmdExtFlipMeterPresentFlags : uint32_t
{
    // The frame doesn't continue the pacing of the ones before
    AmdExtFlipMeterPresent_Discontinuity = 1u << 1,
};

struct AmdExtFlipMeterPresentInfo
{
    // Count of the app's IDXGISwapChain::Present calls, same value for the generated and real frame of it
    uint64_t presentId;

    // QueryPerformanceCounter time this frame should be shown at. It has to be non zero, the driver paces by its own
    // schedule.
    uint64_t targetQpc;

    uint32_t frameTimeNs; // The app's frame time

    // Presents of the app frame still to come after this one: generatedFrames for the first generated frame down to 0
    // for the real one
    uint32_t framesLeft;
    uint32_t flags; // AmdExtFlipMeterPresentFlags
    uint32_t tag;   // The app's own, comes back in AmdExtFlipHistoryEntry
    uint64_t reserved20[4];
};
static_assert(sizeof(AmdExtFlipMeterPresentInfo) == 0x40);

// A flip that happened, times are QueryPerformanceCounter's
struct AmdExtFlipHistoryEntry
{
    uint64_t arrivalQpc;
    uint64_t unknown08;
    uint64_t flipQpc; // When it was shown
    uint64_t presentId;
    uint32_t holdQpc; // How long the driver meant to hold it from its arrival, 0 when it wasn't held
    uint32_t framesLeft;
    uint32_t superseded; // Bit 0: a later flip replaced it
    uint32_t tag;
    uint64_t reserved30[2];
};
static_assert(sizeof(AmdExtFlipHistoryEntry) == 0x40);

struct AmdExtFlipHistory
{
    uint32_t capacity; // Of entries
    uint32_t count;    // Out
    uint64_t total;    // Out: flips of the session so far
    AmdExtFlipHistoryEntry* entries;
};
static_assert(sizeof(AmdExtFlipHistory) == 0x18);

MIDL_INTERFACE("543820DD-06C9-4F7E-A3D0-CA260D794ADD")
IAmdExtFlipMeter : public IUnknown
{
  public:
    // index 0 and sizeof(AmdExtFlipMeterCaps)
    virtual HRESULT GetCaps(uint32_t index, AmdExtFlipMeterCaps* caps, uint32_t capsSize) = 0;

    // Writes back pacerType and status. Adaptive keeps the generated frames its session started with, only mode Off
    // ends the session.
    virtual HRESULT SetConfig(AmdExtFlipMeterConfig * config) = 0;

    virtual HRESULT GetConfig(AmdExtFlipMeterConfig * config) = 0;

    // Called for every swapchain present while mode != Off.
    // backBuffer is the swapchain's current back buffer (GetBuffer(GetCurrentBackBufferIndex())).
    // status is AmdExtFlipMeterStatus
    virtual HRESULT Present(ID3D12Resource * backBuffer, const AmdExtFlipMeterPresentInfo* info, uint32_t* status) = 0;

    // The flips since the previous call, newest first. A flip shows up once the next one is there. Fails while the
    // flips aren't eligible for pacing. Only with a flipHistorySize in the caps.
    virtual HRESULT GetFlipHistory(AmdExtFlipHistory * history) = 0;
};
