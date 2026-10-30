#include "manifold_world.h"

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/quad_mesh.hpp>
#include <godot_cpp/classes/shader.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/classes/worker_thread_pool.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace manifold_godot {

using godot::Vector3;

namespace {

// Godot treats clockwise triangles as front faces; Manifold winds them
// counter-clockwise seen from the air, so every triangle is flipped.
constexpr int kGodotWinding[3] = {0, 2, 1};

// Region origins snap to this many cells so the mesh doesn't shift under the
// player between remeshes (Surface Nets is deterministic for a fixed grid).
constexpr float kSnapCells = 8.0f;

// Regions are baked on a grid this many voxels a side, each voxel this
// fraction of a region across: 64 voxels of 1.5 km / 32 cover 3 km.
constexpr uint32_t kBakeVoxels = 64;
constexpr float kBakeVoxelsPerRegion = 32.0f;

// Packs `texels` texels of `channels` floats into a float texture, row by row.
// terrain.gdshader reads them back with texelFetch; widths are passed alongside.
godot::Ref<godot::ImageTexture> float_texture(const float* data, uint32_t texels, int channels, int& width)
{
    constexpr uint32_t kMaxWidth = 4096;
    const uint32_t count = std::max(texels, 1u);
    width = static_cast<int>(std::min(count, kMaxWidth));
    const int height = static_cast<int>((count + kMaxWidth - 1) / kMaxWidth);
    godot::PackedByteArray bytes;
    bytes.resize(int64_t(width) * height * channels * sizeof(float));
    bytes.fill(0);
    if (data && texels > 0)
        std::memcpy(bytes.ptrw(), data, size_t(texels) * channels * sizeof(float));
    const auto format = channels == 2 ? godot::Image::FORMAT_RGF : godot::Image::FORMAT_RGBAF;
    return godot::ImageTexture::create_from_image(godot::Image::create_from_data(width, height, false, format, bytes));
}

// The Mandelbox preset added to the planet, its box as wide as the planet
// (half extents equal to the planet's radius): a benchmark for blending the
// two, after LatentSpace's 2021 prototype.
godot::Ref<ManifoldFractal> planet_mandelbox(float planet_radius)
{
    godot::Ref<ManifoldFractal> box = ManifoldFractal::from_preset(MF_FRACTAL_MANDELBOX, planet_radius);
    const godot::Ref<ManifoldFold> shape = box->get_tail()[0];
    const float zoom = planet_radius / (shape->get_u().x * box->get_scale());
    box->set_scale(box->get_scale() * zoom);
    box->set_bound_radius(box->get_bound_radius() * zoom);
    box->set_combine(MF_COMBINE_UNION);
    return box;
}

} // namespace

ManifoldWorld::ManifoldWorld()
{
    if (mf_create(nullptr, &context_) != MF_OK)
        godot::UtilityFunctions::push_error("ManifoldWorld: mf_create failed");
}

ManifoldWorld::~ManifoldWorld()
{
    collect_finished_job(true); // a worker may still be meshing a clone
    collect_finished_bake(true);
    mf_destroy(context_);
}

void ManifoldWorld::_ready()
{
    if (!context_)
        return;
    godot::UtilityFunctions::print("Manifold API v", get_api_version(), " ready");

    // The raymarcher draws in the editor too, so fractals can be edited live.
    // Its quad covers the screen from any camera (see terrain.gdshader), so
    // only culling needs it to be everywhere.
    godot::Ref<godot::QuadMesh> quad;
    quad.instantiate();
    quad->set_size(godot::Vector2(2.0f, 2.0f));
    screen_quad_ = memnew(godot::MeshInstance3D);
    screen_quad_->set_mesh(quad);
    screen_quad_->set_cast_shadows_setting(godot::GeometryInstance3D::SHADOW_CASTING_SETTING_OFF);
    screen_quad_->set_custom_aabb(godot::AABB(Vector3(-1.0e7f, -1.0e7f, -1.0e7f), Vector3(2.0e7f, 2.0e7f, 2.0e7f)));
    screen_quad_->set_material_override(draw_material_);
    add_child(screen_quad_, false, INTERNAL_MODE_FRONT);
    if (fractal_.is_valid())
        specialise_raymarch_shader();
    update_raymarch_material();
    if (godot::Engine::get_singleton()->is_editor_hint())
        return;

    // Internal children aren't saved with the scene.
    mesh_instance_ = memnew(godot::MeshInstance3D);
    add_child(mesh_instance_, false, INTERNAL_MODE_FRONT);
    body_ = memnew(godot::StaticBody3D);
    add_child(body_, false, INTERNAL_MODE_FRONT);
    shape_ = memnew(godot::CollisionShape3D);
    shape_->set_disabled(true);
    body_->add_child(shape_);

    // With the raymarcher drawing the planet, the mesh is only for physics
    // (body_ holds the collision): the raymarcher shadows the terrain itself,
    // and the mesh, built at mesh_detail rather than at each pixel's detail,
    // would cast shadows of bumps the drawn surface doesn't have.
    if (raymarch_material_.is_valid())
        mesh_instance_->set_visible(false);
}

