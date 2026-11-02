#include "manifold_chunks.h"

#include "manifold_world.h"

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/camera3d.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/viewport.hpp>
#include <godot_cpp/classes/worker_thread_pool.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <algorithm>
#include <chrono>
#include <set>

namespace manifold_godot {

using godot::Vector3;

namespace {

// Godot treats clockwise triangles as front faces; Manifold winds them
// counter-clockwise seen from the air, so every triangle is flipped.
constexpr int kGodotWinding[3] = {0, 2, 1};

} // namespace

ManifoldChunks::ManifoldChunks() = default;

ManifoldChunks::~ManifoldChunks()
{
    collect_finished(true);
    mf_destroy(snapshot_);
}

void ManifoldChunks::_exit_tree()
{
    clear_chunks();
}

ManifoldWorld* ManifoldChunks::find_world() const
{
    return Object::cast_to<ManifoldWorld>(get_node_or_null(world_path_));
}

void ManifoldChunks::_process(double)
{
    if (godot::Engine::get_singleton()->is_editor_hint())
        return;
    ManifoldWorld* world = find_world();
    if (!world)
        return;
    if (!snapshot_ || world->get_world_version() != snapshot_version_) {
        clear_chunks();
        mf_destroy(snapshot_);
        snapshot_ = world->clone_context();
        snapshot_version_ = world->get_world_version();
        if (!snapshot_)
            return;
    }
    collect_finished(false);

    // Chunks are in the world's space; draw them there.
    set_global_transform(world->get_global_transform());
    const godot::Node3D* viewer = Object::cast_to<godot::Node3D>(get_node_or_null(viewer_path_));
    if (!viewer)
        viewer = get_viewport()->get_camera_3d();
    if (!viewer)
        return;
    const Vector3 at = world->to_local(viewer->get_global_position());
    const float position[3] = {at.x, at.y, at.z};

    uint32_t count = 0;
    if (mf_lod_chunks(&lod_, position, nullptr, 0, &count) != MF_OK)
        return;
    wanted_.resize(count);
    if (mf_lod_chunks(&lod_, position, wanted_.data(), count, &count) != MF_OK)
        return;

    // Let go of what the viewer left behind; jobs still building one are
    // dropped when they land.
    std::set<Key> wanted;
    for (const mf_chunk& c : wanted_)
        wanted.insert({c.level, c.x, c.y, c.z});
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (wanted.count(it->first)) {
            ++it;
            continue;
        }
        if (it->second.instance)
            it->second.instance->queue_free();
        it = entries_.erase(it);
    }

    // Start the nearest missing chunks (finest level first), a few per
    // worker thread at a time.
    auto* pool = godot::WorkerThreadPool::get_singleton();
    const size_t limit = size_t(std::max(2, 2 * godot::OS::get_singleton()->get_processor_count()));
    size_t running = 0;
    for (const auto& job : jobs_)
        running += job != nullptr;
    for (const mf_chunk& c : wanted_) {
        if (running >= limit)
            break;
        const Key key{c.level, c.x, c.y, c.z};
        if (entries_.count(key))
            continue;
        entries_[key] = Entry{};
        size_t slot = 0;
        while (slot < jobs_.size() && jobs_[slot])
            ++slot;
        if (slot == jobs_.size())
            jobs_.emplace_back();
        jobs_[slot] = std::make_unique<Job>();
        jobs_[slot]->chunk = c;
        jobs_[slot]->version = snapshot_version_;
        jobs_[slot]->task =
            pool->add_task(callable_mp(this, &ManifoldChunks::run_job).bind(int64_t(slot)), false, "Manifold chunk");
        ++running;
    }

    // Each level's box, from its chunks' extent.
    level_boxes_.assign(lod_.levels, godot::AABB());
    std::vector<bool> seen(lod_.levels, false);
    for (const mf_chunk& c : wanted_) {
        const float size = lod_.cell_size * float(lod_.chunk_cells) * float(1u << c.level);
        const godot::AABB box(Vector3(float(c.x), float(c.y), float(c.z)) * size, Vector3(size, size, size));
        level_boxes_[c.level] = seen[c.level] ? level_boxes_[c.level].merge(box) : box;
        seen[c.level] = true;
    }

    wanted_count_ = int(count);
    drawn_count_ = 0;
    pending_count_ = 0;
    triangle_count_ = 0;
    for (const mf_chunk& c : wanted_) {
        const auto it = entries_.find({c.level, c.x, c.y, c.z});
        if (it == entries_.end() || !it->second.built) {
            ++pending_count_;
            continue;
        }
        drawn_count_ += it->second.instance != nullptr;
        triangle_count_ += it->second.triangles;
    }
}

