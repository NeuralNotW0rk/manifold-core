// Native host: an SDL3 window and Vulkan raymarcher driven by Manifold.
// It only reaches Manifold through manifold.h, like any other host would.
#include "frame_constants.h"
#include "renderer.h"
#include "shader_compiler.h"

#include <manifold.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

struct Vec3 {
    float x, y, z;
};

Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3 normalize(Vec3 v) { return v * (1.0f / std::sqrt(dot(v, v))); }

// First-person camera on a planet: "up" points away from the planet centre, so
// the camera keeps a heading in the local ground plane plus a pitch above it.
struct Camera {
    Vec3 position{0.0f, 0.0f, 0.0f};
    Vec3 up{0.0f, 1.0f, 0.0f};
    Vec3 heading{0.0f, 0.0f, 1.0f}; // unit, perpendicular to up
    float pitch = -0.15f;

    // Re-levels the heading after up changes, e.g. when walking over the curve.
    void align(Vec3 newUp)
    {
        up = newUp;
        Vec3 h = heading - up * dot(heading, up);
        if (dot(h, h) < 1e-6f) // looking straight along up; any level heading will do
            h = cross(up, std::fabs(up.x) < 0.9f ? Vec3{1.0f, 0.0f, 0.0f} : Vec3{0.0f, 0.0f, 1.0f});
        heading = normalize(h);
    }
    void turn(float radians) { heading = normalize(heading * std::cos(radians) + right() * std::sin(radians)); }

    Vec3 right() const { return normalize(cross(up, heading)); }
    Vec3 forward() const { return heading * std::cos(pitch) + up * std::sin(pitch); }
    Vec3 viewUp() const { return cross(forward(), right()); }
};

constexpr float kEyeHeight = 2.0f;
constexpr float kSpawnHeight = 30.0f;
constexpr float kMoveSpeed = 40.0f; // m/s; Shift multiplies by 5
constexpr float kMouseSensitivity = 0.0025f;
constexpr float kVerticalFov = 1.2f; // radians, about 69 degrees
constexpr uint32_t kMaxRaySteps = 256;
constexpr float kCarveRadius = 6.0f;
constexpr float kPickRange = 2000.0f;

void copy(float (&dst)[3], Vec3 v)
{
    dst[0] = v.x;
    dst[1] = v.y;
    dst[2] = v.z;
}

Vec3 centerOf(const mf_planet_params& planet)
{
    return {planet.center[0], planet.center[1], planet.center[2]};
}

std::filesystem::path findShader(const char* name)
{
    if (const char* base = SDL_GetBasePath()) {
        const auto besideExe = std::filesystem::path(base) / "shaders" / name;
        if (std::filesystem::exists(besideExe))
            return besideExe;
    }
    return std::filesystem::path(MANIFOLD_SHADER_DIR) / name; // dev builds read the build tree
}

FrameConstants buildFrameConstants(const Camera& cam, const mf_planet_params& planet, float aspect, float time)
{
    FrameConstants fc{};
    copy(fc.cameraPos, cam.position);
    copy(fc.cameraForward, cam.forward());
    copy(fc.cameraRight, cam.right());
    copy(fc.cameraUp, cam.viewUp());
    fc.time = time;
    fc.tanHalfFov = std::tan(kVerticalFov * 0.5f);
    fc.aspect = aspect;
    fc.maxSteps = kMaxRaySteps;
    copy(fc.planetCenter, centerOf(planet));
    fc.radius = planet.radius;
    fc.amplitude = planet.amplitude;
    fc.frequency = planet.frequency;
    fc.octaves = planet.octaves;
    fc.seed = planet.seed;
    fc.continentFrequency = planet.continent_frequency;
    fc.continentShare = planet.continent_share;
    fc.continentOctaves = planet.continent_octaves;
    fc.continentLevel = planet.continent_level;
    return fc;
}

