#include "manifold_fractal.h"

#include <godot_cpp/core/class_db.hpp>

#include <algorithm>
#include <iterator>

namespace manifold_godot {

using godot::PropertyInfo;
using godot::StringName;
using godot::Variant;
using godot::Vector3;

namespace {

// The inspector's name for each field an op uses (see mf_fold_op).
enum class Field { V, U, K, U0, U1 };

struct Alias {
    uint32_t op;
    const char* name;
    Field field;
    const char* hint; // range hint for floats, else nullptr
};

constexpr const char* kAngle = "-180,180,0.1,radians_as_degrees";
constexpr const char* kPositive = "0.001,10,0.001,or_greater";

constexpr Alias kAliases[] = {
    {MF_FOLD_ABS, "offset", Field::V, nullptr},
    {MF_FOLD_PLANE, "normal", Field::V, nullptr},
    {MF_FOLD_PLANE, "distance", Field::K, "-10,10,0.001,or_less,or_greater"},
    {MF_FOLD_BOX, "half_size", Field::V, nullptr},
    {MF_FOLD_SPHERE, "min_radius", Field::U0, kPositive},
    {MF_FOLD_SPHERE, "fixed_radius", Field::U1, kPositive},
    {MF_FOLD_SCALE_TRANSLATE, "scale", Field::K, "-4,4,0.001,or_less,or_greater"},
    {MF_FOLD_SCALE_TRANSLATE, "offset", Field::V, nullptr},
    {MF_FOLD_SCALE_ORIGIN, "scale", Field::K, "-4,4,0.001,or_less,or_greater"},
    {MF_FOLD_ROTATE_X, "angle", Field::K, kAngle},
    {MF_FOLD_ROTATE_Y, "angle", Field::K, kAngle},
    {MF_FOLD_ROTATE_Z, "angle", Field::K, kAngle},
    {MF_FOLD_REPEAT, "period", Field::V, nullptr},
    {MF_SHAPE_SPHERE, "center", Field::V, nullptr},
    {MF_SHAPE_SPHERE, "radius", Field::K, kPositive},
    {MF_SHAPE_BOX, "center", Field::V, nullptr},
    {MF_SHAPE_BOX, "half_size", Field::U, nullptr},
    {MF_SHAPE_TETRAHEDRON, "center", Field::V, nullptr},
    {MF_SHAPE_TETRAHEDRON, "size", Field::K, kPositive},
};

const Alias* find_alias(uint32_t op, const StringName& name)
{
    for (const Alias& a : kAliases)
        if (a.op == op && name == StringName(a.name))
            return &a;
    return nullptr;
}

// A fold of `op` that mf_set_fractal accepts and that does something visible.
mf_fold default_fold(uint32_t op)
{
    mf_fold f{op, {}, {}, 0.0f};
    switch (op) {
    case MF_FOLD_PLANE: f.v[1] = 1.0f; break;
    case MF_FOLD_BOX: f.v[0] = f.v[1] = f.v[2] = 1.0f; break;
    case MF_FOLD_SPHERE: f.u[0] = 0.5f; f.u[1] = 1.0f; break;
    case MF_FOLD_SCALE_TRANSLATE:
    case MF_FOLD_SCALE_ORIGIN: f.k = 2.0f; break;
    case MF_FOLD_REPEAT: f.v[0] = f.v[1] = f.v[2] = 2.0f; break;
    case MF_SHAPE_BOX: f.u[0] = f.u[1] = f.u[2] = 1.0f; break;
    case MF_SHAPE_SPHERE:
    case MF_SHAPE_TETRAHEDRON: f.k = 1.0f; break;
    default: break;
    }
    return f;
}

} // namespace

void ManifoldFold::set_op(int op)
{
    if (static_cast<uint32_t>(op) == fold_.op)
        return;
    fold_ = default_fold(static_cast<uint32_t>(op));
    notify_property_list_changed(); // the inspector shows different fields per op
    emit_changed();
}

void ManifoldFold::set_v(const Vector3& v)
{
    fold_.v[0] = v.x;
    fold_.v[1] = v.y;
    fold_.v[2] = v.z;
    emit_changed();
}

void ManifoldFold::set_u(const Vector3& u)
{
    fold_.u[0] = u.x;
    fold_.u[1] = u.y;
    fold_.u[2] = u.z;
    emit_changed();
}

void ManifoldFold::set_k(float k)
{
    fold_.k = k;
    emit_changed();
}

void ManifoldFold::set_fold(const mf_fold& fold)
{
    fold_ = fold;
    notify_property_list_changed();
    emit_changed();
}

// Saved as one array so loading restores the fold exactly: set_op would
// reset the fields, and Godot skips saving fields that equal a new fold's.
void ManifoldFold::set_data(const godot::PackedFloat32Array& data)
{
    if (data.size() != 8)
        return;
    mf_fold fold{static_cast<uint32_t>(data[0]), {data[1], data[2], data[3]}, {data[4], data[5], data[6]}, data[7]};
    set_fold(fold);
}

godot::PackedFloat32Array ManifoldFold::get_data() const
{
    godot::PackedFloat32Array data;
    for (float x : {float(fold_.op), fold_.v[0], fold_.v[1], fold_.v[2], fold_.u[0], fold_.u[1], fold_.u[2], fold_.k})
        data.push_back(x);
    return data;
}

bool ManifoldFold::_set(const StringName& name, const Variant& value)
{
    const Alias* a = find_alias(fold_.op, name);
    if (!a)
        return false;
    switch (a->field) {
    case Field::V: set_v(value); break;
    case Field::U: set_u(value); break;
    case Field::K: set_k(value); break;
    case Field::U0: set_u(Vector3(value, fold_.u[1], fold_.u[2])); break;
    case Field::U1: set_u(Vector3(fold_.u[0], value, fold_.u[2])); break;
    }
    return true;
}

bool ManifoldFold::_get(const StringName& name, Variant& value) const
{
    const Alias* a = find_alias(fold_.op, name);
    if (!a)
        return false;
    switch (a->field) {
    case Field::V: value = get_v(); break;
    case Field::U: value = get_u(); break;
    case Field::K: value = fold_.k; break;
    case Field::U0: value = fold_.u[0]; break;
    case Field::U1: value = fold_.u[1]; break;
    }
    return true;
}

void ManifoldFold::_get_property_list(godot::List<PropertyInfo>* list) const
{
    // Shown, not saved: the raw fields are what's saved.
    for (const Alias& a : kAliases) {
        if (a.op != fold_.op)
            continue;
        const bool vector = a.field == Field::V || a.field == Field::U;
        list->push_back(PropertyInfo(vector ? Variant::VECTOR3 : Variant::FLOAT, a.name,
                                     a.hint ? godot::PROPERTY_HINT_RANGE : godot::PROPERTY_HINT_NONE,
                                     a.hint ? a.hint : "", godot::PROPERTY_USAGE_EDITOR));
    }
}

void ManifoldFold::_bind_methods()
{
    using godot::ClassDB;
    using godot::D_METHOD;

    ClassDB::bind_method(D_METHOD("set_op", "op"), &ManifoldFold::set_op);
    ClassDB::bind_method(D_METHOD("get_op"), &ManifoldFold::get_op);
    ClassDB::bind_method(D_METHOD("set_v", "v"), &ManifoldFold::set_v);
    ClassDB::bind_method(D_METHOD("get_v"), &ManifoldFold::get_v);
    ClassDB::bind_method(D_METHOD("set_u", "u"), &ManifoldFold::set_u);
    ClassDB::bind_method(D_METHOD("get_u"), &ManifoldFold::get_u);
    ClassDB::bind_method(D_METHOD("set_k", "k"), &ManifoldFold::set_k);
    ClassDB::bind_method(D_METHOD("get_k"), &ManifoldFold::get_k);
    ClassDB::bind_method(D_METHOD("set_data", "data"), &ManifoldFold::set_data);
    ClassDB::bind_method(D_METHOD("get_data"), &ManifoldFold::get_data);

    // Values mirror mf_fold_op. Edited here, saved in data.
    ADD_PROPERTY(PropertyInfo(Variant::INT, "op", godot::PROPERTY_HINT_ENUM,
                              "Abs:1,Plane:2,Box:3,Sphere:4,Menger:5,Sierpinski:6,Scale and translate:7,"
                              "Scale and add origin:8,Rotate X:9,Rotate Y:10,Rotate Z:11,Repeat:12,"
                              "Shape sphere:64,Shape box:65,Shape tetrahedron:66",
                              godot::PROPERTY_USAGE_EDITOR),
                 "set_op", "get_op");
    // The raw mf_fold fields, for scripts; the inspector shows them by name.
    ADD_PROPERTY(PropertyInfo(Variant::VECTOR3, "v", godot::PROPERTY_HINT_NONE, "", godot::PROPERTY_USAGE_NONE),
                 "set_v", "get_v");
    ADD_PROPERTY(PropertyInfo(Variant::VECTOR3, "u", godot::PROPERTY_HINT_NONE, "", godot::PROPERTY_USAGE_NONE),
                 "set_u", "get_u");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "k", godot::PROPERTY_HINT_NONE, "", godot::PROPERTY_USAGE_NONE),
                 "set_k", "get_k");
    ADD_PROPERTY(PropertyInfo(Variant::PACKED_FLOAT32_ARRAY, "data", godot::PROPERTY_HINT_NONE, "",
                              godot::PROPERTY_USAGE_STORAGE),
                 "set_data", "get_data");
}

