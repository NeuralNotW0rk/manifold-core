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
// Ambient occlusion from samples along the surface normal: 0 turns it off,
// 1 is full strength. ao_radius is how far out it looks, as a fraction of
// the distance to the camera, so crevices read alike near and far. Off by
// default: the step count below reads caves better and costs nothing.
// ManifoldWorld.ambient_occlusion sets the strength.
uniform float ao_strength = 0.0;
uniform float ao_radius = 0.04;
// Cave light, all from the distance field (0 turns each off):
//   step_occlusion: darker where the view ray needed many steps, which it
//     does in narrow, cluttered places and grazing past walls. Set by
//     ManifoldWorld.step_occlusion.
//   openness: darker where the space along the surface normal is small,
//     out to about 80 m. Off by default, like ao_strength.
//   sun_shadows: sunlight only where the sun is in view of the surface.
// The first two dim ambient light, and direct light by ao_light_affect.
uniform float step_occlusion = 0.8;
uniform float openness = 0.0;
uniform float sun_shadows = 1.0;
uniform float shadow_softness = 12.0;
uniform float ao_light_affect = 0.5;
// A soft light that travels with the viewer and reveals the shape around
// it: its strength is the occlusion above (so open surfaces catch it and
// passages swallow it), fading over cave_fill_range metres rather than by
// inverse square. 0 turns it off.
uniform float cave_fill = 1.0;
uniform float cave_fill_range = 150.0;
uniform vec3 cave_fill_color : source_color = vec3(1.0, 0.92, 0.8);
// 0 draws materials; 1 to 3 show the fractal's orbit traps (see trap_view).
// ManifoldWorld.material_view sets it.
uniform int material_view = 0;

// The hit, for light().
varying vec3 hit_world;
varying vec3 hit_normal;
varying float hit_t;
varying float hit_detail;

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
SDE_FN SdeOrbitTrap sdeFractalTrap(SdeFractal fractal, vec3 origin, float detail)
{
    return sdeOrbitTrapStart();
}
// MANIFOLD_FRACTAL_END

#include "res://shared/sde_world.gdshaderinc"

SdePlanet world_planet()
{
    return SdePlanet(planet_center, planet_radius, planet_amplitude, planet_frequency, uint(planet_octaves),
                     uint(planet_seed));
}

SdeFractal world_fractal()
{
    return SdeFractal(fractal_center, fractal_scale, fractal_bound_radius, fractal_step_scale,
                      uint(fractal_step_count), uint(fractal_combine), fractal_blend, uint(fractal_regions),
                      fractal_region_size, fractal_region_fraction, fractal_region_transition,
                      uint(fractal_region_seed), fractal_region_jitter, fractal_region_warp,
                      fractal_region_warp_size, uint(fractal_region_anchor), fractal_region_rotation,
                      fractal_region_scale_range);
}

// detail: metres, as in sde_world.h.
float map(vec3 p, float detail)
{
    SdeCarveGrid grid = SdeCarveGrid(uint(carve_cell_mask), uint(carve_global_count), uint(carve_listed_count),
                                     carve_add_min, carve_add_max);
    return sdeApplyCarveGrid(sdeWorld(world_planet(), world_fractal(), p, detail), p, grid);
}

