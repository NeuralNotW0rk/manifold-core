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

// Six n x n faces of floats (mf_planet_erosion_view's layout) as a texture
// array, one layer per face; null if Godot won't make it.
godot::Ref<godot::Texture2DArray> face_texture(const float* data, int n)
{
    const size_t face = size_t(n) * size_t(n);
    godot::TypedArray<godot::Image> images;
    for (int f = 0; f < 6; ++f) {
        godot::PackedByteArray bytes;
        bytes.resize(int64_t(face * sizeof(float)));
        std::memcpy(bytes.ptrw(), data + face * size_t(f), face * sizeof(float));
        images.push_back(godot::Image::create_from_data(n, n, false, godot::Image::FORMAT_RF, bytes));
    }
    godot::Ref<godot::Texture2DArray> texture;
    texture.instantiate();
    if (texture->create_from_images(images) != godot::OK) {
        godot::UtilityFunctions::push_error("ManifoldWorld: couldn't make a planet texture array");
        return {};
    }
    return texture;
}

// Six n x n faces of RGBA8 texels as a texture array; null if Godot won't
// make it.
godot::Ref<godot::Texture2DArray> face_texture_rgba8(const uint8_t* data, int n)
{
    const size_t face = size_t(n) * size_t(n) * 4;
    godot::TypedArray<godot::Image> images;
    for (int f = 0; f < 6; ++f) {
        godot::PackedByteArray bytes;
        bytes.resize(int64_t(face));
        std::memcpy(bytes.ptrw(), data + face * size_t(f), face);
        images.push_back(godot::Image::create_from_data(n, n, false, godot::Image::FORMAT_RGBA8, bytes));
    }
    godot::Ref<godot::Texture2DArray> texture;
    texture.instantiate();
    if (texture->create_from_images(images) != godot::OK) {
        godot::UtilityFunctions::push_error("ManifoldWorld: couldn't make a planet texture array");
        return {};
    }
    return texture;
}

// The bake's water as terrain.gdshader draws it, both laid out as the
// offsets are:
//   levels: the water surface, the bake's own (sea, lakes, and rivers
//     bank-full over their beds; see mf_water_kind). A dry texel next to water takes its
//     level (a lake's highest, else a river's lowest), so the surface is
//     flat across the bank and the bank lands where the exact ground
//     crosses it. Other dry texels sit far under the ground.
//   flow: RGBA8, the way the water runs as the face's (s, t) axes mapped
//     from [-1, 1] (rg), its speed over kMaxFlowSpeed (b), and 1 where it's
//     a river, 0 where it's still (a).
// Empty if the bake has no water. Slow (the planet's height at every
// texel): run it off the main thread.
constexpr float kMaxFlowSpeed = 4.0f; // m/s, terrain.gdshader's kMaxFlowSpeed

