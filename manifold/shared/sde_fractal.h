// Fractals composed from fold steps, shared like sde_terrain.h (include that
// first). The step model follows PySpace (github.com/HackerPoet/PySpace):
// folds move the point, shapes measure a distance from wherever the folds
// took it, and w tracks how much the folds have scaled space so distances
// can be divided back down. Mirror folds and rotations are isometries and
// leave w alone; scales and the sphere fold multiply it.
//
// This file holds one function per step. A fractal's steps run in one of
// two ways, both defining
//
//   float sdeFractalUnits(SdeFractal fractal, float3 origin, float detail);  // distance in fractal units
//
// detail is the smallest feature worth showing, as a fraction of the whole
// fractal's extent (0 for all of them; see sdeFractalDetail in sde_world.h):
// the loop stops once what it adds is smaller (see sdeFractalStops and
// sdeFractalBlend).
//
// for sde_world.h to use:
//   - sde_fractal_interpreter.h reads the steps from a buffer at run time.
//     Any fractal works without recompiling, but deciding which op to run
//     costs several times the folding itself on the GPU.
//   - mf_fractal_source writes the same calls out with the steps baked in.
//     Shader compilers then drop the dispatch entirely; recompile whenever
//     the fractal changes.
#ifndef SDE_FRACTAL_H
#define SDE_FRACTAL_H

// Step ops, mirroring mf_fold_op in manifold.h.
SDE_CONST uint kSdeFoldAbs = 1u;
SDE_CONST uint kSdeFoldPlane = 2u;
SDE_CONST uint kSdeFoldBox = 3u;
SDE_CONST uint kSdeFoldSphere = 4u;
SDE_CONST uint kSdeFoldMenger = 5u;
SDE_CONST uint kSdeFoldSierpinski = 6u;
SDE_CONST uint kSdeFoldScaleTranslate = 7u;
SDE_CONST uint kSdeFoldScaleOrigin = 8u;
SDE_CONST uint kSdeFoldRotateX = 9u;
SDE_CONST uint kSdeFoldRotateY = 10u;
SDE_CONST uint kSdeFoldRotateZ = 11u;
SDE_CONST uint kSdeFoldRepeat = 12u;
SDE_CONST uint kSdeShapeSphere = 64u;
SDE_CONST uint kSdeShapeBox = 65u;
SDE_CONST uint kSdeShapeTetrahedron = 66u;

// The point being folded, its scale factor and the nearest shape so far.
struct SdeFoldState
{
    float3 p;
    float w;
    float d;
};

SDE_FN SdeFoldState sdeFoldStart(float3 origin)
{
    SdeFoldState z;
    z.p = origin;
    z.w = 1.0f;
    z.d = 1.0e20f;
    return z;
}

// p = |p - c| + c, per axis.
SDE_FN SdeFoldState sdeFoldAbs(SdeFoldState z, float3 c)
{
    z.p = float3(abs(z.p.x - c.x) + c.x, abs(z.p.y - c.y) + c.y, abs(z.p.z - c.z) + c.z);
    return z;
}

// Mirrors across the plane dot(p, n) = d onto its +n side; n is unit length.
SDE_FN SdeFoldState sdeFoldPlane(SdeFoldState z, float3 n, float d)
{
    z.p = z.p - n * (2.0f * min(0.0f, dot(z.p, n) - d));
    return z;
}

// Reflects each axis back inside [-r, r].
SDE_FN SdeFoldState sdeFoldBox(SdeFoldState z, float3 r)
{
    z.p = float3(2.0f * max(min(z.p.x, r.x), -r.x) - z.p.x, 2.0f * max(min(z.p.y, r.y), -r.y) - z.p.y,
                 2.0f * max(min(z.p.z, r.z), -r.z) - z.p.z);
    return z;
}

// Takes the minimum and fixed radii squared.
SDE_FN SdeFoldState sdeFoldSphere(SdeFoldState z, float minRadius2, float fixedRadius2)
{
    float f = max(fixedRadius2 / max(minRadius2, dot(z.p, z.p)), 1.0f);
    z.p = z.p * f;
    z.w = z.w * f;
    return z;
}

// Sorts p so x >= y >= z.
SDE_FN SdeFoldState sdeFoldMenger(SdeFoldState z)
{
    float x = z.p.x;
    float y = z.p.y;
    float zz = z.p.z;
    float a = min(x - y, 0.0f);
    x -= a;
    y += a;
    a = min(x - zz, 0.0f);
    x -= a;
    zz += a;
    a = min(y - zz, 0.0f);
    y -= a;
    zz += a;
    z.p = float3(x, y, zz);
    return z;
}

