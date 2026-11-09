// Raymarches Manifold's planet on a fullscreen quad, writing depth, normal and
// albedo so Godot lights, fogs and shadows it like any other surface.
//
// The SDE comes from manifold/shared, included as-is: the build copies the
// headers into shared/ as .gdshaderinc. Godot's language spells a few things
// differently, which the defines below bridge. ManifoldWorld sets the uniforms.
//
// With MESHED defined after shader_type (as ManifoldChunks' material does),
// it shades a mesh of the world instead: no march, the same materials, each
// pixel's point being where the mesh is.
shader_type spatial;
#ifdef MESHED
render_mode cull_disabled;
#else
// Opaque materials that write DEPTH run twice in Forward+: once for the depth
// prepass, then again for colour, kept only where the depths agree. The two
// compile apart (and differently again while Godot's ubershader stands in for
// a pipeline still compiling), so a hair's difference in the march dropped
// about half the pixels at once, showing the sky through as black noise.
// Drawn as transparent (ALPHA, below), it skips the prepass and still writes
// depth, so the march runs once.
render_mode cull_disabled, depth_draw_always;
#endif

#define SDE_FN
#define SDE_CONST const
#define float3 vec3
#define lerp mix

// Baked planet erosion (mf_erode_planet): a layer of offsets per cube face.
// ManifoldWorld sets these; size 0 means none.
uniform highp sampler2DArray planet_erosion : filter_nearest, repeat_disable;
uniform int planet_erosion_size = 0;
#define SDE_PLANET_EROSION
#define SDE_PLANET_EROSION_SIZE(planet) uint(planet_erosion_size)
#define SDE_PLANET_EROSION_LOAD(planet, f, x, y) texelFetch(planet_erosion, ivec3(x, y, int(f)), 0).r
#include "res://shared/sde_terrain.gdshaderinc"

// The bake's water, a layer per cube face of each (ManifoldWorld's
// water_for_drawing); size 0 means none:
//   planet_water: water levels, metres above planet_radius, flat one texel
//     past each bank and far under the ground elsewhere
//   planet_water_flow: the way it runs as the face's (s, t) axes from
//     [-1, 1] (rg), its speed over kMaxFlowSpeed (b), and how much of it is
//     river rather than still water (a)
// Where the ground is under the level, the pixel is the water's surface,
// the ground below fading to the water's colour over its clarity in metres
// of water. Still water (sea, lakes) is clear and smooth, the wind's
// ripples barely drifting; rivers are murkier and rougher, and their
// ripples run with the current.
uniform highp sampler2DArray planet_water : filter_nearest, repeat_disable;
uniform highp sampler2DArray planet_water_flow : filter_nearest, repeat_disable;
uniform int planet_water_size = 0;
uniform vec3 water_color : source_color = vec3(0.02, 0.07, 0.09);
uniform float water_clarity = 2.5;
uniform float water_roughness = 0.04;
uniform float water_shininess = 600.0;
uniform vec3 river_color : source_color = vec3(0.09, 0.10, 0.06);
uniform float river_clarity = 0.6;
uniform float river_roughness = 0.12;
// Ripples: how steep (unitless slope) on still water and on rivers, and
// how many metres across.
uniform float ripple_still = 0.03;
uniform float ripple_river = 0.3;
uniform float ripple_size = 1.5;
const float kMaxFlowSpeed = 4.0; // m/s; ManifoldWorld's kMaxFlowSpeed

uniform vec3 planet_center;
uniform float planet_radius;
uniform float planet_amplitude;
uniform float planet_frequency;
uniform int planet_octaves;
uniform int planet_seed;
uniform float planet_continent_frequency;
uniform float planet_continent_share;
uniform int planet_continent_octaves;
uniform float planet_continent_level;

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

// Rays grazing a long flat top crawl along it a few metres a step (fewer
// still on a fractal's low estimates, or in a region's band), and a ray out
// of steps counts as a hit where it stopped: with too few, far tops bulge up
// out of the horizon when seen from low down. Only rays that need the steps
// take them, so a high budget costs little.
uniform int max_steps = 1024;
// Over-relaxed sphere tracing (Keinert et al., "Enhanced Sphere Tracing",
// 2014): each step goes this many times the distance, which a ray skimming
// a surface (whose distance shrinks slowly) can afford. A step that
// overshoots is caught at the next point and retaken unrelaxed. 1 turns it
// off.
uniform float relax = 1.5;
// Rays walk regions cell by cell where borders are flat walls (see
// ray_cell); false searches for the region at every step instead.
uniform bool region_traverse = true;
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
//     out to about 80 m. Off by default, like ao_strength. (Materials
//     measure it either way, to grow moss where it's enclosed.)
//   sun_shadows: sunlight only where the sun is in view of the surface.
// The first two dim ambient light, and direct light by ao_light_affect.
uniform float step_occlusion = 0.8;
uniform float openness = 0.0;
uniform float sun_shadows = 1.0;
uniform float shadow_softness = 48.0;
// With the world's meshes casting into Godot's shadow maps (world_chunks.gd's
// shadow mode), the sun's march toward it need only cover what the maps
// can't: fine detail and contact shadows near the surface. It then stops
// after sun_march_steps steps or sun_march_distance metres and leaves the
// rest to the maps, and a pixel the maps already have in shadow skips it.
uniform bool sun_shadow_maps = false;
uniform int sun_march_steps = 96;
uniform float sun_march_distance = 20000.0;
// Toward the sun, in world space (world_chunks.gd sets it). The maps are
// read where the march stopped, sun_march_distance out toward the sun, so
// they speak only for what lies beyond it: a mesh a little off the surface
// can't shadow the surface itself (no acne).
uniform vec3 sun_direction = vec3(0.0, 1.0, 0.0);
uniform float ao_light_affect = 0.5;
// A soft light that travels with the viewer and reveals the shape around
// it: its strength is the occlusion above (so open surfaces catch it and
// passages swallow it), fading over cave_fill_range metres rather than by
// inverse square. 0 turns it off.
uniform float cave_fill = 1.0;
uniform float cave_fill_range = 150.0;
uniform vec3 cave_fill_color : source_color = vec3(1.0, 0.92, 0.8);
#ifdef MESHED
// Sunlight shadowed by the field (sde_sun), as the raymarcher does; off,
// Godot's shadow maps shadow the mesh, which casts into them.
uniform bool mesh_sdf_shadows = false;
varying vec3 mesh_world;
#endif
// 0 draws materials; 1 to 3 show the fractal's orbit traps (see trap_view).
// ManifoldWorld.material_view sets it.
uniform int material_view = 0;

