// C ABI implementation. C++ stays on this side of the boundary, and so do
// exceptions: every entry point reports failure through mf_result instead.
#include "manifold.h"

#include "sde/sde_cpu.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <new>
#include <utility>
#include <vector>

namespace {

using manifold::sde::float3;
using manifold::sde::SdeCarve;
using manifold::sde::SdeCarveCell;

// Storage behind mf_carve_grid and SdeCarveGrid; see sde_terrain.h for the scheme.
struct CarveGrid {
    std::vector<SdeCarveCell> cells{SdeCarveCell{0, 0}};
    std::vector<SdeCarve> carves;
    uint32_t globalCount = 0;

    manifold::sde::SdeCarveGrid view() const
    {
        // The shared code takes non-const pointers because Slang has no const
        // pointers; it only reads through them.
        return {const_cast<SdeCarveCell*>(cells.data()), const_cast<SdeCarve*>(carves.data()),
                static_cast<uint32_t>(cells.size() - 1), globalCount,
                static_cast<uint32_t>(carves.size()) - globalCount};
    }
};

} // namespace

struct mf_context {
    manifold::sde::SdePlanet planet;
    std::vector<mf_carve> carves;
    CarveGrid grid;
};

namespace {

manifold::sde::SdePlanet toSde(const mf_planet_params& p)
{
    return {float3(p.center[0], p.center[1], p.center[2]), p.radius, p.amplitude, p.frequency, p.octaves,
            p.seed};
}

mf_planet_params fromSde(const manifold::sde::SdePlanet& s)
{
    return {{s.center.x, s.center.y, s.center.z}, s.radius, s.amplitude, s.frequency, s.octaves, s.seed};
}

// The carve grid is uploaded to the GPU as-is, so the C and shared layouts must agree.
static_assert(sizeof(mf_carve) == sizeof(SdeCarve));
static_assert(sizeof(mf_carve) == 16);
static_assert(sizeof(mf_carve_cell) == sizeof(SdeCarveCell));
static_assert(sizeof(mf_carve_cell) == 8);

// Carves spanning more cells than this go in the global list instead of
// being copied into every cell.
constexpr uint32_t kMaxCellsPerCarve = 512;
// Beyond these the cell range isn't even computed (it could overflow int).
constexpr float kMaxListedReach = 1000.0f;
constexpr float kMaxListedCoord = 1.0e7f;

SdeCarve toSde(const mf_carve& c)
{
    return {float3(c.center[0], c.center[1], c.center[2]), c.radius};
}

CarveGrid buildCarveGrid(const std::vector<mf_carve>& carves)
{
    using namespace manifold::sde;
    struct Range {
        int lo[3], hi[3];
    };
    std::vector<Range> ranges(carves.size());
    std::vector<uint32_t> global;
    size_t listed = 0;
    for (size_t i = 0; i < carves.size(); ++i) {
        const mf_carve& c = carves[i];
        const float reach = c.radius + kSdeCarveMargin;
        Range& r = ranges[i];
        uint64_t cellCount = UINT64_MAX;
        const bool nearOrigin = std::fabs(c.center[0]) < kMaxListedCoord && std::fabs(c.center[1]) < kMaxListedCoord
                             && std::fabs(c.center[2]) < kMaxListedCoord;
        if (reach < kMaxListedReach && nearOrigin) {
            cellCount = 1;
            for (int a = 0; a < 3; ++a) {
                r.lo[a] = sdeCarveCellCoord(c.center[a] - reach);
                r.hi[a] = sdeCarveCellCoord(c.center[a] + reach);
                cellCount *= static_cast<uint64_t>(r.hi[a] - r.lo[a] + 1);
            }
        }
        if (cellCount > kMaxCellsPerCarve)
            global.push_back(static_cast<uint32_t>(i));
        else
            listed += cellCount;
    }

    // About two slots per listed cell keeps collisions rare.
    const uint32_t slotCount = std::bit_ceil(static_cast<uint32_t>(std::max<size_t>(1, listed * 2)));
    const uint32_t mask = slotCount - 1;

    // (slot, carve) pairs, sorted and deduplicated so a carve whose cells
    // collide is listed once per slot.
    std::vector<std::pair<uint32_t, uint32_t>> entries;
    entries.reserve(listed);
    std::vector<bool> isGlobal(carves.size(), false);
    for (uint32_t i : global)
        isGlobal[i] = true;
    for (size_t i = 0; i < carves.size(); ++i) {
        if (isGlobal[i])
            continue;
        const Range& r = ranges[i];
        for (int x = r.lo[0]; x <= r.hi[0]; ++x)
            for (int y = r.lo[1]; y <= r.hi[1]; ++y)
                for (int z = r.lo[2]; z <= r.hi[2]; ++z)
                    entries.emplace_back(sdeCarveSlot(x, y, z, mask), static_cast<uint32_t>(i));
    }
    std::sort(entries.begin(), entries.end());
    entries.erase(std::unique(entries.begin(), entries.end()), entries.end());

    CarveGrid grid;
    grid.cells.assign(slotCount, SdeCarveCell{0, 0});
    grid.carves.reserve(global.size() + entries.size());
    for (uint32_t i : global)
        grid.carves.push_back(toSde(carves[i]));
    grid.globalCount = static_cast<uint32_t>(global.size());
    for (const auto& [slot, carve] : entries) {
        SdeCarveCell& cell = grid.cells[slot];
        if (cell.count == 0)
            cell.offset = static_cast<uint32_t>(grid.carves.size());
        ++cell.count;
        grid.carves.push_back(toSde(carves[carve]));
    }
    return grid;
}

// Comparisons are written so NaNs fail.
bool isFinite(float v)
{
    return v - v == 0.0f;
}

bool isValid(const mf_planet_params& p)
{
    return isFinite(p.center[0]) && isFinite(p.center[1]) && isFinite(p.center[2]) && p.radius > 0.0f
        && isFinite(p.radius) && p.amplitude >= 0.0f && isFinite(p.amplitude) && p.frequency > 0.0f
        && isFinite(p.frequency) && p.octaves >= 1 && p.octaves <= 16;
}

bool isValid(const mf_carve& c)
{
    return c.radius > 0.0f && isFinite(c.radius) && isFinite(c.center[0]) && isFinite(c.center[1])
        && isFinite(c.center[2]);
}

float evalSde(const mf_context& ctx, float3 p)
{
    using namespace manifold::sde;
    return sdeApplyCarveGrid(sdePlanet(ctx.planet, p), p, ctx.grid.view());
}

// With c the box centre and h its half-diagonal, every carve whose sphere
// comes within h of c is applied at c; the rest can't touch the box. Then
// d > h means the box is air and d < -h means it's solid. (Point evaluation
// can't be used directly: in rock the grid caps depth, so big boxes would
// never come out solid once any carve exists.)
mf_box_class classifyBox(const mf_context& ctx, float3 lo, float3 hi)
{
    using namespace manifold::sde;
    const float3 c = (lo + hi) * 0.5f;
    const float h = length((hi - lo) * 0.5f);
    float d = sdePlanet(ctx.planet, c);

    // Carves within h of c all overlap some cell of the cube [c - h, c + h],
    // so they're in those cells' lists or the global list. Walking the cells
    // only pays off when there are fewer of them than carves.
    const CarveGrid& grid = ctx.grid;
    const uint32_t listed = static_cast<uint32_t>(grid.carves.size()) - grid.globalCount;
    bool walkCells = listed > 0 && h < kMaxListedReach && std::fabs(c.x) < kMaxListedCoord
                  && std::fabs(c.y) < kMaxListedCoord && std::fabs(c.z) < kMaxListedCoord;
    int lo3[3] = {}, hi3[3] = {};
    if (walkCells) {
        const float cc[3] = {c.x, c.y, c.z};
        uint64_t cellCount = 1;
        for (int a = 0; a < 3; ++a) {
            lo3[a] = sdeCarveCellCoord(cc[a] - h);
            hi3[a] = sdeCarveCellCoord(cc[a] + h);
            cellCount *= static_cast<uint64_t>(hi3[a] - lo3[a] + 1);
        }
        walkCells = cellCount <= ctx.carves.size();
    }
    if (walkCells) {
        for (uint32_t i = 0; i < grid.globalCount; ++i)
            d = sdeApplyCarve(d, c, grid.carves[i]);
        const uint32_t mask = static_cast<uint32_t>(grid.cells.size() - 1);
        for (int x = lo3[0]; x <= hi3[0]; ++x)
            for (int y = lo3[1]; y <= hi3[1]; ++y)
                for (int z = lo3[2]; z <= hi3[2]; ++z) {
                    const SdeCarveCell cell = grid.cells[sdeCarveSlot(x, y, z, mask)];
                    for (uint32_t j = 0; j < cell.count; ++j)
                        d = sdeApplyCarve(d, c, grid.carves[cell.offset + j]);
                }
    } else {
        for (const mf_carve& carve : ctx.carves)
            d = sdeApplyCarve(d, c, toSde(carve));
    }

    if (d > h)
        return MF_BOX_EMPTY;
    if (d < -h)
        return MF_BOX_SOLID;
    return MF_BOX_SURFACE;
}

} // namespace

