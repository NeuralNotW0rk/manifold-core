// C ABI implementation. C++ stays on this side of the boundary, and so do
// exceptions: every entry point reports failure through mf_result instead.
#include "manifold.h"

#include "drainage.h"
#include "erosion.h"
#include "parallel.h"
#include "sde/sde_cpu.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace {

using manifold::sde::float3;
using manifold::sde::SdeCarve;
using manifold::sde::SdeCarveCell;

// Storage behind mf_carve_grid and SdeCarveGrid; see sde_terrain.h for the scheme.
struct CarveGrid {
    std::vector<SdeCarveCell> cells{SdeCarveCell{0, 0}};
    std::vector<SdeCarve> carves;
    std::vector<uint32_t> sources; // index into mf_context::carves of each entry in carves
    uint32_t globalCount = 0;
    bool hasAdds = false;          // any add carve, global or listed
    float3 addMin{FLT_MAX};        // bounds of the listed add carves; empty while min > max
    float3 addMax{-FLT_MAX};

    manifold::sde::SdeCarveGrid view() const
    {
        return {cells.data(), carves.data(), static_cast<uint32_t>(cells.size() - 1), globalCount,
                static_cast<uint32_t>(carves.size()) - globalCount, addMin, addMax};
    }
};

// Storage behind mf_fractal_view and SdeFractal; empty steps mean the planet.
struct Fractal {
    mf_fractal_params params{};
    std::vector<manifold::sde::SdeFractalStep> steps;

    manifold::sde::SdeFractal view() const
    {
        const mf_region_params& r = params.regions;
        return {steps.data(),
                float3(params.center[0], params.center[1], params.center[2]),
                params.scale,
                params.bound_radius,
                params.step_scale,
                params.iterations,
                params.head_count,
                params.loop_count,
                static_cast<uint32_t>(steps.size()),
                params.combine,
                params.blend,
                r.enabled,
                r.size,
                r.fraction,
                r.transition,
                r.seed,
                r.jitter,
                r.anchor,
                r.rotation,
                r.scale_range};
    }
};

} // namespace

struct mf_drainage {
    manifold::DrainageNetwork net;
    std::vector<float> directions; // net.mesh.dirs, flat

    explicit mf_drainage(manifold::DrainageNetwork n) : net(std::move(n))
    {
        directions.reserve(net.mesh.dirs.size() * 3);
        for (const manifold::sde::float3& v : net.mesh.dirs)
            directions.insert(directions.end(), {v.x, v.y, v.z});
    }
};

struct mf_context {
    manifold::sde::SdePlanet planet; // points into erosion
    std::vector<float> erosion;      // mf_erode_planet's offsets; empty for none
    std::vector<float> erosionSpline; // their B-spline coefficients, which planet points at
    std::vector<float> water;        // its water levels; empty for none
    std::vector<uint8_t> waterKinds; // mf_erode_planet's mask, drainage and drains-to; empty for none
    std::vector<float> drainage;
    std::vector<uint32_t> drainsTo;
    std::shared_ptr<const mf_drainage> landscape; // mf_erode_planet's landscape network; null for none
    mf_planet_erosion_timing timing{};            // mf_erode_planet's last
    std::vector<mf_carve> carves;
    CarveGrid grid;
    Fractal fractal;
};

namespace {

// detail as in sde_world.h: 0 everywhere but the mesher.
float evalWorld(const mf_context& ctx, float3 p, float detail = 0.0f)
{
    return manifold::sde::sdeWorld(ctx.planet, ctx.fractal.view(), p, detail);
}

manifold::sde::SdePlanet toSde(const mf_planet_params& p)
{
    return {float3(p.center[0], p.center[1], p.center[2]),
            p.radius,
            p.amplitude,
            p.frequency,
            p.octaves,
            p.seed};
}

mf_planet_params fromSde(const manifold::sde::SdePlanet& s)
{
    return {{s.center.x, s.center.y, s.center.z},
            s.radius,
            s.amplitude,
            s.frequency,
            s.octaves,
            s.seed};
}

// The carve grid is uploaded to the GPU as-is, so the C and shared layouts must agree.
static_assert(sizeof(mf_carve) == sizeof(SdeCarve));
static_assert(sizeof(mf_carve) == 32);
static_assert(offsetof(mf_carve, op) == offsetof(SdeCarve, op));
static_assert(MF_CARVE_SUBTRACT == manifold::sde::kSdeCarveSubtract && MF_CARVE_ADD == manifold::sde::kSdeCarveAdd);
static_assert(sizeof(mf_carve_cell) == sizeof(SdeCarveCell));
static_assert(sizeof(mf_carve_cell) == 8);
// So are the fractal's steps.
static_assert(sizeof(mf_fractal_step) == sizeof(manifold::sde::SdeFractalStep));
static_assert(sizeof(mf_fractal_step) == 32 && sizeof(mf_fold) == 32);
static_assert(offsetof(mf_fractal_step, op) == offsetof(manifold::sde::SdeFractalStep, op));
static_assert(offsetof(mf_fractal_step, k) == offsetof(manifold::sde::SdeFractalStep, k));
static_assert(MF_FOLD_BOX == manifold::sde::kSdeFoldBox && MF_FOLD_REPEAT == manifold::sde::kSdeFoldRepeat
              && MF_SHAPE_SPHERE == manifold::sde::kSdeShapeSphere
              && MF_SHAPE_TETRAHEDRON == manifold::sde::kSdeShapeTetrahedron);

// Carves spanning more cells than this go in the global list instead of
// being copied into every cell.
constexpr uint32_t kMaxCellsPerCarve = 512;
// Beyond these the cell range isn't even computed (it could overflow int).
constexpr float kMaxListedReach = 1000.0f;
constexpr float kMaxListedCoord = 1.0e7f;

SdeCarve toSde(const mf_carve& c)
{
    return {float3(c.center[0], c.center[1], c.center[2]), c.radius, c.op, 0u, 0u, 0u};
}

CarveGrid buildCarveGrid(const std::vector<mf_carve>& carves)
{
    using namespace manifold::sde;
    struct Range {
        int lo[3], hi[3];
    };
    std::vector<Range> ranges(carves.size());
    std::vector<uint32_t> global;
    size_t listed = 0;
    for (size_t i = 0; i < carves.size(); ++i) {
        const mf_carve& c = carves[i];
        const float reach = c.radius + kSdeCarveMargin;
        Range& r = ranges[i];
        uint64_t cellCount = UINT64_MAX;
        const bool nearOrigin = std::fabs(c.center[0]) < kMaxListedCoord && std::fabs(c.center[1]) < kMaxListedCoord
                             && std::fabs(c.center[2]) < kMaxListedCoord;
        if (reach < kMaxListedReach && nearOrigin) {
            cellCount = 1;
            for (int a = 0; a < 3; ++a) {
                r.lo[a] = sdeCarveCellCoord(c.center[a] - reach);
                r.hi[a] = sdeCarveCellCoord(c.center[a] + reach);
                cellCount *= static_cast<uint64_t>(r.hi[a] - r.lo[a] + 1);
            }
        }
        if (cellCount > kMaxCellsPerCarve)
            global.push_back(static_cast<uint32_t>(i));
        else
            listed += cellCount;
    }

    // About two slots per listed cell keeps collisions rare.
    const uint32_t slotCount = std::bit_ceil(static_cast<uint32_t>(std::max<size_t>(1, listed * 2)));
    const uint32_t mask = slotCount - 1;

    // (slot, carve) pairs, sorted and deduplicated so a carve whose cells
    // collide is listed once per slot.
    std::vector<std::pair<uint32_t, uint32_t>> entries;
    entries.reserve(listed);
    std::vector<bool> isGlobal(carves.size(), false);
    for (uint32_t i : global)
        isGlobal[i] = true;
    for (size_t i = 0; i < carves.size(); ++i) {
        if (isGlobal[i])
            continue;
        const Range& r = ranges[i];
        for (int x = r.lo[0]; x <= r.hi[0]; ++x)
            for (int y = r.lo[1]; y <= r.hi[1]; ++y)
                for (int z = r.lo[2]; z <= r.hi[2]; ++z)
                    entries.emplace_back(sdeCarveSlot(x, y, z, mask), static_cast<uint32_t>(i));
    }
    std::sort(entries.begin(), entries.end());
    entries.erase(std::unique(entries.begin(), entries.end()), entries.end());

    // Entries are sorted by slot and then carve, so each slot's run is already
    // in the order the carves were added; merging the globals in keeps it so.
    // Empty slots point at the globals alone.
    CarveGrid grid;
    grid.globalCount = static_cast<uint32_t>(global.size());
    grid.cells.assign(slotCount, SdeCarveCell{0, grid.globalCount});
    size_t usedSlots = 0;
    for (size_t e = 0; e < entries.size(); ++e)
        usedSlots += e == 0 || entries[e].first != entries[e - 1].first;
    const size_t total = global.size() * (1 + usedSlots) + entries.size();
    grid.carves.reserve(total);
    grid.sources.reserve(total);
    const auto append = [&](uint32_t i) {
        grid.carves.push_back(toSde(carves[i]));
        grid.sources.push_back(i);
    };
    for (uint32_t i : global)
        append(i);
    for (size_t e = 0; e < entries.size();) {
        const uint32_t slot = entries[e].first;
        SdeCarveCell& cell = grid.cells[slot];
        cell.offset = static_cast<uint32_t>(grid.carves.size());
        size_t g = 0;
        for (; e < entries.size() && entries[e].first == slot; ++e) {
            for (; g < global.size() && global[g] < entries[e].second; ++g)
                append(global[g]);
            append(entries[e].second);
        }
        for (; g < global.size(); ++g)
            append(global[g]);
        cell.count = static_cast<uint32_t>(grid.carves.size()) - cell.offset;
    }

    for (size_t i = 0; i < carves.size(); ++i) {
        const mf_carve& c = carves[i];
        if (c.op != MF_CARVE_ADD)
            continue;
        grid.hasAdds = true;
        if (isGlobal[i])
            continue; // evaluated everywhere, so the air cap needn't allow for it
        grid.addMin = float3(std::min(grid.addMin.x, c.center[0] - c.radius),
                             std::min(grid.addMin.y, c.center[1] - c.radius),
                             std::min(grid.addMin.z, c.center[2] - c.radius));
        grid.addMax = float3(std::max(grid.addMax.x, c.center[0] + c.radius),
                             std::max(grid.addMax.y, c.center[1] + c.radius),
                             std::max(grid.addMax.z, c.center[2] + c.radius));
    }
    return grid;
}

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
    return c.radius > 0.0f && isFinite(c.radius) && isFinite(c.center[0]) && isFinite(c.center[1])
        && isFinite(c.center[2]) && (c.op == MF_CARVE_SUBTRACT || c.op == MF_CARVE_ADD) && c.reserved[0] == 0
        && c.reserved[1] == 0 && c.reserved[2] == 0;
}

bool isFinite3(const float v[3])
{
    return isFinite(v[0]) && isFinite(v[1]) && isFinite(v[2]);
}

