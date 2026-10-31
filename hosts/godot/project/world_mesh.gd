extends Node
## Experiment: draws ManifoldWorld's Surface Nets region mesh (the one built
## around the player for collision) with terrain.gdshader compiled with
## WORLD_MESH, to measure what meshing the whole world would cost: triangles,
## build time, and GPU time against the raymarcher.
##
## `--world-mesh` turns it on; `--world-mesh-only` also hides the raymarcher;
## `--wm-cell M` and `--wm-cells N` set the region's cell size and cells.

@export var world_path: NodePath
@export var enabled := false
@export var mesh_only := false

var _world: Node
var _material := ShaderMaterial.new()
var _source: Shader
var _counted: Mesh

## Triangles in the region mesh, and how long ManifoldWorld took to build it.
var triangle_count := 0
var mesh_ms := 0.0


func _ready() -> void:
	_world = get_node(world_path)
	var args := OS.get_cmdline_user_args()
	enabled = enabled or "--world-mesh" in args or "--world-mesh-only" in args
	mesh_only = mesh_only or "--world-mesh-only" in args
	var cell := args.find("--wm-cell")
	if cell >= 0 and cell + 1 < args.size():
		_world.cell_size = float(args[cell + 1])
	var cells := args.find("--wm-cells")
	if cells >= 0 and cells + 1 < args.size():
		_world.cells = int(args[cells + 1])


func _process(_delta: float) -> void:
	if not enabled:
		return
	var draw: ShaderMaterial
	var region: MeshInstance3D
	for c in _world.get_children(true):
		if c is MeshInstance3D and c.material_override is ShaderMaterial and c.material_override != _material:
			draw = c.material_override
			c.visible = not mesh_only
		elif c is MeshInstance3D:
			region = c
	if not draw or not region:
		return
	if draw.shader != _source:
		_source = draw.shader
		var shader := Shader.new()
		shader.code = _source.code.replace("shader_type spatial;",
				"shader_type spatial;\n#define PLANET_MESH\n#define WORLD_MESH")
		_material.shader = shader
	for u in draw.shader.get_shader_uniform_list():
		var value: Variant = draw.get_shader_parameter(u.name)
		if value != null:
			_material.set_shader_parameter(u.name, value)
	region.material_override = _material
	region.visible = true
	if region.mesh != _counted:
		_counted = region.mesh
		triangle_count = 0
		if _counted and _counted.get_surface_count() > 0:
			triangle_count = _counted.surface_get_array_index_len(0) / 3
	mesh_ms = _world.get_last_mesh_ms()
