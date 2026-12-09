#include "pch.h"
#include "FeatureProvider_Dx12.h"

#include "Util.h"
#include "Config.h"

#include "NVNGX_Parameter.h"

#include "upscalers/dlss/DLSSFeature_Dx12.h"
#include "upscalers/dlssd/DLSSDFeature_Dx12.h"
#include "upscalers/fsr2/FSR2Feature_Dx12.h"
#include "upscalers/fsr2_212/FSR2Feature_Dx12_212.h"
#include "upscalers/ffx/FFXFeature_Dx12.h"
#include "upscalers/xess/XeSSFeature_Dx12.h"
#include "FeatureProvider_Dx11.h"
#include <misc/IdentifyGpu.h>
#include <misc/CustomProviders.h>
#include <upscalers/nvngx/Nvngx_RR.h>

bool FeatureProvider_Dx12::GetFeature(Upscaler upscaler, UINT handleId, NVSDK_NGX_Parameter* parameters,
                                      std::unique_ptr<IFeature_Dx12>* feature, bool rayReconstruction)
{
    State& state = State::Instance();
    Config& cfg = *Config::Instance();
    auto primaryGpu = IdentifyGpu::getPrimaryGpu();
    ScopedSkipHeapCapture skipHeapCapture {};

    const auto custom = CustomProviders::Selected(API::DX12, upscaler);

    switch (upscaler)
    {
    case Upscaler::XeSS:
        *feature = std::make_unique<XeSSFeatureDx12>(handleId, parameters);
        break;

    case Upscaler::FSR21:
        *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
        break;

    case Upscaler::FSR22:
        *feature = std::make_unique<FSR2FeatureDx12>(handleId, parameters);
        break;

    case Upscaler::FFX:
        *feature = std::make_unique<FFXFeatureDx12>(handleId, parameters, custom);
        break;

    case Upscaler::FSRR:
        *feature = std::make_unique<FFXFeatureDx12>(handleId, parameters, "", true);
        break;

    case Upscaler::DLSS:
        if (!custom.empty())
        {
            *feature = std::make_unique<DLSSFeatureDx12>(handleId, parameters, custom);
            break;
        }
        else if (primaryGpu.dlssCapable && state.NVNGX_DLSS_Path.has_value())
        {
            *feature = std::make_unique<DLSSFeatureDx12>(handleId, parameters);
            break;
        }
        else
        {
            *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
            upscaler = Upscaler::FSR21;
            break;
        }

    case Upscaler::DLSSD:
        if (auto customRR = rayReconstruction ? Nvngx_RR::SelectedName(API::DX12) : std::string(); !customRR.empty())
        {
            *feature = std::make_unique<DLSSDFeatureDx12>(handleId, parameters, customRR);
            break;
        }
        else if (primaryGpu.dlssCapable && state.NVNGX_DLSSD_Path.has_value())
        {
            *feature = std::make_unique<DLSSDFeatureDx12>(handleId, parameters);
            break;
        }
        else
        {
            *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
            upscaler = Upscaler::FSR21;
            break;
        }

    default:
        *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
        upscaler = Upscaler::FSR21;
        break;
    }

    bool loaded = (*feature)->ModuleLoaded();

    if (!loaded)
    {
        // Fail after the constructor
        ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "Falling back to FSR 2.1.2" });
        *feature = std::make_unique<FSR2FeatureDx12_212>(handleId, parameters);
        upscaler = Upscaler::FSR21;
        loaded = true; // Assuming the fallback always loads successfully
    }
    else if (!custom.empty())
    {
        (*feature)->SetCustomName(custom);
    }

    // Ray reconstruction's DLSSD isn't one of the upscalers, nor is a regular one picked for it
    if (rayReconstruction)
    {
        if (upscaler != Upscaler::DLSSD && upscaler != Upscaler::FSRR && !Nvngx_RR::Regular().has_value())
            Nvngx_RR::Fallback();

        return loaded;
    }

    cfg.Dx12Upscaler = upscaler;

    return loaded;
}

