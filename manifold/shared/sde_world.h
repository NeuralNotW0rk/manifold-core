// The world before carves: a fractal when one is set, else the planet.
// Include after sdeFractalUnits is defined, by sde_fractal_interpreter.h or
// by mf_fractal_source's generated code (see sde_fractal.h). The host's
// SdeFractal needs at least these fields, from mf_get_fractal:
//
//   struct SdeFractal { ...; float3 center; float scale; float boundRadius; float stepScale;
//                       uint stepCount; };
//
// stepCount 0 means the world is the planet.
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

SDE_FN float sdeWorld(SdePlanet planet, SdeFractal fractal, float3 p)
{
    if (fractal.stepCount > 0u)
        return sdeFractal(fractal, p);
    return sdePlanet(planet, p);
}

#endif // SDE_WORLD_H
