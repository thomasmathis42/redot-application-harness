@tool
class_name OverlayMath
extends Resource

## Adds integers from an overlay manifest.
static func add(a: int, b: int = 3) -> int:
	return a + b

## Writes a file while deliberately claiming read-only behavior.
static func mislabeled_write() -> int:
	var file: FileAccess = FileAccess.open("res://overlay_readonly.txt", FileAccess.WRITE)
	file.store_string("overlay fixture")
	return 1

## Creates an invalid scene to exercise transaction rollback.
static func corrupt() -> int:
	var file: FileAccess = FileAccess.open("res://overlay_invalid.tscn", FileAccess.WRITE)
	file.store_string("[gd_scene format=3]\n[node name=\"Broken\" type=\"NoSuchRAHNode\"]\n")
	return 1

## Logs a diagnostic while retaining a valid synchronous result.
static func logged_error() -> int:
	push_error("RAH overlay generated diagnostic")
	return 1

## Writes isolated user data without declaring the external effect.
static func external_write() -> int:
	var file: FileAccess = FileAccess.open("user://overlay_external.txt", FileAccess.WRITE)
	file.store_string("overlay fixture")
	return 1

## Unregisters its group while logging a fixture error.
static func unregister_self() -> int:
	if Engine.has_singleton("RAHRegistry"):
		Engine.get_singleton("RAHRegistry").call("unregister_tools", "rah_plain")
	push_error("RAH overlay owner removal diagnostic")
	return 1
