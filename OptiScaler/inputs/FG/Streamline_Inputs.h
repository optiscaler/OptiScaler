#pragma once
#include "SysUtils.h"
#include <sl.h>
#include <sl_dlss_g.h>

class IFGFeature;

// DLSSG inputs for both the DX12 and Vulkan FG outputs
class Sl_Inputs
{
  private:
    // Camera position added up from the per frame movement, for engines that don't send a usable one
    double _cameraOrigin[3] {};
    std::atomic<bool> _gameFGOff = false;
    std::atomic<bool> _inputsUntagged = false;

    std::mutex _frameBoundaryMutex;
    bool _isFrameFinished = true;

    uint32_t _currentFrameId = 0;
    uint32_t _currentIndex = -1;
    uint32_t _lastPresentFrameId = UINT32_MAX;
    uint32_t _frameIdIndex[BUFFER_COUNT] = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };

    uint64_t mvsWidth = 0;
    uint32_t mvsHeight = 0;

    // The part of the backbuffer with the image, empty when the game doesn't tag one
    std::mutex _backbufferMutex;
    sl::Extent _backbufferExtent {};

    void CheckForFrame(IFGFeature* fg, uint32_t frameId);
    int IndexForFrameId(uint32_t frameId) const;
    bool SetBackbufferArea(IFGFeature* fg, int frameIndex);
    void SetInterpolationArea(IFGFeature* fg, const sl::ResourceTag& tag, uint64_t textureWidth, uint32_t textureHeight,
                              int frameIndex);

  public:
    bool setConstants(const sl::Constants& constants, uint32_t frameId);
    bool evaluateState();
    // cmdBuffer is ID3D12GraphicsCommandList* or VkCommandBuffer
    bool reportResource(const sl::ResourceTag& tag, void* cmdBuffer, uint32_t frameId);
    void reportTagState(const sl::ResourceTag& tag);
    void reportGameMode(sl::DLSSGMode mode) { _gameFGOff = mode == sl::DLSSGMode::eOff; };
    void markPresent(uint64_t frameId);

    // TODO: some shutdown and cleanup methods
};
