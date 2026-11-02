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

GPU ms, 150 m transition, native 1152x648, RTX 4070 Ti SUPER:

| Camera | Smooth | 1 slice | K 5 | K 10 | K 20 | K 40 |
|---|---|---|---|---|---|---|
| Border (`-1206.921,1620.154,1554.671,-0.45783,-0.65717,0.59876`) | 94.7 | 68.4 | 73.8 | 75.9 | 79.9 | 86.8 |
| Griffin's (`-749.934,1565.208,2031.958,-0.70446,-0.05892,-0.70730`) | 50.8 | 38.1 | 44.2 | 43.7 | 43.6 | 44.7 |

At Griffin's camera, K 10 looks close to smooth: the ground keeps its morph,
and a few fractal shards near the wall show cuts. The 1-slice band shows
terraces. At the border camera the ground itself disagrees by more than 10 m
in places, so K 10 cuts ledges into the nearby ground.

Two things keep large K from matching smooth: the weights are by plane
distance, not smooth's measure, and dividing by the slope bound adds steps,
which darkens surfaces through step_occlusion (K 40 at the border camera
renders visibly darker).

## Open

- Count steps for step_occlusion before the slope division, so shading
  doesn't depend on K.
- Weights by smooth's measure, if large K should look like smooth.
- The CPU (collision, queries) still uses the plain weighted mean.
