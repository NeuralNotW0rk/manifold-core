#include "manifold_scatter.h"

#include "manifold_world.h"

#include <manifold.h>

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/multi_mesh.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

namespace manifold_godot {

using godot::Vector3;

namespace {

// Chunks are this many cells across, and the view range is held to this many
// chunks, which bounds the chunks looked at each frame.
constexpr int kChunkCells = 8;
constexpr float kMaxRangeChunks = 8.0f;
// The shell candidates are drawn in reaches this fraction of a cell either
// side of the surface. Thinner wastes more candidates; thicker loses more
// where a cell mf_surface_cells dropped as empty lies within it.
constexpr float kShellCells = 0.125f;
constexpr uint32_t kMaxCandidatesPerCell = 4096;

// Corners of a tetrahedron, for a gradient from four evaluations.
const Vector3 kTetra[4] = {Vector3(1, -1, -1), Vector3(-1, -1, 1), Vector3(-1, 1, -1), Vector3(1, 1, 1)};

uint32_t hash(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

uint32_t hash_cell(uint32_t seed, int x, int y, int z)
{
    return hash(hash(hash(seed + static_cast<uint32_t>(x)) + static_cast<uint32_t>(y)) + static_cast<uint32_t>(z));
}

// Uniform floats in [0, 1), each candidate drawing from its own stream so that
// tightening a filter removes instances without moving the rest.
struct Random {
    uint32_t state;
    float next()
    {
        state = hash(state + 0x9e3779b9U);
        return static_cast<float>(state >> 8) * (1.0f / 16777216.0f);
    }
};

// Smooth value noise in [0, 1), for clusters.
float value_noise(const Vector3& p, uint32_t seed)
{
    const float fx = std::floor(p.x), fy = std::floor(p.y), fz = std::floor(p.z);
    const int x = static_cast<int>(fx), y = static_cast<int>(fy), z = static_cast<int>(fz);
    auto smooth = [](float t) { return t * t * (3.0f - 2.0f * t); };
    const float tx = smooth(p.x - fx), ty = smooth(p.y - fy), tz = smooth(p.z - fz);
    auto at = [&](int dx, int dy, int dz) {
        return static_cast<float>(hash_cell(seed, x + dx, y + dy, z + dz) >> 8) * (1.0f / 16777216.0f);
    };
    auto lerp = [](float a, float b, float t) { return a + (b - a) * t; };
    const float x00 = lerp(at(0, 0, 0), at(1, 0, 0), tx), x10 = lerp(at(0, 1, 0), at(1, 1, 0), tx);
    const float x01 = lerp(at(0, 0, 1), at(1, 0, 1), tx), x11 = lerp(at(0, 1, 1), at(1, 1, 1), tx);
    return lerp(lerp(x00, x10, ty), lerp(x01, x11, ty), tz);
}

// Distances at `points`, ignoring features smaller than `detail`.
void evaluate(const mf_context* context, const std::vector<Vector3>& points, float detail, std::vector<float>& out)
{
    out.resize(points.size());
    if (points.empty())
        return;
    static_assert(sizeof(Vector3) == 3 * sizeof(float), "Vector3 must pack as xyz floats");
    mf_sde_eval_batch_detail(context, &points[0].x, static_cast<uint32_t>(points.size()), detail, out.data());
}

// Each point's distance to the surface and the surface's normal there, from
// four evaluations `eps` around it. The distance is divided by the gradient's
// length, which undoes the shrinking a conservative estimate applies.
void distance_and_normal(const mf_context* context, const std::vector<Vector3>& points, float detail, float eps,
                         std::vector<float>& distances, std::vector<Vector3>& normals)
{
    std::vector<Vector3> taps;
    taps.reserve(points.size() * 4);
    for (const Vector3& p : points)
        for (const Vector3& k : kTetra)
            taps.push_back(p + k * eps);
    std::vector<float> values;
    evaluate(context, taps, detail, values);
    distances.resize(points.size());
    normals.resize(points.size());
    for (size_t i = 0; i < points.size(); ++i) {
        Vector3 gradient;
        float sum = 0.0f;
        for (int j = 0; j < 4; ++j) {
            gradient += kTetra[j] * values[i * 4 + j];
            sum += values[i * 4 + j];
        }
        gradient /= 4.0f * eps;
        const float length = gradient.length();
        distances[i] = length > 1e-6f ? 0.25f * sum / length : INFINITY;
        normals[i] = length > 1e-6f ? gradient / length : Vector3();
    }
}

} // namespace

// ManifoldScatterLayer

void ManifoldScatterLayer::set_mesh(const godot::Ref<godot::Mesh>& mesh)
{
    mesh_ = mesh;
    emit_changed();
}

void ManifoldScatterLayer::set_seed(int seed)
{
    seed_ = seed;
    emit_changed();
}

void ManifoldScatterLayer::set_density(float density)
{
    density_ = std::fmax(density, 0.0f);
    emit_changed();
}

void ManifoldScatterLayer::set_cell_size(float size)
{
    cell_size_ = std::fmax(size, 0.25f);
    emit_changed();
}

void ManifoldScatterLayer::set_view_range(float range)
{
    view_range_ = std::fmax(range, 0.0f);
    emit_changed();
}

void ManifoldScatterLayer::set_slope_min(float degrees)
{
    slope_min_ = std::clamp(degrees, 0.0f, 180.0f);
    emit_changed();
}

void ManifoldScatterLayer::set_slope_max(float degrees)
{
    slope_max_ = std::clamp(degrees, 0.0f, 180.0f);
    emit_changed();
}

void ManifoldScatterLayer::set_align(float align)
{
    align_ = std::clamp(align, 0.0f, 1.0f);
    emit_changed();
}

void ManifoldScatterLayer::set_scale_min(float scale)
{
    scale_min_ = std::fmax(scale, 0.0f);
    emit_changed();
}

void ManifoldScatterLayer::set_scale_max(float scale)
{
    scale_max_ = std::fmax(scale, 0.0f);
    emit_changed();
}

void ManifoldScatterLayer::set_sink(float sink)
{
    sink_ = sink;
    emit_changed();
}

void ManifoldScatterLayer::set_clearance(float clearance)
{
    clearance_ = std::fmax(clearance, 0.0f);
    emit_changed();
}

void ManifoldScatterLayer::set_cluster_size(float size)
{
    cluster_size_ = std::fmax(size, 0.0f);
    emit_changed();
}

void ManifoldScatterLayer::set_cluster_cover(float cover)
{
    cluster_cover_ = std::clamp(cover, 0.0f, 1.0f);
    emit_changed();
}

void ManifoldScatterLayer::_bind_methods()
{
    using godot::ClassDB;
    using godot::D_METHOD;
    using godot::PropertyInfo;
    using godot::Variant;

    ClassDB::bind_method(D_METHOD("set_mesh", "mesh"), &ManifoldScatterLayer::set_mesh);
    ClassDB::bind_method(D_METHOD("get_mesh"), &ManifoldScatterLayer::get_mesh);
    ClassDB::bind_method(D_METHOD("set_seed", "seed"), &ManifoldScatterLayer::set_seed);
    ClassDB::bind_method(D_METHOD("get_seed"), &ManifoldScatterLayer::get_seed);
    ClassDB::bind_method(D_METHOD("set_density", "density"), &ManifoldScatterLayer::set_density);
    ClassDB::bind_method(D_METHOD("get_density"), &ManifoldScatterLayer::get_density);
    ClassDB::bind_method(D_METHOD("set_cell_size", "size"), &ManifoldScatterLayer::set_cell_size);
    ClassDB::bind_method(D_METHOD("get_cell_size"), &ManifoldScatterLayer::get_cell_size);
    ClassDB::bind_method(D_METHOD("set_view_range", "range"), &ManifoldScatterLayer::set_view_range);
    ClassDB::bind_method(D_METHOD("get_view_range"), &ManifoldScatterLayer::get_view_range);
    ClassDB::bind_method(D_METHOD("set_slope_min", "degrees"), &ManifoldScatterLayer::set_slope_min);
    ClassDB::bind_method(D_METHOD("get_slope_min"), &ManifoldScatterLayer::get_slope_min);
    ClassDB::bind_method(D_METHOD("set_slope_max", "degrees"), &ManifoldScatterLayer::set_slope_max);
    ClassDB::bind_method(D_METHOD("get_slope_max"), &ManifoldScatterLayer::get_slope_max);
    ClassDB::bind_method(D_METHOD("set_align", "align"), &ManifoldScatterLayer::set_align);
    ClassDB::bind_method(D_METHOD("get_align"), &ManifoldScatterLayer::get_align);
    ClassDB::bind_method(D_METHOD("set_scale_min", "scale"), &ManifoldScatterLayer::set_scale_min);
    ClassDB::bind_method(D_METHOD("get_scale_min"), &ManifoldScatterLayer::get_scale_min);
    ClassDB::bind_method(D_METHOD("set_scale_max", "scale"), &ManifoldScatterLayer::set_scale_max);
    ClassDB::bind_method(D_METHOD("get_scale_max"), &ManifoldScatterLayer::get_scale_max);
    ClassDB::bind_method(D_METHOD("set_sink", "sink"), &ManifoldScatterLayer::set_sink);
    ClassDB::bind_method(D_METHOD("get_sink"), &ManifoldScatterLayer::get_sink);
    ClassDB::bind_method(D_METHOD("set_clearance", "clearance"), &ManifoldScatterLayer::set_clearance);
    ClassDB::bind_method(D_METHOD("get_clearance"), &ManifoldScatterLayer::get_clearance);
    ClassDB::bind_method(D_METHOD("set_cluster_size", "size"), &ManifoldScatterLayer::set_cluster_size);
    ClassDB::bind_method(D_METHOD("get_cluster_size"), &ManifoldScatterLayer::get_cluster_size);
    ClassDB::bind_method(D_METHOD("set_cluster_cover", "cover"), &ManifoldScatterLayer::set_cluster_cover);
    ClassDB::bind_method(D_METHOD("get_cluster_cover"), &ManifoldScatterLayer::get_cluster_cover);

    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "mesh", godot::PROPERTY_HINT_RESOURCE_TYPE, "Mesh"), "set_mesh",
                 "get_mesh");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "seed"), "set_seed", "get_seed");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "density", godot::PROPERTY_HINT_RANGE,
                              "0,4,0.001,or_greater,suffix:/m²"),
                 "set_density", "get_density");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "cell_size", godot::PROPERTY_HINT_RANGE, "0.25,64,0.25,suffix:m"),
                 "set_cell_size", "get_cell_size");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "view_range", godot::PROPERTY_HINT_RANGE,
                              "0,1024,1,or_greater,suffix:m"),
                 "set_view_range", "get_view_range");
    ADD_GROUP("Placement", "");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "slope_min", godot::PROPERTY_HINT_RANGE, "0,180,0.5,degrees"),
                 "set_slope_min", "get_slope_min");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "slope_max", godot::PROPERTY_HINT_RANGE, "0,180,0.5,degrees"),
                 "set_slope_max", "get_slope_max");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "clearance", godot::PROPERTY_HINT_RANGE, "0,32,0.1,suffix:m"),
                 "set_clearance", "get_clearance");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "cluster_size", godot::PROPERTY_HINT_RANGE,
                              "0,256,0.5,or_greater,suffix:m"),
                 "set_cluster_size", "get_cluster_size");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "cluster_cover", godot::PROPERTY_HINT_RANGE, "0,1,0.01"),
                 "set_cluster_cover", "get_cluster_cover");
    ADD_GROUP("Instance", "");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "align", godot::PROPERTY_HINT_RANGE, "0,1,0.01"), "set_align",
                 "get_align");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "scale_min", godot::PROPERTY_HINT_RANGE, "0,8,0.01,or_greater"),
                 "set_scale_min", "get_scale_min");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "scale_max", godot::PROPERTY_HINT_RANGE, "0,8,0.01,or_greater"),
                 "set_scale_max", "get_scale_max");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "sink", godot::PROPERTY_HINT_RANGE, "-4,4,0.01,suffix:m"),
                 "set_sink", "get_sink");
}

