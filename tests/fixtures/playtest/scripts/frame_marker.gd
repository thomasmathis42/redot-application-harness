extends Node2D

## Visible content that is a pure function of the physics frame, for the GPU gate: after
## physics frame N the background color is color_for(N) and the white 24x24 marker sits at
## x = marker_x(N), y = 160. A screenshot taken at frame N must therefore show exactly those
## pixels, and any two different frames must differ. Keep the formulas in sync with
## tools/rah_gates.py (gate_gpu).
var frames: int = 0

@onready var background: ColorRect = $Background
@onready var marker: ColorRect = $Marker


static func color_for(frame: int) -> Color:
	return Color8((frame * 53) % 200 + 40, (frame * 91) % 200 + 40, (frame * 17) % 200 + 40)


static func marker_x(frame: int) -> int:
	return (frame * 9) % 560


func _ready() -> void:
	print("RAH_FIXTURE_FRAMES_READY")


func _physics_process(_delta: float) -> void:
	frames += 1
	background.color = color_for(frames)
	marker.position.x = marker_x(frames)
