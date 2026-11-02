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
## Starting, they mesh a shell around the ground (ManifoldChunks.shell_cells)
## that a second camera renders as distances, and the raymarcher's rays jump
## through the space outside the shells (shell_start in terrain.gdshader). Not
## while any chunk is still building, where they could jump past its ground.
## Unless `--lod-*` flags say otherwise, the chunks take start_lod meanwhile.
##
## Experimental. `--chunks` draws them beside the raymarcher, `--chunks-only`
## instead of it, `--chunks-start` starts rays at them (`--shell-cells K`,
## default 1), `--chunks-shadow` shadows with them (`--sun-steps N`,
## `--sun-reach M`, `--sun-range M` for the maps' range). `--lod-cell M`,
## `--lod-chunk N`, `--lod-levels N` and `--lod-radius N` set ManifoldChunks'
## cell_size, chunk_cells, levels and radius. C toggles drawing them instead
## of the raymarcher, H shadowing with them, J starting rays at them; K cycles
## shell_debug.

enum Mode { DRAW_BESIDE, DRAW_ONLY, SHADOW, START }

## The render layer only the shell camera sees.
const SHELL_LAYER := 1 << 19

@export var world_path: NodePath
@export var sun_path: NodePath
@export var enabled := false
@export var mode := Mode.DRAW_ONLY
@export var sun_steps := 24
@export var sun_reach := 40.0
## How far the sun's shadow maps reach (Godot's default, 100 m, stops short
## of most of what can shadow the view).
@export var sun_range := 800.0
@export var shell_cells := 1.0
## cell_size, levels and radius while starting (measured in
## docs/experiments/shell-start.md).
@export var start_lod := [0.5, 8, 4]
## terrain.gdshader's shell_debug: 0 off, 1 jump distance, 2 jump reason, 4 steps.
@export var shell_debug := 0

var _world: Node
var _sun: DirectionalLight3D
var _chunks: ManifoldChunks
var _material := ShaderMaterial.new()
var _source: Shader
var _sun_range_before := -1.0
var _was_shadowing := false
var _shell_material := ShaderMaterial.new()
var _shell_viewport: SubViewport
var _shell_camera: Camera3D
var _lod_from_args := false
var _lod_before := []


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
	if "--chunks-start" in args:
		mode = Mode.START
	for flag in ["--chunks", "--chunks-only", "--chunks-shadow", "--chunks-start"]:
		enabled = enabled or flag in args
	_chunks = ManifoldChunks.new()
	for flag in [["--lod-cell", "cell_size"], ["--lod-chunk", "chunk_cells"], ["--lod-levels", "levels"],
			["--lod-radius", "radius"]]:
		var at := args.find(flag[0])
		if at >= 0 and at + 1 < args.size():
			_chunks.set(flag[1], float(args[at + 1]) if flag[1] == "cell_size" else int(args[at + 1]))
			_lod_from_args = true
	for flag in [["--sun-steps", "sun_steps"], ["--sun-reach", "sun_reach"], ["--sun-range", "sun_range"],
			["--shell-cells", "shell_cells"]]:
		var at := args.find(flag[0])
		if at >= 0 and at + 1 < args.size():
			set(flag[1], float(args[at + 1]) if flag[1] != "sun_steps" else int(args[at + 1]))
	add_child(_chunks)
	_chunks.world_path = _chunks.get_path_to(_world)
	_shell_material.shader = preload("res://shell_distance.gdshader")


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
		draw.set_shader_parameter("sun_march_steps", sun_steps if shadowing else _world.sun_march_steps)
		draw.set_shader_parameter("sun_march_distance", sun_reach if shadowing else 20000.0)
	# The world sets its own sun_march_steps whenever it updates the material.
	if shadowing:
		draw.set_shader_parameter("sun_march_steps", sun_steps)
	if _sun:
		draw.set_shader_parameter("sun_direction", _sun.global_basis.z)
		if shadowing and _sun_range_before < 0.0:
			_sun_range_before = _sun.directional_shadow_max_distance
			_sun.directional_shadow_max_distance = sun_range
		elif not shadowing and _sun_range_before >= 0.0:
			_sun.directional_shadow_max_distance = _sun_range_before
			_sun_range_before = -1.0
	var starting := enabled and mode == Mode.START
	_use_start_lod(starting)
	var built: bool = _chunks.get_wanted_count() > 0 and _chunks.get_pending_count() == 0
	draw.set_shader_parameter("shell_start", starting and built)
	draw.set_shader_parameter("shell_debug", shell_debug if starting else 0)
	if _shell_viewport:
		var update := SubViewport.UPDATE_ALWAYS if starting else SubViewport.UPDATE_DISABLED
		_shell_viewport.render_target_update_mode = update
	if not enabled:
		return
	# Shells for starting, the surface otherwise.
	var shell := shell_cells if starting else 0.0
	if _chunks.shell_cells != shell:
		_chunks.shell_cells = shell
	if starting:
		_update_shells(draw)
		return
	if _chunks.layers != 1:
		_chunks.layers = 1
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


