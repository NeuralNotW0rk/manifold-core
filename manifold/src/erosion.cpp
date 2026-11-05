// Droplet hydraulic erosion (Hans Theobald Beyer, "Implementation of a method
// for hydraulic erosion", 2015), on the CPU. It's the reference: slow,
// sequential and deterministic, for baking tiles and for making training
// pairs an ML model can learn to reproduce in one pass.
#include "manifold.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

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

bool isValid(const mf_erosion_params& p)
{
    return p.max_steps >= 1 && p.cell_size > 0.0f && isFinite(p.cell_size) && p.inertia >= 0.0f
        && p.inertia < 1.0f && p.capacity >= 0.0f && isFinite(p.capacity) && p.min_slope >= 0.0f
        && isFinite(p.min_slope) && inRange(p.erode_rate, 0.0f, 1.0f) && inRange(p.deposit_rate, 0.0f, 1.0f)
        && p.evaporation >= 0.0f && p.evaporation < 1.0f && p.gravity > 0.0f && isFinite(p.gravity)
        && p.radius >= 0.0f && isFinite(p.radius) && p.initial_water > 0.0f && isFinite(p.initial_water)
        && p.initial_speed >= 0.0f && isFinite(p.initial_speed);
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

struct Tile {
    uint32_t w, h;
    float* heights;

    float at(int x, int y) const { return heights[size_t(y) * w + size_t(x)]; }

    // Bilinear height at (x, y) in cells, and its gradient in metres per cell.
    // The caller keeps 0 <= x < w - 1 and 0 <= y < h - 1.
    void sample(float x, float y, float& height, float& gx, float& gy) const
    {
        const int ix = int(x);
        const int iy = int(y);
        const float u = x - float(ix);
        const float v = y - float(iy);
        const float h00 = at(ix, iy);
        const float h10 = at(ix + 1, iy);
        const float h01 = at(ix, iy + 1);
        const float h11 = at(ix + 1, iy + 1);
        gx = (h10 - h00) * (1.0f - v) + (h11 - h01) * v;
        gy = (h01 - h00) * (1.0f - u) + (h11 - h10) * u;
        height = h00 * (1.0f - u) * (1.0f - v) + h10 * u * (1.0f - v) + h01 * (1.0f - u) * v + h11 * u * v;
    }
};

// A cell offset from a droplet's node and its share of what the droplet erodes.
struct BrushTap {
    int dx, dy;
    float weight;
};

// Weights fall off linearly to zero at radius cells, sum to 1 and are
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

} // namespace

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
    if (!params || !heights || width < 2 || height < 2 || !isValid(*params))
        return MF_ERROR_INVALID_ARGUMENT;
    const size_t cells = size_t(width) * size_t(height);
    for (size_t i = 0; i < cells; ++i)
        if (!isFinite(heights[i]))
            return MF_ERROR_INVALID_ARGUMENT;

    const mf_erosion_params& p = *params;
    float* eroded = out_maps ? out_maps->eroded : nullptr;
    float* deposited = out_maps ? out_maps->deposited : nullptr;
    float* flow = out_maps ? out_maps->flow : nullptr;
    for (float* map : {eroded, deposited, flow})
        if (map)
            std::memset(map, 0, cells * sizeof(float));

    const Tile tile{width, height, heights};
    const std::vector<BrushTap> brush = makeBrush(p.radius / p.cell_size);
    const float limitX = float(width - 1);
    const float limitY = float(height - 1);
    const float invCell = 1.0f / p.cell_size;
    Rng rng(p.seed);

    // The outermost ring of cells is held fixed: it's the base level water
    // drains to. Without it, cells at the edge erode with nothing below them
    // and canyons cut in from the border without limit.
    auto interior = [&](int cx, int cy) {
        return cx > 0 && cy > 0 && cx < int(width) - 1 && cy < int(height) - 1;
    };
    auto deposit = [&](int ix, int iy, float u, float v, float amount) {
        const float w[4] = {(1.0f - u) * (1.0f - v), u * (1.0f - v), (1.0f - u) * v, u * v};
        for (int k = 0; k < 4; ++k) {
            const int cx = ix + (k & 1);
            const int cy = iy + (k >> 1);
            if (!interior(cx, cy))
                continue;
            const size_t i = size_t(cy) * width + size_t(cx);
            heights[i] += amount * w[k];
            if (deposited)
                deposited[i] += amount * w[k];
        }
    };

    for (uint32_t drop = 0; drop < p.droplets; ++drop) {
        float x = rng.unit() * limitX;
        float y = rng.unit() * limitY;
        float dirX = 0.0f;
        float dirY = 0.0f;
        float speed = p.initial_speed;
        float water = p.initial_water;
        float sediment = 0.0f;

        for (uint32_t step = 0; step < p.max_steps; ++step) {
            const int ix = int(x);
            const int iy = int(y);
            const float u = x - float(ix);
            const float v = y - float(iy);
            float h0, gx, gy;
            tile.sample(x, y, h0, gx, gy);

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

            if (flow) {
                const int nx = u < 0.5f ? ix : ix + 1;
                const int ny = v < 0.5f ? iy : iy + 1;
                flow[size_t(ny) * width + size_t(nx)] += water;
            }

            x += dirX;
            y += dirY;
            // Leaving the tile takes the sediment with it.
            if (!(x >= 0.0f && x < limitX && y >= 0.0f && y < limitY))
                break;

            float h1, unusedX, unusedY;
            tile.sample(x, y, h1, unusedX, unusedY);
            const float drop_m = h0 - h1; // metres fallen this step; negative going uphill

            const float slope = std::fmax(drop_m * invCell, p.min_slope);
            const float carry = slope * speed * water * p.capacity;

            if (drop_m < 0.0f || sediment > carry) {
                // Uphill: fill the pit behind, up to the droplet's new height.
                // Otherwise drop part of what's beyond capacity.
                const float amount = drop_m < 0.0f ? std::fmin(-drop_m, sediment)
                                                   : (sediment - carry) * p.deposit_rate;
                sediment -= amount;
                deposit(ix, iy, u, v, amount);
            } else {
                // Never dig deeper than the droplet fell, or it carves pits.
                const float amount = std::fmin((carry - sediment) * p.erode_rate, drop_m);
                float taken = 0.0f;
                for (const BrushTap& t : brush) {
                    const int cx = ix + t.dx;
                    const int cy = iy + t.dy;
                    if (!interior(cx, cy))
                        continue;
                    const size_t i = size_t(cy) * width + size_t(cx);
                    const float a = amount * t.weight;
                    heights[i] -= a;
                    if (eroded)
                        eroded[i] += a;
                    taken += a;
                }
                sediment += taken;
            }

            speed = std::sqrt(std::fmax(speed * speed + drop_m * p.gravity, 0.0f));
            water *= 1.0f - p.evaporation;
        }
    }
    return MF_OK;
}

} // extern "C"