void ManifoldWorld::update_raymarch_material()
{
    if (!context_ || draw_material_.is_null())
        return;
    mf_planet_params planet{};
    mf_get_planet_params(context_, &planet);
    auto& m = *draw_material_.ptr();
    m.set_shader_parameter("detail_pixels", draw_detail_);
    m.set_shader_parameter("ao_strength", ambient_occlusion_);
    m.set_shader_parameter("step_occlusion", step_occlusion_);
    m.set_shader_parameter("material_view", static_cast<int64_t>(material_view_));
    m.set_shader_parameter("planet_center", Vector3(planet.center[0], planet.center[1], planet.center[2]));
    m.set_shader_parameter("planet_radius", planet.radius);
    m.set_shader_parameter("planet_amplitude", planet.amplitude);
    m.set_shader_parameter("planet_frequency", planet.frequency);
    m.set_shader_parameter("planet_octaves", static_cast<int64_t>(planet.octaves));
    m.set_shader_parameter("planet_seed", static_cast<int64_t>(planet.seed));

    mf_carve_grid grid{};
    mf_get_carve_grid(context_, &grid);
    // Cells are integer (offset, count) pairs; floats hold them exactly below 2^24.
    std::vector<float> cells(size_t(grid.cell_count) * 2);
    for (uint32_t i = 0; i < grid.cell_count; ++i) {
        cells[2 * i] = float(grid.cells[i].offset);
        cells[2 * i + 1] = float(grid.cells[i].count);
    }
    // One RGBA texel per carve: (center, radius), with the radius negated for
    // adds. Radii are always positive, so the sign is free to carry the op.
    std::vector<float> carves(size_t(grid.carve_count) * 4);
    for (uint32_t i = 0; i < grid.carve_count; ++i) {
        const mf_carve& c = grid.carves[i];
        carves[4 * i] = c.center[0];
        carves[4 * i + 1] = c.center[1];
        carves[4 * i + 2] = c.center[2];
        carves[4 * i + 3] = c.op == MF_CARVE_ADD ? -c.radius : c.radius;
    }
    int cells_width = 1;
    int carves_width = 1;
    m.set_shader_parameter("carve_cells", float_texture(cells.data(), grid.cell_count, 2, cells_width));
    m.set_shader_parameter("carves", float_texture(carves.data(), grid.carve_count, 4, carves_width));
    m.set_shader_parameter("carve_add_min", Vector3(grid.add_min[0], grid.add_min[1], grid.add_min[2]));
    m.set_shader_parameter("carve_add_max", Vector3(grid.add_max[0], grid.add_max[1], grid.add_max[2]));
    m.set_shader_parameter("carve_cells_width", cells_width);
    m.set_shader_parameter("carves_width", carves_width);
    m.set_shader_parameter("carve_cell_mask", static_cast<int64_t>(grid.cell_count - 1));
    m.set_shader_parameter("carve_global_count", static_cast<int64_t>(grid.global_count));
    m.set_shader_parameter("carve_listed_count", static_cast<int64_t>(grid.carve_count - grid.global_count));

    mf_fractal_view fractal{};
    mf_get_fractal(context_, &fractal);
    const mf_fractal_params& fp = fractal.params;
    m.set_shader_parameter("fractal_center", Vector3(fp.center[0], fp.center[1], fp.center[2]));
    m.set_shader_parameter("fractal_scale", fractal.step_count ? fp.scale : 1.0f);
    m.set_shader_parameter("fractal_bound_radius", fp.bound_radius);
    m.set_shader_parameter("fractal_step_scale", fractal.step_count ? fp.step_scale : 1.0f);
    m.set_shader_parameter("fractal_step_count", static_cast<int64_t>(fractal.step_count));
    m.set_shader_parameter("fractal_combine", static_cast<int64_t>(fp.combine));
    m.set_shader_parameter("fractal_blend", fp.blend);
    const mf_region_params& rp = fp.regions;
    m.set_shader_parameter("fractal_regions", static_cast<int64_t>(rp.enabled));
    // The shader divides by these, so keep them positive when unused.
    m.set_shader_parameter("fractal_region_size", rp.size > 0.0f ? rp.size : 1.0f);
    m.set_shader_parameter("fractal_region_fraction", rp.fraction);
    m.set_shader_parameter("fractal_region_transition", rp.enabled ? rp.transition : 1.0f); // 0: sharp
    m.set_shader_parameter("fractal_region_seed", static_cast<int64_t>(rp.seed));
    m.set_shader_parameter("fractal_region_jitter", rp.jitter);
    m.set_shader_parameter("fractal_region_warp", rp.warp);
    m.set_shader_parameter("fractal_region_warp_size", rp.warp_size > 0.0f ? rp.warp_size : 1.0f);
    m.set_shader_parameter("fractal_region_anchor", static_cast<int64_t>(rp.anchor));
    m.set_shader_parameter("fractal_region_rotation", rp.rotation);
    m.set_shader_parameter("fractal_region_scale_range", rp.scale_range);
    apply_bake();
}

