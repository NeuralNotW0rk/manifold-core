// manifold_lab: a quick bench for erosion. Cuts a square tile from the
// planet's terrain, erodes it with mf_erode_tile (the planet bake's own
// passes, with the tile's edge as the outlet) and writes a contact sheet,
// lab.png, in seconds: one row per run, the bare terrain first, with
//   - the tile, hillshaded;
//   - a close-up of its middle, drawn as the GPU draws it: the noise
//     exact at every pixel, erosion's change blended bilinearly between
//     cells, so artifacts of the cell grid show as they would in Godot;
//   - the change: red lowered, green raised, on one scale for all rows;
//   - the water: rivers blue, lakes cyan, the sea dark blue, over the
//     hillshade.
// Each run prints its stage times and a few numbers to compare.
//
//   manifold_lab [--out DIR] [--size N] [--cell M] [--dir X,Y,Z] [--zoom N]
//                [--amplitude M] [--frequency F] [--octaves N] [--planet-seed S]
//                [--set NAME=VALUE]... [--vary NAME=V1,V2,...]
//
// --size cells across (default 512), --cell metres between them (default
// the planet bake's texel at 1024, about 7.7 m), --dir where on the planet
// the tile is cut (it's flat, tangent there), --zoom cells across the
// close-up (default 64). --amplitude, --frequency, --octaves and
// --planet-seed set mf_planet_params.
//
// --set and --vary take erosion settings (mf_planet_erosion_params) by
// name: droplets (per cell), steps, capacity, erode, deposit, radius,
// inertia, evaporation, gravity, talus, thermal (iterations), rate,
// passes, sea, standing (0 or 1), incision, stream, river-area,
// river-depth, smoothing, seed; and the lab's own:
//   band  1 erodes the terrain with the octaves finer than two cells left
//         out (what the grid can hold), and draws them back on top
//         untouched; 0 erodes the terrain as sampled at each cell, as the
//         planet bake does.
//   draw  how the close-up blends erosion's change between cells: 0
//         bilinear, as the GPU does now; 1 a cubic B-spline (smooth, no
//         creases at cell edges, a little softer).
// --set applies to every run; --vary makes one run per value, in order.
//
// --stages instead makes a row per process, each alone on the tile (the
// others off), then all of them together as set: droplets, slumping,
// stream power, standing water (the sea and lakes, with outlets cut),
// river beds.
#include "manifold.h"
#include "png.h"
#include "text.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace {

