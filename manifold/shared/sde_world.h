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

// Distance estimate to the fractal, in metres.
SDE_FN float sdeFractal(SdeFractal fractal, float3 p)
{
    float3 rel = p - fractal.center;
    float toBound = length(rel) - fractal.boundRadius;
    if (fractal.boundRadius > 0.0f && toBound > kSdeFractalBoundSkip * fractal.boundRadius)
        return toBound; // the fractal lies inside the bound, so it's at least this far

    float d = sdeFractalUnits(fractal, rel * (1.0f / fractal.scale)) * fractal.scale * fractal.stepScale;
    if (fractal.boundRadius > 0.0f)
        d = max(d, toBound);
    return d;
}

SDE_FN float sdeWorld(SdePlanet planet, SdeFractal fractal, float3 p)
{
    if (fractal.stepCount > 0u)
        return sdeFractal(fractal, p);
    return sdePlanet(planet, p);
}

#endif // SDE_WORLD_H
