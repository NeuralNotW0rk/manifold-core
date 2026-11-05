// Droplet hydraulic erosion (Hans Theobald Beyer, "Implementation of a method
// for hydraulic erosion", 2015) and thermal slumping, on the CPU. It's the
// reference: slow, sequential and deterministic, for baking the planet and
// for making training pairs an ML model can learn to reproduce in one pass.
//
// Both run over a grid: a flat tile whose outer ring is held fixed, or the
// six faces of the planet's cube-sphere, where droplets and slumping carry
// on across face edges.
#include "erosion.h"

#include "sde/sde_cpu.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace manifold {
namespace {

// Comparisons are written so NaNs fail.
bool isFinite(float v)
{
    return v - v == 0.0f;
}

bool inRange(float v, float lo, float hi)
{
    return v >= lo && v <= hi;
}

// PCG32: small, fast and the same everywhere.
struct Rng {
    uint64_t state;
    explicit Rng(uint32_t seed) : state(0x853c49e6748fea9bull ^ (uint64_t(seed) * 0x9e3779b97f4a7c15ull))
    {
        next();
    }
    uint32_t next()
    {
        const uint64_t old = state;
        state = old * 6364136223846793005ull + 1442695040888963407ull;
        const uint32_t xorshifted = uint32_t(((old >> 18u) ^ old) >> 27u);
        const uint32_t rot = uint32_t(old >> 59u);
        return (xorshifted >> rot) | (xorshifted << ((32u - rot) & 31u));
    }
    float unit() { return float(next() >> 8) * (1.0f / 16777216.0f); } // [0, 1)
};

// Where a droplet is: a face (always 0 on a tile) and continuous texel
// coordinates on it, texel centres at integers.
struct Pos {
    int face;
    float x, y;
};

// Grids give droplets and slumping the same interface:
//   size_t cell(f, x, y)       any texel, even off the face's edge (a tile clamps, the cube wraps)
//   bool writable(f, x, y)     whether erosion may change that texel
//   Pos start(rng)             a random place to drop water
//   bool move(pos, dx, dy)     step one texel along (dx, dy), turning both onto
//                              another face if need be; false once off the grid

struct TileGrid {
    int w, h;

    size_t cell(int, int x, int y) const
    {
        x = x < 0 ? 0 : (x >= w ? w - 1 : x);
        y = y < 0 ? 0 : (y >= h ? h - 1 : y);
        return size_t(y) * size_t(w) + size_t(x);
    }
    // The outer ring is the base level water drains to. Without it, cells at
    // the edge erode with nothing below them and canyons cut in from the
    // border without limit.
    bool writable(int, int x, int y) const { return x > 0 && y > 0 && x < w - 1 && y < h - 1; }
    Pos start(Rng& rng) const { return {0, rng.unit() * float(w - 1), rng.unit() * float(h - 1)}; }
    bool move(Pos& p, float& dx, float& dy) const
    {
        p.x += dx;
        p.y += dy;
        // Leaving the tile takes the sediment with it.
        return p.x >= 0.0f && p.x < float(w - 1) && p.y >= 0.0f && p.y < float(h - 1);
    }
};

struct CubeGrid {
    int n;

    struct Basis {
        sde::float3 normal, u, v;
    };
    // Matches sdeCubeFace in sde_terrain.h: dir = normal + s * u + t * v.
    static Basis basis(int face)
    {
        using sde::float3;
        switch (face) {
        case 0: return {float3(1, 0, 0), float3(0, 0, -1), float3(0, 1, 0)};
        case 1: return {float3(-1, 0, 0), float3(0, 0, 1), float3(0, 1, 0)};
        case 2: return {float3(0, 1, 0), float3(1, 0, 0), float3(0, 0, -1)};
        case 3: return {float3(0, -1, 0), float3(1, 0, 0), float3(0, 0, 1)};
        case 4: return {float3(0, 0, 1), float3(1, 0, 0), float3(0, 1, 0)};
        default: return {float3(0, 0, -1), float3(-1, 0, 0), float3(0, 1, 0)};
        }
    }

    // Tangent coordinate of continuous texel coordinate x, past the edge too.
    float tangent(float x) const { return std::tan(((x + 0.5f) * 2.0f / float(n) - 1.0f) * 0.785398163f); }

