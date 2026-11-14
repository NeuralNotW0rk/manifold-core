extends CharacterBody3D
## Walks on a Manifold planet: gravity points at the planet centre, and the
## body keeps itself upright against the local "up".
##
## Mouse looks (click to capture, Esc to release), as do the arrow keys
## (for remote desktops that don't capture the mouse), WASD moves, Space jumps,
## left click digs where you look, right click fills. F toggles flying,
## through walls: WASD moves where you look, Space and Ctrl rise and sink,
## and Shift goes five times faster. Flying covers your height above the
## ground each second (never under fly_speed), so it's slow near the ground
## and quick from orbit; the mouse wheel scales that while flying.
##
## Run with `-- --selftest` to check headless that the player lands on the
## mesh, falls into a hole carved beneath it, and that a mound filled in
## beside it reaches the collision mesh; prints SELFTEST PASS/FAIL.
## Add `--world N` to start on a fractal preset (see ManifoldWorld.world).
## Add `--interior-spacing N` to mesh with ManifoldWorld.interior_spacing.
## With a fractal, `--combine N` sets how it meets the planet (3, intersect,
## makes its air caves inside the planet; see ManifoldFractal.combine) and
## `--zoom X` scales it about the planet's centre.
##
## P prints the camera's place and heading as `--camera x,y,z,dx,dy,dz` and
## copies it to the clipboard; start with it to fly from exactly that view.
## C swaps the raymarcher for meshes of the world (world_chunks.gd; `--chunks-only`);
## H has them shadow the raymarched world instead (`--chunks-shadow`).
##
## `--erosion` bakes the planet's erosion at startup (ManifoldWorld.erosion;
## `--erosion-resolution N` sets its texels per face, `--erosion-talus T`
## its talus, and `--erosion-set NAME=X` any erosion_NAME, as
## `--erosion-set stream_power=0`). `--set NAME=VALUE` sets any ManifoldWorld
## property, as `--set erosion=false` or `--set planet_amplitude=400.0`.
## `--screenshot PATH` saves a PNG of the view once any bake has
## landed and the world has settled, then quits.

@export var world_path: NodePath
@export var walk_speed := 6.0
@export var jump_speed := 5.0
@export var gravity := 9.8
@export var mouse_sensitivity := 0.003
@export var key_look_speed := 1.5 # radians per second, arrow keys
@export var carve_radius := 3.0
@export var fly_speed := 20.0 # m/s; the least flying goes, near the ground
@export var fly_height_speed := 1.0 # heights above the ground per second

@onready var world := get_node(world_path)
@onready var camera: Camera3D = $Camera3D

var _selftest := "--selftest" in OS.get_cmdline_user_args()
var _frame := 0
var _landed_at := Vector3.ZERO
var _saw_background_remesh := false
var _mound_from := Vector3.ZERO
var _mound_before := 0.0
var _flying := false
var _fly_boost := 1.0 # mouse wheel
var _spawned := false
var _chunks: Node # world_chunks.gd