// The material palette, one material per layer: hosts/godot/fetch_palette.cmake
// builds it, and project.godot's shader globals point here.
//   albedo: colour in rgb, height in a
//   surface: OpenGL normal x, y in rg, roughness in b, occlusion in a
global uniform sampler2DArray manifold_palette_albedo : source_color, filter_linear_mipmap_anisotropic, repeat_enable;
global uniform sampler2DArray manifold_palette_surface : filter_linear_mipmap_anisotropic, repeat_enable;
// Layers, in fetch_palette.cmake's order.
const int kLayerRock = 0;
const int kLayerStrata = 1;
const int kLayerScree = 2;
const int kLayerGround = 3;
const int kLayerGrass = 4;
const int kLayerMoss = 5;
const int kLayerSand = 6;
const int kLayerSnow = 7;
const int kLayerDarkRock = 8;
const int kLayerTanRock = 9;
const int kLayers = 10;
// Metres per repeat of a material's texture. Far off, where repeats would
// line up into a grid, it crossfades to palette_tile_far.
uniform float palette_tile = 3.0;
uniform float palette_tile_far = 17.0;
// How far a material's own bumps decide where it shows, against its share:
// 0 crossfades materials; higher lets pebbles and tufts poke through the
// material beside them.
uniform float palette_height_blend = 0.5;
uniform float palette_normal_strength = 1.0;

// The fractal's surfaces are bare rock, whatever their slope (the planet's
// terrain keeps the rules in terrain_weights), graded by the orbit trap's
// distance to the nearest fold plane (see sde_fractal.h), which is small
// along a network of lines at every pass's scale: from the first of these
// rocks along the lines, through the second, to the third away from them
// (kLayerDarkRock, kLayerRock, kLayerTanRock), and from darker to lighter.
// Give all three the same layer to grade by tone alone.
const int kStrataRocks[3] = int[3](0, 0, 0);
// How far from a fold plane, in fractal units of the trap's distance, the
// gradient reaches its end.
uniform float strata_range = 0.3;
// How much darker the rock is along the lines and lighter away from them.
uniform float strata_tone = 0.7;

// The hit, for light().
varying vec3 hit_world;
varying vec3 hit_normal;
varying float hit_t;
varying float hit_detail;
varying float hit_water; // how much of the pixel is water's surface, for its glint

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

// Experimental: band weights in steps (see SDE_REGION_LEVELS in
// sde_world.h). 0 keeps them smooth; 1 is a constant 50/50 band.
uniform int region_levels = 0;
#define SDE_REGION_LEVELS uint(region_levels)
#include "res://shared/sde_world.gdshaderinc"

SdePlanet world_planet()
{
    return SdePlanet(planet_center, planet_radius, planet_amplitude, planet_frequency, uint(planet_octaves),
                     uint(planet_seed), planet_continent_frequency, planet_continent_share,
                     uint(planet_continent_octaves), planet_continent_level);
}

SdeFractal world_fractal()
{
    return SdeFractal(fractal_center, fractal_scale, fractal_bound_radius, fractal_step_scale,
                      uint(fractal_step_count), uint(fractal_combine), fractal_blend, uint(fractal_regions),
                      fractal_region_size, fractal_region_fraction, fractal_region_transition,
                      uint(fractal_region_seed), fractal_region_jitter, uint(fractal_region_anchor),
                      fractal_region_rotation, fractal_region_scale_range);
}

// detail: metres, as in sde_world.h.
SdeCarveGrid carve_grid()
{
    return SdeCarveGrid(uint(carve_cell_mask), uint(carve_global_count), uint(carve_listed_count), carve_add_min,
                        carve_add_max);
}

// Regions are Voronoi cells with flat walls, each the plane halfway between
// two cells' sites, so with sharp borders a ray can walk through
// them cell by cell: search once for the cell it's in, intersect the ray with
// the walls toward the 26 neighbouring cubes' sites, and march that cell's
// world alone up to where the ray leaves it.
//
// With region_levels, bands are slices of constant mix whose
// joins are planes parallel to the walls (see SDE_REGION_LEVELS), so a cell
// is also cut at those joins: within one, each neighbour mixes in at a fixed
// weight, and a constant-weight mean steps as freely as its worlds do.
struct RayCell
{
    uint hash;
    vec3 site; // grid units
    float exit; // metres along the ray where it leaves the cell; < 0: none yet
    float margin; // metres from the point it was found at to its nearest wall or join
    int mixed; // how many neighbours mix in (at most 3; more are left out)
    uint mix_hash[3];
    vec3 mix_site[3];
    float mix_weight[3]; // against the own region's 1
};

RayCell ray_cell(SdePlanet planet, SdeFractal fractal, vec3 ro, vec3 rd, float t)
{
    RayCell c;
    SdeRegionQuery r = sdeRegionFind(planet, fractal, ro + rd * t);
    c.hash = sdeRegionHash(fractal, r.ix, r.iy, r.iz);
    c.site = sdeRegionSite(fractal, r.ix, r.iy, r.iz, c.hash);
    // The ray in grid units is og + dg * t.
    vec3 og = (ro - planet.center) / fractal.regionSize;
    vec3 dg = rd / fractal.regionSize;
    float own = dot(c.site, c.site);
    c.exit = 1.0e20;
    c.margin = 1.0e20;
    c.mixed = 0;
    bool levels = region_levels > 0 && fractal.regionTransition > 0.0;
    float n = float(region_levels);
    float band = fractal.regionTransition;
    float width = band / max(n, 1.0);
    uint ownFilled = sdeRegionFilled(fractal, c.hash);
    bool alike = sdeRegionCopiesAlike(fractal) == 1u;
    for (int x = r.ix - 1; x <= r.ix + 1; x++)
        for (int y = r.iy - 1; y <= r.iy + 1; y++)
            for (int z = r.iz - 1; z <= r.iz + 1; z++) {
                if (x == r.ix && y == r.iy && z == r.iz)
                    continue;
                uint h = sdeRegionHash(fractal, x, y, z);
                vec3 s = sdeRegionSite(fractal, x, y, z, h);
                vec3 a = s - c.site;
                float toward = dot(dg, a);
                // The wall: points q with dot(q, a) = (|s|^2 - |site|^2) / 2.
                // One already behind is rounding at a wall the search put
                // us inside of: trust the search.
                if (toward > 0.0) {
                    float wall = (0.5 * (dot(s, s) - own) - dot(og, a)) / toward;
                    if (wall > t)
                        c.exit = min(c.exit, wall);
                }
                // Metres from the ray's point to the wall, and their change
                // per metre along the ray.
                float len = length(a);
                float pd = (0.5 * (dot(s, s) - own) - dot(og + dg * t, a)) / len * fractal.regionSize;
                c.margin = min(c.margin, abs(pd));
                if (!levels || (alike && sdeRegionFilled(fractal, h) == ownFilled))
                    continue; // no band, or the same world: no mix
                float rate = -dot(rd, a) / len;
                // Slices from the band's far edge (x 0) to the wall (n / 2).
                float sx = 0.5 * n - pd / width;
                if (sx >= 0.0 && c.mixed < 3) {
                    float m = (floor(sx) + 1.0) / (n + 1.0);
                    c.mix_hash[c.mixed] = h;
                    c.mix_site[c.mixed] = s;
                    c.mix_weight[c.mixed] = m / (1.0 - m);
                    c.mixed++;
                }
                // The next join the ray meets: joins lie at pd = band / 2 -
                // k * width for k >= 0, and at the wall.
                float k = (0.5 * band - pd) / width;
                if (k < 0.0)
                    c.margin = min(c.margin, -k * width);
                else
                    c.margin = min(c.margin, min(k - floor(k), ceil(k) - k) * width);
                if (rate < 0.0) {
                    float join = max(0.5 * band - max(floor(k) + 1.0, 0.0) * width, 0.0);
                    c.exit = min(c.exit, t + (join - pd) / rate);
                } else if (rate > 0.0 && ceil(k) - 1.0 >= 0.0) {
                    float join = 0.5 * band - (ceil(k) - 1.0) * width;
                    c.exit = min(c.exit, t + (join - pd) / rate);
                }
            }
    return c;
}