void ManifoldWorld::specialise_raymarch_shader()
{
    if (!context_ || draw_material_.is_null() || raymarch_material_->get_shader().is_null())
        return;
    const godot::Ref<godot::Shader> original = raymarch_material_->get_shader();
    if (fractal_.is_null()) {
        draw_material_->set_shader(original);
        return;
    }
    const godot::String code = original->get_code();
    const godot::String begin = "// MANIFOLD_FRACTAL_BEGIN";
    const godot::String end = "// MANIFOLD_FRACTAL_END";
    const int64_t from = code.find(begin);
    const int64_t to = code.find(end);
    if (from < 0 || to < from) {
        godot::UtilityFunctions::push_error("ManifoldWorld: the raymarch shader has no MANIFOLD_FRACTAL markers");
        return;
    }
    uint32_t length = 0;
    mf_fractal_source(context_, nullptr, 0, &length);
    std::string source(length + 1, '\0');
    if (mf_fractal_source(context_, source.data(), length + 1, &length) != MF_OK)
        return;
    source.resize(length);

    godot::Ref<godot::Shader> shader;
    shader.instantiate();
    shader->set_code(code.substr(0, from) + begin + "\n" + godot::String::utf8(source.c_str()) + code.substr(to));
    draw_material_->set_shader(shader);
}

void ManifoldWorld::set_fractal(const godot::Ref<ManifoldFractal>& fractal)
{
    if (fractal == fractal_)
        return;
    const godot::Callable callback(this, "_on_fractal_changed");
    if (fractal_.is_valid() && fractal_->is_connected("changed", callback))
        fractal_->disconnect("changed", callback);
    fractal_ = fractal;
    if (fractal_.is_valid())
        fractal_->connect("changed", callback);
    world_ = fractal_.is_null() ? -1 : kCustomWorld;
    apply_fractal(true);
}

void ManifoldWorld::set_world(int world)
{
    world = std::clamp(world, kPlanetMandelboxWorld, static_cast<int>(MF_FRACTAL_PRESET_COUNT) - 1);
    if (!context_ || world == world_ || world == kCustomWorld)
        return;
    mf_planet_params planet{};
    mf_get_planet_params(context_, &planet);
    if (world == kPlanetMandelboxWorld)
        set_fractal(planet_mandelbox(planet.radius));
    else
        set_fractal(world < 0 ? godot::Ref<ManifoldFractal>() : ManifoldFractal::from_preset(world, planet.radius));
    world_ = world;
    notify_property_list_changed(); // so the inspector shows the new fractal
}

// Hands the fractal (or the planet) to Manifold and redraws. On a new world
// the carves go and the mesh is rebuilt in place, so nothing stands on the
// old world's mesh; an edit keeps them and remeshes in the background.
void ManifoldWorld::apply_fractal(bool clear_carves)
{
    if (!context_)
        return;
    collect_finished_job(true); // its clone has the old world
    mf_result result = MF_OK;
    if (fractal_.is_null()) {
        result = mf_set_fractal(context_, nullptr, nullptr, 0);
    } else {
        mf_planet_params planet{};
        mf_get_planet_params(context_, &planet);
        mf_fractal_params params{};
        std::vector<mf_fold> steps;
        fractal_->to_manifold(planet.center, params, steps);
        result = mf_set_fractal(context_, &params, steps.data(), static_cast<uint32_t>(steps.size()));
    }
    if (result != MF_OK) {
        godot::UtilityFunctions::push_warning(
            "ManifoldWorld: Manifold rejected the fractal, so the world is unchanged. It needs at least one shape, "
            "at most 64 steps, every fold's values in range (see mf_fold_op in manifold.h), and region "
            "transitions narrow enough for the region size, jitter and warp (see mf_region_params).");
        return;
    }
    if (clear_carves) {
        mf_carve_clear(context_);
        has_mesh_ = false;
    }
    drop_bake();
    dirty_ = true;
    if (is_node_ready()) {
        specialise_raymarch_shader();
        update_raymarch_material();
    }
}

