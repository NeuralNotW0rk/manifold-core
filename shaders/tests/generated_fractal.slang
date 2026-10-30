// Compiles a fractal from mf_fractal_source (fractal_generated.h, found on
// the include path) against the shared headers, the way a host specialising
// its shader would. CTest writes one per preset and compiles each for every
// target, so generated code can't drift out of the shared subset either.

#define SDE_FN
#include "sde_terrain.h"
#include "sde_fractal.h"

struct SdeFractal
{
    float3 center;
    float scale;
    float boundRadius;
    float stepScale;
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

#include "fractal_generated.h"
#include "sde_world.h"

struct Params
{
    SdePlanet planet;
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
    gDistances[id.x] = sdeWorld(gParams.planet, gParams.fractal, p, gParams.detail);
    gTraps[id.x] = sdeWorldTrap(gParams.planet, gParams.fractal, p, gParams.detail);
}
