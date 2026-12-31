# Verified adapter fixture

A small project for the `adapters` gate (M6d). It holds one add-on, `addons/adapter_fixture` (version `1.0`), whose
dock, dialogs and tool menu item give the gate something to record, verify and route. The gate works on a disposable
copy; nothing here is written during a run. `main.tscn` is a `Node2D` named `Main` with one `Label` child,
`StatusLabel`, whose text is `initial`.

## Add-on surface

The dock is a `VBoxContainer` named `AdapterFixtureDock`, in the upper left slot, with the tab title
`Adapter Fixture`.

| Control | Type | Text | What pressing it does |
| --- | --- | --- | --- |
| `NoteInput` | `LineEdit` | `hello` | The input of `StampButton` and `RenameButton`. |
| `StampButton` | `Button` | `Stamp Note` | Calls `stamp_note(NoteInput.text)`: writes `res://stamped.txt` with `v1:` and the note. No undo action. |
| `RenameButton` | `Button` | `Rename Status` | Opens `ConfirmRenameDialog`. On OK, sets `StatusLabel.text` of the open scene to the note through the undo action `Adapter Fixture Rename`. |
| `ExternalButton` | `Button` | `Write External` | Writes `user://adapter_fixture_side.txt` (`side-v1`) and runs one child process that exits at once (`cmd.exe /c exit 0` on Windows, `/bin/sh -c "exit 0"` elsewhere). |
| `UnknownDialogButton` | `Button` | `Trigger Surprise` | Opens `SurpriseDialog`, which no recording answers. |
| `WriteOnlyViaButton` | `Button` | `Emit Marker` | Writes `res://marker.txt` with `marker-v1`. No method is bound to it. |

Both dialogs are children of the dock:

| Dialog | Type | Title | Text |
| --- | --- | --- | --- |
| `ConfirmRenameDialog` | `ConfirmationDialog` | `Confirm Rename` | `Apply status title?` |
| `SurpriseDialog` | `AcceptDialog` | `Unexpected Prompt` | `Unhandled confirmation` |

The tool menu item `Adapter Fixture Ping` writes `res://menu_ping.txt` with `ping-v1`.

`rah_tools.cfg` exposes two methods of the editor plugin (`plugin:adapter_fixture`):

| Tool | Method | Against its button |
| --- | --- | --- |
| `adapter_fixture_stamp_note` | `stamp_note(note: String) -> bool` | The same as `StampButton`, so the route is `method`. |
| `adapter_fixture_rename_status` | `rename_status(title: String) -> bool` | Sets `StatusLabel.text` and marks the scene unsaved, but records no undo action; `RenameButton` records one. The editor history differs, so the route is `button`. |

Both return `false` when they could not act (the file could not be written; no open scene with a `StatusLabel`).

## Version 2 mutation

The add-on folder holds version 1 only. For the version bump the gate edits its disposable copy with three exact
text replacements, each of which matches once:

| File | From | To |
| --- | --- | --- |
| `addons/adapter_fixture/plugin.cfg` | `version="1.0"` | `version="2.0"` |
| `addons/adapter_fixture/plugin.gd` | `const STAMP_PREFIX: String = "v1:"` | `const STAMP_PREFIX: String = "v2:"` |
| `addons/adapter_fixture/plugin.gd` | `const MARKER_TEXT: String = "marker-v1"` | `const MARKER_TEXT: String = "marker-v2"` |

Version 2 keeps every control, dialog, method and signature. What changes is what `StampButton`, `stamp_note` and
`WriteOnlyViaButton` write, so a version 1 recording of any of them no longer matches. `RenameButton`,
`ExternalButton`, `UnknownDialogButton` and the tool menu item behave as in version 1.
