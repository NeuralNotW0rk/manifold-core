#pragma once

#include <cstddef>
#include <cstdint>

// Per-frame constants for shaders/raymarch.slang, which reads them through a
// buffer device address (the only push constant). Must match FrameConstants
// there: every float3 is followed by a scalar and structs are padded to 16
// bytes, so std430 and scalar layouts agree with this one.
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
    float addMin[3];
    uint32_t cellMask;
    float addMax[3];
    uint32_t globalCount;
    uint32_t listedCount;
    uint32_t carveGridPadding[3];

    // SdePlanet (manifold/shared/sde_terrain.h)
    float planetCenter[3];
    float radius;
    float amplitude;
    float frequency;
    uint32_t octaves;
    uint32_t seed;
    float continentFrequency;
    float continentShare;
    uint32_t continentOctaves;
    float continentLevel;

    // SdeFractal (manifold/shared/sde_fractal.h); fractalStepCount 0 draws the planet.
    uint64_t fractalSteps; // VkDeviceAddress of SdeFractalStep[fractalStepCount]
    uint32_t fractalHeadCount;
    uint32_t fractalLoopCount;
    float fractalCenter[3];
    float fractalScale;
    float fractalBoundRadius;
    float fractalStepScale;
    uint32_t fractalIterations;
    uint32_t fractalStepCount;
    uint32_t fractalCombine;
    float fractalBlend;
    uint32_t fractalRegions; // mf_region_params
    float fractalRegionSize;
    float fractalRegionFraction;
    float fractalRegionTransition;
    uint32_t fractalRegionSeed;
    float fractalRegionJitter;
    uint32_t fractalRegionAnchor;
    float fractalRegionRotation;
    float fractalRegionScaleRange;
    uint32_t fractalPadding[1];
};

static_assert(offsetof(FrameConstants, carveCells) == 64, "FrameConstants layout must match raymarch.slang");
static_assert(offsetof(FrameConstants, addMin) == 80, "FrameConstants layout must match raymarch.slang");
static_assert(offsetof(FrameConstants, addMax) == 96, "FrameConstants layout must match raymarch.slang");
static_assert(offsetof(FrameConstants, planetCenter) == 128, "FrameConstants layout must match raymarch.slang");
static_assert(offsetof(FrameConstants, fractalSteps) == 176, "FrameConstants layout must match raymarch.slang");
static_assert(offsetof(FrameConstants, fractalCenter) == 192, "FrameConstants layout must match raymarch.slang");
static_assert(sizeof(FrameConstants) == 272, "FrameConstants layout must match raymarch.slang");
