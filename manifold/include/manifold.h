/* manifold.h: the C ABI for Manifold, an engine-agnostic game core.
 *
 * Every host (native runtime, Godot GDExtension, UE5 plugin, .NET P/Invoke)
 * talks to Manifold only through this header. Rules for changing it:
 *   - plain C types and POD structs only; no C++ or STL across the boundary
 *   - append fields and functions, never reorder; bump MF_API_VERSION on any break
 *   - Manifold owns memory it hands out; hosts never free its pointers themselves
 */
#ifndef MANIFOLD_H
#define MANIFOLD_H

#include <stdint.h>

#if defined(MF_STATIC)
#  define MF_API
#elif defined(_WIN32)
#  if defined(MF_BUILDING)
#    define MF_API __declspec(dllexport)
#  else
#    define MF_API __declspec(dllimport)
#  endif
#else
#  define MF_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define MF_API_VERSION 15u

typedef struct mf_context mf_context;

typedef enum mf_result {
    MF_OK = 0,
    MF_ERROR_INVALID_ARGUMENT = 1,
    MF_ERROR_OUT_OF_MEMORY = 2,
    MF_ERROR_CAPACITY = 3 /* output buffer too small; the call reports the size needed */
} mf_result;

/* Mirrors SdePlanet in manifold/shared/sde_terrain.h, which the GPU uses too.
 * The surface lies between radius and radius + amplitude from center, so
 * "up" anywhere is away from center. */
typedef struct mf_planet_params {
    float center[3];
    float radius;     /* lowest valleys, metres from center; > 0 */
    float amplitude;  /* highest peaks above radius, metres; >= 0 */
    float frequency;  /* features per metre of ground in the first octave */
    uint32_t octaves; /* 1..16 */
    uint32_t seed;
} mf_planet_params;

/* What a carve does to the terrain. */
typedef enum mf_carve_op {
    MF_CARVE_SUBTRACT = 0, /* digs the sphere out */
    MF_CARVE_ADD = 1       /* fills the sphere with rock */
} mf_carve_op;

/* A sphere subtracted from or added to the terrain (runtime CSG carve).
 * Carves apply in the order they were added, so a later carve wins where they
 * overlap: an add can fill a hole and a subtract can dig through an add.
 * Zero-initialised fields give a subtract. 32 bytes, so arrays upload to the
 * GPU as-is. */
typedef struct mf_carve {
    float center[3];
    float radius;
    uint32_t op;          /* mf_carve_op */
    uint32_t reserved[3]; /* must be zero */
} mf_carve;

/* One slot of the carve grid's hash table. Mirrors SdeCarveCell. */
typedef struct mf_carve_cell {
    uint32_t offset; /* into mf_carve_grid.carves */
    uint32_t count;
} mf_carve_cell;

/* Spatial hash grid over the carves, so each SDE evaluation only tests carves
 * near the point. Hosts upload both arrays as they are and evaluate with
 * sdeApplyCarveGrid from manifold/shared/sde_terrain.h; they never need to
 * decode the layout themselves. */
typedef struct mf_carve_grid {
    const mf_carve_cell* cells; /* cell_count slots */
    const mf_carve* carves;     /* global_count global carves, then each slot's list (globals included) */
    uint32_t cell_count;        /* power of two, at least 1 */
    uint32_t carve_count;       /* entries in carves, duplicates included */
    uint32_t global_count;      /* carves too large to list per cell, always tested */
    /* Bounds of the add carves listed in cells; add_min[0] > add_max[0] when
     * there are none. */
    float add_min[3];
    float add_max[3];
} mf_carve_grid;

/* Fractals are composed from steps, after PySpace (github.com/HackerPoet/PySpace):
 * folds move the point being evaluated, and shapes measure a distance from
 * wherever the folds have taken it. A fractal keeps the nearest shape distance,
 * divided by how much the folds have scaled space. Field use per op, all in
 * fractal units: */
typedef enum mf_fold_op {
    MF_FOLD_ABS = 1,             /* p = |p - v| + v, per axis */
    MF_FOLD_PLANE = 2,           /* mirrors across the plane dot(p, v) = k onto its +v side; v nonzero */
    MF_FOLD_BOX = 3,             /* reflects each axis back inside [-v, v]; v > 0 */
    MF_FOLD_SPHERE = 4,          /* inverts inside radius u[1], scales by u[1]^2 / u[0]^2 inside u[0]; 0 < u[0] <= u[1] */
    MF_FOLD_MENGER = 5,          /* sorts p so x >= y >= z */
    MF_FOLD_SIERPINSKI = 6,      /* mirrors across the planes x + y = 0, x + z = 0, y + z = 0 */
    MF_FOLD_SCALE_TRANSLATE = 7, /* p = p * k + v; k nonzero */
    MF_FOLD_SCALE_ORIGIN = 8,    /* p = p * k + the point being evaluated (Mandelbox); k nonzero */
    MF_FOLD_ROTATE_X = 9,        /* rotates by k radians about x */
    MF_FOLD_ROTATE_Y = 10,       /* about y */
    MF_FOLD_ROTATE_Z = 11,       /* about z */
    MF_FOLD_REPEAT = 12,         /* folds each axis with v > 0 into one cell of period v; v >= 0 */
    MF_SHAPE_SPHERE = 64,        /* sphere of radius k > 0 at v */
    MF_SHAPE_BOX = 65,           /* box of half extents u > 0 at v */
    MF_SHAPE_TETRAHEDRON = 66    /* regular tetrahedron at v with vertices k > 0 along each (+-1, +-1, +-1) of even parity */
} mf_fold_op;