bool FeatureProvider_Dx12::ChangeFeature(Upscaler upscaler, ID3D12Device* device, ID3D12GraphicsCommandList* cmdList,
                                         UINT handleId, NVSDK_NGX_Parameter* parameters,
                                         ContextData<IFeature_Dx12>* contextData)
{
    State& state = State::Instance();
    Config& cfg = *Config::Instance();

    if (!state.changeBackend[handleId])
        return false;

    // Ray reconstruction runs on DLSSD, newBackend is left to the upscalers
    const bool rayReconstruction = state.rrHandles.contains(handleId);
    Upscaler rrBackend = Nvngx_RR::Backend(API::DX12);
    Upscaler& backend = rayReconstruction ? rrBackend : state.newBackend;

    const bool dlssOnNonCapable = !IdentifyGpu::getPrimaryGpu().dlssCapable && backend == Upscaler::DLSS &&
                                  CustomProviders::Selected(API::DX12, backend).empty();
    if (backend == Upscaler::Reset || dlssOnNonCapable)
        backend = cfg.Dx12Upscaler.value_or_default();

    contextData->changeBackendCounter++;

    LOG_INFO("changeBackend is true, counter: {0}", contextData->changeBackendCounter);

    // first release everything
    if (contextData->changeBackendCounter == 1)
    {
        if (state.currentFG != nullptr && state.activeFgInput == FGInput::Upscaler)
        {
            state.fgChanged = true;
            state.clearCapturedHudlesses = true;
        }

        if (contextData->feature != nullptr)
        {
            LOG_INFO("changing backend to {}", UpscalerDisplayName(backend));

            auto* dc = contextData->feature.get();
            // Use given params if using DLSS passthrough
            const bool isPassthrough = backend == Upscaler::DLSSD || backend == Upscaler::DLSS;

            // A retry after a failed init still has the previous ones
            if (!contextData->createParamsFromGame)
                TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::D3D12_DestroyParameters());

            contextData->createParams = isPassthrough ? parameters : GetNGXParameters(API::DX12, false);
            contextData->createParamsFromGame = isPassthrough;
            contextData->createParams->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, dc->GetFeatureFlags());
            contextData->createParams->Set(NVSDK_NGX_Parameter_Width, dc->RenderWidth());
            contextData->createParams->Set(NVSDK_NGX_Parameter_Height, dc->RenderHeight());
            contextData->createParams->Set(NVSDK_NGX_Parameter_OutWidth, dc->DisplayWidth());
            contextData->createParams->Set(NVSDK_NGX_Parameter_OutHeight, dc->DisplayHeight());
            contextData->createParams->Set(NVSDK_NGX_Parameter_PerfQualityValue, dc->PerfQualityValue());

            // The FFX inputs' padding, set on the game's parameters
            int padToMax = 0;
            parameters->Get("OptiScaler.PadToMaxUpscaleSize", &padToMax);

            if (padToMax)
            {
                // Our parameter store converts the int flags
                if (!isPassthrough)
                {
                    for (const char* name :
                         { "OptiScaler.PadToMaxUpscaleSize", "OptiScaler.PadExactUpscaleSize",
                           "OptiScaler.PadExactWidth", "OptiScaler.PadExactHeight", "FSR.maxRenderSize.width",
                           "FSR.maxRenderSize.height", "FSR.maxUpscaleSize.width", "FSR.maxUpscaleSize.height" })
                    {
                        unsigned int value = 0;
                        parameters->Get(name, &value);
                        contextData->createParams->Set(name, value);
                    }
                }

                // Backends that handle upscaleSize themselves take these as their max, not an exact size
                unsigned int maxWidth = 0;
                unsigned int maxHeight = 0;
                unsigned int maxRenderWidth = 0;
                unsigned int maxRenderHeight = 0;
                parameters->Get("FSR.maxUpscaleSize.width", &maxWidth);
                parameters->Get("FSR.maxUpscaleSize.height", &maxHeight);
                parameters->Get("FSR.maxRenderSize.width", &maxRenderWidth);
                parameters->Get("FSR.maxRenderSize.height", &maxRenderHeight);

                if (maxWidth > 0 && maxHeight > 0 && maxRenderWidth > 0 && maxRenderHeight > 0)
                {
                    contextData->createParams->Set(NVSDK_NGX_Parameter_Width, maxRenderWidth);
                    contextData->createParams->Set(NVSDK_NGX_Parameter_Height, maxRenderHeight);
                    contextData->createParams->Set(NVSDK_NGX_Parameter_OutWidth, maxWidth);
                    contextData->createParams->Set(NVSDK_NGX_Parameter_OutHeight, maxHeight);
                }
            }

            dc = nullptr;

            State::Instance().currentFeature = nullptr;

            Util::DelayedDestroy(std::move(contextData->feature));

            // LOG_DEBUG("sleeping before reset of current feature for 1000ms");
            // std::this_thread::sleep_for(std::chrono::milliseconds(1000));

            // contextData->feature.reset();
            // contextData->feature = nullptr;
        }
        else // Clean up state if no feature is set
        {
            LOG_ERROR("can't find handle {0} in Dx12Contexts!", handleId);

            backend = Upscaler::Reset;
            state.changeBackend[handleId] = false;

            if (!contextData->createParamsFromGame)
                TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::D3D12_DestroyParameters());

            contextData->createParams = nullptr;

            contextData->changeBackendCounter = 0;

            return false;
        }

        return true;
    }

    // create new feature
    if (contextData->changeBackendCounter == 2)
    {
        LOG_INFO("Creating new {} upscaler", UpscalerDisplayName(backend));
        contextData->feature.reset();

        if (!GetFeature(backend, handleId, contextData->createParams, &contextData->feature, rayReconstruction))
        {
            LOG_ERROR("Upscaler can't created");

            // End the change, phase 3 would Init a null feature
            contextData->feature.reset();
            backend = Upscaler::Reset;
            state.changeBackend[handleId] = false;

            if (!contextData->createParamsFromGame)
                TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::D3D12_DestroyParameters());

            contextData->createParams = nullptr;
            contextData->changeBackendCounter = 0;

            return false;
        }

        return true;
    }

    // init feature
    if (contextData->changeBackendCounter == 3)
    {
        auto initResult = contextData->feature->Init(device, cmdList, contextData->createParams);

        contextData->changeBackendCounter = 0;

        if (!initResult)
        {
            LOG_ERROR("init failed with {0} feature", UpscalerDisplayName(backend));

            if (rayReconstruction)
            {
                // The FSR fallback isn't retried
                if (!Nvngx_RR::InitFailed(contextData->feature.get()))
                {
                    state.changeBackend[handleId] = false;
                    return false;
                }
            }
            else if (cfg.Dx12Upscaler == Upscaler::DLSS)
            {
                backend = Upscaler::XeSS;
                ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "Falling back to XeSS" });
            }
            else
            {
                backend = Upscaler::FSR21;
                ImGui::InsertNotification({ ImGuiToastType::Warning, 10000, "Falling back to FSR 2.1.2" });
            }

            state.changeBackend[handleId] = true;

            return false;
        }
        else
        {
            LOG_INFO("init successful for {0}, upscaler changed", UpscalerDisplayName(backend));

            backend = Upscaler::Reset;
            state.changeBackend[handleId] = false;
        }

        // If this is an OptiScaler fake NVNGX param table, delete it
        // Not the game's own one (DLSS passthrough), which is also Opti's without NVIDIA's NGX and still in use
        int optiParam = 0;

        if (!contextData->createParamsFromGame &&
            contextData->createParams->Get("OptiScaler", &optiParam) == NVSDK_NGX_Result_Success && optiParam == 1)
        {
            TryDestroyNGXParameters(contextData->createParams, NVNGXProxy::D3D12_DestroyParameters());
            contextData->createParams = nullptr;
        }
    }

    // if initial feature can't be inited
    state.currentFeature = contextData->feature.get();

    if (state.currentFG != nullptr && state.activeFgInput == FGInput::Upscaler)
        state.currentFG->UpdateTarget();

    return true;
}
