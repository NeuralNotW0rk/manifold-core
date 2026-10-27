#pragma once

#include <manifold.h>

#include <godot_cpp/classes/node3d.hpp>

namespace manifold_godot {

// A Manifold world in a Godot scene. Owns an mf_context and reaches Manifold
// only through manifold.h, like every other host.
class ManifoldWorld : public godot::Node3D {
    GDCLASS(ManifoldWorld, godot::Node3D)

public:
    ManifoldWorld();
    ~ManifoldWorld() override;

    void _ready() override;

    int get_api_version() const;

protected:
    static void _bind_methods();

private:
    mf_context* context_ = nullptr;
};

} // namespace manifold_godot