/* One step of a fractal; unused fields are ignored. */
typedef struct mf_fold {
    uint32_t op; /* mf_fold_op */
    float v[3];
    float u[3];
    float k;
} mf_fold;

#define MF_MAX_FRACTAL_STEPS 64u
#define MF_MAX_FRACTAL_ITERATIONS 256u

/* How a fractal and the planet make the world. With a blend radius, joins
 * are rounded over about that many metres; the distance estimate stays as
 * reliable as the two it combines. Rounding trusts both distances, though,
 * and most fractals' estimates run well under the true distance away from
 * their surface: within the fractal's bound, wherever its estimate is under
 * the blend radius, a union raises the ground (and a subtract lowers it) by
 * up to blend / 4, even far from the fractal. Blend suits fractals with
 * accurate estimates (shapes with few folds); keep it 0 otherwise. With
 * regions, the op applies inside each region the fractal fills. */
typedef enum mf_combine_op {
    MF_COMBINE_REPLACE = 0,  /* the fractal alone */
    MF_COMBINE_UNION = 1,    /* the planet and the fractal */
    MF_COMBINE_SUBTRACT = 2, /* the planet with the fractal cut out of it */
    MF_COMBINE_INTERSECT = 3 /* only where both are */
} mf_combine_op;

/* Where each region places its copy of the fractal. */
typedef enum mf_region_anchor {
    MF_REGION_ANCHOR_WORLD = 0, /* at mf_fractal_params.center, as without regions */
    MF_REGION_ANCHOR_SITE = 1   /* toward the region's site (a point inside it) from the planet's centre, as
                                   far out as center is: with center on the ground, each copy sits on the
                                   ground under its region */
} mf_region_anchor;

/* Regions split space (around the planet's centre) into cells, each seeded
 * from its position: a cell holds either the planet alone or a copy of the
 * fractal (combined with the planet by mf_fractal_params.combine), placed
 * with the cell's own rotation and scale. Cells are 3D Voronoi cells around
 * sites jittered off a grid, so their borders are flat walls. Across
 * a band at least `transition` metres wide around each border, the world
 * morphs from one region to the next; inside a band the distance estimate is
 * scaled down to stay safe, which costs raymarching and mesh-skipping speed
 * there. A transition of 0 makes borders sharp instead: each region's world
 * ends in a wall at its border, with no band, so no step pays for one.
 * Zero-initialised, regions are off; see mf_default_region_params.
 *
 * Each point searches the 27 grid cells around it, which is exact only if
 * bands stay narrow next to the cells: transition may be at most
 * margin * size, where margin =
 * (1.5 - jitter / 2 - sqrt(3) * (0.5 + jitter / 2)) / 2: 0.317 at jitter 0,
 * 0.146 at 0.25, 0.112 at 0.3, 0.01 at 0.45. */
typedef struct mf_region_params {
    uint32_t enabled;  /* 0: the fractal everywhere, placed once */
    float size;        /* metres between grid sites, roughly a region's width; > 0 */
    float fraction;    /* share of regions holding the fractal, [0, 1]; the rest are planet */
    float transition;  /* metres, >= 0; 0 gives sharp borders */
    uint32_t seed;
    float jitter;      /* [0, 0.45]: how far sites stray from the grid; 0 gives cubes */
    uint32_t anchor;   /* mf_region_anchor */
    float rotation;    /* [0, 1]: each copy turns by up to this many half turns about a random axis */
    float scale_range; /* [0, 8]: each copy scales by 2^x, x random in [-scale_range, scale_range] */
} mf_region_params;

/* Steps [0, head_count) run once, then [head_count, head_count + loop_count)
 * repeat iterations times, then the rest run once. */
typedef struct mf_fractal_params {
    float center[3];     /* world position of the fractal's origin */
    float scale;         /* metres per fractal unit; > 0 */
    float bound_radius;  /* metres; > 0 clips the fractal to this sphere around center, and rays from
                            outside it skip the iterations. 0 leaves it unbounded. */
    float step_scale;    /* (0, 1]; scales the distance estimate. Lower it if raymarching shows holes. */
    uint32_t iterations; /* <= MF_MAX_FRACTAL_ITERATIONS */
    uint32_t head_count;
    uint32_t loop_count;
    uint32_t combine;    /* mf_combine_op; 0 (replace) when zero-initialised */
    float blend;         /* metres, >= 0; 0 joins sharply */
    mf_region_params regions;
} mf_fractal_params;

/* A step as the shared SDE code reads it: an mf_fold with its parameters
 * prepared (rotations as sine and cosine, sphere fold radii squared, plane
 * normals unit length). Mirrors SdeFractalStep; 32 bytes, uploads as-is. */
typedef struct mf_fractal_step {
    float v[3];
    uint32_t op;
    float u[3];
    float k;
} mf_fractal_step;

/* The fractal ready to upload. Hosts evaluate it with sdeWorld from
 * manifold/shared/sde_fractal.h; step_count is 0 while the world is the planet. */