// A debug view of the orbit trap at p (material_view 1 to 3): the least
// distance to each axis plane as red, green and blue; the least radius as
// rainbow bands; the pass it fell on as a colour per pass. Grey without a
// fractal.
vec3 trap_view(vec3 p, float detail)
{
    SdeOrbitTrap trap = sdeWorldTrap(world_planet(), world_fractal(), p, detail);
    if (trap.radius > 1.0e19)
        return vec3(0.5);
    vec3 phase = vec3(0.0, 0.33, 0.67);
    if (material_view == 1)
        return exp(-trap.axes * 3.0);
    if (material_view == 2)
        return 0.5 + 0.5 * cos(6.2831853 * (trap.radius * 0.5 + phase));
    return 0.5 + 0.5 * cos(6.2831853 * (trap.depth * 0.13 + phase));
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

// How open the space around the surface at p is, from 0 (enclosed) to 1:
// samples along the normal n at 1, 3, 9, 27 and 81 m, each counting the
// share of its distance that's clear. In a narrow passage the normal meets
// the far wall within metres; in a chamber it runs clear. Pits whose mouths
// face the normal read as open, though.
float sde_openness(vec3 p, vec3 n, float detail)
{
    float open = 0.0;
    float h = 1.0;
    for (int i = 0; i < 5; i++) {
        float d = map(p + n * h, max(detail, 0.25 * h));
        open += clamp(d / h, 0.0, 1.0);
        h *= 3.0;
    }
    return open / 5.0;
}

// How much of the sun a surface point sees, from 0 to 1, marching from p
// toward it. Near misses on the way soften the edge (softness: higher is
// sharper). Rays still among rock after their steps count as shadowed:
// deep in a cave, that's nearly always right.
float sde_sun(vec3 p, vec3 dir, float detail, float softness)
{
    float lit = 1.0;
    float s = 0.0;
    for (int i = 0; i < 96; i++) {
        float d = map(p + dir * s, max(detail, 0.002 * s));
        if (d < 0.0005 * s + 0.005)
            return 0.0;
        lit = min(lit, softness * d / max(s, 0.01));
        s += d;
        if (s > max_distance)
            return clamp(lit, 0.0, 1.0);
    }
    return 0.0;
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
    int steps = 0;
    for (int i = 0; i < max_steps && t < max_distance; i++) {
        steps = i;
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
    if (material_view != 0)
        albedo = trap_view(p, footprint * t);

    ALBEDO = albedo;
    ROUGHNESS = 0.9;
    // Near occlusion shades crevices; openness and the ray's steps say how
    // enclosed the place is. The fill takes the near term only halfway, so
    // it shades the cave's shape without dimming it all.
    float near = 1.0;
    if (ao_strength > 0.0)
        near = sde_ao(p, n, max(ao_radius * t, 0.05), footprint * t);
    float enclosed = 1.0 - step_occlusion * min(float(steps) / 96.0, 1.0);
    if (openness > 0.0)
        enclosed *= mix(1.0, sde_openness(p, n, footprint * t), openness);
    AO = near * enclosed;
    AO_LIGHT_AFFECT = ao_light_affect;
    float fill = cave_fill * enclosed * mix(1.0, near, 0.5) * exp(-t / cave_fill_range);
    EMISSION = albedo * cave_fill_color * fill;
    hit_world = p;
    hit_normal = n;
    hit_t = t;
    hit_detail = footprint * t;
    NORMAL = normalize((VIEW_MATRIX * vec4(n, 0.0)).xyz);
    // Godot lights (and shadows) a fragment at VERTEX, which here is the quad
    // in front of the camera; LIGHT_VERTEX moves that to the raymarched hit.
    vec4 view_hit = VIEW_MATRIX * vec4(p, 1.0);
    LIGHT_VERTEX = view_hit.xyz;
    vec4 clip = PROJECTION_MATRIX * view_hit;
    DEPTH = clip.z / clip.w;
}

// Diffuse only (the terrain is rough), with sunlight shadowed by the field.
// Other lights fall off as Godot has them.
void light()
{
    float shadow = 1.0;
    if (LIGHT_IS_DIRECTIONAL && sun_shadows > 0.0 && dot(NORMAL, LIGHT) > 0.0) {
        vec3 dir = normalize((INV_VIEW_MATRIX * vec4(LIGHT, 0.0)).xyz);
        vec3 start = hit_world + hit_normal * (0.002 * hit_t + 0.02);
        shadow = mix(1.0, sde_sun(start, dir, hit_detail, shadow_softness), sun_shadows);
    }
    DIFFUSE_LIGHT += clamp(dot(NORMAL, LIGHT), 0.0, 1.0) * ATTENUATION * shadow * LIGHT_COLOR / PI;
}