WaterDrawing water_for_drawing(const mf_context* ctx)
{
    mf_planet_erosion_view view{};
    if (mf_get_planet_erosion(ctx, &view) != MF_OK || !view.water_levels)
        return {};
    mf_planet_params planet{};
    mf_get_planet_params(ctx, &planet);
    // The faces as sdeCubeFace has them: direction = normal + s * u + t * v.
    static const float kBasis[6][3][3] = {
        {{1, 0, 0}, {0, 0, -1}, {0, 1, 0}}, {{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}},
        {{0, 1, 0}, {1, 0, 0}, {0, 0, -1}}, {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}},
        {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}},  {{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}},
    };
    constexpr float kDry = -1.0e4f;
    const int n = int(view.resolution);
    const size_t face = size_t(n) * size_t(n);
    std::vector<float> tangents(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i)
        tangents[size_t(i)] = std::tan(((float(i) + 0.5f) * 2.0f / float(n) - 1.0f) * 0.785398163f);
    // Unit direction through texel index g (any face).
    const auto direction = [&](size_t g, float out[3]) {
        const auto& b = kBasis[g / face];
        const size_t x = g % size_t(n), y = (g % face) / size_t(n);
        float len = 0.0f;
        for (int k = 0; k < 3; ++k) {
            out[k] = b[0][k] + b[1][k] * tangents[x] + b[2][k] * tangents[y];
            len += out[k] * out[k];
        }
        len = std::sqrt(len);
        for (int k = 0; k < 3; ++k)
            out[k] /= len;
    };

    WaterDrawing drawing;
    drawing.levels.assign(face * 6, kDry);
    drawing.flow.assign(face * 6 * 4, 0);
    std::vector<float> dirs(face * 3), ground(face);
    std::vector<uint8_t> kind(face); // here: 0 dry, 1 still, 2 river
    for (int f = 0; f < 6; ++f) {
        const auto& b = kBasis[f];
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x)
                for (int k = 0; k < 3; ++k)
                    dirs[(size_t(y) * size_t(n) + size_t(x)) * 3 + size_t(k)] =
                        b[0][k] + b[1][k] * tangents[size_t(x)] + b[2][k] * tangents[size_t(y)];
        if (mf_planet_heights(ctx, dirs.data(), uint32_t(face), ground.data()) != MF_OK)
            return {};
        const size_t base = face * size_t(f);
        const float* level = view.water_levels + base;
        float* drawn = drawing.levels.data() + base;
        uint8_t* flow = drawing.flow.data() + base * 4;
        for (size_t i = 0; i < face; ++i) {
            const uint8_t k = view.water_kinds ? view.water_kinds[base + i] : uint8_t(MF_WATER_NONE);
            const bool still = view.water_kinds ? (k == MF_WATER_SEA || k == MF_WATER_LAKE)
                                                : level[i] > ground[i] + 1.0e-3f;
            if (still) {
                kind[i] = 1;
                drawn[i] = level[i];
            } else if (k == MF_WATER_RIVER && view.drainage && view.drains_to) {
                kind[i] = 2;
                const float depth = std::max(level[i] - ground[i], 0.05f);
                drawn[i] = level[i];
                // Which way it runs and how fast (Manning's formula, n ~ 0.035):
                // where it drains, or for a texel joining a diagonal step
                // (which drains elsewhere), the lowest water beside it.
                uint32_t to = view.drains_to[base + i];
                if (to == UINT32_MAX || view.water_kinds[to] == MF_WATER_NONE) {
                    const size_t x = i % size_t(n), y = i / size_t(n);
                    float lowest = level[i];
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx) {
                            const long long nx = (long long)x + dx, ny = (long long)y + dy;
                            if (nx < 0 || ny < 0 || nx >= n || ny >= n)
                                continue;
                            const size_t j = base + size_t(ny) * size_t(n) + size_t(nx);
                            if (view.water_kinds[j] != MF_WATER_NONE && view.water_levels[j] < lowest) {
                                lowest = view.water_levels[j];
                                to = uint32_t(j);
                            }
                        }
                }
                float s = 0.0f, t = 0.0f, speed = 0.0f;
                if (to != UINT32_MAX) {
                    float a[3], c[3];
                    direction(base + i, a);
                    direction(to, c);
                    const float d[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
                    s = d[0] * b[1][0] + d[1] * b[1][1] + d[2] * b[1][2];
                    t = d[0] * b[2][0] + d[1] * b[2][1] + d[2] * b[2][2];
                    const float len = std::sqrt(s * s + t * t);
                    if (len > 0.0f) {
                        s /= len;
                        t /= len;
                    }
                    const float run = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) * planet.radius;
                    const float slope = std::max((level[i] - view.water_levels[to]) / std::max(run, 1.0e-3f), 1.0e-4f);
                    speed = std::clamp(30.0f * std::pow(depth, 0.667f) * std::sqrt(slope), 0.1f, kMaxFlowSpeed);
                }
                flow[i * 4 + 0] = uint8_t(std::lround((s * 0.5f + 0.5f) * 255.0f));
                flow[i * 4 + 1] = uint8_t(std::lround((t * 0.5f + 0.5f) * 255.0f));
                flow[i * 4 + 2] = uint8_t(std::lround(speed / kMaxFlowSpeed * 255.0f));
                flow[i * 4 + 3] = 255;
            } else {
                kind[i] = 0;
            }
        }
        // Banks: dry texels take the level (and flow) of the water beside them.
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const size_t i = size_t(y) * size_t(n) + size_t(x);
                if (kind[i] != 0)
                    continue;
                float lake = kDry, river = -kDry;
                size_t from = i;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = x + dx, ny = y + dy;
                        if (nx < 0 || ny < 0 || nx >= n || ny >= n)
                            continue;
                        const size_t j = size_t(ny) * size_t(n) + size_t(nx);
                        if (kind[j] == 1)
                            lake = std::max(lake, drawn[j]);
                        else if (kind[j] == 2 && drawn[j] < river) {
                            river = drawn[j];
                            from = j;
                        }
                    }
                if (lake > kDry) {
                    drawn[i] = lake;
                } else if (from != i) {
                    drawn[i] = river;
                    std::memcpy(flow + i * 4, flow + from * 4, 4);
                }
            }
    }
    return drawing;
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
    mf_default_planet_params(&planet_);
    mf_default_landscape_params(&erosion_landscape_);
    if (mf_create(&planet_, &context_) != MF_OK)
        godot::UtilityFunctions::push_error("ManifoldWorld: mf_create failed");
}

