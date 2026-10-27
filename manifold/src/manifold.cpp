// C ABI implementation. C++ stays on this side of the boundary, and so do
// exceptions: every entry point reports failure through mf_result instead.
#include "manifold.h"

#include "sde/sde_cpu.h"

#include <new>
#include <vector>

struct mf_context {
    manifold::sde::SdePlanet planet;
    std::vector<mf_carve> carves;
};

namespace {

using manifold::sde::float3;

manifold::sde::SdePlanet toSde(const mf_planet_params& p)
{
    return {float3(p.center[0], p.center[1], p.center[2]), p.radius, p.amplitude, p.frequency, p.octaves,
            p.seed};
}

mf_planet_params fromSde(const manifold::sde::SdePlanet& s)
{
    return {{s.center.x, s.center.y, s.center.z}, s.radius, s.amplitude, s.frequency, s.octaves, s.seed};
}

// mf_carve_data() promises GPU-uploadable data, so the two layouts must agree.
static_assert(sizeof(mf_carve) == sizeof(manifold::sde::SdeCarve));
static_assert(sizeof(mf_carve) == 16);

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
    return c.radius > 0.0f && c.center[0] == c.center[0] && c.center[1] == c.center[1]
        && c.center[2] == c.center[2];
}

float evalSde(const mf_context& ctx, float3 p)
{
    using namespace manifold::sde;
    float d = sdePlanet(ctx.planet, p);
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