extern "C" {

uint32_t mf_api_version(void)
{
    return MF_API_VERSION;
}

void mf_default_planet_params(mf_planet_params* out_params)
{
    if (out_params)
        *out_params = {{0.0f, 0.0f, 0.0f}, 2500.0f, 90.0f, 0.004f, 6u, 1337u};
}

mf_result mf_create(const mf_planet_params* params, mf_context** out_ctx)
{
    if (!out_ctx)
        return MF_ERROR_INVALID_ARGUMENT;
    *out_ctx = nullptr;

    mf_planet_params p;
    if (params)
        p = *params;
    else
        mf_default_planet_params(&p);
    if (!isValid(p))
        return MF_ERROR_INVALID_ARGUMENT;

    mf_context* ctx = new (std::nothrow) mf_context{toSde(p), {}};
    if (!ctx)
        return MF_ERROR_OUT_OF_MEMORY;
    *out_ctx = ctx;
    return MF_OK;
}

void mf_destroy(mf_context* ctx)
{
    delete ctx;
}

mf_result mf_get_planet_params(const mf_context* ctx, mf_planet_params* out_params)
{
    if (!ctx || !out_params)
        return MF_ERROR_INVALID_ARGUMENT;
    *out_params = fromSde(ctx->planet);
    return MF_OK;
}

mf_result mf_set_planet_params(mf_context* ctx, const mf_planet_params* params)
{
    if (!ctx || !params || !isValid(*params))
        return MF_ERROR_INVALID_ARGUMENT;
    ctx->planet = toSde(*params);
    return MF_OK;
}

float mf_sde_eval(const mf_context* ctx, float x, float y, float z)
{
    return evalSde(*ctx, float3(x, y, z));
}

mf_result mf_sde_eval_batch(const mf_context* ctx, const float* positions_xyz, uint32_t count,
                            float* out_distances)
{
    if (!ctx || (count > 0 && (!positions_xyz || !out_distances)))
        return MF_ERROR_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < count; ++i) {
        const float* p = positions_xyz + 3 * static_cast<size_t>(i);
        out_distances[i] = evalSde(*ctx, float3(p[0], p[1], p[2]));
    }
    return MF_OK;
}

