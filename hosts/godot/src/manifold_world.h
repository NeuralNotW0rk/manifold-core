#pragma once

#include "manifold_fractal.h"

#include <manifold.h>

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/collision_shape3d.hpp>
#include <godot_cpp/classes/concave_polygon_shape3d.hpp>
#include <godot_cpp/classes/image_texture3d.hpp>
#include <godot_cpp/classes/material.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/shader_material.hpp>
#include <godot_cpp/classes/static_body3d.hpp>

#include <atomic>
#include <memory>
#include <vector>

namespace manifold_godot {

// A Manifold world in a Godot scene. Owns an mf_context and reaches Manifold
// only through manifold.h, like every other host.
//
// Around the node at viewer_path it keeps a mesh of the surface (given to
// Godot's physics as a concave collision shape), remeshing when the viewer
// moves a quarter of the region or the carves change. Remeshing runs on
// Godot's WorkerThreadPool against an mf_clone of the context, so the main
// thread only installs the finished mesh; the first mesh is built in place.
//
// With a raymarch_material (terrain.gdshader), that shader draws the whole
// world on a screen quad ManifoldWorld adds, in the editor too, and the mesh
// only casts shadows. ManifoldWorld draws with a copy of the material, so the
// scene never saves the uniforms, carve grid textures or generated shader
// code it keeps up to date there.
//
// The world is the planet, or the `fractal` resource when one is set. For a
// fractal, the copy's shader is recompiled with its steps baked in
// (mf_fractal_source), and editing the resource's folds in the inspector
// rebuilds the shader (and, in a running game, the mesh) live.
class ManifoldWorld : public godot::Node3D {
    GDCLASS(ManifoldWorld, godot::Node3D)

public:
    ManifoldWorld();
    ~ManifoldWorld() override;

    void _ready() override;
    void _physics_process(double delta) override;

    int get_api_version() const;

    // Remeshes now if the region should follow `position`.
    void update_region(const godot::Vector3& position);
    // Digs out a sphere where the ray hits, or fills one if `add`; returns
    // whether it hit.
    bool carve_ray(const godot::Vector3& from, const godot::Vector3& direction, float max_distance, float radius,
                   bool add);
    // Distance along the ray to the surface, or -1 on a miss.
    float raycast(const godot::Vector3& from, const godot::Vector3& direction, float max_distance) const;
    // The fractal, or null for the planet. Setting it clears the carves.
    void set_fractal(const godot::Ref<ManifoldFractal>& fractal);
    godot::Ref<ManifoldFractal> get_fractal() const { return fractal_; }
    // Picks a preset: sets `fractal` to an editable copy of
    // mf_fractal_preset_id `world` sized to the planet, or to null for -1.
    // Reads back as the preset picked last, or kCustomWorld once `fractal`
    // is set some other way. kPlanetMandelboxWorld adds a Mandelbox as wide
    // as the planet to it.
    static constexpr int kCustomWorld = -2;
    static constexpr int kPlanetMandelboxWorld = -3;
    void set_world(int world);
    int get_world() const { return world_; }
    // The surface point straight out from the planet centre along `direction`.
    godot::Vector3 surface_point(const godot::Vector3& direction) const;
    // Away from the planet centre: the way to point gravity.
    godot::Vector3 up_at(const godot::Vector3& position) const;
    // Time the last remesh took on its worker, and on the main thread to install.
    float get_last_mesh_ms() const { return last_mesh_ms_; }
    float get_last_install_ms() const { return last_install_ms_; }
    bool is_remeshing() const { return task_id_ >= 0; }