bool positive3(const float v[3])
{
    return v[0] > 0.0f && v[1] > 0.0f && v[2] > 0.0f;
}

bool isShape(uint32_t op)
{
    return op == MF_SHAPE_SPHERE || op == MF_SHAPE_BOX || op == MF_SHAPE_TETRAHEDRON;
}

// Checks one step and prepares it for the shared code, which assumes
// parameters are in range and does no trigonometry.
bool prepareStep(const mf_fold& f, manifold::sde::SdeFractalStep& out)
{
    if (!isFinite3(f.v) || !isFinite3(f.u) || !isFinite(f.k))
        return false;
    out = {float3(f.v[0], f.v[1], f.v[2]), f.op, float3(f.u[0], f.u[1], f.u[2]), f.k};
    switch (f.op) {
    case MF_FOLD_ABS:
    case MF_FOLD_MENGER:
    case MF_FOLD_SIERPINSKI:
        return true;
    case MF_FOLD_PLANE: {
        const float len = std::sqrt(f.v[0] * f.v[0] + f.v[1] * f.v[1] + f.v[2] * f.v[2]);
        if (!(len > 0.0f) || !isFinite(len))
            return false;
        out.v = out.v * (1.0f / len);
        out.k = f.k / len; // the same plane, with a unit normal
        return true;
    }
    case MF_FOLD_BOX:
        return positive3(f.v);
    case MF_FOLD_SPHERE:
        if (!(f.u[0] > 0.0f && f.u[0] <= f.u[1]))
            return false;
        out.u = float3(f.u[0] * f.u[0], f.u[1] * f.u[1], 0.0f);
        return isFinite(out.u.y);
    case MF_FOLD_SCALE_TRANSLATE:
    case MF_FOLD_SCALE_ORIGIN:
        return f.k != 0.0f;
    case MF_FOLD_ROTATE_X:
    case MF_FOLD_ROTATE_Y:
    case MF_FOLD_ROTATE_Z:
        out.u = float3(std::sin(f.k), std::cos(f.k), 0.0f);
        return true;
    case MF_FOLD_REPEAT:
        return f.v[0] >= 0.0f && f.v[1] >= 0.0f && f.v[2] >= 0.0f;
    case MF_SHAPE_SPHERE:
    case MF_SHAPE_TETRAHEDRON:
        return f.k > 0.0f;
    case MF_SHAPE_BOX:
        return positive3(f.u);
    default:
        return false;
    }
}

bool inRange(float v, float lo, float hi)
{
    return v >= lo && v <= hi;
}

// Besides each field's range, sdeRegionFind only searches the 27 grid cubes
// around a point, which finds every region within a band of it (and the
// nearest site) only if bands are narrow enough: see mf_region_params.
bool isValid(const mf_region_params& r)
{
    if (r.enabled == 0)
        return true;
    if (r.enabled != 1 || !(r.size > 0.0f) || !isFinite(r.size) || !inRange(r.fraction, 0.0f, 1.0f)
        || !(r.transition >= 0.0f) || !isFinite(r.transition) || !inRange(r.jitter, 0.0f, 0.45f)
        || r.anchor > MF_REGION_ANCHOR_SITE || !inRange(r.rotation, 0.0f, 1.0f)
        || !inRange(r.scale_range, 0.0f, 8.0f))
        return false;
    // Sites are at most sqrt(3) (0.5 + jitter / 2) grid units from a point in
    // their cube, and unsearched ones at least 1.5 - jitter / 2.
    const float margin = 0.5f * (1.5f - 0.5f * r.jitter - std::sqrt(3.0f) * (0.5f + 0.5f * r.jitter));
    return r.transition <= margin * r.size;
}

bool isValid(const mf_fractal_params& p, uint32_t count)
{
    return isFinite3(p.center) && p.scale > 0.0f && isFinite(p.scale) && p.bound_radius >= 0.0f
        && isFinite(p.bound_radius) && p.step_scale > 0.0f && p.step_scale <= 1.0f
        && p.iterations <= MF_MAX_FRACTAL_ITERATIONS && p.head_count <= count && p.loop_count <= count - p.head_count
        && p.combine <= MF_COMBINE_INTERSECT && p.blend >= 0.0f && isFinite(p.blend) && isValid(p.regions);
}

// A float literal in the shared shader subset that reads back as exactly v.
void appendFloat(std::string& out, float v)
{
    char buf[64];
    const auto result = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed);
    std::string text(buf, result.ptr);
    if (text.find('.') == std::string::npos)
        text += ".0";
    out += text;
    out += 'f';
}

void appendFloat3(std::string& out, manifold::sde::float3 v)
{
    out += "float3(";
    appendFloat(out, v.x);
    out += ", ";
    appendFloat(out, v.y);
    out += ", ";
    appendFloat(out, v.z);
    out += ')';
}

// One prepared step as a call to its function in sde_fractal.h, applied to
// the fold state named var; mirrors sdeFractalStep's dispatch.
void appendStep(std::string& out, const manifold::sde::SdeFractalStep& s, const char* indent, const char* var = "z")
{
    out += indent;
    out += var;
    out += " = ";
    const auto call = [&](const char* name) {
        out += name;
        out += '(';
        out += var;
    };
    const auto scalarArg = [&](float v) {
        out += ", ";
        appendFloat(out, v);
    };
    const auto vectorArg = [&](manifold::sde::float3 v) {
        out += ", ";
        appendFloat3(out, v);
    };
    switch (s.op) {
    case MF_FOLD_ABS: call("sdeFoldAbs"); vectorArg(s.v); break;
    case MF_FOLD_PLANE: call("sdeFoldPlane"); vectorArg(s.v); scalarArg(s.k); break;
    case MF_FOLD_BOX: call("sdeFoldBox"); vectorArg(s.v); break;
    case MF_FOLD_SPHERE: call("sdeFoldSphere"); scalarArg(s.u.x); scalarArg(s.u.y); break;
    case MF_FOLD_MENGER: call("sdeFoldMenger"); break;
    case MF_FOLD_SIERPINSKI: call("sdeFoldSierpinski"); break;
    case MF_FOLD_SCALE_TRANSLATE: call("sdeFoldScaleTranslate"); scalarArg(s.k); vectorArg(s.v); break;
    case MF_FOLD_SCALE_ORIGIN: call("sdeFoldScaleOrigin"); scalarArg(s.k); out += ", origin"; break;
    case MF_FOLD_ROTATE_X: call("sdeFoldRotateX"); scalarArg(s.u.x); scalarArg(s.u.y); break;
    case MF_FOLD_ROTATE_Y: call("sdeFoldRotateY"); scalarArg(s.u.x); scalarArg(s.u.y); break;
    case MF_FOLD_ROTATE_Z: call("sdeFoldRotateZ"); scalarArg(s.u.x); scalarArg(s.u.y); break;
    case MF_FOLD_REPEAT: call("sdeFoldRepeat"); vectorArg(s.v); break;
    case MF_SHAPE_SPHERE: call("sdeShapeSphere"); vectorArg(s.v); scalarArg(s.k); break;
    case MF_SHAPE_BOX: call("sdeShapeBox"); vectorArg(s.v); vectorArg(s.u); break;
    default: call("sdeShapeTetrahedron"); vectorArg(s.v); scalarArg(s.k); break;
    }
    out += ");\n";
}

// sdeFractalUnits with the steps baked in; mirrors sde_fractal_interpreter.h.
std::string fractalSource(const Fractal& f)
{
    std::string out = "// Generated by Manifold (mf_fractal_source); regenerate when the fractal changes.\n"
                      "SDE_FN float sdeFractalUnits(SdeFractal fractal, float3 origin, float detail)\n{\n";
    if (f.steps.empty())
        return out + "    return 1.0e20f; // no fractal: sdeWorld draws the planet\n}\n";
    out += "    SdeFoldState z = sdeFoldStart(origin);\n";
    const uint32_t head = f.params.head_count;
    const uint32_t loopEnd = head + f.params.loop_count;
    for (uint32_t i = 0; i < head; ++i)
        appendStep(out, f.steps[i], "    ");
    if (f.params.iterations == 0 || loopEnd == head) {
        for (uint32_t i = loopEnd; i < f.steps.size(); ++i)
            appendStep(out, f.steps[i], "    ");
        return out + "    return z.d;\n}\n";
    }
    // The loop keeps nothing but z, so it stays as cheap as one without
    // detail; the pass after a stop is written out once more below it.
    const std::string iterations = std::to_string(f.params.iterations) + "u";
    out += "    uint passes = 0u;\n"
           "    for (uint n = 0u; n < " + iterations + "; n++)\n    {\n"
           "        if (sdeFractalStops(z, detail) == 1u)\n            break;\n";
    for (uint32_t i = head; i < loopEnd; ++i)
        appendStep(out, f.steps[i], "        ");
    out += "        passes = n + 1u;\n"
           "    }\n"
           "    if (passes == " + iterations + ")\n    {\n";
    for (uint32_t i = loopEnd; i < f.steps.size(); ++i)
        appendStep(out, f.steps[i], "        ");
    out += "        return z.d;\n    }\n"
           "    SdeFoldState coarse = z;\n";
    for (uint32_t i = head; i < loopEnd; ++i)
        appendStep(out, f.steps[i], "    ");
    out += "    float coarseW = coarse.w;\n"
           "    float fineW = z.w;\n";
    for (uint32_t i = loopEnd; i < f.steps.size(); ++i)
        appendStep(out, f.steps[i], "    ");
    for (uint32_t i = loopEnd; i < f.steps.size(); ++i)
        appendStep(out, f.steps[i], "    ", "coarse");
    return out + "    return sdeFractalBlend(coarse.d, z.d, coarseW, fineW, detail);\n}\n";
}

// sdeFractalTrap with the steps baked in; mirrors sde_fractal_interpreter.h.
std::string fractalTrapSource(const Fractal& f)
{
    std::string out = "SDE_FN SdeOrbitTrap sdeFractalTrap(SdeFractal fractal, float3 origin, float detail)\n{\n";
    if (f.steps.empty())
        return out + "    return sdeOrbitTrapStart();\n}\n";
    out += "    SdeFoldState z = sdeFoldStart(origin);\n";
    const uint32_t head = f.params.head_count;
    const uint32_t loopEnd = head + f.params.loop_count;
    for (uint32_t i = 0; i < head; ++i)
        appendStep(out, f.steps[i], "    ");
    out += "    SdeOrbitTrap trap = sdeOrbitTrapAdd(sdeOrbitTrapStart(), z, 0.0f);\n";
    if (f.params.iterations == 0 || loopEnd == head)
        return out + "    return trap;\n}\n";
    const std::string iterations = std::to_string(f.params.iterations) + "u";
    out += "    uint passes = 0u;\n"
           "    for (uint n = 0u; n < " + iterations + "; n++)\n    {\n"
           "        if (sdeFractalStops(z, detail) == 1u)\n            break;\n";
    for (uint32_t i = head; i < loopEnd; ++i)
        appendStep(out, f.steps[i], "        ");
    out += "        passes = n + 1u;\n"
           "        trap = sdeOrbitTrapAdd(trap, z, float(passes));\n"
           "    }\n"
           "    if (passes == " + iterations + ")\n        return trap;\n"
           "    float coarseW = z.w;\n";
    for (uint32_t i = head; i < loopEnd; ++i)
        appendStep(out, f.steps[i], "    ");
    return out + "    SdeOrbitTrap fine = sdeOrbitTrapAdd(trap, z, float(passes + 1u));\n"
                 "    return sdeOrbitTrapBlend(trap, fine, sdeFractalBlendWeight(coarseW, z.w, detail));\n}\n";
}

