# Original Spec (UE5)

> **How to read this.** This is the original specification, written when the plan
> was a UE5-only plugin. Manifold has since become an engine-agnostic core that any
> host can embed, so the UE5 specifics below describe *one possible host*, not
> Manifold itself. The phases still set the order of the roadmap in the README, and the
> maths and pipeline still hold. Where this document and the rules in the README
> disagree, the README wins.
>
> | In this spec (UE5) | In manifold-core |
> | --- | --- |
> | `SdeTerrainCommon.ush` | `manifold/shared/sde_terrain.h`, compiled as both C++ and Slang |
> | `FSdeCarveManager`, `FSdeCarveOp` | `mf_carve_*` in `manifold.h` |
> | `USdeTerrainComponent`, instanced AABB proxies | Manifold supplies chunk bounds as data; each host rasterizes and raymarches them |
> | `PixelDepthOffset` | The host writes depth (`SV_Depth` in the native host) |
> | `USdePhysicsBubbleComponent`, Chaos TriMesh | Manifold meshes (Surface Nets over `mf_sde_eval_batch`); the host cooks the mesh into its own physics (Jolt natively, Chaos in UE) |
> | `UE::Tasks` | A Manifold job thread, or the host's scheduler |
> | NNE / ONNX Runtime | ONNX Runtime inside Manifold, producing textures |
>
> The spec assumes a heightfield world tiled in 2D chunks. Manifold targets fully
> 3D shapes instead, such as small planets around 10 km across, so read "per-chunk
> AABBs" as surface cells from an octree over the SDE, and read "up" as radial.
> Manifold's current terrain is Y-up; the spec's maths uses Z-up.
>
> "Voxel-free" below is a starting preference, not a rule. Where storing the
> field in voxels or bricks would beat evaluating it analytically, such as
> heavily dug regions, it's worth considering.

---

# Technical Specification: Decoupled Implicit SDE Terrain Engine in UE5

This document establishes the architecture, mathematical pipeline, and phase-by-phase implementation plan for building a custom, voxel-free Signed Distance Estimator (SDE) terrain system in Unreal Engine 5. It serves as both an architectural reference and an onboarding context artifact for agent-assisted development in the Antigravity IDE.

---

## 1. Executive Summary & Core Philosophy

* **Voxel-Free Visual Pipeline:** Discrete 3D density grids (voxel volumes) are eliminated from the rendering pass. The mathematical SDE (continuous macro displacement, analytical 3D fractals, and CSG deltas) acts as the single source of truth, rendered via hardware-bounded pixel raymarching.
* **Bounded Physics Bubble:** Chaos physics and AI navmesh require discrete polygons. Rather than meshing the boundless world, geometry extraction (via SIMD Surface Nets / Dual Contouring) is constrained strictly to a moving bounding volume around active physical actors ($\approx 30\text{m} - 50\text{m}$).
* **Native In-Engine ML Decoupling:** Generative macro elevation and hydraulic erosion features operate asynchronously via Unreal's native Neural Network Engine (NNE) / ONNX Runtime. The ML model outputs lightweight 2D texture arrays (height + sediment/drainage masks) consumed by the continuous SDE shader without coupling model inference to frame rendering.

---

## 2. System Architecture

```
                    ┌────────────────────────────────────────┐
                    │    Single Source of Truth: Math SDE    │
                    │   (Base Elevation + Fractal + CSGs)    │
                    └───────────────────┬────────────────────┘
                                        │
        ┌───────────────────────────────┴───────────────────────────────┐
        ▼                                                               ▼
[Visuals: Meshless Raymarcher]                         [Physics: Dynamic Local Window]
• USdeTerrainComponent                                 • USdePhysicsBubbleComponent
• Instanced AABB Bounding Proxies                      • Query radius: ~30-50m around actors
• GBuffer Raymarching via Custom HLSL                  • Fast CPU SIMD/ISPC Surface Nets
• Analytical Gradients -> GBuffer Normals              • Direct cooking to Chaos TriMesh
• PixelDepthOffset for Scene Depth                     • Completely invisible to raster/Lumen
```

---

## 3. Mathematical Foundations

### 3.1 Composite SDE Definition

