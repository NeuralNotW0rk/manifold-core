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

struct Params
{
    SdePlanet planet;
    SdeCarveGrid carveGrid;
};
ConstantBuffer<Params> gParams;
StructuredBuffer<float3> gPoints;
RWStructuredBuffer<float> gDistances;

[shader("compute")]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    float3 p = gPoints[id.x];
    gDistances[id.x] = sdeApplyCarveGrid(sdePlanet(gParams.planet, p), p, gParams.carveGrid);
}
