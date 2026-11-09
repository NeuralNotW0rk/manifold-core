// manifold_erode: cuts a square tile from the planet's terrain, erodes it with
// mf_erode_droplets and mf_erode_thermal and writes what it made, for looking at and for training
// data. Each map is a float32 .npy (row-major, shape [size, size]):
//   input.npy      height before, metres above planet radius
//   height.npy     height after
//   eroded.npy     metres of rock removed
//   deposited.npy  metres of sediment laid down
//   flow.npy       water through each cell, summed over droplet steps
//   slumped.npy    metres that slid out of each cell in thermal passes
// preview.png shows hillshades before and after, log flow, and net change
// (red removed, green laid down).
//
//   manifold_erode [--out DIR] [--size N] [--cell M] [--droplets K]
//                  [--seed S] [--planet-seed S] [--dir X,Y,Z] [--steps N]
//                  [--capacity C] [--erode R] [--deposit R] [--radius M]
//                  [--inertia I] [--evaporation E] [--pad N]
//                  [--passes P] [--thermal N] [--talus T]
// The droplets and --thermal iterations (0 turns slumping off) are split
// over --passes rounds of droplets then slumping, so walls the water cuts
// slump into the channels later droplets clear.
// The tile is eroded with --pad cells of terrain around it (default size / 8)
// and then cropped, so its edges aren't the simulation's fixed border.
// --droplets defaults to one per cell of the padded tile.
//
// With --planet, it bakes the whole planet with mf_erode_planet instead,
// --size texels per cube face edge (one droplet per texel unless
// --droplets), and writes planet.png: the six faces unfolded, hillshaded
// above (sea dark blue, lakes cyan) and net change below, to check the
// seams; rivers are drawn blue-green. --sea M, --incision M, --stream S
// and --river-area M2 set the sea level, how deep lake outlets may be cut,
// stream power and the area that makes a river (see
// mf_planet_erosion_params).
#include "manifold.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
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

bool writeNpy(const std::filesystem::path& path, const std::vector<float>& data, uint32_t size)
{
    std::string header = "{'descr': '<f4', 'fortran_order': False, 'shape': (" + std::to_string(size) + ", "
                       + std::to_string(size) + "), }";
    // Magic (6) + version (2) + length (2) + header + '\n' pads to 64 bytes.
    while ((10 + header.size() + 1) % 64 != 0)
        header += ' ';
    header += '\n';
    std::ofstream f(path, std::ios::binary);
    const char magic[8] = {'\x93', 'N', 'U', 'M', 'P', 'Y', 1, 0};
    f.write(magic, 8);
    const uint16_t len = uint16_t(header.size());
    const char lenBytes[2] = {char(len & 0xff), char(len >> 8)};
    f.write(lenBytes, 2);
    f.write(header.data(), std::streamsize(header.size()));
    f.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size() * sizeof(float)));
    return bool(f);
}

// Uncompressed PNG (stored deflate blocks): no zlib needed.
uint32_t crc32(const uint8_t* data, size_t n, uint32_t crc = 0)
{
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        ready = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < n; ++i)
        crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
    return ~crc;
}

void put32(std::vector<uint8_t>& out, uint32_t v)
{
    for (int s = 24; s >= 0; s -= 8)
        out.push_back(uint8_t(v >> s));
}

void chunk(std::vector<uint8_t>& png, const char* type, const std::vector<uint8_t>& body)
{
    put32(png, uint32_t(body.size()));
    const size_t start = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), body.begin(), body.end());
    put32(png, crc32(png.data() + start, png.size() - start));
}

bool writePng(const std::filesystem::path& path, const std::vector<uint8_t>& rgb, uint32_t w, uint32_t h)
{
    std::vector<uint8_t> raw;
    raw.reserve(size_t(h) * (w * 3 + 1));
    for (uint32_t y = 0; y < h; ++y) {
        raw.push_back(0); // no filter
        raw.insert(raw.end(), rgb.begin() + ptrdiff_t(size_t(y) * w * 3), rgb.begin() + ptrdiff_t(size_t(y + 1) * w * 3));
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    for (size_t off = 0; off < raw.size() || off == 0;) {
        const size_t n = std::min<size_t>(65535, raw.size() - off);
        const bool last = off + n == raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back(uint8_t(n));
        z.push_back(uint8_t(n >> 8));
        z.push_back(uint8_t(~n));
        z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + ptrdiff_t(off), raw.begin() + ptrdiff_t(off + n));
        off += n;
        if (last)
            break;
    }
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) {
        a = (a + c) % 65521u;
        b = (b + a) % 65521u;
    }
    put32(z, (b << 16) | a);

    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    std::vector<uint8_t> ihdr;
    put32(ihdr, w);
    put32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0}); // 8-bit RGB
    chunk(png, "IHDR", ihdr);
    chunk(png, "IDAT", z);
    chunk(png, "IEND", {});
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(png.data()), std::streamsize(png.size()));
    return bool(f);
}

