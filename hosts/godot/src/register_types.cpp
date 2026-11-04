// GDExtension entry point: Godot calls manifold_godot_init (named in
// project/manifold.gdextension) and we register our node types.
#include "manifold_chunks.h"
#include "manifold_scatter.h"
#include "manifold_world.h"

#include <gdextension_interface.h>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/godot.hpp>

namespace {

void initialize(godot::ModuleInitializationLevel level)
{
    if (level != godot::MODULE_INITIALIZATION_LEVEL_SCENE)
        return;
    GDREGISTER_CLASS(manifold_godot::ManifoldFold);
    GDREGISTER_CLASS(manifold_godot::ManifoldFractal);
    GDREGISTER_CLASS(manifold_godot::ManifoldWorld);
    GDREGISTER_CLASS(manifold_godot::ManifoldChunks);
    GDREGISTER_CLASS(manifold_godot::ManifoldScatterLayer);
    GDREGISTER_CLASS(manifold_godot::ManifoldScatter);
}

void uninitialize(godot::ModuleInitializationLevel)
{
}

} // namespace

extern "C" GDExtensionBool GDE_EXPORT manifold_godot_init(GDExtensionInterfaceGetProcAddress get_proc_address,
                                                         GDExtensionClassLibraryPtr library,
                                                         GDExtensionInitialization* initialization)
{
    godot::GDExtensionBinding::InitObject init(get_proc_address, library, initialization);
    init.register_initializer(initialize);
    init.register_terminator(uninitialize);
    init.set_minimum_library_initialization_level(godot::MODULE_INITIALIZATION_LEVEL_SCENE);
    return init.init();
}
