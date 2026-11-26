// Droplet hydraulic erosion (Hans Theobald Beyer, "Implementation of a method
// for hydraulic erosion", 2015) and thermal slumping, on the CPU. It's the
// reference: slow, sequential and deterministic, for baking the planet and
// for making training pairs an ML model can learn to reproduce in one pass.
//
// Both run over a grid: a flat tile whose outer ring is held fixed, or the
// six faces of the planet's cube-sphere, where droplets and slumping carry
// on across face edges. The planet has no border to drain to, so it gets a
// sea instead, and lakes wherever the ground holds water (priority-flood,
// Barnes, Lehman and Mulla 2014); a lake's outlet can be cut down to drain
// it, and droplets drop their sediment where they reach standing water.
// Rivers cut valleys by stream power, the more the more ground drains
// through them, solved implicitly down the flood's drainage tree (Braun and
// Willett 2013).
#include "erosion.h"
#include "parallel.h"

#include "sde/sde_cpu.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <queue>
#include <utility>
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
//   Pos at(i)                  the centre of the texel cell() numbered i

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
    Pos at(size_t i) const { return {0, float(i % size_t(w)), float(i / size_t(w))}; }
    size_t index(int, int x, int y) const { return size_t(y) * size_t(w) + size_t(x); }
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
    Pos at(size_t i) const
    {
        const size_t nn = size_t(n) * size_t(n);
        return {int(i / nn), float(i % size_t(n)), float((i % nn) / size_t(n))};
    }
};

constexpr uint32_t kNone = 0xffffffffu;

// Channels, where stream power cuts, begin where this share of river_area
// drains.
constexpr float kChannelShare = 0.1f;

// Slumping iterations after each round of cutting outlets or valleys.
constexpr uint32_t kBreachSlumps = 8;

// Steepest slope (m/m, about 19 degrees) the banks of a fresh cut hold:
// soil, gentler than the rock talus mf_thermal_params sets.
constexpr float kBankTalus = 0.35f;

// How many cells either side of a fresh cut count as its banks, and slump.
constexpr int kBankReach = 3;

// The deepest river, in river_depths.
constexpr float kMaxRiverDepths = 6.0f;

using Water = Routing;

// The 8 texels around i (some may repeat, or be i, at the cube's corners).
void neighbours(const CubeGrid& g, uint32_t i, uint32_t out[8])
{
    const uint32_t n = uint32_t(g.n);
    const uint32_t x = i % n;
    const uint32_t y = (i / n) % n;
    if (x > 0 && y > 0 && x + 1 < n && y + 1 < n) {
        out[0] = i - n - 1;
        out[1] = i - n;
        out[2] = i - n + 1;
        out[3] = i - 1;
        out[4] = i + 1;
        out[5] = i + n - 1;
        out[6] = i + n;
        out[7] = i + n + 1;
        return;
    }
    const Pos p = g.at(i);
    int k = 0;
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx)
            if (dx || dy)
                out[k++] = uint32_t(g.cell(p.face, int(x) + dx, int(y) + dy));
}

// The 8 cells around i on a tile (clamped at its edge, so some repeat or
// are i).
void neighbours(const TileGrid& g, uint32_t i, uint32_t out[8])
{
    const Pos p = g.at(i);
    int k = 0;
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx)
            if (dx || dy)
                out[k++] = uint32_t(g.cell(0, int(p.x) + dx, int(p.y) + dy));
}

// Routes heights over a grid (see route() in drainage.h): from the sea
// with standing water, and from outlets if given; with neither, from the
// lowest texel.
template <class Grid>
Water flood(const Grid& g, const std::vector<float>& heights, float sea, bool standing,
            const std::vector<uint32_t>* outlets = nullptr)
{
    return route(
        heights, sea, standing,
        [&g](uint32_t c, auto&& f) {
            uint32_t around[8];
            neighbours(g, c, around);
            // around[] lists diagonals at 0, 2, 5 and 7.
            for (int k = 0; k < 8; ++k)
                f(around[k], (k == 0 || k == 2 || k == 5 || k == 7) ? 0.70710678f : 1.0f);
        },
        outlets);
}