// Mirrors across the planes x + y = 0, x + z = 0 and y + z = 0.
SDE_FN SdeFoldState sdeFoldSierpinski(SdeFoldState z)
{
    float x = z.p.x;
    float y = z.p.y;
    float zz = z.p.z;
    float a = min(x + y, 0.0f);
    x -= a;
    y -= a;
    a = min(x + zz, 0.0f);
    x -= a;
    zz -= a;
    a = min(y + zz, 0.0f);
    y -= a;
    zz -= a;
    z.p = float3(x, y, zz);
    return z;
}

SDE_FN SdeFoldState sdeFoldScaleTranslate(SdeFoldState z, float s, float3 t)
{
    z.p = z.p * s + t;
    z.w = z.w * abs(s);
    return z;
}

// The Mandelbox step: adds back the point being evaluated.
SDE_FN SdeFoldState sdeFoldScaleOrigin(SdeFoldState z, float s, float3 origin)
{
    z.p = z.p * s + origin;
    z.w = z.w * abs(s) + 1.0f;
    return z;
}

// Rotations take the sine and cosine of the angle.
SDE_FN SdeFoldState sdeFoldRotateX(SdeFoldState z, float s, float c)
{
    z.p = float3(z.p.x, c * z.p.y + s * z.p.z, c * z.p.z - s * z.p.y);
    return z;
}

SDE_FN SdeFoldState sdeFoldRotateY(SdeFoldState z, float s, float c)
{
    z.p = float3(c * z.p.x - s * z.p.z, z.p.y, c * z.p.z + s * z.p.x);
    return z;
}

SDE_FN SdeFoldState sdeFoldRotateZ(SdeFoldState z, float s, float c)
{
    z.p = float3(c * z.p.x + s * z.p.y, c * z.p.y - s * z.p.x, z.p.z);
    return z;
}

SDE_FN float sdeFoldRepeatAxis(float x, float period)
{
    if (period <= 0.0f)
        return x;
    float y = x - 0.5f * period;
    return abs(y - period * floor(y / period) - 0.5f * period);
}

// Folds each axis with a positive period into one cell; 0 leaves it alone.
SDE_FN SdeFoldState sdeFoldRepeat(SdeFoldState z, float3 period)
{
    z.p = float3(sdeFoldRepeatAxis(z.p.x, period.x), sdeFoldRepeatAxis(z.p.y, period.y),
                 sdeFoldRepeatAxis(z.p.z, period.z));
    return z;
}

SDE_FN SdeFoldState sdeShapeSphere(SdeFoldState z, float3 center, float radius)
{
    z.d = min(z.d, (length(z.p - center) - radius) / z.w);
    return z;
}

SDE_FN SdeFoldState sdeShapeBox(SdeFoldState z, float3 center, float3 extent)
{
    float ax = abs(z.p.x - center.x) - extent.x;
    float ay = abs(z.p.y - center.y) - extent.y;
    float az = abs(z.p.z - center.z) - extent.z;
    float outside = length(float3(max(ax, 0.0f), max(ay, 0.0f), max(az, 0.0f)));
    z.d = min(z.d, (min(max(max(ax, ay), az), 0.0f) + outside) / z.w);
    return z;
}

// The four face planes, scaled to true distance.
SDE_FN SdeFoldState sdeShapeTetrahedron(SdeFoldState z, float3 center, float radius)
{
    float3 q = z.p - center;
    float md = max(max(-q.x - q.y - q.z, q.x + q.y - q.z), max(-q.x + q.y + q.z, q.x - q.y + q.z));
    z.d = min(z.d, (md - radius) * 0.57735027f / z.w);
    return z;
}

// Detail by distance. Each pass of the loop shrinks the features it adds
// by the factor it multiplies w by, so they are about 1 / w of the whole.
// Once w * detail >= 1, they're smaller than detail; the loop stops there,
// and one pass more is run outside it, leaving two levels: coarse, the
// point as it was when the loop stopped, and fine, one pass later. Each gets
// the steps after the loop, and sdeFractalBlend mixes their distances by
// how far past the threshold the coarse level was: all fine just past it,
// all coarse by the time an earlier pass could have stopped instead. So as
// detail changes smoothly (with distance from a camera, say), the surface
// changes smoothly too, rather than jumping a level at a time.
SDE_FN uint sdeFractalStops(SdeFoldState z, float detail)
{
    if (z.w * detail >= 1.0f)
        return 1u;
    return 0u;
}

