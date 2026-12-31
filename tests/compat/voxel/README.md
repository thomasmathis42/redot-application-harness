# Unmodified Voxel Tools compatibility

This spec uses Zylann/godot_voxel v1.7x, Voxel Tools 1.7 GDExtension, with no
modifications or RAH support added to the upstream payload. See
[compat inputs](../../../docs/BUILDING.md#unmodified-voxel-tools-input) for the
release archive and checksum.

- Loads: stock editor/game and a clean RAH sandbox, with the extension loaded.
- Data: tier-0 tools create terrain and LOD terrain, assign native generator and
  mesher resources, and create a block library. Every mutation has a readback;
  saved structures and handoff are checked against stock.
- Tools: check the first-load notice, page the extension method inventory,
  reject inherited/built-in/mismatched/static targets, save and pin the reviewed
  overlay, then call its two resource queries with exact expected results.
- Game: build a nonempty Transvoxel mesh, load generated flat terrain and check
  signed-distance samples, and save/load a block library in isolated user data.

The add-on folder remains `zylann.voxel`; the fallback RAH id is `zylann_voxel`.
`overlay.cfg` is reviewed test input outside the project/add-on payload. The gate
saves it to `res://rah/addons/zylann_voxel/rah_tools.cfg` through the public tools.
The fixture driver only terminates stock editor imports; it wraps no add-on API.
The manifest calls the method, not the button. No UI/button equivalence, GPU
rendering, editor authoring interaction or live-service behavior is certified.
