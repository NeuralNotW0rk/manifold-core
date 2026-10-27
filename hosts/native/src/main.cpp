// Native host: an SDL3 window and Vulkan raymarcher driven by Manifold.
// It only reaches Manifold through manifold.h, like any other host would.
#include "frame_constants.h"
#include "renderer.h"

#include <manifold.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <memory>
#include <stdexcept>

namespace {

struct Vec3 {
    float x, y, z;
};

Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3 normalize(Vec3 v)
{
    const float len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    return v * (1.0f / len);
}

struct Camera {
    Vec3 position{0.0f, 0.0f, 0.0f};
    float yaw = 0.0f; // radians; 0 looks down +Z
    float pitch = -0.15f;

    Vec3 forward() const
    {
        return {std::cos(pitch) * std::sin(yaw), std::sin(pitch), std::cos(pitch) * std::cos(yaw)};
    }
    Vec3 right() const { return normalize(cross({0.0f, 1.0f, 0.0f}, forward())); }
    Vec3 up() const { return cross(forward(), right()); }
};

constexpr float kEyeHeight = 2.0f;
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

std::filesystem::path findShader(const char* name)
{
    if (const char* base = SDL_GetBasePath()) {
        const auto besideExe = std::filesystem::path(base) / "shaders" / name;
        if (std::filesystem::exists(besideExe))
            return besideExe;
    }
    return std::filesystem::path(MANIFOLD_SHADER_DIR) / name; // dev builds read the build tree
}

FrameConstants buildFrameConstants(const Camera& cam, const mf_terrain_params& terrain, float aspect, float time)
{
    FrameConstants fc{};
    copy(fc.cameraPos, cam.position);
    copy(fc.cameraForward, cam.forward());
    copy(fc.cameraRight, cam.right());
    copy(fc.cameraUp, cam.up());
    fc.time = time;
    fc.tanHalfFov = std::tan(kVerticalFov * 0.5f);
    fc.aspect = aspect;
    fc.maxSteps = kMaxRaySteps;
    fc.seed = terrain.seed;
    fc.baseHeight = terrain.base_height;
    fc.amplitude = terrain.amplitude;
    fc.frequency = terrain.frequency;
    fc.octaves = terrain.octaves;
    return fc;
}

// Ray through a window point, built the same way fsMain in raymarch.slang builds
// its rays. ndcX and ndcY run from -1 to 1, with +Y up.
Vec3 rayThrough(const Camera& cam, float aspect, float ndcX, float ndcY)
{
    const float tanHalfFov = std::tan(kVerticalFov * 0.5f);
    return normalize(cam.forward() + cam.right() * (ndcX * aspect * tanHalfFov)
                     + cam.up() * (ndcY * tanHalfFov));
}

// Sphere-traces Manifold's SDE on the CPU, with the shader's hit threshold.
bool raycast(const mf_context* manifold, Vec3 origin, Vec3 dir, Vec3& hit)
{
    float t = 0.0f;
    for (int i = 0; i < 512 && t < kPickRange; ++i) {
        const Vec3 p = origin + dir * t;
        const float d = mf_sde_eval(manifold, p.x, p.y, p.z);
        if (d < 0.0004f * t + 0.001f) {
            hit = p;
            return true;
        }
        t += d;
    }
    return false;
}

void move(Camera& cam, float dt)
{
    const bool* keys = SDL_GetKeyboardState(nullptr);
    Vec3 dir{0.0f, 0.0f, 0.0f};
    if (keys[SDL_SCANCODE_W]) dir = dir + cam.forward();
    if (keys[SDL_SCANCODE_S]) dir = dir + cam.forward() * -1.0f;
    if (keys[SDL_SCANCODE_D]) dir = dir + cam.right();
    if (keys[SDL_SCANCODE_A]) dir = dir + cam.right() * -1.0f;
    if (keys[SDL_SCANCODE_SPACE]) dir.y += 1.0f;
    if (keys[SDL_SCANCODE_LCTRL]) dir.y -= 1.0f;
    const float speed = kMoveSpeed * (keys[SDL_SCANCODE_LSHIFT] ? 5.0f : 1.0f);
    cam.position = cam.position + dir * (speed * dt);
}

int run()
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

    mf_terrain_params terrain;
    mf_get_terrain_params(manifold, &terrain);

    Camera cam;
    cam.position = {0.0f, mf_terrain_height(manifold, 0.0f, 0.0f) + 30.0f, 0.0f};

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
                    // Carve under the cursor, or at screen centre while looking around.
                    float ndcX = 0.0f, ndcY = 0.0f;
                    int w = 0, h = 0;
                    SDL_GetWindowSize(window, &w, &h);
                    if (!looking && w > 0 && h > 0) {
                        ndcX = e.button.x / static_cast<float>(w) * 2.0f - 1.0f;
                        ndcY = 1.0f - e.button.y / static_cast<float>(h) * 2.0f;
                    }
                    Vec3 hit;
                    if (raycast(manifold, cam.position, rayThrough(cam, renderer.aspect(), ndcX, ndcY), hit)) {
                        const mf_carve carve = {{hit.x, hit.y, hit.z}, kCarveRadius};
                        mf_carve_add(manifold, &carve);
                        SDL_Log("carve %u at (%.1f, %.1f, %.1f)", mf_carve_count(manifold), hit.x, hit.y, hit.z);
                    }
                }
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (looking) {
                    cam.yaw += e.motion.xrel * kMouseSensitivity;
                    cam.pitch = std::clamp(cam.pitch - e.motion.yrel * kMouseSensitivity, -1.5f, 1.5f);
                }
                break;
            case SDL_EVENT_KEY_DOWN:
                if (e.key.repeat)
                    break;
                if (e.key.scancode == SDL_SCANCODE_ESCAPE) {
                    running = false;
                } else if (e.key.scancode == SDL_SCANCODE_R) {
                    terrain.seed += 1;
                    mf_set_terrain_params(manifold, &terrain);
                    SDL_Log("seed %u", terrain.seed);
                } else if (e.key.scancode == SDL_SCANCODE_C) {
                    mf_carve_clear(manifold);
                    SDL_Log("carves cleared");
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
        // The CPU queries the same SDE the GPU draws, so this keeps the camera
        // above the visible surface.
        const float ground = mf_terrain_height(manifold, cam.position.x, cam.position.z) + kEyeHeight;
        cam.position.y = std::max(cam.position.y, ground);

        const float time = static_cast<float>(now - start) * 1e-9f;
        renderer.drawFrame(buildFrameConstants(cam, terrain, renderer.aspect(), time),
                           mf_carve_data(manifold), mf_carve_count(manifold));

        ++fpsFrames;
        if (now - fpsWindowStart >= 500'000'000) {
            const double fps = fpsFrames * 1e9 / static_cast<double>(now - fpsWindowStart);
            char title[128];
            std::snprintf(title, sizeof(title), "Manifold | %.0f fps | seed %u", fps, terrain.seed);
            SDL_SetWindowTitle(window, title);
            fpsWindowStart = now;
            fpsFrames = 0;
        }
    }
    return 0;
}

} // namespace

int main(int, char**)
{
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_Log("SDL_Init: %s", SDL_GetError());
        return 1;
    }
    int code = 1;
    try {
        code = run();
    } catch (const std::exception& e) {
        SDL_Log("fatal: %s", e.what());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Manifold", e.what(), nullptr);
    }
    SDL_Quit();
    return code;
}
