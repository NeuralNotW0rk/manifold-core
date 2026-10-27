// C ABI implementation. C++ stays on this side of the boundary, and so do
// exceptions: every entry point reports failure through mf_result instead.
#include "manifold.h"

#include "sde/sde_cpu.h"

#include <new>
#include <vector>

struct mf_context {
    manifold::sde::SdeTerrain terrain;
    std::vector<mf_carve> carves;
};

namespace {

manifold::sde::SdeTerrain toSde(const mf_terrain_params& p)
{
    return {p.seed, p.base_height, p.amplitude, p.frequency, p.octaves};
}

mf_terrain_params fromSde(const manifold::sde::SdeTerrain& t)
{
    return {t.seed, t.baseHeight, t.amplitude, t.frequency, t.octaves};
}

// mf_carve_data() promises GPU-uploadable data, so the two layouts must agree.
static_assert(sizeof(mf_carve) == sizeof(manifold::sde::SdeCarve));
static_assert(sizeof(mf_carve) == 16);

// Comparisons are written so NaNs fail.
bool isValid(const mf_terrain_params& p)
{
    return p.frequency > 0.0f && p.amplitude >= 0.0f && p.base_height == p.base_height
        && p.octaves >= 1 && p.octaves <= 16;
}

bool isValid(const mf_carve& c)
{
    return c.radius > 0.0f && c.center[0] == c.center[0] && c.center[1] == c.center[1]
        && c.center[2] == c.center[2];
}

float evalSde(const mf_context& ctx, float x, float y, float z)
{
    using namespace manifold::sde;
    const float3 p(x, y, z);
    float d = sdeTerrain(ctx.terrain, p);
    for (const mf_carve& c : ctx.carves)
        d = sdeApplyCarve(d, p, {float3(c.center[0], c.center[1], c.center[2]), c.radius});
    return d;
}

} // namespace

extern "C" {

uint32_t mf_api_version(void)
{
    return MF_API_VERSION;
}

void mf_default_terrain_params(mf_terrain_params* out_params)
{
    if (out_params)
        *out_params = {1337u, 0.0f, 90.0f, 0.004f, 6u};
}

mf_result mf_create(const mf_terrain_params* params, mf_context** out_ctx)
{
    if (!out_ctx)
        return MF_ERROR_INVALID_ARGUMENT;
    *out_ctx = nullptr;

    mf_terrain_params p;
    if (params)
        p = *params;
    else
        mf_default_terrain_params(&p);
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

mf_result mf_get_terrain_params(const mf_context* ctx, mf_terrain_params* out_params)
{
    if (!ctx || !out_params)
        return MF_ERROR_INVALID_ARGUMENT;
    *out_params = fromSde(ctx->terrain);
    return MF_OK;
}

mf_result mf_set_terrain_params(mf_context* ctx, const mf_terrain_params* params)
{
    if (!ctx || !params || !isValid(*params))
        return MF_ERROR_INVALID_ARGUMENT;
    ctx->terrain = toSde(*params);
    return MF_OK;
}

float mf_terrain_height(const mf_context* ctx, float x, float z)
{
    return manifold::sde::sdeTerrainHeight(ctx->terrain, x, z);
}

float mf_sde_eval(const mf_context* ctx, float x, float y, float z)
{
    return evalSde(*ctx, x, y, z);
}

mf_result mf_sde_eval_batch(const mf_context* ctx, const float* positions_xyz, uint32_t count,
                            float* out_distances)
{
    if (!ctx || (count > 0 && (!positions_xyz || !out_distances)))
        return MF_ERROR_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < count; ++i) {
        const float* p = positions_xyz + 3 * static_cast<size_t>(i);
        out_distances[i] = evalSde(*ctx, p[0], p[1], p[2]);
    }
    return MF_OK;
}

mf_result mf_carve_add(mf_context* ctx, const mf_carve* carve)
{
    if (!ctx || !carve || !isValid(*carve))
        return MF_ERROR_INVALID_ARGUMENT;
    try {
        ctx->carves.push_back(*carve);
    } catch (const std::bad_alloc&) {
        return MF_ERROR_OUT_OF_MEMORY;
    }
    return MF_OK;
}

void mf_carve_clear(mf_context* ctx)
{
    if (ctx)
        ctx->carves.clear();
}

uint32_t mf_carve_count(const mf_context* ctx)
{
    return ctx ? static_cast<uint32_t>(ctx->carves.size()) : 0u;
}

const mf_carve* mf_carve_data(const mf_context* ctx)
{
    return ctx ? ctx->carves.data() : nullptr;
}

} // extern "C"
