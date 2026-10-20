#pragma once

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

    // SdeTerrain (manifold/shared/sde_terrain.h)
    uint32_t seed;
    float baseHeight;
    float amplitude;
    float frequency;
    uint32_t octaves;
    float padding[3]; // std140 rounds the nested struct up to 16 bytes
};

static_assert(sizeof(FrameConstants) == 96, "FrameConstants layout must match raymarch.slang");
static_assert(sizeof(FrameConstants) <= 128, "Vulkan only guarantees 128 bytes of push constants");
