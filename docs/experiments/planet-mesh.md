# Experiment: rasterise the planet, raymarch only the fractal

2026-10-30, on the `experiment/planet-mesh` branch (based on `4acdb2b`, Godot
host). Not merged; this note is the record.

## Why try it

The cell-proxy experiment ([cell-proxies.md](cell-proxies.md)) used raster
geometry to guide the march, and lost: the planet's distance already skips
empty space almost for free. A raymarched heightfield's cost is elsewhere:
grazing rays crawling toward the horizon, the normal's extra evaluations, and
the sun's shadow march. A mesh that draws the surface itself removes the first
and replaces the last with shadow maps. The planet is a displaced sphere, a
heightfield over the sphere, so it needs no voxels or Surface Nets.

## What it did

- `planet_mesh.gd` (PlanetMesh): each frame a quadtree over a cube's six faces
  picks patches around the camera (split while nearer than 2 patch widths, 8
  levels, so about 0.5 m cells nearest on the 2.5 km planet), culled beyond the
  horizon. Every patch is one shared 32x32 grid with skirts, its own
  MeshInstance3D (so Godot frustum-culls it) and an `instance uniform`
  saying which patch it is.
- `terrain.gdshader` compiled with `PLANET_MESH` (PlanetMesh inserts the
  define): the vertex shader bends the grid onto the sphere (tangent-warped cube
  map) and lifts it by `sdePlanetHeight`, the shared SDE's own function, so the
  mesh is the raymarched surface sampled at its vertices. The fragment shader
  skips the march and runs the raymarcher's normal and material code unchanged.
  Lit by Godot, shadowed by its shadow maps (sun range widened to 1500 m), or by
  `sde_sun` with `mesh_sdf_shadows`.
- The raymarcher, with `planet_meshed`: discards at once without a fractal;
  otherwise marches the fractal alone (`sdeFractalIn`), ending at the depth the
  mesh already drew, and the depth test merges the two.
- `--planet-mesh` turns it on; M toggles it in game.

## Result

GPU ms at 1280x720, RTX 4070 Ti SUPER, native resolution unless noted, from
the bench (frames 60-120):

| View                                   | Raymarch | Mesh |
|----------------------------------------|----------|------|
| Planet, grazing from 3 m               | 4.8      | 2.1-2.5 |
| Planet, from 600 m up                  | 4.4      | 2.3  |
| Planet, looking down from 2 m          | 4.8      | 3.3  |
| Planet + Mandelbox (union), grazing    | 9.6      | 3.5  |
| ...with `sde_sun` on the mesh          |          | 4.4  |
| Planet, grazing, FSR2 at 0.67          | 2.7      | 0.9  |
| Planet + Mandelbox, grazing, FSR2      | 4.8      | 2.2  |

- Shading the mesh with the field's own sun shadows costs nothing measurable on
  the planet alone (2.4 ms), since the planet's distance above its shell is
  exact. The shadow march is cheap there; the view march is what the mesh saves.
- Images match: same silhouettes, materials and normals. The mesh reads
  slightly brighter, as it has no march steps to feed `step_occlusion`.
- No cracks between levels with skirts, moving 1.5 m a frame. Levels pop (no
  morphing).
- Choosing patches in GDScript: 215 patches, 0.8 ms CPU a frame.
- The selftest passes with the mesh on and off (collision is unchanged).

## What it doesn't do

