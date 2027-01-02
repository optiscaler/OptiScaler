#pragma once
#include "SysUtils.h"

#include <shaders/region_convert/RegionConvert_Common.h>

#include <ffx_framegeneration.h>

#include <algorithm>
#include <cmath>
#include <optional>

// Part of an FG input the game wants used
struct InputRect
{
    int32_t x = 0;
    int32_t y = 0;
    uint32_t width = 0;
    uint32_t height = 0;

    bool SameSize(const InputRect& other) const { return width == other.width && height == other.height; }

    // The rect when it's a usable part of a texture of that size, otherwise the whole texture
    static InputRect Within(uint64_t x, uint64_t y, uint64_t width, uint64_t height, uint64_t textureWidth,
                            uint64_t textureHeight)
    {
        if (width == 0 || height == 0 || x + width > textureWidth || y + height > textureHeight)
            return { 0, 0, (uint32_t) textureWidth, (uint32_t) textureHeight };

        return { (int32_t) x, (int32_t) y, (uint32_t) width, (uint32_t) height };
    }
};

// Distortion field, RG leads from a distorted pixel to its undistorted one: value * scale + bias is the offset.
// Streamline's are in the units of the motion vectors and have the way back in BA, which isn't needed. FFX's are in
// UVs.
struct DistortionInput
{
    InputRect rect;
    float scale = 1.0f; // Of low precision formats
    float bias = 0.0f;
    bool uvs = false;
};

// What has to be done to the depth and motion vectors before FFX can take them, it has no subrects for them and one
// size for both
struct FfxPrepareInputs
{
    // Conversions to renderSize and velocitySize, not set when the input can be used as it is
    std::optional<RegionConvertParams> depth;
    std::optional<RegionConvertParams> velocity;

    FfxApiDimensions2D renderSize {};
    FfxApiDimensions2D velocitySize {};

    // Motion vector scale to give to FFX with the velocity above
    float velocityScale[2] = { 1.0f, 1.0f };
};

namespace FfxInputs
{
inline RegionConvertParams GetRegion(const InputRect& source, const InputRect& target)
{
    RegionConvertParams params {};
    params.sourceOffset[0] = source.x;
    params.sourceOffset[1] = source.y;
    params.sourceSize[0] = (int32_t) source.width;
    params.sourceSize[1] = (int32_t) source.height;
    params.targetOffset[0] = target.x;
    params.targetOffset[1] = target.y;
    params.targetSize[0] = (int32_t) target.width;
    params.targetSize[1] = (int32_t) target.height;

    return params;
}

// velocityScale turns the motion vectors into pixels of velocityRect. displaySize is set when the FFX context takes
// display resolution motion vectors, otherwise it wants them at the size of the depth.
inline FfxPrepareInputs GetPrepareInputs(const InputRect& depthRect, const InputRect& velocityRect,
                                         const float (&velocityScale)[2],
                                         const std::optional<FfxApiDimensions2D>& displaySize,
                                         const std::optional<DistortionInput>& distortion)
{
    const InputRect renderRect { 0, 0, depthRect.width, depthRect.height };
    const InputRect targetRect =
        displaySize.has_value() ? InputRect { 0, 0, displaySize->width, displaySize->height } : renderRect;

    const float velocityToUv[2] = { velocityScale[0] / velocityRect.width, velocityScale[1] / velocityRect.height };

    FfxPrepareInputs inputs {};
    inputs.renderSize = { renderRect.width, renderRect.height };
    inputs.velocitySize = { targetRect.width, targetRect.height };

    if (distortion.has_value())
    {
        // The image is distorted, depth and motion vectors aren't. FFX has an input for the field, but only finds the
        // motion vectors with it and uses them undistorted. Both get distorted here instead, to fit the image like
        // without the effect.
        auto depth = GetRegion(depthRect, renderRect);
        auto velocity = GetRegion(velocityRect, targetRect);
        depth.mode = RegionConvertMode::Distort;
        velocity.mode = RegionConvertMode::DistortVelocity;

        for (auto* params : { &depth, &velocity })
        {
            params->fieldOffset[0] = distortion->rect.x;
            params->fieldOffset[1] = distortion->rect.y;
            params->fieldSize[0] = (int32_t) distortion->rect.width;
            params->fieldSize[1] = (int32_t) distortion->rect.height;

            for (int i = 0; i < 2; i++)
            {
                const float fieldToUv = distortion->uvs ? 1.0f : velocityToUv[i];
                params->fieldScale[i] = distortion->scale * fieldToUv;
                params->fieldBias[i] = distortion->bias * fieldToUv;
            }
        }

        // The shader needs them as UVs too, its result is in pixels
        velocity.scale[0] = velocityToUv[0];
        velocity.scale[1] = velocityToUv[1];

        inputs.depth = depth;
        inputs.velocity = velocity;

        return inputs;
    }

    if (depthRect.x != 0 || depthRect.y != 0)
        inputs.depth = GetRegion(depthRect, renderRect);

    if (velocityRect.x != 0 || velocityRect.y != 0 || !velocityRect.SameSize(targetRect))
    {
        inputs.velocity = GetRegion(velocityRect, targetRect);
        inputs.velocityScale[0] = velocityToUv[0] * targetRect.width;
        inputs.velocityScale[1] = velocityToUv[1] * targetRect.height;
    }
    else
    {
        inputs.velocityScale[0] = velocityScale[0];
        inputs.velocityScale[1] = velocityScale[1];
    }

    return inputs;
}

// False when the camera has values the game left unset, 0 or FLT_MAX. It shouldn't be linked then, the driver's FSR 4
// FG falls back to FSR 3 for an empty one.
inline bool NormalizeCamera(ffxDispatchDescFrameGenerationPrepareCameraInfo& camera)
{
    auto isSet = [](float value) { return std::isfinite(value) && std::abs(value) < 1.0e30f; };

    if (!std::ranges::all_of(camera.cameraPosition, isSet))
        return false;

    for (auto* vector : { &camera.cameraUp, &camera.cameraRight, &camera.cameraForward })
    {
        auto& v = *vector;

        if (!std::ranges::all_of(v, isSet))
            return false;

        const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);

        if (!std::isfinite(length) || length < 1.0e-6f)
            return false;

        for (auto& value : v)
            value /= length;
    }

    return true;
}
} // namespace FfxInputs