// PySpace's demo scenes (ray_marcher_demo.py), in fractal units, with the
// radius each fits inside, measured by casting rays at it from afar.
struct Preset {
    float extent;
    uint32_t iterations;
    std::vector<mf_fold> loop;
    mf_fold shape;
};

mf_fold fold(mf_fold_op op, float x = 0.0f, float y = 0.0f, float z = 0.0f, float k = 0.0f)
{
    return {static_cast<uint32_t>(op), {x, y, z}, {0.0f, 0.0f, 0.0f}, k};
}

mf_fold scalar(mf_fold_op op, float k)
{
    return fold(op, 0.0f, 0.0f, 0.0f, k);
}

mf_fold sphereFold(float minRadius, float fixedRadius)
{
    mf_fold f = fold(MF_FOLD_SPHERE);
    f.u[0] = minRadius;
    f.u[1] = fixedRadius;
    return f;
}

mf_fold box(float half)
{
    mf_fold f = fold(MF_SHAPE_BOX);
    f.u[0] = f.u[1] = f.u[2] = half;
    return f;
}

Preset preset(uint32_t id)
{
    constexpr float kPi = 3.14159265f;
    switch (id) {
    case MF_FRACTAL_MANDELBOX: // PySpace's sphere fold radii are squared: 0.5 and 1.0
        return {10.6f, 16, {fold(MF_FOLD_BOX, 1.0f, 1.0f, 1.0f), sphereFold(std::sqrt(0.5f), 1.0f),
                                  scalar(MF_FOLD_SCALE_ORIGIN, 2.0f)},
                box(6.0f)};
    case MF_FRACTAL_MENGER:
        return {1.8f, 8, {fold(MF_FOLD_ABS), fold(MF_FOLD_MENGER), fold(MF_FOLD_SCALE_TRANSLATE, -2.0f, -2.0f, 0.0f, 3.0f),
                                fold(MF_FOLD_PLANE, 0.0f, 0.0f, -1.0f, -1.0f)},
                box(2.0f)};
    case MF_FRACTAL_SIERPINSKI_TETRAHEDRON:
        return {1.8f, 9, {fold(MF_FOLD_SIERPINSKI), fold(MF_FOLD_SCALE_TRANSLATE, -1.0f, -1.0f, -1.0f, 2.0f)},
                scalar(MF_SHAPE_TETRAHEDRON, 1.0f)};
    case MF_FRACTAL_MAUSOLEUM:
        return {3.5f, 8, {fold(MF_FOLD_BOX, 0.34f, 0.34f, 0.34f), fold(MF_FOLD_MENGER),
                                 fold(MF_FOLD_SCALE_TRANSLATE, -5.27f, -0.34f, 0.0f, 3.28f),
                                 scalar(MF_FOLD_ROTATE_X, kPi / 2.0f)},
                box(2.0f)};
    case MF_FRACTAL_TREE_PLANET:
        return {11.5f, 30, {scalar(MF_FOLD_ROTATE_Y, 0.44f), fold(MF_FOLD_ABS), fold(MF_FOLD_MENGER),
                                  fold(MF_FOLD_SCALE_TRANSLATE, -2.0f, -4.8f, 0.0f, 1.3f),
                                  fold(MF_FOLD_PLANE, 0.0f, 0.0f, -1.0f, 0.0f)},
                box(4.8f)};
    case MF_FRACTAL_SNOW_STADIUM:
        return {15.0f, 30, {scalar(MF_FOLD_ROTATE_Y, 3.33f), fold(MF_FOLD_SIERPINSKI),
                                  scalar(MF_FOLD_ROTATE_X, 0.15f), fold(MF_FOLD_MENGER),
                                  fold(MF_FOLD_SCALE_TRANSLATE, -6.61f, -4.0f, -2.42f, 1.57f)},
                box(4.8f)};
    case MF_FRACTAL_BUTTERWEED_HILLS:
        return {1.9f, 30, {fold(MF_FOLD_ABS), fold(MF_FOLD_SCALE_TRANSLATE, -1.0f, -0.5f, -0.2f, 1.5f),
                                  scalar(MF_FOLD_ROTATE_X, 3.61f), scalar(MF_FOLD_ROTATE_Y, 2.03f)},
                scalar(MF_SHAPE_SPHERE, 1.0f)};
    default:
        return {};
    }
}

float evalSde(const mf_context& ctx, float3 p, float detail = 0.0f)
{
    using namespace manifold::sde;
    return sdeApplyCarveGrid(evalWorld(ctx, p, detail), p, ctx.grid.view());
}

// A copy of the fractal to evaluate at a point, for runFractalJobs.
struct FractalJob {
    size_t point;
    manifold::sde::SdeFractalFrame frame;
    float d;
};

// sdeFractalIn into each job's d, with the points inside their copy's bound
// gathered into batches.
void runFractalJobs(const manifold::sde::SdeFractal& fractal, const float3* p, std::vector<FractalJob>& jobs,
                    float detail)
{
    using namespace manifold::sde;
    size_t index[kSdeFractalBatch];
    float3 local[kSdeFractalBatch];
    float details[kSdeFractalBatch];
    float units[kSdeFractalBatch];
    uint32_t n = 0;
    const auto flush = [&] {
        sdeFractalUnitsBatch(fractal, local, details, n, units);
        for (uint32_t j = 0; j < n; ++j) {
            FractalJob& job = jobs[index[j]];
            job.d = sdeFractalMetres(fractal, job.frame, units[j], job.d);
        }
        n = 0;
    };
    for (size_t i = 0; i < jobs.size(); ++i) {
        FractalJob& job = jobs[i];
        job.d = sdeFractalToBound(job.frame, p[job.point]);
        if (job.d > sdeFractalSkipDistance(job.frame))
            continue;
        index[n] = i;
        local[n] = sdeFractalLocal(job.frame, p[job.point]);
        details[n] = sdeFractalDetail(job.frame, detail);
        if (++n == kSdeFractalBatch)
            flush();
    }
    if (n > 0)
        flush();
}

// The sites and hashes of the 27 grid cubes around the last cube asked for,
// and the frames of the last few regions: points in a batch are usually near each
// other, so most lookups hit.
class RegionCache {
public:
    RegionCache(const manifold::sde::SdePlanet& planet, const manifold::sde::SdeFractal& fractal)
        : planet_(planet), fractal_(fractal)
    {
    }

    // The cubes (cx - 1 .. cx + 1, ...), z fastest; valid until the next call.
    struct Cube {
        float3 site;
        uint32_t h;
        uint32_t filled; // sdeRegionFilled when copies are alike, else 0, as sdeRegionFind has it
    };
    const Cube* around(int cx, int cy, int cz)
    {
        using namespace manifold::sde;
        if (!hasCubes_ || cx != cx_ || cy != cy_ || cz != cz_) {
            const bool alike = sdeRegionCopiesAlike(fractal_) == 1u;
            int k = 0;
            for (int x = cx - 1; x <= cx + 1; x++)
                for (int y = cy - 1; y <= cy + 1; y++)
                    for (int z = cz - 1; z <= cz + 1; z++) {
                        const uint32_t h = sdeRegionHash(fractal_, x, y, z);
                        cubes_[k++] = {sdeRegionSite(fractal_, x, y, z, h), h,
                                       alike ? sdeRegionFilled(fractal_, h) : 0u};
                    }
            cx_ = cx;
            cy_ = cy;
            cz_ = cz;
            hasCubes_ = true;
        }
        return cubes_;
    }

    const manifold::sde::SdeFractalFrame& frame(int x, int y, int z, const Cube& cube)
    {
        for (Frame& f : frames_)
            if (f.used && f.x == x && f.y == y && f.z == z)
                return f.frame;
        Frame& f = frames_[next_];
        next_ = (next_ + 1) % kFrames;
        f = {x, y, z, true, manifold::sde::sdeRegionFrame(planet_, fractal_, cube.h, cube.site)};
        return f.frame;
    }

private:
    struct Frame {
        int x = 0, y = 0, z = 0;
        bool used = false;
        manifold::sde::SdeFractalFrame frame{};
    };
    static constexpr int kFrames = 8;
    const manifold::sde::SdePlanet& planet_;
    const manifold::sde::SdeFractal& fractal_;
    bool hasCubes_ = false;
    int cx_ = 0, cy_ = 0, cz_ = 0;
    Cube cubes_[27];
    Frame frames_[kFrames];
    int next_ = 0;
};

