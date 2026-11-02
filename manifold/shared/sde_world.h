// The world before carves: the planet, a fractal, or the two combined.
// Include after sdeFractalUnits is defined, by sde_fractal_interpreter.h or
// by mf_fractal_source's generated code (see sde_fractal.h). The host's
// SdeFractal needs at least these fields, from mf_get_fractal (the region
// ones from mf_fractal_params.regions):
//
//   struct SdeFractal { ...; float3 center; float scale; float boundRadius; float stepScale;
//                       uint stepCount; uint combine; float blend;
//                       uint regions; float regionSize; float regionFraction; float regionTransition;
//                       uint regionSeed; float regionJitter;
//                       uint regionAnchor; float regionRotation; float regionScaleRange; };
//
// stepCount 0 means the world is the planet alone. Functions taking detail
// leave out fractal features smaller than that many metres (0 keeps them
// all; see sde_fractal.h): a raymarcher passes a pixel's footprint, a
// mesher its cell size.
#ifndef SDE_WORLD_H
#define SDE_WORLD_H

// Experimental: region weights in steps instead of smooth. 0: smooth (see
// sdeRegionWeight). n > 0: the band is cut into n slices of equal width and
// constant mix, (i + 1) / (n + 1) of the far region in slice i, with sharp
// joins between them; 1 is a constant 50/50 band, 3 goes 0.25, 0.5, 0.75.
// Slices are measured from the flat walls between sites, so their joins are
// planes too. A host may define it before including this
// file, as an expression (Godot's shader maps it to a uniform); the CPU
// uses 0.
#ifndef SDE_REGION_LEVELS
#define SDE_REGION_LEVELS 0u
#endif

// Experimental: with smooth bands (SDE_REGION_LEVELS 0), a reach K > 0 in
// metres blends each region from the point's own: F = own + sum of
// w * clamp(d - own, -K, K). Where every region's distance is within K of
// the own region's, that's the smooth band's weighted mean exactly; where
// they disagree by more (a fractal standing in air over the planet), the
// blend moves the surface at most K and the rest becomes a cut at the wall
// between them. The weighted mean's slope there falls by up to
// (d - own) * |grad w|, which makes rays crawl; capped at K, it can't.
// A host may define it before including this file (Godot maps it to a
// uniform); the CPU uses 0, the plain weighted mean.
#ifndef SDE_REGION_REACH
#define SDE_REGION_REACH 0.0f
#endif

// Rays outside the bound sphere by more than this fraction of its radius
// take the distance to it and skip the iterations.
SDE_CONST float kSdeFractalBoundSkip = 0.01f;

// Where one copy of the fractal sits: without regions there is one, at the
// fractal's centre; with regions, each region has its own.
struct SdeFractalFrame
{
    float3 origin; // metres
    float3 ax;     // rows of the rotation from world axes to the fractal's
    float3 ay;
    float3 az;
    float scale;       // metres per fractal unit
    float boundRadius; // metres; 0 unbounded
    uint seed;         // the region's, for anything that varies by region
    uint filled;       // 0: the region is planet alone and the fractal is unused
};

SDE_FN SdeFractalFrame sdeFractalFrame(SdeFractal fractal)
{
    SdeFractalFrame f;
    f.origin = fractal.center;
    f.ax = float3(1.0f, 0.0f, 0.0f);
    f.ay = float3(0.0f, 1.0f, 0.0f);
    f.az = float3(0.0f, 0.0f, 1.0f);
    f.scale = fractal.scale;
    f.boundRadius = fractal.boundRadius;
    f.seed = 0u;
    f.filled = 1u;
    return f;
}

// sdeFractal in pieces, for CPU code that runs sdeFractalUnits on batches of
// points: the distance to the bound sphere, how far out a point must be for
// that to be the answer, the point in fractal units, and the final distance.
SDE_FN float sdeFractalToBound(SdeFractalFrame frame, float3 p)
{
    return length(p - frame.origin) - frame.boundRadius;
}

SDE_FN float sdeFractalSkipDistance(SdeFractalFrame frame)
{
    if (frame.boundRadius > 0.0f)
        return kSdeFractalBoundSkip * frame.boundRadius;
    return 1.0e20f;
}

SDE_FN float3 sdeFractalLocal(SdeFractalFrame frame, float3 p)
{
    float3 d = p - frame.origin;
    return float3(dot(frame.ax, d), dot(frame.ay, d), dot(frame.az, d)) * (1.0f / frame.scale);
}

// detail as sdeFractalUnits takes it: relative to the copy's whole extent
// (its bound, or one fractal unit when unbounded). Each pass shrinks
// everything still to come by its factor, so what pass n adds spans about
// the whole fractal's extent / w, not 1 / w: in fractals that shrink little
// per pass and shift a lot (the tree planet's 1.3), the canopy that later
// passes build together spans far more than one pass's features.
SDE_FN float sdeFractalDetail(SdeFractalFrame frame, float detail)
{
    if (frame.boundRadius > 0.0f)
        return detail * (1.0f / frame.boundRadius);
    return detail * (1.0f / frame.scale);
}

SDE_FN float sdeFractalMetres(SdeFractal fractal, SdeFractalFrame frame, float units, float toBound)
{
    float d = units * frame.scale * fractal.stepScale;
    if (frame.boundRadius > 0.0f)
        d = max(d, toBound);
    return d;
}

