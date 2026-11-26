#pragma once

#include "manifold_fractal.h"

#include <manifold.h>

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/collision_shape3d.hpp>
#include <godot_cpp/classes/concave_polygon_shape3d.hpp>
#include <godot_cpp/classes/material.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/shader_material.hpp>
#include <godot_cpp/classes/static_body3d.hpp>
#include <godot_cpp/classes/texture2d_array.hpp>

#include <cstdint>
#include <memory>
#include <vector>

namespace manifold_godot {

// A bake's water as terrain.gdshader draws it (see water_for_drawing).
struct WaterDrawing {
    std::vector<float> levels;
    std::vector<uint8_t> flow;
};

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
//
// With `erosion` on, the planet is eroded (mf_erode_planet) on a worker
// against a clone, in the editor too; the result replaces the world's
// erosion when it's done, and the shader reads it from a texture array, with
// the bake's water (sea and lakes still, rivers running) from two more.
// Changing an erosion setting bakes again, and each bake that lands emits
// erosion_baked. Bakes aren't saved.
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
    // The planet's coarse drainage network (mf_planet_drainage), with the
    // erosion settings' sea and standing water, for drawing: "ground" (node
    // positions on the ground as drawn now, erosion and all, in this node's
    // space), "heights" (the ground the network sees), "initial_heights",
    // "water_levels", "drains_to" (-1 at an outlet), "drainage" (m^2),
    // "areas" (m^2), "triangles" (3 node indices each, anticlockwise from
    // outside), "center", "spacing" (mean metres between neighbours) and
    // "ms" (time taken). Empty if it fails.
    godot::Dictionary planet_drainage(float spacing, float jitter, int seed) const;
    // The network the last erosion bake's landscape stage eroded, laid out
    // as planet_drainage's ("ms" is 0); empty if there's none.
    godot::Dictionary planet_landscape() const { return landscape_; }
    // Time the last remesh took on its worker, and on the main thread to install.
    float get_last_mesh_ms() const { return last_mesh_ms_; }
    float get_last_install_ms() const { return last_install_ms_; }
    bool is_remeshing() const { return task_id_ >= 0; }
    // For other nodes that mesh the world (ManifoldChunks): an mf_clone of
    // the context, which the caller owns, and a count that changes whenever
    // the world does (fractal or carves), so they know to rebuild.
    mf_context* clone_context() const;
    uint64_t get_world_version() const { return world_version_; }
    // For other nodes reading the world on the main thread, such as
    // ManifoldScatter. The ground it describes changes only with the
    // world version.
    const mf_context* context() const { return context_; }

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

    // The planet's terrain (mf_planet_params; centre stays at the origin).
    // Changing any of it rebuilds the world: carves stay, erosion bakes
    // again if it's on.
    void set_planet_radius(float v);
    float get_planet_radius() const { return planet_.radius; }
    void set_planet_amplitude(float v);
    float get_planet_amplitude() const { return planet_.amplitude; }
    void set_planet_frequency(float v);
    float get_planet_frequency() const { return planet_.frequency; }
    void set_planet_octaves(int v);
    int get_planet_octaves() const { return static_cast<int>(planet_.octaves); }
    void set_planet_seed(int v);
    int get_planet_seed() const { return static_cast<int>(planet_.seed); }

