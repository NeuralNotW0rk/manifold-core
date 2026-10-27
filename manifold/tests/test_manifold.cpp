// Exercises Manifold purely through the C ABI, the same way every host does.
#include "manifold.h"

#include <cmath>
#include <cstdio>

extern "C" uint32_t mf_c_abi_check(void);

namespace {

int failures = 0;

#define EXPECT(cond)                                                          \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
            ++failures;                                                       \
        }                                                                     \
    } while (0)

void testSurface(const mf_context* ctx)
{
    const float h = mf_terrain_height(ctx, 10.0f, -25.0f);
    EXPECT(mf_sde_eval(ctx, 10.0f, h + 5.0f, -25.0f) > 0.0f);
    EXPECT(mf_sde_eval(ctx, 10.0f, h - 5.0f, -25.0f) < 0.0f);
    EXPECT(std::fabs(mf_sde_eval(ctx, 10.0f, h, -25.0f)) < 1e-3f);
}

void testDeterminism(const mf_context* ctx)
{
    mf_context* twin = nullptr;
    EXPECT(mf_create(nullptr, &twin) == MF_OK);
    EXPECT(mf_terrain_height(twin, 123.4f, 567.8f) == mf_terrain_height(ctx, 123.4f, 567.8f));
    EXPECT(mf_terrain_height(twin, -9000.0f, 42.0f) == mf_terrain_height(ctx, -9000.0f, 42.0f));
    mf_destroy(twin);
}

void testBatchMatchesSingle(const mf_context* ctx)
{
    const float positions[] = {0.0f, 0.0f, 0.0f, 50.0f, 100.0f, -50.0f, -300.0f, -20.0f, 800.0f};
    float distances[3] = {};
    EXPECT(mf_sde_eval_batch(ctx, positions, 3, distances) == MF_OK);
    for (int i = 0; i < 3; ++i) {
        const float* p = positions + 3 * i;
        EXPECT(distances[i] == mf_sde_eval(ctx, p[0], p[1], p[2]));
    }
    EXPECT(mf_sde_eval_batch(ctx, nullptr, 3, distances) == MF_ERROR_INVALID_ARGUMENT);
}

void testCarves(mf_context* ctx)
{
    const float h = mf_terrain_height(ctx, 10.0f, -25.0f);
    const float farBefore = mf_sde_eval(ctx, 500.0f, h, 500.0f);
    const mf_carve carve = {{10.0f, h - 5.0f, -25.0f}, 8.0f};
    EXPECT(mf_carve_add(ctx, &carve) == MF_OK);
    EXPECT(mf_carve_count(ctx) == 1);
    EXPECT(mf_carve_data(ctx)[0].radius == 8.0f);
    // At the centre of a buried carve the hole wins outright: distance == radius.
    EXPECT(mf_sde_eval(ctx, 10.0f, h - 5.0f, -25.0f) == 8.0f);
    // Carves are local; far from one the terrain is untouched.
    EXPECT(mf_sde_eval(ctx, 500.0f, h, 500.0f) == farBefore);

    const mf_carve bad = {{0.0f, 0.0f, 0.0f}, -1.0f};
    EXPECT(mf_carve_add(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);

    mf_carve_clear(ctx);
    EXPECT(mf_carve_count(ctx) == 0);
    EXPECT(mf_sde_eval(ctx, 10.0f, h - 5.0f, -25.0f) < 0.0f);
}

void testParams(mf_context* ctx)
{
    mf_terrain_params p;
    EXPECT(mf_get_terrain_params(ctx, &p) == MF_OK);
    const float before = mf_terrain_height(ctx, 77.0f, 77.0f);

    p.seed += 1;
    EXPECT(mf_set_terrain_params(ctx, &p) == MF_OK);
    EXPECT(mf_terrain_height(ctx, 77.0f, 77.0f) != before);

    p.octaves = 0;
    EXPECT(mf_set_terrain_params(ctx, &p) == MF_ERROR_INVALID_ARGUMENT);
    p.octaves = 4;
    p.frequency = NAN;
    EXPECT(mf_set_terrain_params(ctx, &p) == MF_ERROR_INVALID_ARGUMENT);
}

} // namespace

int main()
{
    EXPECT(mf_api_version() == MF_API_VERSION);
    EXPECT(mf_c_abi_check() == MF_API_VERSION);

    mf_context* ctx = nullptr;
    EXPECT(mf_create(nullptr, &ctx) == MF_OK);
    EXPECT(mf_create(nullptr, nullptr) == MF_ERROR_INVALID_ARGUMENT);
    if (!ctx)
        return 1;

    testSurface(ctx);
    testDeterminism(ctx);
    testBatchMatchesSingle(ctx);
    testCarves(ctx);
    testParams(ctx);
    mf_destroy(ctx);

    if (failures == 0)
        std::printf("manifold: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
