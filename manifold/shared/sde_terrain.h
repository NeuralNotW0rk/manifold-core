// Shared SDE source. Manifold compiles it as C++ (through src/sde/sde_cpu.h)
// and the shaders compile it as Slang, so the GPU draws exactly the surface the
// CPU collides with.
//
// Stay inside the subset both languages accept:
//   - types: float, int, uint, float3, and structs of those
//   - no swizzles; write float3(a, b, c) instead
//   - `f` suffix on every float literal
//   - declare functions SDE_FN; use only intrinsics sde_cpu.h provides
#pragma once

// Displaced surfaces aren't true distance fields; scaling by a Lipschitz bound
// keeps raymarchers from stepping through steep slopes. Lower it if you see holes.
static const float kSdeStepScale = 0.35f;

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
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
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
    float3 dir = rel * (1.0f / max(r, 0.000001f));
    float d = (r - planet.radius - sdePlanetHeight(planet, dir)) * kSdeStepScale;
    // All terrain lies in the shell [radius, radius + amplitude], which gives
    // exact bounds off the shell: fast steps from space, and no overestimate
    // just beneath the shell where the scaled estimate is least trustworthy.
    d = max(d, r - planet.radius - planet.amplitude);
    if (r < planet.radius)
        d = max(d, r - planet.radius);
    return d;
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
// mf_carve uploads as-is to a StructuredBuffer<SdeCarve>.
struct SdeCarve
{
    float3 center;
    float radius;
};

// Callers loop over their own carve storage (std::vector on the CPU, a storage
// buffer on the GPU) and fold each carve in with this.
SDE_FN float sdeApplyCarve(float d, float3 p, SdeCarve c)
{
    return sdeSubtract(d, sdeSphere(p, c.center, c.radius));
}