// ManifoldScatter

void ManifoldScatter::set_layers(const godot::TypedArray<ManifoldScatterLayer>& layers)
{
    const godot::Callable callback = callable_mp(this, &ManifoldScatter::on_layers_changed);
    for (int i = 0; i < layers_.size(); ++i) {
        godot::Ref<ManifoldScatterLayer> layer = layers_[i];
        if (layer.is_valid() && layer->is_connected("changed", callback))
            layer->disconnect("changed", callback);
    }
    layers_ = layers;
    for (int i = 0; i < layers_.size(); ++i) {
        godot::Ref<ManifoldScatterLayer> layer = layers_[i];
        if (layer.is_valid() && !layer->is_connected("changed", callback))
            layer->connect("changed", callback);
    }
    rebuild();
}

void ManifoldScatter::set_detail(float metres)
{
    detail_ = std::fmax(metres, 0.0f);
    rebuild();
}

void ManifoldScatter::rebuild()
{
    for (auto& [key, chunk] : chunks_)
        if (chunk.node)
            chunk.node->queue_free();
    chunks_.clear();
    instance_count_ = 0;
}

ManifoldWorld* ManifoldScatter::find_world()
{
    auto* world = Object::cast_to<ManifoldWorld>(get_node_or_null(world_path_));
    const uint64_t id = world ? world->get_instance_id() : 0;
    const uint64_t version = world ? world->get_world_version() : 0;
    if (id != world_id_ || version != world_version_) {
        world_id_ = id;
        world_version_ = version;
        rebuild();
    }
    return world;
}