// Ray through a window point, built the same way fsMain in raymarch.slang builds
// its rays. ndcX and ndcY run from -1 to 1, with +Y up.
Vec3 rayThrough(const Camera& cam, float aspect, float ndcX, float ndcY)
{
    const float tanHalfFov = std::tan(kVerticalFov * 0.5f);
    return normalize(cam.forward() + cam.right() * (ndcX * aspect * tanHalfFov)
                     + cam.viewUp() * (ndcY * tanHalfFov));
}

bool raycast(const mf_context* manifold, Vec3 origin, Vec3 dir, float maxDistance, float& t)
{
    return mf_raycast(manifold, &origin.x, &dir.x, maxDistance, &t) != 0;
}

// Carves (digs or fills, per op) where the ray through a window point hits, if
// it hits within kPickRange.
bool carveThrough(const Camera& cam, mf_context* manifold, float aspect, float ndcX, float ndcY, mf_carve_op op)
{
    const Vec3 dir = rayThrough(cam, aspect, ndcX, ndcY);
    float t = 0.0f;
    if (!raycast(manifold, cam.position, dir, kPickRange, t))
        return false;
    const Vec3 hit = cam.position + dir * t;
    const mf_carve carve = {{hit.x, hit.y, hit.z}, kCarveRadius, static_cast<uint32_t>(op)};
    return mf_carve_add(manifold, &carve) == MF_OK;
}

// Puts the camera kSpawnHeight above the ground roughly straight up from the
// planet centre, casting down from outerRadius (beyond all the ground).
void spawn(Camera& cam, const mf_context* manifold, const mf_planet_params& planet, float outerRadius)
{
    const Vec3 up = normalize({0.05f, 1.0f, 0.03f}); // just off the axis, which fractals often only graze
    const Vec3 above = centerOf(planet) + up * (outerRadius + kSpawnHeight);
    float t = 0.0f;
    if (!raycast(manifold, above, up * -1.0f, 2.0f * outerRadius, t))
        t = kSpawnHeight;
    cam.position = above + up * (kSpawnHeight - t);
    cam.align(up);
}

// The world: -1 for the planet, else an mf_fractal_preset_id.
constexpr const char* kWorldNames[] = {"planet", "Mandelbox", "Menger sponge", "Sierpinski tetrahedron",
                                       "mausoleum", "tree planet", "snow stadium", "butterweed hills"};
static_assert(std::size(kWorldNames) == MF_FRACTAL_PRESET_COUNT + 1);

// Draws the current fractal with its steps baked into the shader, falling
// back to the build's interpreting shader if there's no fractal or no
// compiler, or the compile fails.
void specialiseShader(Renderer& renderer, ShaderCompiler* compiler, const mf_context* manifold)
{
    mf_fractal_view fractal;
    mf_get_fractal(manifold, &fractal);
    if (fractal.step_count == 0 || !compiler) {
        renderer.setShader(nullptr);
        return;
    }
    uint32_t length = 0;
    mf_fractal_source(manifold, nullptr, 0, &length);
    std::string source(length + 1, '\0');
    mf_fractal_source(manifold, source.data(), length + 1, &length);
    source.resize(length);

    const Uint64 start = SDL_GetTicksNS();
    std::string errors;
    const std::vector<uint32_t> spirv = compiler->compileRaymarch(source, errors);
    if (spirv.empty()) {
        SDL_Log("shader specialisation failed, interpreting the fractal instead:\n%s", errors.c_str());
        renderer.setShader(nullptr);
        return;
    }
    renderer.setShader(&spirv);
    SDL_Log("fractal compiled into the shader in %.0f ms", static_cast<double>(SDL_GetTicksNS() - start) * 1e-6);
}

