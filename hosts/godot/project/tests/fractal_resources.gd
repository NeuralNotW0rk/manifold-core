extends SceneTree
## Headless checks for authoring fractals as resources: presets come out as
## editable folds, folds and region settings save and load exactly, edits
## reach the world on the next frame, rejected edits leave it alone, and
## `world` picks presets.
## Run with `--script res://tests/fractal_resources.gd`; prints FRACTAL TEST
## PASS or FAIL lines.

var _failures := 0
var _world: ManifoldWorld
var _sphere: ManifoldFold
var _frame := 0


func _check(ok: bool, what: String) -> void:
	if not ok:
		_failures += 1
		print("FRACTAL TEST FAIL: " + what)


# Distance from 3 km up straight down to the surface; -1 on a miss.
func _depth() -> float:
	return _world.raycast(Vector3(0, 5500, 0), Vector3.DOWN, 9000.0) # 500 m over the planet's radius


func _initialize() -> void:
	# Presets: the tree planet is a rotate, abs, menger, scale and plane loop
	# around a box, with the named fields reading the raw ones.
	var tree := ManifoldFractal.from_preset(4, 2500.0)
	_check(tree.head.size() == 0 and tree.loop.size() == 5 and tree.tail.size() == 1, "tree planet layout")
	var rotate: ManifoldFold = tree.loop[0]
	_check(rotate.op == 10 and is_equal_approx(rotate.get("angle"), 0.44), "rotate Y angle")
	rotate.set("angle", 0.5)
	_check(is_equal_approx(rotate.k, 0.5), "angle writes k")

	# A new op starts from values Manifold accepts.
	var fold := ManifoldFold.new()
	fold.op = 4 # sphere fold
	_check(fold.get("min_radius") == 0.5 and fold.get("fixed_radius") == 1.0, "sphere fold defaults")

	# Saving keeps every field, including ones equal to a new fold's.
	var odd := ManifoldFold.new()
	odd.op = 7 # scale and translate
	odd.set("offset", Vector3(1, 1, 1))
	tree.tail = [tree.tail[0], odd]
	tree.region_enabled = true
	tree.region_rotation = 0.25
	tree.region_anchor = 1
	var path := "user://fractal_resources_test.tres"
	_check(ResourceSaver.save(tree, path) == OK, "save")
	var loaded := ResourceLoader.load(path, "", ResourceLoader.CACHE_MODE_IGNORE) as ManifoldFractal
	_check(loaded != null and loaded.loop.size() == 5 and loaded.tail.size() == 2, "load layout")
	if loaded:
		_check(is_equal_approx(loaded.scale, tree.scale) and loaded.iterations == tree.iterations, "load params")
		for i in 5:
			_check(loaded.loop[i].data == tree.loop[i].data, "load loop fold %d" % i)
		_check(loaded.tail[1].op == 7 and loaded.tail[1].get("offset") == Vector3(1, 1, 1), "load offset (1, 1, 1)")
		_check(loaded.region_enabled and loaded.region_rotation == 0.25 and loaded.region_anchor == 1
				and loaded.region_size == tree.region_size, "load regions")
	DirAccess.remove_absolute(ProjectSettings.globalize_path(path))

	_world = ManifoldWorld.new()
	root.add_child.call_deferred(_world)


func _process(_delta: float) -> bool:
	_frame += 1
	if _frame == 1:
		# A 100 m sphere, so depths are exact.
		var ball := ManifoldFractal.new()
		ball.scale = 100.0
		ball.iterations = 0
		_sphere = ManifoldFold.new()
		_sphere.op = 64
		ball.tail = [_sphere]
		_world.fractal = ball
		_check(_world.world == -2, "custom world")
		var depth := _depth()
		_check(is_equal_approx(depth, 5400.0), "sphere depth %.2f" % depth)
		_sphere.set("radius", 2.0) # applied at the end of this frame
	elif _frame == 2:
		var after := _depth()
		_check(is_equal_approx(after, 5300.0), "edit reached the world: depth %.2f" % after)
		_sphere.set("radius", -1.0) # rejected with a warning
	elif _frame == 3:
		_check(is_equal_approx(_depth(), 5300.0), "rejected edit left the world alone")
		_sphere.set("radius", 2.0) # undo the rejected edit...
		_world.fractal.combine = 1 # ...and add the 200 m sphere to the planet, which buries it
	elif _frame == 4:
		var depth := _depth()
		_check(depth > 300.0 and depth < 600.0, "combine reached the world: ground at depth %.1f" % depth)
		# Regions, every one the fractal alone. Steps near region borders are
		# shorter, so rays may stop up to the hit threshold short.
		_world.fractal.combine = 0
		_world.fractal.region_enabled = true
		_world.fractal.region_fraction = 1.0
	elif _frame == 5:
		var depth := _depth()
		_check(depth > 5298.0 and depth <= 5300.01, "regions reached the world: all fractal, depth %.2f" % depth)
		_world.fractal.region_fraction = 0.0 # and all planet
	elif _frame == 6:
		var depth := _depth()
		_check(depth > 300.0 and depth < 600.0, "regions: all planet, ground at depth %.1f" % depth)
		_world.world = 0
		_check(_world.world == 0 and _world.fractal != null and _world.fractal.loop.size() > 0, "world picks a preset")
		_world.world = -3
		var box: ManifoldFractal = _world.fractal
		_check(box != null and box.combine == 1 and is_equal_approx(box.tail[0].u.x * box.scale, 5000.0),
				"world -3 adds a Mandelbox as wide as the planet")
		depth = _depth()
		_check(depth > 0.0 and depth <= 500.01, "planet + Mandelbox keeps the planet: ground at depth %.1f" % depth)
		_world.world = -1
		_check(_world.fractal == null and _depth() > 0.0, "world -1 is the planet")
		print("FRACTAL TEST PASS" if _failures == 0 else "FRACTAL TEST FAIL: %d checks" % _failures)
		quit(0 if _failures == 0 else 1)
	return false