// sdeWorld's region branch for count points, step for step, with the copies
// of the fractal evaluated in batches: first each point's own region, then,
// for points near a band, the regions around it. Points clear of every
// region (sdeRegionClear) skip both. With sharp borders, sdeRegionsSharp
// finishes each point from its own region, unbatched past a wall.
void evalRegionsBatch(const mf_context& ctx, const float3* p, size_t count, float* out, float detail)
{
    using namespace manifold::sde;
    const SdeFractal fractal = ctx.fractal.view();
    const float halfBand = sdeRegionHalfBand(fractal);
    const float clearSkip = sdeRegionClearSkip(fractal);
    const bool sharp = fractal.regionTransition <= 0.0f;
    const bool alike = sdeRegionCopiesAlike(fractal) == 1u;
    RegionCache cache(ctx.planet, fractal);
    struct Point {
        SdeRegionQuery r;
        SdeFractalFrame frame;
        float planet = 0.0f;
        bool havePlanet = false;
        float own = 0.0f;
        float clear = 0.0f;
        float beyond = 1.0e20f; // see SdeRegionSum::beyond
    };
    std::vector<Point> points(count);
    std::vector<FractalJob> jobs;
    const auto planetAt = [&](size_t i) {
        Point& pt = points[i];
        if (!pt.havePlanet) {
            pt.planet = sdePlanet(ctx.planet, p[i]);
            pt.havePlanet = true;
        }
    };
    for (size_t i = 0; i < count; ++i) {
        Point& pt = points[i];
        pt.clear = sdeRegionClear(ctx.planet, fractal, p[i]);
        if (pt.clear >= clearSkip)
            continue;
        SdeRegionQuery r = sdeRegionFindStart(ctx.planet, fractal, p[i]);
        const RegionCache::Cube* cubes = cache.around(r.cx, r.cy, r.cz);
        int k = 0;
        for (int x = r.cx - 1; x <= r.cx + 1; x++)
            for (int y = r.cy - 1; y <= r.cy + 1; y++)
                for (int z = r.cz - 1; z <= r.cz + 1; z++, k++)
                    r = sdeRegionFindSite(r, x, y, z, cubes[k].site, cubes[k].filled);
        pt.r = sdeRegionFindEnd(fractal, r);
        const int own = (pt.r.ix - r.cx + 1) * 9 + (pt.r.iy - r.cy + 1) * 3 + (pt.r.iz - r.cz + 1);
        pt.frame = cache.frame(pt.r.ix, pt.r.iy, pt.r.iz, cubes[own]);
        if (sdeRegionUsesPlanet(fractal, pt.frame) == 1u)
            planetAt(i);
        if (pt.frame.filled == 1u)
            jobs.push_back({i, pt.frame, 0.0f});
    }
    runFractalJobs(fractal, p, jobs, detail);

    // Regions summed per point, in sdeRegions' order (the own region, then
    // the members): b, and the distance d, or the index of the job that
    // finishes it.
    struct Neighbour {
        float b;
        float d;
        size_t job;
    };
    constexpr size_t kNoJob = ~size_t{0};
    std::vector<Neighbour> neighbours;
    std::vector<size_t> firstNeighbour(count + 1, 0);
    std::vector<FractalJob> nearJobs;
    size_t next = 0;
    for (size_t i = 0; i < count; ++i) {
        Point& pt = points[i];
        firstNeighbour[i] = neighbours.size();
        if (pt.clear >= clearSkip)
            continue;
        float copy = 0.0f;
        if (pt.frame.filled == 1u)
            copy = jobs[next++].d;
        pt.own = sdeRegionDistance(fractal, pt.frame, pt.planet, copy);
        if (sharp) {
            pt.own = sdeRegionsSharp(ctx.planet, fractal, pt.r, pt.frame, p[i], detail, pt.own);
            continue;
        }
        neighbours.push_back({0.0f, pt.own, kNoJob});
        if (pt.r.apart >= 2.0f * halfBand) {
            pt.beyond = pt.r.apart;
            continue;
        }
        const SdeRegionQuery& r = pt.r;
        const RegionCache::Cube* cubes = cache.around(r.cx, r.cy, r.cz);
        int k = 0;
        for (int x = r.cx - 1; x <= r.cx + 1; x++)
            for (int y = r.cy - 1; y <= r.cy + 1; y++)
                for (int z = r.cz - 1; z <= r.cz + 1; z++) {
                    const RegionCache::Cube& cube = cubes[k++];
                    if (x == r.ix && y == r.iy && z == r.iz)
                        continue;
                    const float b = sdeRegionBorder(fractal, r, cube.site);
                    if (b >= 2.0f * halfBand) {
                        pt.beyond = std::min(pt.beyond, b);
                        continue;
                    }
                    if (alike && sdeRegionFilled(fractal, cube.h) == pt.frame.filled)
                        continue; // the same world as the own region's: no band
                    const SdeFractalFrame other = cache.frame(x, y, z, cube);
                    if (sdeRegionUsesPlanet(fractal, other) == 1u)
                        planetAt(i);
                    if (other.filled == 1u) {
                        neighbours.push_back({b, 0.0f, nearJobs.size()});
                        nearJobs.push_back({i, other, 0.0f});
                    } else {
                        neighbours.push_back({b, sdeRegionDistance(fractal, other, pt.planet, 0.0f), kNoJob});
                    }
                }
    }
    firstNeighbour[count] = neighbours.size();
    runFractalJobs(fractal, p, nearJobs, detail);

    for (size_t i = 0; i < count; ++i) {
        const Point& pt = points[i];
        if (pt.clear >= clearSkip) {
            out[i] = pt.clear;
            continue;
        }
        if (sharp) {
            out[i] = pt.clear > 0.0f ? std::max(pt.own, pt.clear) : pt.own;
            continue;
        }
        SdeRegionSum s = sdeRegionSumStart();
        for (size_t j = firstNeighbour[i]; j < firstNeighbour[i + 1]; ++j) {
            const Neighbour& n = neighbours[j];
            float d = n.d;
            if (n.job != kNoJob)
                d = sdeRegionDistance(fractal, nearJobs[n.job].frame, pt.planet, nearJobs[n.job].d);
            s = sdeRegionSumAdd(s, n.b, halfBand, d);
        }
        out[i] = sdeRegionSumFinish(fractal, pt.r, sdeRegionSumBeyond(s, pt.beyond), pt.own, 0.0f);
        if (pt.clear > 0.0f)
            out[i] = std::max(out[i], pt.clear);
    }
}

// evalSde for count points, with identical results. Fractals run through
// sdeFractalUnitsBatch, so evaluate as many points per call as you can.
void evalSdeBatch(const mf_context& ctx, const float3* p, size_t count, float* out, float detail = 0.0f)
{
    using namespace manifold::sde;
    const SdeCarveGrid grid = ctx.grid.view();
    const SdeFractal fractal = ctx.fractal.view();
    if (ctx.fractal.steps.empty()) {
        for (size_t i = 0; i < count; ++i)
            out[i] = sdePlanet(ctx.planet, p[i]);
    } else if (fractal.regions == 1u && sdeRegionCopiesAlike(fractal) == 1u && fractal.regionFraction <= 0.0f) {
        for (size_t i = 0; i < count; ++i) // every region the planet alone, as sdeWorld has it
            out[i] = sdePlanet(ctx.planet, p[i]);
    } else if (fractal.regions == 1u && !(sdeRegionCopiesAlike(fractal) == 1u && fractal.regionFraction >= 1.0f)) {
        evalRegionsBatch(ctx, p, count, out, detail);
    } else { // no regions, or every region the fractal
        std::vector<FractalJob> jobs(count);
        const SdeFractalFrame frame = sdeFractalFrame(fractal);
        for (size_t i = 0; i < count; ++i)
            jobs[i] = {i, frame, 0.0f};
        runFractalJobs(fractal, p, jobs, detail);
        for (size_t i = 0; i < count; ++i) {
            out[i] = jobs[i].d;
            if (fractal.combine != kSdeCombineReplace)
                out[i] = sdeCombine(fractal.combine, sdePlanet(ctx.planet, p[i]), out[i], fractal.blend);
        }
    }
    for (size_t i = 0; i < count; ++i)
        out[i] = sdeApplyCarveGrid(out[i], p[i], grid);
}

// With c the box centre and h its half-diagonal, every carve whose sphere
// comes within h of c is applied at c, in order; the rest can't touch the
// box. Then d > h means the box is air and d < -h means it's solid. (Point
// evaluation can't be used directly: the grid caps |d|, so big boxes would
// never come out solid once any carve exists.)
mf_box_class classifyBox(const mf_context& ctx, float3 lo, float3 hi, float detail = 0.0f)
{
    using namespace manifold::sde;
    const float3 c = (lo + hi) * 0.5f;
    const float h = length((hi - lo) * 0.5f);
    float d = evalWorld(ctx, c, detail);

    // Carves within h of c all overlap some cell of the cube [c - h, c + h],
    // so they're in those cells' lists or the global list. Walking the cells
    // only pays off when there are fewer of them than carves.
    const CarveGrid& grid = ctx.grid;
    const uint32_t listed = static_cast<uint32_t>(grid.carves.size()) - grid.globalCount;
    bool walkCells = listed > 0 && h < kMaxListedReach && std::fabs(c.x) < kMaxListedCoord
                  && std::fabs(c.y) < kMaxListedCoord && std::fabs(c.z) < kMaxListedCoord;
    int lo3[3] = {}, hi3[3] = {};
    if (walkCells) {
        const float cc[3] = {c.x, c.y, c.z};
        uint64_t cellCount = 1;
        for (int a = 0; a < 3; ++a) {
            lo3[a] = sdeCarveCellCoord(cc[a] - h);
            hi3[a] = sdeCarveCellCoord(cc[a] + h);
            cellCount *= static_cast<uint64_t>(hi3[a] - lo3[a] + 1);
        }
        walkCells = cellCount <= ctx.carves.size();
    }
    if (walkCells && !grid.hasAdds) {
        // Subtracts commute and repeat harmlessly, so any order will do.
        const uint32_t mask = static_cast<uint32_t>(grid.cells.size() - 1);
        for (int x = lo3[0]; x <= hi3[0]; ++x)
            for (int y = lo3[1]; y <= hi3[1]; ++y)
                for (int z = lo3[2]; z <= hi3[2]; ++z) {
                    const SdeCarveCell cell = grid.cells[sdeCarveSlot(x, y, z, mask)];
                    for (uint32_t j = 0; j < cell.count; ++j)
                        d = sdeApplyCarve(d, c, grid.carves[cell.offset + j]);
                }
    } else if (walkCells) {
        // Adds don't commute with subtracts: gather each carve once, then
        // apply them in the order they were added.
        thread_local std::vector<uint32_t> found;
        found.clear();
        try {
            const uint32_t mask = static_cast<uint32_t>(grid.cells.size() - 1);
            for (int x = lo3[0]; x <= hi3[0]; ++x)
                for (int y = lo3[1]; y <= hi3[1]; ++y)
                    for (int z = lo3[2]; z <= hi3[2]; ++z) {
                        const SdeCarveCell cell = grid.cells[sdeCarveSlot(x, y, z, mask)];
                        found.insert(found.end(), grid.sources.begin() + cell.offset,
                                     grid.sources.begin() + cell.offset + cell.count);
                    }
        } catch (const std::bad_alloc&) {
            return MF_BOX_SURFACE; // the answer that never skips anything
        }
        std::sort(found.begin(), found.end());
        found.erase(std::unique(found.begin(), found.end()), found.end());
        for (uint32_t i : found)
            d = sdeApplyCarve(d, c, toSde(ctx.carves[i]));
    } else {
        for (const mf_carve& carve : ctx.carves)
            d = sdeApplyCarve(d, c, toSde(carve));
    }

    if (d > h)
        return MF_BOX_EMPTY;
    if (d < -h)
        return MF_BOX_SOLID;
    return MF_BOX_SURFACE;
}

} // namespace

struct mf_mesh {
    std::vector<float> positions;
    std::vector<float> normals;
    std::vector<uint32_t> indices;
};

