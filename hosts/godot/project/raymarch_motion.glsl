#[compute]
#version 450

// Readies the raymarched surface for FSR2 (see raymarch_motion.gd). The
// raymarcher draws as transparent, which leaves FSR2 two things wrong:
//   Motion: Godot writes motion vectors while drawing opaque geometry, so
//     every pixel the raymarcher covers is given the sky's motion: right
//     while the camera only turns, wrong once it moves. This rebuilds each
//     covered pixel's point from the depth the raymarcher wrote and finds
//     where last frame's camera saw it.
//   Reactivity: Godot hands FSR2 the colour's alpha as its reactive mask,
//     and the raymarcher's ALPHA of 1 marks every pixel it covers as
//     changing too fast to keep: FSR2 drops their history and the surface
//     stays at the internal resolution. Alpha 0 marks them as solid.

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D depth_buffer;
layout(rg16f, set = 0, binding = 1) uniform restrict image2D velocity_buffer;
layout(rgba16f, set = 0, binding = 3) uniform restrict image2D color_buffer;

// Godot's scene data, as forward_clustered declares it (4.7), for this and
// last frame's projections and TAA jitter.
#define MAX_VIEWS 2
struct SceneData {
	mat4 projection_matrix;
	mat4 inv_projection_matrix;
	mat3x4 inv_view_matrix;
	mat3x4 view_matrix;
	mat4 projection_matrix_view[MAX_VIEWS];
	mat4 inv_projection_matrix_view[MAX_VIEWS];
	vec4 eye_offset[MAX_VIEWS];
	mat4 main_cam_inv_view_matrix;
	vec2 viewport_size;
	vec2 screen_pixel_size;
	vec4 directional_penumbra_shadow_kernel[32];
	vec4 directional_soft_shadow_kernel[32];
	vec4 penumbra_shadow_kernel[32];
	vec4 soft_shadow_kernel[32];
	vec2 shadow_atlas_pixel_size;
	vec2 directional_shadow_pixel_size;
	float radiance_pixel_size;
	float radiance_border_size;
	vec2 reflection_atlas_border_size;
	uint directional_light_count;
	float dual_paraboloid_side;
	float z_far;
	float z_near;
	float roughness_limiter_amount;
	float roughness_limiter_limit;
	float opaque_prepass_threshold;
	uint flags;
	mat3 radiance_inverse_xform;
	vec4 ambient_light_color_energy;
	float ambient_color_sky_mix;
	float fog_density;
	float fog_height;
	float fog_height_density;
	float fog_depth_curve;
	float fog_depth_begin;
	float fog_depth_end;
	float fog_sun_scatter;
	vec3 fog_light_color;
	float fog_aerial_perspective;
	float time;
	float taa_frame_count;
	vec2 taa_jitter;
	float emissive_exposure_normalization;
	float IBL_exposure_normalization;
	uint camera_visible_layers;
	float pass_alpha_multiplier;
};

layout(set = 0, binding = 2, std140) uniform SceneDataBlock {
	SceneData data;
	SceneData prev_data;
}
scene;

layout(push_constant, std430) uniform Params {
	mat4 to_prev_view; // this frame's view space to last frame's
	vec2 size;
	vec2 pad;
}
params;

void main() {
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pixel, ivec2(params.size))))
		return;
	// Opaque geometry leaves alpha 0 and has its own motion; the raymarcher
	// writes 1, and so does any transparent surface drawn over it, which
	// FSR2 then keeps no history of either way.
	vec4 color = imageLoad(color_buffer, pixel);
	if (color.a < 0.5)
		return;
	float depth = texelFetch(depth_buffer, pixel, 0).r;
	if (depth <= 0.0)
		return; // the sky (reversed z)

	vec2 ndc = (vec2(pixel) + 0.5) / params.size * 2.0 - 1.0;
	vec4 view = scene.data.inv_projection_matrix * vec4(ndc, depth, 1.0);
	view /= view.w;
	vec4 prev_clip = scene.prev_data.projection_matrix * (params.to_prev_view * vec4(view.xyz, 1.0));
	vec2 prev_ndc = prev_clip.xy / prev_clip.w;
	// As Godot's scene shader has it: in half-NDC units, jitter removed.
	vec2 motion = ((prev_ndc - scene.prev_data.taa_jitter) - (ndc - scene.data.taa_jitter)) * 0.5;
	imageStore(velocity_buffer, pixel, vec4(motion, 0.0, 0.0));
	imageStore(color_buffer, pixel, vec4(color.rgb, 0.0));
}
