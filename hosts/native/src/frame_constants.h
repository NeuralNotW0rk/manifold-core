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

    // Filled in by Renderer::drawFrame from the carves it uploads.
    uint64_t carves; // VkDeviceAddress of SdeCarve[carveCount]
    uint32_t carveCount;
    uint32_t carvePadding;

    // SdePlanet (manifold/shared/sde_terrain.h)
    float planetCenter[3];
    float radius;
    float amplitude;
    float frequency;
    uint32_t octaves;
    uint32_t seed;
};

static_assert(offsetof(FrameConstants, carves) == 64, "FrameConstants layout must match raymarch.slang");
static_assert(offsetof(FrameConstants, planetCenter) == 80, "FrameConstants layout must match raymarch.slang");
static_assert(sizeof(FrameConstants) == 112, "FrameConstants layout must match raymarch.slang");
static_assert(sizeof(FrameConstants) <= 128, "Vulkan only guarantees 128 bytes of push constants");
