# The RAH bridge add-on (experimental)

**Keep version control or a backup of your project.** Editor handoff is experimental.
Recovery covers process interruption with intact storage. Power loss or an OS crash
is outside that guarantee: GDScript has no durable-flush API. Another writer can still
save in the instant between the bridge's last check and replacement; that window cannot
be eliminated by this add-on. Custom import plugins that write extra files while an asset
is reimported aren't detected, and those files aren't in the restore point.

The bridge is a small editor add-on you install in your own Redot editor. It is the only
part of the Redot Application Harness (RAH) that writes into your project. An agent works in a
sandbox copy of your project; when it is done, the sandbox stages the changed files with
the bridge and asks it to apply them through your running editor, so the editor sees every
change and can refresh what it has open.

Without the bridge, a handoff is refused with `bridge_unavailable`. Nothing else in RAH
touches your project.

## What it checks, and its limits

In one paragraph: a handoff refuses files that changed on disk since the sandbox session
started, scenes that are open in a stock editor, open scenes and cached resources with
unsaved edits in the RAH build, script tabs with unsaved edits, script tabs whose file it
would remove, resources open in the inspector, shaders open in the shader editor and files
open in text tabs; it refuses to delete or move a file named by another file found by
the bounded dependency search described below; it keeps a verified copy of every file the handoff itself overwrites, deletes or moves
(not files a custom importer writes during the reimport that follows); and it
replaces each file through a flushed temp and a recoverable aside rename (see "How files
are written").
Every action is logged in the restore point before it starts and after it finishes, and a
failed or interrupted handoff attempts rollback by comparing every planned file with what is on
disk now. It does **not** detect unsaved edits in external editors or in a second Redot
editor open on the same project. Saved disk changes are checked up to the final check
before replacement. Changes between its write phase and its reloads are reported
afterwards (`stale_tab`,
`overwritten_during_apply`). A process interruption can leave a restore point marked `incomplete`; with intact
storage, the next enable lists its recorded actions for recovery. Disk failures can also
prevent a restore point or its final outcome from being stored; check the returned error
and rollback fields. A forced revert discards changes made
since the apply; they survive only in the pre-revert restore point it creates first.

Code from the change set can run in your editor. A handed-off `@tool` script or add-on
script is written to disk and is not hot-reloaded by the bridge, and a clean open scene
that uses such a script is not reloaded either (`restart_recommended` names them); the
editor runs the new code when you restart it, when you reopen such a scene, or when its
own reload logic decides to (for example the script editor's reload on focus). Handed-off
assets are reimported by the editor's importers with the `.import` that is in effect
afterwards. The importer check detects CSV translation, import scripts and the recognised
save-to-file parameters; other custom importers' extra outputs are not detected. See
"Trust" below.

## Install and enable

1. Copy `bridge/addons/rah_bridge/` from the package or repository into your project as
   `res://addons/rah_bridge/`.
2. In the editor open Project > Project Settings > Plugins and enable "RAH Bridge".

Enabling the plugin is the opt-in. Disable it to stop the bridge; delete the folder to
remove it. It works in stock Redot 26.3 and in the RAH build of the editor.

When the plugin is enabled the editor prints one line in its output:
`RAH bridge: listening on 127.0.0.1:<port> for project <id>`, and more lines if restore
points from an earlier session are incomplete or only partially reverted, if a handoff was
interrupted by an editor exit, or if leftover files from an interrupted handoff were
resolved.

**One bridge per project.** If another editor already runs the bridge for the same
project, the plugin stays off in this editor and prints one warning: "another editor
already runs the RAH bridge for this project; handoff can't see unsaved edits in this
editor". Before discovery, recovery or listening, the bridge atomically creates a
project-specific lock folder in the editor data folder and records its PID and random
instance id. It holds that lock until disable or exit. A dead owner's lock is removed
and creation retried once; an unreadable or ownerless lock stays locked, as does a reused
PID. Resolve such a stale lock only after closing the project's editors. Stock Windows
26.3 requires the OS process listing to check unrelated editor PIDs. Unsaved edits in a
second editor remain invisible. Each enable has a new identity, so disabling and enabling
the plugin in the same process also settles the previous instance's unfinished records.

## What it does

On enable, the bridge:

- listens on 127.0.0.1 on a random port, with a random 32-byte token for this session;
- writes a bridge file so the RAH launcher can find it (see "Where it writes");
- deletes staging folders older than 24 hours;
- settles restore points a previous editor process left mid-handoff, resolves leftover
  temporary and aside files that a restore manifest records (restores or removes them),
  and warns about leftover files it cannot explain (those are never deleted);
- answers handoff requests from the sandbox.

A handoff happens in three steps. The sandbox **stages** the contents of every added or
changed file into the bridge's staging folder (outside the project), in chunks of at most
16 MiB, each file named by its sha256. It then sends the **change set**: one entry per
file with its operation (`add`, `change`, `delete`, `move`), the file's hash when the
session started (`origin_sha256`) and the hash of the staged contents (`new_sha256`);
`.uid` and `.import` sidecars are entries of their own; `project.godot` travels as a list
of changed settings, not as a file. The bridge **checks every entry first**; if any entry
is refused, it writes nothing and reports all refusals. Only when every entry passes does
it write, after making a restore point.

For each entry it checks that:

- the project file still has the content it had when the sandbox session started
  (otherwise `conflict`); an added file that already exists with the same bytes is a
  no-op, with different bytes a `conflict`;
- the staged contents exist and match `new_sha256` (otherwise `invalid`);
- a deleted or moved file's `.uid`/`.import` sidecars, if the project has them, are entries
  of the change set too (otherwise `sidecar_missing`). Listed sidecars must be deleted
  with a deleted asset, or moved from the old sidecar paths to the matching new paths
  with a moved asset. Other actions refuse the whole set with `invalid`, detail
  `sidecar_action`, naming `path`, `asset` and `expected_path`; the bridge does not
  infer sidecar operations;
- nothing outside the change set still uses a file the handoff deletes or moves
  (otherwise `dependent`, naming the users). The check is deliberately broad: the
  dependency lists of every resource in the project; every text file in the project
  (`.gd`, `.gdshader`, `.gdshaderinc`, `.cfg`, `.json`, `.tscn`, `.tres`, `.godot`,
  `.import`, `.txt`, `.csv`, `.md`) that contains the exact `res://` path or the file's
  `uid://` text; relative `preload`/`load`/`extends` paths resolved against each script's
  folder; the effective post-apply main scene and autoloads in `project.godot`, including
  when settings are in the change set; and the scenes open in the editor, saved or not (the
  scenes their nodes instance and the resources their properties hold). A mention in a
  comment counts; false positives are accepted. Text matching ignores case on a
  case-insensitive filesystem, and unsaved scenes have distinct reference records;
- the file is not an open scene with unsaved edits (`unsaved`, RAH build), and in stock
  Redot not an open scene at all (`open_scene`), because stock Redot has no script API
  that says whether an open scene is saved; a scene that is open and that the handoff
  removes is `open_scene` in both builds;
- the file is not a cached resource with unsaved undo actions (`unsaved`, RAH build only;
  stock cannot tell), not open in the inspector, the shader editor or a script-editor text
  tab (`open_resource`), not a script tab with unsaved edits (`unsaved`), and not a clean
  script tab whose file the handoff deletes or moves (`open_script`);
- the editor's open tabs could be mapped to files with certainty; when they cannot (for
  example the scripts panel is filtered) every file entry is `unknown_editor_state` and
  nothing is guessed. Help pages open in the script editor are fine;
- no segment of the path is a symbolic link, junction or other reparse point and the path
  resolves inside the project (`link`); no segment ends with a dot or a space or looks like
  an 8.3 short name (`~` followed by a digit) (`invalid`);
- on a case-insensitive file system, no other entry and no existing file or folder differs
  from the path only by case (`case_conflict`); a rename that only changes case is
  `unsupported` (rename it in the editor);
- the `.import` that will be in effect for every reimported asset, whether handed off or
  the one already in your project, is checked for CSV translation, import scripts and
  recognised save-to-file parameters (including nested `save_to_file/enabled` settings).
  These are `unsupported` (import those in the editor). Other custom importers' extra
  outputs are not detected.

Settings entries (`res://project.godot`) are applied per key through `ProjectSettings` and
saved. A key the person changed since the session started is a `conflict`. Because
`ProjectSettings.save()` rewrites the whole file, the bridge first parses the
`project.godot` on disk and compares **every** key with the editor's live settings (keys
present on one side only included); any difference means someone changed the file outside
this editor, and the whole set is refused with `external_change` naming the keys, so the
whole-file save does not knowingly discard an outside edit. External writers can still
race the final comparison and replacement. Reload the project, then apply again. Values are Variant
text; removing a key resets a built-in setting to its default and clears a custom one.