    void set_erosion(bool enabled);
    bool get_erosion() const { return erosion_; }
    // Texels along each cube face edge.
    void set_erosion_resolution(int texels);
    int get_erosion_resolution() const { return erosion_resolution_; }
    // A quick bake at this resolution lands first whenever erosion bakes
    // again, so a change shows in seconds; the full bake follows and
    // replaces it. 0 (or not under erosion_resolution) bakes only the full.
    void set_erosion_preview_resolution(int texels);
    int get_erosion_preview_resolution() const { return erosion_preview_resolution_; }
    // Whether the erosion drawn now is the preview, with the full bake to come.
    bool is_erosion_preview() const { return erosion_preview_shown_; }
    // Droplets per texel over the whole bake.
    void set_erosion_droplets(float per_texel);
    float get_erosion_droplets() const { return erosion_droplets_; }
    void set_erosion_seed(int seed);
    int get_erosion_seed() const { return erosion_seed_; }
    // mf_thermal_params.talus: the steepest slope that holds, m/m.
    void set_erosion_talus(float talus);
    float get_erosion_talus() const { return erosion_talus_; }
    // mf_planet_erosion_params.sea_level and outlet_incision, metres.
    void set_erosion_sea_level(float metres);
    float get_erosion_sea_level() const { return erosion_sea_level_; }
    void set_erosion_outlet_incision(float metres);
    float get_erosion_outlet_incision() const { return erosion_outlet_incision_; }
    // mf_planet_erosion_params.stream_power, river_area (m^2) and river_depth (m).
    void set_erosion_stream_power(float strength);
    float get_erosion_stream_power() const { return erosion_stream_power_; }
    void set_erosion_river_area(float square_metres);
    float get_erosion_river_area() const { return erosion_river_area_; }
    void set_erosion_river_depth(float metres);
    float get_erosion_river_depth() const { return erosion_river_depth_; }
    // mf_planet_erosion_params.standing_water: the sea and lakes, or no
    // standing water anywhere.
    // mf_planet_erosion_params.smoothing: blur passes over what droplets
    // and slumping change each pass, so no texel-wide bumps line up on the grid.
    void set_erosion_smoothing(int passes);
    int get_erosion_smoothing() const { return erosion_smoothing_; }
    // mf_planet_erosion_params.band_limit: erode without the noise's octaves
    // finer than two texels, leaving them on top untouched.
    void set_erosion_band_limit(bool on);
    bool get_erosion_band_limit() const { return erosion_band_limit_; }
    void set_erosion_standing_water(bool on);
    bool get_erosion_standing_water() const { return erosion_standing_water_; }
    // The landscape stage (mf_landscape_params): years it runs (0 skips
    // it), metres between its nodes, erodibility per million years, and
    // diffusivity in square metres a year.
    void set_erosion_landscape_years(float years);
    float get_erosion_landscape_years() const { return erosion_landscape_.duration; }
    void set_erosion_landscape_spacing(float metres);
    float get_erosion_landscape_spacing() const { return erosion_landscape_.spacing; }
    void set_erosion_erodibility(float per_million_years);
    float get_erosion_erodibility() const { return erosion_landscape_.erodibility * 1.0e6f; }
    void set_erosion_diffusivity(float square_metres_a_year);
    float get_erosion_diffusivity() const { return erosion_landscape_.diffusivity; }
    bool is_eroding() const { return erosion_task_ >= 0; }
    float get_last_erosion_ms() const { return last_erosion_ms_; }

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

    // One erosion bake on a clone, run on a worker.
    struct ErosionJob {
        mf_context* context = nullptr;
        mf_planet_erosion_params params{};
        bool ok = false;
        float ms = 0.0f;
        float water_ms = 0.0f; // water_for_drawing's share of ms
        bool preview = false;  // at erosion_preview_resolution, with the full bake to follow
        WaterDrawing water; // as drawn (water_for_drawing); empty for none
        ~ErosionJob() { mf_destroy(context); }
    };
    // Bakes erosion again: the preview first unless full_only.
    void schedule_erosion(bool full_only = false);
    void run_erosion_job(); // WorkerThreadPool entry point
    void finish_erosion();  // deferred to the main thread when the job ends
    void collect_erosion(bool wait);
    void upload_erosion(const WaterDrawing& water);
    void apply_planet(); // hands planet_ to Manifold and redraws

    void apply_fractal(bool clear_carves);
    void on_fractal_changed(); // coalesces edits into one apply per frame
    void apply_pending_fractal();
    void update_raymarch_material();
    void specialise_raymarch_shader();
    godot::Vector3 planet_center() const;
    float outer_radius() const; // all the ground lies within this of the centre

    mf_context* context_ = nullptr;
    uint64_t world_version_ = 0;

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
    float last_mesh_ms_ = 0.0f;
    float last_install_ms_ = 0.0f;

    bool erosion_ = false;
    int erosion_resolution_ = 1024;
    int erosion_preview_resolution_ = 256;
    bool erosion_preview_shown_ = false;
    float erosion_droplets_ = 1.0f;
    int erosion_seed_ = 1;
    float erosion_talus_ = 0.7f;
    mf_planet_params planet_{}; // set from mf_default_planet_params
    float erosion_sea_level_ = 40.0f;
    float erosion_outlet_incision_ = 8.0f;
    float erosion_stream_power_ = 1.0f;
    float erosion_river_area_ = 250000.0f;
    float erosion_river_depth_ = 0.3f;
    bool erosion_standing_water_ = true;
    bool erosion_band_limit_ = true;
    int erosion_smoothing_ = 1;
    mf_landscape_params erosion_landscape_{}; // set from mf_default_landscape_params
    godot::Dictionary landscape_;             // planet_landscape()
    godot::Dictionary drainage_dictionary(const mf_drainage_view& view) const;
    bool erosion_pending_ = false; // settings changed while a bake ran
    std::unique_ptr<ErosionJob> erosion_job_;
    int64_t erosion_task_ = -1;
    float last_erosion_ms_ = 0.0f;
    godot::Ref<godot::Texture2DArray> erosion_texture_;
    godot::Ref<godot::Texture2DArray> water_texture_;
    godot::Ref<godot::Texture2DArray> water_flow_texture_;
};

} // namespace manifold_godot