    // Direction (not unit) through texel coordinates (x, y) of a face,
    // extended past its edges along the same tangent plane.
    sde::float3 direction(int face, float x, float y) const
    {
        const Basis b = basis(face);
        return b.normal + b.u * tangent(x) + b.v * tangent(y);
    }

    // Texel coordinates of dir projected onto face's tangent plane.
    void project(int face, sde::float3 dir, float& x, float& y) const
    {
        const Basis b = basis(face);
        const float d = sde::dot(dir, b.normal);
        x = sde::sdeCubeTexel(sde::dot(dir, b.u) / d, uint32_t(n));
        y = sde::sdeCubeTexel(sde::dot(dir, b.v) / d, uint32_t(n));
    }

    size_t index(int face, int x, int y) const
    {
        return (size_t(face) * size_t(n) + size_t(y)) * size_t(n) + size_t(x);
    }

    size_t cell(int face, int x, int y) const
    {
        if (x >= 0 && y >= 0 && x < n && y < n)
            return index(face, x, y);
        // Off the edge: the texel on the face the extended plane's point lands on.
        const sde::float3 d = direction(face, float(x), float(y));
        const sde::float3 c = sde::sdeCubeFace(d);
        const int f = int(c.x);
        float fx, fy;
        project(f, d, fx, fy);
        int ix = int(std::lround(fx));
        int iy = int(std::lround(fy));
        ix = ix < 0 ? 0 : (ix >= n ? n - 1 : ix);
        iy = iy < 0 ? 0 : (iy >= n ? n - 1 : iy);
        return index(f, ix, iy);
    }
    bool writable(int, int, int) const { return true; }
    Pos start(Rng& rng) const
    {
        const int face = int(rng.next() % 6u);
        const float x = rng.unit() * float(n) - 0.5f;
        const float y = rng.unit() * float(n) - 0.5f;
        return {face, x, y};
    }
    bool move(Pos& p, float& dx, float& dy) const
    {
        const float edge = float(n) - 0.5f;
        const float x = p.x + dx;
        const float y = p.y + dy;
        if (x >= -0.5f && x < edge && y >= -0.5f && y < edge) {
            p.x = x;
            p.y = y;
            return true;
        }
        // Over an edge: carry on on the face the new point lies on, heading
        // the way the step was going as seen from there.
        const sde::float3 ahead = direction(p.face, x, y);
        const sde::float3 behind = direction(p.face, x - dx * 0.25f, y - dy * 0.25f);
        const int face = int(sde::sdeCubeFace(ahead).x);
        float ax, ay, bx, by;
        project(face, ahead, ax, ay);
        project(face, behind, bx, by);
        float ndx = ax - bx;
        float ndy = ay - by;
        const float len = std::sqrt(ndx * ndx + ndy * ndy);
        if (len > 0.0f) {
            ndx /= len;
            ndy /= len;
        }
        dx = ndx;
        dy = ndy;
        p = {face, std::fmin(std::fmax(ax, -0.5f), edge - 1e-3f), std::fmin(std::fmax(ay, -0.5f), edge - 1e-3f)};
        return true;
    }
};

// Bilinear height at p and its gradient in metres per texel.
template <class Grid>
void sample(const Grid& g, const float* heights, Pos p, float& height, float& gx, float& gy)
{
    const float fx = std::floor(p.x);
    const float fy = std::floor(p.y);
    const int ix = int(fx);
    const int iy = int(fy);
    const float u = p.x - fx;
    const float v = p.y - fy;
    const float h00 = heights[g.cell(p.face, ix, iy)];
    const float h10 = heights[g.cell(p.face, ix + 1, iy)];
    const float h01 = heights[g.cell(p.face, ix, iy + 1)];
    const float h11 = heights[g.cell(p.face, ix + 1, iy + 1)];
    gx = (h10 - h00) * (1.0f - v) + (h11 - h01) * v;
    gy = (h01 - h00) * (1.0f - u) + (h11 - h10) * u;
    height = h00 * (1.0f - u) * (1.0f - v) + h10 * u * (1.0f - v) + h01 * (1.0f - u) * v + h11 * u * v;
}

// A texel offset from a droplet's node and its share of what the droplet erodes.
struct BrushTap {
    int dx, dy;
    float weight;
};

// Weights fall off linearly to zero at radius texels, sum to 1 and are
// centred on the node. The brush is never narrower than the node alone.
std::vector<BrushTap> makeBrush(float radiusCells)
{
    std::vector<BrushTap> taps;
    const int reach = int(std::ceil(radiusCells));
    float sum = 0.0f;
    for (int dy = -reach; dy <= reach; ++dy) {
        for (int dx = -reach; dx <= reach; ++dx) {
            const float d = std::sqrt(float(dx * dx + dy * dy));
            if (d < radiusCells) {
                taps.push_back({dx, dy, radiusCells - d});
                sum += radiusCells - d;
            }
        }
    }
    if (taps.empty())
        return {{0, 0, 1.0f}};
    for (BrushTap& t : taps)
        t.weight /= sum;
    return taps;
}

template <class Grid>
void runDroplets(const Grid& g, const mf_erosion_params& p, float* heights, const mf_erosion_maps& maps)
{
    const std::vector<BrushTap> brush = makeBrush(p.radius / p.cell_size);
    const float invCell = 1.0f / p.cell_size;
    Rng rng(p.seed);

    auto deposit = [&](const Pos& at, float amount) {
        const int ix = int(std::floor(at.x));
        const int iy = int(std::floor(at.y));
        const float u = at.x - float(ix);
        const float v = at.y - float(iy);
        const float w[4] = {(1.0f - u) * (1.0f - v), u * (1.0f - v), (1.0f - u) * v, u * v};
        for (int k = 0; k < 4; ++k) {
            const int cx = ix + (k & 1);
            const int cy = iy + (k >> 1);
            if (!g.writable(at.face, cx, cy))
                continue;
            const size_t i = g.cell(at.face, cx, cy);
            heights[i] += amount * w[k];
            if (maps.deposited)
                maps.deposited[i] += amount * w[k];
        }
    };

    for (uint32_t drop = 0; drop < p.droplets; ++drop) {
        Pos pos = g.start(rng);
        float dirX = 0.0f;
        float dirY = 0.0f;
        float speed = p.initial_speed;
        float water = p.initial_water;
        float sediment = 0.0f;

        for (uint32_t step = 0; step < p.max_steps; ++step) {
            const Pos old = pos;
            float h0, gx, gy;
            sample(g, heights, old, h0, gx, gy);

            // Turn downhill, keeping some of the old heading.
            dirX = dirX * p.inertia - gx * (1.0f - p.inertia);
            dirY = dirY * p.inertia - gy * (1.0f - p.inertia);
            float len = std::sqrt(dirX * dirX + dirY * dirY);
            if (!(len > 1e-12f)) {
                // Dead flat: wander off in a random direction.
                const float a = rng.unit() * 6.28318531f;
                dirX = std::cos(a);
                dirY = std::sin(a);
                len = 1.0f;
            }
            dirX /= len;
            dirY /= len;

            const int nodeX = int(std::floor(old.x + 0.5f));
            const int nodeY = int(std::floor(old.y + 0.5f));
            if (maps.flow)
                maps.flow[g.cell(old.face, nodeX, nodeY)] += water;

            if (!g.move(pos, dirX, dirY))
                break;

            float h1, unusedX, unusedY;
            sample(g, heights, pos, h1, unusedX, unusedY);
            const float drop_m = h0 - h1; // metres fallen this step; negative going uphill

            const float slope = std::fmax(drop_m * invCell, p.min_slope);
            const float carry = slope * speed * water * p.capacity;

            if (drop_m < 0.0f || sediment > carry) {
                // Uphill: fill the pit behind, up to the droplet's new height.
                // Otherwise drop part of what's beyond capacity.
                const float amount = drop_m < 0.0f ? std::fmin(-drop_m, sediment)
                                                   : (sediment - carry) * p.deposit_rate;
                sediment -= amount;
                deposit(old, amount);
            } else {
                // Never dig deeper than the droplet fell, or it carves pits.
                const float amount = std::fmin((carry - sediment) * p.erode_rate, drop_m);
                const int ix = int(std::floor(old.x));
                const int iy = int(std::floor(old.y));
                float taken = 0.0f;
                for (const BrushTap& t : brush) {
                    const int cx = ix + t.dx;
                    const int cy = iy + t.dy;
                    if (!g.writable(old.face, cx, cy))
                        continue;
                    const size_t i = g.cell(old.face, cx, cy);
                    const float a = amount * t.weight;
                    heights[i] -= a;
                    if (maps.eroded)
                        maps.eroded[i] += a;
                    taken += a;
                }
                sediment += taken;
            }

            speed = std::sqrt(std::fmax(speed * speed + drop_m * p.gravity, 0.0f));
            water *= 1.0f - p.evaporation;
        }
    }
}

template <class Grid>
void runThermal(const Grid& g, int faces, int w, int h, const mf_thermal_params& p, float* heights,
                float* moved)
{
    struct Neighbour {
        int dx, dy;
        float limit; // height difference talus allows over this distance
    };
    const float diag = p.cell_size * 1.41421356f;
    const Neighbour nb[8] = {
        {-1, -1, p.talus * diag}, {0, -1, p.talus * p.cell_size}, {1, -1, p.talus * diag},
        {-1, 0, p.talus * p.cell_size}, {1, 0, p.talus * p.cell_size},
        {-1, 1, p.talus * diag}, {0, 1, p.talus * p.cell_size}, {1, 1, p.talus * diag},
    };
    const size_t cells = size_t(faces) * size_t(w) * size_t(h);
    std::vector<float> snapshot(cells);
    for (uint32_t it = 0; it < p.iterations; ++it) {
        std::memcpy(snapshot.data(), heights, cells * sizeof(float));
        bool any = false;
        for (int f = 0; f < faces; ++f) {
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    if (!g.writable(f, x, y))
                        continue;
                    const size_t i = g.cell(f, x, y);
                    const float hi = snapshot[i];
                    size_t to[8];
                    float excess[8];
                    float sum = 0.0f;
                    float most = 0.0f;
                    for (int k = 0; k < 8; ++k) {
                        const int nx = x + nb[k].dx;
                        const int ny = y + nb[k].dy;
                        to[k] = g.cell(f, nx, ny);
                        const float e = g.writable(f, nx, ny) && to[k] != i
                                            ? hi - snapshot[to[k]] - nb[k].limit
                                            : 0.0f;
                        excess[k] = e > 0.0f ? e : 0.0f;
                        sum += excess[k];
                        most = std::fmax(most, excess[k]);
                    }
                    if (!(sum > 0.0f))
                        continue;
                    // Half the steepest excess evens that pair; less keeps
                    // cells shedding to several neighbours at once from
                    // overshooting.
                    const float amount = p.rate * 0.5f * most;
                    heights[i] -= amount;
                    if (moved)
                        moved[i] += amount;
                    for (int k = 0; k < 8; ++k)
                        if (excess[k] > 0.0f)
                            heights[to[k]] += amount * excess[k] / sum;
                    any = true;
                }
            }
        }
        if (!any)
            break;
    }
}

