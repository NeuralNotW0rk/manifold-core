## Packs ambientCG materials into the raymarcher's palette: two horizontal
## strips, one layer per material in the order given, that Godot imports as
## Texture2DArrays (see palette_albedo.webp.import beside them).
##
##   palette_albedo.webp:  colour (sRGB) in rgb, height in a
##   palette_surface.webp: OpenGL normal x, y in rg, roughness in b, occlusion in a
##
## Heights are stretched to fill 0 to 1 in each layer, so height blending
## (terrain.gdshader) treats every material's bumps alike.
##
## fetch_palette.cmake downloads the materials and runs this:
##   godot --headless -s pack_palette.gd -- <source dir> <out dir> <size> <id>...
## where <source dir>/<id>/ holds <id>_1K-JPG_<map>.jpg from the zip.
extends SceneTree


func _initialize() -> void:
	var args := OS.get_cmdline_user_args()
	if args.size() < 4:
		push_error("usage: -- <source dir> <out dir> <size> <id>...")
		quit(1)
		return
	var source: String = args[0]
	var out: String = args[1]
	var size := int(args[2])
	var ids := args.slice(3)
	var albedo := Image.create(size * ids.size(), size, false, Image.FORMAT_RGBA8)
	var surface := Image.create(size * ids.size(), size, false, Image.FORMAT_RGBA8)
	for i in ids.size():
		var layer := _pack(source, ids[i], size)
		if layer.is_empty():
			quit(1)
			return
		albedo.blit_rect(layer[0], Rect2i(0, 0, size, size), Vector2i(i * size, 0))
		surface.blit_rect(layer[1], Rect2i(0, 0, size, size), Vector2i(i * size, 0))
		print("packed %s as layer %d" % [ids[i], i])
	# Lossy with alpha: a fraction of PNG's size, and Godot recompresses
	# for the GPU on import anyway.
	if albedo.save_webp(out.path_join("palette_albedo.webp"), true, 0.85) != OK \
			or surface.save_webp(out.path_join("palette_surface.webp"), true, 0.85) != OK:
		push_error("could not write to %s" % out)
		quit(1)
		return
	quit()


# The material's two layers, [albedo, surface], or [] if a map is missing.
func _pack(source: String, id: String, size: int) -> Array[Image]:
	var maps := {}
	for map in ["Color", "Displacement", "NormalGL", "Roughness", "AmbientOcclusion"]:
		var path := source.path_join(id).path_join("%s_1K-JPG_%s.jpg" % [id, map])
		var image := Image.load_from_file(path)
		if image == null:
			push_error("missing %s" % path)
			return []
		image.convert(Image.FORMAT_RGBA8)
		image.resize(size, size, Image.INTERPOLATE_LANCZOS)
		maps[map] = image.get_data()

	var color: PackedByteArray = maps["Color"]
	var height: PackedByteArray = maps["Displacement"]
	var normal: PackedByteArray = maps["NormalGL"]
	var rough: PackedByteArray = maps["Roughness"]
	var occlusion: PackedByteArray = maps["AmbientOcclusion"]
	var lo := 255
	var hi := 0
	for i in range(0, height.size(), 4):
		lo = mini(lo, height[i])
		hi = maxi(hi, height[i])
	var stretch := 255.0 / maxf(hi - lo, 1.0)

	var a := color.duplicate()
	var s := normal.duplicate()
	for i in range(0, a.size(), 4):
		a[i + 3] = int((height[i] - lo) * stretch)
		s[i + 2] = rough[i]
		s[i + 3] = occlusion[i]
	return [Image.create_from_data(size, size, false, Image.FORMAT_RGBA8, a),
			Image.create_from_data(size, size, false, Image.FORMAT_RGBA8, s)]