ManifoldWorld::~ManifoldWorld()
{
    collect_finished_job(true); // a worker may still be meshing a clone
    collect_erosion(true);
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
    if (erosion_)
        schedule_erosion();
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

    // Built once per bake (upload_erosion); carves don't touch it.
    m.set_shader_parameter("planet_erosion", erosion_texture_);
    m.set_shader_parameter("planet_erosion_size",
                           erosion_texture_.is_valid() ? static_cast<int64_t>(erosion_texture_->get_width()) : 0);
    m.set_shader_parameter("planet_water", water_texture_);
    m.set_shader_parameter("planet_water_flow", water_flow_texture_);
    m.set_shader_parameter("planet_water_size",
                           water_texture_.is_valid() ? static_cast<int64_t>(water_texture_->get_width()) : 0);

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
    m.set_shader_parameter("fractal_region_anchor", static_cast<int64_t>(rp.anchor));
    m.set_shader_parameter("fractal_region_rotation", rp.rotation);
    m.set_shader_parameter("fractal_region_scale_range", rp.scale_range);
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
        ++world_version_;
    } else {
        mf_planet_params planet{};
        mf_get_planet_params(context_, &planet);
        mf_fractal_params params{};
        std::vector<mf_fold> steps;
        fractal_->to_manifold(planet.center, params, steps);
        result = mf_set_fractal(context_, &params, steps.data(), static_cast<uint32_t>(steps.size()));
        ++world_version_;
    }
    if (result != MF_OK) {
        godot::UtilityFunctions::push_warning(
            "ManifoldWorld: Manifold rejected the fractal, so the world is unchanged. It needs at least one shape, "
            "at most 64 steps, every fold's values in range (see mf_fold_op in manifold.h), and region "
            "transitions narrow enough for the region size and jitter (see mf_region_params).");
        return;
    }
    if (clear_carves) {
        mf_carve_clear(context_);
        ++world_version_;
        has_mesh_ = false;
    }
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
    if (auto* viewer = Object::cast_to<godot::Node3D>(get_node_or_null(viewer_path_)))
        update_region(viewer->get_global_position());
}

