// Where water goes, on any grid, and the planet's coarse landscape network.
//
// route() floods a grid from its outlets (a priority-flood) and gives every
// node its water level and the node its water flows to; erosion.cpp's
// cube-sphere and the coarse network below share it. The coarse network
// (mf_planet_drainage, and the first stage of mf_erode_planet) is an
// irregular mesh of nodes over the sphere carrying the large-scale
// processes: river incision and hillslope creep over time.
#pragma once

#include "manifold.h"
#include "sde/sde_cpu.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <queue>
#include <utility>
#include <vector>

namespace manifold {

constexpr uint32_t kNoNode = 0xffffffffu;

// Where water stands and where it goes.
struct Routing {
    // The water surface: the sea level, a lake's spill height, or the ground
    // itself where it's dry. Always the ground without standing water.
    std::vector<float> level;
    // Lake nodes: the dry rim node their lake spills over. kNoNode at sea,
    // on dry ground, and everywhere without standing water.
    std::vector<uint32_t> spill;
    // Every node: the next one along the way to an outlet; kNoNode at one.
    std::vector<uint32_t> down;
    // Every node after the one it drains to: forwards runs from the outlets
    // up, backwards from the ridges down.
    std::vector<uint32_t> order;
    // Nodes water stood on when routed (level over the ground then).
    std::vector<uint8_t> standing;

    // Whether water stands on node i, as routed. Not level against the
    // ground now: erosion after routing lowers dry ground under its old
    // level, which would read as water (droplets then stopped in their own
    // tracks, and stream power cut only down to a lowered neighbour's old
    // height).
    bool wet(size_t i) const { return standing[i] != 0; }
};

// Each node after the one it drains to, outlets (down == kNoNode) first.
std::vector<uint32_t> stackOrder(const std::vector<uint32_t>& down);

// Floods heights inwards from its outlets, lowest first, so each node
// learns the lowest level water can drain away from it at.
//
// Outlets: with standing water, every node under sea_level (the sea); and
// any listed in outlets, where water leaves at the ground's own height (a
// map's edge, a gap in the surface). With none of either, the lowest node.
//
// With standing water, closed basins hold lakes up to the lowest point of
// their rims; lake nodes drain along the flood towards that rim, and dry
// nodes down their steepest slope to a node the flood reached before them
// (onto a lake's surface, if it's one).
//
// Without, no water stands: a basin's nodes drain down their steepest slope
// to its bottom, which drains over the rim's lowest point as the lake would
// have, so water still finds its way out but the basin stays dry.
//
// Either way the links form a tree rooted at the outlets. Every node must
// be reachable from them. neighbours(c, f) calls f(nb, 1 / metres to nb)
// for each neighbour of c (repeats and c itself are skipped).
template <class Neighbours>
Routing route(const std::vector<float>& heights, float seaLevel, bool standing, Neighbours&& neighbours,
              const std::vector<uint32_t>* outlets = nullptr)
{
    const size_t count = heights.size();
    Routing w;
    w.level.assign(count, 0.0f);
    w.down.assign(count, kNoNode);
    w.spill.assign(count, kNoNode);
    std::vector<uint32_t> flooded;               // the order the flood reached nodes in
    flooded.reserve(count);
    std::vector<uint8_t> closed(count, 0);
    // Open holds dry nodes by height; the pit queue holds nodes under
    // water, which all share the level of the one that reached them, so
    // need no sorting (the "improved" priority-flood, Barnes, Lehman and
    // Mulla 2014).
    using Entry = std::pair<float, uint32_t>;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> open;
    std::vector<uint32_t> pit;
    size_t head = 0;
    if (standing)
        for (size_t i = 0; i < count; ++i)
            if (heights[i] < seaLevel) {
                closed[i] = 1;
                w.level[i] = seaLevel;
                pit.push_back(uint32_t(i));
            }
    // Listed outlets are dry ground the flood starts from, taken lowest
    // first like any other, so water leaves by the lowest it can reach.
    bool seeded = !pit.empty();
    if (outlets)
        for (uint32_t o : *outlets) {
            if (closed[o])
                continue;
            closed[o] = 1;
            w.level[o] = heights[o];
            open.push({heights[o], o});
            seeded = true;
        }
    if (!seeded) {
        const size_t lowest = size_t(std::min_element(heights.begin(), heights.end()) - heights.begin());
        closed[lowest] = 1;
        w.level[lowest] = heights[lowest];
        pit.push_back(uint32_t(lowest));
    }
    for (;;) {
        uint32_t c;
        if (head < pit.size()) {
            c = pit[head++];
        } else {
            if (open.empty())
                break;
            pit.clear();
            head = 0;
            c = open.top().second;
            open.pop();
        }
        flooded.push_back(c);
        const float level = w.level[c];
        const bool wet = level > heights[c];
        neighbours(c, [&](uint32_t nb, float) {
            if (closed[nb])
                return;
            closed[nb] = 1;
            w.down[nb] = c;
            if (heights[nb] < level) {
                // Under the water around c: the same lake, or a new one
                // spilling over c.
                w.level[nb] = level;
                w.spill[nb] = wet ? w.spill[c] : c;
                pit.push_back(nb);
            } else {
                w.level[nb] = heights[nb];
                open.push({heights[nb], nb});
            }
        });
    }

    // The flood links each node to whichever neighbour reached it first,
    // which on dry ground runs along the grid's rows. Dry nodes drain
    // instead down their steepest slope to a neighbour reached before them,
    // so the links still only point earlier and form a tree.
    std::vector<uint32_t> rank(count);
    for (size_t k = 0; k < flooded.size(); ++k)
        rank[flooded[k]] = uint32_t(k);
    for (uint32_t c : flooded) {
        if (w.down[c] == kNoNode)
            continue;
        const bool lake = w.level[c] > heights[c];
        if (lake && standing)
            continue; // lakes keep their way out
        // Dry: the steepest neighbour reached earlier (water stands on it
        // only with standing water). In a dry basin: the steepest neighbour
        // lower down, which is in the same basin, or if none (its bottom)
        // the rim. Rims only ever lead to rims reached earlier, so there are
        // no loops.
        float steepest = -std::numeric_limits<float>::infinity();
        uint32_t best = kNoNode;
        neighbours(c, [&](uint32_t nb, float invDistance) {
            if (nb == c)
                return;
            if (lake ? !(heights[nb] < heights[c]) : rank[nb] >= rank[c])
                return;
            const float to = standing ? w.level[nb] : heights[nb];
            const float slope = (heights[c] - to) * invDistance;
            if (slope > steepest) {
                steepest = slope;
                best = nb;
            }
        });
        if (best != kNoNode)
            w.down[c] = best;
        else if (lake)
            w.down[c] = w.spill[c];
    }
    if (standing) {
        w.order = std::move(flooded);
    } else {
        w.level = heights;
        w.spill.assign(count, kNoNode);
        w.order = stackOrder(w.down);
    }
    w.standing.resize(count);
    for (size_t i = 0; i < count; ++i)
        w.standing[i] = w.level[i] > heights[i] ? 1 : 0;
    return w;
}

// Square metres draining through each node, its own (area) included.
std::vector<float> drainageArea(const Routing& w, const std::vector<float>& area);

struct SphereMesh {
    std::vector<sde::float3> dirs;   // unit directions from the planet's centre
    std::vector<uint32_t> start;     // node i's neighbours are adj[start[i] .. start[i + 1])
    std::vector<uint32_t> adj;
    std::vector<uint32_t> triangles; // 3 nodes each
    std::vector<float> area;         // square metres of ground each node stands for; they sum to the sphere's
    float spacing = 0.0f;            // mean metres between neighbours
    float radius = 0.0f;