typedef struct mf_fractal_view {
    const mf_fractal_step* steps;
    uint32_t step_count;
    mf_fractal_params params;
} mf_fractal_view;

/* Scenes from PySpace's demo, for testing. */
typedef enum mf_fractal_preset_id {
    MF_FRACTAL_MANDELBOX = 0,
    MF_FRACTAL_MENGER = 1,
    MF_FRACTAL_SIERPINSKI_TETRAHEDRON = 2,
    MF_FRACTAL_MAUSOLEUM = 3,
    MF_FRACTAL_TREE_PLANET = 4,
    MF_FRACTAL_SNOW_STADIUM = 5,
    MF_FRACTAL_BUTTERWEED_HILLS = 6,
    MF_FRACTAL_PRESET_COUNT = 7
} mf_fractal_preset_id;

MF_API uint32_t mf_api_version(void);
MF_API void mf_default_planet_params(mf_planet_params* out_params);
/* Regions on, about 1.5 km across, half of them fractal, with 50 m
 * transitions and gently bent borders; every copy placed as without regions. */
MF_API void mf_default_region_params(mf_region_params* out_params);

/* Threads: functions taking a const mf_context* only read it, so any number of
 * them may run concurrently on the same context. Functions taking a non-const
 * mf_context* modify it and must not overlap any other call on that context.
 * To mesh or query on a worker while the main thread keeps carving, give the
 * worker an mf_clone. */

/* params may be NULL to use the defaults. */
MF_API mf_result mf_create(const mf_planet_params* params, mf_context** out_ctx);
/* An independent copy of ctx (planet and carves); later changes to either
 * don't affect the other. */
MF_API mf_result mf_clone(const mf_context* ctx, mf_context** out_ctx);
MF_API void mf_destroy(mf_context* ctx);

MF_API mf_result mf_get_planet_params(const mf_context* ctx, mf_planet_params* out_params);
MF_API mf_result mf_set_planet_params(mf_context* ctx, const mf_planet_params* params);

/* Adds a fractal of count steps to the world, combined with the planet as
 * params->combine and params->regions say; count 0 (steps may then be NULL)
 * goes back to the planet alone. Fails with MF_ERROR_INVALID_ARGUMENT, leaving
 * the world as it was, unless the params and every step are valid (see
 * mf_fold_op, mf_combine_op and mf_region_params), count <= MF_MAX_FRACTAL_STEPS, head_count + loop_count <=
 * count, and at least one step is a shape. Carves apply on top of the
 * world. */
MF_API mf_result mf_set_fractal(mf_context* ctx, const mf_fractal_params* params, const mf_fold* steps,
                                uint32_t count);
/* The pointers are valid until the next mf_set_fractal. */
MF_API mf_result mf_get_fractal(const mf_context* ctx, mf_fractal_view* out_view);
/* Writes shader source for the current fractal: sdeFractalUnits and
 * sdeFractalTrap from manifold/shared/sde_fractal.h with the steps baked in,
 * which run several times faster on GPUs than sde_fractal_interpreter.h.
 * Include it after sde_fractal.h and before sde_world.h, and regenerate and
 * recompile after every mf_set_fractal. Without a fractal it is stubs
 * sde_world.h never calls. The text is NUL-terminated; *out_length excludes the NUL. If
 * capacity is under *out_length + 1, writes nothing and returns
 * MF_ERROR_CAPACITY; out_text may be NULL when capacity is 0. */
MF_API mf_result mf_fractal_source(const mf_context* ctx, char* out_text, uint32_t capacity, uint32_t* out_length);
/* Fills in a preset scaled to fit within radius metres of center. Writes up
 * to capacity steps; *out_count is the number the preset needs, and
 * MF_ERROR_CAPACITY means capacity was too small. */
MF_API mf_result mf_fractal_preset(uint32_t preset, const float center[3], float radius,
                                   mf_fractal_params* out_params, mf_fold* out_steps, uint32_t capacity,
                                   uint32_t* out_count);

/* Signed distance estimate including carves: negative inside solid ground.
 * A conservative bound, not an exact distance; safe to step along. */
MF_API float mf_sde_eval(const mf_context* ctx, float x, float y, float z);

/* What an axis-aligned box can contain. EMPTY and SOLID are guarantees;
 * SURFACE only means the box might contain surface. */
typedef enum mf_box_class {
    MF_BOX_EMPTY = 0,  /* all air, carves included */
    MF_BOX_SOLID = 1,  /* all solid ground */
    MF_BOX_SURFACE = 2 /* may contain surface */
} mf_box_class;

/* Classifies the box [box_min, box_max]. Conservative: invalid arguments
 * (NULL, NaN, or min > max) give MF_BOX_SURFACE, the answer that never skips
 * anything. */
MF_API mf_box_class mf_classify_box(const mf_context* ctx, const float box_min[3], const float box_max[3]);

/* A cube that may contain surface. 16 bytes, so arrays upload to the GPU as-is. */
typedef struct mf_surface_cell {
    float center[3];
    float half_size;
} mf_surface_cell;

typedef struct mf_surface_cell_params {
    float center[3];     /* root cube to subdivide */
    float half_size;
    float viewer[3];     /* detail is highest here */
    float detail;        /* split while half_size > detail * distance to viewer; smaller is finer */
    float min_half_size; /* never split below this; > 0 */
} mf_surface_cell_params;