`input/<action>` values are the only values that may hold objects, and the bridge never
uses them as deserialised. The text must be a Dictionary with `deadzone` (number) and
`events` (Array), must not reference resources (`Resource(`, `SubResource(`,
`ExtResource(` outside quoted strings), and may name only `InputEventKey`, `InputEventMouseButton`,
`InputEventJoypadButton`, `InputEventJoypadMotion` and `InputEventScreenTouch`, with only
their documented input properties (`device`, `window_id`, the modifier flags, key codes,
button and axis fields, positions, `pressed`, `echo`, `canceled`, `double_click`,
`double_tap`, `factor`, `pressure`, `index`). Each event is rebuilt from scratch from
those properties; anything else in the text, including `script`, `resource_*` or an
object-valued property, is `invalid`. Every other key's value must be object-free.

After writing, the bridge tells the editor's file system about every written, moved and
removed file, reimports assets with an active importer whose source or `.import`
changed, runs a change scan, and reloads what it can: in the RAH build, clean open scenes
that were written (and clean open scenes that use a written scene or resource) are
reloaded in place; clean open script tabs show the new text in both builds. Right before
each reload it rechecks that the scene or tab is still clean; one that was edited meanwhile
is left alone and reported as `stale_tab`. A clean open scene that uses a `@tool` or
add-on script this handoff wrote is not reloaded (`restart_recommended`). This suppresses
the bridge's explicit scene reload; engine-owned import and reload logic may still run
trusted tool code. After the scan it re-hashes every written file; any
that no longer holds the handoff's bytes is reported as `overwritten_during_apply` (the
file keeps whatever was written over it). This includes a handed-off `.import` that the
editor rewrote during its reimport: when the sandbox's `.import` matches what the importer
writes (the normal case), there is no difference; when it does not (for example it lacks
a `uid` line), the rewrite is reported. A plain revert reports `conflict` when the file
holds neither the original nor the expected applied bytes.
Reloading a scene clears that scene's undo history; the restore point is the undo for a
handoff. In stock, an open scene that uses a changed scene or resource is not reloaded;
the result lists it (`dependent_open_scene`) so you can reopen it.