void ManifoldScatter::_process(double)
{
    if (godot::Engine::get_singleton()->is_editor_hint())
        return;
    ManifoldWorld* world = find_world();
    if (!world || !world->context())
        return;
    auto* viewer = Object::cast_to<godot::Node3D>(world->get_node_or_null(world->get_viewer_path()));
    if (!viewer)
        return;
    const Vector3 eye = world->to_local(viewer->get_global_position());

    // Free what went out of range (or lost its layer), and list what came in.
    auto distance_to_chunk = [&](const ChunkKey& key, float size) {
        const Vector3 lo(std::get<1>(key) * size, std::get<2>(key) * size, std::get<3>(key) * size);
        const Vector3 hi = lo + Vector3(size, size, size);
        return (lo - eye).max(Vector3()).max(eye - hi).length();
    };
    std::vector<godot::Ref<ManifoldScatterLayer>> layers(layers_.size());
    for (int i = 0; i < layers_.size(); ++i) {
        layers[i] = layers_[i];
        if (layers[i].is_valid() && layers[i]->get_mesh().is_null())
            layers[i].unref();
    }
    for (auto it = chunks_.begin(); it != chunks_.end();) {
        const int index = std::get<0>(it->first);
        bool keep = index < static_cast<int>(layers.size()) && layers[index].is_valid();
        if (keep) {
            const float size = layers[index]->get_cell_size() * kChunkCells;
            const float range = std::fmin(layers[index]->get_view_range(), size * kMaxRangeChunks);
            keep = distance_to_chunk(it->first, size) <= range + 0.5f * size;
        }
        if (keep) {
            ++it;
            continue;
        }
        if (it->second.node)
            it->second.node->queue_free();
        instance_count_ -= it->second.instances;
        it = chunks_.erase(it);
    }
    std::vector<std::pair<float, ChunkKey>> wanted;
    for (int i = 0; i < static_cast<int>(layers.size()); ++i) {
        if (layers[i].is_null())
            continue;
        const float size = layers[i]->get_cell_size() * kChunkCells;
        const float range = std::fmin(layers[i]->get_view_range(), size * kMaxRangeChunks);
        const Vector3 lo = ((eye - Vector3(range, range, range)) / size).floor();
        const Vector3 hi = ((eye + Vector3(range, range, range)) / size).floor();
        for (int z = static_cast<int>(lo.z); z <= static_cast<int>(hi.z); ++z)
            for (int y = static_cast<int>(lo.y); y <= static_cast<int>(hi.y); ++y)
                for (int x = static_cast<int>(lo.x); x <= static_cast<int>(hi.x); ++x) {
                    const ChunkKey key(i, x, y, z);
                    const float distance = distance_to_chunk(key, size);
                    if (distance <= range && !chunks_.count(key))
                        wanted.emplace_back(distance, key);
                }
    }

    // Build nearest first until the budget is spent.
    std::sort(wanted.begin(), wanted.end());
    const auto start = std::chrono::steady_clock::now();
    size_t built = 0;
    while (built < wanted.size()) {
        const ChunkKey& key = wanted[built].second;
        build_chunk(*world, **layers[std::get<0>(key)], key);
        ++built;
        last_build_ms_ = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (last_build_ms_ >= budget_ms_)
            break;
    }
    pending_ = static_cast<int>(wanted.size() - built);
}

