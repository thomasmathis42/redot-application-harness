# Sprite art and sprite sheet differential fixture

A small project for the Sprite2D and SpriteFrames cases of [`tests/differential`](../../differential/README.md)
(`art-*`, M6c step 5b). It is separate from `tests/fixtures/differential` for the same reason `tests/fixtures/files`
is: the art is imported PNGs, and an import adds a `.import` sidecar to every golden's changed-file list. The
sidecars are committed, so a golden lists only what an operation changed (the scenes carry no `uid`, as the other
fixtures' scenes; a first save writes one, the same on both sides). `addons/rah_ct` is only the hook through which
the harness pins editor settings.

Every image is a small RGBA8 PNG with fixed bytes, imported lossless without mipmaps:

| File | What it is |
| --- | --- |
| `sheet.png` | 64 x 32, eight 16 x 16 cells (a 4 x 2 grid), each with a 12 x 12 colored square and a 2 pixel transparent margin, so Auto Slice finds the grid. |
| `sheet_offset.png` | 68 x 36, eight solid 14 x 16 cells with a 4 x 2 pixel offset and 2 pixel separation. |
| `blob.png` | 32 x 32, one filled circle: a single island to trace. |
| `islands.png` | 32 x 32, a circle and a rectangle: two islands, so two polygons (the stock editor records two undo steps for them, E35). |
| `clear.png` | 32 x 32, fully transparent: nothing to trace. |
| `soft.png` | 32 x 32, a 5 percent alpha bar (below the editor's 0.1 threshold, not traced) beside a 50 percent bar (traced). |
| `solid.png` | 16 x 16, fully opaque. |

Scenes (hand written):

- `art.tscn` is the main scene. Its Sprite2D nodes are `Centered`, `Offset` (an offset), `Flipped` (`flip_h`),
  `Frames` (`hframes` 4, `vframes` 2, frame 5), `Region` (a region rectangle), `Atlas` (an `AtlasTexture`),
  `Placeholder` (a `PlaceholderTexture2D`: no image), `Empty` (no texture), `Islands`, `ClearArt` and `Soft`;
  `Marker` is a Node2D. `Holder` and `HolderEditable` instance `holder.tscn` (a Node2D with a Sprite2D `Inner`);
  `HolderEditable` has editable children (its sprite is a foreign node), `Holder`'s are not listed by the Scene
  dock. `Unit` instances `sprite_unit.tscn` (a Sprite2D scene root: the instance root that Convert may replace).
- The SpriteFrames nodes of `art.tscn`: `Walker` (an AnimatedSprite2D with built-in frames `walk` and `idle`),
  `External` (frames in `frames.tres`), `Bare` (no frames) and `InstancedFrames` (an instance of
  `animated_unit.tscn`, whose frames belong to that scene).
- `art_root.tscn` has a Sprite2D as the scene root. `art_inherited.tscn` inherits `art_base.tscn`, whose Sprite2D
  `Hero` is therefore an inherited node. `art3d.tscn` has an AnimatedSprite3D `Walker3D`.
- `art_pair.tscn` has two AnimatedSprite2D nodes, `A` (animation `idle`) and `B` (animation `walk`), that share one
  built-in SpriteFrames (`idle` and `walk`). It is only for the art guard suite (a node's undo and redo must not
  touch the other node), not for a differential case.
