#pragma once

#include <manifold.h>

#include <godot_cpp/classes/resource.hpp>
#include <godot_cpp/variant/typed_array.hpp>

#include <vector>

namespace manifold_godot {

// One fractal step (an mf_fold) as a resource, so fractals can be composed
// and saved in the inspector. Scripts can use mf_fold's raw fields (op, v,
// u, k); the inspector shows them under names that fit the op instead, such
// as "angle" in degrees for a rotation, which scripts can use too.
class ManifoldFold : public godot::Resource {
    GDCLASS(ManifoldFold, godot::Resource)

public:
    // Changing the op resets the fields to values that op accepts.
    void set_op(int op);
    int get_op() const { return static_cast<int>(fold_.op); }
    void set_v(const godot::Vector3& v);
    godot::Vector3 get_v() const { return godot::Vector3(fold_.v[0], fold_.v[1], fold_.v[2]); }
    void set_u(const godot::Vector3& u);
    godot::Vector3 get_u() const { return godot::Vector3(fold_.u[0], fold_.u[1], fold_.u[2]); }
    void set_k(float k);
    float get_k() const { return fold_.k; }

    // [op, v, u, k] as floats: how the fold is saved.
    void set_data(const godot::PackedFloat32Array& data);
    godot::PackedFloat32Array get_data() const;

    const mf_fold& fold() const { return fold_; }
    void set_fold(const mf_fold& fold);

protected:
    static void _bind_methods();
    bool _set(const godot::StringName& name, const godot::Variant& value);
    bool _get(const godot::StringName& name, godot::Variant& value) const;
    void _get_property_list(godot::List<godot::PropertyInfo>* list) const;

private:
    mf_fold fold_{MF_FOLD_BOX, {1.0f, 1.0f, 1.0f}, {}, 0.0f};
};

// A fractal: steps that run once (head), then loop repeated `iterations`
// times, then run once more (tail), scaled to metres. Emits `changed` when
// it or any of its folds changes.
class ManifoldFractal : public godot::Resource {
    GDCLASS(ManifoldFractal, godot::Resource)

public:
    // An editable copy of an mf_fractal_preset_id sized to `radius` metres.
    static godot::Ref<ManifoldFractal> from_preset(int preset, float radius);

    // Where the fractal's origin sits, relative to the planet's centre.
    void set_center(const godot::Vector3& center);
    godot::Vector3 get_center() const { return center_; }
    void set_scale(float scale);
    float get_scale() const { return scale_; }
    void set_bound_radius(float radius);
    float get_bound_radius() const { return bound_radius_; }
    void set_step_scale(float step_scale);
    float get_step_scale() const { return step_scale_; }
    void set_iterations(int iterations);
    int get_iterations() const { return iterations_; }
    // How the fractal and the planet make the world: an mf_combine_op.
    void set_combine(int combine);
    int get_combine() const { return combine_; }
    void set_blend(float blend);
    float get_blend() const { return blend_; }
    // Morph regions (MF_COMBINE_MORPH); see mf_fractal_params.
    void set_region_size(float size);
    float get_region_size() const { return region_size_; }
    void set_region_threshold(float threshold);
    float get_region_threshold() const { return region_threshold_; }
    void set_region_transition(float transition);
    float get_region_transition() const { return region_transition_; }
    void set_region_seed(int seed);
    int get_region_seed() const { return static_cast<int>(region_seed_); }
    void set_head(const godot::TypedArray<ManifoldFold>& folds);
    godot::TypedArray<ManifoldFold> get_head() const { return head_; }
    void set_loop(const godot::TypedArray<ManifoldFold>& folds);
    godot::TypedArray<ManifoldFold> get_loop() const { return loop_; }
    void set_tail(const godot::TypedArray<ManifoldFold>& folds);
    godot::TypedArray<ManifoldFold> get_tail() const { return tail_; }

    // For mf_set_fractal, on a planet centred at `planet_center`. Empty slots
    // are skipped.
    void to_manifold(const float planet_center[3], mf_fractal_params& params, std::vector<mf_fold>& steps) const;

protected:
    static void _bind_methods();

private:
    void rewatch(); // listens to `changed` on exactly the folds in the lists
    void on_fold_changed() { emit_changed(); }

    std::vector<godot::Ref<ManifoldFold>> watched_;
    godot::Vector3 center_;
    float scale_ = 1.0f;
    float bound_radius_ = 0.0f;
    float step_scale_ = 1.0f;
    int iterations_ = 8;
    int combine_ = MF_COMBINE_REPLACE;
    float blend_ = 0.0f;
    float region_size_ = 1500.0f;
    float region_threshold_ = 0.5f;
    float region_transition_ = 50.0f;
    uint32_t region_seed_ = 0;
    godot::TypedArray<ManifoldFold> head_;
    godot::TypedArray<ManifoldFold> loop_;
    godot::TypedArray<ManifoldFold> tail_;
};

} // namespace manifold_godot