mf_context* ManifoldWorld::clone_context() const
{
    mf_context* clone = nullptr;
    if (!context_ || mf_clone(context_, &clone) != MF_OK)
        return nullptr;
    return clone;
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
    ++world_version_;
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

godot::Dictionary ManifoldWorld::planet_drainage(float spacing, float jitter, int seed) const
{
    godot::Dictionary out;
    if (!context_)
        return out;
    mf_drainage_params params{};
    mf_default_drainage_params(&params);
    params.spacing = spacing;
    params.jitter = jitter;
    params.seed = uint32_t(seed);
    params.sea_level = erosion_sea_level_;
    params.standing_water = erosion_standing_water_ ? 1u : 0u;
    const auto began = std::chrono::steady_clock::now();
    mf_drainage* drainage = nullptr;
    if (mf_planet_drainage(context_, &params, &drainage) != MF_OK) {
        godot::UtilityFunctions::push_warning("ManifoldWorld: mf_planet_drainage rejected spacing ", spacing,
                                              " / jitter ", jitter, " (see mf_drainage_params in manifold.h).");
        return out;
    }
    mf_drainage_view v{};
    mf_drainage_get(drainage, &v);
    out = drainage_dictionary(v);
    mf_drainage_destroy(drainage);
    out["ms"] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    return out;
}

godot::Dictionary ManifoldWorld::drainage_dictionary(const mf_drainage_view& v) const
{
    godot::Dictionary out;
    mf_planet_params planet{};
    mf_get_planet_params(context_, &planet);
    const Vector3 center(planet.center[0], planet.center[1], planet.center[2]);
    const int64_t n = v.node_count;
    // Drawn on the ground as it is now, not as the network sees it.
    std::vector<float> ground_heights(size_t(n), 0.0f);
    mf_planet_heights(context_, v.directions, v.node_count, ground_heights.data());
    godot::PackedVector3Array ground;
    godot::PackedFloat32Array heights, initial, levels, drained, areas;
    godot::PackedInt32Array drains_to;
    ground.resize(n);
    heights.resize(n);
    initial.resize(n);
    levels.resize(n);
    drained.resize(n);
    areas.resize(n);
    drains_to.resize(n);
    for (int64_t i = 0; i < n; ++i) {
        const float* d = v.directions + 3 * i;
        ground.set(i, center + Vector3(d[0], d[1], d[2]) * (planet.radius + ground_heights[size_t(i)]));
        heights.set(i, v.heights[i]);
        initial.set(i, v.initial_heights[i]);
        levels.set(i, v.water_levels[i]);
        drained.set(i, v.drainage[i]);
        areas.set(i, v.areas[i]);
        drains_to.set(i, v.drains_to[i] == UINT32_MAX ? -1 : int32_t(v.drains_to[i]));
    }
    out["ground"] = ground;
    out["heights"] = heights;
    out["initial_heights"] = initial;
    out["water_levels"] = levels;
    out["drains_to"] = drains_to;
    out["drainage"] = drained;
    out["areas"] = areas;
    godot::PackedInt32Array triangles;
    triangles.resize(int64_t(v.triangle_count) * 3);
    for (int64_t i = 0; i < triangles.size(); ++i)
        triangles.set(i, int32_t(v.triangles[i]));
    out["triangles"] = triangles;
    out["center"] = center;
    out["spacing"] = v.spacing;
    out["ms"] = 0.0;
    return out;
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

void ManifoldWorld::schedule_erosion(bool full_only)
{
    if (!context_ || !is_node_ready())
        return; // _ready bakes
    if (erosion_task_ >= 0) {
        erosion_pending_ = true; // finish_erosion starts the next
        return;
    }
    if (!erosion_) {
        mf_planet_erosion_view view{};
        mf_get_planet_erosion(context_, &view);
        if (view.resolution == 0)
            return;
        mf_clear_planet_erosion(context_);
        landscape_.clear();
        erosion_preview_shown_ = false;
        upload_erosion({});
        ++world_version_;
        dirty_ = true;
        has_mesh_ = false;
        update_raymarch_material();
        return;
    }
    auto job = std::make_unique<ErosionJob>();
    if (mf_clone(context_, &job->context) != MF_OK) {
        godot::UtilityFunctions::push_error("ManifoldWorld: mf_clone failed");
        return;
    }
    mf_default_planet_erosion_params(&job->params);
    job->preview = !full_only && erosion_preview_resolution_ > 0 && erosion_preview_resolution_ < erosion_resolution_;
    const uint32_t n = uint32_t(job->preview ? erosion_preview_resolution_ : erosion_resolution_);
    job->params.resolution = n;
    job->params.droplets.droplets = uint32_t(std::fmin(double(erosion_droplets_) * 6.0 * n * n, 4.0e9));
    job->params.droplets.seed = uint32_t(erosion_seed_);
    job->params.thermal.talus = erosion_talus_;
    job->params.sea_level = erosion_sea_level_;
    job->params.outlet_incision = erosion_outlet_incision_;
    job->params.stream_power = erosion_stream_power_;
    job->params.river_area = erosion_river_area_;
    job->params.river_depth = erosion_river_depth_;
    job->params.standing_water = erosion_standing_water_ ? 1u : 0u;
    job->params.smoothing = uint32_t(erosion_smoothing_);
    job->params.band_limit = erosion_band_limit_ ? 1u : 0u;
    job->params.landscape = erosion_landscape_;
    erosion_job_ = std::move(job);
    erosion_task_ = godot::WorkerThreadPool::get_singleton()->add_task(
        callable_mp(this, &ManifoldWorld::run_erosion_job), false, "Manifold erosion");
}

// Worker thread: touches nothing but the job, then hands back to the main thread.
void ManifoldWorld::run_erosion_job()
{
    ErosionJob& job = *erosion_job_;
    const auto start = std::chrono::steady_clock::now();
    job.ok = mf_erode_planet(job.context, &job.params) == MF_OK;
    if (job.ok) {
        const auto baked = std::chrono::steady_clock::now();
        job.water = water_for_drawing(job.context);
        job.water_ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - baked).count();
    }
    job.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
    callable_mp(this, &ManifoldWorld::finish_erosion).call_deferred();
}

void ManifoldWorld::collect_erosion(bool wait)
{
    if (erosion_task_ < 0)
        return;
    auto* pool = godot::WorkerThreadPool::get_singleton();
    if (!wait && !pool->is_task_completed(erosion_task_))
        return;
    pool->wait_for_task_completion(erosion_task_);
    erosion_task_ = -1;
}

void ManifoldWorld::finish_erosion()
{
    if (erosion_task_ < 0 || !erosion_job_)
        return;
    collect_erosion(true);
    std::unique_ptr<ErosionJob> job = std::move(erosion_job_);
    if (erosion_pending_) {
        // Settings changed under it: drop it and bake what's asked for now.
        erosion_pending_ = false;
        schedule_erosion();
        return;
    }
    if (!erosion_)
        return; // turned off mid-bake (schedule_erosion cleared the world then)
    if (!job->ok) {
        godot::UtilityFunctions::push_error("ManifoldWorld: mf_erode_planet failed");
        return;
    }
    mf_planet_erosion_view view{};
    mf_get_planet_erosion(job->context, &view);
    if (mf_set_planet_erosion(context_, view.resolution, view.offsets) != MF_OK
        || (view.water_levels && mf_set_planet_water(context_, view.resolution, view.water_levels) != MF_OK)) {
        godot::UtilityFunctions::push_error("ManifoldWorld: mf_set_planet_erosion failed");
        return;
    }
    const auto installing = std::chrono::steady_clock::now();
    last_erosion_ms_ = job->ms;
    mf_drainage_view landscape{};
    mf_get_planet_landscape(job->context, &landscape);
    landscape_ = landscape.node_count ? drainage_dictionary(landscape) : godot::Dictionary();
    upload_erosion(job->water);
    // Where the time went, so slow stages show (mf_planet_erosion_timing).
    mf_planet_erosion_timing t{};
    mf_get_planet_erosion_timing(job->context, &t);
    const float install_ms =
        std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - installing).count();
    erosion_preview_shown_ = job->preview;
    godot::UtilityFunctions::print(godot::String("Manifold erosion{12}: {0}^2 texels per face in {1} ms: noise {2}, "
                                                 "landscape {3} + blend {4}, floods {5}, stream power {6}, "
                                                 "droplets {7}, slumping {8}, finish {9}; water for drawing {10}, "
                                                 "install {11} ms")
                                       .format(godot::Array::make(int64_t(view.resolution), int64_t(job->ms),
                                                                  int64_t(t.sample_ms), int64_t(t.landscape_ms),
                                                                  int64_t(t.blend_ms), int64_t(t.flood_ms),
                                                                  int64_t(t.stream_ms), int64_t(t.droplet_ms),
                                                                  int64_t(t.thermal_ms), int64_t(t.finish_ms),
                                                                  int64_t(job->water_ms), int64_t(install_ms),
                                                                  job->preview ? " (preview)" : "")));
    ++world_version_;
    dirty_ = true;
    has_mesh_ = false; // remesh now, not when the viewer next moves
    update_raymarch_material();
    // The full bake, now the preview shows; started first, so whoever hears
    // erosion_baked sees it's under way (is_eroding).
    if (job->preview)
        schedule_erosion(true);
    emit_signal("erosion_baked");
}

