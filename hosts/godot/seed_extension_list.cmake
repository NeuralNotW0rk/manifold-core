# Writes .godot/extension_list.cfg so Godot loads the extension at startup.
#
# Without it, the first time Godot opens the project (no .godot cache yet) it
# discovers the extension mid-session, and Godot 4.7.2 with godot-cpp 10.0.0
# then segfaults on exit. That happens with any registered godot-cpp class,
# even an empty one, so it isn't Manifold's doing. Later sessions read the list
# at startup and are fine; seeding it makes the first session behave the same.
#
# Usage: cmake -DPROJECT_DIR=<godot project> -P seed_extension_list.cmake
set(list_file "${PROJECT_DIR}/.godot/extension_list.cfg")
if(NOT EXISTS "${list_file}")
  file(WRITE "${list_file}" "res://manifold.gdextension\n")
endif()
