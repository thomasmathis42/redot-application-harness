extends Node3D

func _ready() -> void:
	var buffer := VoxelBuffer.new()
	buffer.create(19, 19, 19)
	for z in range(19):
		for x in range(19):
			for y in range(19):
				buffer.set_voxel_f(float(y) - 8.5, x, y, z, VoxelBuffer.CHANNEL_SDF)
	var mesher := VoxelMesherTransvoxel.new()
	var mesh := mesher.build_mesh(buffer, [])
	if mesh == null or mesh.get_surface_count() != 1 or mesh.surface_get_array_len(0) <= 0:
		_fail("buffer mesh missing")
		return
	print("Voxel buffer mesh: surfaces=1 vertices_positive=true")
	var terrain := VoxelTerrain.new()
	terrain.generator = VoxelGeneratorFlat.new()
	terrain.generator.height = 8.0
	terrain.mesher = mesher
	terrain.generate_collisions = false
	terrain.max_view_distance = 32
	add_child(terrain)
	var viewer := VoxelViewer.new()
	viewer.view_distance = 32
	viewer.requires_collisions = false
	add_child(viewer)
	var loaded := false
	var tool := terrain.get_voxel_tool()
	tool.channel = VoxelBuffer.CHANNEL_SDF
	for attempt in range(300):
		await get_tree().process_frame
		if terrain.has_data_block(Vector3i.ZERO):
			loaded = true
			break
	if not loaded or tool.get_voxel_f(Vector3i(1, 1, 1)) >= 0.0 or tool.get_voxel_f(Vector3i(1, 15, 1)) <= 0.0:
		_fail("flat terrain samples differ")
		return
	print("Voxel terrain: loaded=true solid=true air=true")
	var library := VoxelBlockyLibrary.new()
	var saved := ResourceSaver.save(library, "user://voxel_library.tres") == OK
	var restored := ResourceLoader.load("user://voxel_library.tres", "", ResourceLoader.CACHE_MODE_IGNORE)
	if not saved or not restored is VoxelBlockyLibrary:
		_fail("library round trip failed")
		return
	print("Voxel library: saved=true class=VoxelBlockyLibrary")
	viewer.queue_free()
	terrain.queue_free()
	await get_tree().process_frame
	print("Voxel compat game quit")
	get_tree().quit()

func _fail(message: String) -> void:
	push_error("Voxel compat: " + message)
	get_tree().quit(1)
