// The coarse drainage network: a jittered geodesic sphere, the planet's
// ground sampled at its nodes, and a priority-flood from the sea (as
// erosion.cpp floods the cube-sphere's texels) giving each node its water
// level, the node its water flows to, and the area draining through it.
//
// Why a geodesic sphere: it covers the planet with nodes about equally far
// apart and no seams, and its triangles give each node its neighbours
// without a triangulation. Why jitter: on a regular mesh, water can only
// leave a node in six directions, so rivers run in straight steps along its
// rows; moving each node at random breaks the rows up.
#include "drainage.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <queue>
#include <unordered_map>
#include <utility>

namespace manifold {
namespace {

using sde::float3;

constexpr uint32_t kNone = 0xffffffffu;
constexpr float kPi = 3.14159265f;

float3 cross(float3 a, float3 b)
{
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

float3 normalize(float3 v)
{
    return v * (1.0f / sde::length(v));
}

// Two values in [0, 1) for node i, independent of the order nodes are made in.
void nodeRandom(uint32_t i, uint32_t seed, float& u, float& v)
{
    const uint32_t a = sde::sdeHash(i * 2u + 0x9e3779b9u * seed);
    const uint32_t b = sde::sdeHash(a ^ (i * 2u + 1u));
    u = float(a >> 8) * (1.0f / 16777216.0f);
    v = float(b >> 8) * (1.0f / 16777216.0f);
}

// The icosahedron: 12 corners, 20 faces wound anticlockwise seen from outside.
void icosahedron(float3 corners[12], uint32_t faces[20][3])
{
    const float t = 1.61803399f; // the golden ratio
    const float3 c[12] = {{-1, t, 0}, {1, t, 0}, {-1, -t, 0}, {1, -t, 0}, {0, -1, t}, {0, 1, t},
                          {0, -1, -t}, {0, 1, -t}, {t, 0, -1}, {t, 0, 1}, {-t, 0, -1}, {-t, 0, 1}};
    for (int i = 0; i < 12; ++i)
        corners[i] = normalize(c[i]);
    const uint32_t f[20][3] = {{0, 11, 5}, {0, 5, 1},  {0, 1, 7},   {0, 7, 10}, {0, 10, 11},
                               {1, 5, 9},  {5, 11, 4}, {11, 10, 2}, {10, 7, 6}, {7, 1, 8},
                               {3, 9, 4},  {3, 4, 2},  {3, 2, 6},   {3, 6, 8},  {3, 8, 9},
                               {4, 9, 5},  {2, 4, 11}, {6, 2, 10},  {8, 6, 7},  {9, 8, 1}};
    for (int i = 0; i < 20; ++i)
        for (int k = 0; k < 3; ++k)
            faces[i][k] = f[i][k];
}

} // namespace

uint32_t sphereFrequency(float radius, float spacing)
{
    // Nodes on a triangular lattice spacing apart each stand for
    // (sqrt(3) / 2) spacing^2 of ground; a geodesic sphere of frequency f
    // has 10 f^2 + 2 nodes.
    const double nodes = 4.0 * double(kPi) * double(radius) * double(radius)
                       / (0.8660254 * double(spacing) * double(spacing));
    const double f = std::round(std::sqrt(std::max(nodes - 2.0, 10.0) / 10.0));
    return f > double(kMaxDrainageFrequency) ? 0u : uint32_t(std::max(f, 1.0));
}

SphereMesh makeSphereMesh(uint32_t frequency, float radius, float jitter, uint32_t seed)
{
    float3 corners[12];
    uint32_t faces[20][3];
    icosahedron(corners, faces);
    const uint32_t f = frequency;

    SphereMesh m;
    m.dirs.reserve(size_t(10) * f * f + 2);
    m.triangles.reserve(size_t(20) * f * f * 3);
    // A node on a corner or an edge belongs to several faces. Each node is a
    // weighted sum of the corners it lies between, the weights summing to f,
    // and the same (corner, weight) pairs name it from any face.
    std::unordered_map<uint64_t, uint32_t> ids;
    std::vector<uint32_t> local; // a face's nodes by row i, column j
    for (const auto& face : faces) {
        local.assign(size_t(f + 1) * (f + 1), kNone);
        for (uint32_t i = 0; i <= f; ++i)
            for (uint32_t j = 0; i + j <= f; ++j) {
                const uint32_t w[3] = {f - i - j, i, j};
                std::pair<uint32_t, uint32_t> parts[3];
                int n = 0;
                for (int k = 0; k < 3; ++k)
                    if (w[k])
                        parts[n++] = {face[k], w[k]};
                std::sort(parts, parts + n);
                uint64_t key = 0;
                for (int k = 0; k < n; ++k)
                    key = (key << 16) | (uint64_t(parts[k].first) << 11) | parts[k].second;
                auto [it, made] = ids.try_emplace(key, uint32_t(m.dirs.size()));
                if (made) {
                    const float3 p = corners[face[0]] * float(w[0]) + corners[face[1]] * float(w[1])
                                   + corners[face[2]] * float(w[2]);
                    m.dirs.push_back(normalize(p));
                }
                local[size_t(i) * (f + 1) + j] = it->second;
            }
        auto at = [&](uint32_t i, uint32_t j) { return local[size_t(i) * (f + 1) + j]; };
        for (uint32_t i = 0; i < f; ++i)
            for (uint32_t j = 0; i + j < f; ++j) {
                m.triangles.insert(m.triangles.end(), {at(i, j), at(i + 1, j), at(i, j + 1)});
                if (i + j + 1 < f)
                    m.triangles.insert(m.triangles.end(), {at(i + 1, j), at(i + 1, j + 1), at(i, j + 1)});
            }
    }
    const uint32_t count = uint32_t(m.dirs.size());

    // Neighbours: every edge of every triangle, both ways.
    std::vector<std::pair<uint32_t, uint32_t>> edges;
    edges.reserve(m.triangles.size() * 2);
    for (size_t t = 0; t < m.triangles.size(); t += 3)
        for (int k = 0; k < 3; ++k) {
            const uint32_t a = m.triangles[t + k];
            const uint32_t b = m.triangles[t + (k + 1) % 3];
            edges.push_back({a, b});
            edges.push_back({b, a});
        }
    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    m.start.assign(size_t(count) + 1, 0);
    m.adj.resize(edges.size());
    for (size_t e = 0; e < edges.size(); ++e) {
        ++m.start[edges[e].first + 1];
        m.adj[e] = edges[e].second;
    }
    for (uint32_t i = 0; i < count; ++i)
        m.start[i + 1] += m.start[i];

    double total = 0.0;
    for (size_t e = 0; e < edges.size(); ++e)
        total += sde::length(m.dirs[edges[e].first] - m.dirs[edges[e].second]);
    m.spacing = float(total / double(edges.size())) * radius;

    // Jitter: up to jitter * spacing in a random direction, uniform over the
    // disc, in the node's tangent plane.
    if (jitter > 0.0f) {
        const float reach = jitter * m.spacing / radius;
        for (uint32_t i = 0; i < count; ++i) {
            const float3 d = m.dirs[i];
            const float3 helper = std::fabs(d.x) < 0.9f ? float3(1, 0, 0) : float3(0, 1, 0);
            const float3 t1 = normalize(cross(d, helper));
            const float3 t2 = cross(d, t1);
            float u, v;
            nodeRandom(i, seed, u, v);
            const float r = reach * std::sqrt(u);
            const float a = 2.0f * kPi * v;
            m.dirs[i] = normalize(d + t1 * (r * std::cos(a)) + t2 * (r * std::sin(a)));
        }
    }

    // Each node stands for a third of the triangles around it, scaled so
    // the areas add up to the sphere's (flat triangles fall a little short).
    m.area.assign(count, 0.0f);
    std::vector<double> area(count, 0.0);
    double sum = 0.0;
    for (size_t t = 0; t < m.triangles.size(); t += 3) {
        const uint32_t a = m.triangles[t], b = m.triangles[t + 1], c = m.triangles[t + 2];
        const double s = 0.5 * sde::length(cross(m.dirs[b] - m.dirs[a], m.dirs[c] - m.dirs[a]));
        sum += s;
        for (uint32_t n : {a, b, c})
            area[n] += s / 3.0;
    }
    const double scale = 4.0 * double(kPi) * double(radius) * double(radius) / sum;
    for (uint32_t i = 0; i < count; ++i)
        m.area[i] = float(area[i] * scale);
    return m;
}

bool isValid(const mf_drainage_params& p, float radius)
{
    return p.spacing > 0.0f && std::isfinite(p.spacing) && p.jitter >= 0.0f && p.jitter <= 0.4f
        && std::isfinite(p.sea_level) && sphereFrequency(radius, p.spacing) != 0u;
}

DrainageNetwork planetDrainage(const sde::SdePlanet& planet, const mf_drainage_params& params)
{
    DrainageNetwork net;
    net.mesh = makeSphereMesh(sphereFrequency(planet.radius, params.spacing), planet.radius, params.jitter,
                              params.seed);
    const SphereMesh& m = net.mesh;
    const size_t count = m.dirs.size();

    sde::SdePlanet bare = planet;
    bare.erosion = nullptr;
    bare.erosionSize = 0u;
    net.heights.resize(count);
    for (size_t i = 0; i < count; ++i)
        net.heights[i] = sde::sdePlanetHeight(bare, m.dirs[i]);
    const std::vector<float>& heights = net.heights;

    // The flood: as erosion.cpp's, over the mesh's neighbours. Open holds
    // dry nodes by height; the pit queue holds nodes under water, which all
    // share the level of the one that reached them, so need no sorting.
    std::vector<float>& level = net.levels;
    std::vector<uint32_t>& down = net.drainsTo;
    level.assign(count, 0.0f);
    down.assign(count, kNone);
    std::vector<uint32_t> order;
    order.reserve(count);
    std::vector<uint8_t> closed(count, 0);
    using Entry = std::pair<float, uint32_t>;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> open;
    std::vector<uint32_t> pit;
    size_t head = 0;
    for (size_t i = 0; i < count; ++i)
        if (heights[i] < params.sea_level) {
            closed[i] = 1;
            level[i] = params.sea_level;
            pit.push_back(uint32_t(i));
        }
    if (pit.empty()) {
        const size_t lowest = size_t(std::min_element(heights.begin(), heights.end()) - heights.begin());
        closed[lowest] = 1;
        level[lowest] = heights[lowest];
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
        order.push_back(c);
        for (uint32_t k = m.start[c]; k < m.start[c + 1]; ++k) {
            const uint32_t nb = m.adj[k];
            if (closed[nb])
                continue;
            closed[nb] = 1;
            down[nb] = c;
            if (heights[nb] < level[c]) {
                level[nb] = level[c]; // under the same water, or a new lake spilling over c
                pit.push_back(nb);
            } else {
                level[nb] = heights[nb];
                open.push({heights[nb], nb});
            }
        }
    }

    // The flood links each node to whichever neighbour reached it first.
    // Dry nodes drain instead down their steepest slope to a neighbour
    // reached before them (onto a lake's surface, if it's one), so links
    // still point earlier in order and form a tree. Lakes keep their way out.
    std::vector<uint32_t> rank(count);
    for (size_t k = 0; k < order.size(); ++k)
        rank[order[k]] = uint32_t(k);
    for (uint32_t c : order) {
        if (down[c] == kNone || level[c] > heights[c])
            continue;
        float steepest = -std::numeric_limits<float>::infinity();
        for (uint32_t k = m.start[c]; k < m.start[c + 1]; ++k) {
            const uint32_t nb = m.adj[k];
            if (rank[nb] >= rank[c])
                continue;
            const float slope = (heights[c] - level[nb]) / sde::length(m.dirs[c] - m.dirs[nb]);
            if (slope > steepest) {
                steepest = slope;
                down[c] = nb;
            }
        }
    }

    // Area drained: each node's own passed down the tree, ridges first.
    net.drainage = m.area;
    for (size_t k = order.size(); k-- > 0;) {
        const uint32_t c = order[k];
        if (down[c] != kNone)
            net.drainage[down[c]] += net.drainage[c];
    }
    return net;
}

} // namespace manifold