/* Subdivides the root cube as an octree, dropping cubes that mf_classify_box
 * proves empty or solid, and writes the remaining leaves: together they
 * contain every point of surface inside the root. Cells are coarser further
 * from the viewer. If more than capacity cells result, writes the first
 * capacity, sets *out_count to the number needed and returns
 * MF_ERROR_CAPACITY; out_cells may be NULL when capacity is 0. */
MF_API mf_result mf_surface_cells(const mf_context* ctx, const mf_surface_cell_params* params,
                                  mf_surface_cell* out_cells, uint32_t capacity, uint32_t* out_count);

/* A triangle mesh of the surface, owned by Manifold. */
typedef struct mf_mesh mf_mesh;

typedef struct mf_mesh_params {
    float origin[3];   /* minimum corner of the region */
    float cell_size;   /* grid spacing, metres; > 0 */
    uint32_t cells[3]; /* grid cells per axis, each >= 1; the region ends at origin + cells * cell_size */
    /* 0 or 1: off. n >= 2: guess where the ground is solid instead of proving
     * it, which mf_classify_box rarely can inside fractals. Each block that
     * may hold surface is sampled every n grid points (at most 4, the
     * mesher's block size); if every sample is rock, its other points are
     * taken as rock without evaluating them. Fractal rock then meshes several
     * times faster, but air pockets that fit between the samples are lost: at
     * spacing s = n * cell_size, any pocket or chamber wider than about
     * 1.7 s in every direction is always kept, and any tunnel wider than
     * about 1.4 s across. The mesh stays closed either way. */
    uint32_t interior_spacing;
    /* Metres, >= 0. Fractal features smaller than this are left out: the
     * fold loop stops once what it adds is smaller, blending the last two
     * levels so the surface stays smooth (see sde_fractal.h). Fewer
     * iterations mesh faster; the cell size is a good value, as the mesh
     * can't show smaller features anyway. 0 keeps every iteration. */
    float detail;
} mf_mesh_params;

/* Read-only view of a mesh, valid until mf_mesh_destroy. */
typedef struct mf_mesh_data {
    const float* positions;  /* vertex_count packed xyz */
    const float* normals;    /* vertex_count packed xyz, unit length, pointing into air */
    const uint32_t* indices; /* index_count indices, three per triangle, wound counter-clockwise seen from air */
    uint32_t vertex_count;
    uint32_t index_count;
} mf_mesh_data;

/* Meshes the surface inside a region with Surface Nets, carves included.
 * Blocks of the region that mf_classify_box proves empty or solid are
 * skipped without evaluating the SDE (see also interior_spacing). The mesh is closed where the surface is
 * enclosed by the region, and open where the surface leaves it. At most 2^24
 * cells per call. */
MF_API mf_result mf_mesh_region(const mf_context* ctx, const mf_mesh_params* params, mf_mesh** out_mesh);
MF_API mf_result mf_mesh_get(const mf_mesh* mesh, mf_mesh_data* out_data);
MF_API void mf_mesh_destroy(mf_mesh* mesh);

/* Level of detail: the world meshed as nested boxes of chunks around a
 * viewer, each level's cells twice the size of the one inside it. Level L's
 * box is 2 * radius chunks of chunk_cells cells (cell_size * 2^L metres)
 * along each side. Each box is centred on the next coarser level's chunk
 * grid, so it lies inside that box and its faces fall on that level's chunk
 * faces; a level draws only its chunks outside the finer box. Chunks are
 * keyed by level and grid coordinates, so a host can cache their meshes. */
typedef struct mf_lod_params {
    float cell_size;      /* level 0's cells, metres; > 0 */
    uint32_t chunk_cells; /* cells along each side of a chunk; >= 2 */
    uint32_t levels;      /* 1 to MF_MAX_LOD_LEVELS */
    uint32_t radius;      /* chunks from a level's centre to each face of its box; even, 2 to 1024 */
} mf_lod_params;

#define MF_MAX_LOD_LEVELS 16u

typedef struct mf_chunk {
    int32_t level;
    int32_t x, y, z; /* the chunk spans [x, x + 1) * chunk size metres along x, and so on */
} mf_chunk;

/* The chunks around viewer, finest level first. capacity 0 with out_chunks
 * NULL just counts them; too small a capacity gives MF_ERROR_CAPACITY with the
 * count needed. */
MF_API mf_result mf_lod_chunks(const mf_lod_params* params, const float viewer[3], mf_chunk* out_chunks,
                               uint32_t capacity, uint32_t* out_count);
/* Meshes a chunk as mf_mesh_region would, with detail its cell size. The
 * chunks of a level meet without cracks or doubled triangles; where levels
 * meet, the cells differ in size and the meshes don't join. */
MF_API mf_result mf_lod_mesh_chunk(const mf_context* ctx, const mf_lod_params* params, const mf_chunk* chunk,
                                   mf_mesh** out_mesh);

/* Marches from origin along dir (normalised by the callee) for up to
 * max_distance metres, using the same hit test as the GPU raymarcher.
 * Returns 1 and writes the distance travelled to *out_distance on a hit;
 * returns 0 and leaves *out_distance alone on a miss or invalid argument.
 * Starting inside solid ground counts as a hit at distance 0. */
MF_API uint32_t mf_raycast(const mf_context* ctx, const float origin[3], const float dir[3],
                           float max_distance, float* out_distance);