struct V3 {
    float x, y, z;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 normalize(V3 v) { return v * (1.0f / std::sqrt(dot(v, v))); }

bool parseDir(const char* s, V3& out)
{
    float* parts[3] = {&out.x, &out.y, &out.z};
    for (int i = 0; i < 3; ++i) {
        char* end = nullptr;
        *parts[i] = std::strtof(s, &end);
        if (end == s || (i < 2 && *end != ','))
            return false;
        s = end + 1;
    }
    return dot(out, out) > 0.0f;
}

// The lab's own settings (see above), and droplets per cell.
struct LabSettings {
    float dropletsPerCell = 1.0f;
    float band = 0.0f;
    float draw = 0.0f;
};

// Sets an erosion setting by name; false if there's no such name.
bool setParam(mf_planet_erosion_params& p, LabSettings& lab, const std::string& name, float v)
{
    if (name == "droplets") lab.dropletsPerCell = v;
    else if (name == "band") lab.band = v;
    else if (name == "draw") lab.draw = v;
    else if (name == "steps") p.droplets.max_steps = uint32_t(v);
    else if (name == "capacity") p.droplets.capacity = v;
    else if (name == "erode") p.droplets.erode_rate = v;
    else if (name == "deposit") p.droplets.deposit_rate = v;
    else if (name == "radius") p.droplets.radius = v;
    else if (name == "inertia") p.droplets.inertia = v;
    else if (name == "evaporation") p.droplets.evaporation = v;
    else if (name == "gravity") p.droplets.gravity = v;
    else if (name == "seed") p.droplets.seed = uint32_t(v);
    else if (name == "talus") p.thermal.talus = v;
    else if (name == "thermal") p.thermal.iterations = uint32_t(v);
    else if (name == "rate") p.thermal.rate = v;
    else if (name == "passes") p.passes = std::max(uint32_t(v), 1u);
    else if (name == "sea") p.sea_level = v;
    else if (name == "standing") p.standing_water = v != 0.0f ? 1u : 0u;
    else if (name == "incision") p.outlet_incision = v;
    else if (name == "stream") p.stream_power = v;
    else if (name == "river-area") p.river_area = v;
    else if (name == "river-depth") p.river_depth = v;
    else if (name == "smoothing") p.smoothing = uint32_t(v);
    else return false;
    return true;
}

// Splits "NAME=VALUE" (or "NAME=V1,V2,...").
bool splitAssign(const std::string& s, std::string& name, std::vector<float>& values)
{
    const size_t eq = s.find('=');
    if (eq == std::string::npos || eq == 0)
        return false;
    name = s.substr(0, eq);
    values.clear();
    const char* p = s.c_str() + eq + 1;
    while (*p) {
        char* end = nullptr;
        values.push_back(std::strtof(p, &end));
        if (end == p)
            return false;
        p = *end == ',' ? end + 1 : end;
    }
    return !values.empty();
}

float shade(float dhdx, float dhdy)
{
    const V3 normal = normalize({-dhdx, -dhdy, 1.0f});
    const V3 light = normalize({-1.0f, -1.0f, 1.2f});
    return std::clamp(0.15f + 0.85f * dot(normal, light), 0.0f, 1.0f);
}

// Hillshade of an n x n grid spaced cell metres, at (x, y).
float hillshade(const std::vector<float>& h, uint32_t n, uint32_t x, uint32_t y, float cell)
{
    const uint32_t x0 = x > 0 ? x - 1 : x, x1 = x + 1 < n ? x + 1 : x;
    const uint32_t y0 = y > 0 ? y - 1 : y, y1 = y + 1 < n ? y + 1 : y;
    return shade((h[y * n + x1] - h[y * n + x0]) / (float(x1 - x0) * cell),
                 (h[y1 * n + x] - h[y0 * n + x]) / (float(y1 - y0) * cell));
}

struct Run {
    std::string label;
    bool cubic = false;          // the close-up's blend (draw)
    std::vector<float> input;    // what erosion started from
    std::vector<float> heights;  // after erosion (the bare tile for the first row)
    std::vector<float> water;    // levels; empty for the bare row
    std::vector<uint8_t> kinds;
    std::vector<float> drainage;
    mf_planet_erosion_timing timing{};
    std::vector<std::string> notes; // drawn under the label
};

} // namespace

