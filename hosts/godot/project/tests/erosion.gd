extends SceneTree
## Headless checks for ManifoldWorld's erosion: a bake lands on a worker and
## moves the ground, a setting changed mid-bake bakes again with it,
## turning erosion off puts the bare planet back exactly, and the planet's own
## parameters rebuild the ground.
## Run with `--script res://tests/erosion.gd`; prints EROSION TEST PASS or
## FAIL lines.

const TIMEOUT_MS := 60000

var _failures := 0
var _world: ManifoldWorld
var _dirs: Array[Vector3] = []
var _bare: Array[Vector3] = []
var _first: Array[Vector3] = []
var _stage := 0
var _start := 0


func _check(ok: bool, what: String) -> void:
	if not ok:
		_failures += 1
		print("EROSION TEST FAIL: " + what)


func _points() -> Array[Vector3]:
	var out: Array[Vector3] = []
	for d in _dirs:
		out.append(_world.surface_point(d))
	return out


func _moved(a: Array[Vector3], b: Array[Vector3]) -> int:
	var n := 0
	for i in a.size():
		if a[i].distance_to(b[i]) > 0.001:
			n += 1
	return n


func _initialize() -> void:
	var rng := RandomNumberGenerator.new()
	rng.seed = 7
	for i in 32:
		_dirs.append(Vector3(rng.randf_range(-1, 1), rng.randf_range(-1, 1), rng.randf_range(-1, 1)).normalized())
	_world = ManifoldWorld.new()
	_world.erosion_resolution = 64
	root.add_child(_world)
	_start = Time.get_ticks_msec()


func _finish() -> void:
	print("EROSION TEST PASS" if _failures == 0 else "EROSION TEST FAIL: %d failures" % _failures)
	quit(0 if _failures == 0 else 1)


func _process(_delta: float) -> bool:
	if Time.get_ticks_msec() - _start > TIMEOUT_MS:
		_check(false, "timed out at stage %d" % _stage)
		_finish()
		return false
	match _stage:
		0:
			# In the tree now, so surface_point works.
			_bare = _points()
			_world.erosion = true
			_check(_world.is_eroding(), "the bake runs on a worker")
			_stage = 1
		1:
			if _world.is_eroding():
				return false
			_check(_world.get_last_erosion_ms() > 0.0, "the bake reports its time")
			_first = _points()
			_check(_moved(_bare, _first) > _dirs.size() / 2, "erosion moves most of the ground")
			# Two changes while baking: the first bake is dropped for the last settings.
			_world.erosion_seed = 2
			_world.erosion_seed = 3
			_stage = 2
		2:
			if _world.is_eroding():
				return false
			var third := _points()
			_check(_moved(_first, third) > _dirs.size() / 2, "a new seed erodes differently")
			_world.erosion = false
			_check(_moved(_bare, _points()) == 0, "turning erosion off restores the bare planet")
			# The planet's own parameters rebuild the ground.
			var amplitude: float = _world.planet_amplitude
			_world.planet_amplitude = amplitude * 0.5
			_check(_moved(_bare, _points()) > _dirs.size() / 2, "a new amplitude moves the ground")
			_world.planet_amplitude = amplitude
			_check(_moved(_bare, _points()) == 0, "setting it back restores the planet")
			_finish()
	return false
