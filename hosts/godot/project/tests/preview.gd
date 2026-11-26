extends SceneTree
## Headless checks for the erosion preview: with a preview resolution under
## the full one, a quick bake lands first (is_erosion_preview) with the full
## bake already under way, then the full bake replaces it; with the preview
## off, only the full bake lands.
## Run with `--script res://tests/preview.gd`; prints PREVIEW TEST PASS or
## FAIL lines.

const TIMEOUT_MS := 60000

var _failures := 0
var _world: ManifoldWorld
var _landed: Array = [] # [is_erosion_preview, is_eroding] per bake
var _stage := 0
var _start := 0


func _check(ok: bool, what: String) -> void:
	if not ok:
		_failures += 1
		print("PREVIEW TEST FAIL: " + what)


func _initialize() -> void:
	_world = ManifoldWorld.new()
	_world.erosion_resolution = 64
	_world.erosion_preview_resolution = 16
	_world.erosion_landscape_years = 0.0 # quicker; the stage runs the same either way
	root.add_child(_world)
	_world.erosion_baked.connect(func(): _landed.append([_world.is_erosion_preview(), _world.is_eroding()]))
	_world.erosion = true
	_start = Time.get_ticks_msec()


func _process(_delta: float) -> bool:
	if Time.get_ticks_msec() - _start > TIMEOUT_MS:
		_check(false, "timed out at stage %d with %s" % [_stage, _landed])
		_finish()
	elif _stage == 0 and _landed.size() >= 2 and not _world.is_eroding():
		_check(_landed[0] == [true, true], "the preview lands first, the full bake under way")
		_check(_landed[1] == [false, false], "then the full bake, and nothing more")
		_check(_landed.size() == 2, "two bakes, not %d" % _landed.size())
		# Preview off: one bake.
		_landed.clear()
		_world.erosion_preview_resolution = 0
		_world.erosion_seed = 2
		_stage = 1
	elif _stage == 1 and _landed.size() >= 1 and not _world.is_eroding():
		_check(_landed == [[false, false]], "with the preview off, only the full bake: %s" % [_landed])
		_finish()
	return false


func _finish() -> void:
	print("PREVIEW TEST PASS" if _failures == 0 else "PREVIEW TEST FAILED (%d)" % _failures)
	quit(1 if _failures else 0)
