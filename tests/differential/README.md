# Differential case and comparison contract

`cases.json` schema version 1 is an object with `fixture` (repository-relative project
folder), `editor_settings`, `project_settings`, and `cases`. Each case contains:

| Field | Meaning |
| --- | --- |
| `id` | Stable, unique case name; also the golden directory name. |
| `scene` | `res://` fixture scene to open. |
| `operation` | Scene action suffix for `node_<operation>`, or the full file, animation, sprite or tile tool name. See `cases.json` for examples. |
| `fixture` | Optional repository-relative project folder for this case, replacing the top-level `fixture`. The `files-*` cases use `tests/fixtures/files`, the `art-*` cases `tests/fixtures/art2d`, the `tiles-*` cases `tests/fixtures/tiles`. |
| `arguments` | Explicit tool arguments, excluding `scene`; always includes `save: true`. |
| `expected` | `ok` or the expected tool error code. |
| `expected_reason` | Required error `details.reason` assertion for refusals. |
| `undo_redo` | Whether to save and compare undo and redo after the operation. False for refusals and the same-name no-op. |
| `reference_undo_steps` | Optional stock action count, default 1; named add requires create then rename (2). RAH uses one action. Redo the same count. |
| `overlay` | Optional map of repository folder to project folder, copied into the fresh project by both runners after the fixture (`tools/rah_reference.apply_overlay`). A `.gd` script without a `.uid` gets a deterministic one. The protection cases overlay the real `bridge/addons/rah_bridge`. |
| `assert_result` | Optional checks on the tool's result, gate side only (the reference does not see them): dotted result keys mapped to an expected value, or to `{"contains": [...]}`, objects each of which must be a subset of some list element. For fields no golden file holds, such as the E26 `unrewritten_references`. |
| `editor_settings`, `project_settings` | Optional per-case overrides of the top-level settings; apply identically to both fresh copies before opening the scene. |

## Case rules

Start each case from a fresh fixture. Apply settings, open the scene and save
through the stock editor handler. Allow one layout frame when moving a Control
into a Container. Use scene-relative node paths (`.` for the root). Index -1
appends. Other indices refer to children before the move.

Compare the operation, undo and redo saves against the reference. Reverting
the transaction must restore every original byte. Skip undo for refusals and
no-ops. A null `expected_reason` checks only the error code. Record additional
RAH refusals as a driver `guard` and document them in
`engine/expected_differences.cfg`.

| Case | What to check |
|---|---|
| Scene | Compare history and, outside tier 0, sorted scene-relative selection at each save. Named adds may take two stock actions. |
| File | Use `tests/fixtures/files`. Check changed and deleted paths, open scenes and empty history. Omit `save` and set `undo_redo` to false. The reference deletes files permanently in its disposable copy. |
| Animation | Set `player` and `animation`. Pin matching RESET and Bezier editor defaults when insertion skips the track dialog. |
| Sprite | Use `tests/fixtures/art2d`. Set `reference_undo_steps` for operations that create one stock action per polygon or an extra naming action. |
| Tile | Use `tests/fixtures/tiles`. Identify the TileSet by path and optional `sub_resource`, or the layer by node. Atlas tests start at named cells and skip pixel hit-testing. Brush tests drive the viewport. |

Stock records TileSet inspector edits in global history. RAH uses scene
history for built-in sets. Compare the corresponding blocks. Reference runs
that request a pattern preview can bypass stock shutdown (E42). Check
`stock_exit_bypassed` in the result. RAH must always exit cleanly.

The gate also runs animation, sprite and tile guard tests for invalid inputs,
undo, resource isolation and shutdown. See `tools/gates/differential.py` for
the assertions and `cases.json` for exact arguments.

**Never generate goldens from RAH output.** Compare raw stock bytes, including
UIDs, IDs and line endings. Normalization helps explain mismatches. Only an
explicit expected difference can excuse one. Check sidecars when adding a
fixture asset because imports can affect other cases.

