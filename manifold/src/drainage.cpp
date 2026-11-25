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

constexpr uint32_t kNone = kNoNode;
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
    m.radius = radius;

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

std::vector<uint32_t> stackOrder(const std::vector<uint32_t>& down)
{
    // Donors of each node, counting-sorted, then breadth first from the
    // outlets.
    const size_t count = down.size();
    std::vector<uint32_t> first(count + 1, 0);
    for (uint32_t d : down)
        if (d != kNone)
            ++first[d + 1];
    for (size_t i = 0; i < count; ++i)
        first[i + 1] += first[i];
    std::vector<uint32_t> donors(first[count]);
    std::vector<uint32_t> fill(first.begin(), first.end() - 1);
    for (size_t i = 0; i < count; ++i)
        if (down[i] != kNone)
            donors[fill[down[i]]++] = uint32_t(i);
    std::vector<uint32_t> order;
    order.reserve(count);
    for (size_t i = 0; i < count; ++i)
        if (down[i] == kNone)
            order.push_back(uint32_t(i));
    for (size_t k = 0; k < order.size(); ++k) {
        const uint32_t c = order[k];
        for (uint32_t j = first[c]; j < first[c + 1]; ++j)
            order.push_back(donors[j]);
    }
    return order;
}

std::vector<float> drainageArea(const Routing& w, const std::vector<float>& area)
{
    std::vector<float> drained = area;
    for (size_t k = w.order.size(); k-- > 0;) {
        const uint32_t c = w.order[k];
        if (w.down[c] != kNone)
            drained[w.down[c]] += drained[c];
    }
    return drained;
}

float coarsePlanetHeight(const sde::SdePlanet& planet, sde::float3 dir, float spacing)
{
    // The noise of sdePlanetHeight (keep the two in step), with each octave
    // finer than two spacings replaced by value noise's mean.
    const sde::float3 q = dir * planet.radius;
    const float finest = 0.5f / spacing;
    float sum = 0.0f;
    float norm = 0.0f;
    float amp = 0.5f;
    float freq = planet.frequency;
    for (uint32_t i = 0; i < planet.octaves; i++) {
        sum += amp * (freq <= finest ? sde::sdeValueNoise(q * freq, planet.seed + i * 1013u) : 0.5f);
        norm += amp;
        amp *= 0.5f;
        freq *= 2.0f;
    }
    const float n = sum / std::max(norm, 0.000001f);
    return planet.amplitude * n * n;
}

namespace {

DrainageNetwork bareNetwork(const sde::SdePlanet& planet, float spacing, float jitter, uint32_t seed)
{
    DrainageNetwork net;
    net.mesh = makeSphereMesh(sphereFrequency(planet.radius, spacing), planet.radius, jitter, seed);
    const size_t count = net.mesh.dirs.size();
    net.initial.resize(count);
    for (size_t i = 0; i < count; ++i)
        net.initial[i] = coarsePlanetHeight(planet, net.mesh.dirs[i], net.mesh.spacing);
    net.heights = net.initial;
    return net;
}

Routing routeNetwork(const SphereMesh& m, const std::vector<float>& heights, float seaLevel, bool standing)
{
    return route(heights, seaLevel, standing, [&m](uint32_t c, auto&& f) { m.neighbours(c, f); });
}

void finish(DrainageNetwork& net, Routing w)
{
    net.drainage = drainageArea(w, net.mesh.area);
    net.levels = std::move(w.level);
    net.drainsTo = std::move(w.down);
}

} // namespace

DrainageNetwork planetDrainage(const sde::SdePlanet& planet, const mf_drainage_params& params)
{
    DrainageNetwork net = bareNetwork(planet, params.spacing, params.jitter, params.seed);
    finish(net, routeNetwork(net.mesh, net.heights, params.sea_level, params.standing_water != 0));
    return net;
}

