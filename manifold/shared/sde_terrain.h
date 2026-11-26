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
// mf_planet_params in manifold.h. 32 bytes, a multiple of 16, so std430 and
// scalar layouts agree on where whatever follows it starts.
struct SdePlanet
{
    float3 center;
    float radius;    // lowest possible surface, metres from center
    float amplitude; // highest terrain above radius, metres
    float frequency; // features per metre in the first octave
    uint octaves;
    uint seed;
#ifdef SDE_PLANET_EROSION_FIELDS
    SDE_PLANET_EROSION_FIELDS
#endif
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

// A hash of an integer lattice point.
SDE_FN uint sdeLatticeHash(int ix, int iy, int iz, uint seed)
{
    return sdeHash(uint(ix) * 0x8da6b343u ^ uint(iy) * 0xd8163841u ^ uint(iz) * 0xcb1ab31fu ^ seed * 0x165667b1u);
}

// Random value in [0, 1) for an integer lattice point.
SDE_FN float sdeLattice(int ix, int iy, int iz, uint seed)
{
    return float(sdeLatticeHash(ix, iy, iz, seed) & 0x00ffffffu) / 16777216.0f;
}

// Quintic fade keeps normals continuous across cells.
SDE_FN float sdeFade(float t)
{
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

// Value noise: random values at the lattice points, blended between. Its
// shapes line up with the lattice's axes (flat spots at the points, creases
// along the lines between), so the terrain uses gradient noise; the water's
// ripples, too small to show it, still use this.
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

// One of the 12 directions to a cube's edge midpoints, picked by hash h,
// dotted with (x, y, z): Perlin's "improved noise" gradients.
SDE_FN float sdeGradient(uint h, float x, float y, float z)
{
    uint k = h % 12u;
    uint pair = k / 4u; // 0: x and y, 1: x and z, 2: y and z
    float u = pair < 2u ? x : y;
    float v = pair == 0u ? y : z;
    return ((k & 1u) != 0u ? -u : u) + ((k & 2u) != 0u ? -v : v);
}

// Gradient (Perlin) noise in about [-1, 1], 0 at every lattice point: a
// random slope at each point, blended between. Unlike value noise it has no
// flat spots at the points, so its shapes hardly show the lattice.
SDE_FN float sdeGradientNoise(float3 p, uint seed)
{
    float fx = floor(p.x);
    float fy = floor(p.y);
    float fz = floor(p.z);
    int ix = int(fx);
    int iy = int(fy);
    int iz = int(fz);
    float x = p.x - fx;
    float y = p.y - fy;
    float z = p.z - fz;
    float ux = sdeFade(x);
    float uy = sdeFade(y);
    float uz = sdeFade(z);
    float n000 = sdeGradient(sdeLatticeHash(ix, iy, iz, seed), x, y, z);
    float n100 = sdeGradient(sdeLatticeHash(ix + 1, iy, iz, seed), x - 1.0f, y, z);
    float n010 = sdeGradient(sdeLatticeHash(ix, iy + 1, iz, seed), x, y - 1.0f, z);
    float n110 = sdeGradient(sdeLatticeHash(ix + 1, iy + 1, iz, seed), x - 1.0f, y - 1.0f, z);
    float n001 = sdeGradient(sdeLatticeHash(ix, iy, iz + 1, seed), x, y, z - 1.0f);
    float n101 = sdeGradient(sdeLatticeHash(ix + 1, iy, iz + 1, seed), x - 1.0f, y, z - 1.0f);
    float n011 = sdeGradient(sdeLatticeHash(ix, iy + 1, iz + 1, seed), x, y - 1.0f, z - 1.0f);
    float n111 = sdeGradient(sdeLatticeHash(ix + 1, iy + 1, iz + 1, seed), x - 1.0f, y - 1.0f, z - 1.0f);
    float y0 = lerp(lerp(n000, n100, ux), lerp(n010, n110, ux), uy);
    float y1 = lerp(lerp(n001, n101, ux), lerp(n011, n111, ux), uy);
    return lerp(y0, y1, uz);
}

// A fixed rotation (orthonormal, about no axis the lattice favours).
SDE_FN float3 sdeTurn(float3 p)
{
    return float3(0.80f * p.y + 0.60f * p.z, -0.80f * p.x + 0.36f * p.y - 0.48f * p.z,
                  -0.60f * p.x - 0.48f * p.y + 0.64f * p.z);
}

// Cube-sphere addressing, shared with mf_erode_planet (manifold.h). A unit
// direction lies on the face of its largest component, at tangent-plane
// coordinates (s, t) in [-1, 1]:
//   face 0 +X: s = -z/x, t = y/x      face 1 -X: s = z/|x|,  t = y/|x|
//   face 2 +Y: s = x/y,  t = -z/y     face 3 -Y: s = x/|y|,  t = z/|y|
//   face 4 +Z: s = x/z,  t = y/z      face 5 -Z: s = -x/|z|, t = y/|z|
// Texels are equal-angle: texel i of n spans atan(s) in
// [(2i/n - 1), (2(i+1)/n - 1)] * pi/4, so sizes vary by under 1.5x.
// Returns (face, s, t) with face as a float.
SDE_FN float3 sdeCubeFace(float3 dir)
{
    float ax = abs(dir.x);
    float ay = abs(dir.y);
    float az = abs(dir.z);
    if (ax >= ay && ax >= az)
    {
        if (dir.x > 0.0f)
            return float3(0.0f, -dir.z / ax, dir.y / ax);
        return float3(1.0f, dir.z / ax, dir.y / ax);
    }
    if (ay >= az)
    {
        if (dir.y > 0.0f)
            return float3(2.0f, dir.x / ay, -dir.z / ay);
        return float3(3.0f, dir.x / ay, dir.z / ay);
    }
    if (dir.z > 0.0f)
        return float3(4.0f, dir.x / az, dir.y / az);
    return float3(5.0f, -dir.x / az, dir.y / az);
}

// Continuous texel coordinate of tangent coordinate s on a face n texels
// wide: texel i's centre is at i.
SDE_FN float sdeCubeTexel(float s, uint n)
{
    return (atan(s) * 1.27323954f + 1.0f) * 0.5f * float(n) - 0.5f;
}

// Optional baked planet erosion (mf_erode_planet): metres added to the
// noise's height, blended between texels by a uniform cubic B-spline over
// the 4 x 4 texels around (mirrored at each face's edge). Bilinear blending
// would kink the slope at every texel edge, which light shows as lines on
// the texel grid; the B-spline's slope and curvature are continuous. What
// it reads are the spline's coefficients (mf_planet_erosion_view.spline),
// prefiltered so it passes through every texel's offset exactly. Hosts that
// want it define, before including this file:
//   SDE_PLANET_EROSION                        turns it on
//   SDE_PLANET_EROSION_FIELDS                 optional extra SdePlanet members
//   SDE_PLANET_EROSION_SIZE(planet)           texels per face edge as uint, 0 for none
//   SDE_PLANET_EROSION_LOAD(planet, f, x, y)  coefficient at face f (uint), texel x, y (int)
// with the data mf_get_planet_erosion gives (its spline).
#ifdef SDE_PLANET_EROSION
// Texel index i mirrored into [0, top] (the prefilter's boundary).
SDE_FN int sdeErosionIndex(int i, int top)
{
    return i < 0 ? -i : (i > top ? 2 * top - i : i);
}

// One row of the B-spline: texels ix - 1 .. ix + 2 of row y, weighted.
SDE_FN float sdeErosionRow(SdePlanet planet, uint face, int ix, int y, int top, float w0, float w1, float w2,
                           float w3)
{
    return w0 * SDE_PLANET_EROSION_LOAD(planet, face, sdeErosionIndex(ix - 1, top), y)
         + w1 * SDE_PLANET_EROSION_LOAD(planet, face, sdeErosionIndex(ix, top), y)
         + w2 * SDE_PLANET_EROSION_LOAD(planet, face, sdeErosionIndex(ix + 1, top), y)
         + w3 * SDE_PLANET_EROSION_LOAD(planet, face, sdeErosionIndex(ix + 2, top), y);
}

SDE_FN float sdePlanetErosion(SdePlanet planet, float3 dir)
{
    uint n = SDE_PLANET_EROSION_SIZE(planet);
    if (n == 0u)
        return 0.0f;
    float3 c = sdeCubeFace(dir);
    uint face = uint(c.x);
    float last = float(n - 1u);
    float x = clamp(sdeCubeTexel(c.y, n), 0.0f, last);
    float y = clamp(sdeCubeTexel(c.z, n), 0.0f, last);
    float fx = floor(x);
    float fy = floor(y);
    int ix = int(fx);
    int iy = int(fy);
    int top = int(n) - 1;
    // Uniform cubic B-spline weights for the texels at -1, 0, +1 and +2.
    float u = x - fx;
    float su = 1.0f - u;
    float u3 = u * u * u;
    float x0 = su * su * su * (1.0f / 6.0f);
    float x1 = (3.0f * u3 - 6.0f * u * u + 4.0f) * (1.0f / 6.0f);
    float x2 = (-3.0f * u3 + 3.0f * u * u + 3.0f * u + 1.0f) * (1.0f / 6.0f);
    float x3 = u3 * (1.0f / 6.0f);
    float v = y - fy;
    float sv = 1.0f - v;
    float v3 = v * v * v;
    float y0 = sv * sv * sv * (1.0f / 6.0f);
    float y1 = (3.0f * v3 - 6.0f * v * v + 4.0f) * (1.0f / 6.0f);
    float y2 = (-3.0f * v3 + 3.0f * v * v + 3.0f * v + 1.0f) * (1.0f / 6.0f);
    float y3 = v3 * (1.0f / 6.0f);
    return y0 * sdeErosionRow(planet, face, ix, sdeErosionIndex(iy - 1, top), top, x0, x1, x2, x3)
         + y1 * sdeErosionRow(planet, face, ix, sdeErosionIndex(iy, top), top, x0, x1, x2, x3)
         + y2 * sdeErosionRow(planet, face, ix, sdeErosionIndex(iy + 1, top), top, x0, x1, x2, x3)
         + y3 * sdeErosionRow(planet, face, ix, sdeErosionIndex(iy + 2, top), top, x0, x1, x2, x3);
}
#endif

// How far fractal gradient noise is spread around 0.5 (see sdeFbm). Gradient
// noise is steeper than value noise for the same spread (it has no flat
// spots), so this halves it: slopes then match the value noise the terrain
// had before (and kSdeStepScale was set for), with heights spread about
// 30% less.
SDE_CONST float kSdeFbmSpread = 0.5f;

// Fractal gradient noise in [0, 1] (octaves halving in weight and doubling
// in frequency), first octave at freq per metre. Each octave is turned
// against the last (sdeTurn), so their lattices don't line up into a grid.
// Octaves finer than finest per metre are left out (at their mean), for
// callers that can't resolve them.
SDE_FN float sdeFbm(float3 q, float freq, uint octaves, uint seed, float finest)
{
    float sum = 0.0f;
    float norm = 0.0f;
    float amp = 0.5f;
    for (uint i = 0u; i < octaves; i++)
    {
        q = sdeTurn(q);
        if (freq <= finest)
            sum += amp * sdeGradientNoise(q * freq, seed + i * 1013u);
        norm += amp;
        amp *= 0.5f;
        freq *= 2.0f;
    }
    return clamp(0.5f + kSdeFbmSpread * sum / max(norm, 0.000001f), 0.0f, 1.0f);
}

// The planet's noise at a unit direction, in [0, amplitude], with octaves
// finer than finest per metre left out. Noise is sampled on the base
// sphere, so frequency is per metre of ground rather than per radian.
// Squaring it flattens valleys and sharpens peaks.
SDE_FN float sdePlanetShape(SdePlanet planet, float3 dir, float finest)
{
    float n = sdeFbm(dir * planet.radius, planet.frequency, planet.octaves, planet.seed, finest);
    return planet.amplitude * n * n;
}

// Terrain height above planet.radius for a unit direction from the center,
// in [0, amplitude]: the noise, and any baked erosion.
SDE_FN float sdePlanetHeight(SdePlanet planet, float3 dir)
{
    float h = sdePlanetShape(planet, dir, 3.0e38f);
#ifdef SDE_PLANET_EROSION
    // Clamped so the terrain stays in the shell sdePlanet's bounds assume.
    h = clamp(h + sdePlanetErosion(planet, dir), 0.0f, planet.amplitude);
#endif
    return h;
}

SDE_FN float sdePlanet(SdePlanet planet, float3 p)
{
    float3 rel = p - planet.center;
    float r = length(rel);
    // All terrain lies in the shell [radius, radius + amplitude], so below it
    // the surface is at least radius - r away. That and the scaled estimate
    // are both bounds; below the shell take the deeper, so the distance stays
    // continuous across radius (code that sums distances, such as region
    // bands, relies on each changing by at most a metre per metre). Deep
    // enough, radius - r is the deeper whatever the height: skip the noise.
    float below = r - planet.radius;
    if (below * (1.0f - kSdeStepScale) <= -kSdeStepScale * planet.amplitude)
        return below;
    float3 dir = rel * (1.0f / max(r, 0.000001f));
    float d = (below - sdePlanetHeight(planet, dir)) * kSdeStepScale;
    if (below < 0.0f)
        return min(d, below);
    // Above the shell the distance to it is exact, so rays from space step fast.
    return max(d, below - planet.amplitude);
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

SDE_FN float sdeUnion(float d, float added)
{
    return min(d, added);
}

// Carve ops, mirroring mf_carve_op in manifold.h.
SDE_CONST uint kSdeCarveSubtract = 0u;
SDE_CONST uint kSdeCarveAdd = 1u;

// Mirrors mf_carve in manifold.h. 32 bytes with no implicit padding under
// std140, std430 and scalar layouts alike, so an array of mf_carve uploads to
// the GPU as-is.
struct SdeCarve
{
    float3 center;
    float radius;
    uint op;
    uint reserved0;
    uint reserved1;
    uint reserved2;
};

// Carves don't commute, so apply them in the order they were added.
SDE_FN float sdeApplyCarve(float d, float3 p, SdeCarve c)
{
    float s = sdeSphere(p, c.center, c.radius);
    if (c.op == kSdeCarveAdd)
        return sdeUnion(d, s);
    return sdeSubtract(d, s);
}

// Carves are looked up through a spatial hash grid so each evaluation tests
// only the carves near p. A carve is listed in every cell its sphere, padded by
// kSdeCarveMargin, overlaps. Cells hash into a power-of-two table without
// storing keys; cells that collide share a list, which only adds tests.
// Carves too big to list cell by cell are "global": they come first in the
// carve array and are merged into every list, so each list holds every carve
// that can reach its cells in the order they were added. Slots with no
// listed carves point at the globals alone.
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

// One step of a fractal (see sde_fractal.h). Mirrors mf_fractal_step in
// manifold.h: an mf_fold with its parameters prepared on the CPU, so the
// inner loop needs no trigonometry. 32 bytes with no implicit padding.
struct SdeFractalStep
{
    float3 v;
    uint op;
    float3 u;
    float k;
};

#endif // SDE_TERRAIN_H