// Switches the world, clears the carves and respawns the camera on it.
void setWorld(int world, Camera& cam, mf_context* manifold, const mf_planet_params& planet, Renderer& renderer,
              ShaderCompiler* compiler)
{
    mf_carve_clear(manifold);
    float outer = planet.radius + planet.amplitude;
    if (world < 0) {
        mf_set_fractal(manifold, nullptr, nullptr, 0);
    } else {
        mf_fractal_params params;
        mf_fold steps[MF_MAX_FRACTAL_STEPS];
        uint32_t count = 0;
        mf_fractal_preset(static_cast<uint32_t>(world), planet.center, planet.radius, &params, steps,
                          MF_MAX_FRACTAL_STEPS, &count);
        mf_set_fractal(manifold, &params, steps, count);
        outer = params.bound_radius;
    }
    spawn(cam, manifold, planet, outer);
    SDL_Log("world: %s", kWorldNames[world + 1]);
    specialiseShader(renderer, compiler, manifold);
}

void move(Camera& cam, float dt)
{
    const bool* keys = SDL_GetKeyboardState(nullptr);
    Vec3 dir{0.0f, 0.0f, 0.0f};
    if (keys[SDL_SCANCODE_W]) dir = dir + cam.forward();
    if (keys[SDL_SCANCODE_S]) dir = dir - cam.forward();
    if (keys[SDL_SCANCODE_D]) dir = dir + cam.right();
    if (keys[SDL_SCANCODE_A]) dir = dir - cam.right();
    if (keys[SDL_SCANCODE_SPACE]) dir = dir + cam.up;
    if (keys[SDL_SCANCODE_LCTRL]) dir = dir - cam.up;
    const float speed = kMoveSpeed * (keys[SDL_SCANCODE_LSHIFT] ? 5.0f : 1.0f);
    cam.position = cam.position + dir * (speed * dt);
}

// Keeps the eye kEyeHeight above whatever is below it, carves included, by
// probing straight down. Stand-in until the physics bubble arrives.
void keepAboveGround(Camera& cam, const mf_context* manifold)
{
    float t = 0.0f;
    if (raycast(manifold, cam.position, cam.up * -1.0f, kEyeHeight, t))
        cam.position = cam.position + cam.up * (kEyeHeight - t);
}

