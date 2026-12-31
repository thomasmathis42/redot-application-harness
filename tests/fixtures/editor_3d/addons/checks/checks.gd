@tool
extends EditorPlugin

# Run only on the gate's disposable project. Drive the native editor handlers
# through their connected controls, without displaying or clicking a window.
func _enter_tree() -> void:
	if OS.get_environment("RAH_3D_TEST") == "1":
		_run.call_deferred()


func _run() -> void:
	for i in 10:
		await get_tree().process_frame
	while EditorInterface.get_resource_filesystem().is_scanning():
		await get_tree().process_frame
	if not _library():
		get_tree().quit(1)
		return
	if not await _bake():
		get_tree().quit(2)
		return
	if not await _live_watch():
		get_tree().quit(3)
		return
	print("RAH 3D editor checks passed")
	get_tree().quit()


func _live_watch() -> bool:
	# The leaf must be reachable only through the editor's binary resource index.
	var leaf := StandardMaterial3D.new()
	var paint := StandardMaterial3D.new()
	if ResourceSaver.save(leaf, "res://leaf.tres") != OK:
		return false
	leaf.take_over_path("res://leaf.tres")
	paint.next_pass = leaf
	if ResourceSaver.save(paint, "res://paint.material") != OK:
		return false
	paint.take_over_path("res://paint.material")
	var box := MeshInstance3D.new()
	box.name = "Box"
	box.mesh = BoxMesh.new()
	box.material_override = paint
	box.set_script(load("res://scripts/brush.gd"))
	var model := (load("res://ship.glb") as PackedScene).instantiate()
	box.add_child(model)
	model.owner = box
	var scene := PackedScene.new()
	var err := scene.pack(box)
	box.free()
	if err != OK or ResourceSaver.save(scene, "res://watch.tscn") != OK:
		return false
	var fs := EditorInterface.get_resource_filesystem()
	fs.scan()
	for i in 10:
		await get_tree().process_frame
	while fs.is_scanning():
		await get_tree().process_frame
	EditorInterface.open_scene_from_path("res://watch.tscn")
	for i in 10:
		await get_tree().process_frame
	var edited := EditorInterface.get_edited_scene_root() as MeshInstance3D
	if not edited or not FileAccess.file_exists("res://ship_0.png"):
		return false
	var registered := {}
	for entry in ProjectSettings.get_global_class_list():
		registered[String(entry["class"])] = entry["path"]
	if (registered.get("BrushSurface") != "res://scripts/surface.gd"
			or registered.get("BrushNib") != "res://scripts/nib.gd"
			or registered.get("BrushSpare") != "res://scripts/root.gd"):
		return false
	if not _watch_change(edited, "res://leaf.tres.uid"):
		return false
	if not _watch_change(edited, "res://ship_0.png.uid"):
		return false
	if not _watch_change(edited, "res://collision.gd.import"):
		return false
	if not _watch_change(edited, "res://root.gd.import"):
		return false
	for script in ["ink", "stroke", "tip", "surface", "nib", "kit", "swatch", "palette", "dye"]:
		if not _watch_change(edited, "res://scripts/%s.gd.import" % script):
			return false
	if ResourceLoader.load_threaded_get_status("scripts/palette.gd") != ResourceLoader.THREAD_LOAD_INVALID_RESOURCE:
		return false

	# Drop the mapping after indexing. The same edge must survive via the
	# fallback stored in the binary, without reloading the material.
	var uid := ResourceLoader.get_resource_uid("res://leaf.tres")
	if not ResourceUID.has_id(uid):
		return false
	ResourceUID.remove_id(uid)
	var caught := _watch_change(edited, "res://leaf.tres.import")
	ResourceUID.add_id(uid, "res://leaf.tres")
	# The script-local namesake is registered and preloaded by an unrelated autoload.
	return caught and _watch_change(edited, "res://scripts/root.gd.import", false)


func _watch_change(edited: MeshInstance3D, sidecar: String, watched := true) -> bool:
	if not edited.visible or FileAccess.file_exists(sidecar):
		return false

	# The signal fires synchronously between the two file checks. Only the
	# scene edit should be undone. The outside change must survive rollback.
	get_undo_redo().history_changed.connect(func() -> void:
		var stream := FileAccess.open(sidecar, FileAccess.WRITE)
		stream.store_string("changed")
		stream.close()
	, CONNECT_ONE_SHOT)
	var registry := Engine.get_singleton("RAHRegistry")
	var reply: Dictionary = registry.call("call_tool", "node_set_property", {
		"scene": "res://watch.tscn", "node": ".", "property": "visible", "value": false})
	var details: Dictionary = reply.get("details", {})
	var observed: Dictionary = details.get("observed", {})
	var changed := FileAccess.file_exists(sidecar) and FileAccess.get_file_as_string(sidecar) == "changed"
	if changed:
		DirAccess.remove_absolute(sidecar)
	if not watched:
		return changed and reply.ok and not edited.visible and reply.live.changed
	return (changed and edited.visible and not reply.ok and details.get("code") == "edit_failed"
			and observed.get("commits") == 1 and observed.get("saves") == 0
			and details.get("reason") == "disk_write" and details.get("file_changed") == true
			and details.get("rolled_back") == true)