// Distance estimate to a copy of the fractal, in metres.
SDE_FN float sdeFractalIn(SdeFractal fractal, SdeFractalFrame frame, float3 p, float detail)
{
    float toBound = sdeFractalToBound(frame, p);
    if (toBound > sdeFractalSkipDistance(frame))
        return toBound; // the fractal lies inside the bound, so it's at least this far
    float units = sdeFractalUnits(fractal, sdeFractalLocal(frame, p), sdeFractalDetail(frame, detail));
    return sdeFractalMetres(fractal, frame, units, toBound);
}

// Combine ops, mirroring mf_combine_op in manifold.h.
SDE_CONST uint kSdeCombineReplace = 0u;
SDE_CONST uint kSdeCombineUnion = 1u;
SDE_CONST uint kSdeCombineSubtract = 2u;
SDE_CONST uint kSdeCombineIntersect = 3u;

// min(a, b), rounded where a and b are within k of each other (Inigo
// Quilez's quadratic smooth minimum). Its gradient is a weighted mean of a's
// and b's, so it steps no faster than they do, and it never exceeds min(a, b).
SDE_FN float sdeSmoothMin(float a, float b, float k)
{
    if (k <= 0.0f)
        return min(a, b);
    float h = max(k - abs(a - b), 0.0f) / k;
    return min(a, b) - h * h * k * 0.25f;
}

// The planet's and the fractal's distances combined by a kSdeCombine op.
SDE_FN float sdeCombine(uint op, float planet, float fractal, float blend)
{
    if (op == kSdeCombineUnion)
        return sdeSmoothMin(planet, fractal, blend);
    if (op == kSdeCombineSubtract)
        return -sdeSmoothMin(-planet, fractal, blend);
    if (op == kSdeCombineIntersect)
        return -sdeSmoothMin(-planet, -fractal, blend);
    return fractal;
}

// Regions (mf_region_params). Space around the planet's centre is split into
// the Voronoi cells of one site per grid cube, each site jittered off the
// cube's centre, so borders are flat walls halfway between sites. A cell is a
// region; hashing its cube gives it a seed, and the seed whether the fractal
// fills it and how its copy is placed.
//
// sdeValueNoise changes by at most this much per unit of its input: its
// quintic fade's slope peaks at 1.875, and lattice values differ by under 1,
// along each of three axes.
SDE_CONST float kSdeValueNoiseSlope = 3.2476f; // 1.875 * sqrt(3)

// Half a band's width, in metres.
SDE_FN float sdeRegionHalfBand(SdeFractal fractal)
{
    return 0.5f * fractal.regionTransition;
}

SDE_FN float3 sdeLerp3(float3 a, float3 b, float t)
{
    return a + (b - a) * t;
}

// Three channels of value noise from one hash per lattice point, each in
// [0, 1) and changing by at most kSdeValueNoiseSlope per unit.
SDE_FN float3 sdeRegionNoiseCorner(int ix, int iy, int iz, uint seed)
{
    uint h = sdeHash(uint(ix) * 0x8da6b343u ^ uint(iy) * 0xd8163841u ^ uint(iz) * 0xcb1ab31fu ^ seed * 0x165667b1u);
    return float3(float(h & 1023u), float((h >> 10u) & 1023u), float((h >> 20u) & 1023u)) * (1.0f / 1024.0f);
}

SDE_FN float3 sdeRegionNoise(float3 p, uint seed)
{
    float fx = floor(p.x);
    float fy = floor(p.y);
    float fz = floor(p.z);
    int ix = int(fx);
    int iy = int(fy);
    int iz = int(fz);
    float ux = sdeFade(p.x - fx);
    float uy = sdeFade(p.y - fy);
    float uz = sdeFade(p.z - fz);
    float3 x00 = sdeLerp3(sdeRegionNoiseCorner(ix, iy, iz, seed), sdeRegionNoiseCorner(ix + 1, iy, iz, seed), ux);
    float3 x10 =
        sdeLerp3(sdeRegionNoiseCorner(ix, iy + 1, iz, seed), sdeRegionNoiseCorner(ix + 1, iy + 1, iz, seed), ux);
    float3 x01 =
        sdeLerp3(sdeRegionNoiseCorner(ix, iy, iz + 1, seed), sdeRegionNoiseCorner(ix + 1, iy, iz + 1, seed), ux);
    float3 x11 = sdeLerp3(sdeRegionNoiseCorner(ix, iy + 1, iz + 1, seed),
                          sdeRegionNoiseCorner(ix + 1, iy + 1, iz + 1, seed), ux);
    return sdeLerp3(sdeLerp3(x00, x10, uy), sdeLerp3(x01, x11, uy), uz);
}

// A point in grid units, from the planet's centre.
SDE_FN float3 sdeRegionGridPoint(SdePlanet planet, SdeFractal fractal, float3 p)
{
    return (p - planet.center) * (1.0f / fractal.regionSize);
}

// A grid cube's hash: its low 24 bits place its site, its top 8 decide
// whether the fractal fills its region, and its region's seed comes from it.
SDE_FN uint sdeRegionHash(SdeFractal fractal, int ix, int iy, int iz)
{
    return sdeHash(uint(ix) * 0x8da6b343u ^ uint(iy) * 0xd8163841u ^ uint(iz) * 0xcb1ab31fu
                   ^ (fractal.regionSeed ^ 0x5bd1e995u) * 0x165667b1u);
}

