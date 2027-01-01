#include <pch.h>
#include "IFeature_Dx11.h"
#include <State.h>
#include <Util.h>
#include <misc/DeferredRelease.h>
#include <shaders/resource_copy/RC_Common.h>

#include <d3d11_1.h>

using Microsoft::WRL::ComPtr;

ID3D11Resource* IFeature_Dx11::MaskInput(ID3D11Resource* InResource)
{
    ComPtr<ID3D11Texture2D> texture;

    if (InResource == nullptr || InResource->QueryInterface(IID_PPV_ARGS(&texture)) != S_OK)
        return InResource;

    D3D11_TEXTURE2D_DESC desc {};
    texture->GetDesc(&desc);

    if (!RC_Formats::IsInteger(desc.Format))
        return InResource;

    WarnIntegerMask(desc.Format);
    return nullptr;
}

ID3D11Resource* IFeature_Dx11::SubrectInput(ID3D11DeviceContext* InContext, ID3D11Resource* InResource,
                                            SubrectSlot InSlot)
{
    const auto& rect = GetSubrect(InSlot);

    if (InResource == nullptr || !rect.HasOffset())
        return InResource;

    ComPtr<ID3D11Texture2D> texture;

    if (InResource->QueryInterface(IID_PPV_ARGS(&texture)) != S_OK)
        return InResource;

    D3D11_TEXTURE2D_DESC desc {};
    texture->GetDesc(&desc);

    if (!SubrectFits(InSlot, rect, desc.Width, desc.Height))
        return InResource;

    auto& copy = SubrectCopy[(size_t) InSlot];

    if (copy == nullptr)
        copy = std::make_unique<RC_Dx11>("Subrect Copy", Device, InSlot == SubrectSlot::Depth);

    if (!copy->IsInit() || !copy->CreateBufferResource(Device, InResource, rect.Width, rect.Height) ||
        !copy->Dispatch(InContext, texture.Get(), copy->Buffer(), rect.X, rect.Y, 0, 0, rect.Width, rect.Height))
    {
        return InResource;
    }

    _subrectCopied[(size_t) InSlot] = copy->Buffer();
    return copy->Buffer();
}

bool IFeature_Dx11::Init(ID3D11Device* InDevice, ID3D11DeviceContext* InContext, NVSDK_NGX_Parameter* InParameters)
{
    if (InDevice == nullptr)
    {
        LOG_ERROR("ID3D11Device is null!");
        return false;
    }

    if (InContext == nullptr)
    {
        LOG_ERROR("ID3D11DeviceContext is null!");
        return false;
    }

    Device = InDevice;
    DeviceContext = InContext;

    auto result = Util::RunWithStackHeadroom([&] { return InitInternal(InContext, InParameters); });

    if (result)
    {
        if (!Config::Instance()->OverlayMenu.value_or_default() && (Imgui == nullptr || Imgui.get() == nullptr))
            Imgui = std::make_unique<Menu_Dx11>(Util::GetProcessWindow(), InDevice);

        OutputScaler =
            std::make_unique<OS_Dx11>("Output Scaling", InDevice, (float) TargetWidth() / (float) DisplayWidth());
        RCAS = std::make_unique<RCAS_Dx11>("RCAS", InDevice);
        // DLSS/DLSSD take the bias mask as is
        if (GetUpscalerType() != Upscaler::DLSS && GetUpscalerType() != Upscaler::DLSSD)
            Bias = std::make_unique<Bias_Dx11>("Bias", InDevice);
        Magnifier = std::make_unique<Magnifier_Dx11>("Magnifier", InDevice);

        UpscalerTime = std::make_unique<GpuTime_Dx11>(InDevice);
    }

    return result;
}