namespace {

constexpr uint64_t kMaxMeshCells = uint64_t(1) << 24;
// Cells per side of the blocks that mf_classify_box may skip. Smaller blocks
// prove more of a planet's rock solid; 4 is as fast as 8 on fractals and
// faster than 2.
constexpr uint32_t kMeshBlock = 4;

// Unit gradient of the SDE (pointing into air), from samples at p + kNormalTaps[t] * e.
const float3 kNormalTaps[4] = {float3(1.0f, -1.0f, -1.0f), float3(-1.0f, -1.0f, 1.0f), float3(-1.0f, 1.0f, -1.0f),
                               float3(1.0f, 1.0f, 1.0f)};

float3 sdeNormal(const mf_context& ctx, float3 p, const float samples[4])
{
    using namespace manifold::sde;
    const float3 g = kNormalTaps[0] * samples[0] + kNormalTaps[1] * samples[1] + kNormalTaps[2] * samples[2]
                   + kNormalTaps[3] * samples[3];
    const float len = length(g);
    if (len > 0.0f)
        return g * (1.0f / len);
    const float3 up = p - ctx.planet.center; // flat spot in the estimate; fall back to radial up
    return up * (1.0f / std::max(length(up), 1e-6f));
}

// Surface Nets: one vertex per cell the surface crosses, at the mean of its
// edge crossings, and one quad per grid edge the surface crosses, joining the
// four cells around that edge. With shareLast, edges starting in the last
// layer of cells along their own axis are left out: a region one cell larger
// than a chunk then meshes exactly the edges its neighbours don't.
void buildMesh(const mf_context& ctx, const mf_mesh_params& params, mf_mesh& mesh, bool shareLast = false)
{
    const uint32_t n[3] = {params.cells[0], params.cells[1], params.cells[2]};
    const size_t pts[3] = {size_t(n[0]) + 1, size_t(n[1]) + 1, size_t(n[2]) + 1};
    const float3 origin(params.origin[0], params.origin[1], params.origin[2]);
    const float cs = params.cell_size;
    const auto pointIndex = [&](size_t i, size_t j, size_t k) { return i + pts[0] * (j + pts[1] * k); };
    const auto cellIndex = [&](size_t i, size_t j, size_t k) { return i + n[0] * (j + size_t(n[1]) * k); };
    const auto pointAt = [&](size_t i, size_t j, size_t k) {
        return origin + float3(float(i) * cs, float(j) * cs, float(k) * cs);
    };

    // Classify blocks, evaluate the SDE only at the points of blocks that may
    // hold surface, and give the rest the sign their block was proven (or,
    // with interior_spacing, guessed) to have. Points shared with a surface
    // block are evaluated, and signs always agree.
    const uint32_t blocks[3] = {(n[0] + kMeshBlock - 1) / kMeshBlock, (n[1] + kMeshBlock - 1) / kMeshBlock,
                                (n[2] + kMeshBlock - 1) / kMeshBlock};
    struct Block {
        uint32_t lo[3], hi[3]; // cell range [lo, hi)
        mf_box_class cls;
        bool guessed = false; // solid by interior sampling, not proven
    };
    std::vector<Block> blockList;
    blockList.reserve(size_t(blocks[0]) * blocks[1] * blocks[2]);
    for (uint32_t bz = 0; bz < blocks[2]; ++bz)
        for (uint32_t by = 0; by < blocks[1]; ++by)
            for (uint32_t bx = 0; bx < blocks[0]; ++bx) {
                Block b{{bx * kMeshBlock, by * kMeshBlock, bz * kMeshBlock}, {}, MF_BOX_SURFACE};
                for (int a = 0; a < 3; ++a)
                    b.hi[a] = std::min(b.lo[a] + kMeshBlock, n[a]);
                b.cls = classifyBox(ctx, pointAt(b.lo[0], b.lo[1], b.lo[2]), pointAt(b.hi[0], b.hi[1], b.hi[2]),
                                    params.detail);
                blockList.push_back(b);
            }

    std::vector<float> values(pts[0] * pts[1] * pts[2], NAN);
    // Points are queued and evaluated in batches; see evalSdeBatch.
    constexpr size_t kPendingBatch = 4096;
    std::vector<size_t> pending;
    std::vector<float3> pendingAt;
    std::vector<float> pendingValues(kPendingBatch);
    const auto evalPending = [&] {
        evalSdeBatch(ctx, pendingAt.data(), pendingAt.size(), pendingValues.data(), params.detail);
        for (size_t i = 0; i < pending.size(); ++i)
            values[pending[i]] = pendingValues[i];
        pending.clear();
        pendingAt.clear();
    };
    const auto queue = [&](uint32_t i, uint32_t j, uint32_t k) {
        float& v = values[pointIndex(i, j, k)];
        if (!std::isnan(v))
            return;
        v = 0.0f; // queued
        pending.push_back(pointIndex(i, j, k));
        pendingAt.push_back(pointAt(i, j, k));
        if (pending.size() == kPendingBatch)
            evalPending();
    };
    const auto evalSurfaceBlocks = [&] {
        for (const Block& b : blockList) {
            if (b.cls != MF_BOX_SURFACE)
                continue;
            for (uint32_t k = b.lo[2]; k <= b.hi[2]; ++k)
                for (uint32_t j = b.lo[1]; j <= b.hi[1]; ++j)
                    for (uint32_t i = b.lo[0]; i <= b.hi[0]; ++i)
                        queue(i, j, k);
        }
        evalPending();
    };

    // Interior sampling (mf_mesh_params.interior_spacing): sample each block
    // that may hold surface every `step` points along each axis, its far
    // faces included, and guess it solid if every sample is rock.
    const uint32_t step = std::min(params.interior_spacing, kMeshBlock);
    if (step >= 2) {
        const auto axisSamples = [&](const Block& b, int a, uint32_t* out) {
            int count = 0;
            for (uint32_t c = b.lo[a];; c += step) {
                out[count++] = std::min(c, b.hi[a]);
                if (c >= b.hi[a])
                    return count;
            }
        };
        const auto forEachSample = [&](const Block& b, auto fn) {
            uint32_t s[3][kMeshBlock + 1];
            const int count[3] = {axisSamples(b, 0, s[0]), axisSamples(b, 1, s[1]), axisSamples(b, 2, s[2])};
            for (int z = 0; z < count[2]; ++z)
                for (int y = 0; y < count[1]; ++y)
                    for (int x = 0; x < count[0]; ++x)
                        fn(s[0][x], s[1][y], s[2][z]);
        };
        for (const Block& b : blockList)
            if (b.cls == MF_BOX_SURFACE)
                forEachSample(b, queue);
        evalPending();
        for (Block& b : blockList) {
            if (b.cls != MF_BOX_SURFACE)
                continue;
            bool rock = true;
            forEachSample(b, [&](uint32_t i, uint32_t j, uint32_t k) { rock = rock && values[pointIndex(i, j, k)] < 0.0f; });
            if (rock) {
                b.cls = MF_BOX_SOLID;
                b.guessed = true;
            }
        }
    }

    // Evaluate the blocks that may hold surface. A guessed block whose points
    // shared with them turn out not to be rock can't be solid after all: it's
    // evaluated too, which may in turn undo a neighbour's guess. So where a
    // guess stands, every evaluated point around it is rock, and the mesh
    // stays closed.
    for (;;) {
        evalSurfaceBlocks();
        bool undone = false;
        for (Block& b : blockList) {
            if (!b.guessed || b.cls != MF_BOX_SOLID)
                continue;
            bool rock = true;
            for (uint32_t k = b.lo[2]; k <= b.hi[2] && rock; ++k)
                for (uint32_t j = b.lo[1]; j <= b.hi[1] && rock; ++j)
                    for (uint32_t i = b.lo[0]; i <= b.hi[0] && rock; ++i) {
                        const float v = values[pointIndex(i, j, k)];
                        rock = std::isnan(v) || v < 0.0f;
                    }
            if (!rock) {
                b.cls = MF_BOX_SURFACE;
                undone = true;
            }
        }
        if (!undone)
            break;
    }
    for (const Block& b : blockList) {
        if (b.cls == MF_BOX_SURFACE)
            continue;
        const float sign = b.cls == MF_BOX_EMPTY ? 1e30f : -1e30f;
        for (uint32_t k = b.lo[2]; k <= b.hi[2]; ++k)
            for (uint32_t j = b.lo[1]; j <= b.hi[1]; ++j)
                for (uint32_t i = b.lo[0]; i <= b.hi[0]; ++i) {
                    float& v = values[pointIndex(i, j, k)];
                    if (std::isnan(v))
                        v = sign;
                }
    }

    // Vertices. Only cells in surface blocks can have corners of both signs.
    // Corner c of a cell is offset by (c & 1, c >> 1 & 1, c >> 2 & 1).
    static constexpr int kEdges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3},
                                          {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
    std::vector<uint32_t> cellVertex(size_t(n[0]) * n[1] * n[2], UINT32_MAX);
    std::vector<size_t> surfaceCells;
    for (const Block& b : blockList) {
        if (b.cls != MF_BOX_SURFACE)
            continue;
        for (uint32_t k = b.lo[2]; k < b.hi[2]; ++k)
            for (uint32_t j = b.lo[1]; j < b.hi[1]; ++j)
                for (uint32_t i = b.lo[0]; i < b.hi[0]; ++i) {
                    float v[8];
                    int inside = 0;
                    for (int c = 0; c < 8; ++c) {
                        v[c] = values[pointIndex(i + (c & 1), j + (c >> 1 & 1), k + (c >> 2 & 1))];
                        inside += v[c] < 0.0f;
                    }
                    if (inside == 0 || inside == 8)
                        continue;
                    float3 sum(0.0f);
                    int crossings = 0;
                    for (const auto& e : kEdges) {
                        if ((v[e[0]] < 0.0f) == (v[e[1]] < 0.0f))
                            continue;
                        const float t = v[e[0]] / (v[e[0]] - v[e[1]]);
                        const float3 p0 = pointAt(i + (e[0] & 1), j + (e[0] >> 1 & 1), k + (e[0] >> 2 & 1));
                        const float3 p1 = pointAt(i + (e[1] & 1), j + (e[1] >> 1 & 1), k + (e[1] >> 2 & 1));
                        sum = sum + p0 + (p1 - p0) * t;
                        ++crossings;
                    }
                    const float3 p = sum * (1.0f / float(crossings));
                    cellVertex[cellIndex(i, j, k)] = static_cast<uint32_t>(mesh.positions.size() / 3);
                    mesh.positions.insert(mesh.positions.end(), {p.x, p.y, p.z});
                    surfaceCells.push_back(cellIndex(i, j, k));
                }
    }

    // Normals, from the SDE around each vertex, sampled in batches.
    const size_t vertexCount = mesh.positions.size() / 3;
    const auto vertexAt = [&](size_t v) {
        return float3(mesh.positions[3 * v], mesh.positions[3 * v + 1], mesh.positions[3 * v + 2]);
    };
    mesh.normals.resize(mesh.positions.size());
    std::vector<float3> taps(kPendingBatch);
    std::vector<float> tapValues(kPendingBatch);
    for (size_t start = 0; start < vertexCount; start += kPendingBatch / 4) {
        const size_t count = std::min(vertexCount - start, kPendingBatch / 4);
        for (size_t v = 0; v < count; ++v)
            for (int t = 0; t < 4; ++t)
                taps[4 * v + t] = vertexAt(start + v) + kNormalTaps[t] * (0.1f * cs);
        evalSdeBatch(ctx, taps.data(), 4 * count, tapValues.data(), params.detail);
        for (size_t v = 0; v < count; ++v) {
            const float3 normal = sdeNormal(ctx, vertexAt(start + v), &tapValues[4 * v]);
            mesh.normals[3 * (start + v)] = normal.x;
            mesh.normals[3 * (start + v) + 1] = normal.y;
            mesh.normals[3 * (start + v) + 2] = normal.z;
        }
    }

    // Quads. Each grid edge is owned by the cell at its lower end; along axis
    // a, the four cells around it step back along the other two axes (b, c),
    // visited counter-clockwise seen from +a. That faces +a, which is the air
    // side when the edge starts in rock; otherwise the winding is reversed.
    for (size_t index : surfaceCells) {
        const uint32_t cell[3] = {uint32_t(index % n[0]), uint32_t(index / n[0] % n[1]),
                                  uint32_t(index / (size_t(n[0]) * n[1]))};
        const float v0 = values[pointIndex(cell[0], cell[1], cell[2])];
        for (int a = 0; a < 3; ++a) {
            const int b = (a + 1) % 3, c = (a + 2) % 3;
            if (cell[b] == 0 || cell[c] == 0)
                continue; // the edge lies on the region boundary
            if (shareLast && cell[a] + 1 == n[a])
                continue; // the next chunk's
            uint32_t end[3] = {cell[0], cell[1], cell[2]};
            ++end[a];
            const float v1 = values[pointIndex(end[0], end[1], end[2])];
            if ((v0 < 0.0f) == (v1 < 0.0f))
                continue;
            uint32_t q[4];
            static constexpr bool kStepBack[4][2] = {{false, false}, {true, false}, {true, true}, {false, true}};
            bool missing = false;
            for (int s = 0; s < 4; ++s) {
                uint32_t at[3] = {cell[0], cell[1], cell[2]};
                at[b] -= kStepBack[s][0];
                at[c] -= kStepBack[s][1];
                q[s] = cellVertex[cellIndex(at[0], at[1], at[2])];
                missing = missing || q[s] == UINT32_MAX;
            }
            // Every cell around a crossed edge has a vertex unless a block
            // was proven solid or empty and wasn't: a distance that claims
            // more room than there is. Leave a hole rather than index past
            // the vertices.
            if (missing)
                continue;
            if (!(v0 < 0.0f))
                std::swap(q[1], q[3]); // reverse the winding
            // The four vertices rarely lie in a plane. Split along whichever
            // diagonal keeps both triangles facing the way the surface does;
            // the wrong one can fold a triangle backwards on curved ground.
            const auto alignment = [&](uint32_t a, uint32_t b, uint32_t c) {
                const auto at = [&](uint32_t v) {
                    return float3(mesh.positions[3 * v], mesh.positions[3 * v + 1], mesh.positions[3 * v + 2]);
                };
                const auto normalAt = [&](uint32_t v) {
                    return float3(mesh.normals[3 * v], mesh.normals[3 * v + 1], mesh.normals[3 * v + 2]);
                };
                const float3 pa = at(a), e1 = at(b) - pa, e2 = at(c) - pa;
                const float3 face(e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x);
                const float len = manifold::sde::length(face);
                return len > 0.0f
                         ? manifold::sde::dot(face, normalAt(a) + normalAt(b) + normalAt(c)) / len
                         : -3.0f;
            };
            const float split02 = std::min(alignment(q[0], q[1], q[2]), alignment(q[0], q[2], q[3]));
            const float split13 = std::min(alignment(q[0], q[1], q[3]), alignment(q[1], q[2], q[3]));
            if (split02 >= split13)
                mesh.indices.insert(mesh.indices.end(), {q[0], q[1], q[2], q[0], q[2], q[3]});
            else
                mesh.indices.insert(mesh.indices.end(), {q[0], q[1], q[3], q[1], q[2], q[3]});
        }
    }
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
        *out_params = {{0.0f, 0.0f, 0.0f}, 5000.0f, 300.0f, 0.004f, 6u, 1337u};
}

void mf_default_region_params(mf_region_params* out_params)
{
    if (out_params)
        *out_params = {1u, 1500.0f, 0.5f, 50.0f, 0u, 0.3f, MF_REGION_ANCHOR_WORLD, 0.0f, 0.0f};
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

mf_result mf_clone(const mf_context* ctx, mf_context** out_ctx)
{
    if (!out_ctx)
        return MF_ERROR_INVALID_ARGUMENT;
    *out_ctx = nullptr;
    if (!ctx)
        return MF_ERROR_INVALID_ARGUMENT;
    try {
        *out_ctx = new mf_context(*ctx);
        // The copy's planet still points at ctx's erosion.
        (*out_ctx)->planet.erosion =
            (*out_ctx)->erosionSpline.empty() ? nullptr : (*out_ctx)->erosionSpline.data();
    } catch (const std::bad_alloc&) {
        return MF_ERROR_OUT_OF_MEMORY;
    }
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
    ctx->erosion = {};
    ctx->erosionSpline = {};
    ctx->water = {};
    ctx->waterKinds = {};
    ctx->drainage = {};
    ctx->drainsTo = {};
    ctx->landscape.reset();
    return MF_OK;
}

float mf_sde_eval(const mf_context* ctx, float x, float y, float z)
{
    return evalSde(*ctx, float3(x, y, z));
}

float mf_sde_eval_detail(const mf_context* ctx, float x, float y, float z, float detail)
{
    if (!(detail >= 0.0f) || !isFinite(detail))
        detail = 0.0f;
    return evalSde(*ctx, float3(x, y, z), detail);
}

mf_result mf_sde_eval_batch_detail(const mf_context* ctx, const float* positions_xyz, uint32_t count, float detail,
                                   float* out_distances)
{
    if (!ctx || (count > 0 && (!positions_xyz || !out_distances)) || !(detail >= 0.0f) || !isFinite(detail))
        return MF_ERROR_INVALID_ARGUMENT;
    float3 chunk[256];
    for (uint32_t start = 0; start < count; start += 256) {
        const uint32_t n = std::min(count - start, 256u);
        for (uint32_t i = 0; i < n; ++i) {
            const float* p = positions_xyz + 3 * (size_t(start) + i);
            chunk[i] = float3(p[0], p[1], p[2]);
        }
        evalSdeBatch(*ctx, chunk, n, out_distances + start, detail);
    }
    return MF_OK;
}

mf_result mf_sde_eval_batch(const mf_context* ctx, const float* positions_xyz, uint32_t count,
                            float* out_distances)
{
    return mf_sde_eval_batch_detail(ctx, positions_xyz, count, 0.0f, out_distances);
}

mf_result mf_mesh_region(const mf_context* ctx, const mf_mesh_params* params, mf_mesh** out_mesh)
{
    if (!out_mesh)
        return MF_ERROR_INVALID_ARGUMENT;
    *out_mesh = nullptr;
    if (!ctx || !params)
        return MF_ERROR_INVALID_ARGUMENT;
    const mf_mesh_params& p = *params;
    const uint64_t cells = uint64_t(p.cells[0]) * p.cells[1] * p.cells[2];
    if (!(p.cell_size > 0.0f) || !isFinite(p.cell_size) || cells == 0 || cells > kMaxMeshCells
        || !(p.detail >= 0.0f) || !isFinite(p.detail)
        || !isFinite(p.origin[0] + p.origin[1] + p.origin[2])
        || !isFinite(p.cell_size * float(std::max({p.cells[0], p.cells[1], p.cells[2]}))))
        return MF_ERROR_INVALID_ARGUMENT;
    try {
        auto mesh = std::make_unique<mf_mesh>();
        buildMesh(*ctx, p, *mesh);
        *out_mesh = mesh.release();
    } catch (const std::bad_alloc&) {
        return MF_ERROR_OUT_OF_MEMORY;
    }
    return MF_OK;
}

mf_result mf_mesh_get(const mf_mesh* mesh, mf_mesh_data* out_data)
{
    if (!mesh || !out_data)
        return MF_ERROR_INVALID_ARGUMENT;
    *out_data = {mesh->positions.data(), mesh->normals.data(), mesh->indices.data(),
                 static_cast<uint32_t>(mesh->positions.size() / 3), static_cast<uint32_t>(mesh->indices.size())};
    return MF_OK;
}

void mf_mesh_destroy(mf_mesh* mesh)
{
    delete mesh;
}

namespace {

bool isValid(const mf_lod_params& p)
{
    return p.cell_size > 0.0f && isFinite(p.cell_size) && p.chunk_cells >= 2 && p.levels >= 1
        && p.levels <= MF_MAX_LOD_LEVELS && p.radius >= 2 && p.radius % 2 == 0 && p.radius <= 1024
        && double(p.chunk_cells + 1) * (p.chunk_cells + 1) * (p.chunk_cells + 1) <= double(kMaxMeshCells);
}

double chunkSize(const mf_lod_params& p, int level)
{
    return std::ldexp(double(p.cell_size) * p.chunk_cells, level);
}

// Level `level`'s box centre, in that level's chunks along one axis. Centred
// on the next coarser level's chunk grid (an even coordinate here), a box of
// 2 * radius chunks lies inside the coarser box and its faces fall on that
// box's chunk faces; the coarsest just rounds.
int64_t levelCentre(const mf_lod_params& p, int level, double viewer)
{
    if (level + 1 == int(p.levels))
        return int64_t(std::floor(viewer / chunkSize(p, level) + 0.5));
    return 2 * int64_t(std::floor(viewer / chunkSize(p, level + 1) + 0.5));
}

} // namespace

mf_result mf_lod_chunks(const mf_lod_params* params, const float viewer[3], mf_chunk* out_chunks, uint32_t capacity,
                        uint32_t* out_count)
{
    if (!params || !viewer || !out_count || !isValid(*params) || (capacity > 0 && !out_chunks)
        || !isFinite(viewer[0]) || !isFinite(viewer[1]) || !isFinite(viewer[2]))
        return MF_ERROR_INVALID_ARGUMENT;
    const int64_t n = params->radius;
    uint64_t count = 0;
    for (int level = 0; level < int(params->levels); ++level) {
        int64_t c[3], hole[3];
        for (int a = 0; a < 3; ++a) {
            c[a] = levelCentre(*params, level, viewer[a]);
            // The finer box, in this level's chunks: centred on this level's
            // grid, half as many chunks across.
            hole[a] = level > 0 ? levelCentre(*params, level - 1, viewer[a]) / 2 : 0;
        }
        for (int64_t z = c[2] - n; z < c[2] + n; ++z)
            for (int64_t y = c[1] - n; y < c[1] + n; ++y)
                for (int64_t x = c[0] - n; x < c[0] + n; ++x) {
                    if (level > 0 && std::abs(2 * (x - hole[0]) + 1) < n && std::abs(2 * (y - hole[1]) + 1) < n
                        && std::abs(2 * (z - hole[2]) + 1) < n)
                        continue; // inside the finer box
                    if (x < INT32_MIN || x > INT32_MAX || y < INT32_MIN || y > INT32_MAX || z < INT32_MIN
                        || z > INT32_MAX)
                        return MF_ERROR_INVALID_ARGUMENT;
                    if (count < capacity)
                        out_chunks[count] = {level, int32_t(x), int32_t(y), int32_t(z)};
                    ++count;
                }
    }
    *out_count = static_cast<uint32_t>(std::min<uint64_t>(count, UINT32_MAX));
    return count > capacity && (capacity > 0 || out_chunks) ? MF_ERROR_CAPACITY : MF_OK;
}

mf_result mf_lod_mesh_chunk(const mf_context* ctx, const mf_lod_params* params, const mf_chunk* chunk,
                            mf_mesh** out_mesh)
{
    if (!out_mesh)
        return MF_ERROR_INVALID_ARGUMENT;
    *out_mesh = nullptr;
    if (!ctx || !params || !chunk || !isValid(*params) || chunk->level < 0 || chunk->level >= int32_t(params->levels))
        return MF_ERROR_INVALID_ARGUMENT;
    // The chunk's cells and one more layer along each axis: the edges whose
    // quads need the cells on both sides of a chunk face are then this
    // chunk's, and the rest of the extra layer's are the neighbour's.
    const double size = chunkSize(*params, chunk->level);
    const float cell = float(std::ldexp(double(params->cell_size), chunk->level));
    mf_mesh_params p = {};
    const int32_t at[3] = {chunk->x, chunk->y, chunk->z};
    for (int a = 0; a < 3; ++a) {
        p.origin[a] = float(double(at[a]) * size);
        p.cells[a] = params->chunk_cells + 1;
    }
    p.cell_size = cell;
    p.detail = cell;
    try {
        auto mesh = std::make_unique<mf_mesh>();
        buildMesh(*ctx, p, *mesh, true);
        *out_mesh = mesh.release();
    } catch (const std::bad_alloc&) {
        return MF_ERROR_OUT_OF_MEMORY;
    }
    return MF_OK;
}

mf_box_class mf_classify_box(const mf_context* ctx, const float box_min[3], const float box_max[3])
{
    if (!ctx || !box_min || !box_max)
        return MF_BOX_SURFACE;
    const float3 lo(box_min[0], box_min[1], box_min[2]);
    const float3 hi(box_max[0], box_max[1], box_max[2]);
    // Written so NaNs fail.
    if (!(lo.x <= hi.x && lo.y <= hi.y && lo.z <= hi.z) || !isFinite(lo.x + lo.y + lo.z + hi.x + hi.y + hi.z))
        return MF_BOX_SURFACE;
    return classifyBox(*ctx, lo, hi);
}

mf_result mf_surface_cells(const mf_context* ctx, const mf_surface_cell_params* params, mf_surface_cell* out_cells,
                           uint32_t capacity, uint32_t* out_count)
{
    if (!ctx || !params || !out_count || (capacity > 0 && !out_cells))
        return MF_ERROR_INVALID_ARGUMENT;
    const mf_surface_cell_params& p = *params;
    if (!isFinite(p.center[0] + p.center[1] + p.center[2] + p.viewer[0] + p.viewer[1] + p.viewer[2])
        || !(p.half_size > 0.0f) || !isFinite(p.half_size) || !(p.min_half_size > 0.0f) || !(p.detail >= 0.0f)
        || !isFinite(p.detail))
        return MF_ERROR_INVALID_ARGUMENT;

    // Depth-first with a fixed stack: each level leaves at most 7 siblings
    // waiting, so no allocation is needed.
    constexpr int kMaxDepth = 24;
    struct Node {
        float3 center;
        float half;
        int depth;
    };
    Node stack[7 * kMaxDepth + 1];
    int top = 0;
    stack[top++] = {float3(p.center[0], p.center[1], p.center[2]), p.half_size, 0};
    const float3 viewer(p.viewer[0], p.viewer[1], p.viewer[2]);

    uint64_t count = 0;
    while (top > 0) {
        const Node n = stack[--top];
        const float3 extent(n.half, n.half, n.half);
        if (classifyBox(*ctx, n.center - extent, n.center + extent) != MF_BOX_SURFACE)
            continue;

        // Distance from the viewer to the nearest point of the cube.
        const float3 rel = viewer - n.center;
        const float3 outside(std::max(std::fabs(rel.x) - n.half, 0.0f), std::max(std::fabs(rel.y) - n.half, 0.0f),
                             std::max(std::fabs(rel.z) - n.half, 0.0f));
        const float distance = manifold::sde::length(outside);

        const float childHalf = n.half * 0.5f;
        if (n.depth < kMaxDepth && childHalf >= p.min_half_size && n.half > p.detail * distance) {
            for (int i = 0; i < 8; ++i) {
                const float3 offset(i & 1 ? childHalf : -childHalf, i & 2 ? childHalf : -childHalf,
                                    i & 4 ? childHalf : -childHalf);
                stack[top++] = {n.center + offset, childHalf, n.depth + 1};
            }
        } else {
            if (count < capacity)
                out_cells[count] = {{n.center.x, n.center.y, n.center.z}, n.half};
            ++count;
        }
    }
    *out_count = static_cast<uint32_t>(std::min<uint64_t>(count, UINT32_MAX));
    return count > capacity ? MF_ERROR_CAPACITY : MF_OK;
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
    SdeWorldWalk walk = sdeWorldWalkStart(); // regions are searched for only near their bands
    const SdeCarveGrid grid = ctx->grid.view();
    const SdeFractal fractal = ctx->fractal.view();
    for (int i = 0; i < 1024 && t <= max_distance; ++i) {
        const float3 p = o + d * t;
        walk = sdeWorldWalk(ctx->planet, fractal, p, 0.0f, walk);
        const float dist = sdeApplyCarveGrid(walk.distance, p, grid);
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
        try {
            ctx->grid = buildCarveGrid(ctx->carves);
        } catch (const std::bad_alloc&) {
            ctx->carves.pop_back(); // keep carves and grid in step
            throw;
        }
    } catch (const std::bad_alloc&) {
        return MF_ERROR_OUT_OF_MEMORY;
    }
    return MF_OK;
}

void mf_carve_clear(mf_context* ctx)
{
    if (ctx) {
        ctx->carves.clear();
        ctx->grid = CarveGrid{};
    }
}

uint32_t mf_carve_count(const mf_context* ctx)
{
    return ctx ? static_cast<uint32_t>(ctx->carves.size()) : 0u;
}

const mf_carve* mf_carve_data(const mf_context* ctx)
{
    return ctx ? ctx->carves.data() : nullptr;
}

mf_result mf_get_carve_grid(const mf_context* ctx, mf_carve_grid* out_grid)
{
    if (!ctx || !out_grid)
        return MF_ERROR_INVALID_ARGUMENT;
    const CarveGrid& g = ctx->grid;
    *out_grid = {reinterpret_cast<const mf_carve_cell*>(g.cells.data()),
                 reinterpret_cast<const mf_carve*>(g.carves.data()),
                 static_cast<uint32_t>(g.cells.size()),
                 static_cast<uint32_t>(g.carves.size()),
                 g.globalCount,
                 {g.addMin.x, g.addMin.y, g.addMin.z},
                 {g.addMax.x, g.addMax.y, g.addMax.z}};
    return MF_OK;
}

mf_result mf_set_fractal(mf_context* ctx, const mf_fractal_params* params, const mf_fold* steps, uint32_t count)
{
    if (!ctx)
        return MF_ERROR_INVALID_ARGUMENT;
    if (count == 0) {
        ctx->fractal = Fractal{};
        return MF_OK;
    }
    if (!params || !steps || count > MF_MAX_FRACTAL_STEPS || !isValid(*params, count))
        return MF_ERROR_INVALID_ARGUMENT;
    try {
        Fractal fractal{*params, std::vector<manifold::sde::SdeFractalStep>(count)};
        bool anyShape = false;
        for (uint32_t i = 0; i < count; ++i) {
            if (!prepareStep(steps[i], fractal.steps[i]))
                return MF_ERROR_INVALID_ARGUMENT;
            anyShape = anyShape || isShape(steps[i].op);
        }
        if (!anyShape)
            return MF_ERROR_INVALID_ARGUMENT;
        ctx->fractal = std::move(fractal);
    } catch (const std::bad_alloc&) {
        return MF_ERROR_OUT_OF_MEMORY;
    }
    return MF_OK;
}

mf_result mf_get_fractal(const mf_context* ctx, mf_fractal_view* out_view)
{
    if (!ctx || !out_view)
        return MF_ERROR_INVALID_ARGUMENT;
    const Fractal& f = ctx->fractal;
    *out_view = {reinterpret_cast<const mf_fractal_step*>(f.steps.data()), static_cast<uint32_t>(f.steps.size()),
                 f.params};
    return MF_OK;
}

mf_result mf_fractal_source(const mf_context* ctx, char* out_text, uint32_t capacity, uint32_t* out_length)
{
    if (!ctx || !out_length || (capacity > 0 && !out_text))
        return MF_ERROR_INVALID_ARGUMENT;
    std::string text;
    try {
        text = fractalSource(ctx->fractal) + "\n" + fractalTrapSource(ctx->fractal);
    } catch (const std::bad_alloc&) {
        return MF_ERROR_OUT_OF_MEMORY;
    }
    *out_length = static_cast<uint32_t>(text.size());
    if (capacity <= text.size())
        return MF_ERROR_CAPACITY;
    std::memcpy(out_text, text.c_str(), text.size() + 1);
    return MF_OK;
}

mf_result mf_fractal_preset(uint32_t preset_id, const float center[3], float radius, mf_fractal_params* out_params,
                            mf_fold* out_steps, uint32_t capacity, uint32_t* out_count)
{
    if (!center || !out_params || !out_count || (capacity > 0 && !out_steps) || preset_id >= MF_FRACTAL_PRESET_COUNT
        || !isFinite3(center) || !(radius > 0.0f) || !isFinite(radius))
        return MF_ERROR_INVALID_ARGUMENT;
    const Preset p = preset(preset_id);
    const uint32_t loop = static_cast<uint32_t>(p.loop.size());
    *out_params = {{center[0], center[1], center[2]}, radius / p.extent, radius, 1.0f, p.iterations, 0, loop,
                   MF_COMBINE_REPLACE, 0.0f, {}};
    *out_count = loop + 1;
    for (uint32_t i = 0; i < std::min(capacity, *out_count); ++i)
        out_steps[i] = i < loop ? p.loop[i] : p.shape;
    return capacity < *out_count ? MF_ERROR_CAPACITY : MF_OK;
}

void mf_default_planet_erosion_params(mf_planet_erosion_params* out_params)
{
    if (!out_params)
        return;
    out_params->resolution = 1024; // about 7.7 m texels on the default planet
    out_params->passes = 4;
    mf_default_erosion_params(&out_params->droplets);
    out_params->droplets.droplets = 6u * 1024u * 1024u;
    mf_default_thermal_params(&out_params->thermal);
    out_params->sea_level = 40.0f; // about 4% sea, in the default planet's lowest hollows
    out_params->outlet_incision = 8.0f;
    out_params->stream_power = 1.0f;
    out_params->river_area = 250000.0f;
    out_params->river_depth = 0.3f;
    out_params->standing_water = 1u;
    mf_default_landscape_params(&out_params->landscape);
    out_params->smoothing = 1u;
    out_params->band_limit = 1u;
}

mf_result mf_erode_planet(mf_context* ctx, const mf_planet_erosion_params* params)
{
    if (!ctx || !params || !manifold::isValid(*params, ctx->planet.radius))
        return MF_ERROR_INVALID_ARGUMENT;
    try {
        manifold::PlanetBake bake = manifold::bakePlanetErosion(ctx->planet, *params);
        ctx->landscape = bake.landscape ? std::make_shared<const mf_drainage>(*bake.landscape) : nullptr;
        ctx->timing = bake.timing;
        ctx->erosion = std::move(bake.offsets);
        ctx->erosionSpline = manifold::splineCoefficients(ctx->erosion, params->resolution);
        ctx->water = std::move(bake.water);
        ctx->waterKinds = std::move(bake.kinds);
        ctx->drainage = std::move(bake.drainage);
        ctx->drainsTo = std::move(bake.drainsTo);
    } catch (const std::bad_alloc&) {
        return MF_ERROR_OUT_OF_MEMORY;
    }
    ctx->planet.erosion = ctx->erosionSpline.data();
    ctx->planet.erosionSize = params->resolution;
    return MF_OK;
}

void mf_clear_planet_erosion(mf_context* ctx)
{
    if (!ctx)
        return;
    ctx->erosion = {};
    ctx->erosionSpline = {};
    ctx->water = {};
    ctx->waterKinds = {};
    ctx->drainage = {};
    ctx->drainsTo = {};
    ctx->landscape.reset();
    ctx->planet.erosion = nullptr;
    ctx->planet.erosionSize = 0u;
}

mf_result mf_set_planet_erosion(mf_context* ctx, uint32_t resolution, const float* offsets)
{
    if (!ctx || !offsets || resolution < 2 || resolution > 4096)
        return MF_ERROR_INVALID_ARGUMENT;
    const size_t count = size_t(6) * resolution * resolution;
    for (size_t i = 0; i < count; ++i)
        if (!isFinite(offsets[i]))
            return MF_ERROR_INVALID_ARGUMENT;
    try {
        ctx->erosion.assign(offsets, offsets + count);
        ctx->erosionSpline = manifold::splineCoefficients(ctx->erosion, resolution);
    } catch (const std::bad_alloc&) {
        return MF_ERROR_OUT_OF_MEMORY;
    }
    ctx->water = {};
    ctx->waterKinds = {};
    ctx->drainage = {};
    ctx->drainsTo = {};
    ctx->landscape.reset();
    ctx->planet.erosion = ctx->erosionSpline.data();
    ctx->planet.erosionSize = resolution;
    return MF_OK;
}

mf_result mf_set_planet_water(mf_context* ctx, uint32_t resolution, const float* water_levels)
{
    if (!ctx || resolution < 2 || resolution != ctx->planet.erosionSize)
        return MF_ERROR_INVALID_ARGUMENT;
    ctx->waterKinds = {};
    ctx->drainage = {};
    ctx->drainsTo = {};
    ctx->landscape.reset();
    if (!water_levels) {
        ctx->water = {};
        return MF_OK;
    }
    const size_t count = size_t(6) * resolution * resolution;
    for (size_t i = 0; i < count; ++i)
        if (!isFinite(water_levels[i]))
            return MF_ERROR_INVALID_ARGUMENT;
    try {
        ctx->water.assign(water_levels, water_levels + count);
    } catch (const std::bad_alloc&) {
        return MF_ERROR_OUT_OF_MEMORY;
    }
    return MF_OK;
}

mf_result mf_get_planet_erosion(const mf_context* ctx, mf_planet_erosion_view* out_view)
{
    if (!ctx || !out_view)
        return MF_ERROR_INVALID_ARGUMENT;
    out_view->resolution = ctx->planet.erosionSize;
    out_view->offsets = ctx->erosion.empty() ? nullptr : ctx->erosion.data();
    out_view->water_levels = ctx->water.empty() ? nullptr : ctx->water.data();
    out_view->water_kinds = ctx->waterKinds.empty() ? nullptr : ctx->waterKinds.data();
    out_view->drainage = ctx->drainage.empty() ? nullptr : ctx->drainage.data();
    out_view->drains_to = ctx->drainsTo.empty() ? nullptr : ctx->drainsTo.data();
    out_view->spline = ctx->erosionSpline.empty() ? nullptr : ctx->erosionSpline.data();
    return MF_OK;
}

mf_result mf_planet_heights(const mf_context* ctx, const float* dirs_xyz, uint32_t count, float* out_heights)
{
    if (!ctx || (count > 0 && (!dirs_xyz || !out_heights)))
        return MF_ERROR_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < count; ++i) {
        const float3 d(dirs_xyz[i * 3], dirs_xyz[i * 3 + 1], dirs_xyz[i * 3 + 2]);
        const float len = std::sqrt(manifold::sde::dot(d, d));
        if (!(len > 0.0f) || !isFinite(len))
            return MF_ERROR_INVALID_ARGUMENT;
    }
    auto heights = [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
            const float3 d(dirs_xyz[i * 3], dirs_xyz[i * 3 + 1], dirs_xyz[i * 3 + 2]);
            out_heights[i] = manifold::sde::sdePlanetHeight(ctx->planet, d * (1.0f / std::sqrt(manifold::sde::dot(d, d))));
        }
    };
    // Big batches across the cores; small ones aren't worth the threads.
    if (count >= 16384u)
        manifold::parallelRanges(count, heights);
    else
        heights(0, count);
    return MF_OK;
}