// The site of grid cube (ix, iy, iz) with hash h, in grid units: within
// regionJitter / 2 of the cube's centre along each axis.
SDE_FN float3 sdeRegionSite(SdeFractal fractal, int ix, int iy, int iz, uint h)
{
    float j = fractal.regionJitter * (1.0f / 255.0f);
    float lo = 0.5f - 0.5f * fractal.regionJitter;
    return float3(float(ix) + lo + j * float(h & 255u), float(iy) + lo + j * float((h >> 8u) & 255u),
                  float(iz) + lo + j * float((h >> 16u) & 255u));
}

// The seed of the region in the cube with hash h.
SDE_FN uint sdeRegionSeed(uint h)
{
    return sdeHash(h ^ 0x68e31da4u);
}

// A value in [0, 1) from a region's seed, one per index.
SDE_FN float sdeRegionUnit(uint seed, uint index)
{
    return float(sdeHash(seed + index * 0x9e3779b9u) & 0x00ffffffu) / 16777216.0f;
}

// 1 if the fractal fills the region in the cube with hash h, 0 if it's
// planet alone.
SDE_FN uint sdeRegionFilled(SdeFractal fractal, uint h)
{
    if (float(h >> 24u) * (1.0f / 256.0f) < fractal.regionFraction)
        return 1u;
    return 0u;
}

// 1 if every region places its copy the same way, so two regions that agree
// on sdeRegionFilled are the same world: then only borders between filled
// regions and planet ones are bands.
SDE_FN uint sdeRegionCopiesAlike(SdeFractal fractal)
{
    if (fractal.regionAnchor == 0u && fractal.regionRotation == 0.0f && fractal.regionScaleRange == 0.0f)
        return 1u;
    return 0u;
}

// The region a point is in, and how near any region that differs is.
struct SdeRegionQuery
{
    float3 q; // the point in grid units (see sdeRegionGridPoint)
    int cx;   // the grid cube q is in
    int cy;
    int cz;
    int ix;   // the region's grid cube
    int iy;
    int iz;
    uint filled; // the region's sdeRegionFilled, when copies are alike
    float d1;    // grid units from q to its site (squared until sdeRegionFindEnd)
    float d2;    // the same for the nearest site of a region that differs
    float near0; // squared grid units to the nearest site of a planet region, and of a filled one,
    float near1; // when copies are alike
    // Metres from q to the border of any region that differs,
    // at least: half the gap between distances to the nearest site and the
    // nearest that differs.
    float apart;
    float unsearched; // the same for any region outside the 27 cubes
};

// sdeRegionFind in pieces, for CPU code that caches sites: start, then
// sdeRegionFindSite for the site of each of the 27 cubes around (cx, cy,
// cz), then end.
SDE_FN SdeRegionQuery sdeRegionFindStart(SdePlanet planet, SdeFractal fractal, float3 p)
{
    SdeRegionQuery r;
    r.q = sdeRegionGridPoint(planet, fractal, p);
    r.cx = int(floor(r.q.x));
    r.cy = int(floor(r.q.y));
    r.cz = int(floor(r.q.z));
    r.ix = r.cx;
    r.iy = r.cy;
    r.iz = r.cz;
    r.filled = 0u;
    r.d1 = 1.0e30f;
    r.d2 = 1.0e30f;
    r.near0 = 1.0e30f;
    r.near1 = 1.0e30f;
    r.apart = 0.0f;
    r.unsearched = 0.0f;
    return r;
}

// filled is the site's region's sdeRegionFilled when copies are alike, and
// unused otherwise.
SDE_FN SdeRegionQuery sdeRegionFindSite(SdeRegionQuery r, int ix, int iy, int iz, float3 site, uint filled)
{
    float3 v = site - r.q;
    float d = dot(v, v);
    if (d < r.d1) {
        r.d2 = r.d1;
        r.d1 = d;
        r.ix = ix;
        r.iy = iy;
        r.iz = iz;
        r.filled = filled;
    } else if (d < r.d2) {
        r.d2 = d;
    }
    if (filled == 1u)
        r.near1 = min(r.near1, d);
    else
        r.near0 = min(r.near0, d);
    return r;
}

SDE_FN SdeRegionQuery sdeRegionFindEnd(SdeFractal fractal, SdeRegionQuery r)
{
    // Cubes outside the 27 searched are two over along some axis, so their
    // sites are at least this far away.
    float fx = float(r.cx);
    float fy = float(r.cy);
    float fz = float(r.cz);
    float ex = min(r.q.x - fx, fx + 1.0f - r.q.x);
    float ey = min(r.q.y - fy, fy + 1.0f - r.q.y);
    float ez = min(r.q.z - fz, fz + 1.0f - r.q.z);
    float unsearched = 1.5f - 0.5f * fractal.regionJitter + min(min(ex, ey), ez);
    if (sdeRegionCopiesAlike(fractal) == 1u) {
        r.d2 = r.near0;
        if (r.filled == 0u)
            r.d2 = r.near1;
    }
    r.d1 = sqrt(r.d1);
    r.d2 = sqrt(r.d2);
    r.apart = (min(r.d2, unsearched) - r.d1) * 0.5f * fractal.regionSize;
    r.unsearched = (unsearched - r.d1) * 0.5f * fractal.regionSize;
    return r;
}

