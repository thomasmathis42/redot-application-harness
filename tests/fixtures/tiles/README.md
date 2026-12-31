# TileSet and TileMapLayer differential fixture

A small project for the TileSet and TileMapLayer cases of [`tests/differential`](../../differential/README.md)
(`tiles-*`, M6c step 5c). It is separate from `tests/fixtures/differential` for the same reason `tests/fixtures/art2d`
is: the atlases are imported PNGs, and an import adds a `.import` sidecar to every golden's changed-file list. The
sidecars are committed, so a golden lists only what an operation changed (the scenes carry no `uid`; a first save writes
one, the same on both sides). `addons/rah_ct` is only the hook through which the harness pins editor settings.

Every image is a small RGBA8 PNG with fixed bytes, imported lossless without mipmaps:

| File | What it is |
| --- | --- |
| `tiles.png` | 64 x 32, a 4 x 2 grid of 16 x 16 cells. Row 0 is opaque. Row 1: an opaque cell, a cell at alpha 13/255 (below the editor's 0.1 opacity threshold, so Auto-create does not make a tile there), a cell at alpha 128 and a clear cell. |
| `terrain.png` | 64 x 32, eight opaque 16 x 16 cells. |
| `extra.png` | 48 x 32, a 3 x 2 grid: the first row opaque, the second clear. |
| `margin.png` | 36 x 20, two 16 x 16 cells with a 2 pixel margin and 2 pixel separation: the first opaque, the second clear. |
| `blank.png` | 32 x 16, fully transparent (nothing to create tiles from). |

`ground.tres` is the TileSet most cases edit (16 x 16 tiles, square):

- Source 0 (`tiles.png`): tiles (0, 0), (1, 0), (2, 0) and (3, 1); tile (1, 0) has an alternative 1.
- Source 1 (`terrain.png`): all eight tiles, in terrain set 0 (match sides) with two terrains. Terrain 0, `Grass`, has
  exactly one tile per terrain pattern: (0, 0) alone, (1, 0) and (3, 0) the left and right caps of a horizontal run,
  (2, 0) its middle, (0, 1) the fill and (1, 1) a vertical piece. Terrain 1, `Dirt`, has two tiles for its one pattern,
  (2, 1) and (3, 1), so a seed decides which one the brush places.
- Source 2 (`extra.png`): tiles (0, 0), (1, 0) and (2, 1). Source 3 (`margin.png`, margins 2, separation 2): tiles (0, 0)
  and (1, 0). Their inspector fields can change without a tile leaving the texture (a tile outside the texture cannot be
  loaded again, so no saved file has one).
- Two patterns: a 2 x 1 pair of tiles of source 0, and a 2 x 2 block of four. A TileSet with a pattern makes the editor start
  its pattern thumbnail thread (known issues E41 and E42).

`half.tres` is a half-offset-square TileSet with a 2 x 1 pattern (a pattern on a non-square grid cannot be rotated).

Scenes (written by the stock editor from a script, then committed):

- `tiles.tscn` is the main scene. Its TileMapLayer nodes are `Ground` (`ground.tres`, six cells), `Empty` (no cells),
  `Built` (a TileSet built into the scene, `TileSet_7osof`, with source 0 holding tiles (0, 0), (1, 0) and (3, 1) and an
  alternative of (0, 0), one cell), `Terrain` (two Grass tiles at (0, 0) and (1, 0)), `Sparse` (cells at (0, 0) and
  (-30000, 20000): a bucket fill from an empty cell would flood the whole used rectangle), `Hidden` (not visible),
  `Disabled`, `NoSet` (no TileSet) and `Half` (`half.tres`). `Legacy` is the deprecated TileMap node. `Holder` instances
  `tile_unit.tscn` (its children are not listed by the Scene dock) and `HolderEditable` instances it with editable
  children. `Marker` is a Node2D.
- `tile_unit.tscn` has a TileMapLayer `Inner` with a TileSet built into it (`TileSet_47ttq`): a TileSet that belongs to
  another scene when it is read from `tiles.tscn`.
- `tiles_second.tscn` has two layers on `ground.tres`, `Layer` and `Second`, for the guard suite's two-scene undo checks.
- `tiles_layers.tscn` (guard suite only; no case opens it) has three layers on `ground.tres`, each with one cell at (0, 0): `Overlay/Under`
  under a hidden `CanvasLayer`, `HiddenParent/Inner` under a hidden `Node2D`, and `Shown`. The guard suite reads them in
  an inactive and the active tab (visibility is rebuilt from the engine's rules for a scene outside the tree) and
  paints them (refused as `layer_hidden`).
- `tile_hooks.tscn` and `tile_hook.gd` (guard suite only) have two layers on `ground.tres`: `Hooked`, with a `@tool`
  script that counts its `_update_cells` calls in `update_calls`, and `Plain`. The suite checks that saving a scene
  after a stroke, an erase, an undo or a redo of `Plain` runs the update of no other layer.