// Square metres of ground draining through each texel, itself included:
// each texel's own area passed down the tree, ridges first.
std::vector<float> drainage(const Water& w, float texelArea)
{
    std::vector<float> area(w.down.size(), texelArea);
    for (size_t k = w.order.size(); k-- > 0;) {
        const uint32_t c = w.order[k];
        if (w.down[c] != kNone)
            area[w.down[c]] += area[c];
    }
    return area;
}

// Metres between texel centres a and b, neighbours on the grid.
template <class Grid>
float stepLength(const Grid& g, uint32_t a, uint32_t b, float cell)
{
    const Pos p = g.at(a);
    const Pos q = g.at(b);
    const bool diagonal = p.face == q.face && p.x != q.x && p.y != q.y;
    return diagonal ? cell * 1.41421356f : cell;
}

// One implicit step of stream-power erosion, dh/dt = -K A^0.5 S, with
// strength = K dt (A^0.5 / length is unitless, so it is too). Texels are
// solved from the sea up, each against its downstream neighbour's new
// height, which keeps any strength stable: the bed never drops under the
// texel it drains to. Water is the base level: the sea and lakes don't
// erode, and a stream into one cuts down only to its surface. Only
// channels erode, where at least channelArea drains: hillsides are the
// droplets' and slumping's.
template <class Grid>
void streamPower(const Grid& g, const Water& w, const std::vector<float>& area, float strength, float cell,
                 float channelArea, std::vector<float>& heights)
{
    for (uint32_t c : w.order) {
        const uint32_t r = w.down[c];
        if (r == kNone || area[c] < channelArea || w.wet(c))
            continue;
        const float base = w.wet(r) ? w.level[r] : heights[r];
        if (!(heights[c] > base))
            continue;
        const float f = strength * std::sqrt(area[c]) / stepLength(g, c, r, cell);
        heights[c] = (heights[c] + f * base) / (1.0f + f);
    }
}

// Cuts each lake's outlet down to drain it: the path from its spill texel
// towards the sea is lowered to the lake's bottom, but never below floor
// (the ground before any cutting, less the deepest an outlet may be cut),
// nor where writable(i) says erosion may not. Returns whether anything
// changed. A lake that only partly drained can be cut again by flooding
// and breaching again.
template <class Writable>
bool breach(const Water& w, const std::vector<float>& floor, std::vector<float>& heights, Writable&& writable)
{
    const size_t cells = heights.size();
    constexpr float kDry = std::numeric_limits<float>::infinity();
    std::vector<float> bottom(cells, kDry); // by spill texel
    for (size_t i = 0; i < cells; ++i)
        if (w.spill[i] != kNone && w.wet(i))
            bottom[w.spill[i]] = std::fmin(bottom[w.spill[i]], heights[i]);
    bool changed = false;
    for (size_t s = 0; s < cells; ++s) {
        if (bottom[s] == kDry)
            continue;
        // Levels only fall towards the sea, so once one is at or under the
        // target the rest of the way is too.
        const float target = bottom[s];
        for (uint32_t p = uint32_t(s); p != kNone && w.level[p] > target; p = w.down[p]) {
            const float cut = std::fmax(target, floor[p]);
            if (heights[p] > cut && writable(p)) {
                heights[p] = cut;
                changed = true;
            }
        }
    }
    return changed;
}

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

// With lakes, a droplet that reaches standing water drops all it carries
// there (a delta) and stops at sea; in a lake it carries on, clear, from
// the lake's outlet, as the lake's overflow would.
template <class Grid>
void runDroplets(const Grid& g, const mf_erosion_params& p, float* heights, const mf_erosion_maps& maps,
                 const Water* lakes = nullptr)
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
            if (lakes) {
                const size_t at = g.cell(pos.face, int(std::floor(pos.x + 0.5f)), int(std::floor(pos.y + 0.5f)));
                if (lakes->wet(at)) {
                    deposit(pos, sediment);
                    sediment = 0.0f;
                    const uint32_t outlet = lakes->spill[at];
                    if (outlet == kNone)
                        break; // the sea
                    // Out over the rim, just past it on the far side (from
                    // the rim itself the slope leads back into the lake),
                    // heading the way the water drains.
                    const uint32_t past = lakes->down[outlet] != kNone ? lakes->down[outlet] : outlet;
                    const Pos rim = g.at(outlet);
                    pos = g.at(past);
                    dirX = dirY = 0.0f;
                    if (rim.face == pos.face) {
                        dirX = pos.x - rim.x;
                        dirY = pos.y - rim.y;
                    }
                    speed = p.initial_speed;
                    continue; // costs a step, so droplets can't loop forever
                }
            }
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
            if (lakes) {
                // Into standing water, a droplet falls only to its surface:
                // the lake or sea is the base level the stream can't cut
                // below (else a lake's busy outlet is dug out without end,
                // as the levels hold still all pass).
                const size_t into = g.cell(pos.face, int(std::floor(pos.x + 0.5f)), int(std::floor(pos.y + 0.5f)));
                if (lakes->wet(into))
                    h1 = std::fmax(h1, lakes->level[into]);
            }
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