SDE_FN SdeRegionQuery sdeRegionFind(SdePlanet planet, SdeFractal fractal, float3 p)
{
    SdeRegionQuery r = sdeRegionFindStart(planet, fractal, p);
    uint alike = sdeRegionCopiesAlike(fractal);
    for (int x = r.cx - 1; x <= r.cx + 1; x++)
        for (int y = r.cy - 1; y <= r.cy + 1; y++)
            for (int z = r.cz - 1; z <= r.cz + 1; z++) {
                uint h = sdeRegionHash(fractal, x, y, z);
                uint filled = 0u;
                if (alike == 1u)
                    filled = sdeRegionFilled(fractal, h);
                r = sdeRegionFindSite(r, x, y, z, sdeRegionSite(fractal, x, y, z, h), filled);
            }
    return sdeRegionFindEnd(fractal, r);
}

// Metres from the query point to the border of the region
// whose site is given, at least; 0 for its own region. Half the difference
// of two distances, so it changes by at most 1 per metre.
SDE_FN float sdeRegionBorder(SdeFractal fractal, SdeRegionQuery r, float3 site)
{
    float3 v = site - r.q;
    return (sqrt(dot(v, v)) - r.d1) * 0.5f * fractal.regionSize;
}

// The region in the cube with hash h and this site: its seed, whether the
// fractal fills it, and where its copy sits.
SDE_FN SdeFractalFrame sdeRegionFrame(SdePlanet planet, SdeFractal fractal, uint h, float3 site)
{
    SdeFractalFrame f = sdeFractalFrame(fractal);
    uint seed = sdeRegionSeed(h);
    f.seed = seed;
    f.filled = sdeRegionFilled(fractal, h);
    if (fractal.regionAnchor == 1u) {
        // Toward the site, as far out from the planet's centre as center.
        float3 lift = fractal.center - planet.center;
        f.origin = planet.center + site * (sqrt(dot(lift, lift)) / max(sqrt(dot(site, site)), 1.0e-6f));
    }
    if (fractal.regionRotation > 0.0f) {
        // A turn about an axis uniform on the sphere (Rodrigues' formula).
        float az = sdeRegionUnit(seed, 1u) * 2.0f - 1.0f;
        float phi = 6.2831853f * sdeRegionUnit(seed, 2u);
        float ar = sqrt(max(1.0f - az * az, 0.0f));
        float ax = ar * cos(phi);
        float ay = ar * sin(phi);
        float angle = 3.14159265f * fractal.regionRotation * sdeRegionUnit(seed, 3u);
        float s = sin(angle);
        float c = cos(angle);
        float t = 1.0f - c;
        f.ax = float3(c + ax * ax * t, ax * ay * t - az * s, ax * az * t + ay * s);
        f.ay = float3(ax * ay * t + az * s, c + ay * ay * t, ay * az * t - ax * s);
        f.az = float3(ax * az * t - ay * s, ay * az * t + ax * s, c + az * az * t);
    }
    if (fractal.regionScaleRange > 0.0f) {
        float m = exp2(fractal.regionScaleRange * (sdeRegionUnit(seed, 4u) * 2.0f - 1.0f));
        f.scale = fractal.scale * m;
        f.boundRadius = fractal.boundRadius * m;
    }
    return f;
}

// Whether a region's distance uses the planet's.
SDE_FN uint sdeRegionUsesPlanet(SdeFractal fractal, SdeFractalFrame frame)
{
    if (frame.filled == 0u || fractal.combine != kSdeCombineReplace)
        return 1u;
    return 0u;
}

// A region's world from the planet's distance and its copy's (either unused
// when sdeRegionUsesPlanet or filled says so).
SDE_FN float sdeRegionDistance(SdeFractal fractal, SdeFractalFrame frame, float planet, float copy)
{
    if (frame.filled == 0u)
        return planet;
    return sdeCombine(fractal.combine, planet, copy, fractal.blend);
}

// A region's weight in the mix at a point b metres from its border: 1 inside
// it, falling to 0 at half a band out. Its slope is at most 1.5 / halfBand =
// 3 / regionTransition per metre.
SDE_FN float sdeRegionWeight(float b, float halfBand)
{
    float t = min(b / halfBand, 1.0f);
    return 1.0f - t * t * (3.0f - 2.0f * t);
}

// The world near a point is the weighted mean F of the distances d of the
// regions within a band of it. Regions are summed in a fixed order, so the
// CPU's batches add exactly what sdeWorld does.
struct SdeRegionSum
{
    float weights; // of the regions within half a band
    float weighted; // their weighted distances
    float lo;       // least and greatest d of the regions within a band (whose weights could
    float hi;       // be nonzero within half a band from here)
    float nearest;  // least |d| of those
    uint count;     // how many there are
    uint signs;     // bit 0: some d < 0; bit 1: some d >= 0
    float beyond;   // least b (see sdeRegionSumAdd) of any other region that differs
    float edge;     // with SDE_REGION_LEVELS, least metres to a slice join
    float own;      // with SDE_REGION_REACH, the first region's d (the own region's)
};

SDE_FN SdeRegionSum sdeRegionSumStart()
{
    SdeRegionSum s;
    s.weights = 0.0f;
    s.weighted = 0.0f;
    s.lo = 1.0e20f;
    s.hi = -1.0e20f;
    s.nearest = 1.0e20f;
    s.count = 0u;
    s.signs = 0u;
    s.beyond = 1.0e20f;
    s.edge = 1.0e20f;
    s.own = 0.0f;
    return s;
}