int main(int argc, char** argv)
{
    std::filesystem::path out = "lab_out";
    uint32_t size = 512;
    uint32_t zoom = 64;
    V3 dir{0.3f, 0.8f, 0.5f};
    mf_planet_params pp;
    mf_default_planet_params(&pp);
    float cell = pp.radius * 1.57079633f / 1024.0f; // the planet bake's texel at 1024
    mf_planet_erosion_params base;
    mf_default_planet_erosion_params(&base);
    LabSettings labSet;
    std::string varyName;
    std::vector<float> varyValues;
    bool stages = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--stages") {
            stages = true;
            continue;
        }
        const char* v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (!v) {
            std::fprintf(stderr, "missing value for %s\n", a.c_str());
            return 2;
        }
        const float f = float(std::atof(v));
        const uint32_t u = uint32_t(std::strtoul(v, nullptr, 10));
        if (a == "--out") out = v;
        else if (a == "--size") size = u;
        else if (a == "--cell") cell = f;
        else if (a == "--zoom") zoom = u;
        else if (a == "--dir") { if (!parseDir(v, dir)) { std::fprintf(stderr, "bad --dir\n"); return 2; } }
        else if (a == "--amplitude") pp.amplitude = f;
        else if (a == "--frequency") pp.frequency = f;
        else if (a == "--octaves") pp.octaves = u;
        else if (a == "--planet-seed") pp.seed = u;
        else if (a == "--set" || a == "--vary") {
            std::string name;
            std::vector<float> values;
            if (!splitAssign(v, name, values)) {
                std::fprintf(stderr, "%s wants NAME=VALUE, got %s\n", a.c_str(), v);
                return 2;
            }
            LabSettings probe = labSet;
            mf_planet_erosion_params check = base;
            if (!setParam(check, probe, name, values[0])) {
                std::fprintf(stderr, "no erosion setting called %s\n", name.c_str());
                return 2;
            }
            if (a == "--set") {
                setParam(base, labSet, name, values[0]);
            } else {
                varyName = name;
                varyValues = values;
            }
        } else {
            std::fprintf(stderr, "unknown option %s\n", a.c_str());
            return 2;
        }
        ++i;
    }
    if (size < 8 || zoom < 4 || zoom > size) {
        std::fprintf(stderr, "--size must be at least 8, and --zoom between 4 and --size\n");
        return 2;
    }
    struct RunSpec {
        std::string label;
        std::vector<std::pair<std::string, float>> settings;
        bool alone; // every process off first
    };
    std::vector<RunSpec> specs;
    if (stages) {
        specs = {{"droplets alone", {{"droplets", 1.0f}}, true},
                 {"slumping alone", {{"thermal", float(base.thermal.iterations)}}, true},
                 {"stream power alone", {{"stream", base.stream_power}}, true},
                 {"standing water alone", {{"standing", 1.0f}, {"incision", base.outlet_incision}}, true},
                 {"river beds alone", {{"river-depth", base.river_depth}}, true},
                 {"all together", {}, false}};
    } else if (varyName.empty()) {
        specs = {{"as set", {}, false}};
    } else {
        for (float value : varyValues) {
            char buf[64];
            std::snprintf(buf, sizeof buf, "%s=%g", varyName.c_str(), value);
            specs.push_back({buf, {{varyName, value}}, false});
        }
    }

    mf_context* ctx = nullptr;
    if (mf_create(&pp, &ctx) != MF_OK) {
        std::fprintf(stderr, "mf_create rejected the planet settings\n");
        return 1;
    }
    // A flat patch tangent to the sphere at dir; each sample is the terrain
    // straight below it. Close-up pixels too, so the noise is exact there.
    const V3 c = normalize(dir);
    const V3 helper = std::fabs(c.y) < 0.9f ? V3{0, 1, 0} : V3{1, 0, 0};
    const V3 t1 = normalize(cross(helper, c));
    const V3 t2 = cross(c, t1);
    auto sample = [&](uint32_t count, auto at) {
        std::vector<float> dirs(size_t(count) * 3), h(count);
        for (uint32_t i = 0; i < count; ++i) {
            float ox, oy;
            at(i, ox, oy);
            const V3 p = c * pp.radius + t1 * ox + t2 * oy;
            dirs[size_t(i) * 3] = p.x;
            dirs[size_t(i) * 3 + 1] = p.y;
            dirs[size_t(i) * 3 + 2] = p.z;
        }
        mf_planet_heights(ctx, dirs.data(), count, h.data());
        return h;
    };
    const size_t cells = size_t(size) * size;
    const float half = 0.5f * float(size - 1);
    const std::vector<float> bare = sample(uint32_t(cells), [&](uint32_t i, float& ox, float& oy) {
        ox = (float(i % size) - half) * cell;
        oy = (float(i / size) - half) * cell;
    });
    // The same, with the octaves finer than two cells left out.
    const std::vector<float> coarse = [&] {
        std::vector<float> dirs(cells * 3), h(cells);
        for (size_t i = 0; i < cells; ++i) {
            const V3 p = c * pp.radius + t1 * ((float(i % size) - half) * cell) + t2 * ((float(i / size) - half) * cell);
            dirs[i * 3] = p.x;
            dirs[i * 3 + 1] = p.y;
            dirs[i * 3 + 2] = p.z;
        }
        mf_planet_noise_below(ctx, dirs.data(), uint32_t(cells), 0.5f / cell, h.data());
        return h;
    }();
    // The close-up: zoom cells from the middle, px pixels per cell.
    const uint32_t px = std::max(1u, size / zoom);
    const uint32_t zw = zoom * px;
    const float z0 = float(size / 2 - zoom / 2); // its first cell
    const std::vector<float> fine = sample(zw * zw, [&](uint32_t i, float& ox, float& oy) {
        ox = (z0 + (float(i % zw) + 0.5f) / float(px) - 0.5f - half) * cell;
        oy = (z0 + (float(i / zw) + 0.5f) / float(px) - 0.5f - half) * cell;
    });
    mf_destroy(ctx);

    std::printf("tile %u x %u cells of %.2f m (%.1f km across), close-up %u cells; planet amplitude %.0f m, "
                "frequency %g /m, %u octaves, seed %u\n",
                size, size, cell, float(size) * cell * 1e-3f, zoom, pp.amplitude, pp.frequency, pp.octaves, pp.seed);

    std::vector<Run> runs;
    runs.push_back({"bare", false, bare, bare, {}, {}, {}, {}});
    for (const RunSpec& spec : specs) {
        mf_planet_erosion_params p = base;
        LabSettings run = labSet;
        const std::string& label = spec.label;
        if (spec.alone)
            for (const auto& [name, value] : std::vector<std::pair<std::string, float>>{
                     {"droplets", 0.0f}, {"thermal", 0.0f}, {"stream", 0.0f}, {"standing", 0.0f},
                     {"incision", 0.0f}, {"river-depth", 0.0f}, {"smoothing", 0.0f}})
                setParam(p, run, name, value);
        for (const auto& [name, value] : spec.settings)
            setParam(p, run, name, value);
        p.droplets.droplets = uint32_t(std::lround(double(run.dropletsPerCell) * double(cells)));
        const std::vector<float>& input = run.band != 0.0f ? coarse : bare;
        Run r{label, run.draw != 0.0f, input, input, std::vector<float>(cells), std::vector<uint8_t>(cells), std::vector<float>(cells), {}};
        if (mf_erode_tile(&p, size, cell, r.heights.data(), r.water.data(), r.kinds.data(), r.drainage.data(),
                          &r.timing) != MF_OK) {
            std::fprintf(stderr, "%s: mf_erode_tile rejected the settings\n", label.c_str());
            return 1;
        }
        runs.push_back(std::move(r));
    }

    // One scale for the change across all runs: the largest 99th percentile.
    float changeScale = 1e-3f;
    for (size_t k = 1; k < runs.size(); ++k) {
        std::vector<float> d(cells);
        for (size_t i = 0; i < cells; ++i)
            d[i] = std::fabs(runs[k].heights[i] - runs[k].input[i]);
        std::nth_element(d.begin(), d.begin() + ptrdiff_t(cells * 99 / 100), d.end());
        changeScale = std::max(changeScale, d[cells * 99 / 100]);
    }

    // The numbers: time by stage, how much moved, how rough a cell across
    // (each change's difference from the mean of its four neighbours), and
    // how much is river, lake and sea.
    for (size_t k = 1; k < runs.size(); ++k) {
        const Run& r = runs[k];
        double moved = 0.0, rough = 0.0;
        size_t river = 0, lake = 0, sea = 0;
        for (uint32_t y = 0; y < size; ++y)
            for (uint32_t x = 0; x < size; ++x) {
                const size_t i = size_t(y) * size + x;
                const float d = r.heights[i] - r.input[i];
                moved += std::fabs(d);
                if (x > 0 && y > 0 && x + 1 < size && y + 1 < size) {
                    auto ch = [&](size_t j) { return r.heights[j] - r.input[j]; };
                    rough += std::fabs(d - 0.25f * (ch(i - 1) + ch(i + 1) + ch(i - size) + ch(i + size)));
                }
                river += r.kinds[i] == MF_WATER_RIVER;
                lake += r.kinds[i] == MF_WATER_LAKE;
                sea += r.kinds[i] == MF_WATER_SEA;
            }
        const mf_planet_erosion_timing& t = r.timing;
        char a[96], b[96], secs[96];
        std::snprintf(a, sizeof a, "MOVED %.2f M, ROUGHNESS %.2f M", moved / double(cells), rough / double(cells));
        std::snprintf(b, sizeof b, "LAKES %.1f%%, SEA %.1f%%, RIVERS %.1f%%", 100.0 * double(lake) / double(cells),
                      100.0 * double(sea) / double(cells), 100.0 * double(river) / double(cells));
        std::snprintf(secs, sizeof secs, "%.2f S", t.total_ms * 1e-3f);
        runs[k].notes = {a, b, secs};
        std::printf("%-20s %6.0f ms (floods %.0f, stream %.0f, droplets %.0f, slumping %.0f) | moved %.2f m, "
                    "roughness %.3f m | rivers %.1f%%, lakes %.1f%%, sea %.1f%%\n",
                    r.label.c_str(), t.total_ms, t.flood_ms, t.stream_ms, t.droplet_ms, t.thermal_ms,
                    moved / double(cells), rough / double(cells), 100.0 * double(river) / double(cells),
                    100.0 * double(lake) / double(cells), 100.0 * double(sea) / double(cells));
    }

    // The sheet: four panels a row, each zw (the close-up's width) square;
    // the tile panels sample the tile down or up to fit.
    const uint32_t panel = zw;
    const uint32_t header = 64; // column titles and keys
    const uint32_t w = panel * 4, h = header + panel * uint32_t(runs.size());
    std::vector<uint8_t> rgb(size_t(w) * h * 3, 0);
    auto put = [&](uint32_t x, uint32_t y, float r, float g, float b) {
        uint8_t* p = &rgb[(size_t(y) * w + x) * 3];
        p[0] = uint8_t(std::clamp(r, 0.0f, 1.0f) * 255.0f);
        p[1] = uint8_t(std::clamp(g, 0.0f, 1.0f) * 255.0f);
        p[2] = uint8_t(std::clamp(b, 0.0f, 1.0f) * 255.0f);
    };
    for (size_t k = 0; k < runs.size(); ++k) {
        const Run& r = runs[k];
        const uint32_t oy = header + uint32_t(k) * panel;
        // Erosion's change, at cells, for the close-up's bilinear blend.
        std::vector<float> change(cells);
        for (size_t i = 0; i < cells; ++i)
            change[i] = r.heights[i] - r.input[i];
        // The tile as drawn: the exact terrain plus the change.
        std::vector<float> drawn(cells);
        for (size_t i = 0; i < cells; ++i)
            drawn[i] = bare[i] + change[i];
        std::vector<float> close(size_t(zw) * zw);
        for (uint32_t y = 0; y < zw; ++y)
            for (uint32_t x = 0; x < zw; ++x) {
                const float cx = z0 + (float(x) + 0.5f) / float(px) - 0.5f;
                const float cy = z0 + (float(y) + 0.5f) / float(px) - 0.5f;
                auto at = [&](int xx, int yy) {
                    xx = std::clamp(xx, 0, int(size) - 1);
                    yy = std::clamp(yy, 0, int(size) - 1);
                    return change[size_t(yy) * size + size_t(xx)];
                };
                const int ix = int(std::floor(cx)), iy = int(std::floor(cy));
                const float u = cx - float(ix), v = cy - float(iy);
                float blended = 0.0f;
                if (r.cubic) {
                    // Uniform cubic B-spline weights over 4 x 4 cells.
                    auto weights = [](float t, float w[4]) {
                        const float s = 1.0f - t;
                        w[0] = s * s * s / 6.0f;
                        w[1] = (3.0f * t * t * t - 6.0f * t * t + 4.0f) / 6.0f;
                        w[2] = (-3.0f * t * t * t + 3.0f * t * t + 3.0f * t + 1.0f) / 6.0f;
                        w[3] = t * t * t / 6.0f;
                    };
                    float wx[4], wy[4];
                    weights(u, wx);
                    weights(v, wy);
                    for (int j = 0; j < 4; ++j)
                        for (int i = 0; i < 4; ++i)
                            blended += wx[i] * wy[j] * at(ix - 1 + i, iy - 1 + j);
                } else {
                    blended = (at(ix, iy) * (1 - u) + at(ix + 1, iy) * u) * (1 - v)
                            + (at(ix, iy + 1) * (1 - u) + at(ix + 1, iy + 1) * u) * v;
                }
                close[size_t(y) * zw + x] = fine[size_t(y) * zw + x] + blended;
            }
        for (uint32_t y = 0; y < panel; ++y)
            for (uint32_t x = 0; x < panel; ++x) {
                // Tile panels: nearest cell.
                const uint32_t tx = std::min(size - 1, uint32_t(uint64_t(x) * size / panel));
                const uint32_t ty = std::min(size - 1, uint32_t(uint64_t(y) * size / panel));
                const size_t i = size_t(ty) * size + tx;
                const float s = hillshade(drawn, size, tx, ty, cell);
                put(x, oy + y, s, s, s);
                const float cs = hillshade(close, zw, x, y, cell / float(px));
                put(panel + x, oy + y, cs, cs, cs);
                const float d = change[i] / changeScale;
                put(2 * panel + x, oy + y, std::max(-d, 0.0f), std::max(d, 0.0f), 0.0f);
                float wr = s * 0.6f, wg = s * 0.6f, wb = s * 0.6f;
                if (!r.kinds.empty()) {
                    if (r.kinds[i] == MF_WATER_RIVER) { wr = 0.15f; wg = 0.45f; wb = 1.0f; }
                    else if (r.kinds[i] == MF_WATER_LAKE) { wr = 0.2f; wg = 0.8f; wb = 0.9f; }
                    else if (r.kinds[i] == MF_WATER_SEA) { wr = 0.05f; wg = 0.15f; wb = 0.45f; }
                }
                put(3 * panel + x, oy + y, wr, wg, wb);
            }
        // The close-up's place on the tile: a frame in the first panel.
        const uint32_t f0 = uint32_t(z0 / float(size) * float(panel));
        const uint32_t f1 = uint32_t((z0 + float(zoom)) / float(size) * float(panel));
        for (uint32_t t = f0; t <= std::min(f1, panel - 1); ++t)
            for (uint32_t e : {f0, std::min(f1, panel - 1)}) {
                put(t, oy + e, 1.0f, 0.8f, 0.2f);
                put(e, oy + t, 1.0f, 0.8f, 0.2f);
            }
        // Rows split by a dark line.
        for (uint32_t x = 0; x < w; ++x)
            put(x, oy, 0.1f, 0.1f, 0.1f);
    }
    // Labels: column titles and keys on top, each row's name and numbers.
    {
        using manifold_tools::drawText;
        char tile[96], close[96], change[96];
        std::snprintf(tile, sizeof tile, "TILE, %.1f KM ACROSS", float(size) * cell * 1e-3f);
        std::snprintf(close, sizeof close, "%.0f M ACROSS, AS GODOT DRAWS IT", float(zoom) * cell);
        std::snprintf(change, sizeof change, "RED LOWERED, GREEN RAISED, +-%.1f M", changeScale);
        const char* titles[4][2] = {{tile, "SHADED RELIEF; FRAME = CLOSE-UP"},
                                    {"CLOSE-UP OF THE FRAME", close},
                                    {"HEIGHT CHANGE", change},
                                    {"WATER", "BLUE RIVER, CYAN LAKE, NAVY SEA"}};
        for (int col = 0; col < 4; ++col) {
            drawText(rgb, int(w), int(h), col * int(panel) + 10, 10, titles[col][0], 3, 255, 220, 120);
            drawText(rgb, int(w), int(h), col * int(panel) + 10, 40, titles[col][1], 2);
        }
        for (size_t k = 0; k < runs.size(); ++k) {
            const int oy = int(header + uint32_t(k) * panel);
            std::string label = k == 0 ? "BARE, BEFORE EROSION" : runs[k].label;
            drawText(rgb, int(w), int(h), 10, oy + 10, label, 3, 255, 220, 120);
            for (size_t l = 0; l < runs[k].notes.size(); ++l)
                drawText(rgb, int(w), int(h), 10, oy + 42 + int(l) * 22, runs[k].notes[l], 2);
        }
    }
    std::filesystem::create_directories(out);
    const std::filesystem::path sheet = out / "lab.png";
    if (!manifold_tools::writePng(sheet, rgb, w, h)) {
        std::fprintf(stderr, "failed writing %s\n", sheet.string().c_str());
        return 1;
    }
    std::printf("rows: bare");
    for (size_t k = 1; k < runs.size(); ++k)
        std::printf(", %s", runs[k].label.c_str());
    std::printf("\ncolumns: tile, close-up (as the GPU draws it), change (red lowered, green raised, +-%.2f m), "
                "water\nwrote %s\n",
                changeScale, std::filesystem::absolute(sheet).string().c_str());
    return 0;
}