void ManifoldScatter::build_chunk(const ManifoldWorld& world, const ManifoldScatterLayer& layer, const ChunkKey& key)
{
    const mf_context* context = world.context();
    const float cell = layer.get_cell_size();
    const float size = cell * kChunkCells;
    const Vector3 origin(std::get<1>(key) * size, std::get<2>(key) * size, std::get<3>(key) * size);
    Chunk& chunk = chunks_[key];

    // The cells that may hold ground: all of them at cell size, as detail 0
    // splits down to min_half_size everywhere.
    mf_surface_cell_params params{};
    const Vector3 center = origin + Vector3(size, size, size) * 0.5f;
    params.center[0] = params.viewer[0] = center.x;
    params.center[1] = params.viewer[1] = center.y;
    params.center[2] = params.viewer[2] = center.z;
    params.half_size = 0.5f * size;
    params.detail = 0.0f;
    params.min_half_size = 0.5f * cell;
    std::vector<mf_surface_cell> cells(kChunkCells * kChunkCells * kChunkCells);
    uint32_t cell_count = 0;
    if (mf_surface_cells(context, &params, cells.data(), static_cast<uint32_t>(cells.size()), &cell_count) != MF_OK)
        return;

    // Candidates, uniform in a shell kShellCells cells either side of the
    // surface: drawn through each cell, kept where the estimate says they lie
    // within the shell, so each square metre of ground collects the same
    // number. Each candidate keeps its own random stream for later.
    const float shell = kShellCells * cell;
    const uint32_t layer_seed = hash(static_cast<uint32_t>(layer.get_seed()));
    const float per_cell = layer.get_density() * cell * cell * cell / (2.0f * shell);
    std::vector<Vector3> points;
    std::vector<Random> streams;
    for (uint32_t c = 0; c < cell_count; ++c) {
        const Vector3 cell_center(cells[c].center[0], cells[c].center[1], cells[c].center[2]);
        const Vector3 lo = (cell_center / cell).floor() * cell; // the grid cell, exactly
        const uint32_t cell_seed = hash_cell(layer_seed, static_cast<int>(std::floor(cell_center.x / cell)),
                                             static_cast<int>(std::floor(cell_center.y / cell)),
                                             static_cast<int>(std::floor(cell_center.z / cell)));
        Random count_random{cell_seed};
        const uint32_t count = std::min(static_cast<uint32_t>(per_cell + count_random.next()), kMaxCandidatesPerCell);
        for (uint32_t i = 0; i < count; ++i) {
            Random random{hash(cell_seed + i + 1)};
            const float x = random.next(), y = random.next(), z = random.next();
            points.push_back(lo + Vector3(x, y, z) * cell);
            streams.push_back(random);
        }
    }

    // Narrow down cheaply first: an estimate never exceeds the true distance,
    // so one evaluation rules out whatever it puts beyond the shell.
    const float detail = detail_;
    const float eps = std::fmax(detail, 0.02f);
    auto keep_if = [&](auto&& test) {
        size_t kept = 0;
        for (size_t i = 0; i < points.size(); ++i)
            if (test(i)) {
                points[kept] = points[i];
                streams[kept] = streams[i];
                ++kept;
            }
        points.resize(kept);
        streams.resize(kept);
    };
    std::vector<float> distances;
    evaluate(context, points, detail, distances);
    keep_if([&](size_t i) { return std::fabs(distances[i]) < shell; });

    // Then with the gradient: within the shell, snapped onto the surface,
    // and snapped again from there to check it settled.
    std::vector<Vector3> normals;
    distance_and_normal(context, points, detail, eps, distances, normals);
    const std::vector<float> shell_distances = distances;
    for (size_t i = 0; i < points.size(); ++i)
        if (std::isfinite(distances[i]))
            points[i] -= normals[i] * distances[i];
    distance_and_normal(context, points, detail, eps, distances, normals);
    {
        size_t kept = 0;
        for (size_t i = 0; i < points.size(); ++i) {
            if (!(std::fabs(shell_distances[i]) < shell) || !(std::fabs(distances[i]) < 0.25f * shell))
                continue;
            points[kept] = points[i] - normals[i] * distances[i];
            normals[kept] = normals[i];
            streams[kept] = streams[i];
            ++kept;
        }
        points.resize(kept);
        normals.resize(kept);
        streams.resize(kept);
    }

    // A surface has air on one side and rock on the other. Where the
    // estimate only comes close to zero (inside some fractals' rock), both
    // sides are rock, and nothing should grow there.
    {
        const float step = 2.0f * eps;
        std::vector<Vector3> sides(points.size() * 2);
        for (size_t i = 0; i < points.size(); ++i) {
            sides[i * 2] = points[i] + normals[i] * step;
            sides[i * 2 + 1] = points[i] - normals[i] * step;
        }
        std::vector<float> values;
        evaluate(context, sides, detail, values);
        size_t kept = 0;
        for (size_t i = 0; i < points.size(); ++i) {
            if (!(values[i * 2] > 0.0f && values[i * 2 + 1] < 0.0f))
                continue;
            points[kept] = points[i];
            normals[kept] = normals[i];
            streams[kept] = streams[i];
            ++kept;
        }
        points.resize(kept);
        normals.resize(kept);
        streams.resize(kept);
    }

    // The layer's rules.
    mf_planet_params planet{};
    mf_get_planet_params(context, &planet);
    const Vector3 planet_center(planet.center[0], planet.center[1], planet.center[2]);
    std::vector<Vector3> ups(points.size());
    for (size_t i = 0; i < points.size(); ++i)
        ups[i] = (points[i] - planet_center).normalized();
    const float cos_min = std::cos(godot::Math::deg_to_rad(layer.get_slope_min()));
    const float cos_max = std::cos(godot::Math::deg_to_rad(layer.get_slope_max()));
    const float cluster = layer.get_cluster_size();
    const uint32_t cluster_seed = hash(layer_seed ^ 0x5bd1e995U);
    std::vector<char> pass(points.size());
    for (size_t i = 0; i < points.size(); ++i) {
        const float c = normals[i].dot(ups[i]);
        pass[i] = c <= cos_min && c >= cos_max
                  && (cluster <= 0.0f || value_noise(points[i] / cluster, cluster_seed) < layer.get_cluster_cover());
    }
    // Clearance by ray, not by the distance at a point above: fractal
    // estimates can be many times short of the true distance in open air.
    if (layer.get_clearance() > 0.0f) {
        for (size_t i = 0; i < points.size(); ++i) {
            if (!pass[i])
                continue;
            const Vector3 from = points[i] + normals[i] * (2.0f * eps);
            const float ray_origin[3] = {from.x, from.y, from.z};
            const float up[3] = {ups[i].x, ups[i].y, ups[i].z};
            float t = 0.0f;
            pass[i] = !mf_raycast(context, ray_origin, up, layer.get_clearance(), &t);
        }
    }

    // Stand each one up, turned and sized from its own stream.
    std::vector<godot::Transform3D> transforms;
    for (size_t i = 0; i < points.size(); ++i) {
        if (!pass[i])
            continue;
        Random& random = streams[i];
        const float yaw = random.next() * 6.2831853f;
        const float scale = layer.get_scale_min() + (layer.get_scale_max() - layer.get_scale_min()) * random.next();
        Vector3 axis = ups[i].lerp(normals[i], layer.get_align());
        axis = axis.length_squared() > 1e-8f ? axis.normalized() : ups[i];
        const Vector3 side = axis.cross(std::fabs(axis.y) < 0.99f ? Vector3(0, 1, 0) : Vector3(1, 0, 0)).normalized();
        const Vector3 x = side * std::cos(yaw) + axis.cross(side) * std::sin(yaw);
        const godot::Basis basis(x * scale, axis * scale, x.cross(axis) * scale);
        transforms.emplace_back(basis, points[i] - axis * (layer.get_sink() * scale) - origin);
    }
    if (transforms.empty())
        return;

    godot::Ref<godot::MultiMesh> multimesh;
    multimesh.instantiate();
    multimesh->set_transform_format(godot::MultiMesh::TRANSFORM_3D);
    multimesh->set_mesh(layer.get_mesh());
    multimesh->set_instance_count(static_cast<int>(transforms.size()));
    for (int i = 0; i < static_cast<int>(transforms.size()); ++i)
        multimesh->set_instance_transform(i, transforms[i]);
    chunk.node = memnew(godot::MultiMeshInstance3D);
    chunk.node->set_multimesh(multimesh);
    add_child(chunk.node);
    chunk.node->set_global_transform(world.get_global_transform() * godot::Transform3D(godot::Basis(), origin));
    chunk.instances = static_cast<int>(transforms.size());
    chunk.transforms = std::move(transforms);
    instance_count_ += chunk.instances;
}

