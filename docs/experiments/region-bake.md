# Experiment: bake regions on a grid so raymarch steps skip the search

2026-10-30, commit `d8e17d6` on the `experiment/region-bake` branch (based on
`90d433b`, Godot host). Not merged; this note is the record.

## Why try it

With regions, sharp borders (`region_transition` 0) and a planet-sized Mandelbox,
a frame at 1908x960 (RTX 4070 Ti SUPER) costs about 3x the same world without
regions. Narrowing it down, view ray march only, standing beside a region wall:

| Setup                                          | March  |
|------------------------------------------------|--------|
| Mandelbox alone                                | 8.6 ms |
| Regions (planet and Mandelbox)                 | 26 ms  |
| Regions, every region the Mandelbox            | 37 ms  |
| Regions, region search stubbed out (wrong image) | 10 ms  |

Rays take no more steps with regions (76 against 84 per pixel), and the walk
(`sdeWorldWalk`) already leaves only about two full searches per pixel, yet the
search is the whole difference.

## What it did

`mf_bake_regions` (API v10) records, at voxel centres, the grid cube of the
region there and how far it alone decides the world (`sdeRegionWalkAt`, the
walk's own formula). ManifoldWorld bakes 64^3 voxels of `region_size` / 32
(3 km) around the viewer on the WorkerThreadPool against a clone, rebakes after
a quarter of the grid or any fractal change, and gives the shader a 3D texture.
Each step seeds its walk from its voxel when that leaves more reach, so results
stay exactly `sdeWorld`'s. Not in the editor (no viewer there).

## Result

| View (1908x960)              | Bake off | Bake on |
|------------------------------|----------|---------|
| 150 m up                     | 36.1 ms  | 30.9 ms |
| Beside a region wall         | 48.7 ms  | 49.7 ms |

Beside the wall the bake halves the searches, but no time goes with them: the
rest pile up on rays running alongside the wall toward the horizon, every step
nearer the wall than a voxel can vouch for (up to 40 m from its centre). A
12 km grid of 4x coarser voxels changed nothing, so coverage isn't it.

## When to revisit

If regions come back into use. Untried: bake the region beyond each voxel's
nearest wall too, so a step near a wall finds the wall from the two sites (one
warp noise, two distances) instead of searching 27 grid cubes. Two earlier
guesses about where the time went were wrong, so measure before building.