float hillshade(const std::vector<float>& hm, uint32_t n, uint32_t x, uint32_t y, float cell)
{
    const uint32_t x0 = x > 0 ? x - 1 : x, x1 = x + 1 < n ? x + 1 : x;
    const uint32_t y0 = y > 0 ? y - 1 : y, y1 = y + 1 < n ? y + 1 : y;
    const float dx = (hm[y * n + x1] - hm[y * n + x0]) / (float(x1 - x0) * cell);
    const float dy = (hm[y1 * n + x] - hm[y0 * n + x]) / (float(y1 - y0) * cell);
    const V3 normal = normalize({-dx, -dy, 1.0f});
    const V3 light = normalize({-1.0f, -1.0f, 1.2f});
    return std::clamp(0.15f + 0.85f * dot(normal, light), 0.0f, 1.0f);
}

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

// Unfolded so neighbouring faces touch:   [+Y]
//                                    [-X][+Z][+X][-Z]
//                                         [-Y]
// with each face's t pointing up the image (see sdeCubeFace).
int planetMode(const std::filesystem::path& out, uint32_t n, const mf_erosion_params& ep,
               const mf_thermal_params& tp, uint32_t passes, uint32_t planetSeed, bool planetSeedSet,
               const float* seaLevel, const float* incision, const float* stream, const float* riverArea)
{
    mf_planet_params pp;
    mf_default_planet_params(&pp);
    if (planetSeedSet)
        pp.seed = planetSeed;
    mf_context* ctx = nullptr;
    if (mf_create(&pp, &ctx) != MF_OK)
        return 1;
    mf_planet_erosion_params params;
    mf_default_planet_erosion_params(&params);
    if (seaLevel)
        params.sea_level = *seaLevel;
    if (incision)
        params.outlet_incision = *incision;
    if (stream)
        params.stream_power = *stream;
    if (riverArea)
        params.river_area = *riverArea;
    params.resolution = n;
    params.passes = passes;
    params.droplets = ep;
    params.thermal = tp;
    const auto t0 = std::chrono::steady_clock::now();
    if (mf_erode_planet(ctx, &params) != MF_OK) {
        std::fprintf(stderr, "mf_erode_planet failed: check the parameters\n");
        mf_destroy(ctx);
        return 1;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    mf_planet_erosion_view view;
    mf_get_planet_erosion(ctx, &view);
    const size_t texels = size_t(6) * n * n;
    double sumAbs = 0.0;
    float lo = 0.0f, hi = 0.0f;
    for (size_t i = 0; i < texels; ++i) {
        sumAbs += std::fabs(view.offsets[i]);
        lo = std::min(lo, view.offsets[i]);
        hi = std::max(hi, view.offsets[i]);
    }
    std::printf("planet: 6 x %u^2 texels of about %.2f m, %u droplets, %u thermal iterations in %u passes: "
                "%.0f ms\n",
                n, pp.radius * 1.5707963f / float(n), ep.droplets, tp.iterations, passes, ms);
    std::printf("offsets: mean |%.3f| m, from %.2f to %.2f m\n", sumAbs / double(texels), lo, hi);

    // Total heights at texel centres, through the API like any host.
    const V3 normals[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    const V3 us[6] = {{0, 0, -1}, {0, 0, 1}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {-1, 0, 0}};
    const V3 vs[6] = {{0, 1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {0, 1, 0}, {0, 1, 0}};
    std::vector<float> dirs(texels * 3);
    for (int f = 0; f < 6; ++f)
        for (uint32_t y = 0; y < n; ++y)
            for (uint32_t x = 0; x < n; ++x) {
                const float s = std::tan(((float(x) + 0.5f) * 2.0f / float(n) - 1.0f) * 0.785398163f);
                const float t = std::tan(((float(y) + 0.5f) * 2.0f / float(n) - 1.0f) * 0.785398163f);
                const V3 d = normals[f] + us[f] * s + vs[f] * t;
                const size_t i = ((size_t(f) * n + y) * n + x) * 3;
                dirs[i] = d.x;
                dirs[i + 1] = d.y;
                dirs[i + 2] = d.z;
            }
    std::vector<float> heights(texels);
    mf_planet_heights(ctx, dirs.data(), uint32_t(texels), heights.data());

    // Where the water stands, against the ground as drawn (clamped).
    std::vector<float> depth(texels, 0.0f);
    size_t sea = 0, lake = 0;
    float deepestLake = 0.0f;
    if (view.water_levels)
        for (size_t i = 0; i < texels; ++i) {
            // The bake's own mask says where water stands: these heights,
            // rebuilt as noise plus offset, round a hair off its own.
            const uint8_t kind = view.water_kinds ? view.water_kinds[i] : uint8_t(MF_WATER_LAKE);
            if (kind != MF_WATER_SEA && kind != MF_WATER_LAKE)
                continue; // rivers are drawn apart
            depth[i] = std::max(view.water_levels[i] - heights[i], 0.0f);
            if (!(depth[i] > 0.0f))
                continue;
            if (kind == MF_WATER_SEA) {
                ++sea;
            } else {
                ++lake;
                deepestLake = std::max(deepestLake, depth[i]);
            }
        }
    std::vector<float> sorted = heights;
    std::sort(sorted.begin(), sorted.end());
    auto pct = [&](double q) { return sorted[std::min(size_t(q * double(texels)), texels - 1)]; };
    std::printf("heights: 5%% %.1f, 25%% %.1f, 50%% %.1f, 75%% %.1f, 95%% %.1f m\n", pct(0.05), pct(0.25), pct(0.5),
                pct(0.75), pct(0.95));
    std::printf("water: sea level %.1f m over %.1f%%, lakes over %.2f%% (deepest %.1f m); outlets cut up to %.1f m\n",
                params.sea_level, 100.0 * double(sea) / double(texels), 100.0 * double(lake) / double(texels),
                deepestLake, params.outlet_incision);
    size_t river = 0, largestAt = 0, quarterAt = 0;
    float largest = 0.0f;
    for (size_t i = 0; view.water_kinds && i < texels; ++i) {
        river += view.water_kinds[i] == MF_WATER_RIVER;
        if (view.water_kinds[i] == MF_WATER_RIVER && view.drainage[i] > largest) {
            largest = view.drainage[i];
            largestAt = i;
        }
    }
    // A river a quarter the size, to look at somewhere up its course.
    float quarterOff = 1e30f;
    for (size_t i = 0; view.water_kinds && i < texels; ++i)
        if (view.water_kinds[i] == MF_WATER_RIVER && std::fabs(view.drainage[i] - largest * 0.25f) < quarterOff) {
            quarterOff = std::fabs(view.drainage[i] - largest * 0.25f);
            quarterAt = i;
        }
    std::printf("rivers: %.2f%% of texels (from %.2f km^2 drained), largest drains %.1f km^2; stream power %.3f\n",
                100.0 * double(river) / double(texels), params.river_area * 1e-6, largest * 1e-6,
                params.stream_power);
    if (river > 0) {
        auto unit = [&](size_t i) {
            const V3 d = normalize({dirs[i * 3], dirs[i * 3 + 1], dirs[i * 3 + 2]});
            return d;
        };
        const V3 a = unit(largestAt), q = unit(quarterAt);
        std::printf("largest river's mouth towards %.4f,%.4f,%.4f; a quarter-size one (%.1f km^2) towards "
                    "%.4f,%.4f,%.4f\n",
                    a.x, a.y, a.z, view.drainage[quarterAt] * 1e-6, q.x, q.y, q.z);
    }

    const uint32_t w = 4 * n, h = 6 * n;
    std::vector<uint8_t> rgb(size_t(w) * h * 3, 24);
    const int col[6] = {2, 0, 1, 1, 1, 3};
    const int row[6] = {1, 1, 0, 2, 1, 1};
    const float cell = pp.radius * 1.5707963f / float(n);
    const float scale = std::max(std::max(-lo, hi) * 0.5f, 1e-3f);
    for (int f = 0; f < 6; ++f) {
        const std::vector<float> face(heights.begin() + ptrdiff_t(size_t(f) * n * n),
                                      heights.begin() + ptrdiff_t(size_t(f + 1) * n * n));
        for (uint32_t y = 0; y < n; ++y)
            for (uint32_t x = 0; x < n; ++x) {
                const uint32_t px = uint32_t(col[f]) * n + x;
                const uint32_t py = uint32_t(row[f]) * n + (n - 1 - y);
                const float sh = hillshade(face, n, x, y, cell);
                uint8_t* a = &rgb[(size_t(py) * w + px) * 3];
                a[0] = a[1] = a[2] = uint8_t(sh * 255.0f);
                const size_t i = (size_t(f) * n + y) * n + x;
                if (view.water_kinds && view.water_kinds[i] == MF_WATER_RIVER) {
                    a[0] = uint8_t(30.0f + sh * 40.0f);
                    a[1] = uint8_t(120.0f + sh * 60.0f);
                    a[2] = uint8_t(110.0f + sh * 60.0f);
                } else if (depth[i] > 0.0f) {
                    // Sea dark blue, lakes cyan, deeper darker.
                    const bool isSea = view.water_levels[i] == params.sea_level;
                    const float k = 1.0f / (1.0f + depth[i] * 0.15f);
                    a[0] = uint8_t((isSea ? 20.0f : 40.0f) * k + sh * 30.0f);
                    a[1] = uint8_t((isSea ? 60.0f : 170.0f) * k + sh * 30.0f);
                    a[2] = uint8_t((isSea ? 140.0f : 220.0f) * k + sh * 30.0f);
                }
                const float d = view.offsets[(size_t(f) * n + y) * n + x] / scale;
                uint8_t* b = &rgb[(size_t(py + 3 * n) * w + px) * 3];
                b[0] = uint8_t(std::clamp(-d, 0.0f, 1.0f) * 255.0f);
                b[1] = uint8_t(std::clamp(d, 0.0f, 1.0f) * 255.0f);
                b[2] = 0;
            }
    }
    mf_destroy(ctx);
    std::filesystem::create_directories(out);
    if (!writePng(out / "planet.png", rgb, w, h)) {
        std::fprintf(stderr, "failed writing to %s\n", out.string().c_str());
        return 1;
    }
    std::printf("wrote %s\n", std::filesystem::absolute(out / "planet.png").string().c_str());
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    std::filesystem::path out = "erosion_out";
    uint32_t size = 512;
    uint32_t pad = UINT32_MAX;
    uint32_t planetSeed = 0;
    bool planetSeedSet = false;
    bool dropletsSet = false;
    V3 dir{0.3f, 0.8f, 0.5f};
    mf_erosion_params ep;
    mf_default_erosion_params(&ep);
    mf_thermal_params tp;
    mf_default_thermal_params(&tp);
    uint32_t passes = 4;
    bool planet = false;
    float seaLevel = 0.0f, incision = 0.0f, stream = 0.0f, riverArea = 0.0f;
    bool seaSet = false, incisionSet = false, streamSet = false, riverSet = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--planet") {
            planet = true;
            continue;
        }
        const char* v = i + 1 < argc ? argv[i + 1] : nullptr;
        auto f = [&] { return float(std::atof(v)); };
        auto u = [&] { return uint32_t(std::strtoul(v, nullptr, 10)); };
        if (!v) {
            std::fprintf(stderr, "missing value for %s\n", a.c_str());
            return 2;
        }
        if (a == "--out") out = v;
        else if (a == "--size") size = u();
        else if (a == "--cell") ep.cell_size = f();
        else if (a == "--droplets") { ep.droplets = u(); dropletsSet = true; }
        else if (a == "--seed") ep.seed = u();
        else if (a == "--planet-seed") { planetSeed = u(); planetSeedSet = true; }
        else if (a == "--dir") { if (!parseDir(v, dir)) { std::fprintf(stderr, "bad --dir\n"); return 2; } }
        else if (a == "--steps") ep.max_steps = u();
        else if (a == "--capacity") ep.capacity = f();
        else if (a == "--erode") ep.erode_rate = f();
        else if (a == "--deposit") ep.deposit_rate = f();
        else if (a == "--radius") ep.radius = f();
        else if (a == "--inertia") ep.inertia = f();
        else if (a == "--evaporation") ep.evaporation = f();
        else if (a == "--pad") pad = u();
        else if (a == "--passes") passes = std::max(u(), 1u);
        else if (a == "--thermal") tp.iterations = u();
        else if (a == "--talus") tp.talus = f();
        else if (a == "--sea") { seaLevel = f(); seaSet = true; }
        else if (a == "--incision") { incision = f(); incisionSet = true; }
        else if (a == "--stream") { stream = f(); streamSet = true; }
        else if (a == "--river-area") { riverArea = f(); riverSet = true; }
        else {
            std::fprintf(stderr, "unknown option %s\n", a.c_str());
            return 2;
        }
        ++i;
    }
    if (planet) {
        if (!dropletsSet)
            ep.droplets = 6u * size * size;
        return planetMode(out, size, ep, tp, passes, planetSeed, planetSeedSet, seaSet ? &seaLevel : nullptr,
                          incisionSet ? &incision : nullptr, streamSet ? &stream : nullptr,
                          riverSet ? &riverArea : nullptr);
    }
    if (size < 2) {
        std::fprintf(stderr, "--size must be at least 2\n");
        return 2;
    }
    if (pad == UINT32_MAX)
        pad = size / 8;
    const uint32_t full = size + 2 * pad;
    if (!dropletsSet)
        ep.droplets = full * full;

    mf_planet_params pp;
    mf_default_planet_params(&pp);
    if (planetSeedSet)
        pp.seed = planetSeed;
    mf_context* ctx = nullptr;
    if (mf_create(&pp, &ctx) != MF_OK) {
        std::fprintf(stderr, "mf_create failed\n");
        return 1;
    }

    // A flat patch tangent to the sphere at dir; each sample looks up the
    // terrain straight below it. Fine while the tile is small next to the planet.
    const V3 c = normalize(dir);
    const V3 helper = std::fabs(c.y) < 0.9f ? V3{0, 1, 0} : V3{1, 0, 0};
    const V3 t1 = normalize(cross(helper, c));
    const V3 t2 = cross(c, t1);
    const size_t fullCells = size_t(full) * full;
    std::vector<float> dirs(fullCells * 3);
    for (uint32_t y = 0; y < full; ++y) {
        for (uint32_t x = 0; x < full; ++x) {
            const float ox = (float(x) - 0.5f * float(full - 1)) * ep.cell_size;
            const float oy = (float(y) - 0.5f * float(full - 1)) * ep.cell_size;
            const V3 p = c * pp.radius + t1 * ox + t2 * oy;
            const size_t i = (size_t(y) * full + x) * 3;
            dirs[i] = p.x;
            dirs[i + 1] = p.y;
            dirs[i + 2] = p.z;
        }
    }
    std::vector<float> input(fullCells);
    mf_planet_heights(ctx, dirs.data(), uint32_t(fullCells), input.data());
    mf_destroy(ctx);

    tp.cell_size = ep.cell_size;
    std::vector<float> heights = input, eroded(fullCells), deposited(fullCells), flow(fullCells),
                       slumped(fullCells);
    std::vector<float> passE(fullCells), passD(fullCells), passF(fullCells), passS(fullCells);
    const mf_erosion_maps maps{passE.data(), passD.data(), passF.data()};
    double dropletMs = 0.0, thermalMs = 0.0;
    const uint32_t totalDroplets = ep.droplets;
    const uint32_t totalThermal = tp.iterations;
    for (uint32_t pass = 0; pass < passes; ++pass) {
        mf_erosion_params pe = ep;
        pe.droplets = totalDroplets / passes + (pass < totalDroplets % passes ? 1u : 0u);
        pe.seed = ep.seed + pass * 7919u;
        mf_thermal_params pt = tp;
        pt.iterations = totalThermal / passes + (pass < totalThermal % passes ? 1u : 0u);
        const auto start = std::chrono::steady_clock::now();
        if (mf_erode_droplets(&pe, full, full, heights.data(), &maps) != MF_OK) {
            std::fprintf(stderr, "mf_erode_droplets failed: check the parameters\n");
            return 1;
        }
        const auto mid = std::chrono::steady_clock::now();
        if (pt.iterations > 0 && mf_erode_thermal(&pt, full, full, heights.data(), passS.data()) != MF_OK) {
            std::fprintf(stderr, "mf_erode_thermal failed: check the parameters\n");
            return 1;
        }
        const auto end = std::chrono::steady_clock::now();
        dropletMs += std::chrono::duration<double, std::milli>(mid - start).count();
        thermalMs += std::chrono::duration<double, std::milli>(end - mid).count();
        for (size_t i = 0; i < fullCells; ++i) {
            eroded[i] += passE[i];
            deposited[i] += passD[i];
            flow[i] += passF[i];
            slumped[i] += pt.iterations > 0 ? passS[i] : 0.0f;
        }
    }
    for (std::vector<float>* m : {&input, &heights, &eroded, &deposited, &flow, &slumped}) {
        std::vector<float> crop(size_t(size) * size);
        for (uint32_t y = 0; y < size; ++y)
            std::copy_n(m->begin() + ptrdiff_t(size_t(y + pad) * full + pad), size,
                        crop.begin() + ptrdiff_t(size_t(y) * size));
        *m = std::move(crop);
    }
    const size_t cells = size_t(size) * size;

    double sumE = 0, sumD = 0, maxE = 0, maxD = 0, sumS = 0;
    for (size_t i = 0; i < cells; ++i) {
        sumS += slumped[i];
        sumE += eroded[i];
        sumD += deposited[i];
        maxE = std::max(maxE, double(eroded[i]));
        maxD = std::max(maxD, double(deposited[i]));
    }
    const double area = double(cells);
    std::printf("%u x %u cells of %.2f m (padded to %u), %u passes: %u droplets in %.0f ms, %u thermal "
                "iterations in %.0f ms\n",
                size, size, ep.cell_size, full, passes, totalDroplets, dropletMs, totalThermal, thermalMs);
    std::printf("in the crop: mean eroded %.3f m (max %.2f), mean deposited %.3f m (max %.2f), net lowering "
                "%.3f m, mean slumped %.3f m\n",
                sumE / area, maxE, sumD / area, maxD, (sumE - sumD) / area, sumS / area);

    std::filesystem::create_directories(out);
    bool ok = writeNpy(out / "input.npy", input, size) && writeNpy(out / "height.npy", heights, size)
           && writeNpy(out / "eroded.npy", eroded, size) && writeNpy(out / "deposited.npy", deposited, size)
           && writeNpy(out / "flow.npy", flow, size) && writeNpy(out / "slumped.npy", slumped, size);

    // Preview: four panels side by side.
    const uint32_t pw = size * 4;
    std::vector<uint8_t> rgb(size_t(pw) * size * 3);
    float maxFlow = 0.0f;
    for (float fl : flow)
        maxFlow = std::max(maxFlow, fl);
    const float logMax = std::log1p(maxFlow);
    // Net change scaled to the 99th percentile so a few deep spots don't wash it out.
    std::vector<float> net(cells);
    for (size_t i = 0; i < cells; ++i)
        net[i] = std::fabs(heights[i] - input[i]);
    std::vector<float> sorted = net;
    std::nth_element(sorted.begin(), sorted.begin() + ptrdiff_t(cells * 99 / 100), sorted.end());
    const float netScale = std::max(sorted[cells * 99 / 100], 1e-6f);
    auto put = [&](uint32_t px, uint32_t y, float r_, float g, float b) {
        uint8_t* p = &rgb[(size_t(y) * pw + px) * 3];
        p[0] = uint8_t(std::clamp(r_, 0.0f, 1.0f) * 255.0f);
        p[1] = uint8_t(std::clamp(g, 0.0f, 1.0f) * 255.0f);
        p[2] = uint8_t(std::clamp(b, 0.0f, 1.0f) * 255.0f);
    };
    for (uint32_t y = 0; y < size; ++y) {
        for (uint32_t x = 0; x < size; ++x) {
            const size_t i = size_t(y) * size + x;
            const float s0 = hillshade(input, size, x, y, ep.cell_size);
            const float s1 = hillshade(heights, size, x, y, ep.cell_size);
            put(x, y, s0, s0, s0);
            put(size + x, y, s1, s1, s1);
            const float fl = logMax > 0.0f ? std::log1p(flow[i]) / logMax : 0.0f;
            put(2 * size + x, y, fl * fl * 0.6f, fl * 0.8f, fl);
            const float d = (heights[i] - input[i]) / netScale;
            put(3 * size + x, y, std::max(-d, 0.0f), std::max(d, 0.0f), 0.0f);
        }
    }
    ok = ok && writePng(out / "preview.png", rgb, pw, size);
    if (!ok) {
        std::fprintf(stderr, "failed writing to %s\n", out.string().c_str());
        return 1;
    }
    std::printf("wrote %s\n", std::filesystem::absolute(out).string().c_str());
    return 0;
}
