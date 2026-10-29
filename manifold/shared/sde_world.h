// The world before carves: the planet, a fractal, or the two combined.
// Include after sdeFractalUnits is defined, by sde_fractal_interpreter.h or
// by mf_fractal_source's generated code (see sde_fractal.h). The host's
// SdeFractal needs at least these fields, from mf_get_fractal:
//
//   struct SdeFractal { ...; float3 center; float scale; float boundRadius; float stepScale;
//                       uint stepCount; uint combine; float blend;
//                       float regionSize; float regionThreshold; float regionTransition; uint regionSeed; };
//
// stepCount 0 means the world is the planet alone.
#ifndef SDE_WORLD_H
#define SDE_WORLD_H

// Rays outside the bound sphere by more than this fraction of its radius
// take the distance to it and skip the iterations.
SDE_CONST float kSdeFractalBoundSkip = 0.01f;

// sdeFractal in pieces, for CPU code that runs sdeFractalUnits on batches of
// points: the distance to the bound sphere, how far out a point must be for
// that to be the answer, the point in fractal units, and the final distance.
SDE_FN float sdeFractalToBound(SdeFractal fractal, float3 p)
{
    return length(p - fractal.center) - fractal.boundRadius;
}

SDE_FN float sdeFractalSkipDistance(SdeFractal fractal)
{
    if (fractal.boundRadius > 0.0f)
        return kSdeFractalBoundSkip * fractal.boundRadius;
    return 1.0e20f;
}

SDE_FN float3 sdeFractalLocal(SdeFractal fractal, float3 p)
{
    return (p - fractal.center) * (1.0f / fractal.scale);
}

SDE_FN float sdeFractalMetres(SdeFractal fractal, float units, float toBound)
{
    float d = units * fractal.scale * fractal.stepScale;
    if (fractal.boundRadius > 0.0f)
        d = max(d, toBound);
    return d;
}

// Distance estimate to the fractal, in metres.
SDE_FN float sdeFractal(SdeFractal fractal, float3 p)
{
    float toBound = sdeFractalToBound(fractal, p);
    if (toBound > sdeFractalSkipDistance(fractal))
        return toBound; // the fractal lies inside the bound, so it's at least this far
    return sdeFractalMetres(fractal, sdeFractalUnits(fractal, sdeFractalLocal(fractal, p)), toBound);
}

// Combine ops, mirroring mf_combine_op in manifold.h.
SDE_CONST uint kSdeCombineReplace = 0u;
SDE_CONST uint kSdeCombineUnion = 1u;
SDE_CONST uint kSdeCombineSubtract = 2u;
SDE_CONST uint kSdeCombineIntersect = 3u;
SDE_CONST uint kSdeCombineMorph = 4u;

// min(a, b), rounded where a and b are within k of each other (Inigo
// Quilez's quadratic smooth minimum). Its gradient is a weighted mean of a's
// and b's, so it steps no faster than they do, and it never exceeds min(a, b).
SDE_FN float sdeSmoothMin(float a, float b, float k)
{
    if (k <= 0.0f)
        return min(a, b);
    float h = max(k - abs(a - b), 0.0f) / k;
    return min(a, b) - h * h * k * 0.25f;
}

// The planet's and the fractal's distances combined by a kSdeCombine op.
SDE_FN float sdeCombine(uint op, float planet, float fractal, float blend)
{
    if (op == kSdeCombineUnion)
        return sdeSmoothMin(planet, fractal, blend);
    if (op == kSdeCombineSubtract)
        return -sdeSmoothMin(-planet, fractal, blend);
    if (op == kSdeCombineIntersect)
        return -sdeSmoothMin(-planet, -fractal, blend);
    return fractal;
}

// Morph regions (kSdeCombineMorph): value noise picks planet or fractal
// regions, and across a band around region_threshold the world is a mix of
// the two, weight w from 0 (planet) to 1 (fractal).
//
// sdeValueNoise changes by at most this much per unit of its input: its
// quintic fade's slope peaks at 1.875, and lattice values differ by under 1,
// along each of three axes.
SDE_CONST float kSdeValueNoiseSlope = 3.2476f; // 1.875 * sqrt(3)