bool IFeature_Dx11::Evaluate(ID3D11DeviceContext* InDeviceContext, NVSDK_NGX_Parameter* InParameters)
{
    // Frees deferred objects even when presents aren't hooked
    DeferredRelease::Collect();

    if (!IsInited())
    {
        LOG_ERROR("Not inited!");
        return false;
    }

    auto result = true;
    _subrectCopied = {};

    ComPtr<ID3D11ShaderResourceView> restoreSRVs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
    ComPtr<ID3D11SamplerState> restoreSamplerStates[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT] = {};
    ComPtr<ID3D11Buffer> restoreCBVs[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};
    ComPtr<ID3D11UnorderedAccessView> restoreUAVs[D3D11_1_UAV_SLOT_COUNT] = {};
    ComPtr<ID3D11RenderTargetView> restoreRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11RenderTargetView* rawRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ComPtr<ID3D11DepthStencilView> restoreDSV = nullptr;
    ComPtr<ID3D11ComputeShader> restoreCS = nullptr;
    constexpr UINT maxClassInstances = 256; // CSSetShader limit
    ComPtr<ID3D11ClassInstance> restoreClassInstances[maxClassInstances] = {};
    ID3D11ClassInstance* rawClassInstances[maxClassInstances] = {};
    UINT classInstanceCount = maxClassInstances;
    ComPtr<ID3D11DeviceContext1> context1;
    InDeviceContext->QueryInterface(IID_PPV_ARGS(context1.GetAddressOf()));
    ID3D11Buffer* rawCBVs[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};
    UINT cbOffsets[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};
    UINT cbCounts[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};

    // Feature level 11.0 has 8 UAV slots, the others are invalid calls there
    const UINT uavSlots =
        Device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;

    // backup compute shader resources
    InDeviceContext->CSGetShader(restoreCS.GetAddressOf(), rawClassInstances, &classInstanceCount);
    for (UINT i = 0; i < classInstanceCount; i++)
        restoreClassInstances[i].Attach(rawClassInstances[i]);

    for (UINT i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; i++)
    {
        InDeviceContext->CSGetShaderResources(i, 1, restoreSRVs[i].GetAddressOf());
    }

    for (UINT i = 0; i < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT; i++)
    {
        InDeviceContext->CSGetSamplers(i, 1, restoreSamplerStates[i].GetAddressOf());
    }

    // D3D11.1 subranges are part of the binding, not part of the buffer itself.
    if (context1 != nullptr)
        context1->CSGetConstantBuffers1(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT, rawCBVs, cbOffsets,
                                        cbCounts);
    else
        InDeviceContext->CSGetConstantBuffers(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT, rawCBVs);

    for (UINT i = 0; i < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT; i++)
        restoreCBVs[i].Attach(rawCBVs[i]);

    for (UINT i = 0; i < uavSlots; i++)
    {
        InDeviceContext->CSGetUnorderedAccessViews(i, 1, restoreUAVs[i].GetAddressOf());
    }

    InDeviceContext->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rawRTVs, restoreDSV.GetAddressOf());

    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
    {
        restoreRTVs[i].Attach(rawRTVs[i]);
    }

    // Unbind RenderTargets
    ID3D11RenderTargetView* nullRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    InDeviceContext->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, nullRTVs, nullptr);

    // D3D11 drops an SRV whose resource is still bound as a UAV, our passes read the game's textures
    ID3D11UnorderedAccessView* nullUAVs[D3D11_1_UAV_SLOT_COUNT] = {};
    InDeviceContext->CSSetUnorderedAccessViews(0, uavSlots, nullUAVs, nullptr);

    if (Config::Instance()->OverrideSharpness.value_or_default())
        _sharpness = Config::Instance()->Sharpness.value_or_default();
    else
        _sharpness = GetSharpness(InParameters);

    if (_sharpness > 1.0f)
        _sharpness = 1.0f;

    // Those upcalers don't have their own sharpness so always need to use RCAS when sharpness is set
    auto upscaler = GetUpscalerType();
    bool useRcas = upscaler == Upscaler::XeSS ||
                   (upscaler == Upscaler::DLSS && Version() >= feature_version(2, 5, 1)) || upscaler == Upscaler::DLSSD;

    if (!useRcas)
        useRcas = Config::Instance()->RcasEnabled.value_or_default();

#ifdef OPTI_LIMITER_TEST
    if (useRcas)
        _sharpness = RCAS_Common::LimiterSharpness(_sharpness);
