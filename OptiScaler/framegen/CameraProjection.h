#pragma once
#include "SysUtils.h"

#include <DirectXMath.h>
#include <cmath>
#include <limits>

struct CameraFrustum
{
    float nearPlane = 0.0f;
    float farPlane = 0.0f; // Infinity for an infinite projection
    float verticalFov = 0.0f;

    bool IsInfinite() const { return std::isinf(farPlane); }
};

namespace CameraProjection
{
// Values the game left unset come as 0 or FLT_MAX
inline bool IsSet(float value) { return std::isfinite(value) && value > 0.0f && value < 1.0e30f; }

// A far plane this many times further than the near one makes no difference to the depth
inline constexpr float InfiniteFarRatio = 1.0e6f;

// Near, far and vertical FOV of a projection for row vectors, of either handedness and depth direction:
// a 0 0 0
// 0 b 0 0
// x y c e
// 0 0 d 0
// False for matrices that aren't a usable perspective projection, like the empty and identity ones of RTX Remix games
inline bool GetFrustum(const void* viewToClip, CameraFrustum& frustum)
{
    float m[4][4];
    memcpy(m, viewToClip, sizeof(m));

    const double b = m[1][1];
    const double c = m[2][2];
    const double d = m[3][2];
    const double e = m[2][3];

    if (std::abs(e) != 1.0 || m[3][3] != 0.0f || !std::isfinite(b) || b == 0.0 || !std::isfinite(c) ||
        !std::isfinite(d) || d == 0.0)
    {
        return false;
    }

    // Distances at which the depth is 0 and 1, an infinite plane is where the division fails
    constexpr double infinity = std::numeric_limits<double>::infinity();
    const double atZero = c != 0.0 ? -d / (c * e) : infinity;
    const double atOne = (1.0 - c * e) != 0.0 ? d / (1.0 - c * e) : infinity;

    // Rounding can put a plane that is almost infinite behind the camera
    const bool inverted = std::abs(atOne) < std::abs(atZero);
    const double nearPlane = inverted ? atOne : atZero;
    const double farPlane = inverted ? atZero : atOne;
    const bool infinite = std::abs(farPlane) > nearPlane * InfiniteFarRatio;

    if (!IsSet(static_cast<float>(nearPlane)) || (!infinite && farPlane <= nearPlane))
        return false;

    frustum.nearPlane = static_cast<float>(nearPlane);
    frustum.farPlane = infinite ? std::numeric_limits<float>::infinity() : static_cast<float>(farPlane);
    frustum.verticalFov = static_cast<float>(2.0 * std::atan(1.0 / std::abs(b)));

    return true;
}

// Makes separately given near, far and FOV usable, for when there is no projection to take them from
inline void FixSeparateValues(CameraFrustum& frustum)
{
    // Some games give them swapped for inverted depth
    if (IsSet(frustum.farPlane) && frustum.nearPlane > frustum.farPlane)
        std::swap(frustum.nearPlane, frustum.farPlane);

    // RTX Remix games give a FOV of 0
    if (!IsSet(frustum.verticalFov))
        frustum.verticalFov = 90.0f;

    // Some games give degrees, some radians
    if (frustum.verticalFov > 10.0f)
        frustum.verticalFov = DirectX::XMConvertToRadians(frustum.verticalFov);

    if (!IsSet(frustum.nearPlane))
        frustum.nearPlane = 0.1f;

    if (!IsSet(frustum.farPlane) || (double) frustum.farPlane > (double) frustum.nearPlane * InfiniteFarRatio)
        frustum.farPlane = std::numeric_limits<float>::infinity();
}

// XMMatrixPerspectiveFov that also takes an infinite plane, those give NaNs with one
// Depth is 0 at zeroPlane and 1 at onePlane, so near and far swapped give an inverted depth
inline DirectX::XMMATRIX Perspective(float verticalFov, float aspectRatio, float zeroPlane, float onePlane,
                                     bool rightHanded)
{
    if (std::isfinite(zeroPlane) && std::isfinite(onePlane))
    {
        return rightHanded ? DirectX::XMMatrixPerspectiveFovRH(verticalFov, aspectRatio, zeroPlane, onePlane)
                           : DirectX::XMMatrixPerspectiveFovLH(verticalFov, aspectRatio, zeroPlane, onePlane);
    }

    const float height = 1.0f / std::tan(verticalFov * 0.5f);
    const float forward = rightHanded ? -1.0f : 1.0f;
    const bool inverted = !std::isfinite(zeroPlane);

    return DirectX::XMMatrixSet(height / aspectRatio, 0.0f, 0.0f, 0.0f,         //
                                0.0f, height, 0.0f, 0.0f,                       //
                                0.0f, 0.0f, inverted ? 0.0f : forward, forward, //
                                0.0f, 0.0f, inverted ? onePlane : -zeroPlane, 0.0f);
}
} // namespace CameraProjection