func _library() -> bool:
	var previews := EditorInterface.make_mesh_previews([BoxMesh.new(), null, SphereMesh.new()], 64)
	if previews.size() != 3 or previews.any(func(texture): return texture != null):
		return false
	var scene := Node3D.new()
	scene.name = "Library"
	for shape in [BoxMesh.new(), SphereMesh.new()]:
		var item := MeshInstance3D.new()
		item.name = shape.get_class()
		item.mesh = shape
		scene.add_child(item)
		item.owner = scene
	var packed := PackedScene.new()
	var err := packed.pack(scene)
	scene.free()
	if err != OK or ResourceSaver.save(packed, "res://library.tscn") != OK:
		return false

	var library := MeshLibrary.new()
	EditorInterface.edit_resource(library)
	var base := EditorInterface.get_base_control()
	var importer := base.find_children("*", "MeshLibraryEditor", true, false)[0]
	var dialog := importer.find_children("*", "EditorFileDialog", true, false)[0]
	dialog.file_selected.emit("res://library.tscn")
	if library.get_item_list().size() != 2 or not library.get_item_mesh(0) is BoxMesh or not library.get_item_mesh(1) is SphereMesh:
		return false
	if library.get_item_preview(0) or library.get_item_preview(1):
		return false

	# Update from the same scene without a renderer. Retain the original thumbnail.
	var thumbnail := GradientTexture1D.new()
	library.set_item_preview(1, thumbnail)
	for button in base.find_children("*", "MenuButton", true, false):
		if button.text == "MeshLibrary":
			var menu: PopupMenu = button.get_popup()
			menu.id_pressed.emit(menu.get_item_id(menu.item_count - 1))
			break
	for confirm in importer.find_children("*", "ConfirmationDialog", true, false):
		if confirm.visible:
			library.set_item_mesh(0, SphereMesh.new())
			confirm.get_ok_button().pressed.emit()
			return library.get_item_mesh(0) is BoxMesh and library.get_item_preview(1) == thumbnail
	return false


func _bake() -> bool:
	var scene := OccluderInstance3D.new()
	scene.name = "Occluder"
	var box := MeshInstance3D.new()
	box.mesh = BoxMesh.new()
	scene.add_child(box)
	box.owner = scene
	var packed := PackedScene.new()
	var err := packed.pack(scene)
	scene.free()
	if err != OK or ResourceSaver.save(packed, "res://bake.tscn") != OK:
		return false
	EditorInterface.open_scene_from_path("res://bake.tscn")
	for i in 10:
		await get_tree().process_frame
	var edited := EditorInterface.get_edited_scene_root() as OccluderInstance3D
	if edited == null:
		return false

	var child := OccluderInstance3D.new()
	edited.add_child(child)
	var base := EditorInterface.get_base_control()
	var button: Button
	for candidate in base.find_children("*", "Button", true, false):
		if candidate.text == "Bake Occluders":
			button = candidate
			break
	if button == null:
		return false
	var dialog := button.find_children("*", "EditorFileDialog", true, false)[0] as EditorFileDialog
	# Emulate the state of a new unsaved root. Neither target has a path or an owner.
	edited.scene_file_path = ""
	for target in [child, edited]:
		EditorInterface.edit_node(target)
		button.pressed.emit()
		var warned := false
		for warning in get_tree().root.find_children("*", "AcceptDialog", true, false):
			if warning.visible and warning.dialog_text.contains("Can't determine a save path"):
				warned = true
				warning.hide()
		if not warned or dialog.visible or target.occluder != null:
			return false

	edited.scene_file_path = "res://bake.tscn"
	child.owner = edited
	EditorInterface.edit_node(child)
	button.pressed.emit()
	if not dialog.visible or dialog.current_path != "res://bake.occ":
		return false
	dialog.hide()
	dialog.file_selected.emit("res://bake.occ")
	var baked := ResourceLoader.load("res://bake.occ", "", ResourceLoader.CACHE_MODE_IGNORE) as ArrayOccluder3D
	return baked != null and baked.get_vertices().size() == 8 and baked.get_indices().size() == 36