godot::TypedArray<godot::Transform3D> ManifoldScatter::get_instance_transforms(int layer) const
{
    godot::TypedArray<godot::Transform3D> out;
    for (const auto& [key, chunk] : chunks_) {
        if (std::get<0>(key) != layer || !chunk.node)
            continue;
        const godot::Transform3D base = chunk.node->get_global_transform();
        for (const godot::Transform3D& t : chunk.transforms)
            out.push_back(base * t);
    }
    return out;
}

void ManifoldScatter::_bind_methods()
{
    using godot::ClassDB;
    using godot::D_METHOD;
    using godot::PropertyInfo;
    using godot::Variant;

    ClassDB::bind_method(D_METHOD("set_world_path", "path"), &ManifoldScatter::set_world_path);
    ClassDB::bind_method(D_METHOD("get_world_path"), &ManifoldScatter::get_world_path);
    ClassDB::bind_method(D_METHOD("set_layers", "layers"), &ManifoldScatter::set_layers);
    ClassDB::bind_method(D_METHOD("get_layers"), &ManifoldScatter::get_layers);
    ClassDB::bind_method(D_METHOD("set_budget_ms", "ms"), &ManifoldScatter::set_budget_ms);
    ClassDB::bind_method(D_METHOD("get_budget_ms"), &ManifoldScatter::get_budget_ms);
    ClassDB::bind_method(D_METHOD("set_detail", "metres"), &ManifoldScatter::set_detail);
    ClassDB::bind_method(D_METHOD("get_detail"), &ManifoldScatter::get_detail);
    ClassDB::bind_method(D_METHOD("rebuild"), &ManifoldScatter::rebuild);
    ClassDB::bind_method(D_METHOD("get_chunk_count"), &ManifoldScatter::get_chunk_count);
    ClassDB::bind_method(D_METHOD("get_instance_count"), &ManifoldScatter::get_instance_count);
    ClassDB::bind_method(D_METHOD("get_pending_count"), &ManifoldScatter::get_pending_count);
    ClassDB::bind_method(D_METHOD("get_last_build_ms"), &ManifoldScatter::get_last_build_ms);
    ClassDB::bind_method(D_METHOD("get_instance_transforms", "layer"), &ManifoldScatter::get_instance_transforms);

    ADD_PROPERTY(PropertyInfo(Variant::NODE_PATH, "world_path", godot::PROPERTY_HINT_NODE_PATH_VALID_TYPES,
                              "ManifoldWorld"),
                 "set_world_path", "get_world_path");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "layers", godot::PROPERTY_HINT_ARRAY_TYPE, "ManifoldScatterLayer"),
                 "set_layers", "get_layers");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "budget_ms", godot::PROPERTY_HINT_RANGE, "0,16,0.1,suffix:ms"),
                 "set_budget_ms", "get_budget_ms");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "detail", godot::PROPERTY_HINT_RANGE, "0,2,0.01,suffix:m"),
                 "set_detail", "get_detail");
}

} // namespace manifold_godot