// How much of the coarse level to take: 0 just past the threshold, 1 by the
// time an earlier pass could have stopped. coarseW and fineW are the two
// levels' w when the loop stopped, before the steps after it.
SDE_FN float sdeFractalBlendWeight(float coarseW, float fineW, float detail)
{
    float past = log(coarseW * detail) / log(max(fineW / coarseW, 1.0001f));
    return min(max(past, 0.0f), 1.0f);
}

SDE_FN float sdeFractalBlend(float coarse, float fine, float coarseW, float fineW, float detail)
{
    return fine + (coarse - fine) * sdeFractalBlendWeight(coarseW, fineW, detail);
}

// Orbit traps, for materials: how near the folded point came to the origin
// and to each axis plane, in fractal units, over the start of the loop and
// each pass of it. Alongside sdeFractalUnits, a fractal defines
//
//   SdeOrbitTrap sdeFractalTrap(SdeFractal fractal, float3 origin, float detail);
//
// which runs the same steps keeping these, so marching never pays for them.
// Passes past the detail cutoff leave them alone as they leave the shape
// alone, and the pass after a stop is blended in by the same weight, so
// traps don't sparkle far away or jump as the cutoff moves.
struct SdeOrbitTrap
{
    float3 axes;  // least |p.x|, |p.y| and |p.z|
    float radius; // least |p|
    float depth;  // the pass after which |p| was least (0 before the loop), blended
};

SDE_FN SdeOrbitTrap sdeOrbitTrapStart()
{
    SdeOrbitTrap t;
    t.axes = float3(1.0e20f, 1.0e20f, 1.0e20f);
    t.radius = 1.0e20f;
    t.depth = 0.0f;
    return t;
}

SDE_FN SdeOrbitTrap sdeOrbitTrapAdd(SdeOrbitTrap t, SdeFoldState z, float depth)
{
    t.axes = float3(min(t.axes.x, abs(z.p.x)), min(t.axes.y, abs(z.p.y)), min(t.axes.z, abs(z.p.z)));
    float r = length(z.p);
    if (r < t.radius) {
        t.radius = r;
        t.depth = depth;
    }
    return t;
}

// weight as sdeFractalBlendWeight gives it.
SDE_FN SdeOrbitTrap sdeOrbitTrapBlend(SdeOrbitTrap coarse, SdeOrbitTrap fine, float weight)
{
    SdeOrbitTrap t;
    t.axes = fine.axes + (coarse.axes - fine.axes) * weight;
    t.radius = fine.radius + (coarse.radius - fine.radius) * weight;
    t.depth = fine.depth + (coarse.depth - fine.depth) * weight;
    return t;
}

// Applies a prepared step (see SdeFractalStep in sde_terrain.h).
SDE_FN SdeFoldState sdeFractalStep(SdeFoldState z, SdeFractalStep s, float3 origin)
{
    uint op = s.op;
    if (op == kSdeFoldBox)
        return sdeFoldBox(z, s.v);
    if (op == kSdeFoldSphere)
        return sdeFoldSphere(z, s.u.x, s.u.y);
    if (op == kSdeFoldScaleOrigin)
        return sdeFoldScaleOrigin(z, s.k, origin);
    if (op == kSdeFoldScaleTranslate)
        return sdeFoldScaleTranslate(z, s.k, s.v);
    if (op == kSdeFoldAbs)
        return sdeFoldAbs(z, s.v);
    if (op == kSdeFoldMenger)
        return sdeFoldMenger(z);
    if (op == kSdeFoldSierpinski)
        return sdeFoldSierpinski(z);
    if (op == kSdeFoldPlane)
        return sdeFoldPlane(z, s.v, s.k);
    if (op == kSdeFoldRotateX)
        return sdeFoldRotateX(z, s.u.x, s.u.y);
    if (op == kSdeFoldRotateY)
        return sdeFoldRotateY(z, s.u.x, s.u.y);
    if (op == kSdeFoldRotateZ)
        return sdeFoldRotateZ(z, s.u.x, s.u.y);
    if (op == kSdeFoldRepeat)
        return sdeFoldRepeat(z, s.v);
    if (op == kSdeShapeSphere)
        return sdeShapeSphere(z, s.v, s.k);
    if (op == kSdeShapeBox)
        return sdeShapeBox(z, s.v, s.u);
    return sdeShapeTetrahedron(z, s.v, s.k);
}

#endif // SDE_FRACTAL_H
