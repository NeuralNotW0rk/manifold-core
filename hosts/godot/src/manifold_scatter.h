#pragma once

#include <godot_cpp/classes/mesh.hpp>
#include <godot_cpp/classes/multi_mesh_instance3d.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/resource.hpp>
#include <godot_cpp/variant/typed_array.hpp>

#include <map>
#include <tuple>
#include <vector>

namespace manifold_godot {

class ManifoldWorld;

// Where one kind of thing grows, as data: how dense, on what slopes, how it
// stands and how big, all from a seed. Emits `changed` when any field does.
//
// Instances are placed per cell of a cell_size grid fixed to the world, each
// cell seeded by its coordinates, so the same rules always give the same
// instances in the same places, whatever is loaded around them.
class ManifoldScatterLayer : public godot::Resource {
    GDCLASS(ManifoldScatterLayer, godot::Resource)

public:
    void set_mesh(const godot::Ref<godot::Mesh>& mesh);
    godot::Ref<godot::Mesh> get_mesh() const { return mesh_; }
    void set_seed(int seed);
    int get_seed() const { return seed_; }
    // Instances per square metre of ground, before the slope, clearance and
    // cluster tests remove some.
    void set_density(float density);
    float get_density() const { return density_; }
    // The placement grid, metres. Larger cells batch better; smaller ones
    // load in finer steps. Chunks (one MultiMesh each) are 8 cells across.
    void set_cell_size(float size);
    float get_cell_size() const { return cell_size_; }
    // Instances are kept within this many metres of the viewer.
    void set_view_range(float range);
    float get_view_range() const { return view_range_; }
    // Degrees between the ground's normal and up (away from the planet's
    // centre) that the layer grows on: 0 flat ground, 90 walls, 180 ceilings.
    void set_slope_min(float degrees);
    float get_slope_min() const { return slope_min_; }
    void set_slope_max(float degrees);
    float get_slope_max() const { return slope_max_; }
    // How instances stand: 0 straight up, 1 along the ground's normal.
    void set_align(float align);
    float get_align() const { return align_; }
    void set_scale_min(float scale);
    float get_scale_min() const { return scale_min_; }
    void set_scale_max(float scale);
    float get_scale_max() const { return scale_max_; }
    // Metres each instance is pushed into the ground along its own axis, times its scale.
    void set_sink(float sink);
    float get_sink() const { return sink_; }
    // Metres of open air needed above an instance (along up), which keeps
    // trees out from under overhangs and out of narrow cracks. 0 skips the test.
    void set_clearance(float clearance);
    float get_clearance() const { return clearance_; }
    // Groups instances into patches about cluster_size metres across,
    // covering about cluster_cover of the ground. 0 size spreads them evenly.
    void set_cluster_size(float size);
    float get_cluster_size() const { return cluster_size_; }
    void set_cluster_cover(float cover);
    float get_cluster_cover() const { return cluster_cover_; }

protected:
    static void _bind_methods();

private:
    godot::Ref<godot::Mesh> mesh_;
    int seed_ = 0;
    float density_ = 0.05f;
    float cell_size_ = 8.0f;
    float view_range_ = 128.0f;
    float slope_min_ = 0.0f;
    float slope_max_ = 35.0f;
    float align_ = 0.2f;
    float scale_min_ = 0.8f;
    float scale_max_ = 1.25f;
    float sink_ = 0.1f;
    float clearance_ = 0.0f;
    float cluster_size_ = 0.0f;
    float cluster_cover_ = 0.5f;
};

// Scatters each layer's mesh over a ManifoldWorld's ground around the world's
// viewer: one MultiMeshInstance3D per layer and chunk, built nearest first
// within a time budget each frame and freed once out of range. Runs in the
// game, not the editor. Changing a layer or the ground rebuilds every chunk.
//
// Candidates are drawn at random in a thin shell around the surface (cells
// mf_surface_cells can't rule out) and snapped onto it along the gradient, so
// ground of any orientation, including cave walls and ceilings, gets the
// same density per square metre.
class ManifoldScatter : public godot::Node3D {
    GDCLASS(ManifoldScatter, godot::Node3D)

public:
    void _process(double delta) override;

    void set_world_path(const godot::NodePath& path) { world_path_ = path; }
    godot::NodePath get_world_path() const { return world_path_; }
    void set_layers(const godot::TypedArray<ManifoldScatterLayer>& layers);
    godot::TypedArray<ManifoldScatterLayer> get_layers() const { return layers_; }
    // Milliseconds of chunk building allowed per frame; at least one chunk is built.
    void set_budget_ms(float ms) { budget_ms_ = ms > 0.0f ? ms : 0.0f; }
    float get_budget_ms() const { return budget_ms_; }
    // Fractal features smaller than this many metres are ignored when finding
    // the ground (see mf_sde_eval_detail), so instances sit on the larger
    // forms rather than on every crumb.
    void set_detail(float metres);
    float get_detail() const { return detail_; }

    // Frees every chunk, so they are rebuilt from the current rules and ground.
    void rebuild();
    int get_chunk_count() const { return static_cast<int>(chunks_.size()); }
    int get_instance_count() const { return instance_count_; }
    // Chunks still to build in range of the viewer, as of the last frame.
    int get_pending_count() const { return pending_; }
    float get_last_build_ms() const { return last_build_ms_; }
    // Global transforms of every loaded instance of layer `layer`. The
    // MultiMeshes hold the same, but not under the headless renderer.
    godot::TypedArray<godot::Transform3D> get_instance_transforms(int layer) const;

protected:
    static void _bind_methods();

private:
    using ChunkKey = std::tuple<int, int, int, int>; // layer, chunk x, y, z
    struct Chunk {
        godot::MultiMeshInstance3D* node = nullptr; // null where nothing grew
        int instances = 0;
        std::vector<godot::Transform3D> transforms; // relative to the node
    };

    ManifoldWorld* find_world();
    void build_chunk(const ManifoldWorld& world, const ManifoldScatterLayer& layer, const ChunkKey& key);
    void on_layers_changed() { rebuild(); }

    godot::NodePath world_path_;
    godot::TypedArray<ManifoldScatterLayer> layers_;
    float budget_ms_ = 3.0f;
    float detail_ = 0.05f;
    uint64_t world_id_ = 0; // the ManifoldWorld built from, and its world version then
    uint64_t world_version_ = 0;
    std::map<ChunkKey, Chunk> chunks_;
    int instance_count_ = 0;
    int pending_ = 0;
    float last_build_ms_ = 0.0f;
};

} // namespace manifold_godot