The world distance field at sample point $p \in \mathbb{R}^3$ combines three structural layers:

1. **Macro Terrain Base:** Bilinear/bicubic sampling of the elevation texture generated via procedural rules or ML diffusion:

   $$d_{\text{macro}}(p) = p_z - \text{SampleElevation}(p_x, p_y)$$

2. **3D Volumetric Fractal:** An analytical distance-estimation fractal (e.g., Mandelbulb, generalized Kleinian, or 3D fractional Brownian motion) evaluating structural crags, strata, and overhangs:

   $$d_{\text{fractal}}(p) = \text{EvaluateFractal}(p, \mathbf{\theta}_{\text{erosion}})$$

   *Where $\mathbf{\theta}_{\text{erosion}}$ modulates noise amplitude based on drainage/sediment masks.*

3. **Analytical CSG Player Carves:**

   $$d_{\text{carves}}(p) = \min_{i \in \text{Carves}} \left( \text{length}(p - c_i) - r_i \right)$$

The final evaluated field is composed via Constructive Solid Geometry (CSG):

$$d_{\text{final}}(p) = \max\left( d_{\text{macro}}(p) + d_{\text{fractal}}(p), -d_{\text{carves}}(p) \right)$$

### 3.2 Analytical Normals (Tetrahedron Technique)

To bypass numeric instability and save texture lookups, normals are derived directly from the distance field gradient using four symmetric evaluations:

$$\mathbf{k}_0 = (1, -1, -1), \quad \mathbf{k}_1 = (-1, -1, 1), \quad \mathbf{k}_2 = (-1, 1, -1), \quad \mathbf{k}_3 = (1, 1, 1)$$

$$\mathbf{n}(p) = \text{normalize}\left( \sum_{i=0}^{3} \mathbf{k}_i \cdot d_{\text{final}}(p + \mathbf{k}_i \cdot \epsilon) \right)$$

*Set $\epsilon \approx 0.001\text{m} - 0.005\text{m}$ depending on ray convergence tolerances.*

---

## 4. Component Implementations

### 4.1 Visual Pipeline (`USdeTerrainComponent`)

* **Bounding Volumes:** An instanced spatial grid of axis-aligned bounding boxes (AABBs) or coarse convex hulls enclosing the active isosurface band.
* **Front-Face Entry Bounds:** The camera ray entry position $t_{\text{near}}$ is determined directly by the rasterized front-faces of the bounding hull; $t_{\text{far}}$ is bounded by the hull's back-face depth.
* **Material Shading / HLSL Raymarch:**

```hlsl
// Pseudocode for Custom HLSL Node / USF
float3 RayOrigin = CameraWorldPosition;
float3 RayDir = normalize(WorldPosition - RayOrigin);
float RayDist = length(WorldPosition - RayOrigin); // Start at box surface
float MaxDist = RayDist + BoxThickness;

bool Hit = false;
float StepDist = 0.0;

for (int i = 0; i < MAX_STEPS; ++i)
{
    float3 P = RayOrigin + RayDir * RayDist;
    float d = EvaluateCompositeSDE(P, ErosionTexture, CSGData);

    if (d < SURF_THRESHOLD)
    {
        Hit = true;
        break;
    }
    RayDist += d * STEP_RELAXATION;
    if (RayDist > MaxDist) break;
}

if (!Hit) clip(-1);

// Write exact depth back into UE5 SceneDepth
PixelDepthOffset = (RayDist - length(WorldPosition - RayOrigin)) * dot(RayDir, CameraForward);
Normal = ComputeTetrahedronNormal(RayOrigin + RayDir * RayDist);
```

### 4.2 Physics Bubble (`USdePhysicsBubbleComponent`)

* **Localized Window:** Bound to the player/vehicle pawn; maintains an active axis-aligned bounds ($\approx 32\text{m}^3$).
* **Meshing Worker:** Evaluates $d_{\text{final}}(p)$ across a uniform grid (e.g., $32\times32\times32$) on a background async task (`UE::Tasks::Launch`).
* **Mesher Algorithm:** Fast Surface Nets or Marching Cubes producing a raw triangle soup (vertices and indices only; no UVs, vertex colors, or tangents required).
* **Chaos Collision Push:**
  * Uses `Chaos::FTriangleMeshImplicitObject` to register the cooked geometry directly to a `UBodySetup`.
  * Physics geometry updates asynchronously without blocking the game or render threads.