The apply result is `applied`, `applied_with_warnings` (applied, with any warning),
`refused`, `failed` (a write failed; see "Restore points") or `version_mismatch`.
A check-time refusal writes no project changes. A mid-apply `changed_during_apply`
refusal attempts rollback of performed actions; inspect `rollback.complete` and
`rollback.failed`.

## How files are written

Each replacement writes a temporary file beside the target, flushes and closes it,
then reopens it and checks its hash. Immediately before replacement, the bridge rechecks
the target against its validated hash. A difference refuses the set with
`changed_during_apply`, preserves those concurrent bytes and rolls back earlier actions.
`rollback.complete` can be false because the concurrently edited path deliberately stays
in the person's new state rather than the old snapshot.

The bridge renames the target aside, installs the verified temporary file, checks the
installed hash, and then removes an aside only if it still holds the expected bytes.
Aside names include the handoff identity, action index and a random suffix. Unexpected
aside bytes are preserved under `displaced/` in the restore point and reported as
`displaced`. A target that reappears during failed-placement recovery is left alone;
both copies are retained and `changed_during_apply` is reported.

Renames retry with backoff for up to two seconds. There is a brief gap between moving
the target aside and placing its replacement. Failed placement attempts restore the
aside before retrying when possible. If restoration itself fails, the target can remain
missing; the bridge retains recovery copies and reports failure. It does not promise
continuous target visibility. Redot's native safe-save closes and installs in a single
operation, so it cannot provide a closed temporary file for the required pre-install
verification; this add-on uses the aside scheme on every platform, including for JSON.

A move writes the destination first and then removes the source; if source removal
fails, it attempts to remove the destination and reports failure. Revert restores the
source before removing the destination. Installed bytes must match before an action
is journaled as `done`. Detected partial bytes are journaled against the path actually
written, including a move's source during revert.

Before each action the restore manifest gets an `in_progress` record (the action, its
paths and the temporary and aside names it may create), and `done` after it. Every
manifest write is checked; a manifest that cannot be written fails the call. If the editor
exits mid-handoff, the next enable resolves the recorded temporary and aside files
(restores an aside whose target is missing, removes copies that hold the expected bytes)
and warns about unrecorded `.rah-tmp-*` or `*.rah-old-*` files without touching them.

When a file cannot be replaced (for example a read-only target), the bridge returns
`failed` and rolls back by the hashes of every planned path, including the failing action.

## What it refuses

Refusal reasons: `conflict`, `unsaved`, `open_scene`, `open_resource`, `open_script`,
`unknown_editor_state`, `unsupported`, `sidecar_missing`, `link`, `case_conflict`,
`dependent`, `external_change`, `changed_during_apply`, `invalid`; `version_mismatch` for the whole set. Revert
adds `not_found`, `already_reverted`, `finishing`, `restore_copy_missing` and
`write_failed`.

Always refused:

- `export_presets.cfg`: `unsupported` in this milestone; export presets are handed off
  later.
- Anything under `.godot/`, `.git/`, `.svn/` or `.hg/` (`unsupported`), paths with `..`,
  absolute paths, paths outside `res://`, and names with trailing dots or spaces or 8.3
  short names (`invalid`).
- Moving `project.godot` or `export_presets.cfg` (`unsupported`); `project.godot` is
  handed off per setting only.
- Changes to `res://addons/rah_bridge/` itself while it is running (`unsupported`).
- A handoff from a different Redot version: both sides must report the same integral
  major, minor and patch, the same status and the same commit hash
  (`version_mismatch`). If one side has no hash (or reports `unknown`), the version numbers
  must match and the result carries a warning.
- Any request that is not from 127.0.0.1 with the right token (see "Security").

The bridge itself never opens a dialog. Where a stock editor call would ask a question,
the bridge refuses the entry instead and says what to do. The editor's own checks can
still ask: if the person turned off `auto_reload_scripts_on_external_change`, the script
editor shows its "files are newer on disk" dialog for reloaded tabs on the next focus, as
it does for any external change; and a save the operating system refuses shows the
editor's own error dialog.