# Swaps in start_lod while starting, and back after.
func _use_start_lod(starting: bool) -> void:
	if _lod_from_args:
		return
	if starting and _lod_before.is_empty():
		_lod_before = [_chunks.cell_size, _chunks.levels, _chunks.radius]
		_chunks.cell_size = start_lod[0]
		_chunks.levels = start_lod[1]
		_chunks.radius = start_lod[2]
	elif not starting and not _lod_before.is_empty():
		_chunks.cell_size = _lod_before[0]
		_chunks.levels = _lod_before[1]
		_chunks.radius = _lod_before[2]
		_lod_before = []


# Draws the shells for the shell camera alone, keeps it where the main camera
# is, and tells the raymarcher where they are.
func _update_shells(draw: ShaderMaterial) -> void:
	var main := get_viewport()
	var camera := main.get_camera_3d()
	if not camera:
		return
	camera.cull_mask &= ~SHELL_LAYER
	if _chunks.layers != SHELL_LAYER:
		_chunks.layers = SHELL_LAYER
	if _chunks.cast_shadow != GeometryInstance3D.SHADOW_CASTING_SETTING_OFF:
		_chunks.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	if _chunks.material != _shell_material:
		_chunks.material = _shell_material
	if not _shell_viewport:
		_shell_viewport = SubViewport.new()
		# Half floats, linear: the distances as written.
		_shell_viewport.use_hdr_2d = true
		_shell_viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
		_shell_viewport.positional_shadow_atlas_size = 0
		_shell_camera = Camera3D.new()
		_shell_camera.cull_mask = SHELL_LAYER
		var env := Environment.new()
		env.background_mode = Environment.BG_COLOR
		env.background_color = Color(0.0, 0.0, 0.0)
		env.ambient_light_source = Environment.AMBIENT_SOURCE_DISABLED
		env.tonemap_mode = Environment.TONE_MAPPER_LINEAR
		_shell_camera.environment = env
		_shell_viewport.add_child(_shell_camera)
		add_child(_shell_viewport)
	# The raymarcher's pixels: the main view at its 3D scale.
	var size := Vector2i((Vector2(main.get_visible_rect().size) * main.scaling_3d_scale).round())
	if _shell_viewport.size != size:
		_shell_viewport.size = size
	_shell_camera.global_transform = camera.global_transform
	_shell_camera.keep_aspect = camera.keep_aspect
	_shell_camera.fov = camera.fov
	_shell_camera.near = camera.near
	_shell_camera.far = camera.far
	var lo := PackedVector3Array()
	var hi := PackedVector3Array()
	lo.resize(16)
	hi.resize(16)
	for level in _chunks.levels:
		var box: AABB = _chunks.get_level_box(level)
		lo[level] = box.position
		hi[level] = box.end
	draw.set_shader_parameter("shell_distances", _shell_viewport.get_texture())
	draw.set_shader_parameter("shell_cell", _chunks.cell_size)
	draw.set_shader_parameter("shell_cells", shell_cells)
	draw.set_shader_parameter("shell_levels", _chunks.levels)
	draw.set_shader_parameter("shell_box_lo", lo)
	draw.set_shader_parameter("shell_box_hi", hi)
