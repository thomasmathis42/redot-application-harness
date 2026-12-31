@tool
extends EditorPlugin

const STAMP_PREFIX: String = "v1:"
const MARKER_TEXT: String = "marker-v1"
const PING_TEXT: String = "ping-v1"
const DOCK_TITLE: String = "Adapter Fixture"
const TOOL_MENU_ITEM: String = "Adapter Fixture Ping"
const RENAME_ACTION: String = "Adapter Fixture Rename"

var _dock: VBoxContainer
var _note_input: LineEdit
var _confirm_dialog: ConfirmationDialog
var _surprise_dialog: AcceptDialog
var _pending_title: String = ""

func _enter_tree() -> void:
	_dock = VBoxContainer.new()
	_note_input = LineEdit.new()
	_note_input.name = "NoteInput"
	_note_input.text = "hello"
	_dock.add_child(_note_input)
	_add_button("StampButton", "Stamp Note", _on_stamp_pressed)
	_add_button("RenameButton", "Rename Status", _on_rename_pressed)
	_add_button("ExternalButton", "Write External", _on_external_pressed)
	_add_button("UnknownDialogButton", "Trigger Surprise", _on_unknown_dialog_pressed)
	_add_button("WriteOnlyViaButton", "Emit Marker", _on_marker_pressed)
	_confirm_dialog = ConfirmationDialog.new()
	_confirm_dialog.name = "ConfirmRenameDialog"
	_confirm_dialog.title = "Confirm Rename"
	_confirm_dialog.dialog_text = "Apply status title?"
	_confirm_dialog.confirmed.connect(_on_rename_confirmed)
	_dock.add_child(_confirm_dialog)
	_surprise_dialog = AcceptDialog.new()
	_surprise_dialog.name = "SurpriseDialog"
	_surprise_dialog.title = "Unexpected Prompt"
	_surprise_dialog.dialog_text = "Unhandled confirmation"
	_dock.add_child(_surprise_dialog)
	# The editor records a dock's title from the control's name when it is added, and the
	# tab follows a later rename, so the title is set on the tab again after the rename.
	_dock.name = DOCK_TITLE
	add_control_to_dock(DOCK_SLOT_LEFT_UL, _dock)
	_dock.name = "AdapterFixtureDock"
	var tabs: TabContainer = _dock.get_parent() as TabContainer
	if tabs != null:
		tabs.set_tab_title(tabs.get_tab_idx_from_control(_dock), DOCK_TITLE)
	add_tool_menu_item(TOOL_MENU_ITEM, Callable(self, "_on_tool_menu_ping"))

func _exit_tree() -> void:
	remove_tool_menu_item(TOOL_MENU_ITEM)
	if _dock != null:
		remove_control_from_docks(_dock)
		_dock.free()
	_dock = null
	_note_input = null
	_confirm_dialog = null
	_surprise_dialog = null

## Writes res://stamped.txt with the version prefix and the note. Records no undo action.
func stamp_note(note: String) -> bool:
	return _write_text("res://stamped.txt", STAMP_PREFIX + note)

## Sets the open scene's StatusLabel text without recording an undo action.
func rename_status(title: String) -> bool:
	var label: Label = _status_label()
	if label == null:
		return false
	label.text = title
	EditorInterface.mark_scene_as_unsaved()
	return true

func _add_button(button_name: String, text: String, handler: Callable) -> void:
	var button: Button = Button.new()
	button.name = button_name
	button.text = text
	button.pressed.connect(handler)
	_dock.add_child(button)

func _status_label() -> Label:
	var root: Node = EditorInterface.get_edited_scene_root()
	if root == null:
		return null
	return root.get_node_or_null(^"StatusLabel") as Label

func _write_text(path: String, text: String) -> bool:
	var file: FileAccess = FileAccess.open(path, FileAccess.WRITE)
	if file == null:
		return false
	file.store_string(text)
	file.close()
	return true

func _on_stamp_pressed() -> void:
	stamp_note(_note_input.text)

func _on_rename_pressed() -> void:
	_pending_title = _note_input.text
	_confirm_dialog.popup_centered()

func _on_rename_confirmed() -> void:
	var label: Label = _status_label()
	if label == null:
		return
	var undo_redo: EditorUndoRedoManager = get_undo_redo()
	undo_redo.create_action(RENAME_ACTION)
	undo_redo.add_do_property(label, &"text", _pending_title)
	undo_redo.add_undo_property(label, &"text", label.text)
	undo_redo.commit_action()

func _on_external_pressed() -> void:
	_write_text("user://adapter_fixture_side.txt", "side-v1")
	var output: Array = []
	if OS.get_name() == "Windows":
		OS.execute("cmd.exe", PackedStringArray(["/c", "exit", "0"]), output)
	else:
		OS.execute("/bin/sh", PackedStringArray(["-c", "exit 0"]), output)

func _on_unknown_dialog_pressed() -> void:
	_surprise_dialog.popup_centered()

func _on_marker_pressed() -> void:
	_write_text("res://marker.txt", MARKER_TEXT)

func _on_tool_menu_ping() -> void:
	_write_text("res://menu_ping.txt", PING_TEXT)