#endif

    if (_sharpness == 0.0f && !RCAS_Common::TextureBoostActive())
        useRcas = false;

    // Need RCAS for MAS
    if (!useRcas && (Config::Instance()->MotionSharpnessEnabled.value_or_default() &&
                     Config::Instance()->MotionSharpness.value_or_default() > 0.0f))
    {
        useRcas = true;
    }

    if (!RCAS->IsInit())
        useRcas = false;

    bool useOutputScaling = (Config::Instance()->OutputScalingEnabled.value_or_default() &&
                             (LowResMV() || RenderWidth() == DisplayWidth())) ||
                            TargetWidth() != DisplayWidth() || TargetHeight() != DisplayHeight();

    if (!OutputScaler->IsInit())
        useOutputScaling = false;

    ID3D11Resource* paramOutput = nullptr;
    ID3D11Resource* paramMotion = nullptr;
    ID3D11Resource* paramDepth = nullptr;

    InParameters->Get(NVSDK_NGX_Parameter_Output, &paramOutput);
    InParameters->Get(NVSDK_NGX_Parameter_MotionVectors, &paramMotion);
    InParameters->Get(NVSDK_NGX_Parameter_Depth, &paramDepth);

    // The output base is needed before EvaluateInternal, which reads them again with this frame's render size.
    // Kept as a copy, the backend reads the zeroed base when we place the output.
    ReadSubrects(InParameters);
    const Subrect outputRect = GetSubrect(SubrectSlot::Output);
    bool placeOutput = false;

    // Order is important as that's the order of shader dispatch
    std::vector<ShaderPass> pipeline;

    if (useOutputScaling)
    {
        pipeline.push_back(
            { // Setup
              [&](ID3D11Resource* nextOutput) -> ID3D11Resource*
              {
                  if (OutputScaler->CreateBufferResource(Device, nextOutput, TargetWidth(), TargetHeight()))
                  {
                      return OutputScaler->Buffer();
                  }
                  return nullptr;
              },

              // Dispatch
              [&](ID3D11Resource* input, ID3D11Resource* output) -> bool
              {
                  LOG_DEBUG("Scaling output...");

                  if (!OutputScaler->Dispatch(Device, InDeviceContext, (ID3D11Texture2D*) input,
                                              (ID3D11Texture2D*) output))
                  {
                      Config::Instance()->OutputScalingEnabled.set_volatile_value(false);
                      State::Instance().changeBackend[Handle()->Id] = true;
                      return false;
                  }
                  return true;
              } });
    }

    // RCAS works on the view at (0, 0), reuse the backend's copies or crop for native subrect backends
    auto viewInput = [&](SubrectSlot slot, ID3D11Resource* resource)
    {
        auto copied = _subrectCopied[(size_t) slot];
        return copied != nullptr ? copied : SubrectInput(InDeviceContext, resource, slot);
    };

    _actualSharpness.reset();
    if (useRcas)
    {
        pipeline.push_back({ // Setup
                             [&](ID3D11Resource* nextOutput) -> ID3D11Resource*
                             {
                                 // Same checks as Dispatch, a skipped pass must not take over the output
                                 if (paramMotion && paramOutput && RCAS->CreateBufferResource(Device, nextOutput) &&
                                     RCAS->CanRender())
                                 {
                                     // Disable any built-in sharpness shaders
                                     InParameters->Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
                                     _actualSharpness = _sharpness;
                                     _sharpness = 0.0f;

                                     return RCAS->Buffer();
                                 }
                                 return nullptr;
                             },

                             // Dispatch
                             [&](ID3D11Resource* input, ID3D11Resource* output) -> bool
                             {
                                 if (!RCAS->CanRender() || !paramMotion || !paramOutput)
                                     return true;

                                 RcasConstants rcasConstants {};

                                 rcasConstants.Sharpness = _actualSharpness.value_or(_sharpness);
                                 rcasConstants.DepthIsLinear = DepthLinear();
                                 rcasConstants.DepthIsReversed = DepthInverted();
                                 rcasConstants.IsHdr = IsHdr();

                                 // Restore value
                                 _sharpness = _actualSharpness.value_or(_sharpness);
                                 _actualSharpness.reset();

                                 InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_X, &rcasConstants.MvScaleX);
                                 InParameters->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &rcasConstants.MvScaleY);

                                 float nearPlane = 0.0f;
                                 float farPlane = 0.0f;

                                 // We need camera near and far for DLSSD
                                 // We passthrough those values from the DLSSG params onto the upscaler's params
                                 if (InParameters->Get("DLSSG.CameraNear", &nearPlane) == NVSDK_NGX_Result_Success &&
                                     InParameters->Get("DLSSG.CameraFar", &farPlane) == NVSDK_NGX_Result_Success)
                                 {
                                     rcasConstants.CameraNear = nearPlane;
                                     rcasConstants.CameraFar = farPlane;
                                 }
                                 else
                                 {
                                     rcasConstants.CameraNear = Config::Instance()->FsrCameraNear.value_or_default();
                                     rcasConstants.CameraFar = Config::Instance()->FsrCameraFar.value_or_default();
                                 }

                                 auto motion = (ID3D11Texture2D*) viewInput(SubrectSlot::MV, paramMotion);
                                 auto depth = (ID3D11Texture2D*) viewInput(SubrectSlot::Depth, paramDepth);

                                 if (!RCAS->Dispatch(Device, InDeviceContext, (ID3D11Texture2D*) input, motion,
                                                     rcasConstants, (ID3D11Texture2D*) output, depth))
                                 {
                                     Config::Instance()->RcasEnabled.set_volatile_value(false);
                                     return false;
                                 }
                                 return true;
                             } });
    }

    if (Magnifier->ShouldRun())
    {
        pipeline.push_back({ // Setup
                             [&](ID3D11Resource* nextOutput) -> ID3D11Resource*
                             {
                                 // Same checks as Dispatch, a skipped pass must not take over the output
                                 if (paramMotion && paramOutput &&
                                     Magnifier->CreateBufferResource(Device, nextOutput) && Magnifier->CanRender())
                                     return Magnifier->Buffer();

                                 return nullptr;
                             },

                             // Dispatch
                             [&](ID3D11Resource* input, ID3D11Resource* output) -> bool
                             {
                                 if (!Magnifier->CanRender() || !paramMotion || !paramOutput)
                                     return true;

                                 return Magnifier->Dispatch(Device, InDeviceContext, (ID3D11Texture2D*) input,
                                                            (ID3D11Texture2D*) output);
                             } });
    }

    D3D11_TEXTURE2D_DESC outputDesc {};
    ComPtr<ID3D11Texture2D> outputTexture;

    if (paramOutput != nullptr && paramOutput->QueryInterface(IID_PPV_ARGS(&outputTexture)) == S_OK)
        outputTexture->GetDesc(&outputDesc);

    if (outputTexture && PlacesOutput(outputRect, !pipeline.empty()) &&
        SubrectFits(SubrectSlot::Output, outputRect, outputDesc.Width, outputDesc.Height))
    {
        auto& slotCopy = SubrectCopy[(size_t) SubrectSlot::Output];

        if (slotCopy == nullptr)
            slotCopy = std::make_unique<RC_Dx11>("Subrect Copy", Device);

        // By value, the lambdas run after this scope
        RC_Dx11* copy = slotCopy.get();

        if (copy->IsInit())
        {
            pipeline.push_back(
                { // Setup
                  [&, copy](ID3D11Resource* nextOutput) -> ID3D11Resource*
                  {
                      // Exact, output scaling and RCAS size their work by it
                      if (!copy->CreateBufferResource(Device, nextOutput, outputRect.Width, outputRect.Height, false))
                          return nullptr;

                      placeOutput = true;
                      return copy->Buffer();
                  },

                  // Dispatch
                  [&, copy](ID3D11Resource* input, ID3D11Resource* output) -> bool
                  {
                      return copy->Dispatch(InDeviceContext, (ID3D11Texture2D*) input, (ID3D11Texture2D*) output, 0, 0,
                                            outputRect.X, outputRect.Y, outputRect.Width, outputRect.Height);
                  } });
        }
    }

    // RCAS setup and DLSS zero the game's sharpness, restored after EvaluateInternal
    float originalSharpness = 0.0f;
    bool hasSharpness =
        InParameters->Get(NVSDK_NGX_Parameter_Sharpness, &originalSharpness) == NVSDK_NGX_Result_Success;

    // Iterate BACKWARDS to establish where each shader needs to pull its input from
    ID3D11Resource* currentTarget = paramOutput;
    for (auto it = pipeline.rbegin(); it != pipeline.rend(); ++it)
    {
        ID3D11Resource* requiredInput = it->Setup(currentTarget);
        if (requiredInput)
        {
            it->outputBuffer = currentTarget;
            it->inputBuffer = requiredInput;
            currentTarget = requiredInput; // Shift the target back for the next previous stage
        }
    }

    // Upscaler will write to the first active shader, or just output
    InParameters->Set(NVSDK_NGX_Parameter_Output, currentTarget);

    if (placeOutput)
        SetSubrectBase(InParameters, SubrectSlot::Output, 0, 0);

    UpscalerTime->Start(InDeviceContext);

    auto evalResult = EvaluateInternal(InDeviceContext, InParameters);

    UpscalerTime->End(InDeviceContext);

    InParameters->Set(NVSDK_NGX_Parameter_Output, paramOutput);

    if (placeOutput)
        SetSubrectBase(InParameters, SubrectSlot::Output, outputRect.X, outputRect.Y);

    if (hasSharpness)
        InParameters->Set(NVSDK_NGX_Parameter_Sharpness, originalSharpness);

    if (!evalResult)
        result = false;

    bool pipelineFailed = false;

    // Iterate FORWARDS to execute the shaders in the defined order
    for (auto& pass : pipeline)
    {
        if (pass.inputBuffer && pass.outputBuffer)
        {
            if (!pass.Dispatch(pass.inputBuffer, pass.outputBuffer))
            {
                pipelineFailed = true;
                break;
            }
        }
    }

    // imgui
    if (!pipelineFailed && !Config::Instance()->OverlayMenu.value_or_default() && _frameCount > 30)
    {
        if (Imgui != nullptr && Imgui.get() != nullptr)
        {
            if (Imgui->IsHandleDifferent())
            {
                Imgui.reset();
            }
            else
                Imgui->Render(InDeviceContext, paramOutput);
        }
        else
        {
            if (Imgui == nullptr || Imgui.get() == nullptr)
                Imgui = std::make_unique<Menu_Dx11>(GetForegroundWindow(), Device);
        }
    }

    // restore compute shader resources
    InDeviceContext->CSSetShader(restoreCS.Get(), classInstanceCount > 0 ? rawClassInstances : nullptr,
                                 classInstanceCount);

    for (UINT i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; i++)
    {
        auto raw = restoreSRVs[i].Get();
        InDeviceContext->CSSetShaderResources(i, 1, &raw);
    }

    for (UINT i = 0; i < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT; i++)
    {
        auto raw = restoreSamplerStates[i].Get();
        InDeviceContext->CSSetSamplers(i, 1, &raw);
    }

    if (context1 != nullptr)
        context1->CSSetConstantBuffers1(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT, rawCBVs, cbOffsets,
                                        cbCounts);
    else
        InDeviceContext->CSSetConstantBuffers(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT, rawCBVs);

    for (UINT i = 0; i < uavSlots; i++)
    {
        auto raw = restoreUAVs[i].Get();
        InDeviceContext->CSSetUnorderedAccessViews(i, 1, &raw, 0);
    }

    InDeviceContext->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rawRTVs, restoreDSV.Get());

    _frameCount++;

    return result;
}