func _ready() -> void:
	var args := OS.get_cmdline_user_args()
	var world_arg := args.find("--world")
	if world_arg >= 0 and world_arg + 1 < args.size():
		world.world = int(args[world_arg + 1])
	for i in args.size() - 1:
		if args[i] == "--set":
			var pair: PackedStringArray = args[i + 1].split("=")
			if pair.size() == 2:
				world.set(pair[0], str_to_var(pair[1]))
	if "--erosion" in args:
		var res_arg := args.find("--erosion-resolution")
		if res_arg >= 0 and res_arg + 1 < args.size():
			world.erosion_resolution = int(args[res_arg + 1])
		var talus_arg := args.find("--erosion-talus")
		if talus_arg >= 0 and talus_arg + 1 < args.size():
			world.erosion_talus = float(args[talus_arg + 1])
		for i in args.size() - 1:
			if args[i] == "--erosion-set":
				var pair: PackedStringArray = args[i + 1].split("=")
				if pair.size() == 2:
					world.set("erosion_" + pair[0], float(pair[1]))
		world.erosion = true
	world.erosion_baked.connect(_on_erosion_baked)
	var shot_arg := args.find("--screenshot")
	if shot_arg >= 0 and shot_arg + 1 < args.size():
		_screenshot.call_deferred(args[shot_arg + 1])
	var spacing_arg := args.find("--interior-spacing")
	if spacing_arg >= 0 and spacing_arg + 1 < args.size():
		world.interior_spacing = int(args[spacing_arg + 1])
	var combine_arg := args.find("--combine")
	var zoom_arg := args.find("--zoom")
	if world.fractal and (combine_arg >= 0 or zoom_arg >= 0):
		if combine_arg >= 0 and combine_arg + 1 < args.size():
			world.fractal.combine = int(args[combine_arg + 1])
		if zoom_arg >= 0 and zoom_arg + 1 < args.size():
			var zoom := float(args[zoom_arg + 1])
			world.fractal.scale *= zoom
			world.fractal.bound_radius *= zoom
		# The world takes fractal edits at the end of the frame; spawn after.
		_spawn.call_deferred()
	else:
		_spawn()
	if not _selftest:
		Input.mouse_mode = Input.MOUSE_MODE_CAPTURED
	_chunks = preload("res://world_chunks.gd").new()
	_chunks.world_path = world.get_path()
	var sun_node := get_node_or_null("../Sun")
	if sun_node:
		_chunks.sun_path = sun_node.get_path()
	get_parent().add_child.call_deferred(_chunks)
	# FSR2 and TAA keep each pixel's history, which the raymarcher's surface
	# needs readying for (see RaymarchMotion).
	var viewport := get_viewport()
	if viewport.scaling_3d_mode == Viewport.SCALING_3D_MODE_FSR2 or viewport.use_taa:
		if not camera.compositor:
			camera.compositor = Compositor.new()
		var effects := camera.compositor.compositor_effects
		effects.append(RaymarchMotion.new())
		camera.compositor.compositor_effects = effects


# A bake can raise the ground over the player: step back on top of it.
func _on_erosion_baked() -> void:
	if _flying:
		return
	var up: Vector3 = world.up_at(global_position)
	var ground: Vector3 = world.surface_point(up)
	if (global_position - ground).dot(up) < 1.0:
		global_position = ground + up * 2.0
		velocity = Vector3.ZERO


func _screenshot(path: String) -> void:
	# Let the bake start, finish and the shaders settle.
	for i in 10:
		await get_tree().process_frame
	while world.is_eroding():
		await get_tree().process_frame
	for i in 60:
		await get_tree().process_frame
	var image := get_viewport().get_texture().get_image()
	var err := image.save_png(path)
	print("screenshot ", path, " " if err == OK else " failed: ", "" if err == OK else error_string(err))
	get_tree().quit()


func _spawn() -> void:
	var args := OS.get_cmdline_user_args()
	var camera_arg := args.find("--camera")
	if camera_arg >= 0 and camera_arg + 1 < args.size():
		var v := args[camera_arg + 1].split_floats(",")
		_place_camera(Vector3(v[0], v[1], v[2]), Vector3(v[3], v[4], v[5]))
	else:
		# Just off the axis, which fractals often only graze.
		var ground: Vector3 = world.surface_point(Vector3(0.05, 1.0, 0.03))
		global_position = ground + world.up_at(ground) * 2.0
	world.update_region(global_position)
	_spawned = true


# Puts the camera at `at` looking along `look`, flying so it stays there.
func _place_camera(at: Vector3, look: Vector3) -> void:
	var up: Vector3 = world.up_at(at)
	look = look.normalized()
	var forward := look - up * look.dot(up)
	if forward.length_squared() < 1e-6:
		forward = up.cross(Vector3.RIGHT if absf(up.x) < 0.9 else Vector3.FORWARD)
	global_basis = Basis.looking_at(forward.normalized(), up)
	global_position = at - up * camera.position.y
	camera.rotation = Vector3(asin(clampf(look.dot(up), -1.0, 1.0)), 0.0, 0.0)
	_flying = true
	$Shape.disabled = true


# Prints the camera's place and heading as a --camera argument, and copies it.
func _print_camera() -> void:
	var at := camera.global_position
	var look := -camera.global_basis.z
	var text := "--camera %.3f,%.3f,%.3f,%.5f,%.5f,%.5f" % [at.x, at.y, at.z, look.x, look.y, look.z]
	print("CAMERA %s (window %s)" % [text, get_viewport().get_visible_rect().size])
	DisplayServer.clipboard_set(text)


