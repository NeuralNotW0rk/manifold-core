// Portability check: the shared SDE code bound the way a non-Vulkan host would,
// through StructuredBuffers instead of device addresses. CTest compiles this
// for HLSL, GLSL, WGSL and Metal so shared code can't drift back to
// Vulkan-only features. It only proves Slang accepts it; each engine's own
// compiler still has the last word.

#define SDE_FN
#include "sde_terrain.h"

StructuredBuffer<SdeCarveCell> gCarveCells;
StructuredBuffer<SdeCarve> gCarves;

struct SdeCarveGrid
{
    uint cellMask;
    uint globalCount;
    uint listedCount;
    float3 addMin;
    float3 addMax;
};
SdeCarveCell sdeLoadCarveCell(SdeCarveGrid grid, uint slot) { return gCarveCells[slot]; }
SdeCarve sdeLoadCarve(SdeCarveGrid grid, uint index) { return gCarves[index]; }

#include "sde_carve_grid.h"

StructuredBuffer<SdeFractalStep> gFractalSteps;

struct SdeFractal
{
    float3 center;
    float scale;
    float boundRadius;
    float stepScale;
    uint iterations;
    uint headCount;
    uint loopCount;
    uint stepCount;
    uint combine;
    float blend;
    uint regions;
    float regionSize;
    float regionFraction;
    float regionTransition;
    uint regionSeed;
    float regionJitter;
    float regionWarp;
    float regionWarpSize;
    uint regionAnchor;
    float regionRotation;
    float regionScaleRange;
};

SdeFractalStep sdeLoadFractalStep(SdeFractal fractal, uint index) { return gFractalSteps[index]; }

#include "sde_fractal.h"
#include "sde_fractal_interpreter.h"
#include "sde_world.h"

struct Params
{
    SdePlanet planet;
    SdeCarveGrid carveGrid;
    SdeFractal fractal;
    float detail; // metres, as in sde_world.h
};
ConstantBuffer<Params> gParams;
StructuredBuffer<float3> gPoints;
RWStructuredBuffer<float> gDistances;
RWStructuredBuffer<SdeOrbitTrap> gTraps;

[shader("compute")]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    float3 p = gPoints[id.x];
    gDistances[id.x] = sdeApplyCarveGrid(sdeWorld(gParams.planet, gParams.fractal, p, gParams.detail), p, gParams.carveGrid);
    gTraps[id.x] = sdeWorldTrap(gParams.planet, gParams.fractal, p, gParams.detail);
}