std::optional<double> IFeature_Dx11::ReadUpscalerTime(void* deviceContextVoid)
{
    if (!UpscalerTime || !RCAS || !OutputScaler)
        return std::nullopt;

    auto* deviceContext = (ID3D11DeviceContext*) deviceContextVoid;

    lastUpscalerTime = UpscalerTime->ReadGpuTime(deviceContext);
    lastRcasTime = RCAS->ReadGpuTime(deviceContext);
    lastOutputScalingTime = OutputScaler->ReadGpuTime(deviceContext);

    return sumOpts(lastUpscalerTime, lastRcasTime, lastOutputScalingTime);
}

void IFeature_Dx11::ReadDetailedGpuTimes(void* deviceContextVoid, std::vector<DetailedGpuTime>& detailedGpuTimes)
{
    auto* deviceContext = (ID3D11DeviceContext*) deviceContextVoid;

    detailedGpuTimes.clear();

    // Do not call ReadGpuTime twice for shaders
    if (lastUpscalerTime)
        detailedGpuTimes.emplace_back(DetailedGpuTime { ShortName(), lastUpscalerTime.value(), true });

    if (lastRcasTime)
        detailedGpuTimes.emplace_back(DetailedGpuTime { RCAS->TimedShaderName(), lastRcasTime.value(), true });

    if (lastOutputScalingTime)
        detailedGpuTimes.emplace_back(DetailedGpuTime { OutputScaler->Name(), lastOutputScalingTime.value(), true });

    auto magnifierTime = Magnifier->ReadGpuTime(deviceContext);

    if (magnifierTime)
        detailedGpuTimes.emplace_back(DetailedGpuTime { Magnifier->Name(), magnifierTime.value(), false });
}

IFeature_Dx11::~IFeature_Dx11()
{
    if (State::Instance().isShuttingDown)
        return;

    Imgui.reset();
    OutputScaler.reset();
    RCAS.reset();
    Bias.reset();
}