Folders left empty by deletes and moves stay in the project; delete them in the FileSystem
dock if you do not want them.

## Where it writes

Everything the bridge writes outside your project lives under the editor data folder
(`EditorInterface.get_editor_paths().get_data_dir()`; on Windows that is the `Redot`
folder under `%APPDATA%`):

- `<editor data dir>/rah/bridge-<project id>.json`: the connection details (`port`,
  `token`, `project_id`, `redot_version`, `bridge_version`, `rah_build`, `pid`, `instance_id`). It is
  deleted when the plugin is disabled or the editor exits. The project id is the first
  16 hex characters of the sha256 of the project folder path, with forward slashes, no
  trailing slash, lower-cased on Windows.
- `<editor data dir>/rah/bridge-<project id>.lock/`: exclusive ownership, with
  `owner.json` holding the PID and instance id; removed on disable or exit.
- `<editor data dir>/rah/staging/<project id>/<handoff id>/`: staged file contents, one
  file per sha256, until the handoff is applied or aborted; folders older than 24 hours
  are deleted when the bridge starts. Staging holds at most 2 GiB per handoff and 4 GiB in
  total (413 past the cap).
- `<editor data dir>/rah/restore/<project id>/<restore id>/`: one restore point per
  handoff that reached the write phase: `manifest.json` (what was created, overwritten,
  deleted, moved, which settings changed and their previous values, the action log with
  its `in_progress`/`done` records, which actions were reverted) and `files/` with a copy
  of every file the handoff overwrote, deleted or moved, plus the previous bytes of
  `project.godot` when settings changed. The manifest is replaced with the aside scheme
  (`manifest.json.tmp`, uniquely named `manifest.json.rah-old-*` copies) and read from those when
  `manifest.json` is missing.
- `<editor data dir>/rah/restore/<project id>/outcomes/<handoff id>.json`: the outcome of
  an apply that wrote nothing (refused, or failed before the restore point existed), so the
  sandbox can ask about any handoff id it ever sent.

During apply, inside the project the bridge writes the files the change set names, `project.godot`
when settings are handed off (the whole file is rendered with the engine's
`ProjectSettings.save_custom()` serializer outside the project, then replaced through the
same checked aside scheme), and each replacement's temporary and aside files. Revert
and recovery also restore or remove sidecars as described below. The editor can create,
rewrite or remove `.uid` and `.import` sidecars. Cached import outputs go under `.godot/`.
The check refuses CSV translation, import scripts and recognised save-to-file parameters
(see above); other custom importers' extra outputs are not detected.

Restore points and outcome records are kept until you delete them.

## Security

- The bridge listens on 127.0.0.1 only. It cannot be reached from another machine.
- Proof before token: `POST /v1/hello` needs no token. The sandbox sends a random nonce
  and the bridge answers with `proof`, the HMAC-SHA256 of the nonce keyed with the token.
  The sandbox checks the proof before it sends the token on any other request, so a
  stranger listening on a reused port never receives the token. The launcher also checks
  that the `pid` in the bridge file is alive before using it. `/v1/hello` accepts at most
  4 KiB of body (413 above).
- Every other request needs `Authorization: Bearer <token>`; the token is new for every
  editor session and is stored in the bridge file in your editor data folder. Access
  follows that folder's OS permissions; keep it private to your account. The token is
  checked as soon as the request headers are complete, before any body
  is read; a bad token is answered with 401 and the connection is closed.
- Any request that carries an `Origin` header, or whose `Host` header is not
  `127.0.0.1:<port>`, is answered with 403. A web page cannot use your browser to reach
  the bridge, with or without DNS rebinding.
- Limits: headers at most 16 KiB (431), bodies at most 32 MiB (413), at most 4 open
  connections (503 for more), and a request must be complete within 60 seconds of its
  first byte. Only `POST` with a JSON object body is accepted.
- The bridge only ever writes `res://` paths inside the project (never through links),
  the bridge file, the staging folder and the restore points.
- Input actions are rebuilt from an allow-list of classes and properties (see above); the
  bridge never attaches a script or a resource reference that arrived in a setting.
- Test hooks (`/v1/test/...`) exist only when the editor was started with the
  environment variable `RAH_BRIDGE_TEST=1`; otherwise they answer 404. Do not set it for
  normal use: some of them fail writes or kill the editor on purpose. The test-only
  `force_aside {enabled}` hook remains accepted for older clients; all replacements now
  use the verified aside scheme.
- `/v1/live/*` uses the same token, Origin and Host checks as every other endpoint, and the same proof-before-token discovery. It exists only in a RAH editor and answers 404 elsewhere. Live calls run the editor's own tools under the live policy (see "Live mode"); the bridge adds no editing code of its own, and never returns the editor's log.
- Inside a RAH sandbox (the launcher sets `RAH_STATE_DIR`) the add-on stays dormant, so a
  sandbox never listens as if it were your editor.

### Trust