godot::Ref<ManifoldFractal> ManifoldFractal::from_preset(int preset, float radius)
{
    const float center[3] = {0.0f, 0.0f, 0.0f};
    mf_fractal_params params{};
    mf_fold steps[MF_MAX_FRACTAL_STEPS];
    uint32_t count = 0;
    if (preset < 0
        || mf_fractal_preset(static_cast<uint32_t>(preset), center, radius, &params, steps, MF_MAX_FRACTAL_STEPS,
                             &count)
               != MF_OK)
        return {};

    godot::Ref<ManifoldFractal> fractal;
    fractal.instantiate();
    fractal->scale_ = params.scale;
    fractal->bound_radius_ = params.bound_radius;
    fractal->step_scale_ = params.step_scale;
    fractal->iterations_ = static_cast<int>(params.iterations);
    godot::TypedArray<ManifoldFold> lists[3];
    for (uint32_t i = 0; i < count; ++i) {
        godot::Ref<ManifoldFold> fold;
        fold.instantiate();
        fold->set_fold(steps[i]);
        const int list = i < params.head_count ? 0 : i < params.head_count + params.loop_count ? 1 : 2;
        lists[list].push_back(fold);
    }
    fractal->head_ = lists[0];
    fractal->loop_ = lists[1];
    fractal->tail_ = lists[2];
    fractal->rewatch();
    return fractal;
}