- **Carves**: the mesh keeps the ground they dig (they still change its
  shading and collision). Carved chunks would need Surface Nets meshes (the
  collision mesher's) in place of their patches.
- **Combine modes**: only a hard union is right. Smooth blends, subtract,
  intersect and regions (the planet in some cells, the fractal in others) are
  drawn wrong; a fractal cutting into the planet can't be layered on by depth.
- **Shadows across the two**: the raymarched fractal casts nothing into Godot's
  shadow maps, so the mesh loses the fractal's shadows unless `sde_sun` shadows
  it (as in the 4.4 ms row). The mesh does cast into them, so raymarched
  surfaces pick up planet shadows through `ATTENUATION` as well as their own.
- Precision: positions are world-space floats, fine at 2.5 km and not much
  further; a larger planet wants camera-relative patches.

## When to revisit

If the planet stays a heightfield and the fractal stays a union (or bounded
features on top), this roughly halves the frame. Next steps, in order of what
they decide: carved patches through Surface Nets; the patch quadtree in C++
(or in Manifold, as chunk data for every host); then which combine modes the
single giant fractal actually needs.

## Follow-up: a fractal cutting the planet (intersect)

Caves come from intersecting the planet with the fractal, which only takes rock
away. So wherever the world's distance at a mesh point is still the planet's,
the mesh is the surface and needs no march; elsewhere a pixel would march from
the mesh point into the cave. `--cut-view 1` colours mesh pixels by that test
(the test uses the raymarcher's fractal-specialised shader); `--cut-view 2`
shades normally but runs it, to time it.

Share of ground pixels that would march, intersect, blend 0, from 10 m above
the highest peaks looking at the horizon (low) and from 600 m up looking down
(high), presets fitted to the planet then zoomed:

| Preset          | 1x (low/high) | 2x          | 4x          |
|-----------------|---------------|-------------|-------------|
| Mandelbox       | 100 / 100     | 79 / 32     | 8 / 4       |
| Menger          | 100 / 100     | 100 / 89    | 100 / 100   |
| Sierpinski      | 100 / 100     | 99 / 100    | 100 / 100   |
| Mausoleum       | 100 / 100     | 100 / 100   | 100 / 100   |
| Tree planet     | 100 / 100     | 0 / 0       | 0 / 0       |
| Snow stadium    | 100 / 100     | 0 / 1       | 0 / 0       |
| Butterweed      | 100 / 100     | 100 / 91    | 72 / 27     |

- At 1x the planet's surface is the fractal's outer edge, mostly air.
- Menger, Sierpinski and Mausoleum are holed at every scale down to the pixel.
- Mandelbox at 4x is the case the hybrid wants: scattered cave mouths in
  intact ground. Butterweed (connected caves at every depth) keeps a quarter to
  three quarters of its ground cut.

Blend: with any blend radius every placement reads 100% cut, because inside
the fractal its estimate runs far under the true distance and the smooth
intersection sinks the ground by up to blend / 4 nearly everywhere (as
mf_combine_op warns). Counting only sinks deeper than blend / 4 gives the same
shares as blend 0 at both 5 m and 20 m (Mandelbox 4x 7.6 / 3.8, Butterweed 4x
70 / 24, Tree and Snow 2x 0-1). So a blend costs a shallow offset over the
whole surface, which the mesh would have to follow (the fractal evaluated per
vertex), not a wider band of marching.

The per-pixel test costs 0.45 ms (Mandelbox 4x), 0.2 ms (Tree 2x) and nothing
measurable (Butterweed 4x) at 1280x720 native.

## Follow-up: the mesh following a blend

With blending kept, the mesh has to sink with the ground. Each vertex now
evaluates the blended world (`follow_blend`, at its grid cell's size as
detail) and moves down to where the field first drops under the hit
threshold at the vertex's camera distance, which is where the march would
stop. The cut test became two-sided, `|world| > threshold`: above means cut
away or sunk deeper than the vertices followed, below means rock a triangle
cuts through. `--cut-view 3` and `4` count each side alone, `5` shows each
vertex's sink.

What it took:

- **The sink is bigger than blend / 4.** blend / 4 is how much the smooth
  max raises the field. The planet's field is the height difference times
  `kSdeStepScale` (0.35), so in metres the ground can sink by up to
  blend / 0.35, about 2.9 x blend. With Mandelbox 4x and blend 5, vertices
  sank 0.8-0.9 of that, about 12 m, nearly everywhere.
- **Stepping by the field doesn't converge.** Near the blended surface the
  field is nearly flat (the smooth max's rounding is quadratic), so stepping
  down by its value crawls: 3, 8 and 12 steps left the same gap. The vertex
  bisects over [0, blend / 0.35] instead (11 evaluations).

Share of ground the test still calls cut, Mandelbox 4x, by how big a field
value is tolerated (0.35 field units is about 1 m of height):

| Camera | Blend | 0.05 | 0.1 | 0.2 | 0.5 |
|--------|-------|------|-----|-----|-----|
| low    | 0     | 7.9  | 7.5 | 6.9 | 5.9 |
| low    | 5     | 97   | 84  | 33  | 5.3 |
| low    | 20    | 97   | -   | 62  | 18  |
| high   | 0     | 4.5  | 4.2 | 4.0 | 3.6 |
| high   | 5     | 97   | 97  | 93  | 46  |
| high   | 20    | 99   | 99  | 98  | 88  |

(The low, blend 20, 0.1 run read 0%, an outlier.)

- At each vertex the mesh is on the surface, but between vertices it isn't:
  the blended ground has relief finer than the grid (it follows the
  fractal's interior estimate), within about 0.6-1.4 m of height near the
  camera and more from 600 m up, where cells are coarser.
- So with a blend the mesh can't stand in for the surface the way it does at
  blend 0. It is a good place to start the march: about 1 m above the
  surface for most pixels, so a short march from the mesh point. The hybrid's
  saving with a blend becomes starting the march at the mesh rather than
  skipping it, and how short that march is with a field this flat is the
  next thing to measure.
- The bisection's cost was within run-to-run noise (under 0.5 ms).

## Follow-up: meshing the whole world

2026-10-31. Raymarching soft region borders turned out to cost about twice
the steps of sharp ones, inherently (the averaged distance grows ~0.18 m per
metre in a band, against ~0.34 elsewhere, itself the planet's 0.35 step
scale): ~65-70 ms native and ~34 ms with FSR2 at the border camera below.
Meshing removes that cost rather than trimming it, so the world is now
treated as static (planet, fractal and transitions) and this measures what
meshing all of it would take.

`world_mesh.gd` draws ManifoldWorld's Surface Nets region mesh (the collision
mesh around the player) with `terrain.gdshader` compiled with `WORLD_MESH`:
vertices as given, shaded by the same per-pixel material code with the full
world. `--world-mesh-only` hides the raymarcher; `--wm-cell` and `--wm-cells`
size the region.

At `--camera -1206.921,1620.154,1554.671,-0.45783,-0.65717,0.59876` (a soft
border, 20 m transition), 1280x720, region mesh only:

| Cell | Region | Triangles | Build (one worker) | GPU native | GPU FSR2 |
|------|--------|-----------|--------------------|------------|----------|
| 1 m  | 256 m  | 2.64 M    | 5.3 s              | 14.9 ms    |          |
| 2 m  | 512 m  | 1.77 M    | 3.9 s              | 12.5 ms    | 6.3 ms   |

- Images match the raymarched scene, bands included; per-pixel shading
  keeps the fractal's fine detail on a 2 m mesh.
- 0.5 m over 128 m crashed the process. Traced to the planet's distance
  jumping across its base radius, which let a region band prove rock that
  wasn't, so the mesher indexed a vertex it never made; fixed in e9461a4
  (also on fix/planet-base-radius). It now meshes: 2.56 M triangles, 6.5 s.
- Most of the triangles are fractal surface the camera can't see; a 512 m
  region at uniform resolution is not how it would ship.

So the GPU side pays: a fifth to a sixth of the march here. What decides it
is the CPU side and memory: triangle counts and build time per region, which
call for chunks with level of detail (coarser cells further out), built in
parallel, and culling what can't be seen.