void ManifoldWorld::on_fractal_changed()
{
    if (fractal_pending_)
        return;
    fractal_pending_ = true;
    callable_mp(this, &ManifoldWorld::apply_pending_fractal).call_deferred();
}

void ManifoldWorld::apply_pending_fractal()
{
    fractal_pending_ = false;
    apply_fractal(false);
}

float ManifoldWorld::outer_radius() const
{
    mf_fractal_view fractal{};
    mf_planet_params planet{};
    if (context_) {
        mf_get_fractal(context_, &fractal);
        mf_get_planet_params(context_, &planet);
    }
    const float ground = planet.radius + planet.amplitude;
    if (!fractal.step_count)
        return ground;
    // How far from the planet's centre the fractal's bound reaches (every
    // region's copy's, with regions). An unbounded fractal reaches anywhere;
    // settle for the planet's ground.
    const mf_fractal_params& fp = fractal.params;
    const Vector3 offset(fp.center[0] - planet.center[0], fp.center[1] - planet.center[1],
                         fp.center[2] - planet.center[2]);
    const float largest = fp.regions.enabled ? std::exp2(fp.regions.scale_range) : 1.0f;
    const float bound = fp.bound_radius > 0.0f ? offset.length() + fp.bound_radius * largest : ground;
    if (fp.regions.enabled && fp.combine != MF_COMBINE_SUBTRACT && fp.combine != MF_COMBINE_INTERSECT)
        return std::max(ground, bound) + fp.blend; // some regions may be planet alone
    switch (fp.combine) {
    case MF_COMBINE_UNION: return std::max(ground, bound) + fp.blend;
    case MF_COMBINE_SUBTRACT: return ground;
    case MF_COMBINE_INTERSECT: return std::min(ground, bound);
    default: return bound;
    }
}

void ManifoldWorld::_physics_process(double)
{
    if (godot::Engine::get_singleton()->is_editor_hint())
        return;
    if (auto* viewer = Object::cast_to<godot::Node3D>(get_node_or_null(viewer_path_))) {
        update_region(viewer->get_global_position());
        update_bake(viewer->get_global_position());
    }
}

int ManifoldWorld::get_api_version() const
{
    return static_cast<int>(mf_api_version());
}

void ManifoldWorld::update_region(const Vector3& position)
{
    if (!context_ || !mesh_instance_)
        return;
    collect_finished_job(false);
    const Vector3 local = to_local(position);
    if (!dirty_ && has_mesh_ && local.distance_to(region_center_) <= cell_size_ * float(cells_) * 0.25f)
        return;

    if (!has_mesh_) {
        // Nothing to stand on yet: build the first mesh in place, so physics
        // has ground under the player from the first frame.
        collect_finished_job(true);
        std::unique_ptr<MeshJob> job = make_job(local);
        if (job) {
            dirty_ = false;
            run_job(*job);
            install_job(*job);
        }
        return;
    }
    if (task_id_ >= 0)
        return; // one remesh at a time; this one is re-checked when it lands

    job_ = make_job(local);
    if (!job_)
        return;
    dirty_ = false; // the clone holds the carves up to now; later ones set dirty_ again
    task_id_ = godot::WorkerThreadPool::get_singleton()->add_task(
        callable_mp(this, &ManifoldWorld::run_pending_job), false, "Manifold remesh");
}

std::unique_ptr<ManifoldWorld::MeshJob> ManifoldWorld::make_job(const Vector3& center) const
{
    auto job = std::make_unique<MeshJob>();
    if (mf_clone(context_, &job->context) != MF_OK) {
        godot::UtilityFunctions::push_error("ManifoldWorld: mf_clone failed");
        return nullptr;
    }
    const float extent = cell_size_ * float(cells_);
    const float snap = cell_size_ * kSnapCells;
    for (int a = 0; a < 3; ++a)
        job->params.origin[a] = std::floor((center[a] - 0.5f * extent) / snap) * snap;
    job->params.cell_size = cell_size_;
    job->params.cells[0] = job->params.cells[1] = job->params.cells[2] = static_cast<uint32_t>(cells_);
    job->params.interior_spacing = static_cast<uint32_t>(interior_spacing_);
    job->params.detail = mesh_detail_ * cell_size_;
    job->center = center;
    return job;
}

