// Raymarches Manifold's planet on a fullscreen quad, writing depth, normal and
// albedo so Godot lights, fogs and shadows it like any other surface.
//
// The SDE comes from manifold/shared, included as-is: the build copies the
// headers into shared/ as .gdshaderinc. Godot's language spells a few things
// differently, which the defines below bridge. ManifoldWorld sets the uniforms.
shader_type spatial;
render_mode cull_disabled;

#define SDE_FN
#define SDE_CONST const
#define float3 vec3
#define lerp mix
#include "res://shared/sde_terrain.gdshaderinc"

uniform vec3 planet_center;
uniform float planet_radius;
uniform float planet_amplitude;
uniform float planet_frequency;
uniform int planet_octaves;
uniform int planet_seed;

// The carve grid (mf_get_carve_grid) as float textures: cells hold
// (offset, count), carves hold (center, radius) with the radius negated for
// adds, laid out row by row.
uniform sampler2D carve_cells : filter_nearest, repeat_disable;
uniform sampler2D carves : filter_nearest, repeat_disable;
uniform int carve_cells_width = 1;
uniform int carves_width = 1;
uniform int carve_cell_mask;
uniform int carve_global_count;
uniform int carve_listed_count;
uniform vec3 carve_add_min = vec3(1.0);
uniform vec3 carve_add_max = vec3(-1.0);

uniform int max_steps = 256;
uniform float max_distance = 20000.0;
// Fractal features smaller than this many pixels are left out (see
// sde_fractal.h), which keeps them from sparkling and saves iterations far
// away; 0 draws every iteration everywhere. ManifoldWorld.draw_detail sets it.
uniform float detail_pixels = 1.0;
// Ambient occlusion from the distance field: 0 turns it off, 1 is full
// strength. ao_radius is how far out it looks, as a fraction of the
// distance to the camera, so crevices read alike near and far.
// ManifoldWorld.ambient_occlusion sets the strength.
uniform float ao_strength = 1.0;
uniform float ao_radius = 0.04;

struct SdeCarveGrid
{
    uint cellMask;
    uint globalCount;
    uint listedCount;
    vec3 addMin;
    vec3 addMax;
};

ivec2 texel(uint index, int width)
{
    return ivec2(int(index) % width, int(index) / width);
}

SdeCarveCell sdeLoadCarveCell(SdeCarveGrid grid, uint slot)
{
    vec2 v = texelFetch(carve_cells, texel(slot, carve_cells_width), 0).xy;
    return SdeCarveCell(uint(v.x), uint(v.y));
}

SdeCarve sdeLoadCarve(SdeCarveGrid grid, uint index)
{
    vec4 v = texelFetch(carves, texel(index, carves_width), 0);
    return SdeCarve(v.xyz, abs(v.w), v.w < 0.0 ? kSdeCarveAdd : kSdeCarveSubtract, 0u, 0u, 0u);
}

#include "res://shared/sde_carve_grid.gdshaderinc"

// The fractal (mf_get_fractal); fractal_step_count 0 draws the planet alone.
uniform vec3 fractal_center;
uniform float fractal_scale = 1.0;
uniform float fractal_bound_radius;
uniform float fractal_step_scale = 1.0;
uniform int fractal_step_count;
uniform int fractal_combine;
uniform float fractal_blend;
// mf_region_params; fractal_regions 0 leaves the rest unused.
uniform int fractal_regions;
uniform float fractal_region_size = 1.0;
uniform float fractal_region_fraction;
uniform float fractal_region_transition = 1.0;
uniform int fractal_region_seed;
uniform float fractal_region_jitter;
uniform float fractal_region_warp;
uniform float fractal_region_warp_size = 1.0;
uniform int fractal_region_anchor;
uniform float fractal_region_rotation;
uniform float fractal_region_scale_range;

