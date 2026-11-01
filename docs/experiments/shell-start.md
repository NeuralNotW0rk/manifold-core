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

## Inner shell: bracket the hit

An inner shell (offset `-m`) gives each ray a depth that is surely in
ground. The check then finds the hit between the two shells with Illinois
regula falsi ("bracket"), or after 3 sphere steps from the outer shell
("hybrid"). A hit counts as *wrong* if it lands more than 1 cm plus two hit
thresholds past the true one.

- **Fractals: it doesn't work.** A fractal's estimate inside rock is divided
  by the scale its folds built up, so it stays near 0 and never reaches `-m`.
  Mandelbox, Mausoleum, Snow and Butterweed have no inner shell at any
  setting tried, and Menger, Sierpinski and Tree only at 0.5 m cells with
  `k = 0.5`. Where it exists, rays bracket past thin features too small to
  have an inner shell: Menger's hybrid put 28 of 553 rays 2 to 17 m too far,
  and Sierpinski's 4 of 282 about 11 m too far.
- **Planet: it works, mostly.** The hybrid takes 27-32% of the camera's
  steps, against 60-96% from the outer shell alone. At 0.5 m cells, 5 rays in
  564 were wrong, by 6-10 cm (termination slack, not skipped ground). At 2 m
  cells, 96 of 663 were wrong: most by under 25 cm, a few by 16-18 m where a
  grazing ray clipped a crest thinner than the inner shell. Eight sphere
  steps instead of three halve those, at 39-44% of the steps. The planet
  can also just be rasterised (see `planet-mesh.md`), which is cheaper still.

## Smooth transitions: where the extra steps go

A scratchpad `band_check.cpp` places 6 viewers where smoothing moves the
ground by over 0.5 m. It marches the same rays in a smooth world and the same
world with sharp joins, filing each step by how far the ray still is from its
own hit. CPU sphere tracing, steps per ray:

| World (viewers 10 m up)                 | Steps | > 2 m | 0.25-2 m | < 0.25 m |
|-----------------------------------------|-------|-------|----------|----------|
| Regions, Mandelbox, 50 m transition     | 62.5  | 37.3  | 17.7     | 7.5      |
| Same, sharp borders                     | 19.5  | 9.6   | 4.5      | 5.4      |
| Intersect, Mandelbox 4x, blend 5 m      | 156.0 | 98.5  | 45.0     | 12.5     |
| Same, blend 0                           | 33.6  | 16.0  | 8.9      | 8.7      |
| Intersect, Butterweed 4x, blend 5 m     | 128.8 | 86.8  | 33.0     | 9.0      |
| Same, blend 0                           | 33.7  | 16.2  | 8.9      | 8.6      |

Smoothing barely changes the last 25 cm. Most of what it adds is more than
2 m from the hit, the part a shell skips. That runs against the guess that
smooth transitions would be as stuck in the final approach as plain fractals.
Not yet checked: whether a shell stays outside the ground under a blend, which
can claim more room than there is.

## Conclusion

On fractals, the shell can't shorten the final approach, and that's where
the steps are. The outer shell alone saves 15-50% of CPU steps. GPU time
didn't follow step counts in the earlier experiments, so it would have to be
measured in Godot before it counts as a win. Tighter fractal estimates, or
fewer evaluations in the last approach, are the levers left.
