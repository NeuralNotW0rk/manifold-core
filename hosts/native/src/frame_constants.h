#pragma once

#include <cstddef>
#include <cstdint>

// Push constants for shaders/raymarch.slang. Must match FrameConstants there:
// every float3 is followed by a scalar so both sides pack into 16-byte rows.
struct FrameConstants {
    float cameraPos[3];
    float time;
    float cameraForward[3];
    float tanHalfFov;
    float cameraRight[3];
    float aspect;
    float cameraUp[3];
    uint32_t maxSteps;

    // SdeCarveGrid, filled in by Renderer::drawFrame from the buffers it uploads.
    uint64_t carveCells; // VkDeviceAddress of SdeCarveCell[cellMask + 1]
    uint64_t carves;     // VkDeviceAddress of SdeCarve[globalCount + listedCount]
    uint32_t cellMask;
    uint32_t globalCount;
    uint32_t listedCount;
    uint32_t carveGridPadding; // std140 rounds the nested struct up to 32 bytes

    // SdePlanet (manifold/shared/sde_terrain.h)
    float planetCenter[3];
    float radius;
    float amplitude;
    float frequency;
    uint32_t octaves;
    uint32_t seed;
};

static_assert(offsetof(FrameConstants, carveCells) == 64, "FrameConstants layout must match raymarch.slang");
static_assert(offsetof(FrameConstants, planetCenter) == 96, "FrameConstants layout must match raymarch.slang");
static_assert(sizeof(FrameConstants) == 128, "FrameConstants layout must match raymarch.slang");
static_assert(sizeof(FrameConstants) <= 128, "Vulkan only guarantees 128 bytes of push constants");