// Adds a region b metres from its border, whose distance is
// d; only regions with b < 2 * halfBand are added.
SDE_FN SdeRegionSum sdeRegionSumAdd(SdeRegionSum s, float b, float halfBand, float d)
{
    if (SDE_REGION_LEVELS > 0u && s.count > 0u) {
        // Here b is the distance to the wall itself (see sdeRegionsWalk).
        // x counts slices from the band's far edge (0) to the wall (n / 2);
        // slice i holds this region at mix m = (i + 1) / (n + 1) against the
        // own region (whose weight stays 1), so u = m / (1 - m).
        float n = float(SDE_REGION_LEVELS);
        float x = 0.5f * n - b * n / (2.0f * halfBand);
        float edge = -x;
        if (x >= 0.0f) {
            float i = floor(x);
            edge = x - i;
            if (i + 1.0f <= 0.5f * n)
                edge = min(edge, i + 1.0f - x); // with n even, the wall is a join too
            float m = (i + 1.0f) / (n + 1.0f);
            float w = m / (1.0f - m);
            s.weights += w;
            s.weighted += w * d;
        }
        s.edge = min(s.edge, edge * 2.0f * halfBand / n);
    } else if (b < halfBand) {
        float w = sdeRegionWeight(b, halfBand);
        s.weights += w;
        if (SDE_REGION_REACH <= 0.0f)
            s.weighted += w * d;
        else if (s.count == 0u)
            s.own = d; // the own region: its difference from itself is 0
        else
            s.weighted += w * min(max(d - s.own, -SDE_REGION_REACH), SDE_REGION_REACH);
    }
    s.lo = min(s.lo, d);
    s.hi = max(s.hi, d);
    s.nearest = min(s.nearest, abs(d));
    s.count += 1u;
    if (d < 0.0f)
        s.signs = s.signs | 1u;
    else
        s.signs = s.signs | 2u;
    return s;
}

// Notes a region b metres from its border that isn't summed
// (b >= 2 * halfBand), so a step can reach until it might be.
SDE_FN SdeRegionSum sdeRegionSumBeyond(SdeRegionSum s, float b)
{
    s.beyond = min(s.beyond, b);
    return s;
}

// A safe step from the regions' sum, own being the distance of the point's
// own region. Within reach = b - halfBand metres, b being the
// least b of the regions not summed (or not searched), only the regions
// summed can have weight; beyond that, nothing is promised, so no step is
// longer unless no band is near at all. A step is
// then the smaller of how far the own region's surface could be (|own|; none
// in a band) and how far a band's surface could be: at least the way to the
// band, and at least how far F can't reach zero, by either of two bounds:
//   - F is a weighted mean, so where every d agrees on air (or rock) it
//     can't be zero before one of them is: nearest metres away.
//   - Each d changes by at most 1 per metre. The weights sum to 1 and each
//     region's weight w = u / U, u from sdeRegionWeight and U the sum of
//     the u's; with g = 3 / regionTransition bounding each u's slope and
//     n regions besides the own one's (whose u is 1), the slopes of all w
//     sum to at most 2 n g. As F - c = sum of w (d - c) for any c, F's
//     slope is then at most 1 + n g (hi - lo), and hi - lo grows by at most
//     2 per metre, so F can't reach zero before s r + k r^2 = |F|, where
//     k = n g and s = 1 + k (hi - lo).
SDE_FN float sdeRegionSumFinish(SdeFractal fractal, SdeRegionQuery r, SdeRegionSum s, float own, float cross)
{
    float halfBand = sdeRegionHalfBand(fractal);
    float f = s.weighted / s.weights;
    float k = float(s.count - 1u) * (3.0f / fractal.regionTransition);
    if (SDE_REGION_LEVELS > 0u)
        k = 0.0f; // weights are constant within a slice
    float sl = 1.0f + k * (s.hi - s.lo);
    float inner = 2.0f * abs(f) / (sl + sqrt(sl * sl + 4.0f * k * abs(f)));
    bool capped = SDE_REGION_LEVELS == 0u && SDE_REGION_REACH > 0.0f;
    if (capped) {
        // F is a weighted mean of v = own + clamp(d - own, +-K), whose
        // spread is at most the d's (hi - lo) and at most 2 K: the bound
        // above with that spread, and at worst slope 1 + 2 k K.
        f = s.own + f;
        float spread = min(s.hi - s.lo, 2.0f * SDE_REGION_REACH);
        sl = 1.0f + k * spread;
        inner = 2.0f * abs(f) / (sl + sqrt(sl * sl + 4.0f * k * abs(f)));
        inner = max(inner, abs(f) / (1.0f + 2.0f * k * SDE_REGION_REACH));
    }
    if (s.signs != 3u)
        inner = max(inner, s.nearest);
    float ownStep = 1.0e20f;
    float toBand = 0.0f;
    if (r.apart >= halfBand) {
        ownStep = abs(own);
        toBand = r.apart - halfBand;
    }
    float reach = min(s.beyond, r.unsearched) - halfBand;
    float d = min(ownStep, max(toBand, min(inner, reach)));
    if (SDE_REGION_LEVELS > 0u) {
        // b changes by at most 1 per metre, so no step crosses a slice
        // join; within cross of one, step past it (a join with rock beyond
        // is that rock's face, up to cross too far).
        d = min(d, max(s.edge, cross));
    }
    if (capped && s.count > 1u) {
        // Across the wall to a region that differs, the own region changes
        // and F jumps where they disagree by more than K: walls are joins.
        d = min(d, max(r.apart, cross));
    }
    if (f < 0.0f)
        return -d;
    return d;
}