void ManifoldFractal::set_center(const Vector3& center)
{
    center_ = center;
    emit_changed();
}

void ManifoldFractal::set_scale(float scale)
{
    scale_ = scale;
    emit_changed();
}

void ManifoldFractal::set_bound_radius(float radius)
{
    bound_radius_ = radius;
    emit_changed();
}

void ManifoldFractal::set_step_scale(float step_scale)
{
    step_scale_ = step_scale;
    emit_changed();
}

void ManifoldFractal::set_iterations(int iterations)
{
    iterations_ = std::clamp(iterations, 0, static_cast<int>(MF_MAX_FRACTAL_ITERATIONS));
    emit_changed();
}

void ManifoldFractal::set_combine(int combine)
{
    combine_ = std::clamp(combine, static_cast<int>(MF_COMBINE_REPLACE), static_cast<int>(MF_COMBINE_MORPH));
    emit_changed();
}

void ManifoldFractal::set_blend(float blend)
{
    blend_ = blend;
    emit_changed();
}

void ManifoldFractal::set_region_size(float size)
{
    region_size_ = size;
    emit_changed();
}

void ManifoldFractal::set_region_threshold(float threshold)
{
    region_threshold_ = threshold;
    emit_changed();
}

void ManifoldFractal::set_region_transition(float transition)
{
    region_transition_ = transition;
    emit_changed();
}

void ManifoldFractal::set_region_seed(int seed)
{
    region_seed_ = static_cast<uint32_t>(seed);
    emit_changed();
}

