// Carve grid lookup, shared like sde_terrain.h (include that first).
//
// Every engine binds buffers differently (Vulkan device addresses, D3D
// StructuredBuffers, Godot storage buffers, plain arrays on the CPU), so this
// file never touches memory itself. Before including it, the host defines:
//
//   struct SdeCarveGrid { ...; uint cellMask; uint globalCount; uint listedCount; };
//   SdeCarveCell sdeLoadCarveCell(SdeCarveGrid grid, uint slot);  // slot <= cellMask
//   SdeCarve sdeLoadCarve(SdeCarveGrid grid, uint index);         // globals first, then cell lists
//
// with the data from mf_get_carve_grid. SdeCarveGrid may hold whatever handles
// the loaders need; listedCount counts the carves in cell lists, duplicates
// included.
#ifndef SDE_CARVE_GRID_H
#define SDE_CARVE_GRID_H

// The carved field: d with every carve that can reach p subtracted.
SDE_FN float sdeApplyCarveGrid(float d, float3 p, SdeCarveGrid grid)
{
    for (uint i = 0u; i < grid.globalCount; i++)
        d = sdeApplyCarve(d, p, sdeLoadCarve(grid, i));
    if (grid.listedCount == 0u)
        return d;

    int ix = sdeCarveCellCoord(p.x);
    int iy = sdeCarveCellCoord(p.y);
    int iz = sdeCarveCellCoord(p.z);
    SdeCarveCell cell = sdeLoadCarveCell(grid, sdeCarveSlot(ix, iy, iz, grid.cellMask));
    for (uint j = 0u; j < cell.count; j++)
        d = sdeApplyCarve(d, p, sdeLoadCarve(grid, cell.offset + j));

    // In air, unlisted carves can't matter: p is outside their spheres. In rock,
    // an unlisted carve's wall may be nearer than the terrain says. Its padded
    // sphere misses this cell, so that wall is at least the margin plus p's
    // distance to the cell faces away; capping depth there keeps d conservative.
    float lx = p.x - float(ix) * kSdeCarveCellSize;
    float ly = p.y - float(iy) * kSdeCarveCellSize;
    float lz = p.z - float(iz) * kSdeCarveCellSize;
    float toFace = min(min(min(lx, kSdeCarveCellSize - lx), min(ly, kSdeCarveCellSize - ly)),
                       min(lz, kSdeCarveCellSize - lz));
    return max(d, -(kSdeCarveMargin + toFace));
}

#endif // SDE_CARVE_GRID_H