// How far a point is from every region's surface, wherever it's air in
// every region (else at most 0). Each region holds the planet, a copy, or
// the two combined; the planet lies within its shell, and each copy within
// its bound, so within reach of the fractal's centre (or, anchored toward
// sites, of the sphere through it). Combining never brings a surface nearer
// than the nearer of the two, except a rounded union by up to blend / 4.
// Far above the ground this skips regions entirely, where bands would
// otherwise cap every step.
SDE_FN float sdeRegionClear(SdePlanet planet, SdeFractal fractal, float3 p)
{
    float3 rel = p - planet.center;
    float r = sqrt(dot(rel, rel));
    float clear = 1.0e20f;
    if (fractal.regionFraction < 1.0f || fractal.combine != kSdeCombineReplace)
        clear = r - planet.radius - planet.amplitude;
    if (fractal.regionFraction > 0.0f) {
        if (fractal.boundRadius <= 0.0f)
            return 0.0f; // copies could be anywhere
        float reach = fractal.boundRadius * exp2(fractal.regionScaleRange);
        float zone = 0.0f;
        if (fractal.regionAnchor == 1u) {
            float3 lift = fractal.center - planet.center;
            zone = abs(r - sqrt(dot(lift, lift))) - reach;
        } else {
            float3 v = p - fractal.center;
            zone = sqrt(dot(v, v)) - reach;
        }
        clear = min(clear, zone);
    }
    return clear - 0.25f * fractal.blend;
}

// A region that differs from the query point's own and is within a band
// of it (b < 2 * halfBand): its grid cube and hash, and b.
struct SdeRegionMember
{
    int ix;
    int iy;
    int iz;
    uint h;
    float b;
};

SDE_FN SdeRegionMember sdeRegionMemberMake(int ix, int iy, int iz, uint h, float b)
{
    SdeRegionMember m;
    m.ix = ix;
    m.iy = iy;
    m.iz = iz;
    m.h = h;
    m.b = b;
    return m;
}

// The k-th member found searching the 27 cubes in order, own being the own
// region's sdeRegionFilled; at most two are usually near, so this is only
// needed past the second.
SDE_FN SdeRegionMember sdeRegionMemberAt(SdeFractal fractal, SdeRegionQuery r, uint own, uint k)
{
    float twoBands = 2.0f * sdeRegionHalfBand(fractal);
    uint alike = sdeRegionCopiesAlike(fractal);
    uint n = 0u;
    for (int x = r.cx - 1; x <= r.cx + 1; x++)
        for (int y = r.cy - 1; y <= r.cy + 1; y++)
            for (int z = r.cz - 1; z <= r.cz + 1; z++) {
                if (x == r.ix && y == r.iy && z == r.iz)
                    continue;
                uint h = sdeRegionHash(fractal, x, y, z);
                float b = sdeRegionBorder(fractal, r, sdeRegionSite(fractal, x, y, z, h));
                if (b >= twoBands || (alike == 1u && sdeRegionFilled(fractal, h) == own))
                    continue;
                if (n == k)
                    return sdeRegionMemberMake(x, y, z, h, b);
                n += 1u;
            }
    return sdeRegionMemberMake(r.ix, r.iy, r.iz, 0u, 0.0f); // not reached
}

// Regions with sharp borders (regionTransition 0): each region's world ends
// at its border, where the next one's begins, with no band between. Within
// wall = apart metres the point's region is its own (or one of the
// same world, with copies alike), so its distance holds that far: in rock,
// the rock ends no further off than the wall; in air nearer the wall than
// its own surface, the step can pass the wall only as far as the region
// beyond is clear, and no further than the next wall. Every step evaluates
// at most two regions, and at a wall the step is the distance to it.
SDE_FN float sdeRegionsSharp(SdePlanet planet, SdeFractal fractal, SdeRegionQuery r, SdeFractalFrame frame,
                             float3 p, float detail, float own)
{
    float wall = r.apart;
    if (own <= wall)
        return max(own, -wall);
    SdeFractalFrame other = frame;
    float next = 1.0e20f;
    if (sdeRegionCopiesAlike(fractal) == 1u) {
        // Every region that differs is the other world, wherever it is.
        other.filled = 1u - frame.filled;
    } else {
        // The region beyond the nearest wall, and the wall after it.
        float nearest = 1.0e20f;
        uint nh = 0u;
        float3 nsite = float3(0.0f, 0.0f, 0.0f);
        for (int x = r.cx - 1; x <= r.cx + 1; x++)
            for (int y = r.cy - 1; y <= r.cy + 1; y++)
                for (int z = r.cz - 1; z <= r.cz + 1; z++) {
                    if (x == r.ix && y == r.iy && z == r.iz)
                        continue;
                    uint h = sdeRegionHash(fractal, x, y, z);
                    float3 site = sdeRegionSite(fractal, x, y, z, h);
                    float b = sdeRegionBorder(fractal, r, site);
                    if (b < nearest) {
                        next = nearest;
                        nearest = b;
                        nh = h;
                        nsite = site;
                    } else if (b < next) {
                        next = b;
                    }
                }
        // A wall no search reached could be anywhere past the unsearched cubes.
        if (r.unsearched < nearest)
            return wall;
        next = min(next, r.unsearched);
        other = sdeRegionFrame(planet, fractal, nh, nsite);
    }
    float a = 0.0f;
    if (sdeRegionUsesPlanet(fractal, other) == 1u)
        a = sdePlanet(planet, p);
    float copy = 0.0f;
    if (other.filled == 1u)
        copy = sdeFractalIn(fractal, other, p, detail);
    float beyond = max(sdeRegionDistance(fractal, other, a, copy), wall);
    return min(min(own, beyond), next);
}