/* Batch form of mf_sde_eval, with identical results: positions_xyz holds count
 * packed xyz triples. Several times faster per point on fractals. */
MF_API mf_result mf_sde_eval_batch(const mf_context* ctx, const float* positions_xyz,
                                   uint32_t count, float* out_distances);

/* mf_sde_eval and mf_sde_eval_batch leaving out fractal features smaller
 * than detail metres (see mf_mesh_params.detail), for queries that should
 * match a surface drawn or meshed at that detail. The two agree exactly,
 * and detail 0 gives mf_sde_eval's result. The single form treats an
 * invalid detail as 0; the batch form rejects it. */
MF_API float mf_sde_eval_detail(const mf_context* ctx, float x, float y, float z, float detail);
MF_API mf_result mf_sde_eval_batch_detail(const mf_context* ctx, const float* positions_xyz, uint32_t count,
                                          float detail, float* out_distances);

/* Appends a carve. Fails with MF_ERROR_INVALID_ARGUMENT unless radius is
 * finite and > 0, center is finite, op is an mf_carve_op and reserved is zero. */
MF_API mf_result mf_carve_add(mf_context* ctx, const mf_carve* carve);
MF_API void mf_carve_clear(mf_context* ctx);
MF_API uint32_t mf_carve_count(const mf_context* ctx);
/* Tightly packed array of mf_carve_count() carves, in the order they were
 * added. Valid until the next mf_carve_add or mf_carve_clear. */
MF_API const mf_carve* mf_carve_data(const mf_context* ctx);
/* The carve grid, ready to upload to GPU buffers. Rebuilt by every
 * mf_carve_add and mf_carve_clear; the pointers are valid until the next one. */
MF_API mf_result mf_get_carve_grid(const mf_context* ctx, mf_carve_grid* out_grid);

/* Terrain height above planet.radius, in metres, for count packed xyz
 * directions from the planet centre (normalised for you; zero vectors are
 * rejected). This is the planet's own terrain, with any baked erosion, but no
 * carves, fractal or regions.
 * Erosion tiles sample it for their input. */
MF_API mf_result mf_planet_heights(const mf_context* ctx, const float* dirs_xyz, uint32_t count,
                                   float* out_heights);
/* As mf_planet_heights, but the planet's noise alone (no erosion), with
 * the octaves finer than finest cycles per metre left out (at their
 * mean): the terrain as a grid that can't hold them sees it. */
MF_API mf_result mf_planet_noise_below(const mf_context* ctx, const float* dirs_xyz, uint32_t count, float finest,
                                       float* out_heights);

/* Droplet hydraulic erosion (after Beyer 2015) over a square-celled
 * heightfield. Each droplet starts at a random point, runs downhill with
 * some inertia, picks up sediment while it can carry more than it has
 * (capacity grows with slope, speed and water) and drops it otherwise, and
 * evaporates. Droplets run one after another from one seed, so a run is
 * deterministic: the same inputs give the same output bit for bit on a
 * given build. All lengths are metres, so a tile keeps its look at another
 * cell_size if the droplet count scales with the cell count. */
typedef struct mf_erosion_params {
    uint32_t droplets;   /* how many to run */
    uint32_t seed;
    uint32_t max_steps;  /* a droplet's lifetime, in steps of one cell */
    float cell_size;     /* metres between samples; > 0 */
    float inertia;       /* [0, 1): how much of its heading a droplet keeps each step */
    float capacity;      /* metres of sediment carried per unit slope (m/m), speed and water */
    float min_slope;     /* slope (m/m) capacity never falls below, so flats still erode a little */
    float erode_rate;    /* [0, 1]: share of spare capacity taken up per step */
    float deposit_rate;  /* [0, 1]: share of excess sediment dropped per step */
    float evaporation;   /* [0, 1): share of water lost per step */
    float gravity;       /* m/s^2 */
    float radius;        /* metres; erosion is spread over cells within it */
    float initial_water;
    float initial_speed; /* m/s */
} mf_erosion_params;

/* Per-cell results, width * height floats each, row-major like heights.
 * Any pointer may be null to skip that map. */
typedef struct mf_erosion_maps {
    float* eroded;    /* metres of rock removed */
    float* deposited; /* metres of sediment laid down */
    float* flow;      /* water that passed through the cell, summed over steps */
} mf_erosion_maps;

MF_API void mf_default_erosion_params(mf_erosion_params* out_params);

/* Erodes heights (width * height metres, row-major, x fastest) in place.
 * The outermost ring of cells never changes: it's the base level water
 * drains to, and the cells next to it erode least naturally, so erode a
 * padded tile and keep its middle. Maps are zeroed first. Sediment still
 * carried when a droplet dies or
 * leaves the tile is lost, so sum(heights) falls by sum(eroded) -
 * sum(deposited). Fails with MF_ERROR_INVALID_ARGUMENT for a tile smaller
 * than 2x2, non-finite heights or parameters out of range. */
MF_API mf_result mf_erode_droplets(const mf_erosion_params* params, uint32_t width, uint32_t height,
                                   float* heights, const mf_erosion_maps* out_maps);

