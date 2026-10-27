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

// Heightfields aren't true distance fields; scaling by a Lipschitz bound keeps
// raymarchers from stepping through steep slopes. Lower it if you see holes.
static const float kSdeStepScale = 0.35f;

struct SdeTerrain
{
    uint seed;
    float baseHeight;
    float amplitude;
    float frequency;
    uint octaves;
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
SDE_FN float sdeLattice(int ix, int iz, uint seed)
{
    uint h = sdeHash(uint(ix) * 0x8da6b343u ^ uint(iz) * 0xd8163841u ^ seed * 0xcb1ab31fu);
    return float(h & 0x00ffffffu) / 16777216.0f;
}

SDE_FN float sdeValueNoise(float x, float z, uint seed)
{
    float fx = floor(x);
    float fz = floor(z);
    int ix = int(fx);
    int iz = int(fz);
    float tx = x - fx;
    float tz = z - fz;
    // Quintic fade keeps normals continuous across cells.
    float ux = tx * tx * tx * (tx * (tx * 6.0f - 15.0f) + 10.0f);
    float uz = tz * tz * tz * (tz * (tz * 6.0f - 15.0f) + 10.0f);
    float a = sdeLattice(ix, iz, seed);
    float b = sdeLattice(ix + 1, iz, seed);
    float c = sdeLattice(ix, iz + 1, seed);
    float d = sdeLattice(ix + 1, iz + 1, seed);
    return lerp(lerp(a, b, ux), lerp(c, d, ux), uz);
}

SDE_FN float sdeTerrainHeight(SdeTerrain t, float x, float z)
{
    float sum = 0.0f;
    float norm = 0.0f;
    float amp = 0.5f;
    float freq = t.frequency;
    for (uint i = 0u; i < t.octaves; i++)
    {
        sum += amp * sdeValueNoise(x * freq, z * freq, t.seed + i * 1013u);
        norm += amp;
        amp *= 0.5f;
        freq *= 2.0f;
    }
    float n = sum / max(norm, 0.000001f);
    // Squaring flattens valleys and sharpens peaks.
    return t.baseHeight + t.amplitude * n * n;
}

SDE_FN float sdeTerrain(SdeTerrain t, float3 p)
{
    return (p.y - sdeTerrainHeight(t, p.x, p.z)) * kSdeStepScale;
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