// A distance, and the region it was found in, remembered so that the next
// point along a ray can skip the region search (see sdeWorldWalk).
struct SdeWorldWalk
{
    float distance;
    float3 center; // where the region was found
    float reach;   // metres from center within which no band reaches; < 0: none remembered
    uint hash;     // the region's sdeRegionHash and site
    float3 site;
};

SDE_FN SdeWorldWalk sdeWorldWalkStart()
{
    SdeWorldWalk w;
    w.distance = 0.0f;
    w.center = float3(0.0f, 0.0f, 0.0f);
    w.reach = -1.0f;
    w.hash = 0u;
    w.site = float3(0.0f, 0.0f, 0.0f);
    return w;
}

// sdeWorld with regions, from a point's own region and the members near it.
// The own region is summed first, then the members in search order. Also
// remembers the region when no band is near (see sdeWorldWalk).
SDE_FN SdeWorldWalk sdeRegionsWalk(SdePlanet planet, SdeFractal fractal, float3 p, float detail)
{
    // Each region's distance, and the planet's, is evaluated only when it
    // can matter: far from a band, only the point's own region's.
    SdeRegionQuery r = sdeRegionFind(planet, fractal, p);
    float halfBand = sdeRegionHalfBand(fractal);
    uint ownHash = sdeRegionHash(fractal, r.ix, r.iy, r.iz);
    float3 ownSite = sdeRegionSite(fractal, r.ix, r.iy, r.iz, ownHash);
    SdeFractalFrame frame = sdeRegionFrame(planet, fractal, ownHash, ownSite);
    float a = 0.0f;
    uint havePlanet = 0u;
    if (sdeRegionUsesPlanet(fractal, frame) == 1u) {
        a = sdePlanet(planet, p);
        havePlanet = 1u;
    }
    float copy = 0.0f;
    if (frame.filled == 1u)
        copy = sdeFractalIn(fractal, frame, p, detail);
    float own = sdeRegionDistance(fractal, frame, a, copy);
    SdeRegionSum s = sdeRegionSumAdd(sdeRegionSumStart(), 0.0f, halfBand, own);
    SdeWorldWalk w = sdeWorldWalkStart();
    if (r.apart > halfBand) {
        // apart changes by at most 1 per metre, so for apart - halfBand
        // metres every other region stays out of weight.
        w.center = p;
        w.reach = r.apart - halfBand;
        w.hash = ownHash;
        w.site = ownSite;
    }
    if (fractal.regionTransition <= 0.0f) {
        w.distance = sdeRegionsSharp(planet, fractal, r, frame, p, detail, own);
        return w;
    }
    if (r.apart >= 2.0f * halfBand) {
        w.distance = sdeRegionSumFinish(fractal, r, sdeRegionSumBeyond(s, r.apart), own, 0.0f);
        return w;
    }

    // Find the members first and evaluate them after, so that on a GPU,
    // neighbouring pixels evaluate theirs together rather than each at its
    // own turn of the search.
    uint alike = sdeRegionCopiesAlike(fractal);
    uint count = 0u;
    SdeRegionMember first = sdeRegionMemberMake(r.ix, r.iy, r.iz, 0u, 0.0f);
    SdeRegionMember second = first;
    for (int x = r.cx - 1; x <= r.cx + 1; x++)
        for (int y = r.cy - 1; y <= r.cy + 1; y++)
            for (int z = r.cz - 1; z <= r.cz + 1; z++) {
                if (x == r.ix && y == r.iy && z == r.iz)
                    continue;
                uint h = sdeRegionHash(fractal, x, y, z);
                float b = sdeRegionBorder(fractal, r, sdeRegionSite(fractal, x, y, z, h));
                if (b >= 2.0f * halfBand) {
                    s = sdeRegionSumBeyond(s, b);
                    continue;
                }
                if (alike == 1u && sdeRegionFilled(fractal, h) == frame.filled)
                    continue; // the same world as the own region's: no band
                if (count == 0u)
                    first = sdeRegionMemberMake(x, y, z, h, b);
                else if (count == 1u)
                    second = sdeRegionMemberMake(x, y, z, h, b);
                count += 1u;
            }
    for (uint k = 0u; k < count; k++) {
        SdeRegionMember m = first;
        if (k == 1u)
            m = second;
        else if (k > 1u)
            m = sdeRegionMemberAt(fractal, r, frame.filled, k);
        float3 memberSite = sdeRegionSite(fractal, m.ix, m.iy, m.iz, m.h);
        SdeFractalFrame other = sdeRegionFrame(planet, fractal, m.h, memberSite);
        if (havePlanet == 0u && sdeRegionUsesPlanet(fractal, other) == 1u) {
            a = sdePlanet(planet, p);
            havePlanet = 1u;
        }
        float c = 0.0f;
        if (other.filled == 1u)
            c = sdeFractalIn(fractal, other, p, detail);
        float b = m.b;
        if (SDE_REGION_LEVELS > 0u) {
            // Slices go by the distance to the wall halfway between the
            // sites (at least b), so that their joins are flat.
            float3 across = memberSite - ownSite;
            float3 toMid = r.q - 0.5f * (ownSite + memberSite);
            b = -dot(toMid, across) / max(sqrt(dot(across, across)), 1.0e-6f) * fractal.regionSize;
        }
        s = sdeRegionSumAdd(s, b, halfBand, sdeRegionDistance(fractal, other, a, c));
    }
    // Steps cross slice joins once within twice a detail (more than a hit
    // threshold for the raymarcher's view and sun rays) of one.
    w.distance = sdeRegionSumFinish(fractal, r, s, own, 2.0f * detail + 0.01f);
    return w;
}

