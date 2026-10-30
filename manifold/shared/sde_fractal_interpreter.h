// Runs a fractal's steps from a buffer (include sde_fractal.h first). The
// alternative is mf_fractal_source's generated code; see sde_fractal.h.
//
// Like the carve grid, this file never touches memory. Before including it,
// the host defines (besides the SdeFractal fields sde_world.h needs):
//
//   struct SdeFractal { ...; uint iterations; uint headCount; uint loopCount; };
//   SdeFractalStep sdeLoadFractalStep(SdeFractal fractal, uint index); // index < stepCount
//
// with the data from mf_get_fractal. Steps [0, headCount) run once, then
// [headCount, headCount + loopCount) repeat iterations times, then the rest
// run once.
#ifndef SDE_FRACTAL_INTERPRETER_H
#define SDE_FRACTAL_INTERPRETER_H

// detail as in sde_fractal.h.
SDE_FN float sdeFractalUnits(SdeFractal fractal, float3 origin, float detail)
{
    SdeFoldState z = sdeFoldStart(origin);
    uint loopEnd = fractal.headCount + fractal.loopCount;
    for (uint i = 0u; i < fractal.headCount; i++)
        z = sdeFractalStep(z, sdeLoadFractalStep(fractal, i), origin);
    uint passes = 0u;
    for (uint n = 0u; n < fractal.iterations; n++) {
        if (sdeFractalStops(z, detail) == 1u)
            break;
        for (uint j = fractal.headCount; j < loopEnd; j++)
            z = sdeFractalStep(z, sdeLoadFractalStep(fractal, j), origin);
        passes = n + 1u;
    }
    if (passes == fractal.iterations) {
        for (uint t = loopEnd; t < fractal.stepCount; t++)
            z = sdeFractalStep(z, sdeLoadFractalStep(fractal, t), origin);
        return z.d;
    }
    // Stopped: z is the coarse level; one pass more makes the fine one.
    SdeFoldState coarse = z;
    for (uint k = fractal.headCount; k < loopEnd; k++)
        z = sdeFractalStep(z, sdeLoadFractalStep(fractal, k), origin);
    float coarseW = coarse.w;
    float fineW = z.w;
    for (uint u = loopEnd; u < fractal.stepCount; u++) {
        z = sdeFractalStep(z, sdeLoadFractalStep(fractal, u), origin);
        coarse = sdeFractalStep(coarse, sdeLoadFractalStep(fractal, u), origin);
    }
    return sdeFractalBlend(coarse.d, z.d, coarseW, fineW, detail);
}

// The same steps keeping orbit traps (see sde_fractal.h); the steps after
// the loop don't move them.
SDE_FN SdeOrbitTrap sdeFractalTrap(SdeFractal fractal, float3 origin, float detail)
{
    SdeFoldState z = sdeFoldStart(origin);
    uint loopEnd = fractal.headCount + fractal.loopCount;
    for (uint i = 0u; i < fractal.headCount; i++)
        z = sdeFractalStep(z, sdeLoadFractalStep(fractal, i), origin);
    SdeOrbitTrap trap = sdeOrbitTrapAdd(sdeOrbitTrapStart(), z, 0.0f);
    uint passes = 0u;
    for (uint n = 0u; n < fractal.iterations; n++) {
        if (sdeFractalStops(z, detail) == 1u)
            break;
        for (uint j = fractal.headCount; j < loopEnd; j++)
            z = sdeFractalStep(z, sdeLoadFractalStep(fractal, j), origin);
        passes = n + 1u;
        trap = sdeOrbitTrapAdd(trap, z, float(passes));
    }
    if (passes == fractal.iterations)
        return trap;
    float coarseW = z.w;
    for (uint k = fractal.headCount; k < loopEnd; k++)
        z = sdeFractalStep(z, sdeLoadFractalStep(fractal, k), origin);
    SdeOrbitTrap fine = sdeOrbitTrapAdd(trap, z, float(passes + 1u));
    return sdeOrbitTrapBlend(trap, fine, sdeFractalBlendWeight(coarseW, z.w, detail));
}

#endif // SDE_FRACTAL_INTERPRETER_H