### 4.3 Runtime Carve Management (`FSdeCarveManager`)

* **Transient List:** Carve operations are stored as an analytical array of lightweight structs:

```cpp
struct FSdeCarveOp {
    FVector3f Center;
    float Radius;
    uint32 OperationType; // 0 = Subtract Sphere, 1 = Add Sphere, etc.
};
```

* **GPU Dispatch:** Blitted to an instanced `StructuredBuffer` or packed into Custom Primitive Data (CPD) arrays for immediate shader evaluation.
* **Zero Latency:** Shader raymarch reflects carves on the same frame. The `USdePhysicsBubbleComponent` updates its collision mesh 2–3 frames later via background task.

---

## 5. Machine Learning Pipeline Integration (NNE)

```
[PyTorch Prototype] ──(torch.onnx.export)──> [Model.onnx Asset] ──> [UE5 Content Browser]
                                                                            │
                                                                            ▼
                                                                   [UNNEModelData]
                                                                            │
                                                       ┌────────────────────┴────────────────────┐
                                                       ▼                                         ▼
                                              [NNERuntimeORT (DML)]                    [NNE TensorRT]
                                              (AMD / Intel / Cross-GPU)                (NVIDIA Tensor Cores)
```

1. **Model Scope:** 2D heightmap and erosion mask generation (distilled conditional diffusion or flow matching).
2. **Asynchronous Generation:** Model inference runs strictly during chunk boundaries/spatial horizon crossing, generating a $512\times512$ 16-bit float elevation texture + 8-bit RGBA erosion/sediment channels.
3. **Execution Options:**
   * **`NNERuntimeORT`:** Native DirectML backend for vendor-agnostic desktop execution.
   * **`NNERuntimeRDG`:** Dispatches inference directly into Unreal's Render Dependency Graph, outputting straight to a pooled GPU texture format without CPU staging.

---

## 6. Implementation Roadmap

### Phase 1: Mathematical Raymarcher Spike (Visual Proof of Concept)

* [ ] Create an empty UE5 C++ project.
* [ ] Create a custom HLSL include file (`SdeTerrainCommon.ush`) implementing:
  * A basic spherical/planar SDE.
  * A 3D fractal noise function (e.g., Perlin-Worley or Mandelbulb slice).
  * The tetrahedron normal estimation function.
* [ ] Set up an unlit/default material with a Custom Node calling the shader.
* [ ] Apply material to a standard UE5 cube; verify sphere tracing, edge clamping, and `PixelDepthOffset` depth alignment against standard scene meshes.

### Phase 2: Primitive Proxy & CSG Deformation

* [ ] Implement `USdeTerrainComponent` derived from `UPrimitiveComponent`.
* [ ] Set up dynamic chunking with instanced bounding boxes matching local fractal bounds.
* [ ] Implement `FSdeCarveManager` to manage an array of sphere carves.
* [ ] Pass carve parameters to the material via a `StructuredBuffer` or Custom Primitive Data.
* [ ] Implement a dynamic mining raycast/click event that appends carves to verify real-time carving.

### Phase 3: Decoupled Chaos Physics Bubble

* [ ] Implement an asynchronous background worker using `UE::Tasks`.
* [ ] Build a lightweight C++ Surface Nets or Marching Cubes kernel evaluating the SDE + active carves.
* [ ] Build a procedural collision-only component (`USdePhysicsBubbleComponent`) following the player pawn.
* [ ] Bind generated triangles to `Chaos::FTriangleMeshImplicitObject` and verify character movement, jumping, and physical projectile interaction inside carved tunnels.

### Phase 4: Macro Elevation & Neural Network Integration

* [ ] Implement 2D height displacement in the SDE sampling a local `Texture2D`.
* [ ] Enable the `NNE` (Neural Network Engine) plugin in UE5.
* [ ] Export a prototype model (or procedural noise fallback) to `.onnx` and import as `UNNEModelData`.
* [ ] Set up asynchronous background tensor inference dispatch; populate the terrain elevation texture on tile boundaries.
