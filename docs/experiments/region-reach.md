# Experiment: smooth region bands with a capped blend

2026-11-02, branch `experiment/shell-start`. Godot only (shader); the CPU
keeps the plain weighted mean.

## Why try it

A smooth band is a weighted mean F = sum of w d of the regions' distances.
Its slope has a term (d - F) grad w, so where the regions disagree a lot,
as with a fractal standing in air over the planet, the field goes flat and
rays crawl. Your step-count views showed the extra cost there, on surfaces
that barely look different from the 1-slice band. Near the ground the
regions roughly agree, and that's where the blend shows.

## What it does

`region_reach` K (ManifoldWorld.region_reach, N in game; `SDE_REGION_REACH` in
sde_world.h): F = own + sum of w clamp(d - own, -K, K), from the point's own
region. Where every region is within K of the own region's distance, that is
the weighted mean. Beyond K, the blend moves the surface at most K, and the
rest is a cut at the wall. The slope is at most 1 + 2 n g K, n neighbours and
g the weights' slope, so a band can't flatten more than that.

First through the smooth walk (`sdeRegionsWalk`), with steps capped at the
wall: slower than smooth (border camera 112 to 150 ms against 95), because
rays crawl along walls, as slices did before their joins became exit planes.
Then through the cell walk (terrain.gdshader's `ray_cell`): the wall and the
band's edge are exit planes; weights are per point by plane distance to
each wall (smooth uses the half difference of site distances), up to 3
neighbours; and the field is divided by its slope bound.

## Result

First, with the field divided by its worst slope, 1 + 2 n g K, everywhere
in a band (see the commit history), the fractal's faces in the band took many
more steps. The table below is with the step bound smooth uses (sdeRegionSumFinish):
the spread of the blended values (at most 2 K, and the
regions' own hi - lo), and where every region is air, the nearest
region's distance.

GPU ms, 150 m transition, native 1152x648, RTX 4070 Ti SUPER:

| Camera | Smooth | 1 slice | K 5 | K 10 | K 40 | K 1000 (uncapped) |
|---|---|---|---|---|---|---|
| Border (`-1206.921,1620.154,1554.671,-0.45783,-0.65717,0.59876`) | 94.7 | 68.4 | 67.8 | 70.8 | 70.5 | 70.9 |
| Griffin's (`-749.934,1565.208,2031.958,-0.70446,-0.05892,-0.70730`) | 50.8 | 38.1 | 44.5 | 43.6 | 42.2 | 42.8 |

**The cap doesn't matter; the cell walk does.** At K 1000 nothing is
clamped: it is the smooth band, by plane-distance weights, walked cell by
cell. It costs the same as K 10, and close to the 1-slice band. The smooth
walk searches for regions at every step in a band; the cell walk finds them
once per cell. Its steps are no fewer (the steps view shows more on the
fractal's faces than smooth), but each is cheaper.

Look: at Griffin's camera K 1000 matches smooth by eye; K 10 cuts a few
fractal shards near the wall; the 1-slice band shows terraces. At the
border camera K 1000 differs from smooth in shape, with no seams (plane
weights, at most 3 neighbours); K 10 cuts ledges into the nearby ground,
where the regions disagree by more than 10 m.

## Where the time goes

Same cameras and settings. "No shadows" is `sun_shadows` 0; "march" also has
`debug_cheap_shade` (no normals, openness or fractal material), so it's the
view march and texturing. GPU ms:

| | Full | No shadows | March | Shadows | Shading |
|---|---|---|---|---|---|
| Border, smooth | 94.1 | 64.4 | 57.9 | 29.6 | 6.5 |
| Border, 1 slice | 68.4 | 43.3 | 33.5 | 25.1 | 9.8 |
| Border, smooth by cells (K 1e6) | 70.9 | 43.7 | 35.1 | 27.3 | 8.6 |
| Griffin's, smooth | 50.5 | 30.2 | 23.6 | 20.3 | 6.6 |
| Griffin's, 1 slice | 38.0 | 22.9 | 14.8 | 15.0 | 8.2 |
| Griffin's, smooth by cells | 42.0 | 23.9 | 15.9 | 18.1 | 8.0 |

View-ray steps per pixel (material_view 7, `--mean`): border 166.6 smooth,
137.6 one slice, 166.4 by cells; Griffin's 60.1, 33.0, 57.7. The cell walk
takes as many steps as the smooth walk, just cheaper ones, and only about 2
per pixel end at a cell's exit. The smooth band takes more steps than a
slice (its weights vary, a slice's don't), but the march costs nearly the
same. Sun shadows are now the largest part, about 40% of the frame.

## Open

- Make "smooth through the cell walk" its own mode, with no reach: the CPU
  would need the same plane-distance weights so collision matches.
- More than 3 neighbours in a band are left out (where 4 or more regions
  meet).
- Sun shadows: the largest share now. A smaller sun_march_steps budget
  (96 to 48 cost about 5 ms and was nearly invisible before), or one-sided
  bands, which halve the area where every evaluation pays for two worlds.