void ManifoldWorld::upload_erosion(const WaterDrawing& water)
{
    mf_planet_erosion_view view{};
    if (context_)
        mf_get_planet_erosion(context_, &view);
    if (view.resolution == 0) {
        erosion_texture_.unref();
        water_texture_.unref();
        water_flow_texture_.unref();
        return;
    }
    const int n = int(view.resolution);
    erosion_texture_ = face_texture(view.spline, n); // what the shared code reads
    const size_t texels = size_t(6) * size_t(n) * size_t(n);
    const bool drawn = water.levels.size() == texels && water.flow.size() == texels * 4;
    water_texture_ = drawn ? face_texture(water.levels.data(), n) : godot::Ref<godot::Texture2DArray>();
    water_flow_texture_ = drawn ? face_texture_rgba8(water.flow.data(), n) : godot::Ref<godot::Texture2DArray>();
}

void ManifoldWorld::set_erosion_sea_level(float metres)
{
    erosion_sea_level_ = metres;
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_outlet_incision(float metres)
{
    erosion_outlet_incision_ = std::fmax(metres, 0.0f);
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_stream_power(float strength)
{
    erosion_stream_power_ = std::fmax(strength, 0.0f);
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_river_area(float square_metres)
{
    erosion_river_area_ = std::fmax(square_metres, 1.0f);
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_river_depth(float metres)
{
    erosion_river_depth_ = std::fmax(metres, 0.0f);
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_smoothing(int passes)
{
    erosion_smoothing_ = std::clamp(passes, 0, 16);
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_band_limit(bool on)
{
    erosion_band_limit_ = on;
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_standing_water(bool on)
{
    erosion_standing_water_ = on;
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_landscape_years(float years)
{
    erosion_landscape_.duration = std::fmax(years, 0.0f);
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_landscape_spacing(float metres)
{
    erosion_landscape_.spacing = std::fmax(metres, 1.0f);
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_erodibility(float per_million_years)
{
    erosion_landscape_.erodibility = std::fmax(per_million_years, 0.0f) * 1.0e-6f;
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_diffusivity(float square_metres_a_year)
{
    erosion_landscape_.diffusivity = std::fmax(square_metres_a_year, 0.0f);
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::apply_planet()
{
    if (!context_)
        return;
    collect_finished_job(true); // its clone has the old planet
    if (mf_set_planet_params(context_, &planet_) != MF_OK) {
        godot::UtilityFunctions::push_warning("ManifoldWorld: Manifold rejected the planet parameters (see "
                                              "mf_planet_params in manifold.h), so the planet is unchanged.");
        mf_get_planet_params(context_, &planet_);
        notify_property_list_changed();
        return;
    }
    // New parameters drop the erosion; a bake still running has the old
    // planet, so schedule_erosion has it dropped and bakes again.
    landscape_.clear();
    erosion_preview_shown_ = false;
    upload_erosion({});
    ++world_version_;
    dirty_ = true;
    has_mesh_ = false;
    if (is_node_ready())
        update_raymarch_material();
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_planet_radius(float v)
{
    planet_.radius = std::fmax(v, 1.0f);
    apply_planet();
}

void ManifoldWorld::set_planet_amplitude(float v)
{
    planet_.amplitude = std::fmax(v, 0.0f);
    apply_planet();
}

void ManifoldWorld::set_planet_frequency(float v)
{
    planet_.frequency = std::fmax(v, 1.0e-6f);
    apply_planet();
}

void ManifoldWorld::set_planet_octaves(int v)
{
    planet_.octaves = uint32_t(std::clamp(v, 1, 16));
    apply_planet();
}

void ManifoldWorld::set_planet_seed(int v)
{
    planet_.seed = uint32_t(v);
    apply_planet();
}

void ManifoldWorld::set_erosion(bool enabled)
{
    erosion_ = enabled;
    schedule_erosion();
}

void ManifoldWorld::set_erosion_resolution(int texels)
{
    erosion_resolution_ = std::clamp(texels, 16, 4096);
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_preview_resolution(int texels)
{
    // Only what the next bake does changes; no need to bake again for it.
    erosion_preview_resolution_ = texels <= 0 ? 0 : std::clamp(texels, 16, 4096);
}

void ManifoldWorld::set_erosion_droplets(float per_texel)
{
    erosion_droplets_ = std::fmax(per_texel, 0.0f);
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_seed(int seed)
{
    erosion_seed_ = seed;
    if (erosion_)
        schedule_erosion();
}

void ManifoldWorld::set_erosion_talus(float talus)
{
    erosion_talus_ = std::fmax(talus, 0.0f);
    if (erosion_)
        schedule_erosion();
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
    ClassDB::bind_method(D_METHOD("planet_drainage", "spacing", "jitter", "seed"), &ManifoldWorld::planet_drainage);
    ClassDB::bind_method(D_METHOD("planet_landscape"), &ManifoldWorld::planet_landscape);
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

    ClassDB::bind_method(D_METHOD("set_erosion", "enabled"), &ManifoldWorld::set_erosion);
    ClassDB::bind_method(D_METHOD("get_erosion"), &ManifoldWorld::get_erosion);
    ClassDB::bind_method(D_METHOD("set_erosion_resolution", "texels"), &ManifoldWorld::set_erosion_resolution);
    ClassDB::bind_method(D_METHOD("get_erosion_resolution"), &ManifoldWorld::get_erosion_resolution);
    ClassDB::bind_method(D_METHOD("set_erosion_preview_resolution", "texels"),
                         &ManifoldWorld::set_erosion_preview_resolution);
    ClassDB::bind_method(D_METHOD("get_erosion_preview_resolution"), &ManifoldWorld::get_erosion_preview_resolution);
    ClassDB::bind_method(D_METHOD("is_erosion_preview"), &ManifoldWorld::is_erosion_preview);
    ClassDB::bind_method(D_METHOD("set_erosion_droplets", "per_texel"), &ManifoldWorld::set_erosion_droplets);
    ClassDB::bind_method(D_METHOD("get_erosion_droplets"), &ManifoldWorld::get_erosion_droplets);
    ClassDB::bind_method(D_METHOD("set_erosion_seed", "seed"), &ManifoldWorld::set_erosion_seed);
    ClassDB::bind_method(D_METHOD("get_erosion_seed"), &ManifoldWorld::get_erosion_seed);
    ClassDB::bind_method(D_METHOD("set_erosion_talus", "talus"), &ManifoldWorld::set_erosion_talus);
    ClassDB::bind_method(D_METHOD("get_erosion_talus"), &ManifoldWorld::get_erosion_talus);
    ClassDB::bind_method(D_METHOD("set_erosion_sea_level", "metres"), &ManifoldWorld::set_erosion_sea_level);
    ClassDB::bind_method(D_METHOD("get_erosion_sea_level"), &ManifoldWorld::get_erosion_sea_level);
    ClassDB::bind_method(D_METHOD("set_erosion_outlet_incision", "metres"),
                         &ManifoldWorld::set_erosion_outlet_incision);
    ClassDB::bind_method(D_METHOD("get_erosion_outlet_incision"), &ManifoldWorld::get_erosion_outlet_incision);
    ClassDB::bind_method(D_METHOD("set_erosion_stream_power", "strength"), &ManifoldWorld::set_erosion_stream_power);
    ClassDB::bind_method(D_METHOD("get_erosion_stream_power"), &ManifoldWorld::get_erosion_stream_power);
    ClassDB::bind_method(D_METHOD("set_erosion_river_area", "square_metres"), &ManifoldWorld::set_erosion_river_area);
    ClassDB::bind_method(D_METHOD("get_erosion_river_area"), &ManifoldWorld::get_erosion_river_area);
    ClassDB::bind_method(D_METHOD("set_erosion_river_depth", "metres"), &ManifoldWorld::set_erosion_river_depth);
    ClassDB::bind_method(D_METHOD("get_erosion_river_depth"), &ManifoldWorld::get_erosion_river_depth);
    ClassDB::bind_method(D_METHOD("is_eroding"), &ManifoldWorld::is_eroding);
    ClassDB::bind_method(D_METHOD("get_last_erosion_ms"), &ManifoldWorld::get_last_erosion_ms);
    ClassDB::bind_method(D_METHOD("set_planet_radius", "value"), &ManifoldWorld::set_planet_radius);
    ClassDB::bind_method(D_METHOD("get_planet_radius"), &ManifoldWorld::get_planet_radius);
    ClassDB::bind_method(D_METHOD("set_planet_amplitude", "value"), &ManifoldWorld::set_planet_amplitude);
    ClassDB::bind_method(D_METHOD("get_planet_amplitude"), &ManifoldWorld::get_planet_amplitude);
    ClassDB::bind_method(D_METHOD("set_planet_frequency", "value"), &ManifoldWorld::set_planet_frequency);
    ClassDB::bind_method(D_METHOD("get_planet_frequency"), &ManifoldWorld::get_planet_frequency);
    ClassDB::bind_method(D_METHOD("set_planet_octaves", "value"), &ManifoldWorld::set_planet_octaves);
    ClassDB::bind_method(D_METHOD("get_planet_octaves"), &ManifoldWorld::get_planet_octaves);
    ClassDB::bind_method(D_METHOD("set_planet_seed", "value"), &ManifoldWorld::set_planet_seed);
    ClassDB::bind_method(D_METHOD("get_planet_seed"), &ManifoldWorld::get_planet_seed);
    ADD_GROUP("Planet", "planet_");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "planet_radius", godot::PROPERTY_HINT_RANGE, "100,50000,10,or_greater,suffix:m"),
                 "set_planet_radius", "get_planet_radius");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "planet_amplitude", godot::PROPERTY_HINT_RANGE, "0,5000,1,or_greater,suffix:m"),
                 "set_planet_amplitude", "get_planet_amplitude");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "planet_frequency", godot::PROPERTY_HINT_RANGE, "0.0001,0.05,0.0001,or_greater,suffix:/m"),
                 "set_planet_frequency", "get_planet_frequency");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "planet_octaves", godot::PROPERTY_HINT_RANGE, "1,16,1"),
                 "set_planet_octaves", "get_planet_octaves");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "planet_seed"), "set_planet_seed", "get_planet_seed");

    // The ground moved: anything standing on it may now be inside it.
    ADD_SIGNAL(godot::MethodInfo("erosion_baked"));
    ADD_GROUP("Erosion", "erosion");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "erosion"), "set_erosion", "get_erosion");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "erosion_resolution", godot::PROPERTY_HINT_RANGE,
                              "16,2048,16,suffix:texels"),
                 "set_erosion_resolution", "get_erosion_resolution");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "erosion_preview_resolution", godot::PROPERTY_HINT_RANGE,
                              "0,1024,16,suffix:texels"),
                 "set_erosion_preview_resolution", "get_erosion_preview_resolution");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "erosion_droplets", godot::PROPERTY_HINT_RANGE,
                              "0,8,0.05,suffix:per texel"),
                 "set_erosion_droplets", "get_erosion_droplets");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "erosion_seed"), "set_erosion_seed", "get_erosion_seed");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "erosion_talus", godot::PROPERTY_HINT_RANGE, "0,2,0.01,suffix:m/m"),
                 "set_erosion_talus", "get_erosion_talus");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "erosion_sea_level", godot::PROPERTY_HINT_RANGE,
                              "-10,100,0.5,or_greater,or_less,suffix:m"),
                 "set_erosion_sea_level", "get_erosion_sea_level");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "erosion_outlet_incision", godot::PROPERTY_HINT_RANGE,
                              "0,40,0.5,or_greater,suffix:m"),
                 "set_erosion_outlet_incision", "get_erosion_outlet_incision");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "erosion_stream_power", godot::PROPERTY_HINT_RANGE, "0,10,0.05,or_greater"),
                 "set_erosion_stream_power", "get_erosion_stream_power");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "erosion_river_area", godot::PROPERTY_HINT_RANGE,
                              "1000,5000000,1000,or_greater,suffix:m\u00b2"),
                 "set_erosion_river_area", "get_erosion_river_area");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "erosion_river_depth", godot::PROPERTY_HINT_RANGE,
                              "0,5,0.05,or_greater,suffix:m"),
                 "set_erosion_river_depth", "get_erosion_river_depth");
    ClassDB::bind_method(D_METHOD("set_erosion_smoothing", "passes"), &ManifoldWorld::set_erosion_smoothing);
    ClassDB::bind_method(D_METHOD("get_erosion_smoothing"), &ManifoldWorld::get_erosion_smoothing);
    ClassDB::bind_method(D_METHOD("set_erosion_band_limit", "on"), &ManifoldWorld::set_erosion_band_limit);
    ClassDB::bind_method(D_METHOD("get_erosion_band_limit"), &ManifoldWorld::get_erosion_band_limit);
    ClassDB::bind_method(D_METHOD("set_erosion_standing_water", "on"), &ManifoldWorld::set_erosion_standing_water);
    ClassDB::bind_method(D_METHOD("get_erosion_standing_water"), &ManifoldWorld::get_erosion_standing_water);
    ClassDB::bind_method(D_METHOD("set_erosion_landscape_years", "years"), &ManifoldWorld::set_erosion_landscape_years);
    ClassDB::bind_method(D_METHOD("get_erosion_landscape_years"), &ManifoldWorld::get_erosion_landscape_years);
    ClassDB::bind_method(D_METHOD("set_erosion_landscape_spacing", "metres"), &ManifoldWorld::set_erosion_landscape_spacing);
    ClassDB::bind_method(D_METHOD("get_erosion_landscape_spacing"), &ManifoldWorld::get_erosion_landscape_spacing);
    ClassDB::bind_method(D_METHOD("set_erosion_erodibility", "per_million_years"), &ManifoldWorld::set_erosion_erodibility);
    ClassDB::bind_method(D_METHOD("get_erosion_erodibility"), &ManifoldWorld::get_erosion_erodibility);
    ClassDB::bind_method(D_METHOD("set_erosion_diffusivity", "square_metres_a_year"), &ManifoldWorld::set_erosion_diffusivity);
    ClassDB::bind_method(D_METHOD("get_erosion_diffusivity"), &ManifoldWorld::get_erosion_diffusivity);
    ADD_PROPERTY(PropertyInfo(Variant::INT, "erosion_smoothing", godot::PROPERTY_HINT_RANGE, "0,16,1"),
                 "set_erosion_smoothing", "get_erosion_smoothing");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "erosion_band_limit"), "set_erosion_band_limit",
                 "get_erosion_band_limit");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "erosion_standing_water"), "set_erosion_standing_water",
                 "get_erosion_standing_water");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "erosion_landscape_years", godot::PROPERTY_HINT_RANGE,
                              "0,20000000,10000,or_greater,suffix:yr"),
                 "set_erosion_landscape_years", "get_erosion_landscape_years");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "erosion_landscape_spacing", godot::PROPERTY_HINT_RANGE,
                              "10,500,1,or_greater,suffix:m"),
                 "set_erosion_landscape_spacing", "get_erosion_landscape_spacing");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "erosion_erodibility", godot::PROPERTY_HINT_RANGE,
                              "0,50,0.01,or_greater,suffix:/Myr"),
                 "set_erosion_erodibility", "get_erosion_erodibility");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "erosion_diffusivity", godot::PROPERTY_HINT_RANGE,
                              "0,0.1,0.0001,or_greater,suffix:m²/yr"),
                 "set_erosion_diffusivity", "get_erosion_diffusivity");
}

} // namespace manifold_godot
