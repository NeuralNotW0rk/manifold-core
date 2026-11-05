// C++ shim that compiles manifold/shared/sde_terrain.h, the same source the shaders
// compile as Slang. Add an intrinsic here only when the shared code needs it.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace manifold::sde {

using uint = std::uint32_t;

struct float3 {
    float x = 0.0f, y = 0.0f, z = 0.0f;

    constexpr float3() = default;
    constexpr explicit float3(float s) : x(s), y(s), z(s) {}
    constexpr float3(float x_, float y_, float z_) : x(x_), y(y_), z(z_) {}
};

constexpr float3 operator+(float3 a, float3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
constexpr float3 operator-(float3 a, float3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
constexpr float3 operator*(float3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
constexpr float3 operator*(float s, float3 a) { return a * s; }
constexpr float3 operator-(float3 a) { return {-a.x, -a.y, -a.z}; }

// Scalar overloads live in this namespace so unqualified calls in the shared
// code resolve here rather than to the C library.
inline float abs(float x) { return std::fabs(x); }
inline float floor(float x) { return std::floor(x); }
inline float min(float a, float b) { return std::min(a, b); }
inline float max(float a, float b) { return std::max(a, b); }
inline float lerp(float a, float b, float t) { return a + (b - a) * t; }
inline float sqrt(float x) { return std::sqrt(x); }
inline float sin(float x) { return std::sin(x); }
inline float cos(float x) { return std::cos(x); }
inline float exp2(float x) { return std::exp2(x); }
inline float log(float x) { return std::log(x); }

inline float dot(float3 a, float3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float length(float3 v) { return std::sqrt(dot(v, v)); }

inline float atan(float x) { return std::atan(x); }
inline float clamp(float x, float lo, float hi) { return std::min(std::max(x, lo), hi); }

// On the CPU the baked erosion (sde_terrain.h) is a plain array of 6 faces,
// owned by the context; SdePlanet only points at it.
#define SDE_PLANET_EROSION
#define SDE_PLANET_EROSION_FIELDS \
    const float* erosion = nullptr; \
    uint erosionSize = 0u;
#define SDE_PLANET_EROSION_SIZE(planet) ((planet).erosionSize)
#define SDE_PLANET_EROSION_LOAD(planet, f, x, y) \
    ((planet).erosion[(size_t(f) * (planet).erosionSize + size_t(y)) * (planet).erosionSize + size_t(x)])

#define SDE_FN inline
#include "sde_terrain.h"

// On the CPU the carve grid is plain arrays (see sde_carve_grid.h).
struct SdeCarveGrid {
    const SdeCarveCell* cells;
    const SdeCarve* carves;
    uint cellMask;
    uint globalCount;
    uint listedCount;
    float3 addMin;
    float3 addMax;
};
inline SdeCarveCell sdeLoadCarveCell(const SdeCarveGrid& grid, uint slot) { return grid.cells[slot]; }
inline SdeCarve sdeLoadCarve(const SdeCarveGrid& grid, uint index) { return grid.carves[index]; }

#include "sde_carve_grid.h"

// And the fractal's steps are a plain array (see sde_fractal.h).
struct SdeFractal {
    const SdeFractalStep* steps;
    float3 center;
    float scale;
    float boundRadius;
    float stepScale;
    uint iterations;
    uint headCount;
    uint loopCount;
    uint stepCount;
    uint combine;
    float blend;
    uint regions;
    float regionSize;
    float regionFraction;
    float regionTransition;
    uint regionSeed;
    float regionJitter;
    uint regionAnchor;
    float regionRotation;
    float regionScaleRange;
};
inline SdeFractalStep sdeLoadFractalStep(const SdeFractal& fractal, uint index) { return fractal.steps[index]; }

#include "sde_fractal.h"
#include "sde_fractal_interpreter.h"
#include "sde_world.h"
#undef SDE_FN

// sdeFractalUnits for up to kSdeFractalBatch points at once, each with its
// own detail. Choosing each step's op once per batch instead of once per
// point runs several times faster than sdeFractalUnits, and calls the same
// step functions in the same order, so the results are identical.
constexpr uint kSdeFractalBatch = 64;

inline void sdeFractalUnitsBatch(const SdeFractal& fractal, const float3* origin, const float* detail, uint count,
                                 float* out)
{
    SdeFoldState z[kSdeFractalBatch];
    SdeFoldState coarse[kSdeFractalBatch];
    bool stopped[kSdeFractalBatch];
    bool active[kSdeFractalBatch];
    float coarseW[kSdeFractalBatch];
    float fineW[kSdeFractalBatch];
    for (uint i = 0; i < count; ++i) {
        z[i] = sdeFoldStart(origin[i]);
        stopped[i] = false;
        active[i] = true;
    }
    // Runs a step on the states whose mask is set (all of them without one).
    const auto run = [&](const SdeFractalStep& s, SdeFoldState* states, const bool* mask) {
        const auto each = [&](auto step) {
            for (uint i = 0; i < count; ++i)
                if (!mask || mask[i])
                    states[i] = step(states[i], origin[i]);
        };
        // Keep in step with sdeFractalStep.
        switch (s.op) {
        case kSdeFoldBox: each([&](SdeFoldState q, float3) { return sdeFoldBox(q, s.v); }); break;
        case kSdeFoldSphere: each([&](SdeFoldState q, float3) { return sdeFoldSphere(q, s.u.x, s.u.y); }); break;
        case kSdeFoldScaleOrigin: each([&](SdeFoldState q, float3 o) { return sdeFoldScaleOrigin(q, s.k, o); }); break;
        case kSdeFoldScaleTranslate:
            each([&](SdeFoldState q, float3) { return sdeFoldScaleTranslate(q, s.k, s.v); });
            break;
        case kSdeFoldAbs: each([&](SdeFoldState q, float3) { return sdeFoldAbs(q, s.v); }); break;
        case kSdeFoldMenger: each([&](SdeFoldState q, float3) { return sdeFoldMenger(q); }); break;
        case kSdeFoldSierpinski: each([&](SdeFoldState q, float3) { return sdeFoldSierpinski(q); }); break;
        case kSdeFoldPlane: each([&](SdeFoldState q, float3) { return sdeFoldPlane(q, s.v, s.k); }); break;
        case kSdeFoldRotateX: each([&](SdeFoldState q, float3) { return sdeFoldRotateX(q, s.u.x, s.u.y); }); break;
        case kSdeFoldRotateY: each([&](SdeFoldState q, float3) { return sdeFoldRotateY(q, s.u.x, s.u.y); }); break;
        case kSdeFoldRotateZ: each([&](SdeFoldState q, float3) { return sdeFoldRotateZ(q, s.u.x, s.u.y); }); break;
        case kSdeFoldRepeat: each([&](SdeFoldState q, float3) { return sdeFoldRepeat(q, s.v); }); break;
        case kSdeShapeSphere: each([&](SdeFoldState q, float3) { return sdeShapeSphere(q, s.v, s.k); }); break;
        case kSdeShapeBox: each([&](SdeFoldState q, float3) { return sdeShapeBox(q, s.v, s.u); }); break;
        default: each([&](SdeFoldState q, float3) { return sdeShapeTetrahedron(q, s.v, s.k); }); break;
        }
    };
    const uint loopEnd = fractal.headCount + fractal.loopCount;
    for (uint i = 0; i < fractal.headCount; ++i)
        run(fractal.steps[i], z, nullptr);
    for (uint i = 0; i < count; ++i)
        coarse[i] = z[i];
    uint running = count;
    for (uint n = 0; n < fractal.iterations && running > 0; ++n) {
        // sdeFractalUnits' stopping rule, point by point.
        for (uint i = 0; i < count; ++i) {
            if (!active[i] || sdeFractalStops(z[i], detail[i]) == 0u)
                continue;
            if (stopped[i]) {
                active[i] = false;
                --running;
            } else {
                stopped[i] = true;
                coarse[i] = z[i];
            }
        }
        for (uint j = fractal.headCount; j < loopEnd; ++j)
            run(fractal.steps[j], z, active);
    }
    bool anyStopped = false;
    for (uint i = 0; i < count; ++i) {
        coarseW[i] = coarse[i].w;
        fineW[i] = z[i].w;
        anyStopped = anyStopped || stopped[i];
    }
    for (uint t = loopEnd; t < fractal.stepCount; ++t)
        run(fractal.steps[t], z, nullptr);
    if (anyStopped)
        for (uint t = loopEnd; t < fractal.stepCount; ++t)
            run(fractal.steps[t], coarse, stopped);
    for (uint i = 0; i < count; ++i)
        out[i] = stopped[i] ? sdeFractalBlend(coarse[i].d, z[i].d, coarseW[i], fineW[i], detail[i]) : z[i].d;
}

} // namespace manifold::sde