float ray_cell_world(SdePlanet planet, SdeFractal fractal, RayCell c, vec3 p, float detail)
{
    SdeFractalFrame f = sdeRegionFrame(planet, fractal, c.hash, c.site);
    bool havePlanet = false;
    float a = 0.0;
    if (sdeRegionUsesPlanet(fractal, f) == 1u) {
        a = sdePlanet(planet, p);
        havePlanet = true;
    }
    float copy = 0.0;
    if (f.filled == 1u)
        copy = sdeFractalIn(fractal, f, p, detail);
    float world = sdeRegionDistance(fractal, f, a, copy);
    if (c.mixed == 0)
        return world;
    float weighted = world;
    float weights = 1.0;
    for (int k = 0; k < c.mixed; k++) {
        SdeFractalFrame g = sdeRegionFrame(planet, fractal, c.mix_hash[k], c.mix_site[k]);
        if (!havePlanet && sdeRegionUsesPlanet(fractal, g) == 1u) {
            a = sdePlanet(planet, p);
            havePlanet = true;
        }
        float gc = 0.0;
        if (g.filled == 1u)
            gc = sdeFractalIn(fractal, g, p, detail);
        weighted += c.mix_weight[k] * sdeRegionDistance(fractal, g, a, gc);
        weights += c.mix_weight[k];
    }
    return weighted / weights;
}

// Whether rays can walk cells (see ray_cell): sharp borders or bands in
// slices.
bool ray_cells_on(SdeFractal fractal)
{
    return region_traverse && fractal.stepCount != 0u && fractal.regions != 0u
           && (fractal.regionTransition <= 0.0 || region_levels > 0);
}

// The world's distance at ro + rd * t for a ray walking cells, before carves:
// within hit (the caller's hit test) of a wall, t moves just past it first,
// so the wall itself never reads as a hit. Start with cell.exit < 0.
float ray_cell_step(SdePlanet planet, SdeFractal fractal, vec3 ro, vec3 rd, float detail, float hit, inout float t,
                    inout RayCell cell)
{
    vec3 q = ro + rd * t;
    float clear = sdeRegionClear(planet, fractal, q);
    if (clear >= sdeRegionClearSkip(fractal)) {
        cell.exit = -1.0; // clear of every region: no cell needed
        return clear;
    }
    if (cell.exit < 0.0) {
        cell = ray_cell(planet, fractal, ro, rd, t);
    } else if (t >= cell.exit) {
        // A step capped at the wall lands on it, where the search can find
        // either side: the cell just left would then drop that wall (not
        // ahead of t) and carry the ray past it. Search from just beyond.
        t = max(t, cell.exit + 0.001 * (1.0 + 0.001 * t));
        q = ro + rd * t;
        cell = ray_cell(planet, fractal, ro, rd, t);
    }
    float world = ray_cell_world(planet, fractal, cell, q, detail);
    // At a wall the cell's world says nothing about the far side: cross it
    // and look again from there (twice more at an edge or corner). The far
    // cell's rock there is the wall's face.
    for (int k = 0; k < 3 && world > cell.exit - t && cell.exit - t < hit; k++) {
        t = cell.exit + 0.001 * (1.0 + 0.001 * t);
        q = ro + rd * t;
        cell = ray_cell(planet, fractal, ro, rd, t);
        world = ray_cell_world(planet, fractal, cell, q, detail);
    }
    // Up to the wall at most, unless it's rock right there.
    world = min(world, cell.exit - t);
    if (clear > world) {
        cell.exit = -1.0;
        return clear;
    }
    return world;
}

float map(vec3 p, float detail)
{
    return sdeApplyCarveGrid(sdeWorld(world_planet(), world_fractal(), p, detail), p, carve_grid());
}

// The world for shading around a hit: within the hit's cell (see ray_cell)
// its own world, with no search for the region; beyond the cell's nearest
// wall or join, which a sample can cross, the world as map has it.
struct ShadeCell
{
    bool on;
    RayCell cell;
    vec3 at;
};