    void set_viewer_path(const godot::NodePath& path) { viewer_path_ = path; }
    godot::NodePath get_viewer_path() const { return viewer_path_; }
    void set_cell_size(float size);
    float get_cell_size() const { return cell_size_; }
    void set_cells(int cells);
    int get_cells() const { return cells_; }
    // mf_mesh_params.interior_spacing: 0 proves rock solid; 2-4 guesses it
    // from samples that many cells apart, losing pockets that fit between.
    void set_interior_spacing(int spacing);
    int get_interior_spacing() const { return interior_spacing_; }
    // Fractal features smaller than this many mesh cells are left out of the
    // collision mesh (mf_mesh_params.detail), which meshes faster; 0 keeps
    // every iteration.
    void set_mesh_detail(float cells);
    float get_mesh_detail() const { return mesh_detail_; }
    // Fractal features smaller than this many pixels are left out of the
    // raymarched view; 0 draws every iteration everywhere.
    void set_draw_detail(float pixels);
    float get_draw_detail() const { return draw_detail_; }
    // Strength of the ambient occlusion sampled along surface normals, 0
    // (off, the default) to 1.
    void set_ambient_occlusion(float strength);
    float get_ambient_occlusion() const { return ambient_occlusion_; }
    // Strength of the darkening from how many steps each view ray needed,
    // which lights caves (with the shader's cave fill), 0 (off) to 1.
    void set_step_occlusion(float strength);
    float get_step_occlusion() const { return step_occlusion_; }
    // What the raymarched surface shows: 0 its materials, or a debug view of
    // the fractal's orbit traps (1 axes, 2 radius, 3 depth; see SdeOrbitTrap).
    void set_material_view(int view);
    int get_material_view() const { return material_view_; }
    void set_material(const godot::Ref<godot::Material>& material);
    godot::Ref<godot::Material> get_material() const { return material_; }
    void set_raymarch_material(const godot::Ref<godot::ShaderMaterial>& material);
    godot::Ref<godot::ShaderMaterial> get_raymarch_material() const { return raymarch_material_; }

protected:
    static void _bind_methods();

private:
    // One remesh. Built on the main thread, run on any thread, installed on
    // the main thread.
    struct MeshJob {
        mf_context* context = nullptr; // a clone, owned by the job
        mf_mesh_params params{};
        godot::Vector3 center;
        bool ok = false;
        godot::PackedVector3Array vertices;
        godot::PackedVector3Array normals;
        godot::PackedInt32Array indices;
        godot::PackedVector3Array faces; // one entry per triangle corner, for the collision shape
        float ms = 0.0f;
        ~MeshJob() { mf_destroy(context); }
    };
    std::unique_ptr<MeshJob> make_job(const godot::Vector3& center) const;
    static void run_job(MeshJob& job);
    void install_job(const MeshJob& job);
    void run_pending_job(); // WorkerThreadPool entry point
    void collect_finished_job(bool wait);

    // Regions looked up ahead of time on a grid around the viewer
    // (mf_bake_regions), so the raymarcher's steps mostly skip searching for
    // their region. Baked on the WorkerThreadPool against a clone, one z
    // slice per task, and handed to the shader as a 3D texture.
    struct BakeJob {
        mf_context* context = nullptr; // a clone, owned by the job
        float origin[3]{};
        float voxel = 0.0f;
        uint32_t dims[3]{};
        uint64_t generation = 0;
        std::vector<float> texels;
        std::atomic<bool> ok{true};
        ~BakeJob() { mf_destroy(context); }
    };
    void update_bake(const godot::Vector3& position);
    void run_bake_slice(uint32_t z); // WorkerThreadPool entry point
    void collect_finished_bake(bool wait);
    void drop_bake(); // the world changed: stop drawing with the old bake
    void apply_bake();

    void apply_fractal(bool clear_carves);
    void on_fractal_changed(); // coalesces edits into one apply per frame
    void apply_pending_fractal();
    void update_raymarch_material();
    void specialise_raymarch_shader();
    godot::Vector3 planet_center() const;
    float outer_radius() const; // all the ground lies within this of the centre

    mf_context* context_ = nullptr;

    godot::NodePath viewer_path_;
    float cell_size_ = 0.5f;
    int cells_ = 64;
    int interior_spacing_ = 0;
    float mesh_detail_ = 1.0f;
    float draw_detail_ = 1.0f;
    float ambient_occlusion_ = 0.0f;
    float step_occlusion_ = 0.8f;
    int material_view_ = 0;
    godot::Ref<godot::Material> material_;
    godot::Ref<godot::ShaderMaterial> raymarch_material_; // as set; never modified
    godot::Ref<godot::ShaderMaterial> draw_material_;     // the copy the quad draws with
    godot::MeshInstance3D* screen_quad_ = nullptr;
    godot::Ref<ManifoldFractal> fractal_;
    int world_ = -1;
    bool fractal_pending_ = false;

    godot::MeshInstance3D* mesh_instance_ = nullptr;
    godot::StaticBody3D* body_ = nullptr;
    godot::CollisionShape3D* shape_ = nullptr;
    godot::Vector3 region_center_;
    bool has_mesh_ = false;
    bool dirty_ = true;
    std::unique_ptr<MeshJob> job_;
    int64_t task_id_ = -1;
    std::unique_ptr<BakeJob> bake_job_;
    int64_t bake_task_id_ = -1;
    uint64_t bake_generation_ = 0; // bumped whenever the regions change
    godot::Ref<godot::ImageTexture3D> bake_texture_; // null while there's no bake for this world
    float bake_origin_[3]{};
    float bake_voxel_ = 0.0f;
    godot::Vector3 bake_center_;
    float last_mesh_ms_ = 0.0f;
    float last_install_ms_ = 0.0f;
};

} // namespace manifold_godot
