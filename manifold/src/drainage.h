// The planet's coarse drainage network (mf_planet_drainage): an irregular
// mesh of nodes over the sphere, its ground, where water stands and where it
// flows. Phase one of two-scale erosion: the coarse network will carry the
// large-scale processes (valleys, rivers), the cube-sphere the fine ones.
#pragma once

#include "manifold.h"
#include "sde/sde_cpu.h"

#include <cstdint>
#include <vector>

namespace manifold {

struct SphereMesh {
    std::vector<sde::float3> dirs;  // unit directions from the planet's centre
    std::vector<uint32_t> start;    // node i's neighbours are adj[start[i] .. start[i + 1])
    std::vector<uint32_t> adj;
    std::vector<uint32_t> triangles; // 3 nodes each
    std::vector<float> area;        // square metres of ground each node stands for; they sum to the sphere's
    float spacing = 0.0f;           // mean metres between neighbours
};

// A geodesic sphere (an icosahedron, its faces cut into frequency^2
// triangles) of radius metres, each node then moved at random in its
// tangent plane by up to jitter times the spacing.
SphereMesh makeSphereMesh(uint32_t frequency, float radius, float jitter, uint32_t seed);

// The frequency that puts neighbours about spacing metres apart on a sphere
// of radius metres; 0 if that's more than kMaxDrainageFrequency.
uint32_t sphereFrequency(float radius, float spacing);
constexpr uint32_t kMaxDrainageFrequency = 640; // about 4.1 million nodes

struct DrainageNetwork {
    SphereMesh mesh;
    std::vector<float> heights;     // ground, metres above the planet's radius
    std::vector<float> levels;      // water surface; the ground where dry
    std::vector<uint32_t> drainsTo; // next node towards the sea; UINT32_MAX at sea
    std::vector<float> drainage;    // square metres draining through each node, its own included
};

// The planet's noise (any erosion ignored) on a sphere mesh, flooded from
// the sea as mf_erode_planet floods its texels. params must be valid.
DrainageNetwork planetDrainage(const sde::SdePlanet& planet, const mf_drainage_params& params);

bool isValid(const mf_drainage_params& p, float radius);

} // namespace manifold
