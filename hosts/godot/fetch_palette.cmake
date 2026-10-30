# Rebuilds the raymarcher's material palette (project/palette/) from CC0
# materials on ambientCG (ambientcg.com). The packed result is committed, so
# run this only to change the palette:
#
#   cmake -DGODOT=<Godot console exe> [-DSIZE=512] -P hosts/godot/fetch_palette.cmake
#
# The order below is the layer order, which terrain.gdshader's kLayer
# constants follow: change both together.
cmake_minimum_required(VERSION 3.21)

set(materials
  Rock030   # 0 rock
  Rock023   # 1 strata
  Gravel040 # 2 scree
  Ground037 # 3 ground
  Grass004  # 4 grass
  Moss002   # 5 moss
  Ground054 # 6 sand
  Snow006   # 7 snow
  Rock031   # 8 dark rock (fractal strata)
  Rock039   # 9 tan rock (fractal strata)
  Rock044   # 10 pale rock (fractal strata)
)
if(NOT GODOT)
  set(GODOT $ENV{GODOT})
endif()
if(NOT GODOT)
  message(FATAL_ERROR "Pass -DGODOT=<Godot console exe> or set the GODOT environment variable")
endif()
if(NOT SIZE)
  set(SIZE 512)
endif()

set(work ${CMAKE_CURRENT_LIST_DIR}/../../build-palette)
set(out ${CMAKE_CURRENT_LIST_DIR}/project/palette)
file(MAKE_DIRECTORY ${work} ${out})
foreach(id IN LISTS materials)
  if(NOT EXISTS ${work}/${id})
    message(STATUS "Downloading ${id}")
    file(DOWNLOAD "https://ambientcg.com/get?file=${id}_1K-JPG.zip" ${work}/${id}.zip STATUS status)
    list(GET status 0 code)
    if(NOT code EQUAL 0)
      message(FATAL_ERROR "Downloading ${id} failed: ${status}")
    endif()
    file(ARCHIVE_EXTRACT INPUT ${work}/${id}.zip DESTINATION ${work}/${id})
  endif()
endforeach()

execute_process(
  COMMAND ${GODOT} --headless -s ${CMAKE_CURRENT_LIST_DIR}/tools/pack_palette.gd -- ${work} ${out} ${SIZE} ${materials}
  RESULT_VARIABLE result)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "Packing the palette failed")
endif()
