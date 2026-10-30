# Manifold Core

An engine-agnostic core for a procedural exploration game, on its own C++
stack. The game lives in Manifold; thin hosts render it, collide with it, and play it.

The world is fully 3D: small planets and other shapes on the order of 10 km
across, such as sphere/Mandelbox hybrids, with overhangs and caves. Today's world
is a single noise-displaced planet 5 km across; new interfaces should assume
neither a fixed up axis nor a grid of 2D chunks.

## Layout

```
manifold/             Manifold: no engine, window or GPU dependencies
  include/            manifold.h, the C ABI every host uses
  shared/             SDE source compiled as both C++ and Slang
  src/                C++ implementation behind the ABI
  tests/              ABI tests (CTest), plus a check that the header is valid C
shaders/              Slang shaders, compiled to SPIR-V at build time
hosts/native/         SDL3 + Vulkan 1.3 runtime (volk loader, dynamic rendering)
hosts/godot/          Godot 4.7 GDExtension (godot-cpp) and a Godot project
```

Hosts that link C++ (native, Godot) link Manifold statically. Hosts that can't
(`hosts/dotnet`, Unity) would load it as a DLL (see the shared presets under
Building).

Godot is the primary host: new features land and are tested there first. The
core stays engine-agnostic behind `manifold.h` and the shared shader headers,
and the native host stays a lean reference and performance baseline.

## Rules for Manifold

- Hosts reach Manifold only through `manifold.h`: C types and POD structs,
  no C++ or exceptions across the boundary.
- Manifold produces data (distances, meshes, textures, carve lists, audio
  buffers). Hosts decide how to render, collide with, or play it.
- Terrain math goes in `manifold/shared/` so CPU queries and GPU rendering stay
  identical. Keep to the subset described at the top of `sde_terrain.h`.
- Draw abstraction lines at data, not behaviour: no `IRenderer`-style interfaces.

## Building (Windows)

Needs Visual Studio 2022, CMake 3.25+, and vcpkg with `VCPKG_ROOT` set.
vcpkg supplies SDL3, volk and the Slang compiler on first configure; the Vulkan
SDK is optional (install it for validation layers in Debug builds).

```sh
cmake --preset windows
cmake --build --preset debug
ctest --preset debug
build/bin/Debug/manifold_native.exe
```

`build/manifold_core.sln` opens in Visual Studio with `manifold_native` as the
startup project. In VS Code, the CMake Tools extension picks up the presets.

To build Manifold as the DLL other engines load, use the shared presets, which
build into `build-shared/` and run the same tests against the DLL. It exports
only the `mf_*` functions and depends only on the MSVC runtime.

```sh
cmake --preset windows-shared
cmake --build --preset shared-release
ctest --preset shared-release
```

### Godot host

Needs Godot 4.7 (standard build, not .NET) and Python 3, which godot-cpp uses to
generate its bindings. Set `GODOT` to Godot's console executable so the tests
can run the project headless:

```powershell
[Environment]::SetEnvironmentVariable("GODOT", "$env:LOCALAPPDATA\Programs\Godot\Godot_v4.7.2-stable_win64_console.exe", "User")
```

```sh
cmake --preset godot          # fetches godot-cpp 10.0.0 on first configure
cmake --build --preset godot-debug
ctest --preset godot-debug
```

Use `godot-release` for both instead to play: both builds load in the editor,
but meshing fractals is about ten times slower in Debug (the tree planet
remeshes in ~550 ms rather than ~50 ms).

The build copies the extension into `hosts/godot/project/bin/` and the shared
SDE headers into `hosts/godot/project/shared/`; open `hosts/godot/project` in
the Godot editor and press Play. `terrain.gdshader` raymarches the planet using
the shared headers as-is and writes depth, so Godot lights it. Around the
player, a Surface Nets mesh gives Jolt something to collide with and casts
shadows. Click to capture the mouse, WASD to walk, Space to jump, left click to
dig, right click to fill, Esc to release the mouse.

The raymarcher's cost grows with the pixels it draws, so the project renders 3D
at 0.67 of the window's resolution and upscales with FSR2 (Project Settings,
Rendering > Scaling 3D), which about halves a frame: from 25 to 13 ms in a
regions view at 1280x720. A scale of 1 draws every pixel. The raymarcher draws as transparent, which on its own would
leave FSR2 no motion for it and no history to keep, so `raymarch_motion.gd`,
which the player adds to its camera under FSR2 or TAA, readies it for them.