func _unhandled_input(event: InputEvent) -> void:
	var captured := Input.mouse_mode == Input.MOUSE_MODE_CAPTURED
	if event is InputEventMouseMotion and captured:
		rotate_object_local(Vector3.UP, -event.relative.x * mouse_sensitivity)
		camera.rotation.x = clampf(camera.rotation.x - event.relative.y * mouse_sensitivity, -1.5, 1.5)
	elif event is InputEventMouseButton and event.pressed:
		if not captured:
			Input.mouse_mode = Input.MOUSE_MODE_CAPTURED
		elif _flying and (event.button_index == MOUSE_BUTTON_WHEEL_UP or event.button_index == MOUSE_BUTTON_WHEEL_DOWN):
			var notch := 1.25 if event.button_index == MOUSE_BUTTON_WHEEL_UP else 0.8
			_fly_boost = clampf(_fly_boost * notch, 0.05, 100.0)
			print("fly speed x%.2f" % _fly_boost)
		elif event.button_index == MOUSE_BUTTON_LEFT or event.button_index == MOUSE_BUTTON_RIGHT:
			world.carve_ray(camera.global_position, -camera.global_basis.z, 200.0, carve_radius,
				event.button_index == MOUSE_BUTTON_RIGHT)
	elif event is InputEventKey and event.pressed and event.keycode == KEY_ESCAPE:
		Input.mouse_mode = Input.MOUSE_MODE_VISIBLE
	elif event is InputEventKey and event.pressed and not event.echo and event.keycode == KEY_F:
		_flying = not _flying
		$Shape.disabled = _flying
		velocity = Vector3.ZERO
	elif event is InputEventKey and event.pressed and not event.echo and event.keycode == KEY_C:
		# Chunks in place of the raymarcher, not beside it: drawing both pays
		# for both, and the coarser mesh shows through the march.
		var on: bool = not (_chunks.enabled and _chunks.mode == _chunks.Mode.DRAW_ONLY)
		_chunks.mode = _chunks.Mode.DRAW_ONLY
		_chunks.enabled = on
		print("world chunks ", "on (raymarcher off)" if on else "off")
	elif event is InputEventKey and event.pressed and not event.echo and event.keycode == KEY_H:
		var on: bool = not (_chunks.enabled and _chunks.mode == _chunks.Mode.SHADOW)
		_chunks.mode = _chunks.Mode.SHADOW
		_chunks.enabled = on
		print("chunk shadow maps ", "on" if on else "off")
	elif event is InputEventKey and event.pressed and not event.echo and event.keycode == KEY_P:
		_print_camera()


func _process(delta: float) -> void:
	var turn := float(Input.is_physical_key_pressed(KEY_LEFT)) - float(Input.is_physical_key_pressed(KEY_RIGHT))
	var tilt := float(Input.is_physical_key_pressed(KEY_UP)) - float(Input.is_physical_key_pressed(KEY_DOWN))
	if turn != 0.0:
		rotate_object_local(Vector3.UP, turn * key_look_speed * delta)
	if tilt != 0.0:
		camera.rotation.x = clampf(camera.rotation.x + tilt * key_look_speed * delta, -1.5, 1.5)


func _physics_process(delta: float) -> void:
	if not _spawned:
		return
	var up: Vector3 = world.up_at(global_position)
	up_direction = up
	_stand_upright(up)
	if _flying:
		_fly(up, delta)
		return

	var input := Vector2(
		float(Input.is_physical_key_pressed(KEY_D)) - float(Input.is_physical_key_pressed(KEY_A)),
		float(Input.is_physical_key_pressed(KEY_S)) - float(Input.is_physical_key_pressed(KEY_W)))
	var move := (global_basis.x * input.x + global_basis.z * input.y).normalized() * walk_speed

	var rise := velocity.dot(up)
	if is_on_floor():
		rise = jump_speed if Input.is_physical_key_pressed(KEY_SPACE) else 0.0
	rise -= gravity * delta
	velocity = move + up * rise
	move_and_slide()

	if _selftest:
		_selftest_step(up)


