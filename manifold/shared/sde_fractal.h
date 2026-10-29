// Fractals composed from fold steps, shared like sde_terrain.h (include that
// first). The step model follows PySpace (github.com/HackerPoet/PySpace):
// folds move the point, shapes measure a distance from wherever the folds
// took it, and w tracks how much the folds have scaled space so distances
// can be divided back down. Mirror folds and rotations are isometries and
// leave w alone; scales and the sphere fold multiply it.
//
// Like the carve grid, this file never touches memory. Before including it,
// the host defines:
//
//   struct SdeFractal { ...; float3 center; float scale; float boundRadius; float stepScale;
//                       uint iterations; uint headCount; uint loopCount; uint stepCount; };
//   SdeFractalStep sdeLoadFractalStep(SdeFractal fractal, uint index); // index < stepCount
//
// (SdeFractalStep lives in sde_terrain.h so the loader can be written first.)
//
// with the data from mf_get_fractal (stepCount 0 means the world is the planet).
#ifndef SDE_FRACTAL_H
#define SDE_FRACTAL_H

// Step ops, mirroring mf_fold_op in manifold.h.
SDE_CONST uint kSdeFoldAbs = 1u;
SDE_CONST uint kSdeFoldPlane = 2u;
SDE_CONST uint kSdeFoldBox = 3u;
SDE_CONST uint kSdeFoldSphere = 4u;
SDE_CONST uint kSdeFoldMenger = 5u;
SDE_CONST uint kSdeFoldSierpinski = 6u;
SDE_CONST uint kSdeFoldScaleTranslate = 7u;
SDE_CONST uint kSdeFoldScaleOrigin = 8u;
SDE_CONST uint kSdeFoldRotateX = 9u;
SDE_CONST uint kSdeFoldRotateY = 10u;
SDE_CONST uint kSdeFoldRotateZ = 11u;
SDE_CONST uint kSdeFoldRepeat = 12u;
SDE_CONST uint kSdeShapeSphere = 64u;
SDE_CONST uint kSdeShapeBox = 65u;
SDE_CONST uint kSdeShapeTetrahedron = 66u;

// Rays outside the bound sphere by more than this fraction of its radius
// take the distance to it and skip the iterations.
SDE_CONST float kSdeFractalBoundSkip = 0.01f;

// The point being folded, its scale factor and the nearest shape so far.
struct SdeFoldState
{
    float3 p;
    float w;
    float d;
};

SDE_FN float sdeFoldRepeatAxis(float x, float period)
{
    if (period <= 0.0f)
        return x;
    float y = x - 0.5f * period;
    return abs(y - period * floor(y / period) - 0.5f * period);
}

SDE_FN float sdeShapeDistance(float3 p, SdeFractalStep s)
{
    float3 q = p - s.v;
    if (s.op == kSdeShapeSphere)
        return length(q) - s.k;
    if (s.op == kSdeShapeBox)
    {
        float ax = abs(q.x) - s.u.x;
        float ay = abs(q.y) - s.u.y;
        float az = abs(q.z) - s.u.z;
        float outside = length(float3(max(ax, 0.0f), max(ay, 0.0f), max(az, 0.0f)));
        return min(max(max(ax, ay), az), 0.0f) + outside;
    }
    // Tetrahedron: the four face planes, scaled to true distance.
    float md = max(max(-q.x - q.y - q.z, q.x + q.y - q.z), max(-q.x + q.y + q.z, q.x - q.y + q.z));
    return (md - s.k) * 0.57735027f;
}

