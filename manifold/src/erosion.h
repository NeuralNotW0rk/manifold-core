// Erosion internals shared between erosion.cpp and manifold.cpp.
#pragma once

#include "manifold.h"
#include "sde/sde_cpu.h"

#include <vector>

namespace manifold {

// Erodes the planet's noise over a cube-sphere of 6 faces of
// params.resolution^2 texels (face, row, column; addressed as sdeCubeFace in
// sde_terrain.h), droplets crossing face edges so there's no border, and
// returns the metres each texel moved. Ignores any erosion planet already
// has. params must be valid (mf_erode_planet checks).
std::vector<float> bakePlanetErosion(const sde::SdePlanet& planet, const mf_planet_erosion_params& params);

bool isValid(const mf_planet_erosion_params& p);

} // namespace manifold