// Meshes one chunk against the shared snapshot. Touches nothing but its job.
void ManifoldChunks::run_job(int64_t slot)
{
    Job& job = *jobs_[size_t(slot)];
    const auto start = std::chrono::steady_clock::now();
    mf_mesh* mesh = nullptr;
    mf_mesh_data data{};
    job.ok = mf_lod_mesh_chunk(snapshot_, &lod_, &job.chunk, &mesh) == MF_OK && mf_mesh_get(mesh, &data) == MF_OK;
    if (job.ok && data.index_count > 0) {
        job.vertices.resize(data.vertex_count);
        job.normals.resize(data.vertex_count);
        job.indices.resize(data.index_count);
        Vector3* vertices = job.vertices.ptrw();
        Vector3* normals = job.normals.ptrw();
        int32_t* indices = job.indices.ptrw();
        for (uint32_t i = 0; i < data.vertex_count; ++i) {
            const float* p = data.positions + 3 * i;
            const float* n = data.normals + 3 * i;
            vertices[i] = Vector3(p[0], p[1], p[2]);
            normals[i] = Vector3(n[0], n[1], n[2]);
        }
        for (uint32_t t = 0; t + 2 < data.index_count; t += 3)
            for (int c = 0; c < 3; ++c)
                indices[t + c] = static_cast<int32_t>(data.indices[t + kGodotWinding[c]]);
    }
    mf_mesh_destroy(mesh);
    job.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
}

void ManifoldChunks::collect_finished(bool wait)
{
    auto* pool = godot::WorkerThreadPool::get_singleton();
    for (auto& job : jobs_) {
        if (!job)
            continue;
        if (!wait && !pool->is_task_completed(job->task))
            continue;
        pool->wait_for_task_completion(job->task); // also releases the task
        build_ms_ += job->ms;
        install(*job);
        job.reset();
    }
}

// Main thread only.
void ManifoldChunks::install(const Job& job)
{
    const auto it = entries_.find({job.chunk.level, job.chunk.x, job.chunk.y, job.chunk.z});
    if (it == entries_.end() || job.version != snapshot_version_)
        return; // left behind, or built against an old world
    Entry& entry = it->second;
    entry.built = true;
    if (!job.ok) {
        godot::UtilityFunctions::push_error("ManifoldChunks: mf_lod_mesh_chunk failed");
        return;
    }
    if (job.indices.is_empty())
        return;
    godot::Array arrays;
    arrays.resize(godot::Mesh::ARRAY_MAX);
    arrays[godot::Mesh::ARRAY_VERTEX] = job.vertices;
    arrays[godot::Mesh::ARRAY_NORMAL] = job.normals;
    arrays[godot::Mesh::ARRAY_INDEX] = job.indices;
    godot::Ref<godot::ArrayMesh> mesh;
    mesh.instantiate();
    mesh->add_surface_from_arrays(godot::Mesh::PRIMITIVE_TRIANGLES, arrays);
    auto* instance = memnew(godot::MeshInstance3D);
    instance->set_mesh(mesh);
    instance->set_material_override(material_);
    instance->set_cast_shadows_setting(godot::GeometryInstance3D::ShadowCastingSetting(cast_shadow_));
    instance->set_layer_mask(uint32_t(layers_));
    add_child(instance, false, INTERNAL_MODE_FRONT);
    entry.instance = instance;
    entry.triangles = job.indices.size() / 3;
}

void ManifoldChunks::clear_chunks()
{
    collect_finished(true);
    for (auto& [key, entry] : entries_)
        if (entry.instance)
            entry.instance->queue_free();
    entries_.clear();
}

void ManifoldChunks::set_cell_size(float size)
{
    clear_chunks();
    lod_.cell_size = std::max(size, 0.01f);
}

void ManifoldChunks::set_chunk_cells(int cells)
{
    clear_chunks();
    lod_.chunk_cells = uint32_t(std::clamp(cells, 2, 64));
}

void ManifoldChunks::set_levels(int levels)
{
    clear_chunks();
    lod_.levels = uint32_t(std::clamp(levels, 1, int(MF_MAX_LOD_LEVELS)));
}

void ManifoldChunks::set_radius(int radius)
{
    clear_chunks();
    lod_.radius = uint32_t(std::clamp(radius + radius % 2, 2, 16));
}

void ManifoldChunks::set_shell_cells(float cells)
{
    clear_chunks();
    lod_.shell_cells = std::max(cells, 0.0f);
}

void ManifoldChunks::set_layers(int layers)
{
    layers_ = layers;
    for (auto& [key, entry] : entries_)
        if (entry.instance)
            entry.instance->set_layer_mask(uint32_t(layers_));
}

godot::AABB ManifoldChunks::get_level_box(int level) const
{
    return level >= 0 && size_t(level) < level_boxes_.size() ? level_boxes_[size_t(level)] : godot::AABB();
}

void ManifoldChunks::set_material(const godot::Ref<godot::Material>& material)
{
    material_ = material;
    for (auto& [key, entry] : entries_)
        if (entry.instance)
            entry.instance->set_material_override(material_);
}

void ManifoldChunks::set_cast_shadow(int setting)
{
    cast_shadow_ = std::clamp(setting, 0, int(godot::GeometryInstance3D::SHADOW_CASTING_SETTING_SHADOWS_ONLY));
    for (auto& [key, entry] : entries_)
        if (entry.instance)
            entry.instance->set_cast_shadows_setting(godot::GeometryInstance3D::ShadowCastingSetting(cast_shadow_));
}

