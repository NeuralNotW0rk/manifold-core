// Shared SDE source. Manifold compiles it as C++ (through src/sde/sde_cpu.h)
// and the shaders compile it as Slang, so the GPU draws exactly the surface the
// CPU collides with. Slang can also emit HLSL, GLSL, WGSL and Metal from it for
// other engines' hosts; the shared_shader_* tests check that it still does.
// Godot's shading language includes it directly (hosts/godot/project/terrain.gdshader).
//
// Stay inside the subset all of those accept:
//   - types: float, int, uint, float3, and structs of those; no pointers or
//     buffers (sde_carve_grid.h shows how hosts supply buffer reads)
//   - no swizzles; write float3(a, b, c) instead
//   - `f` suffix on every float literal
//   - declare functions SDE_FN and constants SDE_CONST; use only intrinsics
//     sde_cpu.h provides
//   - include guards, not #pragma once
#ifndef SDE_TERRAIN_H
#define SDE_TERRAIN_H

// Languages without `static` (Godot's) define this as plain `const`.
#ifndef SDE_CONST
#define SDE_CONST static const
#endif

// Displaced surfaces aren't true distance fields; scaling by a Lipschitz bound
// keeps raymarchers from stepping through steep slopes. Lower it if you see holes.
SDE_CONST float kSdeStepScale = 0.35f;

// A sphere displaced outward by fractal noise. Field order mirrors
// mf_planet_params in manifold.h.
struct SdePlanet
{
    float3 center;
    float radius;    // lowest possible surface, metres from center
    float amplitude; // highest terrain above radius, metres
    float frequency; // features per metre in the first octave
    uint octaves;
    uint seed;
};

// Integer hash so CPU and GPU agree bit for bit (sin-based hashes don't).
SDE_FN uint sdeHash(uint x)
{
    x ^= x >> 16u;
    x *= 0x7feb352du;
    x ^= x >> 15u;
    x *= 0x846ca68bu;
    x ^= x >> 16u;
    return x;
}

// Random value in [0, 1) for an integer lattice point.
SDE_FN float sdeLattice(int ix, int iy, int iz, uint seed)
{
    uint h = sdeHash(uint(ix) * 0x8da6b343u ^ uint(iy) * 0xd8163841u ^ uint(iz) * 0xcb1ab31fu
                     ^ seed * 0x165667b1u);
    return float(h & 0x00ffffffu) / 16777216.0f;
}

// Quintic fade keeps normals continuous across cells.
SDE_FN float sdeFade(float t)
{
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

SDE_FN float sdeValueNoise(float3 p, uint seed)
{
    float fx = floor(p.x);
    float fy = floor(p.y);
    float fz = floor(p.z);
    int ix = int(fx);
    int iy = int(fy);
    int iz = int(fz);
    float ux = sdeFade(p.x - fx);
    float uy = sdeFade(p.y - fy);
    float uz = sdeFade(p.z - fz);
    float x00 = lerp(sdeLattice(ix, iy, iz, seed), sdeLattice(ix + 1, iy, iz, seed), ux);
    float x10 = lerp(sdeLattice(ix, iy + 1, iz, seed), sdeLattice(ix + 1, iy + 1, iz, seed), ux);
    float x01 = lerp(sdeLattice(ix, iy, iz + 1, seed), sdeLattice(ix + 1, iy, iz + 1, seed), ux);
    float x11 = lerp(sdeLattice(ix, iy + 1, iz + 1, seed), sdeLattice(ix + 1, iy + 1, iz + 1, seed), ux);
    return lerp(lerp(x00, x10, uy), lerp(x01, x11, uy), uz);
}

// Terrain height above planet.radius for a unit direction from the center,
// in [0, amplitude]. Noise is sampled on the base sphere, so frequency is per
// metre of ground rather than per radian.
SDE_FN float sdePlanetHeight(SdePlanet planet, float3 dir)
{
    float3 q = dir * planet.radius;
    float sum = 0.0f;
    float norm = 0.0f;
    float amp = 0.5f;
    float freq = planet.frequency;
    for (uint i = 0u; i < planet.octaves; i++)
    {
        sum += amp * sdeValueNoise(q * freq, planet.seed + i * 1013u);
        norm += amp;
        amp *= 0.5f;
        freq *= 2.0f;
    }
    float n = sum / max(norm, 0.000001f);
    // Squaring flattens valleys and sharpens peaks.
    return planet.amplitude * n * n;
}

SDE_FN float sdePlanet(SdePlanet planet, float3 p)
{
    float3 rel = p - planet.center;
    float r = length(rel);
    // All terrain lies in the shell [radius, radius + amplitude]. Below it the
    // surface is at least radius - r away: a guaranteed bound, and larger than
    // the scaled estimate wherever that estimate could be trusted.
    if (r < planet.radius)
        return r - planet.radius;
    float3 dir = rel * (1.0f / max(r, 0.000001f));
    float d = (r - planet.radius - sdePlanetHeight(planet, dir)) * kSdeStepScale;
    // Above the shell the distance to it is exact, so rays from space step fast.
    return max(d, r - planet.radius - planet.amplitude);
}

// Distance at which a ray marched to t counts as touching the surface. CPU
// picking and the GPU raymarcher share it so clicks land on what's drawn.
SDE_FN float sdeHitThreshold(float t)
{
    return 0.0004f * t + 0.001f;
}

SDE_FN float sdeSphere(float3 p, float3 center, float radius)
{
    return length(p - center) - radius;
}

SDE_FN float sdeSubtract(float d, float carved)
{
    return max(d, -carved);
}

// Mirrors mf_carve in manifold.h. 16 bytes with no padding, so an array of
// mf_carve uploads to the GPU as-is.
struct SdeCarve
{
    float3 center;
    float radius;
};

SDE_FN float sdeApplyCarve(float d, float3 p, SdeCarve c)
{
    return sdeSubtract(d, sdeSphere(p, c.center, c.radius));
}

// Carves are looked up through a spatial hash grid so each evaluation tests
// only the carves near p. A carve is listed in every cell its sphere, padded by
// kSdeCarveMargin, overlaps. Cells hash into a power-of-two table without
// storing keys; cells that collide share a list, which only adds tests.
// Carves too big to list cell by cell are "global" and always tested.
// The cell size is a power of two so p / size is exact and CPU and GPU agree
// on every cell.
SDE_CONST float kSdeCarveCellSize = 16.0f;
SDE_CONST float kSdeCarveMargin = 1.0f;

// Mirrors mf_carve_cell in manifold.h.
struct SdeCarveCell
{
    uint offset; // into SdeCarveGrid.carves
    uint count;
};

SDE_FN int sdeCarveCellCoord(float x)
{
    return int(floor(x * (1.0f / kSdeCarveCellSize)));
}

SDE_FN uint sdeCarveSlot(int ix, int iy, int iz, uint cellMask)
{
    return sdeHash(uint(ix) * 0x9e3779b1u ^ uint(iy) * 0x85ebca77u ^ uint(iz) * 0xc2b2ae3du) & cellMask;
}

#endif // SDE_TERRAIN_H
