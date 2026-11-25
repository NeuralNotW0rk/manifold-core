@tool
extends MeshInstance3D
## Draws the planet's coarse drainage network: the one the last erosion bake's
## landscape stage eroded (ManifoldWorld.planet_landscape), or with none, the
## bare planet's (ManifoldWorld.planet_drainage, at this node's spacing and
## jitter).
##
## Rivers: a flat ribbon from each node on dry ground to the node its water
## flows to, wherever at least min_area drains through it; wider and whiter
## the more does (log scale, up to river_width). Standing water: flat at its
## level over the network's triangles, lakes teal and the sea dark blue.
## Inside water the network's links only follow the order it filled in, so
## they aren't drawn; a lake drains out over the dry node on its rim where
## its outflow ribbon starts.
##
## It rebuilds when the planet's parameters, erosion_sea_level or
## erosion_standing_water change, and when an erosion bake lands.
## `--drainage` turns it on at startup, and N toggles it while playing.

@export var world_path: NodePath
@export var enabled := false:
	set(v):
		enabled = v
		visible = v
		_stale = true
## Metres between neighbouring nodes (mf_drainage_params.spacing).
@export_range(10.0, 500.0, 1.0, "or_greater", "suffix:m") var spacing := 50.0:
	set(v):
		spacing = v
		_stale = true
## How far nodes move at random, in spacings; 0 leaves the geodesic rows.
@export_range(0.0, 0.4, 0.01) var jitter := 0.3:
	set(v):
		jitter = v
		_stale = true
@export var jitter_seed := 1:
	set(v):
		jitter_seed = v
		_stale = true
## Least area draining through a node for its river to be drawn.
@export_range(0.0, 10.0, 0.001, "or_greater", "suffix:km²") var min_area := 0.05:
	set(v):
		min_area = v
		_redraw = true
## The widest river's ribbon; the narrowest is a quarter of it.
@export_range(1.0, 200.0, 1.0, "suffix:m") var river_width := 24.0:
	set(v):
		river_width = v
		_redraw = true
## Metres rivers float over the ground (or water), to stay out of it.
@export_range(0.0, 50.0, 0.5, "suffix:m") var lift := 3.0:
	set(v):
		lift = v
		_redraw = true

const SMALL_RIVER := Color(0.1, 0.3, 0.9)
const LARGE_RIVER := Color(0.85, 0.93, 1.0)
const LAKE := Color(0.05, 0.45, 0.45)
const SEA := Color(0.02, 0.08, 0.25)

var _world: Node
var _network: Dictionary
var _inputs: Array = [] # what the network was built from
var _stale := true
var _redraw := false
var _material := StandardMaterial3D.new()


func _ready() -> void:
	if not Engine.is_editor_hint() and "--drainage" in OS.get_cmdline_user_args():
		enabled = true
	visible = enabled
	_material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	_material.vertex_color_use_as_albedo = true
	_material.vertex_color_is_srgb = true
	_material.cull_mode = BaseMaterial3D.CULL_DISABLED
	cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF


func _unhandled_key_input(event: InputEvent) -> void:
	if Engine.is_editor_hint():
		return
	var key := event as InputEventKey
	if key and key.pressed and not key.echo and key.keycode == KEY_N:
		enabled = not enabled


func _process(_delta: float) -> void:
	if not enabled:
		return
	if _world == null:
		_world = get_node_or_null(world_path)
		if _world == null:
			return
		_world.erosion_baked.connect(func(): _stale = true)
	if is_inside_tree() and _world.is_inside_tree():
		global_transform = _world.global_transform
	var inputs := _inputs_now()
	if _stale or inputs != _inputs:
		_build(inputs)
	elif _redraw:
		_make_mesh()


func _inputs_now() -> Array:
	return [_world.planet_radius, _world.planet_amplitude, _world.planet_frequency,
			_world.planet_octaves, _world.planet_seed, _world.erosion_sea_level,
			_world.erosion_standing_water, _world.erosion]