/* Thermal erosion: wherever ground is steeper than talus, rate of half the
 * excess (over a cell's width) slides downhill. A cell's slope is the
 * steepest way down along x and along y combined, which is exact for a
 * plane facing any way, so slopes hold at talus in every direction and
 * leave no facets along the grid; what moves is split between the x and y
 * neighbours below by how steeply each way falls. Every cell moves from
 * the same snapshot, so the result doesn't depend on order. Slopes at or
 * under talus never change. */
typedef struct mf_thermal_params {
    uint32_t iterations;
    float cell_size; /* metres between samples; > 0 */
    float talus;     /* steepest slope that holds, m/m (tan of the angle of repose); >= 0 */
    float rate;      /* (0, 1]: share of the excess moved per iteration */
} mf_thermal_params;

MF_API void mf_default_thermal_params(mf_thermal_params* out_params);

/* Slumps heights (as mf_erode_droplets lays them out) in place, keeping the
 * outermost ring fixed; what moves stays inside the ring, so sum(heights)
 * holds. out_moved, if not null, gets the metres that slid out of each cell
 * over all iterations. Fails with MF_ERROR_INVALID_ARGUMENT for a tile
 * smaller than 2x2, non-finite heights or parameters out of range. */
MF_API mf_result mf_erode_thermal(const mf_thermal_params* params, uint32_t width, uint32_t height,
                                  float* heights, float* out_moved);

/* Erosion over geological time at the scale of valleys and river networks,
 * on a coarse network of nodes about spacing metres apart (as
 * mf_planet_drainage's). The network sees the planet's noise with only
 * the octaves at least two spacings across, so it shapes the large forms
 * and leaves the fine ones to the cube-sphere.
 *
 * Each time step routes the water (as mf_planet_drainage does), then:
 *   - channels cut by stream power: ground falls at erodibility *
 *     sqrt(area drained) * slope metres a year, towards the node it drains
 *     to, solved implicitly so it's stable at any step and never cuts
 *     below where it drains (Braun and Willett 2013). With the sea on, the
 *     sea and lakes are base levels that don't erode.
 *   - hillslopes creep: ground moves downslope at diffusivity * slope
 *     square metres a year, which rounds ridges off and smooths valley
 *     sides.
 * There's no uplift: the land only wears down.
 *
 * As a rough guide to the scales: a channel draining 1 km^2 on a 10% slope
 * cuts erodibility * 100 metres a year; creep smooths features narrower
 * than about sqrt(diffusivity * duration) metres. */
typedef struct mf_landscape_params {
    float spacing;     /* metres between nodes, as mf_drainage_params' */
    float jitter;      /* [0, 0.4], as mf_drainage_params' */
    uint32_t seed;     /* the jitter's */
    float duration;    /* years; >= 0, and 0 skips it */
    float time_step;   /* years; > 0, at most 100000 steps */
    float erodibility; /* per year; >= 0 */
    float diffusivity; /* square metres per year; >= 0 */
} mf_landscape_params;

/* spacing 50 m, jitter 0.3, seed 1, 1 million years in steps of 10000,
 * erodibility 2e-6 per year, diffusivity 0.005 m^2 per year. */
MF_API void mf_default_landscape_params(mf_landscape_params* out_params);

/* Baked planet erosion. The planet's noise is sampled on a cube-sphere (see
 * sdeCubeFace in manifold/shared/sde_terrain.h for the faces), eroded by
 * droplets and slumping that cross face edges, and the change kept as
 * metres added to the height, blended between texels by a cubic B-spline. Every query (eval,
 * raycast, meshing, mf_planet_heights) and the shared GPU code then see the
 * eroded planet. It's static: mf_set_planet_params drops it.
 *
 * Water drains to the sea: ground under sea_level. Before each pass the
 * ground is flooded from the sea (priority-flood), so every closed basin
 * holds a lake up to the lowest point of its rim, where it spills over.
 * Each lake's outlet is then cut down by up to outlet_incision metres,
 * which drains shallow lakes and lowers deep ones. Droplets that reach
 * standing water drop what they carry there; at sea they stop, and in a
 * lake they carry on, clear, from its outlet. With no ground under
 * sea_level, the lowest texel is where the water goes.
 *
 * Rivers cut valleys first in each pass, by stream power: a texel's ground
 * falls at a rate growing with the square root of the area draining through
 * it times its slope, towards the texel it drains to (an implicit solve,
 * stable at any strength; Braun and Willett 2013). It cuts only channels,
 * where at least a tenth of river_area drains, and leaves hillsides to the
 * droplets. Water is its base level: no valley is cut below the sea or
 * lake it runs into.
 *
 * Last, rivers get beds: wherever at least river_area drains (and no sea or
 * lake stands), the ground is lowered by river_depth times (area drained /
 * river_area)^0.4, as rivers deepen downstream, at most 6 river_depths,
 * under water standing at the ground's old height (bank-full). */