bool validHeights(const float* heights, size_t cells)
{
    for (size_t i = 0; i < cells; ++i)
        if (!isFinite(heights[i]))
            return false;
    return true;
}

void zeroMaps(const mf_erosion_maps& maps, size_t cells)
{
    for (float* map : {maps.eroded, maps.deposited, maps.flow})
        if (map)
            std::memset(map, 0, cells * sizeof(float));
}

} // namespace

bool isValid(const mf_erosion_params& p)
{
    return p.max_steps >= 1 && p.cell_size > 0.0f && isFinite(p.cell_size) && p.inertia >= 0.0f
        && p.inertia < 1.0f && p.capacity >= 0.0f && isFinite(p.capacity) && p.min_slope >= 0.0f
        && isFinite(p.min_slope) && inRange(p.erode_rate, 0.0f, 1.0f) && inRange(p.deposit_rate, 0.0f, 1.0f)
        && p.evaporation >= 0.0f && p.evaporation < 1.0f && p.gravity > 0.0f && isFinite(p.gravity)
        && p.radius >= 0.0f && isFinite(p.radius) && p.initial_water > 0.0f && isFinite(p.initial_water)
        && p.initial_speed >= 0.0f && isFinite(p.initial_speed);
}

bool isValid(const mf_thermal_params& p)
{
    return p.cell_size > 0.0f && isFinite(p.cell_size) && p.talus >= 0.0f && isFinite(p.talus) && p.rate > 0.0f
        && p.rate <= 1.0f;
}

