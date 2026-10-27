#include "manifold_world.h"

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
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

} // namespace

ManifoldWorld::ManifoldWorld()
{
    if (mf_create(nullptr, &context_) != MF_OK)
        godot::UtilityFunctions::push_error("ManifoldWorld: mf_create failed");
}

ManifoldWorld::~ManifoldWorld()
{
    mf_destroy(context_);
}

void ManifoldWorld::_ready()
{
    if (!context_)
        return;
    godot::UtilityFunctions::print("Manifold API v", get_api_version(), " ready");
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

    // With the raymarcher drawing the planet, the mesh is for physics and only
    // casts shadows, so nearby terrain still shadows itself in Godot's lighting.
    if (raymarch_material_.is_valid())
        mesh_instance_->set_cast_shadows_setting(godot::GeometryInstance3D::SHADOW_CASTING_SETTING_SHADOWS_ONLY);
    update_raymarch_material();
}

void ManifoldWorld::update_raymarch_material()
{
    if (!context_ || raymarch_material_.is_null())
        return;
    mf_planet_params planet{};
    mf_get_planet_params(context_, &planet);
    auto& m = *raymarch_material_.ptr();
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
    int cells_width = 1;
    int carves_width = 1;
    m.set_shader_parameter("carve_cells", float_texture(cells.data(), grid.cell_count, 2, cells_width));
    m.set_shader_parameter("carves",
                           float_texture(reinterpret_cast<const float*>(grid.carves), grid.carve_count, 4, carves_width));
    m.set_shader_parameter("carve_cells_width", cells_width);
    m.set_shader_parameter("carves_width", carves_width);
    m.set_shader_parameter("carve_cell_mask", static_cast<int64_t>(grid.cell_count - 1));
    m.set_shader_parameter("carve_global_count", static_cast<int64_t>(grid.global_count));
    m.set_shader_parameter("carve_listed_count", static_cast<int64_t>(grid.carve_count - grid.global_count));
}

void ManifoldWorld::_physics_process(double)
{
    if (godot::Engine::get_singleton()->is_editor_hint())
        return;
    if (auto* viewer = Object::cast_to<godot::Node3D>(get_node_or_null(viewer_path_)))
        update_region(viewer->get_global_position());
}

int ManifoldWorld::get_api_version() const
{
    return static_cast<int>(mf_api_version());
}

void ManifoldWorld::update_region(const Vector3& position)
{
    if (!context_ || !mesh_instance_)
        return;
    const Vector3 local = to_local(position);
    if (dirty_ || local.distance_to(region_center_) > cell_size_ * float(cells_) * 0.25f)
        remesh(local);
}

void ManifoldWorld::remesh(const Vector3& center)
{
    const uint64_t start = godot::Time::get_singleton()->get_ticks_usec();
    const float extent = cell_size_ * float(cells_);
    const float snap = cell_size_ * kSnapCells;
    mf_mesh_params params{};
    for (int a = 0; a < 3; ++a)
        params.origin[a] = std::floor((center[a] - 0.5f * extent) / snap) * snap;
    params.cell_size = cell_size_;
    params.cells[0] = params.cells[1] = params.cells[2] = static_cast<uint32_t>(cells_);

    mf_mesh* mesh = nullptr;
    mf_mesh_data data{};
    if (mf_mesh_region(context_, &params, &mesh) != MF_OK || mf_mesh_get(mesh, &data) != MF_OK) {
        godot::UtilityFunctions::push_error("ManifoldWorld: mf_mesh_region failed");
        mf_mesh_destroy(mesh);
        return;
    }

    godot::PackedVector3Array vertices;
    godot::PackedVector3Array normals;
    godot::PackedInt32Array indices;
    godot::PackedVector3Array faces; // one entry per triangle corner, for the collision shape
    vertices.resize(data.vertex_count);
    normals.resize(data.vertex_count);
    indices.resize(data.index_count);
    faces.resize(data.index_count);
    for (uint32_t i = 0; i < data.vertex_count; ++i) {
        const float* p = data.positions + 3 * i;
        const float* n = data.normals + 3 * i;
        vertices.set(i, Vector3(p[0], p[1], p[2]));
        normals.set(i, Vector3(n[0], n[1], n[2]));
    }
    for (uint32_t t = 0; t + 2 < data.index_count; t += 3) {
        for (int c = 0; c < 3; ++c) {
            const uint32_t v = data.indices[t + kGodotWinding[c]];
            indices.set(t + c, static_cast<int32_t>(v));
            faces.set(t + c, vertices[v]);
        }
    }
    mf_mesh_destroy(mesh);

    if (data.index_count == 0) {
        mesh_instance_->set_mesh(nullptr);
        shape_->set_disabled(true);
    } else {
        godot::Array arrays;
        arrays.resize(godot::Mesh::ARRAY_MAX);
        arrays[godot::Mesh::ARRAY_VERTEX] = vertices;
        arrays[godot::Mesh::ARRAY_NORMAL] = normals;
        arrays[godot::Mesh::ARRAY_INDEX] = indices;
        godot::Ref<godot::ArrayMesh> array_mesh;
        array_mesh.instantiate();
        array_mesh->add_surface_from_arrays(godot::Mesh::PRIMITIVE_TRIANGLES, arrays);
        if (material_.is_valid())
            array_mesh->surface_set_material(0, material_);
        mesh_instance_->set_mesh(array_mesh);

        godot::Ref<godot::ConcavePolygonShape3D> collision;
        collision.instantiate();
        collision->set_faces(faces);
        shape_->set_shape(collision);
        shape_->set_disabled(false);
    }

    region_center_ = center;
    dirty_ = false;
    last_mesh_ms_ = float(godot::Time::get_singleton()->get_ticks_usec() - start) * 0.001f;
}

