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