mf_box_class mf_classify_box(const mf_context* ctx, const float box_min[3], const float box_max[3])
{
    if (!ctx || !box_min || !box_max)
        return MF_BOX_SURFACE;
    const float3 lo(box_min[0], box_min[1], box_min[2]);
    const float3 hi(box_max[0], box_max[1], box_max[2]);
    // Written so NaNs fail.
    if (!(lo.x <= hi.x && lo.y <= hi.y && lo.z <= hi.z) || !isFinite(lo.x + lo.y + lo.z + hi.x + hi.y + hi.z))
        return MF_BOX_SURFACE;
    return classifyBox(*ctx, lo, hi);
}

mf_result mf_surface_cells(const mf_context* ctx, const mf_surface_cell_params* params, mf_surface_cell* out_cells,
                           uint32_t capacity, uint32_t* out_count)
{
    if (!ctx || !params || !out_count || (capacity > 0 && !out_cells))
        return MF_ERROR_INVALID_ARGUMENT;
    const mf_surface_cell_params& p = *params;
    if (!isFinite(p.center[0] + p.center[1] + p.center[2] + p.viewer[0] + p.viewer[1] + p.viewer[2])
        || !(p.half_size > 0.0f) || !isFinite(p.half_size) || !(p.min_half_size > 0.0f) || !(p.detail >= 0.0f)
        || !isFinite(p.detail))
        return MF_ERROR_INVALID_ARGUMENT;

    // Depth-first with a fixed stack: each level leaves at most 7 siblings
    // waiting, so no allocation is needed.
    constexpr int kMaxDepth = 24;
    struct Node {
        float3 center;
        float half;
        int depth;
    };
    Node stack[7 * kMaxDepth + 1];
    int top = 0;
    stack[top++] = {float3(p.center[0], p.center[1], p.center[2]), p.half_size, 0};
    const float3 viewer(p.viewer[0], p.viewer[1], p.viewer[2]);

    uint64_t count = 0;
    while (top > 0) {
        const Node n = stack[--top];
        const float3 extent(n.half, n.half, n.half);
        if (classifyBox(*ctx, n.center - extent, n.center + extent) != MF_BOX_SURFACE)
            continue;

        // Distance from the viewer to the nearest point of the cube.
        const float3 rel = viewer - n.center;
        const float3 outside(std::max(std::fabs(rel.x) - n.half, 0.0f), std::max(std::fabs(rel.y) - n.half, 0.0f),
                             std::max(std::fabs(rel.z) - n.half, 0.0f));
        const float distance = manifold::sde::length(outside);

        const float childHalf = n.half * 0.5f;
        if (n.depth < kMaxDepth && childHalf >= p.min_half_size && n.half > p.detail * distance) {
            for (int i = 0; i < 8; ++i) {
                const float3 offset(i & 1 ? childHalf : -childHalf, i & 2 ? childHalf : -childHalf,
                                    i & 4 ? childHalf : -childHalf);
                stack[top++] = {n.center + offset, childHalf, n.depth + 1};
            }
        } else {
            if (count < capacity)
                out_cells[count] = {{n.center.x, n.center.y, n.center.z}, n.half};
            ++count;
        }
    }
    *out_count = static_cast<uint32_t>(std::min<uint64_t>(count, UINT32_MAX));
    return count > capacity ? MF_ERROR_CAPACITY : MF_OK;
}