## Regenerating goldens

Build the reference editor separately from the shipped RAH build, then generate from
the stock UI handlers:

```text
python tools/rah_build.py reference
python tools/rah_reference.py
python tools/rah_reference.py plain-add-node
```

The optional case IDs regenerate just those cases. `--config <reference config>`,
`--reference <reference build>` and `--stock <work>/stock` support a separate reference
build folder; `--golden <scratch golden folder>` permits review before replacement.
The generator verifies the reference series hash and pins project/editor settings.
`golden/index.json` records that hash, case status, labels and generation problems.
Each case's `result.json` records the translated step-plan SHA-256, the driver steps, scene history (action names, position and unsaved flag) at each save, case diagnostic lines, and changed logical file lists including `.uid`, `.import` and hidden files; only root `.godot` is excluded;
`op`, `undo` and `redo` hold raw changed files and `dump.json`. Refusals have no save
labels. Named add's `undo` and `redo` labels already include both stock actions.
Review regenerated files and structural changes before accepting them.

`unique-name-collision-normalized` succeeds: sibling normalization changes `Other` to
`Player2` before the unique-name check. Its operation, undo and redo goldens are regenerated from the reference driver.

## Running the differential gate

```text
python tools/rah_gates.py differential
python -m unittest discover -s tests/tools -p test_differential_gate.py -v
```

The gate needs the built RAH launcher/editor and `<work>/stock` console editor, but
does not run or require the reference build. It verifies the committed golden index
against the current reference series and checks each case's result metadata.
Up to four cases run concurrently, each in a fresh sandbox. In the disposable fixture
copy only, the shared `rah_reference.prepare_project` applies project settings before
import and pins editor settings through the enabled plugin on both sides. Both runners
start with identical source bytes, including the plugin that generates its `.uid`.
The fixture itself registers both custom types, including `EditorGateThingy`; the gate
does not inject registrations. Broken-inheritance scenes are prepared only by `nodes`,
never by `differential`. Committed fixtures are untouched during runs.

Per case:

1. Capture the post-import workspace baseline, including `.uid` and `.import` sidecars
   and excluding only the root `.godot` cache. Open the scene and verify empty history
   and unchanged baseline bytes.
2. Run `node_<operation>` with `save: true`. Compare the set of changed project files
   with `result.json`. Load both sides with the stock dumper, check the reference dump
   against committed `dump.json`, then compare structures and raw bytes. File/extension UIDs are part of the structural dump.
   Each label includes external resources, such as the animation library, generated sidecars and hidden files. Compare the live editor history to the recorded history at every label; same-name no-op must record no action on either side.
3. For `undo_redo` cases, perform one RAH `editor_undo {save: true}` and compare with
   `undo`, then one `editor_redo {save: true}` and compare with `redo`.
4. Run `transaction_revert {to: 0}` and require the full workspace snapshot to equal
   the post-import baseline exactly. Close the scene with `discard: true`, verify the
   baseline again, and shut down the sandbox. Check all startup, operation and shutdown
   logs. Any unexplained error or warning fails the case.

Refusals require the declared error code/reason, unchanged editor history and workspace bytes, unchanged live names at the original node and parent paths, and an open scene that is not unsaved, with no undo/redo. The same-name no-op still compares its `op` save.
Serialization of handwritten fixtures and keep-global-transform float round trips are
compared to the golden, not to fixture bytes. Exact byte restoration belongs to the
transaction revert check.

Only two procedure differences are approved for the node operations (the scene operations and file operations add their own, listed in `engine/expected_differences.cfg`). `M2-OPS-D2` compares the named add's one
RAH undo with the golden after two stock undos. `M2-OPS-D4` requires root deletion to
be refused; stock permits it, but the reference driver guards it and records no save.
Their rules match procedure-metadata pointers for the exact case and scene, separate
from scene comparisons; they cannot suppress a scene-property or text difference.
The gate reports a use count for every entry and fails if any entry is stale. A use requires an observed difference matching that entry, including observed RAH history/refusal behavior. ERROR/WARNING lines (order and duplicates included) must equal the reference case log after the same path/address stripping on both sides, except for the log-only E20 entries below. E19 is absent from the global warning allowlist. Other differences fail the case and print bounded raw/structural diagnostics and whether normalization would hide the mismatch; they are never auto-approved.

