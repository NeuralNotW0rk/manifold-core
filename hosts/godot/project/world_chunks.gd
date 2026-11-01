extends Node
## Draws the world as meshes at levels of detail (ManifoldChunks) shaded by
## terrain.gdshader compiled with MESHED, instead of raymarching it: the same
## materials, with the march's cost traded for triangles.
##
## Experimental. `--chunks` turns it on beside the raymarcher; `--chunks-only`
## hides the raymarcher (anything beyond the outermost level is then sky).
## `--lod-cell M`, `--lod-chunk N`, `--lod-levels N` and `--lod-radius N` set
## ManifoldChunks' cell_size, chunk_cells, levels and radius. C toggles it.

@export var world_path: NodePath
@export var enabled := false:
	set(value):
		enabled = value
		if _chunks:
			_chunks.visible = enabled
		_show_raymarcher(not (enabled and only))
## Hide the raymarcher while the chunks draw.
@export var only := false

var _world: Node
var _chunks: ManifoldChunks
var _material := ShaderMaterial.new()
var _source: Shader


func _ready() -> void:
	_world = get_node(world_path)
	var args := OS.get_cmdline_user_args()
	only = only or "--chunks-only" in args
	_chunks = ManifoldChunks.new()
	for flag in [["--lod-cell", "cell_size"], ["--lod-chunk", "chunk_cells"], ["--lod-levels", "levels"],
			["--lod-radius", "radius"]]:
		var at := args.find(flag[0])
		if at >= 0 and at + 1 < args.size():
			_chunks.set(flag[1], float(args[at + 1]) if flag[1] == "cell_size" else int(args[at + 1]))
	_chunks.material = _material
	add_child(_chunks)
	_chunks.world_path = _chunks.get_path_to(_world)
	enabled = enabled or "--chunks" in args or "--chunks-only" in args


# The quad's copy of the raymarch material, which ManifoldWorld keeps current.
func _draw_material() -> ShaderMaterial:
	for c in _world.get_children(true):
		if c is GeometryInstance3D and c.material_override is ShaderMaterial:
			return c.material_override
	return null


func _show_raymarcher(show: bool) -> void:
	if not _world:
		return
	var draw := _draw_material()
	for c in _world.get_children(true):
		if c is GeometryInstance3D and c.material_override == draw:
			c.visible = show


func _process(_delta: float) -> void:
	var draw := _draw_material()
	if not draw:
		return
	_chunks.set_process(enabled)
	_show_raymarcher(not (enabled and only))
	if not enabled:
		return
	# The raymarcher's shader has the fractal's steps baked in.
	if draw.shader != _source:
		_source = draw.shader
		var shader := Shader.new()
		shader.code = _source.code.replace("shader_type spatial;", "shader_type spatial;\n#define MESHED")
		_material.shader = shader
	for u in draw.shader.get_shader_uniform_list():
		var value: Variant = draw.get_shader_parameter(u.name)
		if value != null:
			_material.set_shader_parameter(u.name, value)
