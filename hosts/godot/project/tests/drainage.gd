extends SceneTree
## Headless checks for the drainage network in Godot: ManifoldWorld hands
## over a network that drains to its sea, and drainage_overlay.gd draws it
## as lines and rebuilds when the sea level changes.
## Run with `--script res://tests/drainage.gd`; prints DRAINAGE TEST PASS or
## FAIL lines.

var _failures := 0


func _check(ok: bool, what: String) -> void:
	if not ok:
		_failures += 1
		print("DRAINAGE TEST FAIL: " + what)


func _initialize() -> void:
	var world := ManifoldWorld.new()
	root.add_child(world)

	var net: Dictionary = world.planet_drainage(100.0, 0.3, 1)
	_check(not net.is_empty(), "a network for 100 m spacing")
	if not net.is_empty():
		var n: int = net["ground"].size()
		_check(n > 1000, "it has nodes")
		for key in ["heights", "water_levels", "drains_to", "drainage", "areas"]:
			_check(net[key].size() == n, key + " has one per node")
		var to_sea := 0.0
		var total := 0.0
		for i in n:
			total += net["areas"][i]
			if net["drains_to"][i] < 0:
				to_sea += net["drainage"][i]
		_check(absf(to_sea / total - 1.0) < 1.0e-3, "everything drains to the sea")
		_check(absf(float(net["spacing"]) - 100.0) < 15.0, "about the asked spacing")
	_check(world.planet_drainage(0.0, 0.3, 1).is_empty(), "spacing 0 is refused")

	var overlay = load("res://drainage_overlay.gd").new()
	overlay.world_path = NodePath("../" + String(world.name))
	overlay.spacing = 100.0
	overlay.enabled = true
	root.add_child(overlay)
	overlay._process(0.0)
	var lines: ArrayMesh = overlay.mesh
	_check(lines != null and lines.get_surface_count() == 2, "the overlay draws rivers and water")
	var before := lines.surface_get_array_len(0) if lines else 0
	var sea_before := lines.surface_get_array_len(1) if lines else 0
	_check(before > 0 and before % 6 == 0, "rivers as ribbons of two triangles")
	_check(sea_before > 0 and sea_before % 3 == 0, "water in triangles")
	world.erosion_sea_level = 80.0
	overlay._process(0.0)
	var after: ArrayMesh = overlay.mesh
	_check(after != lines, "a new sea level rebuilds it")
	if after:
		_check(after.surface_get_array_len(0) < before, "a higher sea leaves fewer rivers")
		_check(after.surface_get_array_len(1) > sea_before, "and more water")

	print("DRAINAGE TEST PASS" if _failures == 0 else "DRAINAGE TEST FAILED (%d)" % _failures)
	quit(1 if _failures else 0)
