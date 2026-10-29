// Fullscreen SDE raymarcher (Phase 1 visual spike).
// The terrain comes from manifold/shared/sde_terrain.h, the same source Manifold
// compiles for CPU queries, so what you see is what physics sees.

#define SDE_FN
#include "sde_terrain.h"

// This host passes the carve grid as Vulkan buffer device addresses; other
// hosts bind it their own way (see sde_carve_grid.h).
struct SdeCarveGrid
{
    SdeCarveCell* cells;
    SdeCarve* carves;
    float3 addMin; uint cellMask;
    float3 addMax; uint globalCount;
    uint listedCount; uint padding0; uint padding1; uint padding2;
};
SdeCarveCell sdeLoadCarveCell(SdeCarveGrid grid, uint slot) { return grid.cells[slot]; }
SdeCarve sdeLoadCarve(SdeCarveGrid grid, uint index) { return grid.carves[index]; }

#include "sde_carve_grid.h"

struct SdeFractal
{
    SdeFractalStep* steps;
    uint headCount; uint loopCount;
    float3 center; float scale;
    float boundRadius; float stepScale; uint iterations; uint stepCount;
    uint combine; float blend; uint regions; float regionSize;
    float regionFraction; float regionTransition; uint regionSeed; float regionJitter;
    float regionWarp; float regionWarpSize; uint regionAnchor; float regionRotation;
    float regionScaleRange; uint padding0; uint padding1; uint padding2;
};
SdeFractalStep sdeLoadFractalStep(SdeFractal fractal, uint index) { return fractal.steps[index]; }

#include "sde_fractal.h"
// The build compiles the interpreter, which runs any fractal. When the world
// changes, the host recompiles with the fractal baked in (mf_fractal_source,
// written to fractal_generated.h), which runs several times faster.
#ifdef MANIFOLD_FRACTAL_GENERATED
#include "fractal_generated.h"
#else
#include "sde_fractal_interpreter.h"
#endif
#include "sde_world.h"

// Must match FrameConstants in hosts/native/src/frame_constants.h.
struct FrameConstants
{
    float3 cameraPos;     float time;
    float3 cameraForward; float tanHalfFov;
    float3 cameraRight;   float aspect;
    float3 cameraUp;      uint maxSteps;
    SdeCarveGrid carveGrid; // pointers are buffer device addresses
    SdePlanet planet;
    SdeFractal fractal;
};

// Push constants hold only the address of this frame's FrameConstants, so
// they never outgrow the 128 bytes Vulkan guarantees.
struct Root
{
    FrameConstants* frame;
};
[[vk::push_constant]]
ConstantBuffer<Root> root;

// Loaded once per invocation by the entry points that need it.
static FrameConstants pc;

static const float kFar = 20000.0f;
static const float3 kSunDir = float3(0.725f, 0.544f, 0.423f);

struct VSOut
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

// One triangle that covers the screen; no vertex buffer needed.
[shader("vertex")]
VSOut vsMain(uint vertexId : SV_VertexID)
{
    float2 uv = float2(float((vertexId << 1) & 2), float(vertexId & 2));
    VSOut o;
    o.position = float4(uv * 2.0f - 1.0f, 0.0f, 1.0f);
    o.uv = uv;
    return o;
}

// Same field as evalSde in manifold/src/manifold.cpp.
// detail: metres, as in sde_world.h. This host draws every iteration.
float map(float3 p, float detail = 0.0f)
{
    return sdeApplyCarveGrid(sdeWorld(pc.planet, pc.fractal, p, detail), p, pc.carveGrid);
}

float3 calcNormal(float3 p, float t)
{
    float e = 0.001f * t + 0.01f; // widen with distance to stop far normals shimmering
    float2 k = float2(1.0f, -1.0f);
    return normalize(k.xyy * map(p + k.xyy * e) + k.yyx * map(p + k.yyx * e)
                   + k.yxy * map(p + k.yxy * e) + k.xxx * map(p + k.xxx * e));
}

float softShadow(float3 ro, float3 rd)
{
    float res = 1.0f;
    float t = 0.5f;
    for (int i = 0; i < 64 && t < 800.0f; i++)
    {
        float h = map(ro + rd * t);
        if (h < 0.001f)
            return 0.0f;
        res = min(res, 10.0f * h / t);
        t += clamp(h, 0.5f, 40.0f);
    }
    return saturate(res);
}

// "Up" is away from the planet centre, not a world axis.
float3 upAt(float3 p)
{
    return normalize(p - pc.planet.center);
}

float3 skyColor(float3 rd)
{
    float elevation = dot(rd, upAt(pc.cameraPos));
    float3 col = lerp(float3(0.75f, 0.82f, 0.9f), float3(0.22f, 0.4f, 0.75f), saturate(elevation * 1.5f));
    float sun = saturate(dot(rd, kSunDir));
    col += float3(1.0f, 0.85f, 0.6f) * (pow(sun, 600.0f) * 8.0f + pow(sun, 8.0f) * 0.25f);
    return col;
}

float3 shade(float3 p, float3 rd, float t)
{
    float3 n = calcNormal(p, t);
    float3 up = upAt(p);
    float flatness = dot(n, up);
    float heightN = saturate((length(p - pc.planet.center) - pc.planet.radius) / max(pc.planet.amplitude, 1.0f));

    float3 grass = float3(0.18f, 0.3f, 0.1f);
    float3 rock = float3(0.35f, 0.3f, 0.26f);
    float3 snow = float3(0.9f, 0.92f, 0.95f);
    float3 albedo = lerp(rock, grass, smoothstep(0.7f, 0.85f, flatness));
    albedo = lerp(albedo, snow, smoothstep(0.55f, 0.7f, heightN) * smoothstep(0.6f, 0.8f, flatness));

    float diffuse = saturate(dot(n, kSunDir)) * softShadow(p + n * 0.05f, kSunDir);
    float skyLight = saturate(0.5f + 0.5f * flatness);
    float3 col = albedo * (float3(1.0f, 0.9f, 0.75f) * 2.5f * diffuse
                         + float3(0.35f, 0.45f, 0.6f) * 0.6f * skyLight);

    float fog = 1.0f - exp(-t * 0.00015f);
    return lerp(col, skyColor(rd), fog);
}

[shader("fragment")]
float4 fsMain(VSOut input) : SV_Target
{
    pc = *root.frame;
    float2 ndc = float2(input.uv.x * 2.0f - 1.0f, 1.0f - input.uv.y * 2.0f);
    float3 rd = normalize(pc.cameraForward
                        + pc.cameraRight * (ndc.x * pc.aspect * pc.tanHalfFov)
                        + pc.cameraUp * (ndc.y * pc.tanHalfFov));
    float3 ro = pc.cameraPos;

    float t = 0.0f;
    for (uint i = 0; i < pc.maxSteps; i++)
    {
        float d = map(ro + rd * t);
        if (d < sdeHitThreshold(t) || t > kFar)
            break;
        t += d;
    }

    // Rays that run out of steps are grazing a ridge; treating them as hits
    // avoids sky-coloured cracks along silhouettes.
    bool hit = t <= kFar;
    float3 col = hit ? shade(ro + rd * t, rd, t) : skyColor(rd);
    col = col / (1.0f + col); // Reinhard; the sRGB swapchain applies gamma
    return float4(col, 1.0f);
}
