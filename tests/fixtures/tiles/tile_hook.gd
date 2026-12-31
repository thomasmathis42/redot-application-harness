@tool
extends TileMapLayer
# Counts the updates the TileMapLayer runs for its script (RAH guard: a save must not run them on a layer nobody erased from).

var update_calls := 0


func _update_cells(_coords: Array[Vector2i], _forced_cleanup: bool) -> void:
	update_calls += 1