void ManifoldFractal::set_head(const godot::TypedArray<ManifoldFold>& folds)
{
    head_ = folds;
    rewatch();
    emit_changed();
}

void ManifoldFractal::set_loop(const godot::TypedArray<ManifoldFold>& folds)
{
    loop_ = folds;
    rewatch();
    emit_changed();
}

void ManifoldFractal::set_tail(const godot::TypedArray<ManifoldFold>& folds)
{
    tail_ = folds;
    rewatch();
    emit_changed();
}

void ManifoldFractal::rewatch()
{
    const godot::Callable callback(this, "_on_fold_changed");
    for (const godot::Ref<ManifoldFold>& fold : watched_)
        if (fold.is_valid() && fold->is_connected("changed", callback))
            fold->disconnect("changed", callback);
    watched_.clear();
    for (const godot::TypedArray<ManifoldFold>* list : {&head_, &loop_, &tail_})
        for (int64_t i = 0; i < list->size(); ++i) {
            godot::Ref<ManifoldFold> fold = (*list)[i];
            if (fold.is_null() || fold->is_connected("changed", callback))
                continue; // an empty slot, or a fold listed twice
            fold->connect("changed", callback);
            watched_.push_back(fold);
        }
}

void ManifoldFractal::to_manifold(const float planet_center[3], mf_fractal_params& params,
                                  std::vector<mf_fold>& steps) const
{
    const float center[3] = {planet_center[0] + center_.x, planet_center[1] + center_.y, planet_center[2] + center_.z};
    const auto append = [&](const godot::TypedArray<ManifoldFold>& list) {
        uint32_t added = 0;
        for (int64_t i = 0; i < list.size(); ++i) {
            const godot::Ref<ManifoldFold> fold = list[i];
            if (fold.is_valid()) {
                steps.push_back(fold->fold());
                ++added;
            }
        }
        return added;
    };
    steps.clear();
    params = {{center[0], center[1], center[2]}, scale_, bound_radius_, step_scale_,
              static_cast<uint32_t>(iterations_), 0, 0, static_cast<uint32_t>(combine_), blend_,
              region_size_, region_threshold_, region_transition_, region_seed_};
    params.head_count = append(head_);
    params.loop_count = append(loop_);
    append(tail_);
}

