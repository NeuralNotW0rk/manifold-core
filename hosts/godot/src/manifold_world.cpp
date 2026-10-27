#include "manifold_world.h"

#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

namespace manifold_godot {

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
    if (context_)
        godot::UtilityFunctions::print("Manifold API v", get_api_version(), " ready");
}

int ManifoldWorld::get_api_version() const
{
    return static_cast<int>(mf_api_version());
}

void ManifoldWorld::_bind_methods()
{
    godot::ClassDB::bind_method(godot::D_METHOD("get_api_version"), &ManifoldWorld::get_api_version);
}

} // namespace manifold_godot