int run(int startWorld)
{
    mf_context* manifold = nullptr;
    if (mf_create(nullptr, &manifold) != MF_OK)
        throw std::runtime_error("mf_create failed");
    const std::unique_ptr<mf_context, decltype(&mf_destroy)> manifoldOwner(manifold, mf_destroy);

    SDL_Window* window = SDL_CreateWindow("Manifold", 1600, 900,
                                          SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!window)
        throw std::runtime_error(SDL_GetError());
    const std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> windowOwner(window, SDL_DestroyWindow);

    Renderer renderer(window, findShader("raymarch.spv"));
    SDL_Log("Manifold API v%u on %s", mf_api_version(), renderer.deviceName());

    mf_planet_params planet;
    mf_get_planet_params(manifold, &planet);

    // Without Slang the build's shader still draws every world, just slower.
    std::unique_ptr<ShaderCompiler> compiler;
    try {
        compiler = std::make_unique<ShaderCompiler>();
    } catch (const std::exception& e) {
        SDL_Log("no shader compiler (%s); fractals will be interpreted", e.what());
    }

    Camera cam;
    int world = startWorld;
    setWorld(world, cam, manifold, planet, renderer, compiler.get());

    const Uint64 start = SDL_GetTicksNS();
    Uint64 last = start;
    Uint64 fpsWindowStart = start;
    int fpsFrames = 0;
    bool looking = false;

    for (bool running = true; running;) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_EVENT_QUIT:
                running = false;
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                renderer.onResize();
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP:
                if (e.button.button == SDL_BUTTON_RIGHT) {
                    looking = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
                    SDL_SetWindowRelativeMouseMode(window, looking);
                } else if (e.button.button == SDL_BUTTON_LEFT && e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                    // Dig under the cursor (fill with Shift held), or at screen centre
                    // while looking around.
                    float ndcX = 0.0f, ndcY = 0.0f;
                    int w = 0, h = 0;
                    SDL_GetWindowSize(window, &w, &h);
                    if (!looking && w > 0 && h > 0) {
                        ndcX = e.button.x / static_cast<float>(w) * 2.0f - 1.0f;
                        ndcY = 1.0f - e.button.y / static_cast<float>(h) * 2.0f;
                    }
                    const mf_carve_op op = (SDL_GetModState() & SDL_KMOD_SHIFT) ? MF_CARVE_ADD : MF_CARVE_SUBTRACT;
                    if (carveThrough(cam, manifold, renderer.aspect(), ndcX, ndcY, op))
                        SDL_Log("carve %u", mf_carve_count(manifold));
                }
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (looking) {
                    cam.turn(e.motion.xrel * kMouseSensitivity);
                    cam.pitch = std::clamp(cam.pitch - e.motion.yrel * kMouseSensitivity, -1.5f, 1.5f);
                }
                break;
            case SDL_EVENT_KEY_DOWN:
                if (e.key.repeat)
                    break;
                if (e.key.scancode == SDL_SCANCODE_ESCAPE) {
                    running = false;
                } else if (e.key.scancode == SDL_SCANCODE_R) {
                    planet.seed += 1;
                    mf_set_planet_params(manifold, &planet);
                    SDL_Log("seed %u", planet.seed);
                } else if (e.key.scancode == SDL_SCANCODE_F) {
                    // Next world: the planet, then each fractal preset.
                    world = (world + 2) % (MF_FRACTAL_PRESET_COUNT + 1) - 1;
                    setWorld(world, cam, manifold, planet, renderer, compiler.get());
                } else if (e.key.scancode == SDL_SCANCODE_C) {
                    mf_carve_clear(manifold);
                    SDL_Log("carves cleared");
                } else if (e.key.scancode == SDL_SCANCODE_N) {
                    // Stress test: scatter 25 carves over the ground on screen.
                    for (int added = 0, tries = 0; added < 25 && tries < 1000; ++tries)
                        added += carveThrough(cam, manifold, renderer.aspect(), SDL_randf() * 2.0f - 1.0f,
                                              SDL_randf() * 2.0f - 1.0f, MF_CARVE_SUBTRACT);
                    SDL_Log("%u carves", mf_carve_count(manifold));
                }
                break;
            default:
                break;
            }
        }

        if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) {
            SDL_Delay(50);
            last = SDL_GetTicksNS();
            continue;
        }

        const Uint64 now = SDL_GetTicksNS();
        const float dt = std::min(static_cast<float>(now - last) * 1e-9f, 0.1f);
        last = now;

        move(cam, dt);
        cam.align(normalize(cam.position - centerOf(planet)));
        keepAboveGround(cam, manifold);

        const float time = static_cast<float>(now - start) * 1e-9f;
        mf_carve_grid carveGrid;
        mf_get_carve_grid(manifold, &carveGrid);
        mf_fractal_view fractal;
        mf_get_fractal(manifold, &fractal);
        renderer.drawFrame(buildFrameConstants(cam, planet, renderer.aspect(), time), carveGrid, fractal);

        ++fpsFrames;
        if (now - fpsWindowStart >= 500'000'000) {
            const double fps = fpsFrames * 1e9 / static_cast<double>(now - fpsWindowStart);
            char title[128];
            std::snprintf(title, sizeof(title), "Manifold | %.0f fps | %s | seed %u", fps, kWorldNames[world + 1],
                          planet.seed);
            SDL_SetWindowTitle(window, title);
            fpsWindowStart = now;
            fpsFrames = 0;
        }
    }
    return 0;
}

} // namespace

// Optional argument: --world N starts on world N (see kWorldNames; -1 is the planet).
int main(int argc, char** argv)
{
    int startWorld = -1;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], "--world") == 0)
            startWorld = std::clamp(std::atoi(argv[i + 1]), -1, static_cast<int>(MF_FRACTAL_PRESET_COUNT) - 1);
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_Log("SDL_Init: %s", SDL_GetError());
        return 1;
    }
    int code = 1;
    try {
        code = run(startWorld);
    } catch (const std::exception& e) {
        SDL_Log("fatal: %s", e.what());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Manifold", e.what(), nullptr);
    }
    SDL_Quit();
    return code;
}