// Meshes the job's clone and converts the result to Godot arrays. Touches
// nothing but the job, so it can run on any thread.
void ManifoldWorld::run_job(MeshJob& job)
{
    const auto start = std::chrono::steady_clock::now();
    mf_mesh* mesh = nullptr;
    mf_mesh_data data{};
    job.ok = mf_mesh_region(job.context, &job.params, &mesh) == MF_OK && mf_mesh_get(mesh, &data) == MF_OK;
    if (job.ok) {
        job.vertices.resize(data.vertex_count);
        job.normals.resize(data.vertex_count);
        job.indices.resize(data.index_count);
        job.faces.resize(data.index_count);
        Vector3* vertices = job.vertices.ptrw();
        Vector3* normals = job.normals.ptrw();
        int32_t* indices = job.indices.ptrw();
        Vector3* faces = job.faces.ptrw();
        for (uint32_t i = 0; i < data.vertex_count; ++i) {
            const float* p = data.positions + 3 * i;
            const float* n = data.normals + 3 * i;
            vertices[i] = Vector3(p[0], p[1], p[2]);
            normals[i] = Vector3(n[0], n[1], n[2]);
        }
        for (uint32_t t = 0; t + 2 < data.index_count; t += 3) {
            for (int c = 0; c < 3; ++c) {
                const uint32_t v = data.indices[t + kGodotWinding[c]];
                indices[t + c] = static_cast<int32_t>(v);
                faces[t + c] = vertices[v];
            }
        }
    }
    mf_mesh_destroy(mesh);
    job.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
}

void ManifoldWorld::run_pending_job()
{
    run_job(*job_);
}

void ManifoldWorld::collect_finished_job(bool wait)
{
    if (task_id_ < 0)
        return;
    auto* pool = godot::WorkerThreadPool::get_singleton();
    if (!wait && !pool->is_task_completed(task_id_))
        return;
    pool->wait_for_task_completion(task_id_); // also releases the task
    task_id_ = -1;
    if (mesh_instance_ && job_)
        install_job(*job_);
    job_.reset();
}

// Starts a bake around position when regions are on and the viewer has gone
// a quarter of the grid from the last one's centre (or the world changed).
void ManifoldWorld::update_bake(const Vector3& position)
{
    collect_finished_bake(false);
    if (!context_ || draw_material_.is_null() || bake_task_id_ >= 0)
        return;
    mf_fractal_view fractal{};
    mf_get_fractal(context_, &fractal);
    if (!fractal.step_count || !fractal.params.regions.enabled)
        return;
    const float voxel = fractal.params.regions.size / kBakeVoxelsPerRegion;
    const float extent = voxel * float(kBakeVoxels);
    const Vector3 local = to_local(position);
    if (bake_texture_.is_valid() && local.distance_to(bake_center_) <= 0.25f * extent)
        return;
    auto job = std::make_unique<BakeJob>();
    if (mf_clone(context_, &job->context) != MF_OK) {
        godot::UtilityFunctions::push_error("ManifoldWorld: mf_clone failed");
        return;
    }
    for (int a = 0; a < 3; ++a) {
        job->origin[a] = std::floor((local[a] - 0.5f * extent) / voxel) * voxel;
        job->dims[a] = kBakeVoxels;
    }
    job->voxel = voxel;
    job->generation = bake_generation_;
    job->texels.resize(size_t(kBakeVoxels) * kBakeVoxels * kBakeVoxels * 4);
    bake_center_ = local;
    bake_job_ = std::move(job);
    bake_task_id_ = godot::WorkerThreadPool::get_singleton()->add_group_task(
        callable_mp(this, &ManifoldWorld::run_bake_slice), int(kBakeVoxels), -1, false, "Manifold region bake");
}

void ManifoldWorld::run_bake_slice(uint32_t z)
{
    BakeJob& job = *bake_job_;
    float* out = job.texels.data() + size_t(z) * job.dims[0] * job.dims[1] * 4;
    if (mf_bake_regions(job.context, job.origin, job.voxel, job.dims, z, z + 1, out) != MF_OK)
        job.ok = false;
}

// Hands a finished bake to the shader, unless the world changed meanwhile.
void ManifoldWorld::collect_finished_bake(bool wait)
{
    if (bake_task_id_ < 0)
        return;
    auto* pool = godot::WorkerThreadPool::get_singleton();
    if (!wait && !pool->is_group_task_completed(bake_task_id_))
        return;
    pool->wait_for_group_task_completion(bake_task_id_);
    bake_task_id_ = -1;
    const std::unique_ptr<BakeJob> job = std::move(bake_job_);
    if (!job->ok) {
        godot::UtilityFunctions::push_error("ManifoldWorld: mf_bake_regions failed");
        return;
    }
    if (job->generation != bake_generation_ || draw_material_.is_null())
        return;
    const int w = int(job->dims[0]);
    const int h = int(job->dims[1]);
    const size_t slice = size_t(w) * h * 4;
    godot::TypedArray<godot::Image> slices;
    for (uint32_t z = 0; z < job->dims[2]; ++z) {
        godot::PackedByteArray bytes;
        bytes.resize(int64_t(slice * sizeof(float)));
        std::memcpy(bytes.ptrw(), job->texels.data() + z * slice, slice * sizeof(float));
        slices.push_back(godot::Image::create_from_data(w, h, false, godot::Image::FORMAT_RGBAF, bytes));
    }
    godot::Ref<godot::ImageTexture3D> texture;
    texture.instantiate();
    if (texture->create(godot::Image::FORMAT_RGBAF, w, h, int(job->dims[2]), false, slices) != godot::OK) {
        godot::UtilityFunctions::push_error("ManifoldWorld: couldn't make the region bake texture");
        return;
    }
    bake_texture_ = texture;
    std::memcpy(bake_origin_, job->origin, sizeof(bake_origin_));
    bake_voxel_ = job->voxel;
    apply_bake();
}

