# Experiment: raymarch inside surface cells drawn as boxes

2026-10-27, commit `1dd8c02` on the `experiment/cell-proxies` branch (based on
`4636a62`, native host). Not merged; this note is the record.

## What it did

The native host draws a fullscreen sky, then each cell from `mf_surface_cells` as an
instanced box whose fragment shader marches only the ray's stretch inside the box
and writes depth (reversed-Z, infinite far). Cells are rebuilt when carves or the
planet change, or when the camera moves further than the nearest cell size.

## Result

The image is correct, but it is slower than the fullscreen raymarcher in every view
measured (Debug, RTX 4070 Ti SUPER, fps):

| Setup                        | Ground (0 / 200 carves) | Orbit |
|------------------------------|-------------------------|-------|
| Fullscreen raymarch          | 157 / 157               | 198   |
| Cells, detail 0.1            | 19 / 17                 | 39    |
| Cells, detail 1.0, 4 m min   | 45 / 41                 | 81    |

- Cells, shader exits at once: 4600 (rasterising boxes is free)
- Cells, march, no shading: 28 (detail 0.1), 65 (detail 1.0)

## Why

Each box restarts the march and pays an entry evaluation, and writing `SV_Depth`
disables early depth rejection, so every box along a ray runs the shader. Skipping
boxes entered inside rock barely helped. Mainly, `sdePlanet` already returns the
exact distance to the terrain shell from outside it, so the empty space cells would
skip was already almost free.

## When to revisit

Cell proxies should pay off for expensive fields with weak bounds (fractals).
Untried:

- Front faces with conservative depth (`SV_DepthLessEqual`) and front-to-back order
  to restore early rejection.
- A depth-only box pass that sets each pixel's ray start for one fullscreen march.