typedef struct mf_planet_erosion_params {
    uint32_t resolution;        /* texels along each face edge; 2..4096 */
    uint32_t passes;            /* rounds of droplets then slumping; >= 1 */
    mf_erosion_params droplets; /* droplets counts the whole planet; cell_size is ignored, and
                                   radius is at least two texels */
    mf_thermal_params thermal;  /* iterations count all passes; cell_size is ignored */
    float sea_level;            /* metres above the planet's radius */
    float outlet_incision;      /* metres; >= 0; 0 keeps every lake whole */
    float stream_power;         /* unitless erodibility times time over all passes; >= 0; 0 cuts no valleys */
    float river_area;           /* square metres draining through a texel that make it a river; > 0 */
    float river_depth;          /* metres of water in a river draining river_area; >= 0 */
    /* 1: the sea and lakes, as above. 0: no water stands anywhere. The
     * lowest point of the planet is where all water goes; a closed basin's
     * water runs down to its bottom and on over the lowest point of its
     * rim as a lake's would, but the basin stays dry (no outlets are cut,
     * and droplets carry on through). sea_level is then ignored. */
    uint32_t standing_water;
    /* Erosion at a second, coarser scale, run first (see
     * mf_landscape_params); landscape.duration 0 skips it. */
    mf_landscape_params landscape;
    /* Passes of a 3x3 blur over what droplets and slumping change in each
     * pass: detail a texel across would otherwise draw as pyramids lined up
     * on the texel grid (the offsets are blended bilinearly). Channels cut
     * on purpose (outlets, stream power, river beds) aren't blurred. 0
     * keeps it as baked. */
    uint32_t smoothing; /* 0..16 */
    /* 1: erode the noise without its octaves finer than two texels, which
     * the texels can't hold, and leave them on top of the eroded ground
     * untouched (otherwise erosion cancelling them leaves a pattern a texel
     * across). water_levels and the water mask are then the eroded
     * band-limited ground's, so the finest detail can stand a little over
     * or under them. 0: erode the noise as sampled at each texel. */
    uint32_t band_limit;
} mf_planet_erosion_params;

/* What a texel of the planet's water mask holds. */
typedef enum mf_water_kind {
    MF_WATER_NONE = 0,  /* dry ground */
    MF_WATER_SEA = 1,   /* under sea level, joined to the sea */
    MF_WATER_LAKE = 2,  /* standing water held by the ground, spilling over its rim */
    MF_WATER_RIVER = 3  /* running water over a bed: at least river_area drains through, or it
                           joins a river's diagonal step so the channel is joined edge to edge */
} mf_water_kind;

typedef struct mf_planet_erosion_view {
    uint32_t resolution;   /* 0 when there's none */
    const float* offsets;  /* 6 * resolution^2 metres: face, then row, then column */
    /* Laid out as offsets: the water surface in metres above the planet's
     * radius (the sea level, a lake's level), or the bare ground's height
     * (planet noise plus offset, unclamped) where it's dry, so water stands
     * wherever it's above the ground. Null when there's no erosion or it
     * came without water. */
    const float* water_levels;
    /* Also laid out as offsets, and null unless the erosion came from
     * mf_erode_planet (mf_set_planet_erosion and mf_set_planet_water drop
     * them): the water mask (mf_water_kind per texel), the square metres
     * draining through each texel, and where each one's water goes next
     * (another texel's index, UINT32_MAX at sea). Drains-to links form a
     * tree rooted at the sea, through lakes and over their outlets. */
    const uint8_t* water_kinds;
    const float* drainage;
    const uint32_t* drains_to;
    /* Laid out as offsets: the cubic B-spline coefficients the shared
     * code reads (SDE_PLANET_EROSION_LOAD in sde_terrain.h), so a host
     * uploads these, not offsets. The spline passes through every offset. */
    const float* spline;
} mf_planet_erosion_view;

/* Where the last mf_erode_planet's time went, in milliseconds. */
typedef struct mf_planet_erosion_timing {
    float total_ms;
    float sample_ms;    /* the planet's noise at every texel */
    float landscape_ms; /* the landscape stage, on its network */
    float blend_ms;     /* the landscape's change spread over the texels */
    float flood_ms;     /* routing water over the texels: each pass's flood, outlet cuts and the last */
    float stream_ms;    /* stream power and slumping its channels' banks */
    float droplet_ms;
    float thermal_ms;
    float finish_ms;    /* the water mask, river beds and the rest */
} mf_planet_erosion_timing;

/* resolution 1024 (about 7.7 m texels on the default planet), 4 passes, one
 * droplet per texel, sea level 40 m, outlets cut up to 8 m, stream power
 * 1, rivers from 0.25 km^2 drained and 0.3 m deep there, standing water
 * on, mf_default_landscape_params, one smoothing pass, band-limited, the
 * default droplet and thermal params otherwise. */
MF_API void mf_default_planet_erosion_params(mf_planet_erosion_params* out_params);
/* Replaces any erosion with a new bake. Single-threaded and deterministic;
 * the defaults take about half a minute. */
MF_API mf_result mf_erode_planet(mf_context* ctx, const mf_planet_erosion_params* params);
MF_API void mf_clear_planet_erosion(mf_context* ctx);
/* Installs offsets made elsewhere (a bake on a clone, a cache, a model),
 * laid out as mf_planet_erosion_view's; Manifold copies them. Fails with
 * MF_ERROR_INVALID_ARGUMENT unless resolution is 2..4096 and every offset
 * is finite. */
MF_API mf_result mf_set_planet_erosion(mf_context* ctx, uint32_t resolution, const float* offsets);
/* Installs water levels (laid out as mf_planet_erosion_view's) to go with
 * the erosion already set; null removes them, and mf_set_planet_erosion
 * does too. Fails with MF_ERROR_INVALID_ARGUMENT unless the context has
 * erosion of this resolution and every level is finite. */
