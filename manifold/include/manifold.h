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

#define MF_API_VERSION 3u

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

MF_API uint32_t mf_api_version(void);
MF_API void mf_default_planet_params(mf_planet_params* out_params);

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
 * skipped without evaluating the SDE. The mesh is closed where the surface is
 * enclosed by the region, and open where the surface leaves it. At most 2^24
 * cells per call. */
MF_API mf_result mf_mesh_region(const mf_context* ctx, const mf_mesh_params* params, mf_mesh** out_mesh);
MF_API mf_result mf_mesh_get(const mf_mesh* mesh, mf_mesh_data* out_data);
MF_API void mf_mesh_destroy(mf_mesh* mesh);

/* Marches from origin along dir (normalised by the callee) for up to
 * max_distance metres, using the same hit test as the GPU raymarcher.
 * Returns 1 and writes the distance travelled to *out_distance on a hit;
 * returns 0 and leaves *out_distance alone on a miss or invalid argument.
 * Starting inside solid ground counts as a hit at distance 0. */
MF_API uint32_t mf_raycast(const mf_context* ctx, const float origin[3], const float dir[3],
                           float max_distance, float* out_distance);

/* Batch form for physics meshing: positions_xyz holds count packed xyz triples. */
MF_API mf_result mf_sde_eval_batch(const mf_context* ctx, const float* positions_xyz,
                                   uint32_t count, float* out_distances);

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

#ifdef __cplusplus
}
#endif

#endif /* MANIFOLD_H */