The sandbox is not an operating-system security boundary. The sandbox editor runs the
project's own `@tool` scripts, add-ons and importers with your user's rights, exactly as
your own editor does, and the bridge applies what that sandbox hands off. RAH assumes the
project is your own and that you trust the agent's changes enough to review them in the
editor afterwards; the restore point is there for when you do not like what you see.

## Restore points and reverting a handoff

Every apply that reached the write phase returns a `restore_id`, including a `failed`
one. A restore point has a `state`:

- `finishing`: the write phase has started and the result (status and warnings) is not
  recorded yet; the bridge is still writing, waiting for the editor's scan or reloading.
  Ask again later.
- `complete`: applied; every action was done.
- `incomplete`: the apply was interrupted (process crash or a killed editor); the
  manifest's log lists which actions were done and which was in progress. It is listed
  when the bridge starts and can be reverted. If the interruption happened after every
  action was done but before the reloads, the point is `complete` with status
  `applied_with_warnings` and an `interrupted` warning: open scenes and scripts may be
  stale.
- `reverted`: the planned restoration completed (by a revert, or by automatic rollback
  after a failed write). This recorded state does not prove current byte equality:
  settings may have been restored by key, and the editor may rewrite import metadata.
- `partially_reverted`: a revert or rollback could not put everything back; revert it
  again once the obstacle (for example a read-only file) is gone. Only what is still out
  of place is retried.

Rollback and revert decide every planned action, including one that failed or was in
progress, by the file's current hash: a path that is missing or holds the handoff's bytes
is restored from the copy (a created file is removed); a path that already holds its
original bytes needs nothing. For an action already journaled as `in_progress`,
unrecognized bytes are treated as the bridge's own partial write and restored from the
copy; a replacement refused before writing does not qualify. Other bytes are a conflict. A rollback reports those in
`rollback.failed`, and `rollback.complete` is true only when every planned path ends in its
before state.

To undo a handoff, the agent calls `handoff_revert` with the id, or you call the bridge
yourself:

```
POST /v1/handoff/revert
{"restore_id": "<restore id>", "force": false}
```

Before it writes anything, the bridge checks that every restore copy it needs exists and
matches its recorded hash (`restore_copy_missing` otherwise), that every planned path is in
its before or after state (`conflict` otherwise), that nothing else depends on a file the
revert removes (`dependent`, with the same broad search as apply), that no path became a
link (`link`), and the same open-file rules as for apply. Then it puts back every file it
overwrote, deleted or moved, byte for byte, newest action first (a move restores the
source before it removes the destination), removes the files the handoff created (and the
sidecars the editor generated for them, if unchanged), and restores the settings.
Restored `.import` files are put back byte-for-byte, but the editor may then rewrite
them on reimport; comments or unsupported fields can be normalised.
The manifest records sidecar existence and hashes before apply. Unlisted pre-existing
sidecars are never classified as generated; unchanged pre-existing sidecars are preserved
across Redot's own deletion scan during revert. At every asset path it removes, restores
or overwrites, including both ends of a move, revert checks its current sidecars.
A person-created sidecar, a changed pre-existing sidecar, or a changed generated sidecar refuses with `conflict`, detail `sidecar_changed`,
naming the sidecar. Force saves it in the pre-revert point first and lists it in a
`sidecar_changed` warning. Generated sidecars are recorded when the scan finishes or
times out, before reloading. A timeout adds `scan_timeout`; sidecars generated later may need
a manual check. On interrupted-apply recovery, sidecars of added
files not recorded as pre-existing are recorded as generated.
Pending sidecar recovery finishes after the startup scan before the bridge reports ready.
Completed points do not recreate sidecars that you deliberately delete later.

Settings are restored in one of three ways: if `project.godot` still holds its pre-apply
bytes, only the live values are put back; if it is byte-identical to what the apply left,
its previous bytes are written back, so the file is exactly what it was; otherwise
(something saved the file since) only the handed-off keys are restored, if their live
values still equal what the handoff set (`conflict` otherwise), the whole-file
`external_change` check runs, and the file is re-saved; the result then carries
`settings_restored_by_key: true`.

`"force": true` reverts anyway: hash conflicts, dependents and open-file refusals become
warnings. **Force discards every change made since the apply to the files and keys the
revert touches.** Before it does, it saves the current state of those files and keys,
including every existing `.uid` and `.import` at paths it removes, restores or overwrites,
as a new restore point and returns its id as `pre_revert_restore_id`; reverting that
point brings the discarded changes back if the ordinary revert checks pass: it records `project.godot`
as a settings file with its real before and after hashes. Reimport may rewrite restored
`.import` files as above. Force never skips the restore-copy check.

`POST /v1/handoff/list` lists the restore points with their `handoff_id`, `restore_id`,
`time`, `state`, `kind` (`handoff`, `pre_revert` or `outcome`), what they applied, the
apply status and its warnings, final `revert_warnings`, followed by the outcome records of handoffs that were
refused or failed before any write (`kind: "outcome"`, `state: "refused"` or `"failed"`,
`restore_id: null`, with the refusals). The answer also carries `busy`: true while an apply
or revert is finishing or requests wait behind it, when a handoff the list does not show
yet may still be applied. A `reverted` point cannot be reverted again; a `finishing` one
not yet.