void ManifoldWorld::drop_bake()
{
    ++bake_generation_;
    bake_texture_.unref();
    apply_bake();
}

void ManifoldWorld::apply_bake()
{
    if (draw_material_.is_null())
        return;
    auto& m = *draw_material_.ptr();
    m.set_shader_parameter("region_bake_on", bake_texture_.is_valid());
    if (bake_texture_.is_null())
        return;
    m.set_shader_parameter("region_bake", bake_texture_);
    m.set_shader_parameter("region_bake_origin", Vector3(bake_origin_[0], bake_origin_[1], bake_origin_[2]));
    m.set_shader_parameter("region_bake_voxel", bake_voxel_);
    m.set_shader_parameter("region_bake_voxels", int64_t(kBakeVoxels));
}

// Hands a finished mesh to the renderer and to physics. Main thread only.
void ManifoldWorld::install_job(const MeshJob& job)
{
    if (!job.ok) {
        godot::UtilityFunctions::push_error("ManifoldWorld: mf_mesh_region failed");
        return;
    }
    const uint64_t start = godot::Time::get_singleton()->get_ticks_usec();
    if (job.indices.is_empty()) {
        mesh_instance_->set_mesh(nullptr);
        shape_->set_disabled(true);
    } else {
        godot::Array arrays;
        arrays.resize(godot::Mesh::ARRAY_MAX);
        arrays[godot::Mesh::ARRAY_VERTEX] = job.vertices;
        arrays[godot::Mesh::ARRAY_NORMAL] = job.normals;
        arrays[godot::Mesh::ARRAY_INDEX] = job.indices;
        godot::Ref<godot::ArrayMesh> array_mesh;
        array_mesh.instantiate();
        array_mesh->add_surface_from_arrays(godot::Mesh::PRIMITIVE_TRIANGLES, arrays);
        if (material_.is_valid())
            array_mesh->surface_set_material(0, material_);
        mesh_instance_->set_mesh(array_mesh);

        godot::Ref<godot::ConcavePolygonShape3D> collision;
        collision.instantiate();
        collision->set_faces(job.faces);
        shape_->set_shape(collision);
        shape_->set_disabled(false);
    }
    region_center_ = job.center;
    has_mesh_ = true;
    last_mesh_ms_ = job.ms;
    last_install_ms_ = float(godot::Time::get_singleton()->get_ticks_usec() - start) * 0.001f;
}

bool ManifoldWorld::carve_ray(const Vector3& from, const Vector3& direction, float max_distance, float radius,
                              bool add)
{
    const float t = raycast(from, direction, max_distance);
    if (t < 0.0f)
        return false;
    const Vector3 hit = to_local(from + direction.normalized() * t);
    const mf_carve carve = {{hit.x, hit.y, hit.z}, radius, uint32_t(add ? MF_CARVE_ADD : MF_CARVE_SUBTRACT)};
    if (mf_carve_add(context_, &carve) != MF_OK)
        return false;
    dirty_ = true;
    update_raymarch_material();
    return true;
}

float ManifoldWorld::raycast(const Vector3& from, const Vector3& direction, float max_distance) const
{
    if (!context_)
        return -1.0f;
    const Vector3 o = to_local(from);
    const Vector3 d = to_local(from + direction.normalized()) - o;
    const float origin[3] = {o.x, o.y, o.z};
    const float dir[3] = {d.x, d.y, d.z};
    float t = 0.0f;
    return mf_raycast(context_, origin, dir, max_distance, &t) ? t : -1.0f;
}

Vector3 ManifoldWorld::planet_center() const
{
    mf_planet_params planet{};
    if (context_)
        mf_get_planet_params(context_, &planet);
    return Vector3(planet.center[0], planet.center[1], planet.center[2]);
}

Vector3 ManifoldWorld::surface_point(const Vector3& direction) const
{
    if (!context_)
        return Vector3();
    const Vector3 dir = direction.normalized();
    const float outer = outer_radius() + 100.0f;
    const Vector3 above = planet_center() + dir * outer;
    const float origin[3] = {above.x, above.y, above.z};
    const float down[3] = {-dir.x, -dir.y, -dir.z};
    float t = 0.0f;
    mf_raycast(context_, origin, down, 2.0f * outer, &t);
    return to_global(above - dir * t);
}

