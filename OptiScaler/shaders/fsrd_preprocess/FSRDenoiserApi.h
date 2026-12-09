// SPDX-License-Identifier: MIT
// Copyright (C) 2026 Advanced Micro Devices, Inc.
//
// The Ray Regeneration 1.2.1 descriptors used here are adapted from the AMD FSR SDK.
// Use the shared resource and header types from OptiScaler's FidelityFX API headers
// to avoid importing a second definition of the common API into the same translation unit.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to
// deal in the Software without restriction, including without limitation the
// rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
// sell copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
#pragma once

#include <ffx_api.h>
#include <ffx_api_types.h>

namespace FsrDenoiserApi
{
inline constexpr uint32_t Version = (1u << 22) | (2u << 12) | 1u;
inline constexpr ffxStructType_t Effect = 0x00050000u;
inline constexpr ffxStructType_t CreateType = Effect | 0x01;
inline constexpr ffxStructType_t DispatchType = Effect | 0x41;
inline constexpr ffxStructType_t IndirectDiffuseType = Effect | 0x47;
inline constexpr ffxStructType_t IndirectSpecularType = Effect | 0x48;
inline constexpr uint32_t IndirectSignals = (1u << 4) | (1u << 5);
inline constexpr uint32_t ResetHistory = 1u << 0;
inline constexpr uint32_t NonEncodedAlbedo = 1u << 1;

struct Create
{
    ffxCreateContextDescHeader header;
    uint32_t version;
    FfxApiDimensions2D maxRenderSize;
    uint32_t signalFlags;
    uint32_t checkerboardSignalFlags;
    uint32_t flags;
};

struct Signal
{
    ffxDispatchDescHeader header;
    FfxApiResource input;
    FfxApiResource output;
    uint32_t checkerboardOrigin;
};

struct Dispatch
{
    ffxDispatchDescHeader header;
    void* commandList;
    FfxApiResource linearDepth;
    FfxApiResource motionVectors;
    FfxApiResource normals;
    FfxApiResource specularAlbedo;
    FfxApiResource diffuseAlbedo;
    float motionVectorScale[3];
    FfxApiFloatCoords2D jitterOffsets;
    float cameraPositionDelta[3];
    float view[4][4];
    float projection[4][4];
    float linearDepthBounds[2];
    FfxApiDimensions2D renderSize;
    uint32_t frameIndex;
    uint32_t flags;
};
} // namespace FsrDenoiserApi