E20 covers the rejected cyclic-instance candidate that stock/reference leaks and RAH
frees. Exactly two entries apply: `cyclic-instance-self-refused` and
`cyclic-instance-ancestor-refused`, both for `res://cyclic/b.tscn`. Their anchored
patterns cover only removed reference leak lines: respectively one/two CanvasItem
RIDs, ObjectDB instances, and (ancestor only) one resource still in use. Added RAH
diagnostics, different leak counts/types, other cases/scenes and all unrelated log
differences fail. An identical log uses no entry; each entry counts once per matching
case-log comparison. These entries do not allow general fixture-import shutdown leaks.

## Rollback safety suite

A comparison with stock cannot reach a failure that happens after the dock has moved files, so the
`differential` gate also runs `differential_safety` (tools/gates/differential.py). It starts one sandbox with
`--test-tools` on a copy of `tests/fixtures/files` plus two same-size files with the same old time stamp
(`stale/src/item.txt` over `stale/dst/item.txt`) and a text file over the reference scan's size limit
(`bulk/log.txt`), and uses `rah_test_inject` to make the next write call fail once: `after_handler`
(rejected after the handler), `after_dock` (the file operation reports a failure after the dock call) or
`disturb_restore` (the first restoration pass is left wrong). It asserts:

1. A dirty open scene (`main.tscn`, edited with `save: false`) that is renamed or moved and then fails
   is still open with its edit, back at its original path, listed in `stale_scenes`, and every byte of the
   workspace and the transaction list are as before. A clean tab stays open at its original path. A
   successful rename of a dirty scene is not reverted over its edits without `discard`.
2. The overwriting move of `stale/src/item.txt` over `stale/dst/item.txt`, after both were given one old
   modification time and the store had cached their stamps, is restored byte for byte after each failure
   kind, and `details.restore_passes` is 2 when the first pass was disturbed.
3. Renaming `data/stats.tres` lists the relative literal in `scripts/loader.gd` (with its `spelling`) and
   reports the oversized text file in `unrewritten_references_scan` (`incomplete`, `skipped_files`,
   `limits`).

The sandbox's logs must show no diagnostics at all. The suite is part of the `differential` result.

## Stock structural reader

Copy `tools/rah_scene_dump.gd` into the temporary project at
`res://.rah_dump/rah_scene_dump.gd`, with an empty `.rah_dump/.gdignore`. Import the
project with the stock editor and isolated user-data folders, then run with a wall-clock
timeout (never use `-d`):

```text
<stock editor> --headless --path <project copy> --import --quit-after 2 --audio-driver Dummy
<stock editor> --headless --path <project copy> --audio-driver Dummy --quit-after 2 --script res://.rah_dump/rah_scene_dump.gd -- --output res://.rah_dump/dump.json res://plain.tscn res://resources/external_animations.tres
```

The script self-quits and writes one JSON document:
`{"schema_version":1,"files":{"res://plain.tscn":{...}}}`. Without `--output`, it prints
the JSON on one line after the engine banner. Run separately for each side, in the same
stock binary; pass all saved scenes and external resources in a single invocation.
Remove `.rah_dump` before snapshotting or asserting restoration. Require exit 0 **and**
no errors/warnings in the engine log; a script/resource load error can otherwise leave
a partial engine object even when the script exits successfully.