// The weight at a point, and how far it is to a point with any other weight
// (0 inside a band): out of a planet region the weight rises from 0, so
// nothing nearer can be anything but planet.
struct SdeRegion
{
    float w;
    float toOther;
};

SDE_FN SdeRegion sdeRegionAt(SdePlanet planet, SdeFractal fractal, float3 p)
{
    float n = sdeValueNoise((p - planet.center) * (1.0f / fractal.regionSize), fractal.regionSeed);
    // A band of noise this wide keeps w's slope (at most 1.5 / width per unit
    // of noise, a smoothstep's) under 1.5 / regionTransition per metre.
    float halfWidth = 0.5f * fractal.regionTransition * kSdeValueNoiseSlope / fractal.regionSize;
    float lo = fractal.regionThreshold - halfWidth;
    float hi = fractal.regionThreshold + halfWidth;
    float t = min(max((n - lo) / (hi - lo), 0.0f), 1.0f);
    SdeRegion r;
    r.w = t * t * (3.0f - 2.0f * t);
    float metresPerNoise = fractal.regionSize / kSdeValueNoiseSlope;
    r.toOther = max(max(lo - n, n - hi), 0.0f) * metresPerNoise;
    return r;
}

// The world at a point in region r, from the planet's distance a and the
// fractal's b. The surface is the zero set of F = a + (b - a) * w. A safe
// step is the smaller of how far the surface of the point's own region could
// be (|a| or |b|; none in a band) and how far a band's surface could be: at
// least the way to the band, and at least how far F can't reach zero, by
// either of two bounds:
//   - F lies between a and b, so where they agree on air (or rock) it can't
//     be zero before one of them is: min(|a|, |b|) metres away.
//   - With a and b changing by at most 1 per metre and w by at most
//     k = 1.5 / regionTransition, F's slope within r metres is at most
//     s + 2 k r, where s = 1 + k |a - b|; so F can't reach zero before
//     s r + k r^2 = |F|.
// The first is the big one high above the ground; the second near it,
// where a or b crosses zero but F needn't.
SDE_FN float sdeMorph(SdeFractal fractal, SdeRegion r, float a, float b)
{
    float f = a + (b - a) * r.w;
    float k = 1.5f / fractal.regionTransition;
    float s = 1.0f + k * abs(a - b);
    float inner = 2.0f * abs(f) / (s + sqrt(s * s + 4.0f * k * abs(f)));
    if ((a < 0.0f) == (b < 0.0f))
        inner = max(inner, min(abs(a), abs(b)));
    float own = 1.0e20f;
    if (r.w <= 0.0f)
        own = abs(a);
    if (r.w >= 1.0f)
        own = abs(b);
    float d = min(own, max(r.toOther, inner));
    if (f < 0.0f)
        return -d;
    return d;
}

SDE_FN float sdeWorld(SdePlanet planet, SdeFractal fractal, float3 p)
{
    if (fractal.stepCount == 0u)
        return sdePlanet(planet, p);
    if (fractal.combine == kSdeCombineMorph) {
        // Each side is evaluated only when it can matter.
        SdeRegion r = sdeRegionAt(planet, fractal, p);
        if (r.w <= 0.0f) {
            float a = sdePlanet(planet, p);
            if (r.toOther >= abs(a))
                return a;
            return sdeMorph(fractal, r, a, sdeFractal(fractal, p));
        }
        float b = sdeFractal(fractal, p);
        if (r.w >= 1.0f && r.toOther >= abs(b))
            return b;
        return sdeMorph(fractal, r, sdePlanet(planet, p), b);
    }
    float d = sdeFractal(fractal, p);
    if (fractal.combine == kSdeCombineReplace)
        return d;
    return sdeCombine(fractal.combine, sdePlanet(planet, p), d, fractal.blend);
}

#endif // SDE_WORLD_H
