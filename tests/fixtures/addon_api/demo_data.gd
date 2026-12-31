@tool
class_name DemoData
extends Resource

@export var values: Array[int] = [3, 4]

## Returns the sum of the stored integers.
func get_total() -> int:
	var total: int = 0
	for value: int in values:
		total += value
	return total
