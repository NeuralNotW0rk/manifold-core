@tool
class_name RaymarchMotion
extends CompositorEffect
## Readies the raymarched surface for FSR2 and TAA after Godot's transparent
## pass (see raymarch_motion.glsl): writes its motion vectors, and marks it
## as solid rather than reactive, so they keep its history. Add it to the
## camera's Compositor (the player does when the viewport upscales with FSR2
## or uses TAA).

var _rd: RenderingDevice
var _shader: RID
var _pipeline: RID
var _sampler: RID
var _prev_view := Transform3D()
var _have_prev := false


func _init() -> void:
	effect_callback_type = EFFECT_CALLBACK_TYPE_POST_TRANSPARENT
	needs_motion_vectors = true
	RenderingServer.call_on_render_thread(_create)


func _notification(what: int) -> void:
	if what == NOTIFICATION_PREDELETE and _rd:
		if _shader.is_valid():
			_rd.free_rid(_shader) # frees the pipeline with it
		if _sampler.is_valid():
			_rd.free_rid(_sampler)


func _create() -> void:
	_rd = RenderingServer.get_rendering_device()
	if not _rd:
		return
	var file: RDShaderFile = load("res://raymarch_motion.glsl")
	_shader = _rd.shader_create_from_spirv(file.get_spirv())
	if not _shader.is_valid():
		return
	_pipeline = _rd.compute_pipeline_create(_shader)
	_sampler = _rd.sampler_create(RDSamplerState.new()) # nearest


func _render_callback(callback_type: int, render_data: RenderData) -> void:
	if callback_type != EFFECT_CALLBACK_TYPE_POST_TRANSPARENT or not _pipeline.is_valid():
		return
	var buffers := render_data.get_render_scene_buffers() as RenderSceneBuffersRD
	var scene := render_data.get_render_scene_data() as RenderSceneDataRD
	if not buffers or not scene:
		return
	var view := scene.get_cam_transform().affine_inverse()
	if not _have_prev:
		_prev_view = view
		_have_prev = true
	var to_prev := _prev_view * view.affine_inverse()
	_prev_view = view
	if not buffers.get_velocity_texture().is_valid():
		return # nothing needs motion vectors this frame

	var size := buffers.get_internal_size()
	var b := to_prev.basis
	var o := to_prev.origin
	var push := PackedFloat32Array([
		b.x.x, b.x.y, b.x.z, 0.0,
		b.y.x, b.y.y, b.y.z, 0.0,
		b.z.x, b.z.y, b.z.z, 0.0,
		o.x, o.y, o.z, 1.0,
		size.x, size.y, 0.0, 0.0,
	]).to_byte_array()

	var depth := RDUniform.new()
	depth.uniform_type = RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE
	depth.binding = 0
	depth.add_id(_sampler)
	depth.add_id(buffers.get_depth_layer(0))
	var velocity := RDUniform.new()
	velocity.uniform_type = RenderingDevice.UNIFORM_TYPE_IMAGE
	velocity.binding = 1
	velocity.add_id(buffers.get_velocity_layer(0))
	var data := RDUniform.new()
	data.uniform_type = RenderingDevice.UNIFORM_TYPE_UNIFORM_BUFFER
	data.binding = 2
	data.add_id(scene.get_uniform_buffer())
	var color := RDUniform.new()
	color.uniform_type = RenderingDevice.UNIFORM_TYPE_IMAGE
	color.binding = 3
	color.add_id(buffers.get_color_layer(0))
	var set := UniformSetCacheRD.get_cache(_shader, 0, [depth, velocity, data, color])

	var list := _rd.compute_list_begin()
	_rd.compute_list_bind_compute_pipeline(list, _pipeline)
	_rd.compute_list_bind_uniform_set(list, set, 0)
	_rd.compute_list_set_push_constant(list, push, push.size())
	_rd.compute_list_dispatch(list, (size.x + 7) / 8, (size.y + 7) / 8, 1)
	_rd.compute_list_end()
