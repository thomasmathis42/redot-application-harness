extends SceneTree

# E1 is a runtime behavior. Check what actually persists after an uncached reload.
func _init() -> void:
	for method in [&"create_trimesh_collision", &"create_convex_collision", &"create_multiple_convex_collisions"]:
		for layout in ["raw", "owned", "child"]:
			if not _round_trip(method, layout):
				push_error("Collision round trip failed for %s (%s)" % [method, layout])
				quit(1)
				return
	print("RAH collision checks passed")
	quit()


func _round_trip(method: StringName, layout: String) -> bool:
	var mesh := MeshInstance3D.new()
	mesh.name = "Mesh"
	mesh.mesh = BoxMesh.new()
	var scene: Node3D = mesh
	if layout == "child":
		scene = Node3D.new()
		scene.name = "Root"
		scene.add_child(mesh)
		mesh.owner = scene
	mesh.call(method)
	var body := mesh.get_node("Mesh_col") as StaticBody3D
	var count := body.get_child_count()
	if layout == "owned":
		body.owner = scene
		for shape in body.get_children():
			shape.owner = scene
	var packed := PackedScene.new()
	var err := packed.pack(scene)
	scene.free()
	var path := "user://%s_%s.tscn" % [method, layout]
	if count < 1 or err != OK or ResourceSaver.save(packed, path) != OK:
		return false
	var saved := ResourceLoader.load(path, "", ResourceLoader.CACHE_MODE_IGNORE) as PackedScene
	if not saved:
		return false
	var instance := saved.instantiate()
	var restored := instance.get_node_or_null("Mesh/Mesh_col" if layout == "child" else "Mesh_col") as StaticBody3D
	var ok := restored == null
	if layout != "raw":
		ok = restored != null and restored.owner == instance and restored.get_child_count() == count
		if ok:
			for shape in restored.get_children():
				ok = ok and shape is CollisionShape3D and shape.owner == instance and shape.shape != null
	instance.free()
	return ok
