// Carve grid lookup, shared like sde_terrain.h (include that first).
//
// Every engine binds buffers differently (Vulkan device addresses, D3D
// StructuredBuffers, Godot storage buffers, plain arrays on the CPU), so this
// file never touches memory itself. Before including it, the host defines:
//
//   struct SdeCarveGrid { ...; uint cellMask; uint globalCount; uint listedCount;
//                         float3 addMin; float3 addMax; };
//   SdeCarveCell sdeLoadCarveCell(SdeCarveGrid grid, uint slot);  // slot <= cellMask
//   SdeCarve sdeLoadCarve(SdeCarveGrid grid, uint index);         // globals first, then cell lists
//
// with the data from mf_get_carve_grid. SdeCarveGrid may hold whatever handles
// the loaders need; listedCount counts the carves in cell lists, duplicates
// included, and addMin/addMax are mf_carve_grid's add_min/add_max.
#ifndef SDE_CARVE_GRID_H
#define SDE_CARVE_GRID_H

// The carved field: d with every carve that can reach p applied in order.
SDE_FN float sdeApplyCarveGrid(float d, float3 p, SdeCarveGrid grid)
{
    if (grid.listedCount == 0u)
    {
        for (uint i = 0u; i < grid.globalCount; i++)
            d = sdeApplyCarve(d, p, sdeLoadCarve(grid, i));
        return d;
    }

    int ix = sdeCarveCellCoord(p.x);
    int iy = sdeCarveCellCoord(p.y);
    int iz = sdeCarveCellCoord(p.z);
    SdeCarveCell cell = sdeLoadCarveCell(grid, sdeCarveSlot(ix, iy, iz, grid.cellMask));
    for (uint j = 0u; j < cell.count; j++)
        d = sdeApplyCarve(d, p, sdeLoadCarve(grid, cell.offset + j));

    // An unlisted carve's padded sphere misses this cell, so it doesn't
    // contain p and its surface is at least the margin plus p's distance to
    // the cell faces away. Within that ball the unlisted carves change no
    // sign, so capping |d| there keeps it conservative. In rock the cap is
    // always needed (an unlisted subtract's wall may be nearer). In air only
    // an unlisted add can bring the surface nearer, so the cap there can grow
    // to the distance to the box around every listed add.
    float lx = p.x - float(ix) * kSdeCarveCellSize;
    float ly = p.y - float(iy) * kSdeCarveCellSize;
    float lz = p.z - float(iz) * kSdeCarveCellSize;
    float toFace = min(min(min(lx, kSdeCarveCellSize - lx), min(ly, kSdeCarveCellSize - ly)),
                       min(lz, kSdeCarveCellSize - lz));
    float reach = kSdeCarveMargin + toFace;
    d = max(d, -reach);
    if (grid.addMin.x <= grid.addMax.x)
    {
        float bx = max(max(grid.addMin.x - p.x, p.x - grid.addMax.x), 0.0f);
        float by = max(max(grid.addMin.y - p.y, p.y - grid.addMax.y), 0.0f);
        float bz = max(max(grid.addMin.z - p.z, p.z - grid.addMax.z), 0.0f);
        d = min(d, max(reach, length(float3(bx, by, bz))));
    }
    return d;
}

#endif // SDE_CARVE_GRID_H