### If the editor crashed or was closed mid-handoff

1. Open the project in the editor again with the bridge enabled. It prints the incomplete
   restore points, resolves the temporary and aside files its manifests record, and warns
   about any it does not know.
2. Ask the agent to run `handoff_status` (it reconciles pending handoffs through `list`),
   then `handoff_revert` with the incomplete point's id; or call `/v1/handoff/revert`
   yourself.
3. If you cannot run the editor, the restore point is still there: copy the files from
   `files/` back by hand using the manifest's `files` and `log` entries.

## Live mode (RAH editors only)

Bridge version 0.4.0 adds live mode. When your editor is a RAH editor, an agent can edit the
scene you have open, through `live_status` and `live_call` in its sandbox. You watch each change
happen in the scene tree and can undo it yourself.

What it promises:

- **One call, one undo step, the scene unsaved, nothing saved.** The agent's omitted `save` is
  `false` and `save: true` is refused. If a call would write a file, make more than one undo
  action, merge into your last action, or leave the scene looking saved, the editor takes it
  back (or says it could not, with `rolled_back: false`: the rollback is only reported when the
  undo count, redo count, version and unsaved mark are all what they were). The scene file's
  bytes, the project's other files and the editor's `.godot` cache are untouched until you save.
  The "never writes, never loads" flag is held for the whole call, rollback and selection restore
  included, and the guard checks the project files (the scene, `project.godot` and every file
  the call names) for reads as well as writes.
- **Only the scene tab you are looking at.** A call never opens a scene, switches tabs or loads
  a scene from disk: the scene is taken from the editor's own state, and a built-in resource
  (a TileSet, an Animation, SpriteFrames) is found among that scene's own objects, never loaded
  from a file or taken from the resource cache. The scene must have a file; an unnamed scene is
  refused.
- **Only core editing tools that run no project code.** File operations, saves, scene opening and
  closing, add-on tools, game runs and everything that touches another file are refused; so are
  the tools that open or run project code or load a file to answer: `config_warnings` (it
  instantiates scenes and runs their `@tool` scripts), `resource_read` (scripted getters),
  `node_instance`, `node_attach_script` and `node_detach_script` (scripts and instanced scenes
  may be `@tool`; they also open script and inspector views). A scene that holds a `@tool`
  script is refused for every call that reads or edits its objects (`project_code`), a value that
  would load a file or build an object is refused (`object_value`), and a script class or
  custom type is not a node type live mode adds. `scene_read` answers only for a scene the editor
  already holds loaded (`not_cached` otherwise). The agent does those in the sandbox and hands
  the work off.
- **Your undo history stays yours.** The agent's `editor_undo` and `editor_redo` step only
  actions its own live calls made. The bridge's editor watches the undo manager: any history or
  version change outside a live call (your new action, an undo or redo, an Inspector edit that
  merged into a live action, a replaced redo branch) makes every earlier live action yours, and
  live undo and redo answer `person_action` from then on. A live write never erases your undone
  edits: while any history has redo steps that are not live actions, the write is refused up
  front (`redo_stack_present`) and nothing changes.
- **A busy editor refuses.** While the file system is scanning or importing, the editor is
  changing scene or closing, an action is committing, a tile or atlas drag is open, a mouse
  button is held, something is being dragged, a dialog or menu is open, you are typing in a
  text field (in the main window or a floating one such as a detached Script Editor), a handoff
  is finishing, or another live call is running, the call is answered `busy` and nothing happens.
- **The editor log stays yours.** A live reply never carries the editor's log lines.
- **Your selection** is put back after a call on a best-effort basis (only when the nodes you
  had selected still exist); the editor may still select the node an edit created, as it does
  when you add a node yourself.

In stock Redot there is no live mode: `/v1/hello` has no `live` field and `/v1/live/*` answers
404 (after the token is checked); handoff is unchanged.

`/v1/hello` gains `live: {api, rah_version, patch_series, bridge_instance_id}` in a RAH editor
only. Every POST to `/v1/live/status` and `/v1/live/call` states the whole contract it was made
under: `version_info` (the Redot version information), `live_api`, `rah_version` and
`patch_series`. The editor checks all of it before it looks up a replay or dispatches anything,
with whole-number checks (`26.5` is not `26`): `version_mismatch` with `reason` `redot_version`,
`live_api` or `rah_version`. The sandbox checks the same against `/v1/hello` first and passes
the editor's own `version_mismatch` on from `live_status` as from `live_call`. Live replies are
always HTTP 200 JSON envelopes (`{ok: true, result, live}` or
`{ok: false, error, details, protocol_error?}`), so a refusal is never mistaken for a transport
failure. `/v1/live/call` bodies are limited to 256 KiB (checked from the headers, before the
body is read).