uint32_t mf_raycast(const mf_context* ctx, const float origin[3], const float dir[3], float max_distance,
                    float* out_distance)
{
    using namespace manifold::sde;
    if (!ctx || !origin || !dir || !out_distance || !(max_distance >= 0.0f))
        return 0;
    const float3 o(origin[0], origin[1], origin[2]);
    float3 d(dir[0], dir[1], dir[2]);
    const float len = length(d);
    if (!(len > 0.0f) || !isFinite(len))
        return 0;
    d = d * (1.0f / len);

    float t = 0.0f;
    for (int i = 0; i < 1024 && t <= max_distance; ++i) {
        const float dist = evalSde(*ctx, o + d * t);
        if (dist < sdeHitThreshold(t)) {
            *out_distance = t;
            return 1;
        }
        t += dist;
    }
    return 0;
}

mf_result mf_carve_add(mf_context* ctx, const mf_carve* carve)
{
    if (!ctx || !carve || !isValid(*carve))
        return MF_ERROR_INVALID_ARGUMENT;
    try {
        ctx->carves.push_back(*carve);
        try {
            ctx->grid = buildCarveGrid(ctx->carves);
        } catch (const std::bad_alloc&) {
            ctx->carves.pop_back(); // keep carves and grid in step
            throw;
        }
    } catch (const std::bad_alloc&) {
        return MF_ERROR_OUT_OF_MEMORY;
    }
    return MF_OK;
}

void mf_carve_clear(mf_context* ctx)
{
    if (ctx) {
        ctx->carves.clear();
        ctx->grid = CarveGrid{};
    }
}

uint32_t mf_carve_count(const mf_context* ctx)
{
    return ctx ? static_cast<uint32_t>(ctx->carves.size()) : 0u;
}

const mf_carve* mf_carve_data(const mf_context* ctx)
{
    return ctx ? ctx->carves.data() : nullptr;
}

mf_result mf_get_carve_grid(const mf_context* ctx, mf_carve_grid* out_grid)
{
    if (!ctx || !out_grid)
        return MF_ERROR_INVALID_ARGUMENT;
    const CarveGrid& g = ctx->grid;
    *out_grid = {reinterpret_cast<const mf_carve_cell*>(g.cells.data()),
                 reinterpret_cast<const mf_carve*>(g.carves.data()), static_cast<uint32_t>(g.cells.size()),
                 static_cast<uint32_t>(g.carves.size()), g.globalCount};
    return MF_OK;
}

} // extern "C"