void mf_default_drainage_params(mf_drainage_params* out_params)
{
    if (out_params)
        *out_params = {50.0f, 0.3f, 1u, 40.0f, 1u};
}

void mf_default_landscape_params(mf_landscape_params* out_params)
{
    if (out_params)
        *out_params = {50.0f, 0.3f, 1u, 1.0e6f, 1.0e4f, 2.0e-6f, 0.005f};
}

mf_result mf_planet_drainage(const mf_context* ctx, const mf_drainage_params* params, mf_drainage** out_drainage)
{
    if (!out_drainage)
        return MF_ERROR_INVALID_ARGUMENT;
    *out_drainage = nullptr;
    if (!ctx || !params || !manifold::isValid(*params, ctx->planet.radius))
        return MF_ERROR_INVALID_ARGUMENT;
    try {
        *out_drainage = new mf_drainage(manifold::planetDrainage(ctx->planet, *params));
    } catch (const std::bad_alloc&) {
        return MF_ERROR_OUT_OF_MEMORY;
    }
    return MF_OK;
}

mf_result mf_drainage_get(const mf_drainage* drainage, mf_drainage_view* out_view)
{
    if (!drainage || !out_view)
        return MF_ERROR_INVALID_ARGUMENT;
    const manifold::DrainageNetwork& n = drainage->net;
    out_view->node_count = uint32_t(n.mesh.dirs.size());
    out_view->spacing = n.mesh.spacing;
    out_view->directions = drainage->directions.data();
    out_view->heights = n.heights.data();
    out_view->water_levels = n.levels.data();
    out_view->drains_to = n.drainsTo.data();
    out_view->drainage = n.drainage.data();
    out_view->areas = n.mesh.area.data();
    out_view->triangle_count = uint32_t(n.mesh.triangles.size() / 3);
    out_view->triangles = n.mesh.triangles.data();
    out_view->initial_heights = n.initial.data();
    return MF_OK;
}

