// C++ shim that compiles manifold/shared/sde_terrain.h, the same source the shaders
// compile as Slang. Add an intrinsic here only when the shared code needs it.
#pragma once

#include <algorithm>
#include <cmath>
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

inline float dot(float3 a, float3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float length(float3 v) { return std::sqrt(dot(v, v)); }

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
};
inline SdeFractalStep sdeLoadFractalStep(const SdeFractal& fractal, uint index) { return fractal.steps[index]; }

#include "sde_fractal.h"
#include "sde_fractal_interpreter.h"
#include "sde_world.h"
#undef SDE_FN

} // namespace manifold::sde