The bridge keeps, in memory, the terminal outcome of the last 64 calls that reached the editor,
keyed by `call_id`: successes, refusals and failures alike (a failure can still have changed
the scene). A repeated `call_id` with the same tool and arguments returns the recorded answer
with `replayed: true` and never edits twice; the same id with other arguments is `conflict`
(`call_id_reused`; the call's identity is its tool and arguments, every number at full 17-digit precision,
so `1.0000001` and `1.0000002` are two calls); an id whose record left the ring is `conflict`
(`call_id_evicted`) and is never run a second time: the bridge remembers every evicted id for as long as
it runs, however many calls came after it. `/v1/live/status {call_id}` returns `outcome`: `{found: true, bridge_instance_id,
seq, fingerprint, ok, error, code, reason, rolled_back, reply}` for a recorded call, or
`{found: false, ambiguous: true, status: "unknown", evicted}` otherwise. **`found: false` never
means the call did not run**: it may never have arrived, its record may have been evicted, or
the editor may have restarted (`bridge_instance_id` changes with every bridge start). The status
result also carries `bridge_instance_id` and `ring: {capacity, count, oldest_seq, latest_seq}`.
A client that gets `found: false` reads the scene and its history before it tries again, with a
new `call_id`. The ring is lost when the editor exits. A call refused before it reaches the
editor (a version mismatch, a handoff finishing) is not recorded: it never ran.

The sandbox's live tools are not available to the person's editor: `live_status`, `live_call`
and `host_info` (which the bridge itself asks) are refused through `/v1/live/call`.

## Endpoints

All endpoints are `POST` with a JSON object body and answer JSON. Only `/v1/hello` may be
called without the token.

| Endpoint | Body | Answer |
|---|---|---|
| `/v1/hello` | `{nonce}` (64 hex characters; optional; body at most 4 KiB) | `redot_version`, `version_info`, `bridge_version`, `rah_build`, `project_id`, `instance_id`, `ready` (scan and interrupted sidecar recovery finished), `busy`, `live` (`{api, rah_version, patch_series}`, RAH editors only), `proof` (when a nonce was sent) |
| `/v1/handoff/stage` | `{handoff_id, path, sha256, size, offset, data}` (`data` standard base64, at most 16 MiB decoded) | `{received, complete}`; 400 when the completed file does not match `sha256`; 413 past the staging caps |
| `/v1/handoff/abort` | `{handoff_id}` | `{aborted}`; deletes the staging folder |
| `/v1/handoff/check` | `{handoff_id, changes}` | `status` (`ok`, `refused`), the per-entry `verdicts`, `refused`, `warnings`; writes nothing and records nothing |
| `/v1/handoff/apply` | `{handoff_id, version_info, changes}` | `status` (`applied`, `applied_with_warnings`, `refused`, `failed`, `version_mismatch`), `applied`, `refused` (`path`, `reason`, `detail`), `restore_id`, `warnings`; on `failed` also `rollback: {complete, failed}`. Every accepted `handoff_id` gets a recorded outcome |
| `/v1/handoff/revert` | `{restore_id, force}` | `status` (`reverted`, `refused`, `failed`), `applied` (what was restored), `refused`, `restore_id`, `warnings`, `state`, `pre_revert_restore_id` (force), `settings_restored_by_key` |
| `/v1/handoff/list` | `{}` | `restore_points`, `busy` |
| `/v1/live/status` | `{call_id?, version_info, live_api, rah_version, patch_series}` (RAH editors only; 404 elsewhere; body at most 4 KiB) | `{ok: true, result: {current_scene, open_scenes, scene_history, tools, bridge_instance_id, ring, outcome}}`; `outcome` is `null` without a `call_id`, else `{found: true, bridge_instance_id, seq, fingerprint, ok, error, code, reason, rolled_back, reply}` or `{found: false, ambiguous: true, status: "unknown", evicted}`; a request that is not this editor's contract is `{ok: false, details: {code: "version_mismatch"}}` |
| `/v1/live/call` | `{call_id, tool, arguments, version_info, live_api, rah_version, patch_series}` (RAH editors only; body at most 256 KiB) | A live envelope. `live` reports `{scene, changed, history, history_id, action, version_before, version_after, unsaved}`. Refusals carry `details.code` and `details.reason` (`unsupported`: `save`, `files`, `project_code`, `object_value`, `external_resource`, `resource_history`, `global_history`, `addon`, `not_live`; `not_open`: `no_scene`, `unnamed_scene`, `not_current`, `not_open`; `busy`: `dialog`, `text_focus`, `drag`, `mouse`, `filesystem`, `committing`, `scene_change`, `exiting`, `in_flight`, `handoff_finishing`; `conflict`: `person_action`, `redo_stack_present`, `call_id_reused`, `call_id_evicted`; `edit_failed`: `multiple_actions`, `merged`, `not_marked_unsaved`, `disk_write`, `deferred`; `not_ready`: `animation_panel_untargeted` (an animation key call when the person's Animation panel is not already showing that AnimationPlayer and animation: live mode never opens one, because opening applies the animation's pose, which no undo step takes back); `invariant_failed`; `version_mismatch`: `redot_version`, `live_api`, `rah_version`) |