Vector3 ManifoldWorld::up_at(const Vector3& position) const
{
    const Vector3 local_up = (to_local(position) - planet_center()).normalized();
    return (get_global_transform().basis.xform(local_up)).normalized();
}

void ManifoldWorld::set_cell_size(float size)
{
    cell_size_ = std::fmax(size, 0.05f);
    dirty_ = true;
}

void ManifoldWorld::set_cells(int cells)
{
    cells_ = cells < 8 ? 8 : (cells > 256 ? 256 : cells);
    dirty_ = true;
}

void ManifoldWorld::set_interior_spacing(int spacing)
{
    interior_spacing_ = std::clamp(spacing, 0, 4);
    dirty_ = true;
}

void ManifoldWorld::set_mesh_detail(float cells)
{
    mesh_detail_ = std::max(cells, 0.0f);
    dirty_ = true;
}

void ManifoldWorld::set_draw_detail(float pixels)
{
    draw_detail_ = std::max(pixels, 0.0f);
    update_raymarch_material();
}

void ManifoldWorld::set_ambient_occlusion(float strength)
{
    ambient_occlusion_ = std::clamp(strength, 0.0f, 1.0f);
    update_raymarch_material();
}

void ManifoldWorld::set_step_occlusion(float strength)
{
    step_occlusion_ = std::clamp(strength, 0.0f, 1.0f);
    update_raymarch_material();
}

void ManifoldWorld::set_material_view(int view)
{
    material_view_ = std::clamp(view, 0, 3);
    update_raymarch_material();
}

void ManifoldWorld::set_material(const godot::Ref<godot::Material>& material)
{
    material_ = material;
    dirty_ = true;
}

void ManifoldWorld::set_raymarch_material(const godot::Ref<godot::ShaderMaterial>& material)
{
    raymarch_material_ = material;
    draw_material_ = material.is_valid() ? godot::Ref<godot::ShaderMaterial>(material->duplicate())
                                         : godot::Ref<godot::ShaderMaterial>();
    if (screen_quad_)
        screen_quad_->set_material_override(draw_material_);
    if (is_node_ready()) {
        specialise_raymarch_shader();
        update_raymarch_material();
    }
}

