// Exercises Manifold purely through the C ABI, the same way every host does.
#include "manifold.h"

#include <algorithm>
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

struct Vec3 {
    float x, y, z;
};

Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
Vec3 normalize(Vec3 v) { return v * (1.0f / std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z)); }

float sde(const mf_context* ctx, Vec3 p) { return mf_sde_eval(ctx, p.x, p.y, p.z); }

// Deterministic so failures reproduce.
struct Rng {
    uint32_t state = 12345u;
    float next() // [0, 1)
    {
        state = state * 1664525u + 1013904223u;
        return static_cast<float>(state >> 8) / 16777216.0f;
    }
    float signedNext() { return next() * 2.0f - 1.0f; }
    Vec3 direction()
    {
        for (;;) {
            const Vec3 v{signedNext(), signedNext(), signedNext()};
            const float len2 = v.x * v.x + v.y * v.y + v.z * v.z;
            if (len2 > 0.01f && len2 <= 1.0f)
                return v * (1.0f / std::sqrt(len2));
        }
    }
};

// Surface point straight above the planet centre in direction up, found by
// casting down from beyond the highest peaks.
bool surfacePoint(const mf_context* ctx, Vec3 up, Vec3& out)
{
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    const Vec3 center{planet.center[0], planet.center[1], planet.center[2]};
    const Vec3 origin = center + up * (planet.radius + planet.amplitude + 100.0f);
    const Vec3 down = up * -1.0f;
    float t = 0.0f;
    if (!mf_raycast(ctx, &origin.x, &down.x, 1000.0f, &t))
        return false;
    out = origin + down * t;
    return true;
}

void testSurface(const mf_context* ctx)
{
    Rng rng;
    for (int i = 0; i < 8; ++i) {
        const Vec3 up = rng.direction();
        Vec3 p;
        EXPECT(surfacePoint(ctx, up, p));
        EXPECT(std::fabs(sde(ctx, p)) < 0.1f);
        EXPECT(sde(ctx, p + up * 5.0f) > 0.0f);
        EXPECT(sde(ctx, p + up * -5.0f) < 0.0f);
    }
}

// The SDE promises the surface is never nearer than |sde(p)|: raymarching and
// any culling built on the SDE depend on it. Probe random points in and around
// the terrain shell and check nothing inside that ball has the opposite sign.
void testConservative(const mf_context* ctx)
{
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    const Vec3 center{planet.center[0], planet.center[1], planet.center[2]};

    Rng rng;
    int violations = 0;
    for (int i = 0; i < 2000; ++i) {
        const float r = planet.radius - 100.0f + rng.next() * (planet.amplitude + 300.0f);
        const Vec3 p = center + rng.direction() * r;
        const float d = sde(ctx, p);
        for (int j = 0; j < 16; ++j) {
            const Vec3 q = p + rng.direction() * (std::fabs(d) * 0.999f * rng.next());
            const float dq = sde(ctx, q);
            if ((d > 0.0f && dq < 0.0f) || (d < 0.0f && dq > 0.0f))
                ++violations;
        }
    }
    if (violations)
        std::printf("conservative-bound violations: %d\n", violations);
    EXPECT(violations == 0);
}

void testDeterminism(const mf_context* ctx)
{
    mf_context* twin = nullptr;
    EXPECT(mf_create(nullptr, &twin) == MF_OK);
    EXPECT(mf_sde_eval(twin, 123.4f, 2560.0f, 567.8f) == mf_sde_eval(ctx, 123.4f, 2560.0f, 567.8f));
    EXPECT(mf_sde_eval(twin, -2000.0f, 42.0f, 1600.0f) == mf_sde_eval(ctx, -2000.0f, 42.0f, 1600.0f));
    mf_destroy(twin);
}

void testBatchMatchesSingle(const mf_context* ctx)
{
    const float positions[] = {0.0f, 2550.0f, 0.0f, 50.0f, 100.0f, -2600.0f, -3000.0f, -20.0f, 800.0f};
    float distances[3] = {};
    EXPECT(mf_sde_eval_batch(ctx, positions, 3, distances) == MF_OK);
    for (int i = 0; i < 3; ++i) {
        const float* p = positions + 3 * i;
        EXPECT(distances[i] == mf_sde_eval(ctx, p[0], p[1], p[2]));
    }
    EXPECT(mf_sde_eval_batch(ctx, nullptr, 3, distances) == MF_ERROR_INVALID_ARGUMENT);
}

