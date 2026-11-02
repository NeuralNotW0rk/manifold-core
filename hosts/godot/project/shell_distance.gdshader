// Shell chunks as seen by world_chunks.gd's shell camera: each pixel the
// distance from the camera to where it first enters a shell (front faces
// only), in metres, for the raymarcher to jump to once its ray is outside
// every shell (see shell_start in terrain.gdshader).
shader_type spatial;
render_mode unshaded, cull_back, fog_disabled, shadows_disabled, ambient_light_disabled;

void fragment()
{
    ALBEDO = vec3(length(VERTEX)); // view space: the camera is at the origin
}