Scene documents contain file `uid` (via `ResourceLoader.get_resource_uid`), `ext_resources` (declared UID, ID, path and resolved UID), `nodes` (stored SceneState records), `tree` (expanded edit-state
tree), `connections`, and `editable_instances`. Stored properties are name-keyed maps;
tree records carry types, names, owners, sibling indices, groups, and unique/editable
flags. Nodes never enter the running tree, so `_ready` and layout cannot change the save.
The bundled version-3 property-name flag supplies deferred Node references because
26.3 does not bind SceneState's deferred-property getter to GDScript.

Scalar values use `var_to_str`; arrays and dictionaries retain type information,
dictionaries use sorted encoded key/value pairs, external resources are `{"ext":"res://..."}`, and
sub-resources expand by content with ancestor-index cycle guards. Animation resources
also expose track types and NodePaths explicitly. Object IDs are never emitted; external IDs and UIDs remain explicit. Generated sub-resource IDs are enforced by raw bytes. JSON keys and set-like groups are sorted; tree, connection, array, and
animation-track order remains significant. External resources must be dumped separately
to compare their content. Non-scene resources use the same content encoding.

## Comparator API and CLI

Import `rah_diff` from `tools`. `load_expected_differences(known_ids=...)` parses
`engine/expected_differences.cfg` and lets the gate enforce its defect/decision registry.
A rule matches a changed unified-diff line (including its sign)
or a structural JSON pointer, scoped by case and logical `res://` filename. Both removed
and added lines need coverage. Regex alternation is supported after the third `|`.
Prefix the filename field with `log:` for a log-only rule, for example
`E20 | <exact case> | log:res://cyclic/b.tscn | <anchored regex>`.
`compare_logs(reference_lines, rah_lines, case=id, file=res_path, expected=rules)`
compares the ordered diagnostics; `-` denotes a reference-only line and `+` a RAH-only
line. Log rules cannot match file bytes, structural pointers or procedure metadata,
and ordinary file rules cannot match logs. Unmatched changes still fail even when
another line matched an expected rule; matched entries count only actual changes.

For diagnostic descriptions only, use `normalize_files(raw_files, original_files)` separately for each side: maps use
`res://` keys and string/byte values; sorted file order shares first-appearance UID
numbering. Fixture UIDs and IDs are preserved. External numeric prefixes remain
significant; only generated suffixes change. `load_steps` is **not** masked.
`normalize_tscn(text, original=None)` is the single-file equivalent (also handles `.tres`).

For each logical file call
`compare(a, b, before_dump=a_doc, after_dump=b_doc, case=id, file=res_path,
original=fixture_bytes, expected=rules)`. Pass the selected `dump["files"][res_path]`,
not the wrapper. Pass raw file bytes to acceptance comparisons. The compatibility `normalized` argument never enables normalization.
Missing/extra files are gate failures, not an empty-text substitute.
`compare_text` and `compare_structures` expose the two checks independently.

The returned `Comparison.ok` requires both checks to pass. `unified_diff` retains the
complete diagnostic; `unexpected_lines` and `unexpected_structural` contain only
uncovered differences. `differences` carries every structural change, each with
`pointer/kind/before/after`; pointer escaping follows RFC 6901. Aggregate `matched_ids`
over the full gate before reporting unused rule IDs. Paths in labels must be `res://`;
input containing filesystem paths is rejected instead of silently redacted.

```text
python tools/rah_diff.py compare <reference save> <RAH save> --case plain-add-node --file res://plain.tscn --original tests/fixtures/differential/plain.tscn
python tools/rah_diff.py compare <a.json> <b.json> --case plain-add-node
python tools/rah_diff.py compare <a.tscn> <b.tscn> --dump-a <a.json> --dump-b <b.json>
python -m unittest discover -s tests/tools -p test_rah_diff.py -v
```

CLI JSON inputs compare structurally; paired `--dump-a/--dump-b` add a structural check
to raw text comparison. For dump wrappers spanning multiple files, the gate must use the
per-file API so rule file globs refer to the correct resource. Exit codes: 0 equal or
fully covered, 1 uncovered difference, 2 invalid input/configuration. CLI filenames are
never printed. The gate uses the per-file API for every save label.