void ManifoldWorld::_bind_methods()
{
    using godot::ClassDB;
    using godot::D_METHOD;
    using godot::PropertyInfo;
    using godot::Variant;

    ClassDB::bind_method(D_METHOD("get_api_version"), &ManifoldWorld::get_api_version);
    ClassDB::bind_method(D_METHOD("update_region", "position"), &ManifoldWorld::update_region);
    ClassDB::bind_method(D_METHOD("carve_ray", "from", "direction", "max_distance", "radius", "add"),
                         &ManifoldWorld::carve_ray, DEFVAL(false));
    ClassDB::bind_method(D_METHOD("raycast", "from", "direction", "max_distance"), &ManifoldWorld::raycast);
    ClassDB::bind_method(D_METHOD("surface_point", "direction"), &ManifoldWorld::surface_point);
    ClassDB::bind_method(D_METHOD("set_world", "world"), &ManifoldWorld::set_world);
    ClassDB::bind_method(D_METHOD("get_world"), &ManifoldWorld::get_world);
    ClassDB::bind_method(D_METHOD("set_fractal", "fractal"), &ManifoldWorld::set_fractal);
    ClassDB::bind_method(D_METHOD("get_fractal"), &ManifoldWorld::get_fractal);
    ClassDB::bind_method(D_METHOD("_on_fractal_changed"), &ManifoldWorld::on_fractal_changed);
    ClassDB::bind_method(D_METHOD("up_at", "position"), &ManifoldWorld::up_at);
    ClassDB::bind_method(D_METHOD("get_last_mesh_ms"), &ManifoldWorld::get_last_mesh_ms);
    ClassDB::bind_method(D_METHOD("get_last_install_ms"), &ManifoldWorld::get_last_install_ms);
    ClassDB::bind_method(D_METHOD("is_remeshing"), &ManifoldWorld::is_remeshing);

    ClassDB::bind_method(D_METHOD("set_viewer_path", "path"), &ManifoldWorld::set_viewer_path);
    ClassDB::bind_method(D_METHOD("get_viewer_path"), &ManifoldWorld::get_viewer_path);
    ClassDB::bind_method(D_METHOD("set_cell_size", "size"), &ManifoldWorld::set_cell_size);
    ClassDB::bind_method(D_METHOD("get_cell_size"), &ManifoldWorld::get_cell_size);
    ClassDB::bind_method(D_METHOD("set_cells", "cells"), &ManifoldWorld::set_cells);
    ClassDB::bind_method(D_METHOD("get_cells"), &ManifoldWorld::get_cells);
    ClassDB::bind_method(D_METHOD("set_interior_spacing", "spacing"), &ManifoldWorld::set_interior_spacing);
    ClassDB::bind_method(D_METHOD("get_interior_spacing"), &ManifoldWorld::get_interior_spacing);
    ClassDB::bind_method(D_METHOD("set_mesh_detail", "cells"), &ManifoldWorld::set_mesh_detail);
    ClassDB::bind_method(D_METHOD("get_mesh_detail"), &ManifoldWorld::get_mesh_detail);
    ClassDB::bind_method(D_METHOD("set_draw_detail", "pixels"), &ManifoldWorld::set_draw_detail);
    ClassDB::bind_method(D_METHOD("get_draw_detail"), &ManifoldWorld::get_draw_detail);
    ClassDB::bind_method(D_METHOD("set_ambient_occlusion", "strength"), &ManifoldWorld::set_ambient_occlusion);
    ClassDB::bind_method(D_METHOD("get_ambient_occlusion"), &ManifoldWorld::get_ambient_occlusion);
    ClassDB::bind_method(D_METHOD("set_step_occlusion", "strength"), &ManifoldWorld::set_step_occlusion);
    ClassDB::bind_method(D_METHOD("get_step_occlusion"), &ManifoldWorld::get_step_occlusion);
    ClassDB::bind_method(D_METHOD("set_material_view", "view"), &ManifoldWorld::set_material_view);
    ClassDB::bind_method(D_METHOD("get_material_view"), &ManifoldWorld::get_material_view);
    ClassDB::bind_method(D_METHOD("set_material", "material"), &ManifoldWorld::set_material);
    ClassDB::bind_method(D_METHOD("get_material"), &ManifoldWorld::get_material);
    ClassDB::bind_method(D_METHOD("set_raymarch_material", "material"), &ManifoldWorld::set_raymarch_material);
    ClassDB::bind_method(D_METHOD("get_raymarch_material"), &ManifoldWorld::get_raymarch_material);

    ADD_PROPERTY(PropertyInfo(Variant::NODE_PATH, "viewer_path", godot::PROPERTY_HINT_NODE_PATH_VALID_TYPES,
                              "Node3D"),
                 "set_viewer_path", "get_viewer_path");
    // A preset picker: `fractal` holds (and saves) what it picks.
    ADD_PROPERTY(PropertyInfo(Variant::INT, "world", godot::PROPERTY_HINT_ENUM,
                              "Custom:-2,Planet:-1,Planet + Mandelbox:-3,Mandelbox:0,Menger sponge:1,Sierpinski tetrahedron:2,Mausoleum:3,"
                              "Tree planet:4,Snow stadium:5,Butterweed hills:6",
                              godot::PROPERTY_USAGE_EDITOR),
                 "set_world", "get_world");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "fractal", godot::PROPERTY_HINT_RESOURCE_TYPE, "ManifoldFractal"),
                 "set_fractal", "get_fractal");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "cell_size", godot::PROPERTY_HINT_RANGE, "0.05,8,0.05"),
                 "set_cell_size", "get_cell_size");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "cells", godot::PROPERTY_HINT_RANGE, "8,256,8"), "set_cells",
                 "get_cells");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "interior_spacing", godot::PROPERTY_HINT_RANGE, "0,4,1"),
                 "set_interior_spacing", "get_interior_spacing");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "mesh_detail", godot::PROPERTY_HINT_RANGE, "0,4,0.1,suffix:cells"),
                 "set_mesh_detail", "get_mesh_detail");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "draw_detail", godot::PROPERTY_HINT_RANGE, "0,8,0.1,suffix:px"),
                 "set_draw_detail", "get_draw_detail");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "ambient_occlusion", godot::PROPERTY_HINT_RANGE, "0,1,0.05"),
                 "set_ambient_occlusion", "get_ambient_occlusion");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "step_occlusion", godot::PROPERTY_HINT_RANGE, "0,1,0.05"),
                 "set_step_occlusion", "get_step_occlusion");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "material_view", godot::PROPERTY_HINT_ENUM,
                              "Materials,Trap axes,Trap radius,Trap depth"),
                 "set_material_view", "get_material_view");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "material", godot::PROPERTY_HINT_RESOURCE_TYPE, "Material"),
                 "set_material", "get_material");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "raymarch_material", godot::PROPERTY_HINT_RESOURCE_TYPE,
                              "ShaderMaterial"),
                 "set_raymarch_material", "get_raymarch_material");
}

} // namespace manifold_godot