bool isValid(const mf_planet_erosion_params& p)
{
    mf_erosion_params d = p.droplets;
    mf_thermal_params t = p.thermal;
    d.cell_size = 1.0f; // derived from the planet
    t.cell_size = 1.0f;
    return p.resolution >= 2 && p.resolution <= 4096 && p.passes >= 1 && isValid(d) && isValid(t);
}

std::vector<float> bakePlanetErosion(const sde::SdePlanet& planet, const mf_planet_erosion_params& params)
{
    const uint32_t n = params.resolution;
    const CubeGrid g{int(n)};
    sde::SdePlanet bare = planet;
    bare.erosion = nullptr;
    bare.erosionSize = 0u;
    const size_t cells = size_t(6) * n * n;
    std::vector<float> before(cells);
    for (int f = 0; f < 6; ++f)
        for (uint32_t y = 0; y < n; ++y)
            for (uint32_t x = 0; x < n; ++x) {
                const sde::float3 d = g.direction(f, float(x), float(y));
                before[g.index(f, int(x), int(y))] =
                    sde::sdePlanetHeight(bare, d * (1.0f / sde::length(d)));
            }

    // A quarter of the circumference per face edge; texels near the face
    // corners are smaller, but under 1.5x.
    const float cell = planet.radius * 1.57079633f / float(n);
    std::vector<float> heights = before;
    for (uint32_t pass = 0; pass < params.passes; ++pass) {
        mf_erosion_params d = params.droplets;
        d.cell_size = cell;
        d.droplets = params.droplets.droplets / params.passes + (pass < params.droplets.droplets % params.passes);
        d.seed = params.droplets.seed + pass * 7919u;
        runDroplets(g, d, heights.data(), {nullptr, nullptr, nullptr});
        mf_thermal_params t = params.thermal;
        t.cell_size = cell;
        t.iterations = params.thermal.iterations / params.passes + (pass < params.thermal.iterations % params.passes);
        if (t.iterations > 0)
            runThermal(g, 6, int(n), int(n), t, heights.data(), nullptr);
    }
    for (size_t i = 0; i < cells; ++i)
        heights[i] -= before[i];
    return heights;
}

} // namespace manifold

