#include "pch.h"
#include "FGOverlapFlipMeterHost_Dx12.h"

FGOverlapFlipMeterHost_Dx12& FGOverlapFlipMeterHost_Dx12::Instance()
{
    // Never destroyed, the core may still point at it while the process exits
    static auto* instance = new FGOverlapFlipMeterHost_Dx12();
    return *instance;
}

void FGOverlapFlipMeterHost_Dx12::StartSet(ID3D12GraphicsCommandList* evaluateList,
                                           ID3D12GraphicsCommandList* captureList,
                                           ID3D12CommandAllocator* captureAllocator)
{
    EndSet();

    _evaluateList = evaluateList;
    _captureList = captureList;
    _captureAllocator = captureAllocator;
    _onFGQueue = captureList != nullptr;
    _planned = false;
    _plan = {};
    _evaluated = 0;
}

void FGOverlapFlipMeterHost_Dx12::EndSet()
{
    // Its commands aren't executed, the HUD copy in it is lost, which the core logged
    if (_captureOpen && _captureList != nullptr)
        _captureList->Close();

    _captureOpen = false;
    _onFGQueue = false;
    _evaluateList = nullptr;
    _captureList = nullptr;
    _captureAllocator = nullptr;
}

ID3D12GraphicsCommandList* FGOverlapFlipMeterHost_Dx12::BeginCapture(const FGOverlapSet& set)
{
    // A set on the game's queue has everything on the game's list already, and one per set
    if (_captureList == nullptr || _captureAllocator == nullptr || _captureOpen || set.evaluateList != _evaluateList)
        return nullptr;

    if (FAILED(_captureList->Reset(_captureAllocator, nullptr)))
    {
        LOG_ERROR("Flip Meter FG overlap: the capture list couldn't be reset");
        _captureList = nullptr;
        return nullptr;
    }

    _captureOpen = true;
    return _captureList;
}

void FGOverlapFlipMeterHost_Dx12::SetPlanned(const FGOverlapPlan& plan)
{
    if (plan.evaluateList != _evaluateList || _evaluateList == nullptr)
        return;

    _planned = true;
    _plan = plan;

    // The core closed it, or closing failed and plan.captureList is null: EndSet tries again
    if (plan.captureList != nullptr && plan.captureList == _captureList)
        _captureOpen = false;
}

const char* FGOverlapFlipMeterHost_Dx12::WhyNoRelease(const FGOverlapPlan& plan) const
{
    // A set on the game's queue gets no early release, whatever the core planned
    if (plan.evaluateList != _evaluateList || _evaluateList == nullptr || !_onFGQueue)
        return "the Flip Meter runs this set on the game's queue";

    return nullptr;
}

void FGOverlapFlipMeterHost_Dx12::Evaluated(const FGOverlapEvaluate& evaluate)
{
    if (evaluate.list == _evaluateList && _evaluateList != nullptr && evaluate.evaluated)
        _evaluated++;
}
