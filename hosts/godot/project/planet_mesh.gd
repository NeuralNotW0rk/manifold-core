class_name PlanetMesh
extends Node3D
## Experiment: rasterises the planet's terrain instead of raymarching it.
##
## Each frame, a quadtree over the six faces of a cube picks patches around
## the camera, finer where it's near, and draws each as one shared grid that
## terrain.gdshader (compiled with PLANET_MESH) bends onto the sphere and
## lifts by sdePlanetHeight, shading it with the raymarcher's own materials.
## The raymarcher is told (planet_meshed) to march only the fractal, and only
## nearer than the mesh.
##
## Carves are not meshed: they still change shading and collision, but the
## mesh keeps the ground they dig.

@export var world_path: NodePath
## Off, the raymarcher draws everything as before.
@export var enabled := true:
	set(value):
		enabled = value
		if not enabled:
			_hide_from(0)
## Cells along each side of a patch.
@export var grid := 32
## Quadtree levels below a whole face; at 8, a 2.5 km planet's nearest cells
## are about half a metre across.
@export var max_depth := 8
## A patch splits while the camera is nearer than this many patch widths.
@export var split := 2.0
## Directional light whose shadow range to widen (Godot's 100 m default stops
## well short of the horizon); empty leaves it alone.
@export var sun_path: NodePath
@export var sun_shadow_distance := 1500.0
## terrain.gdshader's cut_view: 1 shows where a cutting fractal would make
## the mesh march (red), with the raymarcher hidden; 2 times that test.
## `--cut-view N` sets it.
@export var cut_view := 0

var _world: Node
var _grid_mesh: ArrayMesh
var _material: ShaderMaterial
var _pool: Array[MeshInstance3D] = []
var _used := 0
var _radius := 0.0
var _amplitude := 0.0
var _center := Vector3.ZERO
var _cam := Vector3.ZERO
var _horizon := 0.0
var _source: Shader # the raymarch shader _material's was built from

## Patches drawn last frame, and the time choosing them took.
var patch_count := 0
var update_ms := 0.0


func _ready() -> void:
	_world = get_node(world_path)
	_grid_mesh = _build_grid(grid)
	_material = ShaderMaterial.new()
	var args := OS.get_cmdline_user_args()
	var cut_arg := args.find("--cut-view")
	if cut_arg >= 0 and cut_arg + 1 < args.size():
		cut_view = int(args[cut_arg + 1])
	var sun := get_node_or_null(sun_path) as DirectionalLight3D
	if sun and sun_shadow_distance > 0.0:
		sun.directional_shadow_max_distance = sun_shadow_distance


# The quad's copy of the raymarch material, which ManifoldWorld keeps current.
func _draw_material() -> ShaderMaterial:
	for c in _world.get_children(true):
		if c is GeometryInstance3D and c.material_override is ShaderMaterial:
			return c.material_override
	return null


func _process(_delta: float) -> void:
	var draw := _draw_material()
	if draw:
		draw.set_shader_parameter("planet_meshed", enabled)
		# The raymarcher's shader has the fractal's steps baked in, which the
		# cut test needs too.
		if draw.shader != _source:
			_source = draw.shader
			var shader := Shader.new()
			shader.code = _source.code.replace("shader_type spatial;", "shader_type spatial;\n#define PLANET_MESH")
			_material.shader = shader
		for c in _world.get_children(true):
			if c is GeometryInstance3D and c.material_override == draw:
				c.visible = not (enabled and (cut_view == 1 or cut_view >= 3))
	var camera := get_viewport().get_camera_3d()
	if not enabled or not draw or not camera:
		return
	for u in draw.shader.get_shader_uniform_list():
		var value: Variant = draw.get_shader_parameter(u.name)
		if value != null:
			_material.set_shader_parameter(u.name, value)
	_material.set_shader_parameter("cut_step_count", draw.get_shader_parameter("fractal_step_count"))
	_material.set_shader_parameter("fractal_step_count", 0) # shaded as the planet alone
	_material.set_shader_parameter("cut_view", cut_view)
	_material.set_shader_parameter("patch_grid", grid)
	_center = draw.get_shader_parameter("planet_center")
	_radius = draw.get_shader_parameter("planet_radius")
	_amplitude = draw.get_shader_parameter("planet_amplitude")
	if _radius <= 0.0:
		return

	var start := Time.get_ticks_usec()
	_cam = camera.global_position - _center
	# Patches further round than the horizon (the camera's, plus the highest
	# peak's beyond it) can't be seen.
	var r := maxf(_cam.length(), _radius + 1.0)
	_horizon = acos(_radius / r) + acos(_radius / (_radius + _amplitude))
	_used = 0
	for face in 6:
		_visit(face, -1.0, -1.0, 2.0, 0)
	_hide_from(_used)
	patch_count = _used
	update_ms = (Time.get_ticks_usec() - start) / 1000.0