MF_API mf_result mf_set_planet_water(mf_context* ctx, uint32_t resolution, const float* water_levels);
/* The offsets and water levels stay valid until the next mf_erode_planet,
 * mf_clear_planet_erosion, mf_set_planet_erosion, mf_set_planet_water or
 * mf_set_planet_params. */
MF_API mf_result mf_get_planet_erosion(const mf_context* ctx, mf_planet_erosion_view* out_view);
/* The last mf_erode_planet's timing; all zeros if none ran on this context
 * (or the one it was cloned from). */
MF_API mf_result mf_get_planet_erosion_timing(const mf_context* ctx, mf_planet_erosion_timing* out_timing);

/* mf_erode_planet's passes on a square tile, for working on erosion with
 * quick turnaround: size x size heights (row-major, metres) cell_size
 * metres apart, eroded in place by the same routing, outlet cuts, stream
 * power, droplets, slumping, smoothing and river beds. The tile's outer
 * ring is held fixed and is where water leaves it, as at a map's edge
 * (with standing water, the sea too). params.resolution and
 * params.landscape are ignored; droplets.droplets counts the whole tile.
 * The out arrays (size^2 each) and out_timing may be null:
 * out_water_levels and out_water_kinds as mf_planet_erosion_view's,
 * out_drainage square metres through each cell. Fails with
 * MF_ERROR_INVALID_ARGUMENT for a tile under 3x3, non-finite heights or
 * parameters out of range. */
MF_API mf_result mf_erode_tile(const mf_planet_erosion_params* params, uint32_t size, float cell_size,
                               float* heights, float* out_water_levels, uint8_t* out_water_kinds,
                               float* out_drainage, mf_planet_erosion_timing* out_timing);

/* The planet's coarse drainage network: where water stands and where it
 * flows at the scale of hundreds of metres to kilometres. It doesn't change
 * the planet; mf_erode_planet erodes on one like it (mf_landscape_params)
 * before the cube-sphere's finer passes.
 *
 * Nodes cover the sphere about spacing metres apart: a geodesic sphere (an
 * icosahedron with each face cut into triangles), every node then moved at
 * random by up to jitter times the spacing, so water isn't held to straight
 * rows. Each node's ground is the planet's noise with only the octaves at
 * least two spacings across (finer ones at their average), any erosion
 * ignored.
 *
 * Water drains to outlets, routed as mf_erode_planet routes its texels.
 * With standing water, the outlets are the sea (every node under
 * sea_level) and closed basins hold lakes up to the lowest point of their
 * rims. Without, the outlet is the lowest node, and a closed basin's water
 * runs down to its bottom and on over its rim's lowest point, but stays
 * dry. Either way each node drains to one other, down its steepest slope
 * where it's dry, in a tree rooted at the outlets. */
typedef struct mf_drainage_params {
    float spacing;           /* metres between neighbouring nodes, about; > 0, and fewer than about
                                4 million nodes on the planet */
    float jitter;            /* [0, 0.4]: how far each node moves at random, in spacings */
    uint32_t seed;           /* the jitter's */
    float sea_level;         /* metres above the planet's radius; ignored without standing water */
    uint32_t standing_water; /* 1: a sea and lakes; 0: none */
} mf_drainage_params;

typedef struct mf_drainage mf_drainage;

/* Read-only view of a drainage network, valid until mf_drainage_destroy. */
typedef struct mf_drainage_view {
    uint32_t node_count;
    float spacing;              /* mean metres between neighbours, after jitter */
    const float* directions;    /* 3 per node: unit vectors from the planet's centre */
    const float* heights;       /* ground, metres above the planet's radius */
    const float* water_levels;  /* water surface; the ground where dry (water stands where it's above) */
    const uint32_t* drains_to;  /* the node each one's water goes to next; UINT32_MAX at an outlet */
    const float* drainage;      /* square metres draining through each node, its own included */
    const float* areas;         /* square metres each node stands for; they sum to the sphere's */
    uint32_t triangle_count;
    const uint32_t* triangles;  /* 3 nodes each, anticlockwise seen from outside */
    const float* initial_heights; /* the ground before any erosion; heights itself for mf_planet_drainage */
} mf_drainage_view;

/* spacing 50 m, jitter 0.3, seed 1, sea level 40 m (as erosion's),
 * standing water on. */
MF_API void mf_default_drainage_params(mf_drainage_params* out_params);
/* Fails with MF_ERROR_INVALID_ARGUMENT for parameters out of range. The
 * defaults take well under a second on the default planet. */
MF_API mf_result mf_planet_drainage(const mf_context* ctx, const mf_drainage_params* params,
                                    mf_drainage** out_drainage);
MF_API mf_result mf_drainage_get(const mf_drainage* drainage, mf_drainage_view* out_view);
MF_API void mf_drainage_destroy(mf_drainage* drainage);
/* The network mf_erode_planet's landscape stage eroded, after its last
 * step: heights eroded, initial_heights before. node_count is 0 (and the
 * rest null) when the erosion had no landscape stage or there's none. It
 * stays valid as mf_get_planet_erosion's does. */
MF_API mf_result mf_get_planet_landscape(const mf_context* ctx, mf_drainage_view* out_view);

#ifdef __cplusplus
}
#endif

#endif /* MANIFOLD_H */
