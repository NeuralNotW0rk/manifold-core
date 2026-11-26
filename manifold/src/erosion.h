// Erosion internals shared between erosion.cpp and manifold.cpp.
#pragma once

#include "drainage.h"
#include "manifold.h"
#include "sde/sde_cpu.h"

#include <memory>
#include <vector>

namespace manifold {

struct PlanetBake {
    std::vector<float> offsets;     // metres each texel moved
    std::vector<float> water;       // water surface, metres above radius; the ground where dry
    std::vector<uint8_t> kinds;     // mf_water_kind
    std::vector<float> drainage;    // square metres draining through each texel
    std::vector<uint32_t> drainsTo; // next texel towards the sea; UINT32_MAX at sea
    std::shared_ptr<const DrainageNetwork> landscape; // the landscape stage's network; null if it didn't run
    mf_planet_erosion_timing timing{};
};

// Erodes the planet's noise over a cube-sphere of 6 faces of
// params.resolution^2 texels (face, row, column; addressed as sdeCubeFace in
// sde_terrain.h), droplets crossing face edges so there's no border, and
// draining to the sea or into lakes. Ignores any erosion planet already
// has. params must be valid (mf_erode_planet checks).
PlanetBake bakePlanetErosion(const sde::SdePlanet& planet, const mf_planet_erosion_params& params);

// The same passes on a size x size tile of heights cell metres apart,
// eroded in place: its outer ring is fixed and is where water leaves.
// Fills the bake's water, kinds, drainage, drainsTo and timing (offsets
// stay empty). params must be valid; resolution and landscape are ignored.
PlanetBake erodeTile(const mf_planet_erosion_params& params, uint32_t size, float cell, std::vector<float>& heights);

// radius: the planet's, for the landscape stage's spacing.
bool isValid(const mf_planet_erosion_params& p, float radius);

// The cubic B-spline coefficients sdePlanetErosion reads for 6 faces of
// n x n offsets, so the spline passes through each offset: the inverse of
// the spline's (1 4 1) / 6 weights along rows then columns, with the faces'
// edges mirrored as sdePlanetErosion mirrors them.
std::vector<float> splineCoefficients(const std::vector<float>& offsets, uint32_t n);

} // namespace manifold