bool ManifoldWorld::carve_ray(const Vector3& from, const Vector3& direction, float max_distance, float radius)
{
    const float t = raycast(from, direction, max_distance);
    if (t < 0.0f)
        return false;
    const Vector3 hit = to_local(from + direction.normalized() * t);
    const mf_carve carve = {{hit.x, hit.y, hit.z}, radius};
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
    mf_planet_params planet{};
    mf_get_planet_params(context_, &planet);
    const Vector3 dir = direction.normalized();
    const Vector3 above = planet_center() + dir * (planet.radius + planet.amplitude + 100.0f);
    const float origin[3] = {above.x, above.y, above.z};
    const float down[3] = {-dir.x, -dir.y, -dir.z};
    float t = 0.0f;
    mf_raycast(context_, origin, down, planet.amplitude + 200.0f, &t);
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

void ManifoldWorld::set_material(const godot::Ref<godot::Material>& material)
{
    material_ = material;
    dirty_ = true;
}

void ManifoldWorld::set_raymarch_material(const godot::Ref<godot::ShaderMaterial>& material)
{
    raymarch_material_ = material;
    if (is_node_ready())
        update_raymarch_material();
}

void ManifoldWorld::_bind_methods()
{
    using godot::ClassDB;
    using godot::D_METHOD;
    using godot::PropertyInfo;
    using godot::Variant;

    ClassDB::bind_method(D_METHOD("get_api_version"), &ManifoldWorld::get_api_version);
    ClassDB::bind_method(D_METHOD("update_region", "position"), &ManifoldWorld::update_region);
    ClassDB::bind_method(D_METHOD("carve_ray", "from", "direction", "max_distance", "radius"),
                         &ManifoldWorld::carve_ray);
    ClassDB::bind_method(D_METHOD("raycast", "from", "direction", "max_distance"), &ManifoldWorld::raycast);
    ClassDB::bind_method(D_METHOD("surface_point", "direction"), &ManifoldWorld::surface_point);
    ClassDB::bind_method(D_METHOD("up_at", "position"), &ManifoldWorld::up_at);
    ClassDB::bind_method(D_METHOD("get_last_mesh_ms"), &ManifoldWorld::get_last_mesh_ms);

    ClassDB::bind_method(D_METHOD("set_viewer_path", "path"), &ManifoldWorld::set_viewer_path);
    ClassDB::bind_method(D_METHOD("get_viewer_path"), &ManifoldWorld::get_viewer_path);
    ClassDB::bind_method(D_METHOD("set_cell_size", "size"), &ManifoldWorld::set_cell_size);
    ClassDB::bind_method(D_METHOD("get_cell_size"), &ManifoldWorld::get_cell_size);
    ClassDB::bind_method(D_METHOD("set_cells", "cells"), &ManifoldWorld::set_cells);
    ClassDB::bind_method(D_METHOD("get_cells"), &ManifoldWorld::get_cells);
    ClassDB::bind_method(D_METHOD("set_material", "material"), &ManifoldWorld::set_material);
    ClassDB::bind_method(D_METHOD("get_material"), &ManifoldWorld::get_material);
    ClassDB::bind_method(D_METHOD("set_raymarch_material", "material"), &ManifoldWorld::set_raymarch_material);
    ClassDB::bind_method(D_METHOD("get_raymarch_material"), &ManifoldWorld::get_raymarch_material);

    ADD_PROPERTY(PropertyInfo(Variant::NODE_PATH, "viewer_path", godot::PROPERTY_HINT_NODE_PATH_VALID_TYPES,
                              "Node3D"),
                 "set_viewer_path", "get_viewer_path");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "cell_size", godot::PROPERTY_HINT_RANGE, "0.05,8,0.05"),
                 "set_cell_size", "get_cell_size");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "cells", godot::PROPERTY_HINT_RANGE, "8,256,8"), "set_cells",
                 "get_cells");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "material", godot::PROPERTY_HINT_RESOURCE_TYPE, "Material"),
                 "set_material", "get_material");
    ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "raymarch_material", godot::PROPERTY_HINT_RESOURCE_TYPE,
                              "ShaderMaterial"),
                 "set_raymarch_material", "get_raymarch_material");
}

} // namespace manifold_godot