void ManifoldFractal::_bind_methods()
{
    using godot::ClassDB;
    using godot::D_METHOD;

    ClassDB::bind_static_method("ManifoldFractal", D_METHOD("from_preset", "preset", "radius"),
                                &ManifoldFractal::from_preset);
    ClassDB::bind_method(D_METHOD("set_center", "center"), &ManifoldFractal::set_center);
    ClassDB::bind_method(D_METHOD("get_center"), &ManifoldFractal::get_center);
    ClassDB::bind_method(D_METHOD("set_scale", "scale"), &ManifoldFractal::set_scale);
    ClassDB::bind_method(D_METHOD("get_scale"), &ManifoldFractal::get_scale);
    ClassDB::bind_method(D_METHOD("set_bound_radius", "radius"), &ManifoldFractal::set_bound_radius);
    ClassDB::bind_method(D_METHOD("get_bound_radius"), &ManifoldFractal::get_bound_radius);
    ClassDB::bind_method(D_METHOD("set_step_scale", "step_scale"), &ManifoldFractal::set_step_scale);
    ClassDB::bind_method(D_METHOD("get_step_scale"), &ManifoldFractal::get_step_scale);
    ClassDB::bind_method(D_METHOD("set_iterations", "iterations"), &ManifoldFractal::set_iterations);
    ClassDB::bind_method(D_METHOD("get_iterations"), &ManifoldFractal::get_iterations);
    ClassDB::bind_method(D_METHOD("set_combine", "combine"), &ManifoldFractal::set_combine);
    ClassDB::bind_method(D_METHOD("get_combine"), &ManifoldFractal::get_combine);
    ClassDB::bind_method(D_METHOD("set_blend", "blend"), &ManifoldFractal::set_blend);
    ClassDB::bind_method(D_METHOD("get_blend"), &ManifoldFractal::get_blend);
    ClassDB::bind_method(D_METHOD("set_region_size", "size"), &ManifoldFractal::set_region_size);
    ClassDB::bind_method(D_METHOD("get_region_size"), &ManifoldFractal::get_region_size);
    ClassDB::bind_method(D_METHOD("set_region_threshold", "threshold"), &ManifoldFractal::set_region_threshold);
    ClassDB::bind_method(D_METHOD("get_region_threshold"), &ManifoldFractal::get_region_threshold);
    ClassDB::bind_method(D_METHOD("set_region_transition", "transition"), &ManifoldFractal::set_region_transition);
    ClassDB::bind_method(D_METHOD("get_region_transition"), &ManifoldFractal::get_region_transition);
    ClassDB::bind_method(D_METHOD("set_region_seed", "seed"), &ManifoldFractal::set_region_seed);
    ClassDB::bind_method(D_METHOD("get_region_seed"), &ManifoldFractal::get_region_seed);
    ClassDB::bind_method(D_METHOD("set_head", "folds"), &ManifoldFractal::set_head);
    ClassDB::bind_method(D_METHOD("get_head"), &ManifoldFractal::get_head);
    ClassDB::bind_method(D_METHOD("set_loop", "folds"), &ManifoldFractal::set_loop);
    ClassDB::bind_method(D_METHOD("get_loop"), &ManifoldFractal::get_loop);
    ClassDB::bind_method(D_METHOD("set_tail", "folds"), &ManifoldFractal::set_tail);
    ClassDB::bind_method(D_METHOD("get_tail"), &ManifoldFractal::get_tail);
    ClassDB::bind_method(D_METHOD("_on_fold_changed"), &ManifoldFractal::on_fold_changed);

    ADD_PROPERTY(PropertyInfo(Variant::VECTOR3, "center", godot::PROPERTY_HINT_NONE, "suffix:m"), "set_center",
                 "get_center");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "scale", godot::PROPERTY_HINT_RANGE, "0.001,1000,0.001,or_greater,suffix:m"),
                 "set_scale", "get_scale");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "bound_radius", godot::PROPERTY_HINT_RANGE,
                              "0,20000,0.1,or_greater,suffix:m"),
                 "set_bound_radius", "get_bound_radius");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "step_scale", godot::PROPERTY_HINT_RANGE, "0.01,1,0.01"),
                 "set_step_scale", "get_step_scale");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "iterations", godot::PROPERTY_HINT_RANGE, "0,256,1"), "set_iterations",
                 "get_iterations");
    // Values mirror mf_combine_op.
    ADD_PROPERTY(PropertyInfo(Variant::INT, "combine", godot::PROPERTY_HINT_ENUM,
                              "Replace the planet:0,Add to the planet:1,Cut from the planet:2,Intersect the planet:3,"
                              "Morph regions:4"),
                 "set_combine", "get_combine");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "blend", godot::PROPERTY_HINT_RANGE, "0,100,0.1,or_greater,suffix:m"),
                 "set_blend", "get_blend");
    ADD_GROUP("Regions", "region_");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "region_size", godot::PROPERTY_HINT_RANGE,
                              "10,10000,1,or_greater,suffix:m"),
                 "set_region_size", "get_region_size");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "region_threshold", godot::PROPERTY_HINT_RANGE, "-0.5,1.5,0.01"),
                 "set_region_threshold", "get_region_threshold");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "region_transition", godot::PROPERTY_HINT_RANGE,
                              "1,1000,1,or_greater,suffix:m"),
                 "set_region_transition", "get_region_transition");
    ADD_PROPERTY(PropertyInfo(Variant::INT, "region_seed"), "set_region_seed", "get_region_seed");
    ADD_GROUP("", "");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "head", godot::PROPERTY_HINT_ARRAY_TYPE, "ManifoldFold"), "set_head",
                 "get_head");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "loop", godot::PROPERTY_HINT_ARRAY_TYPE, "ManifoldFold"), "set_loop",
                 "get_loop");
    ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "tail", godot::PROPERTY_HINT_ARRAY_TYPE, "ManifoldFold"), "set_tail",
                 "get_tail");
}

} // namespace manifold_godot