extern "C" {

void mf_default_erosion_params(mf_erosion_params* out_params)
{
    if (!out_params)
        return;
    mf_erosion_params& p = *out_params;
    p.droplets = 200000u;
    p.seed = 1u;
    p.max_steps = 64u;
    p.cell_size = 4.0f;
    p.inertia = 0.3f;
    p.capacity = 2.0f;
    p.min_slope = 0.01f;
    p.erode_rate = 0.1f;
    p.deposit_rate = 0.05f;
    p.evaporation = 0.02f;
    p.gravity = 9.81f;
    p.radius = 8.0f;
    p.initial_water = 1.0f;
    p.initial_speed = 1.0f;
}

mf_result mf_erode_droplets(const mf_erosion_params* params, uint32_t width, uint32_t height, float* heights,
                            const mf_erosion_maps* out_maps)
{
    using namespace manifold;
    if (!params || !heights || width < 2 || height < 2 || !isValid(*params))
        return MF_ERROR_INVALID_ARGUMENT;
    const size_t cells = size_t(width) * size_t(height);
    if (!validHeights(heights, cells))
        return MF_ERROR_INVALID_ARGUMENT;
    const mf_erosion_maps maps = out_maps ? *out_maps : mf_erosion_maps{nullptr, nullptr, nullptr};
    zeroMaps(maps, cells);
    runDroplets(TileGrid{int(width), int(height)}, *params, heights, maps);
    return MF_OK;
}

void mf_default_thermal_params(mf_thermal_params* out_params)
{
    if (out_params)
        *out_params = {40u, 4.0f, 0.7f, 0.5f}; // talus 0.7: about 35 degrees, loose rock
}

mf_result mf_erode_thermal(const mf_thermal_params* params, uint32_t width, uint32_t height, float* heights,
                           float* out_moved)
{
    using namespace manifold;
    if (!params || !heights || width < 2 || height < 2 || !isValid(*params))
        return MF_ERROR_INVALID_ARGUMENT;
    const size_t cells = size_t(width) * size_t(height);
    if (!validHeights(heights, cells))
        return MF_ERROR_INVALID_ARGUMENT;
    if (out_moved)
        std::memset(out_moved, 0, cells * sizeof(float));
    runThermal(TileGrid{int(width), int(height)}, 1, int(width), int(height), *params, heights, out_moved);
    return MF_OK;
}

} // extern "C"
