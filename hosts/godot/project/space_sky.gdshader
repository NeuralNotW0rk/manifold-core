shader_type sky;
// Deep space: near-black, a faint nebula, two layers of stars, and the sun's
// disc where the first directional light points from.

uniform vec3 space_color : source_color = vec3(0.002, 0.003, 0.007);
uniform vec3 nebula_color : source_color = vec3(0.03, 0.09, 0.12);
uniform vec3 nebula_edge_color : source_color = vec3(0.06, 0.03, 0.10);
uniform float nebula_strength : hint_range(0.0, 2.0) = 0.6;
uniform float star_density : hint_range(0.0, 0.2) = 0.06;
uniform float star_brightness : hint_range(0.0, 20.0) = 6.0;
uniform float sun_size : hint_range(0.05, 5.0) = 0.6; // degrees

float hash(vec3 p)
{
    p = fract(p * vec3(443.897, 441.423, 437.195));
    p += dot(p, p.yzx + 19.19);
    return fract((p.x + p.y) * p.z);
}

float value_noise(vec3 p)
{
    vec3 i = floor(p);
    vec3 f = p - i;
    f = f * f * (3.0 - 2.0 * f);
    return mix(mix(mix(hash(i), hash(i + vec3(1, 0, 0)), f.x),
                   mix(hash(i + vec3(0, 1, 0)), hash(i + vec3(1, 1, 0)), f.x), f.y),
               mix(mix(hash(i + vec3(0, 0, 1)), hash(i + vec3(1, 0, 1)), f.x),
                   mix(hash(i + vec3(0, 1, 1)), hash(i + vec3(1, 1, 1)), f.x), f.y),
               f.z);
}

float fbm(vec3 p)
{
    float sum = 0.0;
    float amplitude = 0.5;
    for (int i = 0; i < 5; i++) {
        sum += value_noise(p) * amplitude;
        p = p * 2.03 + 17.1;
        amplitude *= 0.5;
    }
    return sum;
}

// Stars on a grid of `cells` per unit of direction: a few cells hold one,
// jittered off the centre, of random brightness and tint.
vec3 stars(vec3 dir, float cells)
{
    vec3 p = dir * cells;
    vec3 c = floor(p);
    float h = hash(c);
    if (h > star_density)
        return vec3(0.0);
    vec3 jitter = vec3(hash(c + 1.3), hash(c + 2.7), hash(c + 4.1)) - 0.5;
    float d = length(p - (c + 0.5 + jitter * 0.5));
    float glow = smoothstep(0.22, 0.0, d);
    float brightness = pow(h / star_density, 3.0) * star_brightness;
    vec3 tint = mix(vec3(0.7, 0.8, 1.0), vec3(1.0, 0.85, 0.7), hash(c + 7.9));
    return tint * glow * brightness;
}

void sky()
{
    vec3 dir = EYEDIR;
    float n = fbm(dir * 2.2);
    float wisps = fbm(dir * 6.0 + n * 2.0);
    float cloud = smoothstep(0.45, 0.8, n) * (0.4 + 0.6 * wisps);
    vec3 nebula = mix(nebula_edge_color, nebula_color, smoothstep(0.55, 0.75, n)) * cloud * nebula_strength;

    vec3 color = space_color + nebula;
    if (!AT_CUBEMAP_PASS) // keep pinpoint stars out of the lighting
        color += (stars(dir, 180.0) + stars(dir, 420.0) * 0.5) * (1.0 - cloud * 0.5);

    if (LIGHT0_ENABLED) {
        float facing = dot(dir, LIGHT0_DIRECTION);
        float disc = smoothstep(cos(radians(sun_size)), cos(radians(sun_size * 0.8)), facing);
        float halo = pow(max(facing, 0.0), 800.0) * 0.4 + pow(max(facing, 0.0), 40.0) * 0.02;
        color += LIGHT0_COLOR * LIGHT0_ENERGY * (disc * 20.0 + halo);
    }
    COLOR = color;
}
