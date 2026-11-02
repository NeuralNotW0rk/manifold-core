#pragma once

#include <manifold.h>

#include <godot_cpp/classes/material.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/node3d.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <tuple>
#include <vector>

namespace manifold_godot {

class ManifoldWorld;

// Draws a ManifoldWorld as meshes at levels of detail around a viewer
// (mf_lod_chunks): each level's cells twice the size of the one inside it,
// so the world stays a few million triangles however far it reaches.
//
// Chunks are meshed on Godot's WorkerThreadPool, finest first, against one
// mf_clone of the world shared by every job (Manifold's const calls may
// overlap), and kept by key until the viewer leaves them behind; the world
// is static, so a chunk is built once. When the world changes (its
// world_version), every chunk is rebuilt.
//
// Experimental: where two levels meet, the cells differ in size and the
// meshes don't join, so small gaps can show there.
class ManifoldChunks : public godot::Node3D {
    GDCLASS(ManifoldChunks, godot::Node3D)

public:
    ManifoldChunks();
    ~ManifoldChunks() override;

    void _process(double delta) override;
    void _exit_tree() override;

    void set_world_path(const godot::NodePath& path) { world_path_ = path; }
    godot::NodePath get_world_path() const { return world_path_; }
    // The node the levels centre on; empty uses the current camera.
    void set_viewer_path(const godot::NodePath& path) { viewer_path_ = path; }
    godot::NodePath get_viewer_path() const { return viewer_path_; }
    // mf_lod_params; changing any rebuilds every chunk.
    void set_cell_size(float size);
    float get_cell_size() const { return lod_.cell_size; }
    void set_chunk_cells(int cells);
    int get_chunk_cells() const { return int(lod_.chunk_cells); }
    void set_levels(int levels);
    int get_levels() const { return int(lod_.levels); }
    void set_radius(int radius);
    int get_radius() const { return int(lod_.radius); }
    // mf_lod_params.shell_cells: above 0, each level meshes the shell this
    // many of its cells out from the surface instead of the surface.
    void set_shell_cells(float cells);
    float get_shell_cells() const { return lod_.shell_cells; }
    // VisualInstance3D.layers for every chunk, so a camera can see them alone.
    void set_layers(int layers);
    int get_layers() const { return layers_; }
    // Drawn on every chunk, as its material_override.
    void set_material(const godot::Ref<godot::Material>& material);
    godot::Ref<godot::Material> get_material() const { return material_; }
    // GeometryInstance3D.cast_shadow for every chunk: 3 (shadows only) lets
    // them shadow a raymarched world without being drawn.
    void set_cast_shadow(int setting);
    int get_cast_shadow() const { return cast_shadow_; }

    // Chunks wanted around the viewer, those drawn (non-empty and built),
    // still to build, and their triangles.
    int get_wanted_count() const { return wanted_count_; }
    int get_drawn_count() const { return drawn_count_; }
    int get_pending_count() const { return pending_count_; }
    int64_t get_triangle_count() const { return triangle_count_; }
    // Worker milliseconds spent meshing, summed over every chunk built.
    double get_build_ms() const { return build_ms_; }
    // Level `level`'s box (its chunks' extent, the finer levels' boxes
    // inside it) around the viewer, in the world's space; empty before the
    // first frame.
    godot::AABB get_level_box(int level) const;

protected:
    static void _bind_methods();

private:
    using Key = std::tuple<int32_t, int32_t, int32_t, int32_t>; // level, x, y, z

    struct Job {
        mf_chunk chunk{};
        uint64_t version = 0; // the world_version it was built against
        bool ok = false;
        godot::PackedVector3Array vertices;
        godot::PackedVector3Array normals;
        godot::PackedInt32Array indices;
        float ms = 0.0f;
        int64_t task = -1;
    };
    struct Entry {
        godot::MeshInstance3D* instance = nullptr; // null while building, or once built empty
        bool built = false;
        int64_t triangles = 0;
    };

    ManifoldWorld* find_world() const;
    void run_job(int64_t slot); // WorkerThreadPool entry point
    void collect_finished(bool wait);
    void install(const Job& job);
    void clear_chunks();

    godot::NodePath world_path_;
    godot::NodePath viewer_path_;
    mf_lod_params lod_{1.0f, 16, 7, 2};
    godot::Ref<godot::Material> material_;
    int cast_shadow_ = godot::GeometryInstance3D::SHADOW_CASTING_SETTING_ON;
    int layers_ = 1;
    std::vector<godot::AABB> level_boxes_;

    mf_context* snapshot_ = nullptr; // shared, read only, by every job
    uint64_t snapshot_version_ = 0;
    std::map<Key, Entry> entries_;
    std::vector<std::unique_ptr<Job>> jobs_; // in flight; nullptr slots are free
    std::vector<mf_chunk> wanted_;

    int wanted_count_ = 0;
    int drawn_count_ = 0;
    int pending_count_ = 0;
    int64_t triangle_count_ = 0;
    double build_ms_ = 0.0;
};

} // namespace manifold_godot
