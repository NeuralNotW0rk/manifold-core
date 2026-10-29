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

SDE_FN float sdeFractalUnits(SdeFractal fractal, float3 origin)
{
    SdeFoldState z = sdeFoldStart(origin);
    uint loopEnd = fractal.headCount + fractal.loopCount;
    for (uint i = 0u; i < fractal.headCount; i++)
        z = sdeFractalStep(z, sdeLoadFractalStep(fractal, i), origin);
    for (uint n = 0u; n < fractal.iterations; n++)
        for (uint j = fractal.headCount; j < loopEnd; j++)
            z = sdeFractalStep(z, sdeLoadFractalStep(fractal, j), origin);
    for (uint t = loopEnd; t < fractal.stepCount; t++)
        z = sdeFractalStep(z, sdeLoadFractalStep(fractal, t), origin);
    return z.d;
}

#endif // SDE_FRACTAL_INTERPRETER_H