DrainageNetwork evolveLandscape(const sde::SdePlanet& planet, const mf_landscape_params& params, bool standing,
                                float seaLevel)
{
    DrainageNetwork net = bareNetwork(planet, params.spacing, params.jitter, params.seed);
    const SphereMesh& m = net.mesh;
    const size_t count = m.dirs.size();
    std::vector<float>& h = net.heights;

    // Hillslope creep, dh/dt = D * laplacian(h). On a mesh about evenly
    // spaced, the laplacian at a node with n neighbours is about
    // (4 / n) * sum((h_j - h_i) / d_ij^2) (exact for a regular hexagonal
    // one). Each node's weights, and enough substeps per step to keep the
    // explicit update stable (no node's weights times the substep over 1/2).
    std::vector<float> weights(m.adj.size());
    float heaviest = 0.0f;
    for (uint32_t i = 0; i < count; ++i) {
        const float n = float(m.start[i + 1] - m.start[i]);
        float sum = 0.0f;
        for (uint32_t k = m.start[i]; k < m.start[i + 1]; ++k) {
            const float d = m.radius * sde::length(m.dirs[i] - m.dirs[m.adj[k]]);
            weights[k] = 4.0f / (n * d * d);
            sum += weights[k];
        }
        heaviest = std::max(heaviest, sum);
    }

    const uint32_t steps = std::max(1u, uint32_t(std::ceil(params.duration / params.time_step)));
    const float dt = params.duration / float(steps);
    const uint32_t creeps = std::max(1u, uint32_t(std::ceil(params.diffusivity * dt * heaviest / 0.5f)));
    const float creepDt = params.diffusivity * dt / float(creeps);
    std::vector<float> next(count);
    for (uint32_t step = 0; step < steps; ++step) {
        // Channels: one implicit step of stream power, dh/dt = -K A^0.5 S,
        // solved from the outlets up, each node against its receiver's new
        // height, so it's stable at any step (Braun and Willett 2013): no
        // node drops below the one it drains to. Standing water is the base
        // level: lakes and the sea don't erode, and a stream into one cuts
        // down only to its surface. Without standing water, a basin's bottom
        // drains up over its rim and doesn't erode on the way.
        const Routing w = routeNetwork(m, h, seaLevel, standing);
        const std::vector<float> area = drainageArea(w, m.area);
        for (uint32_t c : w.order) {
            const uint32_t r = w.down[c];
            if (r == kNone || w.wet(h, c))
                continue;
            const float base = w.wet(h, r) ? w.level[r] : h[r];
            if (!(h[c] > base))
                continue;
            const float length = m.radius * sde::length(m.dirs[c] - m.dirs[r]);
            const float f = params.erodibility * dt * std::sqrt(area[c]) / length;
            h[c] = (h[c] + f * base) / (1.0f + f);
        }
        // Hillslopes everywhere, the sea floor too.
        for (uint32_t s = 0; s < creeps; ++s) {
            for (uint32_t i = 0; i < count; ++i) {
                float change = 0.0f;
                for (uint32_t k = m.start[i]; k < m.start[i + 1]; ++k)
                    change += weights[k] * (h[m.adj[k]] - h[i]);
                next[i] = h[i] + creepDt * change;
            }
            h.swap(next);
        }
    }
    finish(net, routeNetwork(m, h, seaLevel, standing));
    return net;
}

MeshSampler::MeshSampler(const SphereMesh& mesh) : mesh_(mesh)
{
    // Wide enough to blend neighbours smoothly, narrow enough to keep
    // features a few spacings across.
    const float width = 0.6f * mesh.spacing / mesh.radius;
    invWidth2_ = 1.0f / (width * width);
}

float MeshSampler::operator()(sde::float3 dir, const std::vector<float>& values)
{
    auto dist2 = [&](uint32_t i) {
        const sde::float3 d = mesh_.dirs[i] - dir;
        return sde::dot(d, d);
    };
    // Walk to the nearest node: towards whichever neighbour is closer,
    // until none is.
    float best = dist2(at_);
    for (bool moved = true; moved;) {
        moved = false;
        for (uint32_t k = mesh_.start[at_]; k < mesh_.start[at_ + 1]; ++k) {
            const uint32_t nb = mesh_.adj[k];
            const float d = dist2(nb);
            if (d < best) {
                best = d;
                at_ = nb;
                moved = true;
            }
        }
    }
    float weight = std::exp(-best * invWidth2_);
    float sum = weight * values[at_];
    for (uint32_t k = mesh_.start[at_]; k < mesh_.start[at_ + 1]; ++k) {
        const uint32_t nb = mesh_.adj[k];
        const float w = std::exp(-dist2(nb) * invWidth2_);
        sum += w * values[nb];
        weight += w;
    }
    return sum / weight;
}

bool isValid(const mf_drainage_params& p, float radius)
{
    return p.spacing > 0.0f && std::isfinite(p.spacing) && p.jitter >= 0.0f && p.jitter <= 0.4f
        && std::isfinite(p.sea_level) && sphereFrequency(radius, p.spacing) != 0u;
}

bool isValid(const mf_landscape_params& p, float radius)
{
    if (!(p.duration >= 0.0f) || !std::isfinite(p.duration))
        return false;
    if (p.duration == 0.0f)
        return true; // off: the rest is ignored
    return p.spacing > 0.0f && std::isfinite(p.spacing) && p.jitter >= 0.0f && p.jitter <= 0.4f
        && sphereFrequency(radius, p.spacing) != 0u && p.time_step > 0.0f && std::isfinite(p.time_step)
        && p.duration / p.time_step <= 100000.0f && p.erodibility >= 0.0f && std::isfinite(p.erodibility)
        && p.diffusivity >= 0.0f && std::isfinite(p.diffusivity);
}

} // namespace manifold
