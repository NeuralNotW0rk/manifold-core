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

## Border camera with level-of-detail shells

**Correction:** this section's world is not the scene's. It used
`mf_fractal_preset`'s Mandelbox, fitted inside the planet at 235.8 m per
unit; the scene's is 416.7 m per unit (bound 4417 m). From the camera below
there is mostly sky here, while the scene has ground 1.6 m below. The Godot
section below measures the scene itself.

The preset Mandelbox at the planet's radius, regions at default jitter 0.3,
and the border camera (`--camera
-1206.921,1620.154,1554.671,-0.45783,-0.65717,0.59876`, 75 degree vertical
field of view). A scratchpad `view_check.cpp` meshes the real chunks
(`mf_lod_chunks`, `mf_lod_mesh_chunk` with `shell_cells`: 0.5 m cells,
16-cell chunks). It traces 48x27 pixel rays, sky included: a ray that meets
no shell before leaving the outermost level marches from there to the
fractal's bound. A ray is late if it hits past the camera march's hit.

**Caps.** Each level meshes only outside the finer level's box, so a coarse
shell is open where it meets that box. The camera was 3 m from rock, outside
the level-0 shell but inside every coarser shell (8 to 32 m out). Rays left
the finer box already inside a coarse shell and met it first where they left
it, hundreds of metres past the ground (32 of 140 hits at 50 m). The fix: where
a ray crosses into level L, evaluate L's field (detail = L's cell) at the
crossing; if it's under L's offset, start there. That's one evaluation per
level boundary crossed before the first shell face, counted in the steps
below.

With caps, `k = 1` is safe. A handful of rays end within 2 m of the true hit
at about 320 m, and one misses outright, but each started *before* the true
hit. Those are grazing contacts that a march from another start steps past
(silhouette pixels, not holes). `k = 0.5` is not safe: starts land up to
374 m past the ground.

CPU steps per pixel, `k = 1`, transitions smooth:

| Transition | From camera | Shells, radius 4 (3.6 k chunks, 0.4 M tris) | Shells, radius 8 (25.6 k chunks, 1.5 M tris) |
|------------|------|------------|------------|
| Sharp      | 49.8 | 36.5 (0.73) | 35.7 (0.72) |
| 50 m       | 43.4 | 19.8 (0.46) | 16.2 (0.37) |
| 150 m      | 49.0 | 27.3 (0.56) | 17.1 (0.35) |

Most pixels are sky (about 970 to 1170 of 1296), which shells shorten the most
(150 m: 36 to 10 steps at radius 4). Ground pixels at 150 m: 171 to 144 at
radius 4, 88 at radius 8. Coarse levels' margins grow with their cells, so
denser levels (radius 8) keep more of the saving at distance. Meshing took
3 s (radius 4) and 11-14 s (radius 8) single-threaded for the whole set; a
host meshes chunks on workers and caches them.

Only the view march's steps are counted. The memory notes put the band's GPU
cost about equally in the march, shadows and shading, and mixed-band
evaluations cost about twice a plain one, so the frame-time gain will be well
under these ratios. Shadow rays start inside the shells, so they would need
a separate trick: skip from where they leave a shell to the next shell, as
seen from the sun.

## Godot: the border camera in the scene

`--chunks-start` (world_chunks.gd): ManifoldChunks meshes shells
(`shell_cells` 1, 0.5 m cells, 8 levels, radius 4: 3648 chunks, 0.7 M
triangles, 14 s of worker time). The chunks go on a render layer only a
second camera sees. It sits in a SubViewport with half-float output and
renders front faces only, unshaded, writing each pixel's distance:
`shell_distance.gdshader`. The raymarcher (`shell_start` in
terrain.gdshader) reads the nearest entry over the pixel's 3x3
neighbourhood, because FSR2 jitters its rays.

The camera stands 1.6 m above the ground, inside the finest shell, as a
walking camera nearly always will. So rays don't start at the shell. They
march from the camera, and the first time a step is outside the shell of the
level it's in, they jump: to the next shell entry, to a crossing into a
coarser level already inside its shell, or to where the levels end. The march's
distance is a cheap first test; a second evaluation at the level's detail
(the field the shell was meshed from) confirms it.

Scene world, 150 m smooth transition, native 1152x648, RTX 4070 Ti SUPER, GPU ms:

| | No shells | Shells | Shells, no confirmation (unsafe) |
|---|---|---|---|
| Frame | 92.8 | 96.9 | |
| Frame, sun shadows off | 63.8 | 65.5 | 62.0 |
| Steps per pixel (relaxed steps weighted) | 166.6 | 134.0 | 132.9 |

Images match except that fractal faces are slightly lighter where rays took
fewer steps (step_occlusion). About 70% of the frame jumps. Ground near the
camera is hit before the ray leaves the finest shell.

So 20% fewer steps buys at most 3% of the march, and the confirmation costs
more than that. The steps skipped are cheap: open space, where the region
search is skipped (`sdeRegionClear`). The expensive ones are near surfaces
inside the band, where each evaluation pays for two worlds, and a shell
can't skip those. The jump's own evaluations go through `map`'s full
region search, which the cell walk avoids. Not tried: confirming through
the cell walk's world instead of `map`, and FSR2.

The shell camera's own render is extra on top of these numbers (the GPU time
measured is the main viewport's).

## Conclusion

In the scene at the border camera, shells don't pay: they remove a fifth of
the view march's steps, but only the cheap ones, and the frame gets no
faster. The cost of a smooth band is in evaluating two worlds near the
surface, which no starting point avoids.

On fractals, the shell can't shorten the final approach, and that's where
the steps are. The outer shell alone saves 15-50% of CPU steps. GPU time
didn't follow step counts in the earlier experiments, so it would have to be
measured in Godot before it counts as a win. Tighter fractal estimates, or
fewer evaluations in the last approach, are the levers left.