func _build(inputs: Array) -> void:
	_stale = false
	_inputs = inputs
	_network = _world.planet_landscape()
	var which := "eroded"
	if _network.is_empty():
		_network = _world.planet_drainage(spacing, jitter, jitter_seed)
		which = "bare"
	if _network.is_empty():
		mesh = null
		return
	var levels: PackedFloat32Array = _network["water_levels"]
	var heights: PackedFloat32Array = _network["heights"]
	var drains_to: PackedInt32Array = _network["drains_to"]
	var areas: PackedFloat32Array = _network["areas"]
	var sea := 0.0
	var lake := 0.0
	var total := 0.0
	for i in areas.size():
		total += areas[i]
		if drains_to[i] < 0:
			sea += areas[i]
		elif levels[i] > heights[i]:
			lake += areas[i]
	print("drainage (%s): %d nodes %.1f m apart in %.0f ms; %.1f%% sea, %.1f%% lakes" % [
		which, areas.size(), _network["spacing"], _network["ms"], 100.0 * sea / total, 100.0 * lake / total])
	_make_mesh()


func _make_mesh() -> void:
	_redraw = false
	var ground: PackedVector3Array = _network["ground"]
	var heights: PackedFloat32Array = _network["heights"]
	var levels: PackedFloat32Array = _network["water_levels"]
	var drains_to: PackedInt32Array = _network["drains_to"]
	var drainage: PackedFloat32Array = _network["drainage"]
	var triangles: PackedInt32Array = _network["triangles"]
	var center: Vector3 = _network["center"]
	var least := maxf(min_area * 1.0e6, 1.0)

	# Rivers over dry ground, sized and coloured by log area drained, from
	# the least drawn to the most anywhere.
	var most := least
	for i in drains_to.size():
		if drains_to[i] >= 0 and levels[i] <= heights[i]:
			most = maxf(most, drainage[i])
	var span := log(most / least) if most > least else 1.0
	var rivers := PackedVector3Array()
	var river_colours := PackedColorArray()
	for i in drains_to.size():
		var to := drains_to[i]
		if to < 0 or drainage[i] < least or levels[i] > heights[i]:
			continue
		var t := clampf(log(drainage[i] / least) / span, 0.0, 1.0)
		var from := _surface(i, ground, heights, levels, center, lift)
		var into := _surface(to, ground, heights, levels, center, lift)
		var side := (into - from).cross(from - center).normalized() * (river_width * lerpf(0.125, 0.5, t))
		for p in [from - side, from + side, into + side, from - side, into + side, into - side]:
			rivers.push_back(p)
			river_colours.push_back(SMALL_RIVER.lerp(LARGE_RIVER, t))

	# Water over every triangle whose corners are all under it, at its level.
	var water := PackedVector3Array()
	var water_colours := PackedColorArray()
	for k in range(0, triangles.size(), 3):
		var a := triangles[k]
		var b := triangles[k + 1]
		var c := triangles[k + 2]
		if levels[a] <= heights[a] or levels[b] <= heights[b] or levels[c] <= heights[c]:
			continue
		var colour := SEA if drains_to[a] < 0 or drains_to[b] < 0 or drains_to[c] < 0 else LAKE
		for i in [a, b, c]:
			water.push_back(_surface(i, ground, heights, levels, center, 0.3))
			water_colours.push_back(colour)

	var out := ArrayMesh.new()
	for part in [[rivers, river_colours], [water, water_colours]]:
		if part[0].is_empty():
			continue
		var arrays := []
		arrays.resize(Mesh.ARRAY_MAX)
		arrays[Mesh.ARRAY_VERTEX] = part[0]
		arrays[Mesh.ARRAY_COLOR] = part[1]
		out.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
		out.surface_set_material(out.get_surface_count() - 1, _material)
	mesh = out if out.get_surface_count() > 0 else null


# Node i's ground, or the water over it, lifted clear by `up` metres.
func _surface(i: int, ground: PackedVector3Array, heights: PackedFloat32Array,
		levels: PackedFloat32Array, center: Vector3, up: float) -> Vector3:
	var out := (ground[i] - center).normalized()
	return ground[i] + out * (maxf(levels[i] - heights[i], 0.0) + up)