float shade_map(ShadeCell s, vec3 p, float detail)
{
    if (s.on && distance(p, s.at) < s.cell.margin)
        return sdeApplyCarveGrid(ray_cell_world(world_planet(), world_fractal(), s.cell, p, detail), p,
                                 carve_grid());
    return map(p, detail);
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

// How much the surface at p is the fractal's rather than the planet's: 1
// where the fractal's distance is the nearer, fading across the blend.
// (With regions this measures the fractal's unregioned copy.)
float fractal_share(vec3 p, float detail)
{
    SdeFractal f = world_fractal();
    if (f.stepCount == 0u)
        return 0.0;
    if (f.combine == kSdeCombineReplace && f.regions == 0u)
        return 1.0;
    float df = sdeFractalIn(f, sdeFractalFrame(f), p, detail);
    float dp = sdePlanet(world_planet(), p);
    return clamp(0.5 + 0.5 * (abs(dp) - abs(df)) / max(f.blend, 1.0), 0.0, 1.0);
}

// The trap's distance to the nearest fold plane at p, in fractal units.
float fold_trap(vec3 p, float detail)
{
    SdeOrbitTrap trap = sdeWorldTrap(world_planet(), world_fractal(), p, detail);
    return min(trap.axes.x, min(trap.axes.y, trap.axes.z));
}

// Moves a share k of the weights onto one layer.
void take_share(inout vec4 w0, inout vec4 w1, inout vec4 w2, int layer, float k)
{
    w0 *= 1.0 - k;
    w1 *= 1.0 - k;
    w2 *= 1.0 - k;
    if (layer < 4)
        w0[layer] += k;
    else if (layer < 8)
        w1[layer - 4] += k;
    else
        w2[layer - 8] += k;
}

// Where trap distance c falls along the fractal rock's gradient, 0 to 1.
float strata_gradient(float c)
{
    return smoothstep(0.0, strata_range, c);
}

// Moves a share own of the weights onto the fractal rock at gradient g.
void strata_weights(float g, float own, inout vec4 w0, inout vec4 w1, inout vec4 w2)
{
    float q = g * 2.0;
    int i = min(int(q), 1);
    take_share(w0, w1, w2, kStrataRocks[i], own);
    take_share(w0, w1, w2, kStrataRocks[i + 1], own * (q - float(i)));
}

// Each layer's share of the terrain at p, summing to 1, from how the surface
// faces (n against up, away from the planet's centre), its height (in the
// planet's amplitudes above its radius: 0 to 1 is the terrain's range, and
// below 0 is underground, inside a fractal) and how open the space above it
// is (0 to 1). Noise moves every boundary so none follows a contour.
void terrain_weights(vec3 p, vec3 n, vec3 up, float height, float open, out vec4 w0, out vec4 w1,
                     out vec4 w2)
{
    vec3 broad = sdeRegionNoise(p * (1.0 / 41.0), 81u);
    vec3 fine = sdeRegionNoise(p * (1.0 / 5.3), 151u);
    float f = dot(n, up) + (fine.x - 0.5) * 0.2 + (broad.x - 0.5) * 0.1;
    float cliff = 1.0 - smoothstep(0.5, 0.68, f);
    float flat_ = smoothstep(0.72, 0.86, f);
    float ledge = 1.0 - cliff - flat_;
    // Cliffs alternate between the two rocks in layers, bent by noise, as
    // rock is laid down.
    // How much of each layer is strata varies too, from a sliver to most.
    float layer = fract(length(p - planet_center) / 37.0 + broad.y * 0.9);
    float cut = 0.2 + 0.65 * broad.z;
    float strata = smoothstep(cut - 0.04, cut + 0.04, layer) * (1.0 - smoothstep(0.94, 1.0, layer));
    float grass = flat_ * smoothstep(0.35, 0.6, broad.z + (fine.y - 0.5) * 0.3);
    // Underground, no grass or sand: floors are scree.
    float under = smoothstep(0.1, 0.4, -height + (broad.z - 0.5) * 0.1);
    w0 = vec4(cliff * (1.0 - strata), cliff * strata, ledge + flat_ * under, (flat_ - grass) * (1.0 - under));
    w1 = vec4(grass * (1.0 - under), 0.0, 0.0, 0.0);
    w2 = vec4(0.0);

    float low = 1.0 - smoothstep(0.06, 0.16, height + (broad.x - 0.5) * 0.08);
    take_share(w0, w1, w2, kLayerSand, low * (1.0 - cliff) * (1.0 - under));
    // Distance estimates run under the true distance, so even open ground
    // reads only about 0.3 to 0.5 open.
    float shut = 1.0 - smoothstep(0.15, 0.3, open + (fine.z - 0.5) * 0.1);
    take_share(w0, w1, w2, kLayerMoss, shut * smoothstep(0.1, 0.4, f));
    float snow = smoothstep(0.55, 0.7, height + (broad.z - 0.5) * 0.1) * smoothstep(0.6, 0.8, f);
    take_share(w0, w1, w2, kLayerSnow, snow);
}

// Where and how to sample the palette at a hit: triplanar, each axis's
// plane weighted by how squarely the surface faces it, with mip levels from
// how far the hit moves between pixels.
struct PaletteHit
{
    vec3 blend;
    vec3 axis_sign;
    vec2 uv_x;
    vec2 uv_y;
    vec2 uv_z;
    vec2 dx_x;
    vec2 dy_x;
    vec2 dx_y;
    vec2 dy_y;
    vec2 dx_z;
    vec2 dy_z;
    vec3 n;
    float spread; // repeats of the texture a pixel spans
};

// Planes and their uv follow Ben Golus's triplanar normal mapping, mirrored
// on the negative sides so textures read the same way round on all six.
// The planes follow the surface's own normal n, bumps and all: a smoother
// normal would project onto planes the bumps turn edge-on to, stretching the
// texture down them. dpdx and dpdy are the hit's change per pixel across and
// down the screen; tile is metres per repeat.
PaletteHit palette_hit(vec3 p, vec3 n, vec3 dpdx, vec3 dpdy, float tile)
{
    PaletteHit h;
    vec3 b = pow(abs(n), vec3(4.0));
    h.blend = b / (b.x + b.y + b.z);
    h.axis_sign = vec3(n.x < 0.0 ? -1.0 : 1.0, n.y < 0.0 ? -1.0 : 1.0, n.z < 0.0 ? -1.0 : 1.0);
    h.n = n;
    vec3 q = p / tile;
    vec3 qx = dpdx / tile;
    vec3 qy = dpdy / tile;
    h.uv_x = vec2(q.z * h.axis_sign.x, q.y);
    h.uv_y = vec2(q.x * h.axis_sign.y, q.z);
    h.uv_z = vec2(-q.x * h.axis_sign.z, q.y);
    h.dx_x = vec2(qx.z * h.axis_sign.x, qx.y);
    h.dy_x = vec2(qy.z * h.axis_sign.x, qy.y);
    h.dx_y = vec2(qx.x * h.axis_sign.y, qx.z);
    h.dy_y = vec2(qy.x * h.axis_sign.y, qy.z);
    h.dx_z = vec2(-qx.x * h.axis_sign.z, qx.y);
    h.dy_z = vec2(-qy.x * h.axis_sign.z, qy.y);
    h.spread = max(length(qx), length(qy));
    return h;
}

// A normal map texel's xy, as a tangent-space normal.
vec3 unpack_normal(vec2 xy)
{
    vec2 t = (xy * 2.0 - 1.0) * palette_normal_strength;
    return vec3(t, sqrt(max(1.0 - dot(t, t), 0.0)));
}

// One layer at the hit: albedo (height in a), surface (roughness in b,
// occlusion in a) and the bumped world normal. Planes facing away from the
// surface are skipped.
void palette_layer(PaletteHit h, int layer, out vec4 albedo, out vec4 surface, out vec3 normal)
{
    albedo = vec4(0.0);
    surface = vec4(0.0);
    vec3 nx = vec3(0.0);
    vec3 ny = vec3(0.0);
    vec3 nz = vec3(0.0);
    float l = float(layer);
    if (h.blend.x > 0.01) {
        vec4 a = textureGrad(manifold_palette_albedo, vec3(h.uv_x, l), h.dx_x, h.dy_x);
        vec4 s = textureGrad(manifold_palette_surface, vec3(h.uv_x, l), h.dx_x, h.dy_x);
        albedo += a * h.blend.x;
        surface += s * h.blend.x;
        vec3 t = unpack_normal(s.xy);
        t.x *= h.axis_sign.x;
        nx = vec3(t.xy + h.n.zy, abs(t.z) * h.n.x); // whiteout blend
    }
    if (h.blend.y > 0.01) {
        vec4 a = textureGrad(manifold_palette_albedo, vec3(h.uv_y, l), h.dx_y, h.dy_y);
        vec4 s = textureGrad(manifold_palette_surface, vec3(h.uv_y, l), h.dx_y, h.dy_y);
        albedo += a * h.blend.y;
        surface += s * h.blend.y;
        vec3 t = unpack_normal(s.xy);
        t.x *= h.axis_sign.y;
        ny = vec3(t.xy + h.n.xz, abs(t.z) * h.n.y);
    }
    if (h.blend.z > 0.01) {
        vec4 a = textureGrad(manifold_palette_albedo, vec3(h.uv_z, l), h.dx_z, h.dy_z);
        vec4 s = textureGrad(manifold_palette_surface, vec3(h.uv_z, l), h.dx_z, h.dy_z);
        albedo += a * h.blend.z;
        surface += s * h.blend.z;
        vec3 t = unpack_normal(s.xy);
        t.x *= -h.axis_sign.z;
        nz = vec3(t.xy + h.n.xy, abs(t.z) * h.n.z);
    }
    normal = nx.zyx * h.blend.x + ny.xzy * h.blend.y + nz * h.blend.z;
    // Skipped planes' weight goes unsampled: scale the rest back up.
    float kept = (h.blend.x > 0.01 ? h.blend.x : 0.0) + (h.blend.y > 0.01 ? h.blend.y : 0.0)
               + (h.blend.z > 0.01 ? h.blend.z : 0.0);
    albedo /= kept;
    surface /= kept;
}

// Height blending leaves a layer whose score is this far under the highest
// out entirely; within it, layers mix. Far off, mip levels average each
// texture's heights flat, which would draw boundaries as hard lines, so
// the band widens as a pixel spans more of a texture.
const float kPaletteBlendDepth = 0.08;
const float kPaletteBlendDepthFar = 0.5;

// A layer at both repeat sizes, crossfaded by far (0 all near, 1 all far);
// each size is sampled only where it shows.
void palette_layer_lod(PaletteHit near_, PaletteHit far_, float far, int layer, out vec4 albedo, out vec4 surface,
                       out vec3 normal)
{
    albedo = vec4(0.0);
    surface = vec4(0.0);
    normal = vec3(0.0);
    if (far < 1.0)
        palette_layer(near_, layer, albedo, surface, normal);
    if (far > 0.0) {
        vec4 a;
        vec4 s;
        vec3 nn;
        palette_layer(far_, layer, a, s, nn);
        albedo = mix(albedo, a, far);
        surface = mix(surface, s, far);
        normal = mix(normal, nn, far);
    }
}

// The palette mixed by layer weights w0 (layers 0 to 3), w1 (4 to 7) and w2
// (8 to 11).
// Each layer scores its weight plus its height, so where two meet, the one
// standing higher at that texel wins, as sand fills the cracks between
// stones, rather than the two fading through each other. near_ and far_ are
// the hit at palette_tile and palette_tile_far.
void palette_mix(PaletteHit near_, PaletteHit far_, vec4 w0, vec4 w1, vec4 w2, out vec3 albedo,
                 out float roughness, out float occlusion, out vec3 normal)
{
    vec4 albedos[kLayers];
    vec4 surfaces[kLayers];
    vec3 normals[kLayers];
    float scores[kLayers];
    float depth = mix(kPaletteBlendDepth, kPaletteBlendDepthFar, smoothstep(0.004, 0.05, near_.spread));
    float far = smoothstep(0.01, 0.04, near_.spread);
    float top = -1.0e20;
    for (int i = 0; i < kLayers; i++) {
        float w = i < 4 ? w0[i] : (i < 8 ? w1[i - 4] : w2[i - 8]);
        scores[i] = -1.0e20;
        if (w < 0.02)
            continue;
        palette_layer_lod(near_, far_, far, i, albedos[i], surfaces[i], normals[i]);
        scores[i] = w + albedos[i].a * palette_height_blend;
        top = max(top, scores[i]);
    }
    vec3 a = vec3(0.0);
    vec4 s = vec4(0.0);
    vec3 nn = vec3(0.0);
    float total = 0.0;
    for (int i = 0; i < kLayers; i++) {
        float b = max(scores[i] - top + depth, 0.0);
        if (b <= 0.0)
            continue;
        a += albedos[i].rgb * b;
        s += surfaces[i] * b;
        nn += normals[i] * b;
        total += b;
    }
    albedo = a / total;
    roughness = s.b / total;
    occlusion = s.a / total;
    normal = normalize(nn);
}

vec3 sde_normal(ShadeCell s, vec3 p, float e, float detail)
{
    vec2 k = vec2(1.0, -1.0);
    return normalize(k.xyy * shade_map(s, p + k.xyy * e, detail) + k.yyx * shade_map(s, p + k.yyx * e, detail)
                   + k.yxy * shade_map(s, p + k.yxy * e, detail) + k.xxx * shade_map(s, p + k.xxx * e, detail));
}

// How enclosed the surface at p is, from 1 (open) down to 0: samples step
// out along the normal n up to radius metres, and wherever the field says
// a surface is nearer than the sample is from p, something is overhead.
// Nearer samples count for more. Each sample only needs detail about its
// own scale, so the outer ones are cheap. Fractals whose estimate runs
// well under the true distance read a little darker throughout.
float sde_ao(ShadeCell s, vec3 p, vec3 n, float radius, float detail)
{
    float occluded = 0.0;
    float most = 0.0;
    float weight = 1.0;
    for (int i = 1; i <= 5; i++) {
        float h = radius * float(i) / 5.0;
        float d = shade_map(s, p + n * h, max(detail, 0.25 * h));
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
float sde_openness(ShadeCell s, vec3 p, vec3 n, float detail)
{
    float open = 0.0;
    float h = 1.0;
    for (int i = 0; i < 5; i++) {
        float d = shade_map(s, p + n * h, max(detail, 0.25 * h));
        open += clamp(d / h, 0.0, 1.0);
        h *= 3.0;
    }
    return open / 5.0;
}

// How much of the sun a surface point sees, from 0 to 1, marching from p
// toward it. Near misses on the way soften the edge (softness: higher is
// sharper). Rays still among rock after their steps count as shadowed:
// deep in a cave, that's nearly always right.
// Only near misses with the planet (and carves) soften: fractal distance
// estimates run well under the true distance, so near "misses" with a
// fractal would shade open air, in bands along its estimate's contours.
// Where the world's distance isn't the planet's, the fractal leads, and the
// ray only stops on a hit, so its shadows are sharp.
float sde_sun(vec3 p, vec3 dir, float detail, float softness)
{
    SdePlanet planet = world_planet();
    SdeFractal fractal = world_fractal();
    SdeCarveGrid grid = carve_grid();
    bool cells = ray_cells_on(fractal);
    RayCell cell;
    cell.exit = -1.0;
    float lit = 1.0;
    float s = 0.0;
    // Over-relaxed as the view ray is (see relax and fragment).
    float omega = relax;
    float last = 0.0;
    float stride = 0.0;
    float reach = min(max_distance, sun_march_distance);
    for (int i = 0; i < sun_march_steps; i++) {
        float world;
        float from = s;
        if (cells)
            world = ray_cell_step(planet, fractal, p, dir, max(detail, 0.002 * s), 0.0005 * s + 0.005, s, cell);
        else
            world = sdeWorld(planet, fractal, p + dir * s, max(detail, 0.002 * s));
        if (s != from)
            stride = 0.0;
        vec3 q = p + dir * s;
        float d = sdeApplyCarveGrid(world, q, grid);
        if (omega > 1.0 && abs(d) + last < stride) {
            s -= stride - last;
            stride = 0.0;
            omega = 1.0;
            cell.exit = -1.0;
            continue;
        }
        if (d < 0.0005 * s + 0.005)
            return 0.0;
        // Only a near miss that would darken the edge needs the planet's
        // distance, to know it was the planet's.
        float edge = softness * d / max(s, 0.01);
        if (edge < lit) {
            float ground = fractal.stepCount == 0u ? world : sdePlanet(planet, q);
            if (abs(world - ground) <= 0.001 * abs(ground) + 0.001)
                lit = edge;
        }
        last = d;
        stride = d * omega;
        if (s + stride >= reach || (cell.exit > 0.0 && s + stride > cell.exit))
            stride = d;
        s += stride;
        omega = relax;
        if (s > reach)
            return clamp(lit, 0.0, 1.0);
    }
    // Out of steps: still among rock, nearly always deep in a cave. With
    // shadow maps, though, the march was cut short on purpose; they decide.
    return sun_shadow_maps ? clamp(lit, 0.0, 1.0) : 0.0;
}

#ifdef MESHED
void vertex()
{
    mesh_world = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz;
}
#else
void vertex()
{
    // The 2x2 quad covers the screen whatever the camera does.
    POSITION = vec4(VERTEX.xy, 1.0, 1.0);
}
#endif

// The water over unit direction dir, bilinear between texel centres as
// sdePlanetErosion reads the offsets: returns its level, and its flow as
// (s, t, speed in m/s, riverness) in flow.
float water_at(vec3 dir, out vec4 flow)
{
    uint n = uint(planet_water_size);
    vec3 c = sdeCubeFace(dir);
    int face = int(c.x);
    float last = float(n - 1u);
    float x = clamp(sdeCubeTexel(c.y, n), 0.0, last);
    float y = clamp(sdeCubeTexel(c.z, n), 0.0, last);
    float fx = min(floor(x), last - 1.0);
    float fy = min(floor(y), last - 1.0);
    float u = x - fx;
    float v = y - fy;
    ivec3 i = ivec3(int(fx), int(fy), face);
    ivec3 i10 = i + ivec3(1, 0, 0);
    ivec3 i01 = i + ivec3(0, 1, 0);
    ivec3 i11 = i + ivec3(1, 1, 0);
    float a = mix(texelFetch(planet_water, i, 0).r, texelFetch(planet_water, i10, 0).r, u);
    float b = mix(texelFetch(planet_water, i01, 0).r, texelFetch(planet_water, i11, 0).r, u);
    vec4 fa = mix(texelFetch(planet_water_flow, i, 0), texelFetch(planet_water_flow, i10, 0), u);
    vec4 fb = mix(texelFetch(planet_water_flow, i01, 0), texelFetch(planet_water_flow, i11, 0), u);
    vec4 f = mix(fa, fb, v);
    flow = vec4(f.r * 2.0 - 1.0, f.g * 2.0 - 1.0, f.b * kMaxFlowSpeed, f.a);
    return mix(a, b, v);
}

// How far q is over the water surface below or above it (negative: under
// it), with the flow there in flow.
float water_above(vec3 q, out vec4 flow)
{
    vec3 rel = q - planet_center;
    return length(rel) - planet_radius - water_at(normalize(rel), flow);
}

// The s and t axes of a cube face, as sdeCubeFace has them.
void face_axes(int face, out vec3 s, out vec3 t)
{
    if (face == 0) { s = vec3(0.0, 0.0, -1.0); t = vec3(0.0, 1.0, 0.0); }
    else if (face == 1) { s = vec3(0.0, 0.0, 1.0); t = vec3(0.0, 1.0, 0.0); }
    else if (face == 2) { s = vec3(1.0, 0.0, 0.0); t = vec3(0.0, 0.0, -1.0); }
    else if (face == 3) { s = vec3(1.0, 0.0, 0.0); t = vec3(0.0, 0.0, 1.0); }
    else if (face == 4) { s = vec3(1.0, 0.0, 0.0); t = vec3(0.0, 1.0, 0.0); }
    else { s = vec3(-1.0, 0.0, 0.0); t = vec3(0.0, 1.0, 0.0); }
}

// The ripples' slope at p along the surface's axes a and b: value noise
// ripple_size across, its gradient per ripple_size.
vec2 ripple(vec3 p, vec3 a, vec3 b)
{
    float k = 1.0 / ripple_size;
    float e = 0.2 * ripple_size;
    float h = sdeValueNoise(p * k, 71u);
    float ha = sdeValueNoise((p + a * e) * k, 71u);
    float hb = sdeValueNoise((p + b * e) * k, 71u);
    return vec2(ha - h, hb - h) * (ripple_size / e);
}

// The water's surface normal at p (up: away from the planet), from its
// flow (as water_at gives it) on cube face `face`. pixel is a pixel's width
// there in metres: ripples fade out before they'd shimmer.
vec3 water_normal(vec3 p, vec3 up, vec4 flow, int face, float time, float pixel)
{
    vec3 fs;
    vec3 ft;
    face_axes(face, fs, ft);
    vec3 along = fs * flow.x + ft * flow.y;
    along -= up * dot(along, up);
    vec3 a = length(along) > 1.0e-4 ? normalize(along)
                                    : normalize(cross(up, abs(up.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0)));
    vec3 b = cross(up, a);
    vec2 g = vec2(0.0);
    if (flow.w < 0.999) {
        // Still water: the wind's ripples drift slowly.
        g += ripple(p + (a + b) * (time * 0.15), a, b) * ripple_still * (1.0 - flow.w);
    }
    if (flow.w > 0.001) {
        // Running water: two copies of the ripples slide downstream half a
        // cycle apart, each fading out as it jumps back (a flow map), so
        // they run with the current without stretching.
        float period = 1.5;
        float ph0 = fract(time / period);
        float ph1 = fract(time / period + 0.5);
        float w0 = 1.0 - abs(2.0 * ph0 - 1.0);
        vec3 run = a * (flow.z * period);
        vec2 moving = ripple(p - run * ph0, a, b) * w0 + ripple(p - run * ph1 + b * 7.3, a, b) * (1.0 - w0);
        g += moving * ripple_river * flow.w;
    }
    g *= clamp(1.0 - 2.0 * pixel / ripple_size, 0.0, 1.0);
    return normalize(up - a * g.x - b * g.y);
}

void fragment()
{
    vec3 ro = CAMERA_POSITION_WORLD;
    // A pixel's footprint per metre along the ray, so detail is a pixel's
    // width wherever the ray is.
    // (Godot flips y for Vulkan, so the matrix entry is negative.)
    float footprint = detail_pixels * 2.0 / (abs(PROJECTION_MATRIX[1][1]) * VIEWPORT_SIZE.y);
#ifdef MESHED
    float t = length(mesh_world - ro);
    vec3 rd = (mesh_world - ro) / t;
    float steps = 0.0;
    vec3 p = mesh_world;
    ShadeCell shade;
    shade.on = false;
#else
    vec4 view = INV_PROJECTION_MATRIX * vec4(SCREEN_UV * 2.0 - 1.0, 1.0, 1.0);
    vec3 rd = normalize((INV_VIEW_MATRIX * vec4(normalize(view.xyz / view.w), 0.0)).xyz);
    float t = 0.0;
    bool hit = false;
    // Steps the ray took, counting a relaxed step as the steps it stands in
    // for, so that relaxing doesn't lighten step_occlusion.
    float steps = 0.0;
    // With regions, finding a point's region costs more than the fractal;
    // the walk remembers it, so only steps nearing a border search again.
    SdePlanet planet = world_planet();
    SdeFractal fractal = world_fractal();
    SdeCarveGrid grid = carve_grid();
    SdeWorldWalk walk = sdeWorldWalkStart();
    bool cells = ray_cells_on(fractal);
    RayCell cell;
    cell.exit = -1.0;
    // Over-relaxed steps (see relax): the last point's distance and the
    // step taken from it.
    float omega = relax;
    float last = 0.0;
    float stride = 0.0;
    for (int i = 0; i < max_steps && t < max_distance; i++) {
        float world;
        float from = t;
        if (cells) {
            world = ray_cell_step(planet, fractal, ro, rd, footprint * t, sdeHitThreshold(t), t, cell);
        } else {
            walk = sdeWorldWalk(planet, fractal, ro + rd * t, footprint * t, walk);
            world = walk.distance;
        }
        if (t != from)
            stride = 0.0; // crossed a cell's wall: nothing to check against
        vec3 q = ro + rd * t;
        float d = sdeApplyCarveGrid(world, q, grid);
        // A step past the last point's distance is safe only if the spheres
        // clear around the two points overlap: if not, a surface could lie
        // between them, so go back to where the distance alone would have
        // stepped, and take this one step unrelaxed.
        if (omega > 1.0 && abs(d) + last < stride) {
            t -= stride - last;
            stride = 0.0;
            omega = 1.0;
            cell.exit = -1.0;
            continue;
        }
        if (d < sdeHitThreshold(t)) {
            hit = true;
            break;
        }
        last = d;
        stride = d * omega;
        // Unrelaxed where the next point couldn't check the step: past
        // max_distance the ray ends, and past a cell's wall the next cell's
        // distance says nothing about this one's rock.
        if (t + stride >= max_distance || (cell.exit > 0.0 && t + stride > cell.exit))
            stride = d;
        t += stride;
        steps += omega;
        omega = relax;
    }
    // Rays that run out of steps are grazing a ridge; count them as hits like
    // the native host does, to avoid sky-coloured cracks along silhouettes.
    if (!hit && t >= max_distance)
        discard;

    vec3 p = ro + rd * t;
    // Shading samples around the hit stay in its cell mostly: find it once.
    ShadeCell shade;
    shade.on = cells;
    shade.at = p;
    if (cells)
        shade.cell = ray_cell(planet, fractal, p, rd, 0.0);
#endif
    vec3 n = sde_normal(shade, p, 0.001 * t + 0.01, footprint * t);
    // The shape's orientation a few metres across, for choosing materials:
    // per pixel, every bump of a fractal would flip the slope and switch
    // material.
    float shape_scale = max(4.0, 0.03 * t);
    vec3 shape = sde_normal(shade, p, shape_scale, shape_scale);
    // Near occlusion shades crevices; openness and the ray's steps say how
    // enclosed the place is. The fill takes the near term only halfway, so
    // it shades the cave's shape without dimming it all.
    float near = 1.0;
    if (ao_strength > 0.0)
        near = sde_ao(shade, p, n, max(ao_radius * t, 0.05), footprint * t);
    float open = sde_openness(shade, p, shape, footprint * t);
    float enclosed = 1.0 - step_occlusion * min(steps / 96.0, 1.0);
    if (openness > 0.0)
        enclosed *= mix(1.0, open, openness);

    vec3 up = normalize(p - planet_center);
    float height = (length(p - planet_center) - planet_radius) / max(planet_amplitude, 1.0);
    vec4 w0;
    vec4 w1;
    vec4 w2;
    terrain_weights(p, shape, up, height, open, w0, w1, w2);
    float fractal_own = fractal_share(p, footprint * t);
    float trap_c = 1.0e20;
    float strata = 1.0;
    if (fractal_own > 0.0) {
        trap_c = fold_trap(p, footprint * t);
        strata = strata_gradient(trap_c);
        strata_weights(strata, fractal_own, w0, w1, w2);
    }
    // The hit's change per pixel, for mip levels. Across a silhouette it
    // jumps to the far surface, so it's held to what a surface this steep
    // to the ray could stretch a pixel to, and a little over.
    float pixel = 2.0 / (abs(PROJECTION_MATRIX[1][1]) * VIEWPORT_SIZE.y) * t;
    vec3 dpdx = dFdx(p);
    vec3 dpdy = dFdy(p);
    float most = 2.0 * pixel / max(abs(dot(n, rd)), 0.02);
    dpdx *= min(1.0, most / max(length(dpdx), 1.0e-6));
    dpdy *= min(1.0, most / max(length(dpdy), 1.0e-6));
    vec3 albedo;
    float roughness;
    float occlusion;
    vec3 bumped;
    PaletteHit near_ = palette_hit(p, n, dpdx, dpdy, palette_tile);
    PaletteHit far_ = palette_hit(p, n, dpdx, dpdy, palette_tile_far);
    palette_mix(near_, far_, w0, w1, w2, albedo, roughness, occlusion, bumped);
    // Broad light and dark patches, so repeats don't line up into a grid.
    albedo *= mix(0.8, 1.1, sdeRegionNoise(p * (1.0 / 23.0), 233u).x);
    albedo *= mix(1.0, mix(1.0 - strata_tone, 1.0 + 0.5 * strata_tone, strata), fractal_own);
    if (material_view != 0) {
        albedo = trap_view(p, footprint * t);
        roughness = 0.9;
        occlusion = 1.0;
        bumped = n;
    }

    // The planet's own ground under the water: the ray crossed the water's
    // surface on the way here, and passed through to here. The surface is
    // found by stepping back from here until above it, then bisecting: a
    // river's surface falls along its course, so no one level would do
    // (a sphere at this point's level floated over lower ground nearby).
    // The water was baked for the planet alone, so other ground under its
    // level (a fractal's, a cave's floor) stays dry, and so does everything
    // seen from under the surface for now.
    hit_water = 0.0;
    if (planet_water_size > 0 && material_view == 0) {
        vec3 rel = p - planet_center;
        vec3 dir = normalize(rel);
        float height = length(rel) - planet_radius;
        vec4 flow;
        float level = water_at(dir, flow);
        if (level > height && water_above(ro, flow) > 0.0
            && abs(height - sdePlanetHeight(world_planet(), dir)) < max(0.5, 0.004 * t)) {
            float under = t; // under the surface
            float over = t;  // over it, once found
            bool found = false;
            float back = 0.25;
            for (int k = 0; k < 20 && !found; k++) {
                over = max(t - back, 0.0);
                if (water_above(ro + rd * over, flow) > 0.0)
                    found = true;
                else
                    under = over;
                back *= 2.0;
            }
            if (found) {
                for (int k = 0; k < 10; k++) {
                    float mid = 0.5 * (over + under);
                    if (water_above(ro + rd * mid, flow) > 0.0)
                        over = mid;
                    else
                        under = mid;
                }
                float enter = 0.5 * (over + under);
                vec3 surface = ro + rd * enter;
                water_at(normalize(surface - planet_center), flow);
                float river = flow.w;
                float seen = exp(-(t - enter) / max(mix(water_clarity, river_clarity, river), 0.01));
                albedo = mix(mix(water_color, river_color, river), albedo, seen);
                roughness = mix(mix(water_roughness, river_roughness, river), roughness, seen);
                occlusion = mix(1.0, occlusion, seen);
                float floor_t = t;
                t = enter;
                p = surface;
                n = water_normal(p, normalize(p - planet_center), flow, int(sdeCubeFace(dir).x), TIME,
                                 pixel * t / max(floor_t, 1.0e-3));
                bumped = normalize(mix(n, bumped, seen * seen));
                hit_water = 1.0 - seen;
            }
        }
    }

    ALBEDO = albedo;
    ROUGHNESS = roughness;
    AO = near * enclosed * occlusion;
    AO_LIGHT_AFFECT = ao_light_affect;
    float fill = cave_fill * enclosed * mix(1.0, near, 0.5) * exp(-t / cave_fill_range);
    EMISSION = albedo * cave_fill_color * fill;
    hit_world = p;
    hit_normal = n;
    hit_t = t;
    hit_detail = footprint * t;
    NORMAL = normalize((VIEW_MATRIX * vec4(bumped, 0.0)).xyz);
#ifndef MESHED
    // Godot lights (and shadows) a fragment at VERTEX, which here is the quad
    // in front of the camera; LIGHT_VERTEX moves that to the raymarched hit.
    vec4 view_hit = VIEW_MATRIX * vec4(p, 1.0);
    LIGHT_VERTEX = view_hit.xyz;
    if (sun_shadow_maps)
        LIGHT_VERTEX = (VIEW_MATRIX * vec4(p + sun_direction * sun_march_distance, 1.0)).xyz;
    vec4 clip = PROJECTION_MATRIX * view_hit;
    DEPTH = clip.z / clip.w;
    // Fully opaque, but drawn as transparent (see render_mode) so the march
    // runs once per pixel.
    ALPHA = 1.0;
#endif
}

// Diffuse only (the terrain is rough), with sunlight shadowed by the field.
// Other lights fall off as Godot has them.
void light()
{
    float shadow = 1.0;
#ifdef MESHED
    bool sdf_shadows = mesh_sdf_shadows;
#else
    bool sdf_shadows = true;
#endif
    // In shadow on the maps already (ATTENUATION carries them): no march.
    if (sun_shadow_maps && LIGHT_IS_DIRECTIONAL && ATTENUATION < 0.01)
        sdf_shadows = false;
    if (sdf_shadows && LIGHT_IS_DIRECTIONAL && sun_shadows > 0.0 && dot(NORMAL, LIGHT) > 0.0) {
        vec3 dir = normalize((INV_VIEW_MATRIX * vec4(LIGHT, 0.0)).xyz);
        vec3 start = hit_world + hit_normal * (0.002 * hit_t + 0.02);
        shadow = mix(1.0, sde_sun(start, dir, hit_detail, shadow_softness), sun_shadows);
    }
    DIFFUSE_LIGHT += clamp(dot(NORMAL, LIGHT), 0.0, 1.0) * ATTENUATION * shadow * LIGHT_COLOR / PI;
    // The sun's glint off water (normalised Blinn-Phong, Schlick's Fresnel).
    if (hit_water > 0.0) {
        vec3 h = normalize(LIGHT + VIEW);
        float fresnel = 0.02 + 0.98 * pow(1.0 - clamp(dot(NORMAL, VIEW), 0.0, 1.0), 5.0);
        float spec = pow(max(dot(NORMAL, h), 0.0), water_shininess) * (water_shininess + 8.0) / (8.0 * PI);
        SPECULAR_LIGHT += spec * fresnel * hit_water * clamp(dot(NORMAL, LIGHT), 0.0, 1.0) * ATTENUATION * shadow
            * LIGHT_COLOR;
    }
}