// Steps at least this long skip regions (see sdeRegionClear): about what a
// band would allow, or with sharp borders, a fiftieth of a region (any
// length will do, so long as it's not 0: rays would never reach the regions).
SDE_FN float sdeRegionClearSkip(SdeFractal fractal)
{
    if (fractal.regionTransition <= 0.0f)
        return 0.02f * fractal.regionSize;
    return sdeRegionHalfBand(fractal);
}

// sdeWorld at p, carrying on from the walk's last point (start one with
// sdeWorldWalkStart). With regions, searching for p's region costs more than
// the fractal; but within reach of where the walk last searched, its region
// still holds and no band does, so most steps along a ray skip the search.
// The distance is exactly sdeWorld's: the remembered region answers only
// when its distance is within the reach left, where it is sdeWorld's too.
SDE_FN SdeWorldWalk sdeWorldWalk(SdePlanet planet, SdeFractal fractal, float3 p, float detail, SdeWorldWalk walk)
{
    if (fractal.stepCount == 0u) {
        walk.distance = sdePlanet(planet, p);
        return walk;
    }
    if (fractal.regions == 0u) {
        float d = sdeFractalIn(fractal, sdeFractalFrame(fractal), p, detail);
        if (fractal.combine != kSdeCombineReplace)
            d = sdeCombine(fractal.combine, sdePlanet(planet, p), d, fractal.blend);
        walk.distance = d;
        return walk;
    }
    if (sdeRegionCopiesAlike(fractal) == 1u) {
        // Every region the same: no regions at all.
        if (fractal.regionFraction <= 0.0f) {
            walk.distance = sdePlanet(planet, p);
            return walk;
        }
        if (fractal.regionFraction >= 1.0f) {
            float d = sdeFractalIn(fractal, sdeFractalFrame(fractal), p, detail);
            if (fractal.combine != kSdeCombineReplace)
                d = sdeCombine(fractal.combine, sdePlanet(planet, p), d, fractal.blend);
            walk.distance = d;
            return walk;
        }
    }
    float clear = sdeRegionClear(planet, fractal, p);
    if (clear >= sdeRegionClearSkip(fractal)) {
        walk.distance = clear;
        return walk;
    }
    float d = 0.0f;
    uint known = 0u;
    if (walk.reach > 0.0f) {
        float3 moved = p - walk.center;
        float left = walk.reach - sqrt(dot(moved, moved));
        if (left > 0.0f) {
            SdeFractalFrame frame = sdeRegionFrame(planet, fractal, walk.hash, walk.site);
            float a = 0.0f;
            if (sdeRegionUsesPlanet(fractal, frame) == 1u)
                a = sdePlanet(planet, p);
            float copy = 0.0f;
            if (frame.filled == 1u)
                copy = sdeFractalIn(fractal, frame, p, detail);
            d = sdeRegionDistance(fractal, frame, a, copy);
            if (abs(d) <= left)
                known = 1u;
        }
    }
    if (known == 0u) {
        walk = sdeRegionsWalk(planet, fractal, p, detail);
        d = walk.distance;
    }
    if (clear > 0.0f)
        d = max(d, clear);
    walk.distance = d;
    return walk;
}

SDE_FN float sdeWorld(SdePlanet planet, SdeFractal fractal, float3 p, float detail)
{
    return sdeWorldWalk(planet, fractal, p, detail, sdeWorldWalkStart()).distance;
}

// The orbit trap (see sde_fractal.h) at p in the fractal's copy, or with
// regions its own region's copy, whether or not the fractal fills it. Traps
// are defined everywhere, not just on the fractal, so the planet's surface
// can take materials from them too. Without a fractal the trap never closes.
// detail as sdeWorld takes it. For shading: once per pixel, not per step.
SDE_FN SdeOrbitTrap sdeWorldTrap(SdePlanet planet, SdeFractal fractal, float3 p, float detail)
{
    if (fractal.stepCount == 0u)
        return sdeOrbitTrapStart();
    SdeFractalFrame frame = sdeFractalFrame(fractal);
    if (fractal.regions != 0u && sdeRegionCopiesAlike(fractal) == 0u) {
        SdeRegionQuery r = sdeRegionFind(planet, fractal, p);
        uint h = sdeRegionHash(fractal, r.ix, r.iy, r.iz);
        frame = sdeRegionFrame(planet, fractal, h, sdeRegionSite(fractal, r.ix, r.iy, r.iz, h));
    }
    return sdeFractalTrap(fractal, sdeFractalLocal(frame, p), sdeFractalDetail(frame, detail));
}

#endif // SDE_WORLD_H