# Moves where the camera looks, through anything.
func _fly(up: Vector3, delta: float) -> void:
	var look := -camera.global_basis.z
	var move := global_basis.x * (float(Input.is_physical_key_pressed(KEY_D)) - float(Input.is_physical_key_pressed(KEY_A)))
	move += look * (float(Input.is_physical_key_pressed(KEY_W)) - float(Input.is_physical_key_pressed(KEY_S)))
	move += up * (float(Input.is_physical_key_pressed(KEY_SPACE)) - float(Input.is_physical_key_pressed(KEY_CTRL)))
	if move.length_squared() == 0.0:
		return
	# Height over the ground straight below; in a cave (ground above) it's
	# negative and flying keeps to fly_speed.
	var height: float = (global_position - world.surface_point(up)).dot(up)
	var speed := maxf(fly_speed, height * fly_height_speed) * _fly_boost
	speed *= 5.0 if Input.is_physical_key_pressed(KEY_SHIFT) else 1.0
	global_position += move.normalized() * speed * delta


# Turns the body so its y axis is `up`, keeping its heading.
func _stand_upright(up: Vector3) -> void:
	var forward := global_basis.z - up * global_basis.z.dot(up)
	if forward.length_squared() < 1e-6:
		forward = up.cross(global_basis.x)
	forward = forward.normalized()
	global_basis = Basis(up.cross(forward), up, forward).orthonormalized()


func _selftest_step(up: Vector3) -> void:
	_frame += 1
	if _frame == 90:
		# 1.5 s after spawning 2 m up, the player should be standing on the mesh.
		var to_ground: float = world.raycast(global_position, -up, 50.0)
		print("SELFTEST landed: on_floor=%s ground %.2f m below centre, mesh %.1f ms" % [
			is_on_floor(), to_ground, world.get_last_mesh_ms()])
		if not is_on_floor() or to_ground < 0.5 or to_ground > 1.5:
			_selftest_finish(false, "did not land on the mesh")
			return
		_landed_at = global_position
		world.carve_ray(global_position, -up, 50.0, 4.0)
	elif _frame < 210:
		_saw_background_remesh = _saw_background_remesh or world.is_remeshing()
	elif _frame == 210:
		# The carve opened a bowl beneath the player, who should have dropped
		# into it once the background remesh landed.
		var drop := (_landed_at - global_position).dot(up)
		print("SELFTEST after carve: on_floor=%s dropped %.2f m, remeshed in the background %s (%.1f ms on the worker, %.1f ms to install)" % [
			is_on_floor(), drop, _saw_background_remesh, world.get_last_mesh_ms(), world.get_last_install_ms()])
		if not _saw_background_remesh:
			_selftest_finish(false, "the carve was not remeshed in the background")
			return
		if not is_on_floor() or drop <= 2.0:
			_selftest_finish(false, "did not fall into the carved hole")
			return
		# Fill a mound 8 m to the side, measured against the collision mesh.
		_mound_from = global_position + global_basis.x * 8.0 + up * 10.0
		_mound_before = _mesh_distance(_mound_from, -up)
		world.carve_ray(_mound_from, -up, 50.0, 3.0, true)
	elif _frame == 330:
		# Once remeshed, the mesh under the mound's centre rises by its radius.
		var rise := _mound_before - _mesh_distance(_mound_from, -up)
		print("SELFTEST after fill: the mesh rose %.2f m under the mound" % rise)
		_selftest_finish(rise > 2.5 and rise < 3.5, "the filled mound did not reach the collision mesh")


# Distance along a ray to the collision mesh, ignoring the player; -1 on a miss.
func _mesh_distance(from: Vector3, direction: Vector3) -> float:
	var query := PhysicsRayQueryParameters3D.create(from, from + direction * 50.0)
	query.exclude = [get_rid()]
	var hit := get_world_3d().direct_space_state.intersect_ray(query)
	return from.distance_to(hit.position) if hit else -1.0


func _selftest_finish(passed: bool, reason: String) -> void:
	print("SELFTEST PASS" if passed else "SELFTEST FAIL: " + reason)
	get_tree().quit(0 if passed else 1)