void testRaycast(const mf_context* ctx)
{
    const float outside[3] = {0.0f, 4000.0f, 0.0f};
    const float away[3] = {0.0f, 1.0f, 0.0f};
    const float toward[3] = {0.0f, -2.0f, 0.0f}; // not unit length on purpose
    const float zero[3] = {0.0f, 0.0f, 0.0f};
    float t = -1.0f;
    EXPECT(mf_raycast(ctx, outside, away, 10000.0f, &t) == 0);
    EXPECT(t == -1.0f);
    EXPECT(mf_raycast(ctx, outside, toward, 100.0f, &t) == 0); // surface is beyond max_distance
    EXPECT(mf_raycast(ctx, outside, toward, 10000.0f, &t) == 1);
    EXPECT(t > 4000.0f - 2500.0f - 90.0f - 1.0f && t < 4000.0f - 2500.0f + 1.0f);
    EXPECT(mf_raycast(ctx, outside, zero, 10000.0f, &t) == 0);

    const float inside[3] = {0.0f, 100.0f, 0.0f};
    EXPECT(mf_raycast(ctx, inside, away, 10.0f, &t) == 1);
    EXPECT(t == 0.0f);
}

void testCarves(mf_context* ctx)
{
    const Vec3 up = normalize({0.3f, 1.0f, -0.2f});
    Vec3 p;
    EXPECT(surfacePoint(ctx, up, p));
    Vec3 farGround;
    EXPECT(surfacePoint(ctx, up * -1.0f, farGround));
    const Vec3 far = farGround + up * -20.0f; // in the air on the far side
    const float farBefore = sde(ctx, far);
    const Vec3 above = p + up * 50.0f;
    const Vec3 down = up * -1.0f;
    float depthBefore = 0.0f;
    EXPECT(mf_raycast(ctx, &above.x, &down.x, 200.0f, &depthBefore));

    const Vec3 c = p + up * -5.0f;
    const mf_carve carve = {{c.x, c.y, c.z}, 8.0f};
    EXPECT(mf_carve_add(ctx, &carve) == MF_OK);
    EXPECT(mf_carve_count(ctx) == 1);
    EXPECT(mf_carve_data(ctx)[0].radius == 8.0f);
    // At the centre of a buried carve the hole wins outright: distance == radius.
    EXPECT(sde(ctx, c) == 8.0f);
    // Carves are local; in the air far from one the field is untouched. (Deep
    // in rock the carve grid caps depth, so values there do change.)
    EXPECT(sde(ctx, far) == farBefore);
    // A ray down the carve's axis now reaches the bottom of the hole, 13 m down.
    float depthAfter = 0.0f;
    EXPECT(mf_raycast(ctx, &above.x, &down.x, 200.0f, &depthAfter));
    EXPECT(depthAfter > depthBefore + 12.0f);

    const mf_carve bad = {{0.0f, 0.0f, 0.0f}, -1.0f};
    EXPECT(mf_carve_add(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);

    mf_carve_clear(ctx);
    EXPECT(mf_carve_count(ctx) == 0);
    EXPECT(sde(ctx, c) < 0.0f);
}

// The field with every carve applied by brute force, from a carve-free twin.
float bruteForce(const mf_context* bare, const mf_carve* carves, uint32_t count, Vec3 p)
{
    float d = sde(bare, p);
    for (uint32_t i = 0; i < count; ++i) {
        const float dx = p.x - carves[i].center[0];
        const float dy = p.y - carves[i].center[1];
        const float dz = p.z - carves[i].center[2];
        d = std::max(d, -(std::sqrt(dx * dx + dy * dy + dz * dz) - carves[i].radius));
    }
    return d;
}

// Number of sign changes found within |sde(p)| of points p in a cube around center.
int conservativeViolations(const mf_context* ctx, Vec3 center, float halfSize, int points, Rng& rng)
{
    int violations = 0;
    for (int i = 0; i < points; ++i) {
        const Vec3 p = center + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * halfSize;
        const float d = sde(ctx, p);
        for (int j = 0; j < 16; ++j) {
            const float dq = sde(ctx, p + rng.direction() * (std::fabs(d) * 0.999f * rng.next()));
            if ((d > 0.0f && dq < 0.0f) || (d < 0.0f && dq > 0.0f))
                ++violations;
        }
    }
    return violations;
}

void testCarveGrid(mf_context* ctx)
{
    mf_context* bare = nullptr;
    EXPECT(mf_create(nullptr, &bare) == MF_OK);

    Rng rng;
    Vec3 site;
    EXPECT(surfacePoint(ctx, normalize({0.2f, 1.0f, 0.1f}), site));
    for (int i = 0; i < 300; ++i) {
        const Vec3 c = site + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 40.0f;
        const mf_carve carve = {{c.x, c.y, c.z}, 2.0f + rng.next() * 8.0f};
        EXPECT(mf_carve_add(ctx, &carve) == MF_OK);
    }
    Vec3 bigSite;
    EXPECT(surfacePoint(ctx, normalize({-1.0f, 0.3f, 0.5f}), bigSite));
    const mf_carve big = {{bigSite.x, bigSite.y, bigSite.z}, 150.0f}; // too big to list per cell
    EXPECT(mf_carve_add(ctx, &big) == MF_OK);

    mf_carve_grid grid{};
    EXPECT(mf_get_carve_grid(ctx, &grid) == MF_OK);
    EXPECT(grid.cell_count > 1 && (grid.cell_count & (grid.cell_count - 1)) == 0);
    EXPECT(grid.global_count == 1);
    EXPECT(grid.carve_count >= 301);

    // In air the grid must match brute force exactly; in rock it may report a
    // shallower depth, but never the wrong side of the surface.
    const mf_carve* all = mf_carve_data(ctx);
    const uint32_t count = mf_carve_count(ctx);
    int airMismatches = 0;
    int signMismatches = 0;
    int airPoints = 0;
    for (int i = 0; i < 6000; ++i) {
        const Vec3 around = i % 3 == 0 ? bigSite : site;
        const float spread = i % 3 == 0 ? 180.0f : 60.0f;
        const Vec3 p = around + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * spread;
        const float expected = bruteForce(bare, all, count, p);
        const float actual = sde(ctx, p);
        if (expected > 0.0f) {
            ++airPoints;
            airMismatches += actual != expected;
        } else if (expected < 0.0f) {
            signMismatches += !(actual < 0.0f);
        }
    }
    if (airMismatches || signMismatches)
        std::printf("carve grid: %d air mismatches, %d sign mismatches\n", airMismatches, signMismatches);
    EXPECT(airPoints > 1000);
    EXPECT(airMismatches == 0);
    EXPECT(signMismatches == 0);

    const int violations = conservativeViolations(ctx, site, 60.0f, 2000, rng)
                         + conservativeViolations(ctx, bigSite, 180.0f, 500, rng);
    if (violations)
        std::printf("carve grid conservative-bound violations: %d\n", violations);
    EXPECT(violations == 0);

    const mf_carve huge = {{0.0f, 0.0f, 0.0f}, INFINITY};
    EXPECT(mf_carve_add(ctx, &huge) == MF_ERROR_INVALID_ARGUMENT);

    mf_carve_clear(ctx);
    EXPECT(mf_get_carve_grid(ctx, &grid) == MF_OK);
    EXPECT(grid.cell_count == 1 && grid.carve_count == 0 && grid.global_count == 0);
    mf_destroy(bare);
}

mf_box_class classify(const mf_context* ctx, Vec3 center, float half)
{
    const Vec3 lo = center + Vec3{-half, -half, -half};
    const Vec3 hi = center + Vec3{half, half, half};
    return mf_classify_box(ctx, &lo.x, &hi.x);
}

void testClassifyBox(mf_context* ctx)
{
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    const Vec3 center{planet.center[0], planet.center[1], planet.center[2]};

    // A cluster of carves at the surface, plus one buried carve with a void inside.
    Rng rng;
    Vec3 site;
    EXPECT(surfacePoint(ctx, normalize({0.5f, 1.0f, 0.0f}), site));
    for (int i = 0; i < 200; ++i) {
        const Vec3 c = site + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 40.0f;
        const mf_carve carve = {{c.x, c.y, c.z}, 2.0f + rng.next() * 8.0f};
        EXPECT(mf_carve_add(ctx, &carve) == MF_OK);
    }
    const Vec3 voidCenter = center + Vec3{0.0f, 0.0f, planet.radius - 300.0f};
    const mf_carve buried = {{voidCenter.x, voidCenter.y, voidCenter.z}, 40.0f};
    EXPECT(mf_carve_add(ctx, &buried) == MF_OK);

    // Useful: these must be decided, not left as "maybe".
    EXPECT(classify(ctx, center, 1000.0f) == MF_BOX_SOLID); // core, despite the carves
    EXPECT(classify(ctx, center + Vec3{0.0f, 4000.0f, 0.0f}, 500.0f) == MF_BOX_EMPTY); // space
    EXPECT(classify(ctx, voidCenter, 10.0f) == MF_BOX_EMPTY); // inside the buried void
    EXPECT(classify(ctx, site, 2.0f) == MF_BOX_SURFACE);

    // Safe: empty boxes hold no rock and solid boxes no air, checked by
    // sampling corners and interior points of random boxes of many sizes.
    int wrong = 0;
    int decided = 0;
    for (int i = 0; i < 3000; ++i) {
        const float half = 0.5f * std::pow(2.0f, rng.next() * 12.0f); // 0.5 m to 2 km
        Vec3 c;
        switch (i % 3) {
        case 0: c = site + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 80.0f; break;
        case 1: c = voidCenter + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 60.0f; break;
        default: c = center + rng.direction() * (rng.next() * (planet.radius + planet.amplitude + 500.0f)); break;
        }
        const mf_box_class result = classify(ctx, c, half);
        if (result == MF_BOX_SURFACE)
            continue;
        ++decided;
        for (int j = 0; j < 64; ++j) {
            const Vec3 offset = j < 8 ? Vec3{j & 1 ? half : -half, j & 2 ? half : -half, j & 4 ? half : -half}
                                      : Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * half;
            const float d = sde(ctx, c + offset);
            if ((result == MF_BOX_EMPTY && d < 0.0f) || (result == MF_BOX_SOLID && d > 0.0f)) {
                ++wrong;
                break;
            }
        }
    }
    if (wrong)
        std::printf("classify_box: %d of %d decided boxes were wrong\n", wrong, decided);
    EXPECT(wrong == 0);
    EXPECT(decided > 1000);

    // Bad input gets the answer that never skips anything.
    const float lo[3] = {1.0f, 0.0f, 0.0f};
    const float hi[3] = {0.0f, 1.0f, 1.0f};
    const float nan[3] = {NAN, 0.0f, 0.0f};
    EXPECT(mf_classify_box(ctx, lo, hi) == MF_BOX_SURFACE);
    EXPECT(mf_classify_box(ctx, nan, hi) == MF_BOX_SURFACE);
    EXPECT(mf_classify_box(ctx, nullptr, hi) == MF_BOX_SURFACE);

    mf_carve_clear(ctx);
}

void testParams(mf_context* ctx)
{
    mf_planet_params p;
    EXPECT(mf_get_planet_params(ctx, &p) == MF_OK);
    EXPECT(p.radius == 2500.0f);
    const float before = mf_sde_eval(ctx, 0.0f, 2540.0f, 0.0f);

    p.seed += 1;
    EXPECT(mf_set_planet_params(ctx, &p) == MF_OK);
    EXPECT(mf_sde_eval(ctx, 0.0f, 2540.0f, 0.0f) != before);

    mf_planet_params bad = p;
    bad.octaves = 0;
    EXPECT(mf_set_planet_params(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad = p;
    bad.frequency = NAN;
    EXPECT(mf_set_planet_params(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad = p;
    bad.radius = 0.0f;
    EXPECT(mf_set_planet_params(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad = p;
    bad.center[1] = INFINITY;
    EXPECT(mf_set_planet_params(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);

    p.seed -= 1;
    EXPECT(mf_set_planet_params(ctx, &p) == MF_OK);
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
    testConservative(ctx);
    testDeterminism(ctx);
    testBatchMatchesSingle(ctx);
    testRaycast(ctx);
    testCarves(ctx);
    testCarveGrid(ctx);
    testClassifyBox(ctx);
    testParams(ctx);
    mf_destroy(ctx);

    if (failures == 0)
        std::printf("manifold: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