A change entry has `op` (`add`, `change`, `delete`, `move`), `path` (`res://`), `from`
(moves), `origin_sha256` (null for adds), `new_sha256` (null for deletes; names the staged
file for adds, changes and moves that change bytes), `size`, and, for
`res://project.godot`, `settings`: a list of `{key, origin, value}` with values as Variant
text (`var_to_str`, or the object-capable text for input actions, limited to the allow-list
above) or `null` for "not set". `origin` for an input action uses the canonical allow-listed event text returned by
the bridge. Native Resource metadata is omitted from that text. Entries carry no contents; stage
them first.

Warnings are objects `{code, path, detail}`. Codes: `stale_tab`, `overwritten_during_apply`,
`restart_recommended`, `dependent_open_scene`, `scan_timeout`, `no_hash`,
`settings_restored_by_key`, `displaced`, `leftover_file` (an aside or temporary file could not be
removed; the next enable checks it before cleanup), `interrupted` (recorded at enable for a handoff a
previous bridge instance left after its write phase), and under force `dependent`,
`sidecar_changed` and `open_file_not_reloaded`. Any warning makes an apply `applied_with_warnings`.

While a handoff is finishing (waiting for the editor's scan and reloading), the bridge
still answers `/v1/hello`, `/v1/handoff/list` and `/v1/live/status`; a `/v1/live/call` is
answered at once with `busy` (`handoff_finishing`); other requests wait their turn.

## Known limits

- Power loss and OS crashes are not covered: GDScript has no durable-flush API.
  Recovery from process interruption assumes intact storage.
- Another writer can save between the final hash check and replacement. The check is
  made immediately before replacing, but this last race window remains.

- Edits made in external editors, or in a second Redot editor open on the same project,
  cannot be inspected for unsaved changes; the second editor's bridge stays off and
  says so. Saved disk changes are checked before replacement.
- Stock Redot cannot say whether an open scene or a cached resource has unsaved edits, so
  every affected open scene is refused there, and unsaved edits to a resource in the
  inspector are seen only when the resource is shown in the inspector.
- Tool code from the change set runs in your editor after a handoff that writes `@tool` or
  add-on scripts: on restart, on reopening a scene that uses them, or when the editor's
  own reload logic runs. The bridge suppresses its own explicit tool and affected scene reloads; it cannot
  prevent the editor's independent import or reload logic from running trusted code.
- The whole-file settings check compares `project.godot` with the editor's live settings;
  a project with an `override.cfg` that changes a key present in `project.godot` makes
  every settings handoff `external_change`.
- The dependency search is text-based and broad: a path mentioned in a comment or a
  documentation file blocks a delete or move until that mention is gone (or the revert is
  forced).
- On Windows a killed editor (the test hook, or Task Manager) exits with code 0; tell a
  crash from a clean exit by the bridge file it leaves behind and by the `incomplete`
  restore point.

The round-4 fault hooks below require `RAH_BRIDGE_TEST=1` and return HTTP 200 JSON:

- `/v1/test/write_before_replace {path, text}`: once, write the target after saving the
  restore point and before replacing it.
- `/v1/test/corrupt_next_write {nth}`: truncate the nth installed project replacement
  to half its length, before the installed-hash check.
- `/v1/test/drop_response {endpoint: "apply"|"revert"|"call"}`: process once, then close the
  connection without a response; `list` retains the final outcome for reconciliation.
- `/v1/test/live_busy {enabled}`: make every live call answer `busy` (`reason: "test"`). The bridge answers before the editor's own idle check runs.
- `/v1/test/live_native_busy {kind: "dialog"|"text"|"clear"}`: put a modal dialog, or a text field with the focus in a floating window, in front of the editor without setting the bridge's flag, so the editor's own idle check is the one that answers `busy`.
- `/v1/test/inspect_node {scene, node}`: put a node in the Inspector.
- `/v1/test/inspector_merge {scene, node, property, live_value, person_value}`: run a live `node_set_property`, then the person's edit of the same property through the real Inspector path (the property editor's changed signal) in the same frame, so the editor merges the two actions.
- `/v1/test/person_undo {}` and `/v1/test/person_redo {}`: press the editor's own Edit > Undo or Redo.
- `/v1/test/open_animation {scene, player, animation}`: the person opens an animation in the Animation panel (the player is assigned the animation, then edited, as a click in the Scene dock and a choice in the panel do). The editor applies the animation's pose to the scene as it takes the player; that pose is the person's, before any live call.
- `/v1/test/save_scene {path}`: save an open scene the way the person's Save command does, without the preview thumbnail; answers `{saved, sha256, unsaved}`.
- `/v1/test/reenable_plugin {}`: disable and enable during the next apply's finishing.
- `/v1/test/fail_outcome_store {}`: fail the next outcome-store write; report failure
  and retain the outcome in memory until the bridge instance exits.
