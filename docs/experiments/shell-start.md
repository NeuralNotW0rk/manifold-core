# Experiment: start rays at an inflated mesh shell

2026-11-01, branch `experiment/shell-start` (off `lod-chunks`). CPU only so
far; the Godot side isn't built.

## Why try it

Chunks-only rendering was fast but looked worse than the march. The
mesh-guided march (depth from surface meshes, pushed back by a margin) failed
because a thin arch narrower than a cell never makes it into a surface mesh,
so no pushback can save it. Meshing the shell where the estimate equals a
margin `m` instead turns thin features into fat ones: a ray can start where it
meets the shell, and the march still decides the image.

If a cell holds ground, its corners are at most a cell diagonal from it, and
the estimate never claims more room than there is, so with `m >= cell * sqrt(3)`
every such cell lies wholly inside the shell. Surface Nets keeps the mesh out
of cells whose corners are all inside, so the shell can't pass through ground.

## What it does

`mf_mesh_params.offset` (metres) and `mf_lod_params.shell_cells` (per level,
in that level's cells) mesh the shell; MF_API_VERSION 11. `testMeshShell`
checks that rays meet a `cell * sqrt(3)` shell before the surface, with a
carve.

The check (a scratchpad `shell_check.cpp`): default planet of 2500 m, each
preset at the planet's radius, 3 viewers per case, about 300 rays each, biased
toward the ground. A shell mesh is built over 128^3 cells around each viewer.
A ray is *late* if it meets the true surface (`mf_raycast`) before the shell.
Steps are CPU sphere-tracing evaluations to the hit, from the camera and from
the shell. There's no relaxation and no cell walk, so these are a proxy for
GPU cost.

## Result

Correctness: no late rays at `k = shell_cells = 1` in any case: every preset,
0.5 to 8 m cells, viewers 3 to 150 m up, plus regions. At `k = 0.5`, one
Butterweed ray in about 1100 was late, by 0.5 m, from 150 m up. At `k = 0.25`,
several presets were late. The `sqrt(3)` bound is about 2x more than needed.

Savings: modest. Share of steps left when starting at the shell, `k = 0.5`:

| World         | 10 m up, 0.5 m cells | 10 m up, 2 m cells | 150 m up, 8 m cells |
|---------------|------|------|------|
| Planet only   | 0.73 (3 m up) | 0.96 (3 m up) | 0.64 |
| Mandelbox     | 0.70 | 0.86 | 0.74 |
| Menger        | 0.61 | 0.73 | |
| Sierpinski    | 0.53 | 0.65 | |
| Mausoleum     | 0.49 | 0.72 | 0.65 |
| Tree          | 0.65 | 0.83 | |
| Snow          | 0.53 | 0.61 | |
| Butterweed    | 0.58 | 0.66 | 0.60 |
| Mandelbox, regions | 0.55 | 0.76 | |

The shell skips the empty-space approach, but most steps are the final
approach. Near a surface, sphere tracing closes the gap by a fixed fraction
per step, so the steps from the shell grow with log(m / hit threshold). The
underestimating estimates make it worse: the planet's 0.35 scale puts a
shell at `m` about `m / 0.35` metres out, and a viewer 3 m up with 1 m cells
was already inside a `k = 1.75` shell.

The shells are lighter than surface meshes on detailed fractals (Butterweed
at 0.5 m: 1.39 M triangles for the surface, 160 k for a `k = 0.5` shell),
because inflating fills small gaps.

Not covered: intersect and blend. Mandelbox with intersect at blend 0 and 5
gave numbers identical to replace at these viewers, so the planet probably
never reached them. Level seams and the GPU are also untested.

## What would make it pay

- An inner shell (offset `-m`) brackets the hit between two depths, so the
  last approach could bisect instead of creeping. The earlier GPU bracket
  attempt was slower (walk cache, divergence); it would need re-measuring.
- Tighter distance estimates shorten the tail with or without a shell.