func _visit(face: int, u0: float, v0: float, size: float, depth: int) -> void:
	var mid := _face_dir(face, u0 + size * 0.5, v0 + size * 0.5)
	# Half the patch's diagonal, as an angle.
	var reach := size * 0.56
	if mid.angle_to(_cam) > _horizon + reach:
		return
	var width := size * _radius * PI / 4.0
	var near := mid * (_radius + _amplitude * 0.5)
	if depth < max_depth and _cam.distance_to(near) < split * width:
		var half := size * 0.5
		_visit(face, u0, v0, half, depth + 1)
		_visit(face, u0 + half, v0, half, depth + 1)
		_visit(face, u0, v0 + half, half, depth + 1)
		_visit(face, u0 + half, v0 + half, half, depth + 1)
		return
	_draw_patch(face, u0, v0, size)


func _draw_patch(face: int, u0: float, v0: float, size: float) -> void:
	if _used == _pool.size():
		var mi := MeshInstance3D.new()
		mi.mesh = _grid_mesh
		mi.material_override = _material
		add_child(mi)
		_pool.append(mi)
	var mi := _pool[_used]
	_used += 1
	mi.visible = true
	mi.set_instance_shader_parameter("patch_rect", Vector4(u0, v0, size, face))
	var box := AABB(_center + _face_dir(face, u0 + size * 0.5, v0 + size * 0.5) * _radius, Vector3.ZERO)
	for c in [Vector2(0, 0), Vector2(1, 0), Vector2(0, 1), Vector2(1, 1), Vector2(0.5, 0.5)]:
		var d := _face_dir(face, u0 + c.x * size, v0 + c.y * size)
		box = box.expand(_center + d * (_radius - size * _radius * 0.05)).expand(_center + d * (_radius + _amplitude))
	mi.custom_aabb = box


func _hide_from(index: int) -> void:
	for i in range(index, _pool.size()):
		_pool[i].visible = false


# terrain.gdshader's mapping from face coordinates to a direction.
static func _face_dir(face: int, cu: float, cv: float) -> Vector3:
	var a := tan(cu * PI / 4.0)
	var b := tan(cv * PI / 4.0)
	var s := 1.0 if face % 2 == 0 else -1.0
	var cube: Vector3
	if face < 2:
		cube = Vector3(s, b, -s * a)
	elif face < 4:
		cube = Vector3(a, s, -s * b)
	else:
		cube = Vector3(s * a, b, s)
	return cube.normalized()


# A grid of n x n cells over x and z from 0 to 1, wound clockwise seen from
# +y (Godot's front faces), with a skirt (y = 1) hanging from each edge.
static func _build_grid(n: int) -> ArrayMesh:
	var verts := PackedVector3Array()
	var indices := PackedInt32Array()
	for j in n + 1:
		for i in n + 1:
			verts.append(Vector3(float(i) / n, 0.0, float(j) / n))
	for j in n:
		for i in n:
			var a := j * (n + 1) + i
			var b := a + 1
			var c := a + n + 1
			var d := c + 1
			indices.append_array([a, d, b, a, c, d])
	# Skirts, both windings, since which side faces out differs by edge.
	var edges := [[], [], [], []]
	for k in n + 1:
		edges[0].append(k)
		edges[1].append(n * (n + 1) + k)
		edges[2].append(k * (n + 1))
		edges[3].append(k * (n + 1) + n)
	for edge in edges:
		var first := verts.size()
		for top in edge:
			var v := verts[top]
			verts.append(Vector3(v.x, 1.0, v.z))
		for k in n:
			var a: int = edge[k]
			var b: int = edge[k + 1]
			var c := first + k
			var d := c + 1
			indices.append_array([a, b, d, a, d, c, a, d, b, a, c, d])
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = verts
	arrays[Mesh.ARRAY_INDEX] = indices
	var mesh := ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	return mesh