void ManifoldChunks::_bind_methods()
{
    using godot::ClassDB;
    using godot::D_METHOD;
    using godot::PropertyInfo;
    using godot::Variant;
    ClassDB::bind_method(D_METHOD("set_world_path", "path"), &ManifoldChunks::set_world_path);
    ClassDB::bind_method(D_METHOD("get_world_path"), &ManifoldChunks::get_world_path);
    ClassDB::bind_method(D_METHOD("set_viewer_path", "path"), &ManifoldChunks::set_viewer_path);
    ClassDB::bind_method(D_METHOD("get_viewer_path"), &ManifoldChunks::get_viewer_path);
    ClassDB::bind_method(D_METHOD("set_cell_size", "size"), &ManifoldChunks::set_cell_size);
    ClassDB::bind_method(D_METHOD("get_cell_size"), &ManifoldChunks::get_cell_size);
    ClassDB::bind_method(D_METHOD("set_chunk_cells", "cells"), &ManifoldChunks::set_chunk_cells);
    ClassDB::bind_method(D_METHOD("get_chunk_cells"), &ManifoldChunks::get_chunk_cells);
    ClassDB::bind_method(D_METHOD("set_levels", "levels"), &ManifoldChunks::set_levels);
    ClassDB::bind_method(D_METHOD("get_levels"), &ManifoldChunks::get_levels);
    ClassDB::bind_method(D_METHOD("set_radius", "radius"), &ManifoldChunks::set_radius);
    ClassDB::bind_method(D_METHOD("get_radius"), &ManifoldChunks::get_radius);
    ClassDB::bind_method(D_METHOD("set_shell_cells", "cells"), &ManifoldChunks::set_shell_cells);
    ClassDB::bind_method(D_METHOD("get_shell_cells"), &ManifoldChunks::get_shell_cells);
    ClassDB::bind_method(D_METHOD("set_layers", "layers"), &ManifoldChunks::set_layers);
    ClassDB::bind_method(D_METHOD("get_layers"), &ManifoldChunks::get_layers);
    ClassDB::bind_method(D_METHOD("get_level_box", "level"), &ManifoldChunks::get_level_box);
    ClassDB::bind_method(D_METHOD("set_material", "material"), &ManifoldChunks::set_material);
    ClassDB::bind_method(D_METHOD("get_material"), &ManifoldChunks::get_material);
    ClassDB::bind_method(D_METHOD("set_cast_shadow", "setting"), &ManifoldChunks::set_cast_shadow);
    ClassDB::bind_method(D_METHOD("get_cast_shadow"), &ManifoldChunks::get_cast_shadow);
    ClassDB::bind_method(D_METHOD("get_wanted_count"), &ManifoldChunks::get_wanted_count);
    ClassDB::bind_method(D_METHOD("get_drawn_count"), &ManifoldChunks::get_drawn_count);
    ClassDB::bind_method(D_METHOD("get_pending_count"), &ManifoldChunks::get_pending_count);
    ClassDB::bind_method(D_METHOD("get_triangle_count"), &ManifoldChunks::get_triangle_count);
    ClassDB::bind_method(D_METHOD("get_build_ms"), &ManifoldChunks::get_build_ms);

    ADD_PROPERTY(PropertyInfo(Variant::NODE_PATH, "world_path", godot::PROPERTY_HINT_NODE_PATH_VALID_TYPES,
                              "ManifoldWorld"),
                 "set_world_path", "get_world_path");
    ADD_PROPERTY(PropertyInfo(Variant::NODE_PATH, "viewer_path", godot::PROPERTY_HINT_NODE_PATH_VALID_TYPES, "Node3D"),
                 "set_viewer_path", "get_viewer_path");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "cell_size", godot::PROPERTY_HINT_RANGE, "0.05,16,0.05,suffix:m"),
                 "set_cell_size", "get_cell_size");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "chunk_cells", godot::PROPERTY_HINT_RANGE, "2,64,1"), "set_chunk_cells",
                 "get_chunk_cells");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "levels", godot::PROPERTY_HINT_RANGE, "1,16,1"), "set_levels",
                 "get_levels");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "radius", godot::PROPERTY_HINT_RANGE, "2,16,2"), "set_radius",
                 "get_radius");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "shell_cells", godot::PROPERTY_HINT_RANGE, "0,4,0.25"),
                 "set_shell_cells", "get_shell_cells");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "layers", godot::PROPERTY_HINT_LAYERS_3D_RENDER), "set_layers",
                 "get_layers");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "material", godot::PROPERTY_HINT_RESOURCE_TYPE, "Material"),
                 "set_material", "get_material");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "cast_shadow", godot::PROPERTY_HINT_ENUM,
                              "Off,On,Double-Sided,Shadows Only"),
                 "set_cast_shadow", "get_cast_shadow");
}

} // namespace manifold_godot