    // neighbours(c, f) for route().
    template <class F>
    void neighbours(uint32_t c, F&& f) const
    {
        for (uint32_t k = start[c]; k < start[c + 1]; ++k)
            f(adj[k], 1.0f / (radius * sde::length(dirs[c] - dirs[adj[k]])));
    }
};

// A geodesic sphere (an icosahedron, its faces cut into frequency^2
// triangles) of radius metres, each node then moved at random in its
// tangent plane by up to jitter times the spacing.
SphereMesh makeSphereMesh(uint32_t frequency, float radius, float jitter, uint32_t seed);

// The frequency that puts neighbours about spacing metres apart on a sphere
// of radius metres; 0 if that's more than kMaxDrainageFrequency.
uint32_t sphereFrequency(float radius, float spacing);
constexpr uint32_t kMaxDrainageFrequency = 640; // about 4.1 million nodes

// The planet's bare ground as a network spacing metres apart sees it: its
// noise with only the octaves at least two spacings across (finer ones are
// their average), so no node stands on a bump its neighbours can't see.
float coarsePlanetHeight(const sde::SdePlanet& planet, sde::float3 dir, float spacing);

struct DrainageNetwork {
    SphereMesh mesh;
    std::vector<float> initial;     // coarsePlanetHeight at each node
    std::vector<float> heights;     // ground, metres above the planet's radius; initial unless it eroded
    std::vector<float> levels;      // water surface; the ground where dry
    std::vector<uint32_t> drainsTo; // next node towards an outlet; kNoNode at one
    std::vector<float> drainage;    // square metres draining through each node, its own included
};

// The planet's bare ground on a sphere mesh, routed. params must be valid.
DrainageNetwork planetDrainage(const sde::SdePlanet& planet, const mf_drainage_params& params);

// The same, then eroded for params.duration years: each step routes the
// water, cuts channels by stream power and creeps hillslopes by diffusion.
// params must be valid (with duration > 0).
DrainageNetwork evolveLandscape(const sde::SdePlanet& planet, const mf_landscape_params& params, bool standing,
                                float seaLevel);

// Smooth values between a mesh's nodes, at any direction: a Gaussian
// average over the nearest node and its neighbours. Nearby directions in a
// row are quick (the nearest is found by walking from the last).
class MeshSampler {
public:
    explicit MeshSampler(const SphereMesh& mesh);
    float operator()(sde::float3 dir, const std::vector<float>& values);
    // Starts the next walk from the first node, so what a run of directions
    // gets doesn't depend on what came before it.
    void reset() { at_ = 0; }

private:
    const SphereMesh& mesh_;
    uint32_t at_ = 0;
    float invWidth2_;
};

bool isValid(const mf_drainage_params& p, float radius);
bool isValid(const mf_landscape_params& p, float radius);

} // namespace manifold
