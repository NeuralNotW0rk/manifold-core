extends Node
## Meshes the world at levels of detail (ManifoldChunks), to draw it or to
## shadow it.
##
## Drawn, the chunks are shaded by terrain.gdshader compiled with MESHED, the
## same materials as the raymarcher's, with the march's cost traded for
## triangles (and the detail between vertices lost).
##
## Shadowing, the raymarcher still draws everything, and the chunks only cast
## into the sun's shadow maps: a pixel the maps have in shadow skips the
## sun's march, and the rest march only sun_steps steps or sun_reach metres
## for the detail and contact shadows the maps miss.
##
## Experimental. `--chunks` draws them beside the raymarcher, `--chunks-only`
## instead of it, `--chunks-shadow` shadows with them (`--sun-steps N`,
## `--sun-reach M`, `--sun-range M` for the maps' range). `--lod-cell M`,
## `--lod-chunk N`, `--lod-levels N` and `--lod-radius N` set ManifoldChunks'
## cell_size, chunk_cells, levels and radius. C toggles drawing them instead
## of the raymarcher, H shadowing with them.

enum Mode { DRAW_BESIDE, DRAW_ONLY, SHADOW }

@export var world_path: NodePath
@export var sun_path: NodePath
@export var enabled := false
@export var mode := Mode.DRAW_ONLY
@export var sun_steps := 24
@export var sun_reach := 40.0
## How far the sun's shadow maps reach (Godot's default, 100 m, stops short
## of most of what can shadow the view).
@export var sun_range := 800.0

var _world: Node
var _sun: DirectionalLight3D
var _chunks: ManifoldChunks
var _material := ShaderMaterial.new()
var _source: Shader
var _sun_range_before := -1.0
var _was_shadowing := false


func _ready() -> void:
	_world = get_node(world_path)
	_sun = get_node_or_null(sun_path) as DirectionalLight3D
	var args := OS.get_cmdline_user_args()
	if "--chunks" in args:
		mode = Mode.DRAW_BESIDE
	if "--chunks-only" in args:
		mode = Mode.DRAW_ONLY
	if "--chunks-shadow" in args:
		mode = Mode.SHADOW
	enabled = enabled or "--chunks" in args or "--chunks-only" in args or "--chunks-shadow" in args
	_chunks = ManifoldChunks.new()
	for flag in [["--lod-cell", "cell_size"], ["--lod-chunk", "chunk_cells"], ["--lod-levels", "levels"],
			["--lod-radius", "radius"]]:
		var at := args.find(flag[0])
		if at >= 0 and at + 1 < args.size():
			_chunks.set(flag[1], float(args[at + 1]) if flag[1] == "cell_size" else int(args[at + 1]))
	for flag in [["--sun-steps", "sun_steps"], ["--sun-reach", "sun_reach"], ["--sun-range", "sun_range"]]:
		var at := args.find(flag[0])
		if at >= 0 and at + 1 < args.size():
			set(flag[1], float(args[at + 1]) if flag[1] != "sun_steps" else int(args[at + 1]))
	add_child(_chunks)
	_chunks.world_path = _chunks.get_path_to(_world)


# The quad's copy of the raymarch material, which ManifoldWorld keeps current.
func _draw_material() -> ShaderMaterial:
	for c in _world.get_children(true):
		if c is GeometryInstance3D and c.material_override is ShaderMaterial:
			return c.material_override
	return null


func _process(_delta: float) -> void:
	var draw := _draw_material()
	if not draw:
		return
	var shadowing := enabled and mode == Mode.SHADOW
	for c in _world.get_children(true):
		if c is GeometryInstance3D and c.material_override == draw:
			c.visible = not (enabled and mode == Mode.DRAW_ONLY)
	_chunks.visible = enabled
	_chunks.set_process(enabled)
	# Only on switching, so the sun's march can be set elsewhere otherwise.
	if shadowing != _was_shadowing:
		_was_shadowing = shadowing
		draw.set_shader_parameter("sun_shadow_maps", shadowing)
		draw.set_shader_parameter("sun_march_steps", sun_steps if shadowing else 96)
		draw.set_shader_parameter("sun_march_distance", sun_reach if shadowing else 20000.0)
	if _sun:
		draw.set_shader_parameter("sun_direction", _sun.global_basis.z)
		if shadowing and _sun_range_before < 0.0:
			_sun_range_before = _sun.directional_shadow_max_distance
			_sun.directional_shadow_max_distance = sun_range
		elif not shadowing and _sun_range_before >= 0.0:
			_sun.directional_shadow_max_distance = _sun_range_before
			_sun_range_before = -1.0
	if not enabled:
		return
	var cast := GeometryInstance3D.SHADOW_CASTING_SETTING_SHADOWS_ONLY if shadowing \
			else GeometryInstance3D.SHADOW_CASTING_SETTING_ON
	if _chunks.cast_shadow != cast:
		_chunks.cast_shadow = cast
	if _chunks.material != _material:
		_chunks.material = _material
	# The raymarcher's shader has the fractal's steps baked in.
	if draw.shader != _source:
		_source = draw.shader
		var meshed := Shader.new()
		meshed.code = _source.code.replace("shader_type spatial;", "shader_type spatial;\n#define MESHED")
		_material.shader = meshed
	for u in draw.shader.get_shader_uniform_list():
		var value: Variant = draw.get_shader_parameter(u.name)
		if value != null:
			_material.set_shader_parameter(u.name, value)