// Applies one step. origin is the evaluated point in fractal units, which
// the Mandelbox's scale-origin step adds back each iteration.
SDE_FN SdeFoldState sdeFractalStep(SdeFoldState z, SdeFractalStep s, float3 origin)
{
    uint op = s.op;
    if (op == kSdeFoldBox)
    {
        z.p = float3(2.0f * max(min(z.p.x, s.v.x), -s.v.x) - z.p.x,
                     2.0f * max(min(z.p.y, s.v.y), -s.v.y) - z.p.y,
                     2.0f * max(min(z.p.z, s.v.z), -s.v.z) - z.p.z);
    }
    else if (op == kSdeFoldSphere)
    {
        // u.x and u.y are the minimum and fixed radii, squared.
        float f = max(s.u.y / max(s.u.x, dot(z.p, z.p)), 1.0f);
        z.p = z.p * f;
        z.w = z.w * f;
    }
    else if (op == kSdeFoldScaleOrigin)
    {
        z.p = z.p * s.k + origin;
        z.w = z.w * abs(s.k) + 1.0f;
    }
    else if (op == kSdeFoldScaleTranslate)
    {
        z.p = z.p * s.k + s.v;
        z.w = z.w * abs(s.k);
    }
    else if (op == kSdeFoldAbs)
    {
        z.p = float3(abs(z.p.x - s.v.x) + s.v.x, abs(z.p.y - s.v.y) + s.v.y, abs(z.p.z - s.v.z) + s.v.z);
    }
    else if (op == kSdeFoldMenger)
    {
        float x = z.p.x;
        float y = z.p.y;
        float zz = z.p.z;
        float a = min(x - y, 0.0f);
        x -= a;
        y += a;
        a = min(x - zz, 0.0f);
        x -= a;
        zz += a;
        a = min(y - zz, 0.0f);
        y -= a;
        zz += a;
        z.p = float3(x, y, zz);
    }
    else if (op == kSdeFoldSierpinski)
    {
        float x = z.p.x;
        float y = z.p.y;
        float zz = z.p.z;
        float a = min(x + y, 0.0f);
        x -= a;
        y -= a;
        a = min(x + zz, 0.0f);
        x -= a;
        zz -= a;
        a = min(y + zz, 0.0f);
        y -= a;
        zz -= a;
        z.p = float3(x, y, zz);
    }
    else if (op == kSdeFoldPlane)
    {
        z.p = z.p - s.v * (2.0f * min(0.0f, dot(z.p, s.v) - s.k));
    }
    else if (op == kSdeFoldRotateX)
    {
        // u.x and u.y are the sine and cosine of the angle.
        z.p = float3(z.p.x, s.u.y * z.p.y + s.u.x * z.p.z, s.u.y * z.p.z - s.u.x * z.p.y);
    }
    else if (op == kSdeFoldRotateY)
    {
        z.p = float3(s.u.y * z.p.x - s.u.x * z.p.z, z.p.y, s.u.y * z.p.z + s.u.x * z.p.x);
    }
    else if (op == kSdeFoldRotateZ)
    {
        z.p = float3(s.u.y * z.p.x + s.u.x * z.p.y, s.u.y * z.p.y - s.u.x * z.p.x, z.p.z);
    }
    else if (op == kSdeFoldRepeat)
    {
        z.p = float3(sdeFoldRepeatAxis(z.p.x, s.v.x), sdeFoldRepeatAxis(z.p.y, s.v.y),
                     sdeFoldRepeatAxis(z.p.z, s.v.z));
    }
    else
    {
        z.d = min(z.d, sdeShapeDistance(z.p, s) / z.w);
    }
    return z;
}

// Distance estimate to the fractal, in metres.
SDE_FN float sdeFractal(SdeFractal fractal, float3 p)
{
    float3 rel = p - fractal.center;
    float toBound = length(rel) - fractal.boundRadius;
    if (fractal.boundRadius > 0.0f && toBound > kSdeFractalBoundSkip * fractal.boundRadius)
        return toBound; // the fractal lies inside the bound, so it's at least this far

    float3 origin = rel * (1.0f / fractal.scale);
    SdeFoldState z;
    z.p = origin;
    z.w = 1.0f;
    z.d = 1.0e20f;
    uint loopEnd = fractal.headCount + fractal.loopCount;
    for (uint i = 0u; i < fractal.headCount; i++)
        z = sdeFractalStep(z, sdeLoadFractalStep(fractal, i), origin);
    for (uint n = 0u; n < fractal.iterations; n++)
        for (uint j = fractal.headCount; j < loopEnd; j++)
            z = sdeFractalStep(z, sdeLoadFractalStep(fractal, j), origin);
    for (uint t = loopEnd; t < fractal.stepCount; t++)
        z = sdeFractalStep(z, sdeLoadFractalStep(fractal, t), origin);

    float d = z.d * fractal.scale * fractal.stepScale;
    if (fractal.boundRadius > 0.0f)
        d = max(d, toBound);
    return d;
}

// The world before carves: the fractal when one is set, else the planet.
SDE_FN float sdeWorld(SdePlanet planet, SdeFractal fractal, float3 p)
{
    if (fractal.stepCount > 0u)
        return sdeFractal(fractal, p);
    return sdePlanet(planet, p);
}

#endif // SDE_FRACTAL_H