mf_result mf_planet_noise_below(const mf_context* ctx, const float* dirs_xyz, uint32_t count, float finest,
                                float* out_heights)
{
    if (!ctx || (count > 0 && (!dirs_xyz || !out_heights)) || !(finest > 0.0f))
        return MF_ERROR_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < count; ++i) {
        const float3 d(dirs_xyz[i * 3], dirs_xyz[i * 3 + 1], dirs_xyz[i * 3 + 2]);
        const float len = std::sqrt(manifold::sde::dot(d, d));
        if (!(len > 0.0f) || !isFinite(len))
            return MF_ERROR_INVALID_ARGUMENT;
    }
    auto heights = [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
            const float3 d(dirs_xyz[i * 3], dirs_xyz[i * 3 + 1], dirs_xyz[i * 3 + 2]);
            out_heights[i] = manifold::sde::sdePlanetShape(
                ctx->planet, d * (1.0f / std::sqrt(manifold::sde::dot(d, d))), finest);
        }
    };
    if (count >= 16384u)
        manifold::parallelRanges(count, heights);
    else
        heights(0, count);
    return MF_OK;
}

mf_result mf_erode_tile(const mf_planet_erosion_params* params, uint32_t size, float cell_size, float* heights,
                        float* out_water_levels, uint8_t* out_water_kinds, float* out_drainage,
                        mf_planet_erosion_timing* out_timing)
{
    if (!params || !heights || size < 3 || size > 8192 || !(cell_size > 0.0f) || !isFinite(cell_size))
        return MF_ERROR_INVALID_ARGUMENT;
    mf_planet_erosion_params p = *params;
    p.resolution = 2;            // ignored, but checked
    p.landscape.duration = 0.0f; // ignored
    if (!manifold::isValid(p, 1.0f))
        return MF_ERROR_INVALID_ARGUMENT;
    const size_t cells = size_t(size) * size;
    for (size_t i = 0; i < cells; ++i)
        if (!isFinite(heights[i]))
            return MF_ERROR_INVALID_ARGUMENT;
    try {
        std::vector<float> h(heights, heights + cells);
        const manifold::PlanetBake bake = manifold::erodeTile(p, size, cell_size, h);
        std::copy(h.begin(), h.end(), heights);
        if (out_water_levels)
            std::copy(bake.water.begin(), bake.water.end(), out_water_levels);
        if (out_water_kinds)
            std::copy(bake.kinds.begin(), bake.kinds.end(), out_water_kinds);
        if (out_drainage)
            std::copy(bake.drainage.begin(), bake.drainage.end(), out_drainage);
        if (out_timing)
            *out_timing = bake.timing;
    } catch (const std::bad_alloc&) {
        return MF_ERROR_OUT_OF_MEMORY;
    }
    return MF_OK;
}

mf_result mf_get_planet_erosion_timing(const mf_context* ctx, mf_planet_erosion_timing* out_timing)
{
    if (!ctx || !out_timing)
        return MF_ERROR_INVALID_ARGUMENT;
    *out_timing = ctx->timing;
    return MF_OK;
}

mf_result mf_get_planet_landscape(const mf_context* ctx, mf_drainage_view* out_view)
{
    if (!ctx || !out_view)
        return MF_ERROR_INVALID_ARGUMENT;
    if (!ctx->landscape) {
        *out_view = {};
        return MF_OK;
    }
    return mf_drainage_get(ctx->landscape.get(), out_view);
}

void mf_drainage_destroy(mf_drainage* drainage)
{
    delete drainage;
}

} // extern "C"