The surface is textured from a palette of CC0 materials from
[ambientCG](https://ambientcg.com), packed into two texture arrays in
`hosts/godot/project/palette/`. They're committed; to change them, edit the list
in `hosts/godot/fetch_palette.cmake` (and the layer constants in
`terrain.gdshader` to match) and run
`cmake -DGODOT=<Godot console exe> -P hosts/godot/fetch_palette.cmake`.
ManifoldWorld's `material_view` swaps the materials for debug views of the
fractal's orbit traps.

ManifoldWorld draws in the editor viewport too. Its `fractal` property makes
the world a fractal instead of the planet: a ManifoldFractal resource with
`head`, `loop` and `tail` lists of ManifoldFold steps, plus `iterations` and
a scale in metres. Pick a preset from the `world` dropdown (or pass
`-- --world N` on the command line) to get an editable copy of it, then edit
its folds in the inspector; the shader is rebuilt with the steps baked in on
every edit, and a running game remeshes too. Edits Manifold rejects, such as
a zero scale, leave the world as it was and print a warning.

A fractal can also join the planet instead of replacing it: set the
fractal's `combine` to add it to the planet, cut it out of the planet, or
keep only where both are (`mf_fractal_params.combine`), and its `center` to
place it, for example a 400 m Mandelbox half buried in the ground. `blend`
rounds the joins, but fractals' distance estimates run small, so with most
fractals it also raises or lowers the ground by up to blend / 4 all around
them (see `mf_combine_op`); leave it at 0 for those.

`region_enabled` splits the world into regions (`mf_region_params`): 3D
Voronoi cells about `region_size` across, around sites jittered off a grid,
with borders bent by a noise warp. Each region's seed decides whether it holds
the fractal (`region_fraction` of them do) or the planet alone, and places its
own copy of the fractal: turned about a random axis by up to `region_rotation`
half turns, scaled by up to 2^`region_scale_range` either way, and anchored at
the fractal's centre or, with `region_anchor`, on the ground under the region.
Across a band at least `region_transition` metres wide the world morphs from
one region to the next. The distance estimate there is kept safe to raymarch
and mesh by bounding how fast the mix can change. When copies are all placed
alike, only borders between fractal and planet regions are bands. Regions cost
GPU time: seen from 3 km up at 720p, half tree planet and half planet takes
about 9 ms a frame, against 2.3 ms for the planet alone and 1 ms for the tree
planet; with turned copies, about 15 ms. Bands cost the most from close by:
rays crossing one take small steps, each evaluating two regions. Standing at a
band between a planet-sized Mandelbox and the planet at 1908x960, a frame
takes 166 ms with 50 m transitions and 84 ms with 20 m. A transition of 0
makes borders sharp instead, walls with no band (50 ms there, against 15 ms
without regions), and suits regions seen up close. What's left is the search
for each step's region; baking regions on a grid didn't remove it beside a
wall (see [docs/experiments/region-bake.md](docs/experiments/region-bake.md)).
With sharp borders and a `region_warp` of 0 as well, the walls are flat, and
Godot's raymarcher walks each ray through the regions cell by cell instead:
it finds the region once, works out where the ray leaves it, and marches that
region's world alone up to there. In a view among the regions at 1908x960,
that takes a frame from about 49 ms to 32; seen from 2.5 km up at 720p, from
24 ms to 16.

The mesher can prove air empty inside fractals but rarely rock solid: a
fractal's distance estimate inside rock is far too small. ManifoldWorld's
`interior_spacing` (`mf_mesh_params.interior_spacing`, or `-- --interior-spacing N`)
trades exactness for speed: at 2, rock is guessed from samples every second
grid point, which halves the tree planet's remesh time, but air pockets that
fit between the samples (narrower than about 1.4 m at 0.5 m cells) are filled
in for collision while the raymarcher still draws them. 0, the default,
proves everything.

Fractals have detail at every scale, and drawing or meshing all of it
wastes time on features too small to see and makes them sparkle. With a
`detail` (`sdeWorld`'s last argument, `mf_mesh_params.detail`,
`mf_sde_eval_detail`), a fractal's loop stops once what it adds is smaller
than that many metres, judged against the whole fractal's extent (so the
tree planet's canopies, built by many passes that each shrink little, stay),
and blends its last two levels so the surface changes smoothly as detail
does. ManifoldWorld's `draw_detail` sets it to a pixel's footprint along
each ray (1 pixel by default), and `mesh_detail` to a multiple of the cell
size (1 by default). Meshing caves at 0.5 m cells is 1.7x faster in
Mandelbox, 1.4x in the snow stadium and 1.1-1.2x in Butterweed, with
simpler collision meshes.

The raymarched view can also darken hollows with ambient occlusion sampled
along the surface normal (ManifoldWorld's `ambient_occlusion`, off by
default): five samples step out from the surface, and wherever the field
says a surface is nearer than the sample, something is overhead. It costs
about 0.1-0.4 ms a frame at 720p. Fractal distance estimates run small, so
it reads natural rock as more enclosed than smooth dug holes, and pits
whose mouths face the normal as open; the step count below reads caves
better and costs nothing.

Caves are lit from the distance field too (uniforms in `terrain.gdshader`,
each 0 to turn off). Sunlight is shadowed by marching toward the sun from
each hit, so it reaches caves only through real openings and fractals cast
soft shadows on the ground. How enclosed a place is comes from the number
of steps the view ray needed (ManifoldWorld's `step_occlusion`, 0.8 by
default), which grows in narrow, cluttered places and past walls; `openness`
(off by default) adds samples along the normal out to about 80 m. This
dims ambient light and drives `cave_fill`: a soft light that travels with
the viewer and fades over `cave_fill_range` metres rather than by inverse
square, so open surfaces nearby catch it while passages and recesses fall
into darkness. Sun shadows cost about 1 ms a frame at 720p in caves.

Fractals reach shaders in one of two ways (see `manifold/shared/sde_fractal.h`):
`sde_fractal_interpreter.h` reads the steps from a buffer and runs any fractal
without recompiling, while `mf_fractal_source` writes the same calls with the
steps baked in, which GPUs run several times faster. The native host compiles
that into its shader at run time with Slang's library; Godot sets it as shader
code. On the CPU, the mesher and `mf_sde_eval_batch` run the interpreter on
batches of points, choosing each step's op once per batch, which makes them
about five times faster per point than `mf_sde_eval`, with identical results.

## Controls

| Input | Action |
| --- | --- |
| Hold right mouse | Look around |
| W A S D | Move |
| Space / Left Ctrl | Up / down (away from / toward the planet centre) |
| Left Shift | Move faster |
| Left click | Dig a hole where you point (screen centre while looking) |
| Shift + left click | Fill a mound of rock where you point |
| F | Next world: the planet, then each fractal preset (`--world N` starts on one) |
| C | Clear carves |
| N | Scatter 25 carves over the ground on screen (stress test) |
| R | Next terrain seed |
| Esc | Quit |

## Roadmap

The phases follow [docs/spec.md](docs/spec.md), the original UE5 spec, reinterpreted
for an engine-agnostic core, with an engine spike added before ML.

1. Raymarcher visual spike ✓
2. Primitive proxies and CSG carves: carves on the GPU ✓; surface cells (an octree
   over the SDE marking where surface can exist) ✓; carve operation types (subtract
   and add, applied in order) ✓.
   Raymarching inside the cells as proxies was slower than the fullscreen pass for
   this planet (see [docs/experiments/cell-proxies.md](docs/experiments/cell-proxies.md));
   revisit for fractals.
3. Physics bubble: Surface Nets mesher (`mf_mesh_region`) ✓; Jolt mesh shapes and a
   job thread ✓ (done in the Godot host, step 4)
4. Engine spike: Godot host with mesh collision (Jolt) ✓, the planet raymarched
   from the shared headers ✓, and remeshing on a worker thread ✓
5. Fractals: folds composed as data after PySpace (`mf_set_fractal`, `sde_fractal.h`),
   with its demo scenes as presets ✓; shaders specialised per fractal
   (`mf_fractal_source`) in the native and Godot hosts ✓; CPU evaluation in batches ✓;
   fractals authored as Godot resources and edited live ✓; combined with the planet
   (replace, union, subtract, intersect, rounded joins) ✓; Voronoi regions, each
   the planet or its own copy of the fractal (turned, scaled, anchored by seed),
   morphing across bands ✓; detail by distance (iterations stop at a pixel's or a
   cell's size, blending levels) ✓; ambient occlusion ✓; cave lighting
   (sun shadows, enclosure from ray steps, a viewer-carried fill) ✓
6. Materials: orbit traps from the fractal's folds (`sdeFractalTrap`, defined
   anywhere in space) ✓; a palette of CC0 PBR materials, triplanar, height-blended
   and chosen on the planet's terrain by slope, height and enclosure ✓; the
   fractal's surfaces bare rock graded by the orbit traps, dark where they
   pass near fold planes and lighter away from them ✓
7. ML: ONNX Runtime in Manifold producing heightmap and erosion textures per chunk