struct SdeFractal
{
    vec3 center;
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

#include "res://shared/sde_fractal.gdshaderinc"

// MANIFOLD_FRACTAL_BEGIN
// ManifoldWorld replaces everything between these markers with the current
// fractal's steps baked in (mf_fractal_source) whenever the world changes.
SDE_FN float sdeFractalUnits(SdeFractal fractal, vec3 origin, float detail)
{
    return 1.0e20;
}
// MANIFOLD_FRACTAL_END

#include "res://shared/sde_world.gdshaderinc"

// detail: metres, as in sde_world.h.
float map(vec3 p, float detail)
{
    SdePlanet planet = SdePlanet(planet_center, planet_radius, planet_amplitude, planet_frequency,
                                 uint(planet_octaves), uint(planet_seed));
    SdeCarveGrid grid = SdeCarveGrid(uint(carve_cell_mask), uint(carve_global_count), uint(carve_listed_count),
                                     carve_add_min, carve_add_max);
    SdeFractal fractal = SdeFractal(fractal_center, fractal_scale, fractal_bound_radius, fractal_step_scale,
                                    uint(fractal_step_count), uint(fractal_combine), fractal_blend,
                                    uint(fractal_regions), fractal_region_size, fractal_region_fraction,
                                    fractal_region_transition, uint(fractal_region_seed), fractal_region_jitter,
                                    fractal_region_warp, fractal_region_warp_size, uint(fractal_region_anchor),
                                    fractal_region_rotation, fractal_region_scale_range);
    return sdeApplyCarveGrid(sdeWorld(planet, fractal, p, detail), p, grid);
}

vec3 sde_normal(vec3 p, float e, float detail)
{
    vec2 k = vec2(1.0, -1.0);
    return normalize(k.xyy * map(p + k.xyy * e, detail) + k.yyx * map(p + k.yyx * e, detail)
                   + k.yxy * map(p + k.yxy * e, detail) + k.xxx * map(p + k.xxx * e, detail));
}

// How enclosed the surface at p is, from 1 (open) down to 0: samples step
// out along the normal n up to radius metres, and wherever the field says
// a surface is nearer than the sample is from p, something is overhead.
// Nearer samples count for more. Each sample only needs detail about its
// own scale, so the outer ones are cheap. Fractals whose estimate runs
// well under the true distance read a little darker throughout.
float sde_ao(vec3 p, vec3 n, float radius, float detail)
{
    float occluded = 0.0;
    float most = 0.0;
    float weight = 1.0;
    for (int i = 1; i <= 5; i++) {
        float h = radius * float(i) / 5.0;
        float d = map(p + n * h, max(detail, 0.25 * h));
        occluded += (h - max(d, 0.0)) * weight;
        most += h * weight;
        weight *= 0.75;
    }
    return clamp(1.0 - ao_strength * occluded / most, 0.0, 1.0);
}

void vertex()
{
    // The 2x2 quad covers the screen whatever the camera does.
    POSITION = vec4(VERTEX.xy, 1.0, 1.0);
}

void fragment()
{
    vec3 ro = CAMERA_POSITION_WORLD;
    vec4 view = INV_PROJECTION_MATRIX * vec4(SCREEN_UV * 2.0 - 1.0, 1.0, 1.0);
    vec3 rd = normalize((INV_VIEW_MATRIX * vec4(normalize(view.xyz / view.w), 0.0)).xyz);

    // A pixel's footprint per metre along the ray, so detail is a pixel's
    // width wherever the ray is.
    // (Godot flips y for Vulkan, so the matrix entry is negative.)
    float footprint = detail_pixels * 2.0 / (abs(PROJECTION_MATRIX[1][1]) * VIEWPORT_SIZE.y);
    float t = 0.0;
    bool hit = false;
    for (int i = 0; i < max_steps && t < max_distance; i++) {
        float d = map(ro + rd * t, footprint * t);
        if (d < sdeHitThreshold(t)) {
            hit = true;
            break;
        }
        t += d;
    }
    // Rays that run out of steps are grazing a ridge; count them as hits like
    // the native host does, to avoid sky-coloured cracks along silhouettes.
    if (!hit && t >= max_distance)
        discard;

    vec3 p = ro + rd * t;
    vec3 n = sde_normal(p, 0.001 * t + 0.01, footprint * t);
    vec3 up = normalize(p - planet_center);
    float flatness = dot(n, up);
    float height = clamp((length(p - planet_center) - planet_radius) / max(planet_amplitude, 1.0), 0.0, 1.0);
    vec3 grass = vec3(0.18, 0.3, 0.1);
    vec3 rock = vec3(0.35, 0.3, 0.26);
    vec3 snow = vec3(0.9, 0.92, 0.95);
    vec3 albedo = mix(rock, grass, smoothstep(0.7, 0.85, flatness));
    albedo = mix(albedo, snow, smoothstep(0.55, 0.7, height) * smoothstep(0.6, 0.8, flatness));

    ALBEDO = albedo;
    ROUGHNESS = 0.9;
    if (ao_strength > 0.0) {
        AO = sde_ao(p, n, max(ao_radius * t, 0.05), footprint * t);
        AO_LIGHT_AFFECT = 1.0; // nothing else shadows the caves yet
    }
    NORMAL = normalize((VIEW_MATRIX * vec4(n, 0.0)).xyz);
    // Godot lights (and shadows) a fragment at VERTEX, which here is the quad
    // in front of the camera; LIGHT_VERTEX moves that to the raymarched hit.
    vec4 view_hit = VIEW_MATRIX * vec4(p, 1.0);
    LIGHT_VERTEX = view_hit.xyz;
    vec4 clip = PROJECTION_MATRIX * view_hit;
    DEPTH = clip.z / clip.w;
}
