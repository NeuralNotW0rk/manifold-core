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

## Open

- Make "smooth through the cell walk" its own mode, with no reach: the CPU
  would need the same plane-distance weights so collision matches.
- More than 3 neighbours in a band are left out (where 4 or more regions
  meet).
- Why the cell walk takes more steps on fractal faces than the smooth walk
  (relaxation resets at cell exits, or the band edge as a join).
