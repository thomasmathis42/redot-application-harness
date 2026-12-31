extends Node

## Opens dialogs, popups and secondary Windows for the GPU gate. The sandbox runs games with
## --single-window, so with native = false everything embeds in the hidden main window and
## nothing may reach the desktop. With native = true one tiny Window is forced native, which
## cannot be embedded; the game agent must report it (warning native_window_shown).
@export var native: bool = false


func _ready() -> void:
	print("RAH_FIXTURE_EMBEDDING %s" % get_tree().root.is_embedding_subwindows())
	if native:
		var native_window := Window.new()
		native_window.name = "NativeWindow"
		native_window.visible = false # force_native can only change while the window is hidden.
		native_window.force_native = true
		native_window.borderless = true
		native_window.size = Vector2i(8, 8)
		add_child(native_window)
		native_window.show()
		return
	var dialog := AcceptDialog.new()
	dialog.name = "Dialog"
	dialog.dialog_text = "RAH fixture dialog"
	add_child(dialog)
	dialog.popup_centered()
	var window := Window.new()
	window.name = "Secondary"
	window.size = Vector2i(120, 80)
	add_child(window)
	var menu := PopupMenu.new()
	menu.name = "Menu"
	menu.add_item("Item")
	add_child(menu)
	menu.popup(Rect2i(10, 10, 100, 40))
