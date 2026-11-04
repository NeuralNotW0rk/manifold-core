extends SceneTree
## Headless checks for ManifoldScatter: instances sit on the ground, at the
## layer's density, inside its slope limits, standing as asked, and come back
## identical when rebuilt, on the planet and on a fractal world.
## Run with `--script res://tests/scatter.gd`; prints SCATTER TEST PASS or
## FAIL lines.

const RANGE := 40.0
const COUNT_RADIUS := 28.0 # well inside the range, so fully loaded

var _failures := 0
var _world: ManifoldWorld
var _viewer: Node3D
var _scatter: ManifoldScatter
var _even: ManifoldScatterLayer # stands up, any slope
var _steep: ManifoldScatterLayer # along the normal, gentle slopes only
var _stage := 0
var _snapshot := PackedVector3Array()


func _check(ok: bool, what: String) -> void:
	if not ok:
		_failures += 1
		print("SCATTER TEST FAIL: " + what)


func _layer(seed: int, density: float, align: float, slope_max: float) -> ManifoldScatterLayer:
	var layer := ManifoldScatterLayer.new()
	layer.mesh = BoxMesh.new()
	layer.seed = seed
	layer.density = density
	layer.cell_size = 4.0
	layer.view_range = RANGE
	layer.align = align
	layer.slope_max = slope_max
	layer.sink = 0.0
	return layer


func _initialize() -> void:
	_world = ManifoldWorld.new()
	_viewer = Node3D.new()
	_viewer.name = "Viewer"
	_world.viewer_path = NodePath("../Viewer")
	_scatter = ManifoldScatter.new()
	_scatter.world_path = NodePath("../World")
	_world.name = "World"
	_scatter.detail = 0.0
	_scatter.budget_ms = 1000.0
	_even = _layer(1, 0.5, 0.0, 90.0)
	_steep = _layer(2, 0.2, 1.0, 20.0)
	_scatter.layers = [_even, _steep]
	root.add_child(_world)
	root.add_child(_viewer)
	root.add_child(_scatter)


# [layer, global transform] for every instance.
func _instances() -> Array:
	var out := []
	for layer in 2:
		for t in _scatter.get_instance_transforms(layer):
			out.append([layer, t])
	return out


func _check_world(label: String) -> void:
	var instances := _instances()
	_check(instances.size() == _scatter.get_instance_count(), label + ": instance count matches")
	var near := 0
	var worst_surface := 0.0
	var worst_up := 0.0
	var worst_slope := 0.0
	for item in instances:
		var t: Transform3D = item[1]
		var axis := t.basis.y.normalized()
		var up := _world.up_at(t.origin)
		# On the surface: for the layer standing along the normal, a short ray
		# back along it meets the ground where the instance stands.
		if item[0] == 1:
			var hit := _world.raycast(t.origin + axis * 0.1, -axis, 1.0)
			worst_surface = maxf(worst_surface, absf(hit - 0.1) if hit >= 0.0 else 99.0)
		if item[0] == 0:
			worst_up = maxf(worst_up, rad_to_deg(axis.angle_to(up)))
			if (t.origin - _viewer.global_position).slide(up).length() < COUNT_RADIUS:
				near += 1
		else:
			worst_slope = maxf(worst_slope, rad_to_deg(axis.angle_to(up)))
	_check(worst_surface < 0.03, label + ": on the surface (worst %.3f m)" % worst_surface)
	_check(worst_up < 0.01, label + ": align 0 stands up (worst %.3f deg)" % worst_up)
	_check(worst_slope <= 20.01, label + ": slope_max 20 (worst %.2f deg)" % worst_slope)
	print("%s: %d instances, %d chunks, %d within %d m" % [label, instances.size(), _scatter.get_chunk_count(),
			near, COUNT_RADIUS])


func _positions() -> PackedVector3Array:
	var out := PackedVector3Array()
	for item in _instances():
		out.append((item[1] as Transform3D).origin)
	out.sort()
	return out


func _settled() -> bool:
	return _scatter.get_pending_count() == 0 and _scatter.get_instance_count() > 0


func _process(_delta: float) -> bool:
	match _stage:
		0: # stand on the planet
			_viewer.global_position = _world.surface_point(Vector3.UP) + Vector3.UP * 2.0
			_stage = 1
		1:
			if _settled():
				_check_world("planet")
				# Density: the even layer's count within the radius against
				# 0.5 per square metre of (nearly flat) ground.
				var expected := 0.5 * PI * COUNT_RADIUS * COUNT_RADIUS
				var near := 0
				for item in _instances():
					var t: Transform3D = item[1]
					if item[0] == 0 and (t.origin - _viewer.global_position).slide(Vector3.UP).length() < COUNT_RADIUS:
						near += 1
				_check(absf(near - expected) < 0.15 * expected,
						"planet: density %d instances vs %d expected" % [near, int(expected)])
				_snapshot = _positions()
				_scatter.rebuild()
				_stage = 2
		2:
			if _settled():
				_check(_positions() == _snapshot, "planet: rebuilt identically")
				# Away and back: the chunks unload and rebuild the same.
				_viewer.global_position += Vector3(500, 0, 0)
				_stage = 3
		3:
			if _scatter.get_pending_count() == 0:
				_viewer.global_position = _world.surface_point(Vector3.UP) + Vector3.UP * 2.0
				_stage = 4
		4:
			if _settled():
				_check(_positions() == _snapshot, "planet: same after leaving and coming back")
				# Tightening a filter only removes instances.
				_even.slope_max = 10.0
				_stage = 5
		5:
			if _settled():
				var after := _positions()
				var subset := true
				for p in after:
					subset = subset and _snapshot.has(p)
				_check(subset and after.size() < _snapshot.size(), "planet: slope_max 10 keeps a subset")
				_even.slope_max = 90.0
				_world.world = 4 # tree planet
				_stage = 6
		6:
			if _world.get_fractal() != null:
				_viewer.global_position = _world.surface_point(Vector3(0.3, 1, 0.2)) \
						+ _world.up_at(_world.surface_point(Vector3(0.3, 1, 0.2))) * 2.0
				_stage = 7
		7:
			if _settled():
				_check_world("tree planet")
				# Time a full rebuild: the budget lets one frame build it all.
				_scatter.budget_ms = 10000.0
				_scatter.rebuild()
				_stage = 8
		8:
			if _settled():
				print("tree planet: built %d chunks, %d instances in %.1f ms" % [_scatter.get_chunk_count(),
						_scatter.get_instance_count(), _scatter.get_last_build_ms()])
				print("SCATTER TEST PASS" if _failures == 0 else "SCATTER TEST FAIL: %d failures" % _failures)
				for node in [_scatter, _viewer, _world]:
					node.queue_free()
				quit(0 if _failures == 0 else 1)
	return false
