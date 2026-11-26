// Exercises Manifold purely through the C ABI, the same way every host does.
#include "manifold.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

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
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 normalize(Vec3 v) { return v * (1.0f / std::sqrt(dot(v, v))); }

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
    if (!mf_raycast(ctx, &origin.x, &down.x, planet.amplitude + 200.0f, &t))
        return false;
    // The hit threshold grows with distance (sdeHitThreshold): from over
    // tall peaks it's a metre or more out, so cast again from close by.
    const Vec3 near = origin + down * (t - 20.0f);
    float u = 0.0f;
    if (!mf_raycast(ctx, &near.x, &down.x, 40.0f, &u))
        return false;
    out = near + down * u;
    return true;
}

void testSurface(const mf_context* ctx)
{
    Rng rng;
    for (int i = 0; i < 8; ++i) {
        const Vec3 up = rng.direction();
        Vec3 p;
        EXPECT(surfacePoint(ctx, up, p));
        // Within the raycast's hit threshold, which grows with distance
        // (sdeHitThreshold); surfacePoint casts from 100 m over the peaks.
        mf_planet_params planet;
        mf_get_planet_params(ctx, &planet);
        EXPECT(std::fabs(sde(ctx, p)) < 0.1f + 0.0004f * (planet.amplitude + 100.0f));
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

// The planet's distance is continuous across its base radius, where the
// bound below the terrain shell takes over: region bands sum distances and
// assume each changes by at most a metre per metre, and a jump there once let
// a band claim rock that wasn't, which crashed the mesher.
void testPlanetBaseRadius(const mf_context* ctx)
{
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    const Vec3 center{planet.center[0], planet.center[1], planet.center[2]};

    Rng rng;
    int jumps = 0;
    for (int i = 0; i < 1000; ++i) {
        const Vec3 dir = rng.direction();
        for (float e : {0.001f, 0.05f, 1.0f}) {
            const float above = sde(ctx, center + dir * (planet.radius + e));
            const float below = sde(ctx, center + dir * (planet.radius - e));
            jumps += std::fabs(above - below) > 2.0f * e * 1.001f + 1e-4f;
        }
    }
    if (jumps)
        std::printf("planet distance jumps across the base radius: %d\n", jumps);
    EXPECT(jumps == 0);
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
    const float outside[3] = {0.0f, 6500.0f, 0.0f};
    const float away[3] = {0.0f, 1.0f, 0.0f};
    const float toward[3] = {0.0f, -2.0f, 0.0f}; // not unit length on purpose
    const float zero[3] = {0.0f, 0.0f, 0.0f};
    float t = -1.0f;
    EXPECT(mf_raycast(ctx, outside, away, 10000.0f, &t) == 0);
    EXPECT(t == -1.0f);
    EXPECT(mf_raycast(ctx, outside, toward, 100.0f, &t) == 0); // surface is beyond max_distance
    EXPECT(mf_raycast(ctx, outside, toward, 10000.0f, &t) == 1);
    EXPECT(t > 6500.0f - 5000.0f - 90.0f - 1.0f && t < 6500.0f - 5000.0f + 1.0f);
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
        const float s = std::sqrt(dx * dx + dy * dy + dz * dz) - carves[i].radius;
        d = carves[i].op == MF_CARVE_ADD ? std::min(d, s) : std::max(d, -s);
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
        // Within a millimetre of the surface, floats 5 km out from the
        // planet's centre (half a millimetre apart) can't tell sides apart.
        const bool resolved = std::fabs(d) >= 1e-3f;
        for (int j = 0; j < 16; ++j) {
            const float dq = sde(ctx, p + rng.direction() * (std::fabs(d) * 0.999f * rng.next()));
            if (resolved && ((d > 0.0f && dq < 0.0f) || (d < 0.0f && dq > 0.0f)))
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

mf_carve makeCarve(Vec3 c, float radius, mf_carve_op op)
{
    mf_carve carve{};
    carve.center[0] = c.x;
    carve.center[1] = c.y;
    carve.center[2] = c.z;
    carve.radius = radius;
    carve.op = op;
    return carve;
}

// Number of boxes classified empty with rock inside or solid with air inside,
// from random boxes of many sizes around the given sites.
int wrongBoxes(const mf_context* ctx, const Vec3* sites, int siteCount, float spread, int boxes, Rng& rng,
               int& decided)
{
    int wrong = 0;
    for (int i = 0; i < boxes; ++i) {
        const float half = 0.5f * std::pow(2.0f, rng.next() * 10.0f); // 0.5 m to 512 m
        const Vec3 c = sites[i % siteCount] + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * spread;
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
    return wrong;
}

void testCarveOps(mf_context* ctx)
{
    const Vec3 up = normalize({-0.4f, 1.0f, 0.3f});
    Vec3 ground;
    EXPECT(surfacePoint(ctx, up, ground));
    const Vec3 above = ground + up * 50.0f;
    const Vec3 down = up * -1.0f;
    float depthBefore = 0.0f;
    EXPECT(mf_raycast(ctx, &above.x, &down.x, 200.0f, &depthBefore));

    // An add raises a mound: rays from above stop on it, and the mesh shows it.
    const mf_carve mound = makeCarve(ground, 4.0f, MF_CARVE_ADD);
    EXPECT(mf_carve_add(ctx, &mound) == MF_OK);
    EXPECT(sde(ctx, ground + up * 3.0f) < 0.0f);
    EXPECT(sde(ctx, ground + up * 4.5f) > 0.0f);
    float depthAfter = 0.0f;
    EXPECT(mf_raycast(ctx, &above.x, &down.x, 200.0f, &depthAfter));
    EXPECT(std::fabs(depthAfter - 46.0f) < 0.1f); // the mound's top, 4 m above ground
    EXPECT(depthAfter < depthBefore - 3.5f);
    mf_carve_grid grid{};
    EXPECT(mf_get_carve_grid(ctx, &grid) == MF_OK);
    EXPECT(grid.add_min[0] == ground.x - 4.0f && grid.add_max[1] == ground.y + 4.0f);
    {
        const mf_mesh_params params = {{ground.x - 8.0f, ground.y - 8.0f, ground.z - 8.0f}, 0.5f, {32, 32, 32}};
        mf_mesh* mesh = nullptr;
        mf_mesh_data data{};
        EXPECT(mf_mesh_region(ctx, &params, &mesh) == MF_OK && mf_mesh_get(mesh, &data) == MF_OK);
        // Over the mound only: on steep ground the hillside in the box can
        // rise higher than the mound's top.
        float highest = -1e9f;
        for (uint32_t i = 0; i < data.vertex_count; ++i) {
            const Vec3 p{data.positions[3 * i], data.positions[3 * i + 1], data.positions[3 * i + 2]};
            const Vec3 rel = p + ground * -1.0f;
            const float h = dot(rel, up);
            const Vec3 across = rel + up * -h;
            if (dot(across, across) < 1.5f * 1.5f)
                highest = std::max(highest, h);
        }
        EXPECT(highest > 3.5f && highest < 4.1f);
        mf_mesh_destroy(mesh);
    }
    mf_carve_clear(ctx);

    // Order decides overlaps: dig then fill leaves rock, fill then dig leaves air.
    const Vec3 c = ground + up * -5.0f;
    const mf_carve hole = makeCarve(c, 8.0f, MF_CARVE_SUBTRACT);
    const mf_carve fill = makeCarve(c, 3.0f, MF_CARVE_ADD);
    EXPECT(mf_carve_add(ctx, &hole) == MF_OK && mf_carve_add(ctx, &fill) == MF_OK);
    EXPECT(sde(ctx, c) < 0.0f);
    EXPECT(sde(ctx, c + up * 5.0f) > 0.0f);
    mf_carve_clear(ctx);
    EXPECT(mf_carve_add(ctx, &fill) == MF_OK && mf_carve_add(ctx, &hole) == MF_OK);
    EXPECT(sde(ctx, c) > 0.0f);
    mf_carve_clear(ctx);

    // A floating add in the sky, far above the terrain shell, is hit from space.
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    const Vec3 center{planet.center[0], planet.center[1], planet.center[2]};
    const Vec3 sky = center + up * (planet.radius + planet.amplitude + 400.0f);
    const mf_carve floating = makeCarve(sky, 10.0f, MF_CARVE_ADD);
    EXPECT(mf_carve_add(ctx, &floating) == MF_OK);
    const Vec3 space = center + up * (planet.radius + 3000.0f);
    float t = 0.0f;
    EXPECT(mf_raycast(ctx, &space.x, &down.x, 5000.0f, &t));
    EXPECT(std::fabs(t - (dot(space + sky * -1.0f, up) - 10.0f)) < 0.5f);
    EXPECT(classify(ctx, sky, 5.0f) == MF_BOX_SOLID);
    mf_carve_clear(ctx);

    // Mixed ops, interleaved with global (unlisted) carves of both kinds: signs
    // match brute force everywhere, the bound stays conservative, and boxes
    // are classified safely.
    mf_context* bare = nullptr;
    EXPECT(mf_create(nullptr, &bare) == MF_OK);
    Rng rng;
    Vec3 site;
    EXPECT(surfacePoint(ctx, normalize({0.1f, -0.2f, 1.0f}), site));
    for (int i = 0; i < 300; ++i) {
        const Vec3 p = site + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 40.0f;
        const mf_carve carve = makeCarve(p, 2.0f + rng.next() * 8.0f, i % 3 ? MF_CARVE_SUBTRACT : MF_CARVE_ADD);
        EXPECT(mf_carve_add(ctx, &carve) == MF_OK);
        if (i == 100 || i == 200) {
            const Vec3 g = site + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 60.0f;
            const mf_carve big = makeCarve(g, 120.0f, i == 100 ? MF_CARVE_ADD : MF_CARVE_SUBTRACT);
            EXPECT(mf_carve_add(ctx, &big) == MF_OK);
        }
    }
    EXPECT(mf_get_carve_grid(ctx, &grid) == MF_OK);
    EXPECT(grid.global_count == 2);
    const mf_carve* all = mf_carve_data(ctx);
    const uint32_t count = mf_carve_count(ctx);
    int signMismatches = 0;
    int airPoints = 0, rockPoints = 0;
    for (int i = 0; i < 6000; ++i) {
        const Vec3 p = site + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 200.0f;
        const float expected = bruteForce(bare, all, count, p);
        const float actual = sde(ctx, p);
        if (expected > 0.0f) {
            ++airPoints;
            signMismatches += !(actual > 0.0f) || actual > expected;
        } else if (expected < 0.0f) {
            ++rockPoints;
            signMismatches += !(actual < 0.0f) || actual < expected;
        }
    }
    if (signMismatches)
        std::printf("mixed carves: %d sign or bound mismatches\n", signMismatches);
    EXPECT(airPoints > 1000 && rockPoints > 1000);
    EXPECT(signMismatches == 0);
    const int violations = conservativeViolations(ctx, site, 60.0f, 2000, rng)
                         + conservativeViolations(ctx, site, 400.0f, 1000, rng);
    if (violations)
        std::printf("mixed carves conservative-bound violations: %d\n", violations);
    EXPECT(violations == 0);
    int decided = 0;
    const int wrong = wrongBoxes(ctx, &site, 1, 150.0f, 3000, rng, decided);
    if (wrong)
        std::printf("mixed carves classify_box: %d of %d decided boxes were wrong\n", wrong, decided);
    EXPECT(wrong == 0);
    EXPECT(decided > 1000);
    mf_destroy(bare);
    mf_carve_clear(ctx);

    // Unknown ops and nonzero reserved fields are rejected.
    mf_carve bad = makeCarve(site, 1.0f, MF_CARVE_ADD);
    bad.op = 2;
    EXPECT(mf_carve_add(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad.op = MF_CARVE_ADD;
    bad.reserved[1] = 1;
    EXPECT(mf_carve_add(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_carve_count(ctx) == 0);
    EXPECT(mf_get_carve_grid(ctx, &grid) == MF_OK);
    EXPECT(grid.add_min[0] > grid.add_max[0]);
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
    EXPECT(classify(ctx, center + Vec3{0.0f, planet.radius + planet.amplitude + 1000.0f, 0.0f}, 500.0f)
           == MF_BOX_EMPTY); // space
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

// Narrows air point a and rock point b down to a pair straddling the surface.
// Returns false if a isn't air or b isn't rock.
bool bisectSurface(const mf_context* ctx, Vec3 a, Vec3 b, Vec3& outAir, Vec3& outRock)
{
    if (!(sde(ctx, a) > 0.0f) || !(sde(ctx, b) < 0.0f))
        return false;
    for (int i = 0; i < 40; ++i) {
        const Vec3 m = (a + b) * 0.5f;
        (sde(ctx, m) > 0.0f ? a : b) = m;
    }
    outAir = a;
    outRock = b;
    return true;
}

bool inAnyCell(const std::vector<mf_surface_cell>& cells, Vec3 p, float slack)
{
    for (const mf_surface_cell& c : cells) {
        const float h = c.half_size + slack;
        if (std::fabs(p.x - c.center[0]) <= h && std::fabs(p.y - c.center[1]) <= h
            && std::fabs(p.z - c.center[2]) <= h)
            return true;
    }
    return false;
}

void testSurfaceCells(mf_context* ctx)
{
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    const Vec3 center{planet.center[0], planet.center[1], planet.center[2]};

    Rng rng;
    const Vec3 up = normalize({0.1f, 1.0f, 0.3f});
    Vec3 ground;
    EXPECT(surfacePoint(ctx, up, ground));
    const Vec3 viewer = ground + up * 20.0f;
    for (int i = 0; i < 100; ++i) {
        const Vec3 c = ground + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 30.0f;
        const mf_carve carve = {{c.x, c.y, c.z}, 2.0f + rng.next() * 6.0f};
        EXPECT(mf_carve_add(ctx, &carve) == MF_OK);
    }
    const Vec3 voidCenter = center + up * (planet.radius - 200.0f);
    const float voidRadius = 30.0f;
    const mf_carve buried = {{voidCenter.x, voidCenter.y, voidCenter.z}, voidRadius};
    EXPECT(mf_carve_add(ctx, &buried) == MF_OK);

    mf_surface_cell_params params{};
    params.center[0] = center.x;
    params.center[1] = center.y;
    params.center[2] = center.z;
    params.half_size = planet.radius + planet.amplitude + 10.0f;
    params.viewer[0] = viewer.x;
    params.viewer[1] = viewer.y;
    params.viewer[2] = viewer.z;
    params.detail = 0.1f;
    params.min_half_size = 1.0f;

    uint32_t needed = 0;
    EXPECT(mf_surface_cells(ctx, &params, nullptr, 0, &needed) == MF_ERROR_CAPACITY);
    EXPECT(needed > 100);
    std::vector<mf_surface_cell> cells(needed);
    uint32_t count = 0;
    EXPECT(mf_surface_cells(ctx, &params, cells.data(), needed, &count) == MF_OK);
    EXPECT(count == needed);

    // Every surface point lies in some cell. Points come from rays onto the
    // terrain all round the planet, rays from the viewer into the carved
    // area, and the wall of the buried void, each bisected to the surface.
    std::vector<std::pair<Vec3, Vec3>> straddles;
    Vec3 air, rock;
    for (int i = 0; i < 300; ++i) {
        Vec3 hit;
        const Vec3 dir = rng.direction();
        if (surfacePoint(ctx, dir, hit) && bisectSurface(ctx, hit + dir * 1.0f, hit + dir * -1.0f, air, rock))
            straddles.emplace_back(air, rock);
    }
    for (int i = 0; i < 300; ++i) {
        Vec3 dir = rng.direction();
        if (dot(dir, up) > 0.0f)
            dir = dir + up * (-2.0f * dot(dir, up)); // look downward
        float t = 0.0f;
        if (mf_raycast(ctx, &viewer.x, &dir.x, 500.0f, &t) && t > 0.5f
            && bisectSurface(ctx, viewer + dir * (t - 0.5f), viewer + dir * (t + 0.5f), air, rock))
            straddles.emplace_back(air, rock);
    }
    for (int i = 0; i < 100; ++i) {
        const Vec3 dir = rng.direction();
        if (bisectSurface(ctx, voidCenter + dir * (voidRadius - 0.5f), voidCenter + dir * (voidRadius + 0.5f), air,
                          rock))
            straddles.emplace_back(air, rock);
    }
    EXPECT(straddles.size() > 500);
    int missed = 0;
    for (const auto& [a, r] : straddles)
        missed += !(inAnyCell(cells, a, 1e-3f) || inAnyCell(cells, r, 1e-3f));
    if (missed)
        std::printf("surface cells: %d of %zu surface points outside every cell\n", missed, straddles.size());
    EXPECT(missed == 0);

    // Fine near the viewer, coarse far away.
    float nearMax = 0.0f;
    float overallMax = 0.0f;
    for (const mf_surface_cell& c : cells) {
        const Vec3 cc{c.center[0], c.center[1], c.center[2]};
        const Vec3 rel = cc + viewer * -1.0f;
        if (std::sqrt(dot(rel, rel)) < 30.0f)
            nearMax = std::max(nearMax, c.half_size);
        overallMax = std::max(overallMax, c.half_size);
    }
    EXPECT(nearMax > 0.0f && nearMax <= 4.0f);
    EXPECT(overallMax >= 64.0f);

    // Too small a buffer: the first `capacity` cells are written, nothing past them.
    std::vector<mf_surface_cell> small(11);
    small[10].half_size = -7.0f;
    EXPECT(mf_surface_cells(ctx, &params, small.data(), 10, &count) == MF_ERROR_CAPACITY);
    EXPECT(count == needed);
    EXPECT(small[10].half_size == -7.0f);
    EXPECT(!cells.empty() && small[0].half_size == cells[0].half_size);

    mf_surface_cell_params bad = params;
    bad.min_half_size = 0.0f;
    EXPECT(mf_surface_cells(ctx, &bad, cells.data(), needed, &count) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_surface_cells(ctx, &params, nullptr, 5, &count) == MF_ERROR_INVALID_ARGUMENT);

    mf_carve_clear(ctx);
}

struct Mesh {
    std::vector<Vec3> positions;
    std::vector<Vec3> normals;
    std::vector<uint32_t> indices;
};

Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

Mesh meshRegion(const mf_context* ctx, Vec3 origin, float cellSize, uint32_t cells, uint32_t interiorSpacing = 0)
{
    const mf_mesh_params params = {{origin.x, origin.y, origin.z}, cellSize, {cells, cells, cells}, interiorSpacing};
    mf_mesh* handle = nullptr;
    EXPECT(mf_mesh_region(ctx, &params, &handle) == MF_OK);
    Mesh mesh;
    mf_mesh_data data{};
    if (!handle || mf_mesh_get(handle, &data) != MF_OK)
        return mesh;
    for (uint32_t i = 0; i < data.vertex_count; ++i) {
        const float* p = data.positions + 3 * i;
        const float* n = data.normals + 3 * i;
        mesh.positions.push_back({p[0], p[1], p[2]});
        mesh.normals.push_back({n[0], n[1], n[2]});
    }
    mesh.indices.assign(data.indices, data.indices + data.index_count);
    mf_mesh_destroy(handle);
    return mesh;
}

// Directed edge -> uses. A closed, consistently wound mesh uses every
// directed edge once, and its reverse once.
std::map<std::pair<uint32_t, uint32_t>, int> directedEdges(const Mesh& mesh)
{
    std::map<std::pair<uint32_t, uint32_t>, int> edges;
    for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3)
        for (int e = 0; e < 3; ++e)
            ++edges[{mesh.indices[t + e], mesh.indices[t + (e + 1) % 3]}];
    return edges;
}

struct WindingCheck {
    int mismatched = 0; // winding disagrees with the vertices' SDE normals
    int degenerate = 0; // zero area, so no winding to check
};

// Surface Nets makes zero-area triangles where the surface passes exactly
// through grid points (several cells put their vertex on that point). They
// can't be wrong-way round, so they're counted separately.
WindingCheck checkWinding(const Mesh& mesh, float cellSize)
{
    WindingCheck check;
    for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        const Vec3 a = mesh.positions[mesh.indices[t]], b = mesh.positions[mesh.indices[t + 1]],
                   c = mesh.positions[mesh.indices[t + 2]];
        const Vec3 n = mesh.normals[mesh.indices[t]] + mesh.normals[mesh.indices[t + 1]]
                     + mesh.normals[mesh.indices[t + 2]];
        const Vec3 face = cross(b + a * -1.0f, c + a * -1.0f);
        if (std::sqrt(dot(face, face)) < 1e-6f * cellSize * cellSize)
            ++check.degenerate;
        else
            check.mismatched += dot(face, n) <= 0.0f;
    }
    return check;
}

void testMeshClosedVoid(mf_context* ctx)
{
    // A spherical void deep underground: its whole surface is inside the
    // region, so the mesh must be a closed, consistently wound sphere.
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    const Vec3 up = normalize({0.3f, -0.2f, 1.0f});
    const Vec3 center = Vec3{planet.center[0], planet.center[1], planet.center[2]} + up * (planet.radius - 300.0f);
    const float radius = 20.0f;
    const mf_carve carve = {{center.x, center.y, center.z}, radius};
    EXPECT(mf_carve_add(ctx, &carve) == MF_OK);

    const float cell = 1.0f;
    const Mesh mesh = meshRegion(ctx, center + Vec3{-24.0f, -24.0f, -24.0f}, cell, 48);
    EXPECT(mesh.positions.size() > 1000);
    EXPECT(mesh.indices.size() % 3 == 0);

    const auto edges = directedEdges(mesh);
    int unpaired = 0;
    for (const auto& [edge, uses] : edges) {
        const auto reverse = edges.find({edge.second, edge.first});
        unpaired += uses != 1 || reverse == edges.end() || reverse->second != 1;
    }
    EXPECT(unpaired == 0);
    const long long v = static_cast<long long>(mesh.positions.size());
    const long long e = static_cast<long long>(edges.size() / 2);
    const long long f = static_cast<long long>(mesh.indices.size() / 3);
    EXPECT(v - e + f == 2); // a sphere

    float worstRadius = 0.0f;
    int inward = 0;
    for (size_t i = 0; i < mesh.positions.size(); ++i) {
        const Vec3 rel = mesh.positions[i] + center * -1.0f;
        worstRadius = std::max(worstRadius, std::fabs(std::sqrt(dot(rel, rel)) - radius));
        inward += dot(mesh.normals[i], rel) < 0.0f; // air is inside the void
    }
    EXPECT(worstRadius < 0.25f * cell);
    EXPECT(inward == static_cast<int>(mesh.positions.size()));
    const WindingCheck winding = checkWinding(mesh, cell);
    EXPECT(winding.mismatched == 0);
    EXPECT(winding.degenerate * 100 < static_cast<int>(mesh.indices.size() / 3)); // under 1%

    // Facing the air means facing inward, so the enclosed volume comes out negative.
    double volume = 0.0;
    for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        const Vec3 a = mesh.positions[mesh.indices[t]] + center * -1.0f;
        const Vec3 b = mesh.positions[mesh.indices[t + 1]] + center * -1.0f;
        const Vec3 c = mesh.positions[mesh.indices[t + 2]] + center * -1.0f;
        volume += dot(a, cross(b, c)) / 6.0;
    }
    const double sphere = 4.0 / 3.0 * 3.14159265358979 * radius * radius * radius;
    EXPECT(volume < 0.0 && std::fabs(-volume / sphere - 1.0) < 0.03);
    if (unpaired || worstRadius >= 0.25f * cell)
        std::printf("void mesh: %d unpaired edges, V-E+F=%lld, worst radius error %.3f m, volume ratio %.4f\n",
                    unpaired, v - e + f, worstRadius, -volume / sphere);
    mf_carve_clear(ctx);
}

int unpairedEdges(const Mesh& mesh)
{
    const auto edges = directedEdges(mesh);
    int unpaired = 0;
    for (const auto& [edge, uses] : edges) {
        const auto reverse = edges.find({edge.second, edge.first});
        unpaired += uses != 1 || reverse == edges.end() || reverse->second != 1;
    }
    return unpaired;
}

// interior_spacing guesses rock: pockets that fit between its samples are
// lost, bigger ones are meshed exactly as without it, and the mesh stays
// closed whatever the guesses.
void testMeshInteriorSpacing(mf_context* ctx)
{
    // Deep rock, 50 m under the lowest ground, in a region of 16 cells of
    // 0.5 m: samples every 2 cells fall on even cells, so p, at cell 9 on
    // every axis, is a grid point 0.87 m from the nearest sample.
    const Vec3 origin{-4.0f, 2446.0f, -4.0f};
    const Vec3 p = origin + Vec3{4.5f, 4.5f, 4.5f};
    const auto mesh = [&](uint32_t spacing) { return meshRegion(ctx, origin, 0.5f, 16, spacing); };
    EXPECT(mesh(0).positions.empty());

    mf_carve pocket = makeCarve(p, 0.3f, MF_CARVE_SUBTRACT);
    EXPECT(mf_carve_add(ctx, &pocket) == MF_OK);
    EXPECT(!mesh(0).positions.empty());
    EXPECT(mesh(1).indices == mesh(0).indices); // 1 is off
    EXPECT(mesh(2).positions.empty());          // fits between the samples
    mf_carve_clear(ctx);

    pocket.radius = 1.0f; // wider than 1.73 * 1 m: a sample lands inside
    EXPECT(mf_carve_add(ctx, &pocket) == MF_OK);
    const Mesh exact = mesh(0), guessed = mesh(2);
    EXPECT(!exact.positions.empty() && guessed.indices == exact.indices);
    mf_carve_clear(ctx);

    // Many small pockets, some lost to the guesses and some cut by blocks the
    // samples call rock: what survives has no holes. (Pockets this small
    // also give Surface Nets edges shared by several triangles, with or
    // without guessing, so the mesh isn't checked for being manifold.)
    Rng rng;
    for (int i = 0; i < 16; ++i) {
        const mf_carve c = makeCarve(p + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 3.0f,
                                     0.2f + 0.3f * rng.next(), MF_CARVE_SUBTRACT);
        EXPECT(mf_carve_add(ctx, &c) == MF_OK);
    }
    const Mesh all = mesh(0), some = mesh(2);
    EXPECT(!some.positions.empty() && some.positions.size() < all.positions.size());
    for (const Mesh* m : {&all, &some}) {
        const auto edges = directedEdges(*m);
        int open = 0;
        for (const auto& edge : edges)
            open += edges.find({edge.first.second, edge.first.first}) == edges.end();
        EXPECT(open == 0);
    }
    mf_carve_clear(ctx);
}

void testMeshTerrain(mf_context* ctx)
{
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    const Vec3 planetCenter{planet.center[0], planet.center[1], planet.center[2]};
    const Vec3 up = normalize({-0.4f, 1.0f, 0.2f});
    Vec3 ground;
    EXPECT(surfacePoint(ctx, up, ground));
    const float cell = 0.5f;
    const uint32_t cells = 64;
    const Vec3 origin = ground + Vec3{-16.0f, -16.0f, -16.0f};
    const Mesh mesh = meshRegion(ctx, origin, cell, cells);
    EXPECT(mesh.positions.size() > 1000);

    // Vertices hug the surface; normals face away from the planet.
    float worst = 0.0f;
    int downward = 0;
    for (size_t i = 0; i < mesh.positions.size(); ++i) {
        worst = std::max(worst, std::fabs(sde(ctx, mesh.positions[i])));
        downward += dot(mesh.normals[i], normalize(mesh.positions[i] + planetCenter * -1.0f)) <= 0.0f;
    }
    EXPECT(worst < 0.25f * cell);
    EXPECT(downward == 0);
    EXPECT(checkWinding(mesh, cell).mismatched == 0);

    // The terrain leaves the region, so the mesh is open, but only at the
    // region's faces; inside, every edge is paired with its reverse.
    const auto edges = directedEdges(mesh);
    const auto nearBoundary = [&](Vec3 p) {
        const float lo = 1.01f * cell, hi = cells * cell - 1.01f * cell;
        const Vec3 r = p + origin * -1.0f;
        return r.x < lo || r.y < lo || r.z < lo || r.x > hi || r.y > hi || r.z > hi;
    };
    int interiorOpen = 0;
    int open = 0;
    for (const auto& [edge, uses] : edges) {
        if (uses == 1 && edges.count({edge.second, edge.first}))
            continue;
        ++open;
        interiorOpen += uses != 1 || !nearBoundary(mesh.positions[edge.first])
                     || !nearBoundary(mesh.positions[edge.second]);
    }
    EXPECT(open > 0);
    EXPECT(interiorOpen == 0);
    if (worst >= 0.25f * cell || interiorOpen)
        std::printf("terrain mesh: worst |sde| %.3f m, %d open edges away from the boundary\n", worst, interiorOpen);

    // A carve shows up as a bowl below the old ground.
    const mf_carve carve = {{ground.x, ground.y, ground.z}, 4.0f};
    EXPECT(mf_carve_add(ctx, &carve) == MF_OK);
    const Mesh carved = meshRegion(ctx, origin, cell, cells);
    int inBowl = 0;
    for (const Vec3& p : carved.positions) {
        const Vec3 rel = p + ground * -1.0f;
        inBowl += std::fabs(std::sqrt(dot(rel, rel)) - 4.0f) < 0.25f * cell && dot(rel, up) < -2.0f;
    }
    EXPECT(inBowl > 20);
    // The bowl's rim is a sharp crease, where a badly split quad would fold.
    // A few quads there fold whichever way they're split (Surface Nets puts
    // their vertices on both sides of the crease; on some ground, 2 of
    // about 12000 triangles), but a wrong choice of
    // diagonal folds many more.
    EXPECT(checkWinding(carved, cell).mismatched <= int(carved.indices.size() / 3 / 2000));
    mf_carve_clear(ctx);
}

// Level of detail: the chunks around a viewer tile the outermost box, each
// point in exactly one chunk, and a level's chunks mesh without seams.
void testLod(const mf_context* ctx)
{
    const mf_lod_params lod = {0.5f, 8, 4, 2};
    // Ground just above a face between level 0 chunks (4 m), in the layer of
    // cells the chunks below and above both see, where they could double up.
    Vec3 ground;
    Rng pick;
    for (int i = 0; i < 1000; ++i) {
        const Vec3 up = normalize(Vec3{0.3f, 1.0f, 0.2f} + Vec3{pick.signedNext(), 0.0f, pick.signedNext()} * 0.2f);
        if (!surfacePoint(ctx, up, ground))
            continue;
        const float above = ground.y - 4.0f * std::floor(ground.y / 4.0f);
        if (above > 0.1f && above < 0.4f)
            break;
    }
    const float viewer[3] = {ground.x + 1.3f, ground.y + 2.0f, ground.z - 0.7f};

    uint32_t count = 0;
    EXPECT(mf_lod_chunks(&lod, viewer, nullptr, 0, &count) == MF_OK);
    // (2 r)^3 at level 0, and (2 r)^3 - r^3 outside the finer box above it.
    EXPECT(count == 64 + 3 * (64 - 8));
    std::vector<mf_chunk> chunks(count);
    uint32_t needed = 0;
    EXPECT(mf_lod_chunks(&lod, viewer, chunks.data(), 10, &needed) == MF_ERROR_CAPACITY && needed == count);
    EXPECT(mf_lod_chunks(&lod, viewer, chunks.data(), count, &count) == MF_OK);
    for (const mf_lod_params bad : {mf_lod_params{0.5f, 8, 4, 3}, mf_lod_params{0.5f, 8, 0, 2},
                                    mf_lod_params{0.0f, 8, 4, 2}, mf_lod_params{0.5f, 1, 4, 2}})
        EXPECT(mf_lod_chunks(&bad, viewer, nullptr, 0, &needed) == MF_ERROR_INVALID_ARGUMENT);

    // The outermost box is 4 chunks of 32 m, its centre within 16 m of the
    // viewer: points within 40 m are inside it.
    Rng rng;
    int wrong = 0;
    for (int i = 0; i < 2000; ++i) {
        const Vec3 p = Vec3{viewer[0], viewer[1], viewer[2]}
                     + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 40.0f;
        int holders = 0;
        for (const mf_chunk& c : chunks) {
            const float size = 0.5f * 8.0f * float(1 << c.level);
            holders += std::floor(p.x / size) == float(c.x) && std::floor(p.y / size) == float(c.y)
                    && std::floor(p.z / size) == float(c.z);
        }
        wrong += holders != 1;
    }
    if (wrong)
        std::printf("lod: %d points not in exactly one chunk\n", wrong);
    EXPECT(wrong == 0);

    // A 2x2x2 block of level 0 chunks across the ground, welded: away from
    // the block's own faces, every edge is shared with its reverse.
    const int32_t c0[3] = {int32_t(std::floor(ground.x / 4.0f)) - 1, int32_t(std::floor(ground.y / 4.0f)) - 1,
                           int32_t(std::floor(ground.z / 4.0f)) - 1};
    std::map<std::tuple<long, long, long>, uint32_t> weld;
    std::vector<Vec3> welded;
    std::map<std::pair<uint32_t, uint32_t>, int> edges;
    size_t triangles = 0;
    for (int dz = 0; dz < 2; ++dz)
        for (int dy = 0; dy < 2; ++dy)
            for (int dx = 0; dx < 2; ++dx) {
                const mf_chunk chunk = {0, c0[0] + dx, c0[1] + dy, c0[2] + dz};
                mf_mesh* handle = nullptr;
                mf_mesh_data data{};
                EXPECT(mf_lod_mesh_chunk(ctx, &lod, &chunk, &handle) == MF_OK && mf_mesh_get(handle, &data) == MF_OK);
                std::vector<uint32_t> remap(data.vertex_count);
                for (uint32_t v = 0; v < data.vertex_count; ++v) {
                    const float* p = data.positions + 3 * v;
                    const auto key = std::make_tuple(std::lround(p[0] * 1000.0f), std::lround(p[1] * 1000.0f),
                                                     std::lround(p[2] * 1000.0f));
                    const auto [it, added] = weld.emplace(key, uint32_t(welded.size()));
                    if (added)
                        welded.push_back({p[0], p[1], p[2]});
                    remap[v] = it->second;
                }
                for (uint32_t t = 0; t + 2 < data.index_count; t += 3) {
                    for (int e = 0; e < 3; ++e)
                        ++edges[{remap[data.indices[t + e]], remap[data.indices[t + (e + 1) % 3]]}];
                    ++triangles;
                }
                mf_mesh_destroy(handle);
            }
    const Vec3 lo{c0[0] * 4.0f, c0[1] * 4.0f, c0[2] * 4.0f};
    const auto inside = [&](Vec3 p) {
        const Vec3 r = p + lo * -1.0f;
        return r.x > 0.75f && r.y > 0.75f && r.z > 0.75f && r.x < 7.25f && r.y < 7.25f && r.z < 7.25f;
    };
    int open = 0, doubled = 0;
    for (const auto& [edge, uses] : edges) {
        doubled += uses > 1;
        if (uses == 1 && !edges.count({edge.second, edge.first}) && inside(welded[edge.first])
            && inside(welded[edge.second]))
            ++open;
    }
    if (open || doubled)
        std::printf("lod chunks: %d open edges inside the block, %d doubled, %zu triangles\n", open, doubled, triangles);
    EXPECT(triangles > 100);
    EXPECT(open == 0);
    EXPECT(doubled == 0);
}

void testMeshSkipsAndRejects(mf_context* ctx)
{
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    const Vec3 center{planet.center[0], planet.center[1], planet.center[2]};
    // Nothing to mesh in empty space or solid rock.
    EXPECT(meshRegion(ctx, center + Vec3{0.0f, planet.radius + planet.amplitude + 500.0f, 0.0f}, 1.0f, 32)
               .positions.empty());
    EXPECT(meshRegion(ctx, center + Vec3{-50.0f, -50.0f, -50.0f}, 1.0f, 100).positions.empty());

    mf_mesh* mesh = nullptr;
    mf_mesh_params params = {{0.0f, 0.0f, 0.0f}, 1.0f, {8, 8, 8}};
    EXPECT(mf_mesh_region(ctx, &params, nullptr) == MF_ERROR_INVALID_ARGUMENT);
    params.cell_size = 0.0f;
    EXPECT(mf_mesh_region(ctx, &params, &mesh) == MF_ERROR_INVALID_ARGUMENT && mesh == nullptr);
    params.cell_size = 1.0f;
    params.cells[1] = 0;
    EXPECT(mf_mesh_region(ctx, &params, &mesh) == MF_ERROR_INVALID_ARGUMENT);
    params.cells[0] = params.cells[1] = params.cells[2] = 300; // 27M cells, over the limit
    EXPECT(mf_mesh_region(ctx, &params, &mesh) == MF_ERROR_INVALID_ARGUMENT);
    mf_mesh_data data;
    EXPECT(mf_mesh_get(nullptr, &data) == MF_ERROR_INVALID_ARGUMENT);
    mf_mesh_destroy(nullptr);
}

size_t meshVertexCount(const mf_context* ctx, const mf_mesh_params& params)
{
    mf_mesh* mesh = nullptr;
    mf_mesh_data data{};
    if (mf_mesh_region(ctx, &params, &mesh) != MF_OK || mf_mesh_get(mesh, &data) != MF_OK)
        return SIZE_MAX;
    const size_t count = data.vertex_count;
    mf_mesh_destroy(mesh);
    return count;
}

void testCloneAndThreads(mf_context* ctx)
{
    Vec3 ground;
    EXPECT(surfacePoint(ctx, normalize({0.6f, 1.0f, -0.3f}), ground));
    const mf_carve first = {{ground.x, ground.y, ground.z}, 3.0f};
    EXPECT(mf_carve_add(ctx, &first) == MF_OK);

    // A clone starts equal and then goes its own way.
    mf_context* clone = nullptr;
    EXPECT(mf_clone(ctx, &clone) == MF_OK && clone);
    if (!clone)
        return;
    EXPECT(mf_carve_count(clone) == 1);
    const Vec3 below = ground + normalize({0.6f, 1.0f, -0.3f}) * -6.0f;
    const float before = sde(clone, below);
    const mf_carve second = {{below.x, below.y, below.z}, 2.0f};
    EXPECT(mf_carve_add(ctx, &second) == MF_OK);
    EXPECT(sde(ctx, below) > 0.0f);     // carved in the original...
    EXPECT(sde(clone, below) == before); // ...not in the clone
    EXPECT(mf_carve_count(clone) == 1);

    // Meshing a clone on workers while the main thread keeps carving the
    // original, and two workers sharing one context (const calls may overlap).
    const mf_mesh_params params = {{ground.x - 8.0f, ground.y - 8.0f, ground.z - 8.0f}, 0.5f, {32, 32, 32}};
    const size_t expected = meshVertexCount(clone, params);
    EXPECT(expected > 0 && expected != SIZE_MAX);
    int mismatches[2] = {0, 0};
    std::thread workers[2];
    for (int w = 0; w < 2; ++w)
        workers[w] = std::thread([&, w] {
            for (int i = 0; i < 10; ++i)
                mismatches[w] += meshVertexCount(clone, params) != expected;
        });
    Rng rng;
    for (int i = 0; i < 50; ++i) {
        const Vec3 c = ground + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 10.0f;
        const mf_carve carve = {{c.x, c.y, c.z}, 1.0f + rng.next() * 2.0f};
        EXPECT(mf_carve_add(ctx, &carve) == MF_OK);
    }
    for (std::thread& t : workers)
        t.join();
    EXPECT(mismatches[0] == 0 && mismatches[1] == 0);

    // The clone outlives the original's changes and needs nothing from it.
    mf_carve_clear(ctx);
    EXPECT(meshVertexCount(clone, params) == expected);
    mf_destroy(clone);

    EXPECT(mf_clone(nullptr, &clone) == MF_ERROR_INVALID_ARGUMENT && clone == nullptr);
    EXPECT(mf_clone(ctx, nullptr) == MF_ERROR_INVALID_ARGUMENT);
}

mf_fold makeFold(mf_fold_op op, Vec3 v = {0.0f, 0.0f, 0.0f}, float k = 0.0f)
{
    mf_fold f{};
    f.op = op;
    f.v[0] = v.x;
    f.v[1] = v.y;
    f.v[2] = v.z;
    f.k = k;
    return f;
}

std::string fractalSource(const mf_context* ctx)
{
    uint32_t length = 0;
    mf_fractal_source(ctx, nullptr, 0, &length);
    std::string text(length + 1, '\0');
    if (mf_fractal_source(ctx, text.data(), length + 1, &length) != MF_OK)
        return {};
    text.resize(length);
    return text;
}

bool near(float a, float b)
{
    return std::fabs(a - b) < 1e-3f * std::max(1.0f, std::fabs(b));
}

// Like conservativeViolations, but for points near a fractal's surface, and
// ignoring points nearer it than float rounding resolves (|d| < 1 mm), where
// sign flips are noise rather than a broken bound.
int fractalViolations(const mf_context* ctx, float reach, int wanted, Rng& rng, int& probes)
{
    int violations = 0;
    probes = 0;
    for (int i = 0; i < 200 * wanted && probes < wanted; ++i) {
        const Vec3 p = Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * reach;
        const float d = sde(ctx, p);
        if (std::fabs(d) > 0.03f * reach || std::fabs(d) < 0.001f)
            continue;
        ++probes;
        for (int j = 0; j < 16; ++j) {
            const float dq = sde(ctx, p + rng.direction() * (std::fabs(d) * 0.999f * rng.next()));
            if ((d > 0.0f && dq < 0.0f) || (d < 0.0f && dq > 0.0f)) {
                ++violations;
                break;
            }
        }
    }
    return violations;
}

// The number of count random points within half of c where
// mf_sde_eval_batch differs at all from mf_sde_eval. Fractals evaluate in
// batches, so this is what keeps them running the same steps.
int batchMismatches(const mf_context* ctx, Vec3 c, float half, int count, Rng& rng)
{
    std::vector<float> positions(3 * static_cast<size_t>(count)), batch(count);
    for (float& x : positions)
        x = rng.signedNext() * half;
    for (int i = 0; i < count; ++i) {
        positions[3 * i] += c.x;
        positions[3 * i + 1] += c.y;
        positions[3 * i + 2] += c.z;
    }
    if (mf_sde_eval_batch(ctx, positions.data(), static_cast<uint32_t>(count), batch.data()) != MF_OK)
        return count;
    int mismatches = 0;
    for (int i = 0; i < count; ++i) {
        const float single = mf_sde_eval(ctx, positions[3 * i], positions[3 * i + 1], positions[3 * i + 2]);
        mismatches += std::memcmp(&single, &batch[i], sizeof(float)) != 0;
    }
    return mismatches;
}

void testFractals(mf_context* ctx)
{
    const Vec3 planetProbe{0.0f, 2550.0f, 0.0f};
    const float planetValue = sde(ctx, planetProbe);
    mf_fractal_view view{};
    EXPECT(mf_get_fractal(ctx, &view) == MF_OK && view.step_count == 0);

    // A lone sphere, no folds: exact distances, scaled into metres.
    mf_fractal_params params = {{0.0f, 0.0f, 0.0f}, 10.0f, 0.0f, 1.0f, 0, 0, 0};
    const mf_fold sphere = makeFold(MF_SHAPE_SPHERE, {1.0f, 0.0f, 0.0f}, 2.0f);
    EXPECT(mf_set_fractal(ctx, &params, &sphere, 1) == MF_OK);
    EXPECT(near(sde(ctx, {10.0f, 0.0f, 0.0f}), -20.0f));
    EXPECT(near(sde(ctx, {10.0f, 50.0f, 0.0f}), 30.0f));
    // The bound clips the fractal, and far outside it gives the distance to it.
    params.bound_radius = 15.0f;
    EXPECT(mf_set_fractal(ctx, &params, &sphere, 1) == MF_OK);
    EXPECT(near(sde(ctx, {10.0f, 0.0f, 0.0f}), -5.0f));
    EXPECT(near(sde(ctx, {0.0f, 1000.0f, 0.0f}), 985.0f));

    // Head steps run once, loop steps repeat, tail steps run after: the head
    // moves the sphere to x = -5, and three doublings shrink radius 8 to 1.
    params = {{0.0f, 0.0f, 0.0f}, 1.0f, 0.0f, 1.0f, 3, 1, 1};
    const mf_fold program[3] = {makeFold(MF_FOLD_SCALE_TRANSLATE, {5.0f, 0.0f, 0.0f}, 1.0f),
                                makeFold(MF_FOLD_SCALE_TRANSLATE, {0.0f, 0.0f, 0.0f}, 2.0f),
                                makeFold(MF_SHAPE_SPHERE, {0.0f, 0.0f, 0.0f}, 8.0f)};
    EXPECT(mf_set_fractal(ctx, &params, program, 3) == MF_OK);
    EXPECT(near(sde(ctx, {-5.0f, 0.0f, 0.0f}), -1.0f));
    EXPECT(near(sde(ctx, {-5.0f, 3.0f, 0.0f}), 2.0f));

    // Rotations turn space: a quarter turn about z brings +y onto +x.
    params = {{0.0f, 0.0f, 0.0f}, 1.0f, 0.0f, 1.0f, 0, 0, 0};
    const mf_fold turned[2] = {makeFold(MF_FOLD_ROTATE_Z, {}, 3.14159265f / 2.0f),
                               makeFold(MF_SHAPE_SPHERE, {1.0f, 0.0f, 0.0f}, 0.5f)};
    EXPECT(mf_set_fractal(ctx, &params, turned, 2) == MF_OK);
    EXPECT(near(sde(ctx, {0.0f, 1.0f, 0.0f}), -0.5f));

    // Repeat folds tile space with copies of the sphere at the origin.
    const mf_fold tiled[2] = {makeFold(MF_FOLD_REPEAT, {4.0f, 4.0f, 4.0f}),
                              makeFold(MF_SHAPE_SPHERE, {0.0f, 0.0f, 0.0f}, 1.0f)};
    EXPECT(mf_set_fractal(ctx, &params, tiled, 2) == MF_OK);
    EXPECT(near(sde(ctx, {8.0f, -4.0f, 12.0f}), -1.0f));
    EXPECT(near(sde(ctx, {2.0f, 0.0f, 0.0f}), 1.0f));

    // Bad input is rejected and leaves the world as it was.
    const float tiledValue = sde(ctx, {2.0f, 0.0f, 0.0f});
    mf_fold bad[2] = {makeFold(MF_FOLD_SPHERE), sphere};
    bad[0].u[0] = 1.0f;
    bad[0].u[1] = 0.5f; // minimum radius above the fixed one
    EXPECT(mf_set_fractal(ctx, &params, bad, 2) == MF_ERROR_INVALID_ARGUMENT);
    bad[0] = makeFold(static_cast<mf_fold_op>(99));
    EXPECT(mf_set_fractal(ctx, &params, bad, 2) == MF_ERROR_INVALID_ARGUMENT);
    bad[0] = makeFold(MF_FOLD_SCALE_TRANSLATE, {}, 0.0f);
    EXPECT(mf_set_fractal(ctx, &params, bad, 2) == MF_ERROR_INVALID_ARGUMENT);
    bad[0] = makeFold(MF_FOLD_PLANE, {}, 1.0f); // zero normal
    EXPECT(mf_set_fractal(ctx, &params, bad, 2) == MF_ERROR_INVALID_ARGUMENT);
    bad[0] = makeFold(MF_FOLD_ABS, {NAN, 0.0f, 0.0f});
    EXPECT(mf_set_fractal(ctx, &params, bad, 2) == MF_ERROR_INVALID_ARGUMENT);
    const mf_fold noShape = makeFold(MF_FOLD_ABS);
    EXPECT(mf_set_fractal(ctx, &params, &noShape, 1) == MF_ERROR_INVALID_ARGUMENT);
    mf_fractal_params badParams = params;
    badParams.head_count = 2;
    badParams.loop_count = 1; // past the end
    EXPECT(mf_set_fractal(ctx, &badParams, tiled, 2) == MF_ERROR_INVALID_ARGUMENT);
    badParams = params;
    badParams.step_scale = 0.0f;
    EXPECT(mf_set_fractal(ctx, &badParams, tiled, 2) == MF_ERROR_INVALID_ARGUMENT);
    badParams = params;
    badParams.scale = -1.0f;
    EXPECT(mf_set_fractal(ctx, &badParams, tiled, 2) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_set_fractal(ctx, &params, tiled, MF_MAX_FRACTAL_STEPS + 1) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(sde(ctx, {2.0f, 0.0f, 0.0f}) == tiledValue);

    // Batches run every op exactly as single points do.
    {
        mf_fold everyOp[16] = {makeFold(MF_FOLD_ROTATE_X, {}, 0.3f),
                               makeFold(MF_FOLD_ABS, {0.1f, 0.0f, -0.2f}),
                               makeFold(MF_FOLD_PLANE, {1.0f, 1.0f, 0.0f}, 0.2f),
                               makeFold(MF_FOLD_BOX, {1.0f, 0.8f, 1.2f}),
                               makeFold(MF_FOLD_SPHERE),
                               makeFold(MF_FOLD_MENGER),
                               makeFold(MF_FOLD_SIERPINSKI),
                               makeFold(MF_FOLD_ROTATE_Y, {}, 0.5f),
                               makeFold(MF_FOLD_ROTATE_Z, {}, 0.7f),
                               makeFold(MF_FOLD_SCALE_ORIGIN, {}, 1.8f),
                               makeFold(MF_FOLD_SCALE_TRANSLATE, {-0.5f, 0.2f, 0.1f}, -1.1f),
                               makeFold(MF_FOLD_REPEAT, {3.0f, 0.0f, 3.0f}),
                               makeFold(MF_SHAPE_SPHERE, {0.2f, 0.0f, 0.0f}, 0.5f),
                               makeFold(MF_SHAPE_BOX, {0.0f, 0.1f, 0.0f}),
                               makeFold(MF_SHAPE_TETRAHEDRON, {}, 0.7f),
                               makeFold(MF_SHAPE_SPHERE, {}, 0.1f)};
        everyOp[4].u[0] = 0.5f;
        everyOp[4].u[1] = 1.0f;
        everyOp[13].u[0] = everyOp[13].u[1] = everyOp[13].u[2] = 0.6f;
        mf_fractal_params everyOpParams = {{1.0f, -2.0f, 0.5f}, 3.0f, 40.0f, 0.9f, 6, 1, 10};
        EXPECT(mf_set_fractal(ctx, &everyOpParams, everyOp, 16) == MF_OK);
        Rng rng;
        EXPECT(batchMismatches(ctx, {1.0f, -2.0f, 0.5f}, 50.0f, 1000, rng) == 0); // some beyond the bound
    }

    // Presets report their size, and fail cleanly when the buffer is short.
    const float center[3] = {0.0f, 0.0f, 0.0f};
    uint32_t count = 0;
    EXPECT(mf_fractal_preset(MF_FRACTAL_MANDELBOX, center, 1000.0f, &params, nullptr, 0, &count) == MF_ERROR_CAPACITY);
    EXPECT(count == 4);
    EXPECT(mf_fractal_preset(MF_FRACTAL_PRESET_COUNT, center, 1000.0f, &params, nullptr, 0, &count)
           == MF_ERROR_INVALID_ARGUMENT);

    // Every preset: rays from outside land inside its bound, its distance is
    // a conservative bound, boxes are classified safely, and it meshes.
    for (uint32_t id = 0; id < MF_FRACTAL_PRESET_COUNT; ++id) {
        mf_fold steps[MF_MAX_FRACTAL_STEPS];
        EXPECT(mf_fractal_preset(id, center, 1000.0f, &params, steps, MF_MAX_FRACTAL_STEPS, &count) == MF_OK);
        EXPECT(mf_set_fractal(ctx, &params, steps, count) == MF_OK);
        Rng rng;
        std::vector<Vec3> hits;
        for (int i = 0; i < 64; ++i) {
            const Vec3 dir = rng.direction();
            const Vec3 from = dir * 3000.0f;
            const Vec3 toward = dir * -1.0f;
            float t = 0.0f;
            if (mf_raycast(ctx, &from.x, &toward.x, 6000.0f, &t))
                hits.push_back(from + toward * t);
        }
        float reach = 0.0f;
        for (const Vec3& h : hits)
            reach = std::max(reach, std::sqrt(dot(h, h)));
        EXPECT(hits.size() > 16);
        EXPECT(reach <= 1001.0f);

        int probes = 0;
        const int violations = fractalViolations(ctx, std::max(reach, 100.0f), 1000, rng, probes);
        int decided = 0;
        const int wrong = hits.empty() ? 0 : wrongBoxes(ctx, hits.data(), static_cast<int>(hits.size()), 50.0f, 300, rng, decided);
        if (violations || wrong)
            std::printf("fractal preset %u: %d of %d probes break the bound, %d of %d decided boxes wrong\n", id,
                        violations, probes, wrong, decided);
        EXPECT(probes > 500);
        EXPECT(violations == 0);
        EXPECT(wrong == 0);
        EXPECT(decided > 30);
        EXPECT(batchMismatches(ctx, {0.0f, 0.0f, 0.0f}, 1100.0f, 500, rng) == 0);
        if (!hits.empty())
            EXPECT(batchMismatches(ctx, hits[0], 20.0f, 500, rng) == 0);

        if (!hits.empty()) {
            const Vec3 h = hits[0];
            const mf_mesh_params mp = {{h.x - 8.0f, h.y - 8.0f, h.z - 8.0f}, 0.5f, {32, 32, 32}};
            mf_mesh* mesh = nullptr;
            mf_mesh_data data{};
            EXPECT(mf_mesh_region(ctx, &mp, &mesh) == MF_OK && mf_mesh_get(mesh, &data) == MF_OK);
            EXPECT(data.vertex_count > 0);
            int offSurface = 0;
            for (uint32_t v = 0; v < data.vertex_count; ++v)
                offSurface += std::fabs(sde(ctx, {data.positions[3 * v], data.positions[3 * v + 1],
                                                  data.positions[3 * v + 2]})) > 0.5f;
            EXPECT(offSurface == 0);
            mf_mesh_destroy(mesh);
        }
    }

    // Carves apply on top of a fractal, and clones keep it.
    EXPECT(mf_fractal_preset(MF_FRACTAL_MANDELBOX, center, 1000.0f, &params, nullptr, 0, &count) == MF_ERROR_CAPACITY);
    mf_fold steps[MF_MAX_FRACTAL_STEPS];
    EXPECT(mf_fractal_preset(MF_FRACTAL_MANDELBOX, center, 1000.0f, &params, steps, count, &count) == MF_OK);
    EXPECT(mf_set_fractal(ctx, &params, steps, count) == MF_OK);
    const Vec3 down = normalize({-0.3f, -1.0f, -0.2f}); // off-axis: along an axis it grazes an edge
    const Vec3 from = down * -3000.0f;
    float t = 0.0f;
    EXPECT(mf_raycast(ctx, &from.x, &down.x, 6000.0f, &t));
    const Vec3 hit = from + down * t;
    Vec3 inside = hit;
    Rng rng;
    for (int i = 0; i < 10000 && !(sde(ctx, inside) < 0.0f); ++i) // walls can be thin: look around for rock
        inside = hit + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 5.0f;
    EXPECT(sde(ctx, inside) < 0.0f);
    const mf_carve dig = makeCarve(inside, 5.0f, MF_CARVE_SUBTRACT);
    EXPECT(mf_carve_add(ctx, &dig) == MF_OK);
    EXPECT(sde(ctx, inside) > 0.0f);
    EXPECT(batchMismatches(ctx, inside, 10.0f, 300, rng) == 0);
    mf_context* clone = nullptr;
    EXPECT(mf_clone(ctx, &clone) == MF_OK);
    EXPECT(sde(clone, inside + Vec3{0.0f, -20.0f, 0.0f}) == sde(ctx, inside + Vec3{0.0f, -20.0f, 0.0f}));
    mf_destroy(clone);
    mf_carve_clear(ctx);

    // Generated source bakes the prepared steps into calls, looping like the
    // interpreter. (CTest compiles it for every preset and shader target.)
    std::string source = fractalSource(ctx);
    EXPECT(source.find("for (uint n = 0u; n < 16u; n++)") != std::string::npos);
    EXPECT(source.find("z = sdeFoldBox(z, float3(1.0f, 1.0f, 1.0f));") != std::string::npos);
    EXPECT(source.find("z = sdeFoldSphere(z, 0.49999997f, 1.0f);") != std::string::npos); // sqrt(0.5) squared
    EXPECT(source.find("z = sdeFoldScaleOrigin(z, 2.0f, origin);") != std::string::npos);
    EXPECT(source.find("z = sdeShapeBox(z, float3(0.0f, 0.0f, 0.0f), float3(6.0f, 6.0f, 6.0f));")
           != std::string::npos);
    // ...stopping for detail, and blending the coarse level's shape in.
    EXPECT(source.find("if (sdeFractalStops(z, detail) == 1u)") != std::string::npos);
    EXPECT(source.find("coarse = sdeShapeBox(coarse, float3(0.0f, 0.0f, 0.0f), float3(6.0f, 6.0f, 6.0f));")
           != std::string::npos);
    EXPECT(source.find("return sdeFractalBlend(coarse.d, z.d, coarseW, fineW, detail);") != std::string::npos);
    // Orbit traps run the same steps, a trap taken after each pass.
    const size_t trapAt = source.find("SDE_FN SdeOrbitTrap sdeFractalTrap(SdeFractal fractal, float3 origin, float detail)");
    EXPECT(trapAt != std::string::npos);
    EXPECT(source.find("z = sdeFoldScaleOrigin(z, 2.0f, origin);", trapAt) != std::string::npos);
    EXPECT(source.find("trap = sdeOrbitTrapAdd(trap, z, float(passes));", trapAt) != std::string::npos);
    EXPECT(source.find("return sdeOrbitTrapBlend(trap, fine, sdeFractalBlendWeight(coarseW, z.w, detail));", trapAt)
           != std::string::npos);
    uint32_t length = 0;
    char tiny[8] = "intact";
    EXPECT(mf_fractal_source(ctx, tiny, sizeof(tiny), &length) == MF_ERROR_CAPACITY);
    EXPECT(length == source.size() && std::string(tiny) == "intact");
    EXPECT(mf_fractal_source(ctx, nullptr, 0, &length) == MF_ERROR_CAPACITY);
    EXPECT(mf_fractal_source(ctx, nullptr, 0, nullptr) == MF_ERROR_INVALID_ARGUMENT);

    // Zero steps go back to the planet.
    EXPECT(mf_set_fractal(ctx, nullptr, nullptr, 0) == MF_OK);
    EXPECT(sde(ctx, planetProbe) == planetValue);
    EXPECT(mf_get_fractal(ctx, &view) == MF_OK && view.step_count == 0);
    EXPECT(fractalSource(ctx).find("return 1.0e20f;") != std::string::npos);
    EXPECT(fractalSource(ctx).find("return sdeOrbitTrapStart();") != std::string::npos);
}

// Fractals combined with the planet: a 100 m sphere fractal centred on the
// ground. Without a blend each op is exactly the min or max of the two
// worlds' distances; with one, joins round off and stay conservative.
void testCombine(mf_context* ctx)
{
    Vec3 ground;
    EXPECT(surfacePoint(ctx, {0.0f, 1.0f, 0.0f}, ground));
    mf_context* planetOnly = nullptr;
    mf_context* fractalOnly = nullptr;
    EXPECT(mf_clone(ctx, &planetOnly) == MF_OK && mf_clone(ctx, &fractalOnly) == MF_OK);
    if (!planetOnly || !fractalOnly)
        return;
    const mf_fold sphere = makeFold(MF_SHAPE_SPHERE, {}, 1.0f);
    mf_fractal_params params = {{ground.x, ground.y, ground.z}, 100.0f, 0.0f, 1.0f, 0, 0, 0, MF_COMBINE_REPLACE, 0.0f};
    EXPECT(mf_set_fractal(fractalOnly, &params, &sphere, 1) == MF_OK);

    Rng rng;
    for (uint32_t op : {MF_COMBINE_UNION, MF_COMBINE_SUBTRACT, MF_COMBINE_INTERSECT}) {
        params.combine = op;
        params.blend = 0.0f;
        EXPECT(mf_set_fractal(ctx, &params, &sphere, 1) == MF_OK);
        int wrong = 0;
        for (int i = 0; i < 500; ++i) {
            const Vec3 p = ground + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 150.0f;
            const float a = sde(planetOnly, p), b = sde(fractalOnly, p);
            const float expected = op == MF_COMBINE_UNION      ? std::min(a, b)
                                 : op == MF_COMBINE_SUBTRACT ? std::max(a, -b)
                                                             : std::max(a, b);
            wrong += sde(ctx, p) != expected;
        }
        EXPECT(wrong == 0);

        // Rounded joins: a union never adds air, and is exact away from the join.
        params.blend = 20.0f;
        EXPECT(mf_set_fractal(ctx, &params, &sphere, 1) == MF_OK);
        int added = 0, inexact = 0;
        for (int i = 0; i < 500 && op == MF_COMBINE_UNION; ++i) {
            const Vec3 p = ground + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 150.0f;
            const float a = sde(planetOnly, p), b = sde(fractalOnly, p), d = sde(ctx, p);
            added += d > std::min(a, b);
            inexact += std::fabs(a - b) >= 20.0f && d != std::min(a, b);
        }
        EXPECT(added == 0 && inexact == 0);
        EXPECT(conservativeViolations(ctx, ground, 150.0f, 300, rng) == 0);
        EXPECT(batchMismatches(ctx, ground, 150.0f, 300, rng) == 0);

        // The join meshes.
        const mf_mesh_params mp = {{ground.x - 8.0f, ground.y + 92.0f, ground.z - 8.0f}, 0.5f, {32, 32, 32}};
        if (op != MF_COMBINE_INTERSECT) // the sphere's top pokes out of the ground only when added
            EXPECT((meshVertexCount(ctx, mp) > 0) == (op == MF_COMBINE_UNION));
    }

    // Bad ops and blends are rejected and leave the world alone.
    const float before = sde(ctx, ground);
    params.combine = MF_COMBINE_INTERSECT + 1;
    EXPECT(mf_set_fractal(ctx, &params, &sphere, 1) == MF_ERROR_INVALID_ARGUMENT);
    params.combine = MF_COMBINE_UNION;
    params.blend = -1.0f;
    EXPECT(mf_set_fractal(ctx, &params, &sphere, 1) == MF_ERROR_INVALID_ARGUMENT);
    params.blend = NAN;
    EXPECT(mf_set_fractal(ctx, &params, &sphere, 1) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(sde(ctx, ground) == before);

    EXPECT(mf_set_fractal(ctx, nullptr, nullptr, 0) == MF_OK);
    mf_destroy(planetOnly);
    mf_destroy(fractalOnly);
}

// Whether a and b agree on rock or air, away from the surface (|a| < 1 mm
// is rounding noise).
bool sameSide(float a, float b)
{
    return std::fabs(a) < 0.001f || (a < 0.0f) == (b < 0.0f);
}

// How far from center a ray cast at it from `from` metres out lands, or -1
// on a miss. Hits count within a distance that grows with the ray's length,
// so compare short rays.
float landing(const mf_context* ctx, Vec3 center, Vec3 dir, float from = 6000.0f)
{
    const Vec3 origin = center + dir * from;
    const Vec3 toward = dir * -1.0f;
    float t = 0.0f;
    if (!mf_raycast(ctx, &origin.x, &toward.x, from, &t))
        return -1.0f;
    return from - t;
}

// Detail by distance, on a 1 km Menger sponge: its loop triples w every
// pass, so blended levels change smoothly with detail, and each coarser
// level only adds rock.
void testDetail(mf_context* ctx)
{
    const float center[3] = {0.0f, 0.0f, 0.0f};
    mf_fractal_params params;
    mf_fold steps[MF_MAX_FRACTAL_STEPS];
    uint32_t count = 0;
    EXPECT(mf_fractal_preset(MF_FRACTAL_MENGER, center, 1000.0f, &params, steps, MF_MAX_FRACTAL_STEPS, &count)
           == MF_OK);
    EXPECT(mf_set_fractal(ctx, &params, steps, count) == MF_OK);
    Rng rng;
    std::vector<Vec3> near;
    while (near.size() < 300) {
        const Vec3 p = Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 600.0f;
        const float d = sde(ctx, p);
        if (std::fabs(d) < 20.0f && std::fabs(d) > 0.001f)
            near.push_back(p);
    }

    // Detail 0 is full detail, and batches match single points exactly.
    int differ = 0;
    for (const Vec3& p : near)
        differ += mf_sde_eval_detail(ctx, p.x, p.y, p.z, 0.0f) != sde(ctx, p);
    EXPECT(differ == 0);
    const auto batchDiffers = [&](float detail) {
        std::vector<float> batch(near.size());
        if (mf_sde_eval_batch_detail(ctx, &near[0].x, static_cast<uint32_t>(near.size()), detail, batch.data())
            != MF_OK)
            return static_cast<int>(near.size());
        int n = 0;
        for (size_t i = 0; i < near.size(); ++i) {
            const float single = mf_sde_eval_detail(ctx, near[i].x, near[i].y, near[i].z, detail);
            n += std::memcmp(&single, &batch[i], sizeof(float)) != 0;
        }
        return n;
    };
    EXPECT(batchDiffers(0.7f) == 0);
    EXPECT(batchDiffers(25.0f) == 0);

    // Sweeping detail 2% at a time through about six levels, the estimate
    // never jumps: no step changes it by more than a small part of its
    // whole range over the sweep.
    int jumps = 0;
    for (size_t i = 0; i < 60; ++i) {
        const Vec3 p = near[i];
        float prev = mf_sde_eval_detail(ctx, p.x, p.y, p.z, 0.05f);
        float lo = prev, hi = prev, maxStep = 0.0f;
        for (float detail = 0.05f * 1.02f; detail < 150.0f; detail *= 1.02f) {
            const float d = mf_sde_eval_detail(ctx, p.x, p.y, p.z, detail);
            maxStep = std::max(maxStep, std::fabs(d - prev));
            lo = std::min(lo, d);
            hi = std::max(hi, d);
            prev = d;
        }
        jumps += maxStep > 0.12f * (hi - lo) + 1e-3f;
    }
    EXPECT(jumps == 0);

    // Coarser levels of the sponge only fill holes in: rock stays rock.
    int lostRock = 0, changed = 0;
    for (const Vec3& p : near) {
        const float coarse = mf_sde_eval_detail(ctx, p.x, p.y, p.z, 30.0f);
        changed += coarse != sde(ctx, p);
        if (sde(ctx, p) < -0.001f)
            lostRock += coarse > 0.0f;
    }
    EXPECT(lostRock == 0 && changed > 200);

    // At a fixed detail the estimate is still conservative.
    int violations = 0;
    for (const Vec3& p : near) {
        const float d = mf_sde_eval_detail(ctx, p.x, p.y, p.z, 2.0f);
        if (std::fabs(d) < 0.001f)
            continue;
        for (int j = 0; j < 16; ++j) {
            const Vec3 q = p + rng.direction() * (std::fabs(d) * 0.999f * rng.next());
            const float dq = mf_sde_eval_detail(ctx, q.x, q.y, q.z, 2.0f);
            violations += (d > 0.0f && dq < 0.0f) || (d < 0.0f && dq > 0.0f);
        }
    }
    EXPECT(violations == 0);

    // Regions pass detail to every copy, in batches too.
    params.regions = {};
    mf_default_region_params(&params.regions);
    params.regions.size = 400.0f;
    params.regions.transition = 15.0f;
    params.regions.rotation = 1.0f;
    EXPECT(mf_set_fractal(ctx, &params, steps, count) == MF_OK);
    EXPECT(batchDiffers(0.7f) == 0);
    params.regions = {};
    EXPECT(mf_set_fractal(ctx, &params, steps, count) == MF_OK);

    // The mesher meshes at a detail, and rejects bad ones.
    const Vec3 at = near[0];
    mf_mesh_params mp = {{at.x - 8.0f, at.y - 8.0f, at.z - 8.0f}, 0.5f, {32, 32, 32}, 0, 0.5f};
    EXPECT(meshVertexCount(ctx, mp) > 0);
    mf_mesh* mesh = nullptr;
    for (float bad : {-1.0f, NAN, INFINITY}) {
        mp.detail = bad;
        EXPECT(mf_mesh_region(ctx, &mp, &mesh) == MF_ERROR_INVALID_ARGUMENT && !mesh);
    }
    float out = 0.0f;
    EXPECT(mf_sde_eval_batch_detail(ctx, &at.x, 1, -1.0f, &out) == MF_ERROR_INVALID_ARGUMENT);

    EXPECT(mf_set_fractal(ctx, nullptr, nullptr, 0) == MF_OK);
}

// Regions: a sphere fractal 60 m above the planet's peaks, so fractal
// regions are raised plateaus; or a box, so turned copies differ. Each
// region is its own world, joined across bands, and the estimate stays
// conservative everywhere.
// Rays cast by mf_raycast, which keeps track of its region along the way,
// against the same rays marched one mf_sde_eval at a time: how many land
// apart. They should land at the same point.
int walkMismatches(const mf_context* ctx, Vec3 c, float half, int count, Rng& rng)
{
    int mismatches = 0;
    for (int i = 0; i < count; ++i) {
        const Vec3 o = c + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * half;
        const Vec3 dir = normalize(rng.direction());
        float cast = -1.0f;
        if (!mf_raycast(ctx, &o.x, &dir.x, 3000.0f, &cast))
            cast = -1.0f;
        float marched = -1.0f;
        float t = 0.0f;
        for (int k = 0; k < 1024 && t <= 3000.0f; ++k) {
            const float dist = sde(ctx, o + dir * t);
            if (dist < 0.0004f * t + 0.001f) {
                marched = t;
                break;
            }
            t += dist;
        }
        mismatches += std::fabs(cast - marched) > 1e-3f;
    }
    return mismatches;
}

void testRegionsOn(mf_context* ctx)
{
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    const Vec3 center{planet.center[0], planet.center[1], planet.center[2]};
    const float plateau = planet.radius + planet.amplitude + 60.0f;
    mf_context* planetOnly = nullptr;
    mf_context* fractalOnly = nullptr;
    EXPECT(mf_clone(ctx, &planetOnly) == MF_OK && mf_clone(ctx, &fractalOnly) == MF_OK);
    if (!planetOnly || !fractalOnly)
        return;
    const mf_fold sphere = makeFold(MF_SHAPE_SPHERE, {}, 1.0f);
    mf_fractal_params params = {{center.x, center.y, center.z}, plateau, 0.0f, 1.0f, 0, 0, 0, MF_COMBINE_REPLACE, 0.0f};
    EXPECT(mf_set_fractal(fractalOnly, &params, &sphere, 1) == MF_OK);

    mf_region_params defaults;
    mf_default_region_params(&defaults);
    params.regions = defaults;
    EXPECT(defaults.enabled == 1 && mf_set_fractal(ctx, &params, &sphere, 1) == MF_OK);
    params.regions.size = 1000.0f;
    params.regions.transition = 30.0f;
    Rng rng;
    const auto nearGround = [&] {
        return center + rng.direction() * (planet.radius + 60.0f)
             + Vec3{rng.signedNext(), rng.signedNext(), rng.signedNext()} * 150.0f;
    };

    // All planet or all fractal: the world is the same as without regions,
    // though bands may shorten steps.
    for (float fraction : {0.0f, 1.0f}) {
        params.regions.fraction = fraction;
        EXPECT(mf_set_fractal(ctx, &params, &sphere, 1) == MF_OK);
        const mf_context* same = fraction == 0.0f ? planetOnly : fractalOnly;
        int wrong = 0;
        for (int i = 0; i < 400; ++i) {
            const Vec3 p = nearGround();
            const float d = sde(ctx, p), expected = sde(same, p);
            wrong += !sameSide(expected, d) || std::fabs(d) > std::fabs(expected) * 1.0001f + 1e-4f;
        }
        EXPECT(wrong == 0);
        int far = 0;
        for (int i = 0; i < 50; ++i) {
            const Vec3 dir = rng.direction();
            far += std::fabs(landing(ctx, center, dir, plateau + 100.0f) - landing(same, center, dir, plateau + 100.0f))
                 > 0.1f;
        }
        EXPECT(far == 0);
    }

    // Half and half: rays from space land on both kinds of ground; both
    // estimates are conservative, near the ground and bands included; and
    // batches are identical. Then the same with copies turned, scaled and
    // anchored at their sites, and combined with the planet.
    params.regions.fraction = 0.5f;
    EXPECT(mf_set_fractal(ctx, &params, &sphere, 1) == MF_OK);
    int onPlanet = 0, onPlateau = 0;
    for (int i = 0; i < 200; ++i) {
        const float r = landing(ctx, center, rng.direction());
        onPlanet += r > 0.0f && r < planet.radius + planet.amplitude;
        onPlateau += std::fabs(r - plateau) < 0.1f;
    }
    EXPECT(onPlanet > 20 && onPlateau > 20);

    // A box a little off centre, just poking out of the ground.
    mf_fold boxSteps[1] = {makeFold(MF_SHAPE_BOX, {0.04f, 0.0f, 0.0f})};
    boxSteps[0].u[0] = 1.1f;
    boxSteps[0].u[1] = 1.06f;
    boxSteps[0].u[2] = 1.08f;
    mf_fractal_params turned = params;
    turned.scale = planet.radius;
    turned.regions.rotation = 1.0f;
    turned.regions.scale_range = 0.1f;
    mf_fractal_params sited = params; // copies on the ground
    sited.center[1] += planet.radius;
    sited.scale = 400.0f;
    sited.bound_radius = 400.0f;
    sited.combine = MF_COMBINE_UNION;
    sited.regions.anchor = MF_REGION_ANCHOR_SITE;
    sited.regions.rotation = 1.0f;
    sited.regions.scale_range = 0.5f;
    // Each with bands, then with sharp borders (transition 0).
    for (const mf_fractal_params* config : {&params, &turned, &sited}) {
        const mf_fold* steps = config == &params ? &sphere : boxSteps;
        for (float transition : {config->regions.transition, 0.0f}) {
            mf_fractal_params set = *config;
            set.regions.transition = transition;
            EXPECT(mf_set_fractal(ctx, &set, steps, 1) == MF_OK);
            for (int i = 0; i < 6; ++i) {
                const Vec3 c = nearGround();
                EXPECT(conservativeViolations(ctx, c, 150.0f, 300, rng) == 0);
                EXPECT(batchMismatches(ctx, c, 150.0f, 300, rng) == 0);
                EXPECT(walkMismatches(ctx, c, 150.0f, 40, rng) == 0);
            }
            // Around the planet's base radius, where the planet's distance
            // switches bounds (see testPlanetBaseRadius).
            for (int i = 0; i < 6; ++i)
                EXPECT(conservativeViolations(ctx, center + rng.direction() * planet.radius, 20.0f, 500, rng) == 0);
        }
    }

    // Sharp borders: away from its walls, each region is exactly its own
    // world, so rays from space land on the planet or the plateau (within
    // the hit threshold, 1.4 m out there), and on both; only the few that
    // meet a wall's side land between.
    mf_fractal_params sharp = params;
    sharp.regions.transition = 0.0f;
    EXPECT(mf_set_fractal(ctx, &sharp, &sphere, 1) == MF_OK);
    int sharpPlanet = 0, sharpPlateau = 0, between = 0;
    for (int i = 0; i < 200; ++i) {
        const Vec3 dir = rng.direction();
        const float r = landing(ctx, center, dir);
        const bool planetGround = std::fabs(r - landing(planetOnly, center, dir)) < 2.0f;
        const bool plateauGround = std::fabs(r - plateau) < 2.0f;
        sharpPlanet += planetGround;
        sharpPlateau += plateauGround;
        between += !planetGround && !plateauGround;
    }
    EXPECT(sharpPlanet > 20 && sharpPlateau > 20 && between < 10);

    // Turned copies differ from the unturned box, and from region to region.
    mf_context* unturned = nullptr;
    EXPECT(mf_clone(ctx, &unturned) == MF_OK);
    mf_fractal_params plainBox = turned;
    plainBox.regions.rotation = 0.0f;
    plainBox.regions.scale_range = 0.0f;
    turned.regions.fraction = plainBox.regions.fraction = 1.0f;
    EXPECT(unturned && mf_set_fractal(unturned, &plainBox, boxSteps, 1) == MF_OK);
    EXPECT(mf_set_fractal(ctx, &turned, boxSteps, 1) == MF_OK);
    int differ = 0;
    for (int i = 0; i < 100 && unturned; ++i) {
        const Vec3 dir = rng.direction();
        differ += std::fabs(landing(ctx, center, dir) - landing(unturned, center, dir)) > 1.0f;
    }
    EXPECT(differ > 70);
    mf_destroy(unturned);

    // Copies anchored at their sites stand on the ground, one per region:
    // rays land on some of them, within a box's reach above the peaks.
    mf_fractal_params standing = sited;
    standing.regions.fraction = 1.0f;
    standing.regions.scale_range = 0.0f;
    EXPECT(mf_set_fractal(ctx, &standing, boxSteps, 1) == MF_OK);
    int onBoxes = 0, tooHigh = 0;
    for (int i = 0; i < 300; ++i) {
        const float r = landing(ctx, center, rng.direction());
        onBoxes += r > planet.radius + planet.amplitude + 1.0f;
        tooHigh += r > planet.radius + 400.0f * 1.9f; // the box's corner reaches 1.88
    }
    EXPECT(onBoxes > 10 && tooHigh == 0);

    // Region worlds mesh.
    EXPECT(mf_set_fractal(ctx, &params, &sphere, 1) == MF_OK);
    Vec3 hit;
    EXPECT(surfacePoint(ctx, normalize({0.3f, 1.0f, 0.2f}), hit));
    const mf_mesh_params mp = {{hit.x - 8.0f, hit.y - 8.0f, hit.z - 8.0f}, 0.5f, {32, 32, 32}};
    EXPECT(meshVertexCount(ctx, mp) > 0);

    // Bad region settings are rejected and leave the world alone.
    const float before = sde(ctx, hit);
    const auto rejects = [&](auto change) {
        mf_fractal_params bad = params;
        change(bad.regions);
        return mf_set_fractal(ctx, &bad, &sphere, 1) == MF_ERROR_INVALID_ARGUMENT;
    };
    EXPECT(rejects([](mf_region_params& r) { r.enabled = 2; }));
    EXPECT(rejects([](mf_region_params& r) { r.size = 0.0f; }));
    EXPECT(rejects([](mf_region_params& r) { r.fraction = 1.5f; }));
    EXPECT(rejects([](mf_region_params& r) { r.fraction = NAN; }));
    EXPECT(rejects([](mf_region_params& r) { r.transition = -1.0f; }));
    EXPECT(rejects([](mf_region_params& r) { r.jitter = 0.5f; }));
    EXPECT(rejects([](mf_region_params& r) { r.anchor = 2; }));
    EXPECT(rejects([](mf_region_params& r) { r.rotation = 1.5f; }));
    EXPECT(rejects([](mf_region_params& r) { r.scale_range = -1.0f; }));
    EXPECT(!rejects([](mf_region_params& r) { r.transition = 110.0f; })); // margin 0.112 at jitter 0.3
    EXPECT(rejects([](mf_region_params& r) { r.transition = 115.0f; }));
    EXPECT(!rejects([](mf_region_params& r) { r.enabled = 0; r.size = NAN; })); // ignored when off
    EXPECT(mf_set_fractal(ctx, &params, &sphere, 1) == MF_OK);
    EXPECT(sde(ctx, hit) == before);

    EXPECT(mf_set_fractal(ctx, nullptr, nullptr, 0) == MF_OK);
    mf_destroy(planetOnly);
    mf_destroy(fractalOnly);
}

// The region checks' counts were tuned to 1000 m regions on a 2.5 km
// planet, so they run on one whatever the default.
void testRegions(mf_context* ctx)
{
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    // The planet the region checks' counts were tuned on: 2.5 km, 90 m of
    // hills (their plateau and boxes sit just over its peaks).
    mf_planet_params small = planet;
    small.radius = 2500.0f;
    small.amplitude = 90.0f;
    EXPECT(mf_set_planet_params(ctx, &small) == MF_OK);
    testRegionsOn(ctx);
    EXPECT(mf_set_planet_params(ctx, &planet) == MF_OK);
}

// For CTest: writes mf_fractal_source's output for the planet and every
// preset to dir/<world>/fractal_generated.h, where <world> is "planet" or the
// preset id.
bool writeFractalSources(const char* dir)
{
    mf_context* ctx = nullptr;
    if (mf_create(nullptr, &ctx) != MF_OK)
        return false;
    bool ok = true;
    for (int world = -1; world < static_cast<int>(MF_FRACTAL_PRESET_COUNT); ++world) {
        if (world >= 0) {
            mf_fractal_params params;
            mf_fold steps[MF_MAX_FRACTAL_STEPS];
            uint32_t count = 0;
            const float center[3] = {0.0f, 0.0f, 0.0f};
            ok = ok && mf_fractal_preset(static_cast<uint32_t>(world), center, 1000.0f, &params, steps,
                                         MF_MAX_FRACTAL_STEPS, &count) == MF_OK
              && mf_set_fractal(ctx, &params, steps, count) == MF_OK;
        }
        const std::filesystem::path out =
            std::filesystem::path(dir) / (world < 0 ? std::string("planet") : std::to_string(world));
        std::error_code error;
        std::filesystem::create_directories(out, error);
        std::ofstream file(out / "fractal_generated.h", std::ios::binary);
        file << fractalSource(ctx);
        ok = ok && !error && file.good();
    }
    mf_destroy(ctx);
    return ok;
}

void testParams(mf_context* ctx)
{
    mf_planet_params p;
    EXPECT(mf_get_planet_params(ctx, &p) == MF_OK);
    EXPECT(p.radius == 5000.0f);
    const float before = mf_sde_eval(ctx, 0.0f, 5040.0f, 0.0f);

    p.seed += 1;
    EXPECT(mf_set_planet_params(ctx, &p) == MF_OK);
    EXPECT(mf_sde_eval(ctx, 0.0f, 5040.0f, 0.0f) != before);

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

// mf_planet_heights is the noise under the surface: radius plus height along
// a direction lands where a ray straight down hits the bare planet.
void testPlanetHeights(const mf_context* ctx)
{
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    Rng rng;
    for (int i = 0; i < 8; ++i) {
        const Vec3 up = rng.direction();
        Vec3 hit;
        if (!surfacePoint(ctx, up, hit))
            continue;
        const Vec3 rel = hit + Vec3{-planet.center[0], -planet.center[1], -planet.center[2]};
        const Vec3 scaled = up * 3.0f; // not unit: it's normalised for us
        float h = -1.0f;
        EXPECT(mf_planet_heights(ctx, &scaled.x, 1, &h) == MF_OK);
        EXPECT(h >= 0.0f && h <= planet.amplitude);
        EXPECT(std::fabs(std::sqrt(dot(rel, rel)) - (planet.radius + h)) < 0.5f);
    }
    const float zero[3] = {0.0f, 0.0f, 0.0f};
    float h = 0.0f;
    EXPECT(mf_planet_heights(ctx, zero, 1, &h) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_planet_heights(nullptr, zero, 1, &h) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_planet_heights(ctx, nullptr, 0, nullptr) == MF_OK);
}

// A V-shaped valley tilted toward y = 0, so water collects along x = n / 2
// and drains off the low edge.
std::vector<float> valleyTile(uint32_t n, float cell)
{
    std::vector<float> h(size_t(n) * n);
    for (uint32_t y = 0; y < n; ++y)
        for (uint32_t x = 0; x < n; ++x)
            h[size_t(y) * n + x] = (std::fabs(float(x) - float(n / 2)) * 0.3f + float(y) * 0.05f) * cell;
    return h;
}

void testErosion()
{
    mf_erosion_params p;
    mf_default_erosion_params(&p);
    const uint32_t n = 96;
    const size_t cells = size_t(n) * n;
    p.droplets = 20000;
    const std::vector<float> before = valleyTile(n, p.cell_size);

    std::vector<float> a = before, eroded(cells), deposited(cells), flow(cells);
    const mf_erosion_maps maps{eroded.data(), deposited.data(), flow.data()};
    EXPECT(mf_erode_droplets(&p, n, n, a.data(), &maps) == MF_OK);

    // Same seed, same bits; another seed, another result.
    std::vector<float> b = before;
    EXPECT(mf_erode_droplets(&p, n, n, b.data(), nullptr) == MF_OK);
    EXPECT(std::memcmp(a.data(), b.data(), cells * sizeof(float)) == 0);
    b = before;
    p.seed += 1;
    EXPECT(mf_erode_droplets(&p, n, n, b.data(), nullptr) == MF_OK);
    EXPECT(std::memcmp(a.data(), b.data(), cells * sizeof(float)) != 0);
    p.seed -= 1;

    // The maps account for every change, and the border never moves.
    double change = 0.0, sumE = 0.0, sumD = 0.0, worst = 0.0;
    bool finite = true, nonNegative = true, borderFixed = true;
    for (uint32_t y = 0; y < n; ++y) {
        for (uint32_t x = 0; x < n; ++x) {
            const size_t i = size_t(y) * n + x;
            const double d = double(a[i]) - double(before[i]);
            change += d;
            sumE += eroded[i];
            sumD += deposited[i];
            worst = std::max(worst, std::fabs(d - (double(deposited[i]) - double(eroded[i]))));
            finite = finite && std::isfinite(a[i]);
            nonNegative = nonNegative && eroded[i] >= 0.0f && deposited[i] >= 0.0f && flow[i] >= 0.0f;
            if (x == 0 || y == 0 || x == n - 1 || y == n - 1)
                borderFixed = borderFixed && a[i] == before[i];
        }
    }
    EXPECT(finite);
    EXPECT(nonNegative);
    EXPECT(borderFixed);
    EXPECT(worst < 1e-3);
    EXPECT(std::fabs(change - (sumD - sumE)) < 1e-2 * (sumE + 1.0));
    EXPECT(sumE > 0.0);
    EXPECT(sumE >= sumD); // sediment only leaves

    // Water gathers on the valley floor.
    double floorFlow = 0.0, flankFlow = 0.0;
    for (uint32_t y = 8; y < n - 8; ++y) {
        for (uint32_t x = n / 2 - 1; x <= n / 2 + 1; ++x)
            floorFlow += flow[size_t(y) * n + x];
        flankFlow += flow[size_t(y) * n + n / 2 - 24] + flow[size_t(y) * n + n / 2 - 23]
                   + flow[size_t(y) * n + n / 2 + 24];
    }
    // Flank columns carry what runs off the cells above them (about 4.8x
    // less than the floor when this was written).
    EXPECT(floorFlow > 3.0 * flankFlow);

    // Rejects.
    std::vector<float> c = before;
    EXPECT(mf_erode_droplets(nullptr, n, n, c.data(), nullptr) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_erode_droplets(&p, n, n, nullptr, nullptr) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_erode_droplets(&p, 1, n, c.data(), nullptr) == MF_ERROR_INVALID_ARGUMENT);
    mf_erosion_params bad = p;
    bad.inertia = 1.0f;
    EXPECT(mf_erode_droplets(&bad, n, n, c.data(), nullptr) == MF_ERROR_INVALID_ARGUMENT);
    bad = p;
    bad.cell_size = std::nanf("");
    EXPECT(mf_erode_droplets(&bad, n, n, c.data(), nullptr) == MF_ERROR_INVALID_ARGUMENT);
    bad = p;
    bad.max_steps = 0;
    EXPECT(mf_erode_droplets(&bad, n, n, c.data(), nullptr) == MF_ERROR_INVALID_ARGUMENT);
    c[5] = std::nanf("");
    EXPECT(mf_erode_droplets(&p, n, n, c.data(), nullptr) == MF_ERROR_INVALID_ARGUMENT);

    // A dead-flat tile still runs (droplets wander) and stays finite.
    std::vector<float> flat(cells, 10.0f);
    p.droplets = 500;
    EXPECT(mf_erode_droplets(&p, n, n, flat.data(), nullptr) == MF_OK);
    EXPECT(std::all_of(flat.begin(), flat.end(), [](float v) { return std::isfinite(v); }));
}

void testThermal()
{
    mf_thermal_params p;
    mf_default_thermal_params(&p);
    const uint32_t n = 48;
    const size_t cells = size_t(n) * n;

    // A plane under talus never moves, bit for bit.
    std::vector<float> plane(cells);
    for (uint32_t y = 0; y < n; ++y)
        for (uint32_t x = 0; x < n; ++x)
            plane[size_t(y) * n + x] = (float(x) * 0.3f + float(y) * 0.2f) * p.cell_size;
    std::vector<float> a = plane;
    std::vector<float> moved(cells, -1.0f);
    EXPECT(mf_erode_thermal(&p, n, n, a.data(), moved.data()) == MF_OK);
    EXPECT(std::memcmp(a.data(), plane.data(), cells * sizeof(float)) == 0);
    EXPECT(std::all_of(moved.begin(), moved.end(), [](float v) { return v == 0.0f; }));

    // A spike slumps into a cone: its material stays on the tile, the border
    // stays put, and the steepest slope comes down towards talus.
    std::vector<float> spike(cells, 10.0f);
    spike[size_t(n / 2) * n + n / 2] = 200.0f;
    auto steepest = [&](const std::vector<float>& h) {
        float worst = 0.0f;
        for (uint32_t y = 1; y + 2 < n; ++y)
            for (uint32_t x = 1; x + 2 < n; ++x) {
                const size_t i = size_t(y) * n + x;
                worst = std::max({worst, std::fabs(h[i] - h[i + 1]), std::fabs(h[i] - h[i + n])});
            }
        return worst / p.cell_size;
    };
    std::vector<float> b = spike;
    p.iterations = 4000;
    EXPECT(mf_erode_thermal(&p, n, n, b.data(), nullptr) == MF_OK);
    double before = 0.0, after = 0.0;
    bool borderFixed = true;
    for (uint32_t y = 0; y < n; ++y) {
        for (uint32_t x = 0; x < n; ++x) {
            const size_t i = size_t(y) * n + x;
            before += spike[i];
            after += b[i];
            if (x == 0 || y == 0 || x == n - 1 || y == n - 1)
                borderFixed = borderFixed && b[i] == spike[i];
        }
    }
    EXPECT(std::fabs(after - before) < 1e-3 * before);
    EXPECT(borderFixed);
    EXPECT(b[size_t(n / 2) * n + n / 2] < 60.0f);
    EXPECT(steepest(b) < p.talus * 1.1f);

    // Same input, same bits.
    std::vector<float> c = spike;
    EXPECT(mf_erode_thermal(&p, n, n, c.data(), nullptr) == MF_OK);
    EXPECT(std::memcmp(b.data(), c.data(), cells * sizeof(float)) == 0);

    // The same in every direction: a plane over talus sheds as much facing
    // along the grid as facing between its axes and diagonals (testing each
    // of the 8 neighbours against talus let the latter stand 8% steeper,
    // carving facets along the grid).
    auto shed = [&](float angle) {
        std::vector<float> slope(cells), out(cells, 0.0f);
        for (uint32_t y = 0; y < n; ++y)
            for (uint32_t x = 0; x < n; ++x)
                slope[size_t(y) * n + x] =
                    (float(x) * std::cos(angle) + float(y) * std::sin(angle)) * 1.0f * p.cell_size;
        mf_thermal_params once = p;
        once.iterations = 1;
        EXPECT(mf_erode_thermal(&once, n, n, slope.data(), out.data()) == MF_OK);
        return out[size_t(n / 2) * n + n / 2];
    };
    const float along = shed(3.14159265f);           // falling towards -x
    const float between = shed(3.14159265f + 0.3927f); // 22.5 degrees off it
    EXPECT(along > 0.0f && std::fabs(between / along - 1.0f) < 0.01f);

    // Rejects.
    mf_thermal_params bad = p;
    bad.rate = 0.0f;
    EXPECT(mf_erode_thermal(&bad, n, n, c.data(), nullptr) == MF_ERROR_INVALID_ARGUMENT);
    bad = p;
    bad.talus = std::nanf("");
    EXPECT(mf_erode_thermal(&bad, n, n, c.data(), nullptr) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_erode_thermal(nullptr, n, n, c.data(), nullptr) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_erode_thermal(&p, n, 1, c.data(), nullptr) == MF_ERROR_INVALID_ARGUMENT);
}

// The coarse drainage network on the default planet: a closed mesh of
// about the asked spacing whose areas cover the sphere, all of it draining
// to the sea, dry ground downhill, and the same network for the same seed.
void testDrainage()
{
    mf_context* ctx = nullptr;
    EXPECT(mf_create(nullptr, &ctx) == MF_OK);
    if (!ctx)
        return;
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    mf_drainage_params p;
    mf_default_drainage_params(&p);
    EXPECT(p.spacing == 50.0f && p.sea_level == 40.0f);

    mf_drainage* d = nullptr;
    const auto began = std::chrono::steady_clock::now();
    EXPECT(mf_planet_drainage(ctx, &p, &d) == MF_OK);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    mf_drainage_view v{};
    EXPECT(d && mf_drainage_get(d, &v) == MF_OK);
    if (!d) {
        mf_destroy(ctx);
        return;
    }
    const uint32_t n = v.node_count;
    std::printf("drainage: %u nodes %.1f m apart in %.0f ms\n", n, v.spacing, ms);

    // A geodesic sphere: 10 f^2 + 2 nodes, 20 f^2 triangles, and every edge
    // shared by exactly two of them (Euler: V - E + F = 2).
    const uint32_t f = uint32_t(std::lround(std::sqrt(double(n - 2) / 10.0)));
    EXPECT(n == 10 * f * f + 2 && v.triangle_count == 20 * f * f);
    EXPECT(std::fabs(v.spacing - p.spacing) < 0.15f * p.spacing);
    std::map<std::pair<uint32_t, uint32_t>, int> edges;
    for (uint32_t t = 0; t < v.triangle_count; ++t)
        for (int k = 0; k < 3; ++k) {
            const uint32_t a = v.triangles[3 * t + k];
            const uint32_t b = v.triangles[3 * t + (k + 1) % 3];
            ++edges[{std::min(a, b), std::max(a, b)}];
        }
    bool twice = true;
    std::vector<float> lengths;
    for (const auto& e : edges) {
        twice = twice && e.second == 2;
        const float* a = v.directions + 3 * e.first.first;
        const float* b = v.directions + 3 * e.first.second;
        const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
        lengths.push_back(planet.radius * std::sqrt(dx * dx + dy * dy + dz * dz));
    }
    EXPECT(twice);
    // Jitter spreads the distances, but no two neighbours end up on top of
    // each other.
    std::sort(lengths.begin(), lengths.end());
    auto at = [&](double q) { return lengths[size_t(q * double(lengths.size() - 1))]; };
    std::printf("drainage: neighbours %.1f / %.1f / %.1f / %.1f / %.1f m apart (min, 5%%, median, 95%%, max)\n",
                at(0.0), at(0.05), at(0.5), at(0.95), at(1.0));
    EXPECT(at(0.0) > 0.1f * p.spacing);
    EXPECT(int64_t(n) - int64_t(edges.size()) + int64_t(v.triangle_count) == 2);

    // Areas cover the sphere; everything drains to the sea, so the sea's
    // nodes take in all of it. Sea and lakes stand over ground; dry ground
    // drains to water or ground no higher.
    const double sphere = 4.0 * 3.14159265358979 * double(planet.radius) * double(planet.radius);
    double areas = 0.0, toSea = 0.0;
    int sea = 0, lake = 0;
    bool unit = true, seaRight = true, downhill = true, gathers = true;
    for (uint32_t i = 0; i < n; ++i) {
        const float* dir = v.directions + 3 * i;
        unit = unit && std::fabs(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2] - 1.0f) < 1e-4f;
        areas += v.areas[i];
        gathers = gathers && v.drainage[i] >= v.areas[i] * 0.999f;
        if (v.drains_to[i] == UINT32_MAX) {
            ++sea;
            toSea += v.drainage[i];
            seaRight = seaRight && v.water_levels[i] == p.sea_level && v.heights[i] < p.sea_level;
        } else if (v.water_levels[i] > v.heights[i]) {
            ++lake;
        } else {
            downhill = downhill && v.water_levels[v.drains_to[i]] <= v.heights[i];
        }
    }
    EXPECT(unit);
    EXPECT(std::fabs(areas / sphere - 1.0) < 1e-3);
    EXPECT(std::fabs(toSea / sphere - 1.0) < 1e-3);
    EXPECT(seaRight && downhill && gathers);
    EXPECT(sea > 0 && lake > 0);
    std::printf("drainage: %.1f%% sea, %.1f%% lake nodes\n", 100.0 * sea / n, 100.0 * lake / n);

    // The same seed makes the same network; another moves the nodes.
    mf_drainage* again = nullptr;
    mf_drainage_params other = p;
    other.seed = 2;
    mf_drainage* moved = nullptr;
    EXPECT(mf_planet_drainage(ctx, &p, &again) == MF_OK && mf_planet_drainage(ctx, &other, &moved) == MF_OK);
    if (again && moved) {
        mf_drainage_view a{}, m{};
        mf_drainage_get(again, &a);
        mf_drainage_get(moved, &m);
        EXPECT(a.node_count == n && std::memcmp(a.directions, v.directions, size_t(n) * 3 * sizeof(float)) == 0);
        EXPECT(std::memcmp(a.drains_to, v.drains_to, size_t(n) * sizeof(uint32_t)) == 0);
        EXPECT(m.node_count == n && std::memcmp(m.directions, v.directions, size_t(n) * 3 * sizeof(float)) != 0);
    }
    mf_drainage_destroy(again);
    mf_drainage_destroy(moved);
    mf_drainage_destroy(d);

    mf_drainage_params bad = p;
    bad.spacing = 0.0f;
    mf_drainage* none = nullptr;
    EXPECT(mf_planet_drainage(ctx, &bad, &none) == MF_ERROR_INVALID_ARGUMENT && !none);
    bad = p;
    bad.spacing = 1.0f; // tens of millions of nodes
    EXPECT(mf_planet_drainage(ctx, &bad, &none) == MF_ERROR_INVALID_ARGUMENT);
    bad = p;
    bad.jitter = 0.5f;
    EXPECT(mf_planet_drainage(ctx, &bad, &none) == MF_ERROR_INVALID_ARGUMENT);
    bad = p;
    bad.sea_level = std::nanf("");
    EXPECT(mf_planet_drainage(ctx, &bad, &none) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_planet_drainage(nullptr, &p, &none) == MF_ERROR_INVALID_ARGUMENT);

    // Without standing water: no sea or lakes, one outlet (the lowest
    // node) taking everything in, and every node draining to ground no
    // higher except a basin's bottom, which drains over its rim.
    mf_drainage_params dry = p;
    dry.standing_water = 0;
    mf_drainage* d2 = nullptr;
    EXPECT(mf_planet_drainage(ctx, &dry, &d2) == MF_OK);
    if (d2) {
        mf_drainage_view w{};
        mf_drainage_get(d2, &w);
        int outlets = 0, wet = 0, uphill = 0;
        double gathered = 0.0;
        float lowest = 1e30f;
        for (uint32_t i = 0; i < w.node_count; ++i)
            lowest = std::min(lowest, w.heights[i]);
        for (uint32_t i = 0; i < w.node_count; ++i) {
            wet += w.water_levels[i] != w.heights[i];
            if (w.drains_to[i] == UINT32_MAX) {
                ++outlets;
                gathered += w.drainage[i];
                EXPECT(w.heights[i] == lowest);
            } else {
                uphill += w.heights[w.drains_to[i]] > w.heights[i];
            }
        }
        EXPECT(outlets == 1 && wet == 0);
        EXPECT(std::fabs(gathered / sphere - 1.0) < 1e-3);
        EXPECT(uphill > 0 && uphill < int(w.node_count) / 20); // basin bottoms only
        std::printf("drainage without standing water: %d basins drain over their rims\n", uphill);
    }
    mf_drainage_destroy(d2);
    mf_destroy(ctx);
}

// mf_erode_tile: the planet's passes on a tile whose edge is the outlet.
// The border stays put, all the water leaves through it, rivers form, and
// bad input is refused.
void testErodeTile()
{
    const uint32_t n = 96;
    const size_t cells = size_t(n) * n;
    // A dome with bumps on it, so water runs off every way.
    std::vector<float> start(cells);
    for (uint32_t y = 0; y < n; ++y)
        for (uint32_t x = 0; x < n; ++x) {
            const float dx = float(x) - 0.5f * float(n), dy = float(y) - 0.5f * float(n);
            start[size_t(y) * n + x] = 200.0f - 0.02f * (dx * dx + dy * dy) + 3.0f * std::sin(float(x) * 0.7f)
                                     * std::cos(float(y) * 0.5f);
        }
    mf_planet_erosion_params p;
    mf_default_planet_erosion_params(&p);
    p.droplets.droplets = uint32_t(cells);
    p.standing_water = 0;
    p.river_area = 20000.0f;
    const float cell = 8.0f;
    std::vector<float> h = start, levels(cells), drained(cells);
    std::vector<uint8_t> kinds(cells);
    mf_planet_erosion_timing t{};
    EXPECT(mf_erode_tile(&p, n, cell, h.data(), levels.data(), kinds.data(), drained.data(), &t) == MF_OK);
    bool border = true;
    double leaving = 0.0;
    int rivers = 0;
    float moved = 0.0f;
    for (uint32_t y = 0; y < n; ++y)
        for (uint32_t x = 0; x < n; ++x) {
            const size_t i = size_t(y) * n + x;
            const bool edge = x == 0 || y == 0 || x == n - 1 || y == n - 1;
            if (edge) {
                border = border && h[i] == start[i];
                leaving += drained[i];
            }
            rivers += kinds[i] == MF_WATER_RIVER;
            moved = std::max(moved, std::fabs(h[i] - start[i]));
        }
    EXPECT(border);
    // Every cell's area drains to some edge cell, and edge cells drain
    // nowhere further: their drainage adds up to the tile.
    EXPECT(std::fabs(leaving / (double(cells) * cell * cell) - 1.0) < 1e-3);
    EXPECT(rivers > 0 && moved > 0.1f);
    EXPECT(t.total_ms > 0.0f && t.droplet_ms > 0.0f);

    // Each process alone, from start (none of the others).
    auto alone = [&](auto set) {
        mf_planet_erosion_params a = p;
        a.droplets.droplets = 0;
        a.thermal.iterations = 0;
        a.stream_power = 0.0f;
        a.outlet_incision = 0.0f;
        a.river_depth = 0.0f;
        a.smoothing = 0;
        set(a);
        std::vector<float> e = start;
        EXPECT(mf_erode_tile(&a, n, cell, e.data(), nullptr, nullptr, nullptr, nullptr) == MF_OK);
        double sum = 0.0;
        int changed = 0;
        for (size_t i = 0; i < cells; ++i) {
            sum += std::fabs(e[i] - start[i]);
            changed += e[i] != start[i];
        }
        return std::make_pair(sum / double(cells), double(changed) / double(cells));
    };
    // Standing water doesn't stop droplets: ground they lower stays dry
    // (it read as water under its old level, so droplets stopped in each
    // other's tracks and moved about a quarter as much).
    const double dry = alone([&](mf_planet_erosion_params& a) { a.droplets.droplets = uint32_t(cells); }).first;
    const double wet = alone([&](mf_planet_erosion_params& a) {
                           a.droplets.droplets = uint32_t(cells);
                           a.standing_water = 1;
                       }).first;
    std::printf("erode tile: droplets move %.3f m without standing water, %.3f m with\n", dry, wet);
    EXPECT(wet > 0.6 * dry);
    // Stream power changes only its channels (where a tenth of river_area
    // drains) and their banks, a few cells either side; slumping the banks
    // used to slump the whole tile.
    {
        mf_planet_erosion_params a = p;
        a.droplets.droplets = 0;
        a.thermal.iterations = 0;
        a.outlet_incision = 0.0f;
        a.river_depth = 0.0f;
        a.smoothing = 0;
        a.passes = 1;
        std::vector<float> e = start, area(cells);
        EXPECT(mf_erode_tile(&a, n, cell, e.data(), nullptr, nullptr, area.data(), nullptr) == MF_OK);
        int changed = 0, far = 0;
        for (int y = 0; y < int(n); ++y)
            for (int x = 0; x < int(n); ++x) {
                if (e[size_t(y) * n + x] == start[size_t(y) * n + x])
                    continue;
                ++changed;
                bool near = false;
                for (int dy = -4; dy <= 4 && !near; ++dy)
                    for (int dx = -4; dx <= 4 && !near; ++dx) {
                        const int xx = std::clamp(x + dx, 0, int(n) - 1), yy = std::clamp(y + dy, 0, int(n) - 1);
                        near = area[size_t(yy) * n + xx] >= 0.1f * a.river_area;
                    }
                far += !near;
            }
        std::printf("erode tile: stream power changed %d cells, %d away from any channel\n", changed, far);
        EXPECT(changed > 0 && far == 0);
    }

    std::vector<float> bad = start;
    EXPECT(mf_erode_tile(&p, 2, cell, bad.data(), nullptr, nullptr, nullptr, nullptr) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_erode_tile(&p, n, 0.0f, bad.data(), nullptr, nullptr, nullptr, nullptr) == MF_ERROR_INVALID_ARGUMENT);
    bad[5] = NAN;
    EXPECT(mf_erode_tile(&p, n, cell, bad.data(), nullptr, nullptr, nullptr, nullptr) == MF_ERROR_INVALID_ARGUMENT);
    mf_planet_erosion_params wrong = p;
    wrong.passes = 0;
    EXPECT(mf_erode_tile(&wrong, n, cell, h.data(), nullptr, nullptr, nullptr, nullptr) == MF_ERROR_INVALID_ARGUMENT);
}

// The landscape stage of mf_erode_planet: the network wears down (no
// uplift, so ground mostly falls), its lakes drain as outlets are cut, and
// what it changed reaches the texels. Without standing water the bake has
// no sea or lakes at all.
void testLandscape()
{
    mf_context* ctx = nullptr;
    EXPECT(mf_create(nullptr, &ctx) == MF_OK);
    if (!ctx)
        return;
    mf_drainage_view none{};
    EXPECT(mf_get_planet_landscape(ctx, &none) == MF_OK && none.node_count == 0);

    mf_planet_erosion_params ep;
    mf_default_planet_erosion_params(&ep);
    ep.resolution = 64;
    ep.droplets.droplets = 0;
    ep.thermal.iterations = 0;
    ep.stream_power = 0.0f;
    ep.outlet_incision = 0.0f;
    ep.landscape.spacing = 100.0f; // quicker
    const auto began = std::chrono::steady_clock::now();
    EXPECT(mf_erode_planet(ctx, &ep) == MF_OK);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    mf_drainage_view v{};
    EXPECT(mf_get_planet_landscape(ctx, &v) == MF_OK && v.node_count > 0);
    if (v.node_count > 0) {
        double before = 0.0, after = 0.0, lakeBefore = 0.0, lakeAfter = 0.0;
        int fell = 0;
        for (uint32_t i = 0; i < v.node_count; ++i) {
            before += v.areas[i] * v.initial_heights[i];
            after += v.areas[i] * v.heights[i];
            fell += v.heights[i] < v.initial_heights[i];
            if (v.drains_to[i] != UINT32_MAX && v.water_levels[i] > v.heights[i])
                lakeAfter += v.areas[i];
        }
        // The bare network's lakes, at the same spacing.
        mf_drainage_params p;
        mf_default_drainage_params(&p);
        p.spacing = ep.landscape.spacing;
        mf_drainage* bare = nullptr;
        EXPECT(mf_planet_drainage(ctx, &p, &bare) == MF_OK);
        if (bare) {
            mf_drainage_view b{};
            mf_drainage_get(bare, &b);
            EXPECT(b.node_count == v.node_count);
            for (uint32_t i = 0; i < b.node_count; ++i)
                if (b.drains_to[i] != UINT32_MAX && b.water_levels[i] > b.heights[i])
                    lakeBefore += b.areas[i];
            EXPECT(std::memcmp(b.initial_heights, v.initial_heights, size_t(b.node_count) * sizeof(float)) == 0);
        }
        mf_drainage_destroy(bare);
        const double sphere = 4.0 * 3.14159265358979 * 5000.0 * 5000.0;
        std::printf("landscape: %u nodes in %.0f ms; mean ground %.1f -> %.1f m, lakes %.1f%% -> %.1f%%\n",
                    v.node_count, ms, before / sphere, after / sphere, 100.0 * lakeBefore / sphere,
                    100.0 * lakeAfter / sphere);
        EXPECT(after < before);
        EXPECT(fell > int(v.node_count) / 2);
        EXPECT(lakeAfter < lakeBefore);
    }
    mf_planet_erosion_view view{};
    mf_get_planet_erosion(ctx, &view);
    float deepest = 0.0f;
    for (size_t i = 0; i < size_t(6) * 64 * 64; ++i)
        deepest = std::min(deepest, view.offsets[i]);
    EXPECT(deepest < -1.0f); // the texels moved with the network

    // Without standing water: no sea or lakes anywhere.
    ep.standing_water = 0;
    EXPECT(mf_erode_planet(ctx, &ep) == MF_OK);
    mf_get_planet_erosion(ctx, &view);
    bool noStanding = view.water_kinds != nullptr;
    for (size_t i = 0; noStanding && i < size_t(6) * 64 * 64; ++i)
        noStanding = view.water_kinds[i] != MF_WATER_SEA && view.water_kinds[i] != MF_WATER_LAKE;
    EXPECT(noStanding);
    EXPECT(mf_get_planet_landscape(ctx, &v) == MF_OK && v.node_count > 0);
    bool dryNetwork = true;
    for (uint32_t i = 0; i < v.node_count; ++i)
        dryNetwork = dryNetwork && v.water_levels[i] == v.heights[i];
    EXPECT(dryNetwork);

    // Off, and dropped with the erosion.
    ep.landscape.duration = 0.0f;
    EXPECT(mf_erode_planet(ctx, &ep) == MF_OK);
    EXPECT(mf_get_planet_landscape(ctx, &v) == MF_OK && v.node_count == 0 && v.heights == nullptr);
    mf_clear_planet_erosion(ctx);

    mf_planet_erosion_params bad = ep;
    bad.landscape.duration = 1.0e6f;
    bad.landscape.time_step = 0.0f;
    EXPECT(mf_erode_planet(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad.landscape.time_step = 1.0f; // a million steps
    EXPECT(mf_erode_planet(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad = ep;
    bad.landscape.duration = -1.0f;
    EXPECT(mf_erode_planet(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad = ep;
    bad.standing_water = 2;
    EXPECT(mf_erode_planet(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    mf_destroy(ctx);
}

void testPlanetErosion()
{
    mf_context* ctx = nullptr;
    EXPECT(mf_create(nullptr, &ctx) == MF_OK);
    if (!ctx)
        return;
    mf_planet_erosion_view view;
    EXPECT(mf_get_planet_erosion(ctx, &view) == MF_OK);
    EXPECT(view.resolution == 0 && view.offsets == nullptr && view.water_levels == nullptr);

    mf_planet_erosion_params ep;
    mf_default_planet_erosion_params(&ep);
    EXPECT(ep.resolution == 1024 && ep.droplets.droplets == 6u * 1024u * 1024u);
    EXPECT(ep.sea_level == 40.0f && ep.outlet_incision == 8.0f);
    EXPECT(ep.standing_water == 1u && ep.landscape.duration > 0.0f);
    ep.resolution = 64;
    ep.droplets.droplets = 6 * 64 * 64;
    ep.landscape.duration = 0.0f; // the cube's passes alone; testLandscape has the rest
    // The water is checked against the ground as drawn, which band-limiting
    // leaves the finest detail on (testBandLimit has it).
    ep.band_limit = 0;

    // Directions to compare before and after.
    Rng rng;
    std::vector<float> dirs;
    for (int i = 0; i < 256; ++i) {
        const Vec3 d = rng.direction();
        dirs.insert(dirs.end(), {d.x, d.y, d.z});
    }
    const uint32_t count = uint32_t(dirs.size() / 3);
    std::vector<float> bare(count), eroded(count), cloned(count);
    EXPECT(mf_planet_heights(ctx, dirs.data(), count, bare.data()) == MF_OK);

    EXPECT(mf_erode_planet(ctx, &ep) == MF_OK);
    EXPECT(mf_get_planet_erosion(ctx, &view) == MF_OK);
    EXPECT(view.resolution == 64 && view.offsets != nullptr);
    const size_t texels = size_t(6) * 64 * 64;
    std::vector<float> first;
    if (view.offsets)
        first.assign(view.offsets, view.offsets + texels);
    float largest = 0.0f;
    bool finite = true;
    for (float o : first) {
        finite = finite && std::isfinite(o);
        largest = std::max(largest, std::fabs(o));
    }
    EXPECT(finite);
    EXPECT(largest > 0.1f);

    // Heights move, stay in the shell, and the surface follows them.
    mf_planet_params planet;
    mf_get_planet_params(ctx, &planet);
    EXPECT(mf_planet_heights(ctx, dirs.data(), count, eroded.data()) == MF_OK);
    int changed = 0;
    bool inShell = true;
    for (uint32_t i = 0; i < count; ++i) {
        changed += eroded[i] != bare[i];
        inShell = inShell && eroded[i] >= 0.0f && eroded[i] <= planet.amplitude;
    }
    EXPECT(changed > int(count) / 2);
    EXPECT(inShell);
    for (int i = 0; i < 8; ++i) {
        const Vec3 up{dirs[i * 3], dirs[i * 3 + 1], dirs[i * 3 + 2]};
        Vec3 hit;
        EXPECT(surfacePoint(ctx, up, hit));
        const float r = std::sqrt(dot(hit, hit)); // planet centred on the origin
        EXPECT(std::fabs(r - (planet.radius + eroded[size_t(i)])) < 0.5f);
    }

    // Water: the sea wherever the ground is under sea level, and never
    // under the ground. Compared at texel centres, where the bilinear
    // offsets are the texel's own.
    std::vector<float> texelDirs;
    for (int f = 0; f < 6; ++f) {
        const Vec3 normals[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
        const Vec3 us[6] = {{0, 0, -1}, {0, 0, 1}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {-1, 0, 0}};
        const Vec3 vs[6] = {{0, 1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {0, 1, 0}, {0, 1, 0}};
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                const float s = std::tan(((float(x) + 0.5f) / 32.0f - 1.0f) * 0.785398163f);
                const float t = std::tan(((float(y) + 0.5f) / 32.0f - 1.0f) * 0.785398163f);
                texelDirs.insert(texelDirs.end(), {normals[f].x + us[f].x * s + vs[f].x * t,
                                                   normals[f].y + us[f].y * s + vs[f].y * t,
                                                   normals[f].z + us[f].z * s + vs[f].z * t});
            }
    }
    std::vector<float> ground(texels);
    EXPECT(mf_planet_heights(ctx, texelDirs.data(), uint32_t(texels), ground.data()) == MF_OK);
    EXPECT(view.water_levels != nullptr);
    std::vector<float> water;
    if (view.water_levels)
        water.assign(view.water_levels, view.water_levels + texels);
    int sea = 0, lake = 0;
    bool seaWhereLow = true, notUnder = true;
    for (size_t i = 0; i < water.size(); ++i) {
        // The ground drawn is clamped to [0, amplitude]; the water isn't.
        // (A river's bed, cut in after, can dip under it near the coast.)
        const bool river = view.water_kinds && view.water_kinds[i] == MF_WATER_RIVER;
        if (ground[i] < ep.sea_level && !river)
            seaWhereLow = seaWhereLow && water[i] == ep.sea_level;
        notUnder = notUnder && std::isfinite(water[i]) && water[i] >= ground[i] - 1e-3f;
        sea += water[i] == ep.sea_level && water[i] > ground[i];
        lake += water[i] != ep.sea_level && water[i] > ground[i] + 1e-3f;
    }
    EXPECT(seaWhereLow);
    EXPECT(notUnder);
    EXPECT(sea > int(texels) / 50);

    // The mask, drainage and drains-to links: a tree rooted at the sea,
    // each link draining more than the texel before it.
    EXPECT(view.water_kinds && view.drainage && view.drains_to);
    if (view.water_kinds && view.drainage && view.drains_to) {
        int kinds[4] = {};
        int rivers = 0, drained = 0;
        bool kindsAgree = true, grows = true, reachesSea = true;
        for (size_t i = 0; i < texels; ++i) {
            const uint8_t k = view.water_kinds[i];
            EXPECT(k <= MF_WATER_RIVER);
            ++kinds[k <= MF_WATER_RIVER ? k : 0];
            const bool wet = view.water_levels[i] > ground[i] + 1e-3f;
            if (k == MF_WATER_SEA)
                kindsAgree = kindsAgree && view.water_levels[i] == ep.sea_level;
            if (k == MF_WATER_RIVER) { // bank-full over its bed
                kindsAgree = kindsAgree && wet && view.water_levels[i] - ground[i] <= 6.0f * ep.river_depth + 1e-3f;
                rivers += 1;
                drained += view.drainage[i] >= ep.river_area;
            }
            if (k == MF_WATER_NONE)
                kindsAgree = kindsAgree && !wet;
            const uint32_t to = view.drains_to[i];
            if (to != UINT32_MAX)
                grows = grows && to < texels && view.drainage[to] > view.drainage[i];
            else
                reachesSea = reachesSea && k == MF_WATER_SEA;
        }
        EXPECT(kindsAgree);
        EXPECT(drained * 2 > rivers); // the rest join diagonal steps
        EXPECT(grows); // so no cycles: drainage only grows along a path
        EXPECT(reachesSea);
        EXPECT(kinds[MF_WATER_SEA] > 0 && kinds[MF_WATER_RIVER] > 0 && kinds[MF_WATER_NONE] > 0);
    }

    // Without cutting outlets, more of the planet stands under lakes.
    mf_context* uncut = nullptr;
    EXPECT(mf_clone(ctx, &uncut) == MF_OK);
    if (uncut) {
        mf_planet_erosion_params keep = ep;
        keep.outlet_incision = 0.0f;
        EXPECT(mf_erode_planet(uncut, &keep) == MF_OK);
        mf_planet_erosion_view uv;
        EXPECT(mf_get_planet_erosion(uncut, &uv) == MF_OK && uv.water_levels);
        EXPECT(mf_planet_heights(uncut, texelDirs.data(), uint32_t(texels), ground.data()) == MF_OK);
        int uncutLake = 0;
        for (size_t i = 0; uv.water_levels && i < texels; ++i)
            uncutLake += uv.water_levels[i] != ep.sea_level && uv.water_levels[i] > ground[i] + 1e-3f;
        EXPECT(uncutLake > lake);
        // Smoothing leaves less roughness a texel across (each offset's
        // difference from the mean of its four neighbours) where droplets
        // and slumping work: no channels, which aren't smoothed, and a
        // talus low enough for slumping to act on 122 m texels.
        auto roughness = [&](uint32_t smoothing, uint32_t band) {
            mf_planet_erosion_params s = ep;
            s.smoothing = smoothing;
            s.band_limit = band;
            s.standing_water = 0;
            s.stream_power = 0.0f;
            s.river_depth = 0.0f;
            s.thermal.talus = 0.05f;
            EXPECT(mf_erode_planet(uncut, &s) == MF_OK);
            mf_planet_erosion_view sv;
            mf_get_planet_erosion(uncut, &sv);
            const uint32_t m = sv.resolution;
            double sum = 0.0;
            for (uint32_t f = 0; f < 6; ++f)
                for (uint32_t y = 1; y + 1 < m; ++y)
                    for (uint32_t x = 1; x + 1 < m; ++x) {
                        const float* o = sv.offsets + (size_t(f) * m + y) * m + x;
                        sum += std::fabs(o[0] - 0.25f * (o[-1] + o[1] + o[-int(m)] + o[m]));
                    }
            return sum;
        };
        const double rough = roughness(0, 0), smooth = roughness(1, 0), banded = roughness(1, 1);
        std::printf("planet erosion: texel roughness %.0f unsmoothed, %.0f with a smoothing pass, %.0f band-limited\n",
                    rough, smooth, banded);
        EXPECT(smooth < 0.7 * rough);
        // Band-limited, erosion doesn't cancel detail finer than the texels,
        // so there's less roughness a texel across left over.
        EXPECT(banded < smooth);

        // The B-spline passes through every offset: at texel centres the
        // ground is the noise plus the offset (clamped to the shell).
        std::vector<float> offsets(texels), bareGround(texels), splined(texels);
        Rng r2;
        for (float& o : offsets)
            o = (r2.next() - 0.5f) * 40.0f;
        mf_clear_planet_erosion(uncut);
        EXPECT(mf_planet_heights(uncut, texelDirs.data(), uint32_t(texels), bareGround.data()) == MF_OK);
        EXPECT(mf_set_planet_erosion(uncut, ep.resolution, offsets.data()) == MF_OK);
        EXPECT(mf_planet_heights(uncut, texelDirs.data(), uint32_t(texels), splined.data()) == MF_OK);
        mf_planet_params up;
        mf_get_planet_params(uncut, &up);
        float worst = 0.0f;
        for (size_t i = 0; i < texels; ++i)
            worst = std::max(worst, std::fabs(splined[i] - std::clamp(bareGround[i] + offsets[i], 0.0f, up.amplitude)));
        EXPECT(worst < 1e-3f);
        mf_planet_erosion_view spv;
        mf_get_planet_erosion(uncut, &spv);
        EXPECT(spv.offsets && spv.spline && spv.offsets[7] == offsets[7] && spv.spline[7] != offsets[7]);
        mf_planet_erosion_params tooMany = ep;
        tooMany.smoothing = 17;
        EXPECT(mf_erode_planet(uncut, &tooMany) == MF_ERROR_INVALID_ARGUMENT);
        // No ground under sea level: it drains somewhere all the same.
        keep.sea_level = -1.0f;
        EXPECT(mf_erode_planet(uncut, &keep) == MF_OK);
        EXPECT(mf_get_planet_erosion(uncut, &uv) == MF_OK && uv.water_levels);
        mf_destroy(uncut);
    }

    // Deterministic.
    EXPECT(mf_erode_planet(ctx, &ep) == MF_OK);
    EXPECT(mf_get_planet_erosion(ctx, &view) == MF_OK);
    EXPECT(view.offsets && std::memcmp(view.offsets, first.data(), texels * sizeof(float)) == 0);
    EXPECT(view.water_levels && std::memcmp(view.water_levels, water.data(), texels * sizeof(float)) == 0);

    // A clone keeps its own copy.
    mf_context* copy = nullptr;
    EXPECT(mf_clone(ctx, &copy) == MF_OK);
    mf_clear_planet_erosion(ctx);
    EXPECT(mf_get_planet_erosion(ctx, &view) == MF_OK && view.resolution == 0);
    EXPECT(mf_planet_heights(ctx, dirs.data(), count, cloned.data()) == MF_OK);
    EXPECT(cloned == bare);
    if (copy) {
        EXPECT(mf_planet_heights(copy, dirs.data(), count, cloned.data()) == MF_OK);
        EXPECT(cloned == eroded);
        // New planet params drop it.
        EXPECT(mf_set_planet_params(copy, &planet) == MF_OK);
        EXPECT(mf_get_planet_erosion(copy, &view) == MF_OK && view.resolution == 0);
        mf_destroy(copy);
    }

    // Offsets set by hand land exactly where a bake's would; water comes
    // separately.
    EXPECT(mf_set_planet_water(ctx, 64, water.data()) == MF_ERROR_INVALID_ARGUMENT); // no erosion
    EXPECT(mf_set_planet_erosion(ctx, 64, first.data()) == MF_OK);
    EXPECT(mf_planet_heights(ctx, dirs.data(), count, cloned.data()) == MF_OK);
    EXPECT(cloned == eroded);
    EXPECT(mf_get_planet_erosion(ctx, &view) == MF_OK && view.water_levels == nullptr && view.water_kinds == nullptr
           && view.drainage == nullptr && view.drains_to == nullptr);
    EXPECT(mf_set_planet_water(ctx, 32, water.data()) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_set_planet_water(ctx, 64, water.data()) == MF_OK);
    EXPECT(mf_get_planet_erosion(ctx, &view) == MF_OK && view.water_levels
           && std::memcmp(view.water_levels, water.data(), texels * sizeof(float)) == 0);
    std::vector<float> nanWater = water;
    nanWater[3] = std::nanf("");
    EXPECT(mf_set_planet_water(ctx, 64, nanWater.data()) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_set_planet_water(ctx, 64, nullptr) == MF_OK);
    EXPECT(mf_get_planet_erosion(ctx, &view) == MF_OK && view.water_levels == nullptr);
    std::vector<float> nan = first;
    nan[7] = std::nanf("");
    EXPECT(mf_set_planet_erosion(ctx, 64, nan.data()) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_set_planet_erosion(ctx, 1, first.data()) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_set_planet_erosion(ctx, 64, nullptr) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_planet_heights(ctx, dirs.data(), count, cloned.data()) == MF_OK);
    EXPECT(cloned == eroded); // a rejected set keeps what was there

    // Rejects.
    mf_planet_erosion_params bad = ep;
    bad.resolution = 1;
    EXPECT(mf_erode_planet(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad = ep;
    bad.passes = 0;
    EXPECT(mf_erode_planet(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad = ep;
    bad.thermal.rate = 2.0f;
    EXPECT(mf_erode_planet(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad = ep;
    bad.outlet_incision = -1.0f;
    EXPECT(mf_erode_planet(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad = ep;
    bad.sea_level = std::nanf("");
    EXPECT(mf_erode_planet(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad = ep;
    bad.stream_power = -1.0f;
    EXPECT(mf_erode_planet(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad = ep;
    bad.river_area = 0.0f;
    EXPECT(mf_erode_planet(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    bad = ep;
    bad.river_depth = -1.0f;
    EXPECT(mf_erode_planet(ctx, &bad) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_erode_planet(nullptr, &ep) == MF_ERROR_INVALID_ARGUMENT);
    EXPECT(mf_get_planet_erosion(ctx, nullptr) == MF_ERROR_INVALID_ARGUMENT);
    mf_destroy(ctx);
}

} // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0); // keep failures printed before a crash
    if (argc == 3 && std::string(argv[1]) == "--write-fractal-sources")
        return writeFractalSources(argv[2]) ? 0 : 1;
    EXPECT(mf_api_version() == MF_API_VERSION);
    EXPECT(mf_c_abi_check() == MF_API_VERSION);

    mf_context* ctx = nullptr;
    EXPECT(mf_create(nullptr, &ctx) == MF_OK);
    EXPECT(mf_create(nullptr, nullptr) == MF_ERROR_INVALID_ARGUMENT);
    if (!ctx)
        return 1;

    testSurface(ctx);
    testConservative(ctx);
    testPlanetBaseRadius(ctx);
    testDeterminism(ctx);
    testBatchMatchesSingle(ctx);
    testRaycast(ctx);
    testCarves(ctx);
    testCarveGrid(ctx);
    testClassifyBox(ctx);
    testCarveOps(ctx);
    testSurfaceCells(ctx);
    testMeshClosedVoid(ctx);
    testMeshInteriorSpacing(ctx);
    testMeshTerrain(ctx);
    testMeshSkipsAndRejects(ctx);
    testLod(ctx);
    testCloneAndThreads(ctx);
    testParams(ctx);
    testFractals(ctx);
    testCombine(ctx);
    testRegions(ctx);
    testDetail(ctx);
    testPlanetHeights(ctx);
    testErosion();
    testThermal();
    testDrainage();
    testLandscape();
    testErodeTile();
    testPlanetErosion();
    mf_destroy(ctx);

    if (failures == 0)
        std::printf("manifold: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