// Thermal erosion, the same in every direction. A cell's slope is the
// steepest way down along x and along y combined (the upwind estimate:
// exact for a plane at any angle, and a spike above all four neighbours
// still reads steep), so slopes hold at talus whichever way they face, and
// a cone slumps round, not into the octagon that comparing each of the 8
// neighbours against talus on its own makes (it lets slopes between the
// grid's directions stand up to 8% steeper, which carves facets and
// terraces along them). What's over talus moves downhill, split between
// the x and y neighbours below by how steeply each way falls, so it goes
// down the true slope. Neighbours erosion may not change (a tile's border)
// count as no lower and get nothing.
template <class Grid>
void runThermal(const Grid& g, int faces, int w, int h, const mf_thermal_params& p, float* heights,
                float* moved, const uint8_t* only = nullptr)
{
    const float inv = 1.0f / p.cell_size;
    const size_t cells = size_t(faces) * size_t(w) * size_t(h);
    const size_t face = size_t(w) * size_t(h);
    const int dx[4] = {-1, 1, 0, 0}; // the neighbours at -x, +x, -y, +y
    const int dy[4] = {0, 0, -1, 1};
    std::vector<float> snapshot(cells);
    // Each face's moves are decided across the cores from the snapshot,
    // then applied in order, so the result is the same as one thread's.
    struct Move {
        float amount;   // 0 for none
        float give[4];  // amount times each neighbour's share
    };
    std::vector<Move> moves(face);
    for (uint32_t it = 0; it < p.iterations; ++it) {
        std::memcpy(snapshot.data(), heights, cells * sizeof(float));
        bool any = false;
        for (int f = 0; f < faces; ++f) {
            parallelRanges(size_t(h), [&](size_t y0, size_t y1) {
                for (int y = int(y0); y < int(y1); ++y) {
                    for (int x = 0; x < w; ++x) {
                        Move& m = moves[size_t(y) * size_t(w) + size_t(x)];
                        m.amount = 0.0f;
                        if (!g.writable(f, x, y) || (only && !only[g.cell(f, x, y)]))
                            continue;
                        const size_t i = g.cell(f, x, y);
                        const float hi = snapshot[i];
                        // Drops (slopes, m/m) to the four neighbours.
                        float drop[4];
                        for (int k = 0; k < 4; ++k) {
                            const int nx = x + dx[k];
                            const int ny = y + dy[k];
                            const size_t to = g.cell(f, nx, ny);
                            const float d = g.writable(f, nx, ny) && to != i ? (hi - snapshot[to]) * inv : 0.0f;
                            drop[k] = d > 0.0f ? d : 0.0f;
                        }
                        const float gx = std::fmax(drop[0], drop[1]);
                        const float gy = std::fmax(drop[2], drop[3]);
                        const float slope = std::sqrt(gx * gx + gy * gy);
                        if (!(slope > p.talus))
                            continue;
                        // Half the excess height over a cell's width, as for
                        // a pair of cells evening out; rate scales it.
                        m.amount = p.rate * 0.5f * (slope - p.talus) * p.cell_size;
                        // Shares: x and y by their slopes, then each between
                        // its two sides by how far each falls.
                        const float sx = drop[0] + drop[1];
                        const float sy = drop[2] + drop[3];
                        const float axes = gx + gy;
                        const float share[4] = {sx > 0.0f ? gx / axes * drop[0] / sx : 0.0f,
                                                sx > 0.0f ? gx / axes * drop[1] / sx : 0.0f,
                                                sy > 0.0f ? gy / axes * drop[2] / sy : 0.0f,
                                                sy > 0.0f ? gy / axes * drop[3] / sy : 0.0f};
                        for (int k = 0; k < 4; ++k)
                            m.give[k] = m.amount * share[k];
                    }
                }
            });
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const Move& m = moves[size_t(y) * size_t(w) + size_t(x)];
                    if (!(m.amount > 0.0f))
                        continue;
                    const size_t i = g.cell(f, x, y);
                    heights[i] -= m.amount;
                    if (moved)
                        moved[i] += m.amount;
                    for (int k = 0; k < 4; ++k)
                        if (m.give[k] > 0.0f)
                            heights[g.cell(f, x + dx[k], y + dy[k])] += m.give[k];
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

bool isValid(const mf_planet_erosion_params& p, float radius)
{
    mf_erosion_params d = p.droplets;
    mf_thermal_params t = p.thermal;
    d.cell_size = 1.0f; // derived from the planet
    t.cell_size = 1.0f;
    return p.resolution >= 2 && p.resolution <= 4096 && p.passes >= 1 && isValid(d) && isValid(t)
        && isFinite(p.sea_level) && p.outlet_incision >= 0.0f && isFinite(p.outlet_incision)
        && p.stream_power >= 0.0f && isFinite(p.stream_power) && p.river_area > 0.0f && isFinite(p.river_area)
        && p.river_depth >= 0.0f && isFinite(p.river_depth) && p.standing_water <= 1u && p.smoothing <= 16u
        && p.band_limit <= 1u
        && isValid(p.landscape, radius);
}

// Cells within kBankReach of any whose height fell from before to after: a
// fresh cut and its banks, which alone slump after it.
template <class Grid>
std::vector<uint8_t> nearCuts(const Grid& g, int faces, int w, int h, const std::vector<float>& before,
                              const std::vector<float>& after)
{
    std::vector<uint8_t> mask(after.size(), 0);
    for (int f = 0; f < faces; ++f)
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const size_t i = g.index(f, x, y);
                if (!(after[i] < before[i]))
                    continue;
                for (int dy = -kBankReach; dy <= kBankReach; ++dy)
                    for (int dx = -kBankReach; dx <= kBankReach; ++dx)
                        mask[g.cell(f, x + dx, y + dy)] = 1;
            }
    return mask;
}

// Times stages: lap(slot) adds the time since the last lap to slot.
struct Timer {
    std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point mark = began;
    void lap(float& slot)
    {
        const auto now = std::chrono::steady_clock::now();
        slot += std::chrono::duration<float, std::milli>(now - mark).count();
        mark = now;
    }
};

// The passes mf_erode_planet and mf_erode_tile share, over a grid of faces
// of w x h cells cell metres apart: route the water, cut lake outlets,
// stream power, droplets, slumping and smoothing, passes times; then route
// again and set the water mask, cutting river beds. heights are eroded in
// place; bake's drainage, kinds, water and drainsTo are set and its timing
// added to. outlets, if not null, are where water leaves besides the sea
// (route()); cells the grid says aren't writable never change.
template <class Grid>
void erodeGrid(const Grid& g, int faces, int w, int h, float cell, const mf_planet_erosion_params& params,
               const std::vector<uint32_t>* outlets, std::vector<float>& heights, PlanetBake& bake, Timer& timer)
{
    const size_t cells = size_t(faces) * size_t(w) * size_t(h);
    const bool standing = params.standing_water != 0;
    mf_planet_erosion_timing& time = bake.timing;
    auto writable = [&g](uint32_t i) {
        const Pos p = g.at(i);
        return g.writable(p.face, int(p.x), int(p.y));
    };
    // Outlets are never cut deeper than outlet_incision under the ground
    // before the passes. Without standing water there are no lakes
    // to drain, so none are cut.
    std::vector<float> floor;
    if (standing && params.outlet_incision > 0.0f) {
        floor = heights;
        for (float& f : floor)
            f -= params.outlet_incision;
    }
    // Floods, cuts outlets and floods again. One cut per round: a lake
    // whose outlet is cut can still hold smaller lakes behind ridges inside
    // it, and those are cut in later rounds. A cut leaves sheer walls (its
    // path drops to one height), so they slump before the flood again.
    mf_thermal_params slump = params.thermal;
    slump.cell_size = cell;
    slump.iterations = kBreachSlumps;
    slump.talus = std::fmin(slump.talus, kBankTalus);
    auto settle = [&] {
        timer.lap(time.finish_ms); // whatever ran since the last lap outside a stage
        Water routed = flood(g, heights, params.sea_level, standing, outlets);
        const std::vector<float> uncut = floor.empty() ? std::vector<float>() : heights;
        if (!floor.empty() && breach(routed, floor, heights, writable)) {
            // The cuts' banks slump, not the whole terrain.
            const std::vector<uint8_t> banks = nearCuts(g, faces, w, h, uncut, heights);
            runThermal(g, faces, w, h, slump, heights.data(), nullptr, banks.data());
            routed = flood(g, heights, params.sea_level, standing, outlets);
        }
        timer.lap(time.flood_ms);
        return routed;
    };

    const float texelArea = cell * cell;
    for (uint32_t pass = 0; pass < params.passes; ++pass) {
        const Water water = settle();
        // Valleys first, which the droplets then roughen. Cut into channels
        // a texel wide they'd be slots, so their banks slump right away.
        if (params.stream_power > 0.0f) {
            const std::vector<float> uncut = heights;
            streamPower(g, water, drainage(water, texelArea), params.stream_power / float(params.passes), cell,
                        params.river_area * kChannelShare, heights);
            const std::vector<uint8_t> banks = nearCuts(g, faces, w, h, uncut, heights);
            runThermal(g, faces, w, h, slump, heights.data(), nullptr, banks.data());
            timer.lap(time.stream_ms);
        }
        // Droplets and slumping leave detail a texel across, which can't be
        // drawn (bilinear blending makes it pyramids lined up on the grid),
        // so what they change in a pass is blurred, smoothing passes of a
        // 3x3 binomial kernel. Channels cut on purpose (outlets, stream
        // power, river beds) aren't, so lakes stay drained and beds sharp.
        const std::vector<float> unroughened = params.smoothing > 0 ? heights : std::vector<float>();
        mf_erosion_params d = params.droplets;
        d.cell_size = cell;
        // A brush under two texels wide digs pits a texel across, which
        // bilinear blending draws as pyramids lined up on the grid.
        d.radius = std::fmax(d.radius, 2.0f * cell);
        d.droplets = params.droplets.droplets / params.passes + (pass < params.droplets.droplets % params.passes);
        d.seed = params.droplets.seed + pass * 7919u;
        runDroplets(g, d, heights.data(), {nullptr, nullptr, nullptr}, standing ? &water : nullptr);
        timer.lap(time.droplet_ms);
        mf_thermal_params t = params.thermal;
        t.cell_size = cell;
        t.iterations = params.thermal.iterations / params.passes + (pass < params.thermal.iterations % params.passes);
        if (t.iterations > 0)
            runThermal(g, faces, w, h, t, heights.data(), nullptr);
        timer.lap(time.thermal_ms);
        for (uint32_t s = 0; s < params.smoothing; ++s) {
            std::vector<float> change(cells);
            for (size_t i = 0; i < cells; ++i)
                change[i] = heights[i] - unroughened[i];
            parallelRanges(size_t(faces) * size_t(h), [&](size_t r0, size_t r1) {
                for (size_t r = r0; r < r1; ++r) {
                    const int f = int(r / size_t(h));
                    const int y = int(r % size_t(h));
                    for (int x = 0; x < w; ++x) {
                        if (!g.writable(f, x, y))
                            continue;
                        float sum = 0.0f;
                        for (int dy = -1; dy <= 1; ++dy)
                            for (int dx = -1; dx <= 1; ++dx)
                                sum += change[g.cell(f, x + dx, y + dy)] * float((dx ? 1 : 2) * (dy ? 1 : 2));
                        const size_t i = g.index(f, x, y);
                        heights[i] = unroughened[i] + sum * (1.0f / 16.0f);
                    }
                }
            });
        }
        timer.lap(time.thermal_ms);
    }
    Water water = settle();
    bake.drainage = drainage(water, texelArea);
    bake.kinds.assign(cells, MF_WATER_NONE);
    for (size_t i = 0; i < cells; ++i) {
        if (water.wet(i))
            bake.kinds[i] = water.spill[i] == kNone ? MF_WATER_SEA : MF_WATER_LAKE;
        else if (bake.drainage[i] >= params.river_area && writable(uint32_t(i))) {
            // A bed under bank-full water, deeper downstream as rivers are
            // (depth ~ discharge^0.4).
            bake.kinds[i] = MF_WATER_RIVER;
            const float depth = params.river_depth * std::pow(bake.drainage[i] / params.river_area, 0.4f);
            water.level[i] = heights[i];
            heights[i] -= std::fmin(depth, kMaxRiverDepths * params.river_depth);
        }
    }
    // A river stepping diagonally would leave a ridge at the two other
    // corners of the step, between pools. The lower of them is cut too, its
    // surface the mean of the step's and as deep as the river upstream, so
    // channels join edge to edge. If its ground already lies lower than
    // that bed would, the water there is only as deep as the river, over
    // its own ground.
    for (size_t i = 0; i < cells; ++i) {
        const uint32_t r = water.down[i];
        if (bake.kinds[i] != MF_WATER_RIVER || r == kNone)
            continue;
        const Pos a = g.at(i);
        const Pos b = g.at(r);
        if (a.face != b.face || a.x == b.x || a.y == b.y)
            continue;
        const size_t o1 = g.index(a.face, int(b.x), int(a.y));
        const size_t o2 = g.index(a.face, int(a.x), int(b.y));
        if (bake.kinds[o1] != MF_WATER_NONE || bake.kinds[o2] != MF_WATER_NONE)
            continue; // already joined
        if (!writable(uint32_t(o1)) || !writable(uint32_t(o2)))
            continue;
        const size_t o = heights[o1] <= heights[o2] ? o1 : o2;
        bake.kinds[o] = MF_WATER_RIVER;
        const float depth = water.level[i] - heights[i];
        water.level[o] = 0.5f * (water.level[i] + water.level[r]);
        heights[o] = std::fmin(heights[o], water.level[o] - depth);
        water.level[o] = std::fmin(water.level[o], heights[o] + depth);
    }
    bake.water = std::move(water.level);
    bake.drainsTo = std::move(water.down);
}

PlanetBake bakePlanetErosion(const sde::SdePlanet& planet, const mf_planet_erosion_params& params)
{
    const uint32_t n = params.resolution;
    const CubeGrid g{int(n)};
    sde::SdePlanet bare = planet;
    bare.erosion = nullptr;
    bare.erosionSize = 0u;
    const size_t cells = size_t(6) * n * n;
    PlanetBake bake;
    mf_planet_erosion_timing& time = bake.timing;
    Timer timer;
    // A quarter of the circumference per face edge; texels near the face
    // corners are smaller, but under 1.5x.
    const float cell = planet.radius * 1.57079633f / float(n);
    // The ground erosion works on. Band-limited, without the octaves finer
    // than two texels: erosion flattening detail the texels can't hold
    // would store the change that cancels it only at their centres, and
    // leave a pattern a texel across between them. Drawn, the noise is
    // exact and the change is added to it, so that detail rides on top of
    // the eroded ground, untouched.
    const float finest = params.band_limit ? 0.5f / cell : 3.0e38f;
    std::vector<float> before(cells);
    parallelRanges(size_t(6) * n, [&](size_t r0, size_t r1) {
        for (size_t r = r0; r < r1; ++r) {
            const int f = int(r / n);
            const uint32_t y = uint32_t(r % n);
            for (uint32_t x = 0; x < n; ++x) {
                const sde::float3 d = g.direction(f, float(x), float(y));
                before[g.index(f, int(x), int(y))] = sde::sdePlanetShape(bare, d * (1.0f / sde::length(d)), finest);
            }
        }
    });
    std::vector<float> heights = before;
    const bool standing = params.standing_water != 0;
    timer.lap(time.sample_ms);

    // The landscape stage first: the coarse network erodes, and what it
    // took off (or laid down) is spread over the texels smoothly, so the
    // fine noise rides on the new valleys.
    if (params.landscape.duration > 0.0f) {
        auto net = std::make_shared<DrainageNetwork>(
            evolveLandscape(bare, params.landscape, standing, params.sea_level));
        timer.lap(time.landscape_ms);
        std::vector<float> change(net->heights.size());
        for (size_t i = 0; i < change.size(); ++i)
            change[i] = net->heights[i] - net->initial[i];
        parallelRanges(size_t(6) * n, [&](size_t r0, size_t r1) {
            MeshSampler sample(net->mesh); // its walk is its own
            for (size_t r = r0; r < r1; ++r) {
                const int f = int(r / n);
                const uint32_t y = uint32_t(r % n);
                sample.reset(); // each row the same, however rows are split between threads
                for (uint32_t x = 0; x < n; ++x) {
                    const sde::float3 d = g.direction(f, float(x), float(y));
                    heights[g.index(f, int(x), int(y))] += sample(d * (1.0f / sde::length(d)), change);
                }
            }
        });
        bake.landscape = std::move(net);
        timer.lap(time.blend_ms);
    }

    erodeGrid(g, 6, int(n), int(n), cell, params, nullptr, heights, bake, timer);
    for (size_t i = 0; i < cells; ++i)
        heights[i] -= before[i];
    bake.offsets = std::move(heights);
    timer.lap(time.finish_ms);
    time.total_ms = std::chrono::duration<float, std::milli>(timer.mark - timer.began).count();
    return bake;
}

std::vector<float> splineCoefficients(const std::vector<float>& offsets, uint32_t n)
{
    // Unser's recursive filter (Unser, Aldroubi and Eden 1991): a causal
    // then an anticausal pass with pole z, gain 6, on mirrored ends.
    const double z = std::sqrt(3.0) - 2.0;
    std::vector<float> c(offsets.size());
    auto line = [&](double* v, uint32_t len) {
        for (uint32_t k = 0; k < len; ++k)
            v[k] *= 6.0;
        if (len == 1)
            return;
        // Causal start: the mirrored sum, cut where z^k is negligible.
        double sum = v[0], zk = z;
        for (uint32_t k = 1; k < len && k < 40; ++k, zk *= z)
            sum += zk * v[k];
        v[0] = sum;
        for (uint32_t k = 1; k < len; ++k)
            v[k] += z * v[k - 1];
        v[len - 1] = (z / (z * z - 1.0)) * (v[len - 1] + z * v[len - 2]);
        for (uint32_t k = len - 1; k-- > 0;)
            v[k] = z * (v[k + 1] - v[k]);
    };
    const size_t face = size_t(n) * n;
    parallelRanges(size_t(6) * n, [&](size_t r0, size_t r1) {
        std::vector<double> v(n);
        for (size_t r = r0; r < r1; ++r) { // rows
            const float* in = offsets.data() + r * n;
            for (uint32_t x = 0; x < n; ++x)
                v[x] = in[x];
            line(v.data(), n);
            for (uint32_t x = 0; x < n; ++x)
                c[r * n + x] = float(v[x]);
        }
    });
    parallelRanges(size_t(6) * n, [&](size_t r0, size_t r1) {
        std::vector<double> v(n);
        for (size_t r = r0; r < r1; ++r) { // columns: face r / n, column r % n
            float* base = c.data() + (r / n) * face + r % n;
            for (uint32_t y = 0; y < n; ++y)
                v[y] = base[size_t(y) * n];
            line(v.data(), n);
            for (uint32_t y = 0; y < n; ++y)
                base[size_t(y) * n] = float(v[y]);
        }
    });
    return c;
}

PlanetBake erodeTile(const mf_planet_erosion_params& params, uint32_t size, float cell, std::vector<float>& heights)
{
    const TileGrid g{int(size), int(size)};
    PlanetBake bake;
    Timer timer;
    // The outer ring: fixed, and where water leaves, as at a map's edge.
    std::vector<uint32_t> outlets;
    for (uint32_t y = 0; y < size; ++y)
        for (uint32_t x = 0; x < size; ++x)
            if (!g.writable(0, int(x), int(y)))
                outlets.push_back(y * size + x);
    erodeGrid(g, 1, int(size), int(size), cell, params, &outlets, heights, bake, timer);
    timer.lap(bake.timing.finish_ms);
    bake.timing.total_ms = std::chrono::duration<float, std::milli>(timer.mark - timer.began).count();
    return bake;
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
