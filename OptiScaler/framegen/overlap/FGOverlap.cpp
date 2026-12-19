#include "pch.h"
#include "FGOverlap.h"
#include "FGOverlapStreamlineHost_Dx12.h"

namespace
{
thread_local IFGOverlapHost* currentHost = nullptr;
}

FGOverlapMode FGOverlap::Mode() { return Config::Instance()->FGOverlap.value_or_default(); }

uint32_t FGOverlap::MaxFrames()
{
    return (uint32_t) std::max(Config::Instance()->FGOverlapMaxFrames.value_or_default(), 0);
}

IFGOverlapHost* FGOverlap::CurrentHost()
{
    return currentHost != nullptr ? currentHost : &FGOverlapStreamlineHost_Dx12::Instance();
}

FGOverlap::ScopedHost::ScopedHost(IFGOverlapHost* host)
{
    if (host == nullptr)
        return;

    _previous = currentHost;
    _set = true;
    currentHost = host;
}

FGOverlap::ScopedHost::~ScopedHost()
{
    if (_set)
        currentHost = _previous;
}

std::optional<uint32_t> FGOverlap::ReleaseAfter(FGOverlapMode mode, bool captured, bool onCaptureList, uint32_t count,
                                                uint32_t maxFrames)
{
    if (mode == FGOverlapMode::Off || !captured || count == 0)
        return std::nullopt;

    // Evaluate 1 holds the capture when it isn't on a capture list
    uint32_t release = mode == FGOverlapMode::AfterCapture && onCaptureList ? 0 : 1;

    // More generated frames beside the game's next frame cost frame rate in testing
    if (maxFrames > 0 && count > maxFrames)
        release = std::max(release, count - maxFrames);

    if (release >= count)
        return std::nullopt;

    return release;
}

const char* FGOverlap::TierName(FGOverlapTier tier)
{
    switch (tier)
    {
    case FGOverlapTier::Cooperative:
        return "Cooperative";
    case FGOverlapTier::Generic:
        return "Generic";
    default:
        return "No";
    }
}
