---
name: redot-agentic-harness
description: Use this skill when you are making or changing a Redot game through the Redot Application Harness (RAH) MCP tools, that is, when an MCP server named `rah` is connected and its tools such as `host_info` and `scene_read` are available. It covers the first calls to make, the ground rules for working in the RAH sandbox (a real Redot editor running headless on its own copy of the project), and how to read tool errors and logs. Do not use it for plain file editing in a project with no RAH server connected, or for Godot projects.
---

# Redot Application Harness (RAH)

RAH lets you do the technical work of making a Redot game through MCP tools. The tools
run inside a **sandbox**: the real Redot editor, headless, working on its own copy of the
project. A person stays in the loop for motion, feel and taste.

This file is the short version. The longer manual is [guide.md](guide.md).

## Status

Use the matching Windows x86-64 launcher and editor for Redot 26.3 stable.
Check the project and session in `host_info` before editing. Only open trusted
projects. Project code runs with your user permissions. Add-on API 1 is frozen.
Handoff is **experimental**. Keep version control or a backup of your project.

The Windows build groups its tools by task.

- **Projects:** `project_create` opens a private blank project by alias. `project_switch` takes a trusted alias from `host_info`. Save edits
  and collect job results first. Check the returned project and refresh the tool
  list before continuing. Use the alias "initial" to go back to the startup project.
- **Delivery:** `project_snapshot`, `project_materialize`, `project_package`,
  `artifact_collect`. Deliver into a new named folder or ZIP before cleaning a session.
  For trusted Windows projects, use `project_package` with `verify: true` and
  the portable template setup for content checks and a fresh source rebuild.
  Read the verification receipt. Report a failed check instead of silently
  retrying without verification.
- **Read & diagnostics:** `host_info`, `project_info`, `settings_get`, `class_docs`,
  `file_list`, `scene_read`, `resource_read`, `property_list`, `script_validate`,
  `config_warnings`, `log_read`, `log_mark`, `debug_read`, `debug_mark`, `guide`,
  `known_issues`, `scene_list_open`, `editor_history`, `transaction_list`,
  `check_invariants`.
- **Batch creation:** `scene_build`, `resource_create_many`, `settings_set_many`. Each call is one sandbox transaction.
- **Scenes, nodes, resources & imports:** `scene_create`, `node_set_properties`, `script_write`, `shader_write`, `asset_import`, `asset_import_chunk` (files up to 64 MiB), `scene_open`, `scene_save`, `scene_close`,
  `node_set_group`, `node_set_connection`, `mesh_create_collision` (static 3D collision),
  `node_look_at_3d` (aim a camera, light or other local 3D node at a world point),
  `navigation_bake_3d`, `navigation_path_3d` (bake and check one 3D region),
  `skeleton_info_3d`, `animation_library_import` (inspect bones and copy 3D clips to a local player),
  `node_add`, `node_instance`, `node_rename`, `node_reparent`, `node_delete`,
  `node_duplicate`, `node_change_type`, `node_save_branch`, `node_attach_script`,
  `node_detach_script`, `node_set_property`, `node_get_property`, `resource_create`,
  `resource_set_property`, `import_set_options`, `settings_set`,
  `editor_undo`, `editor_redo`, `transaction_revert`.
- **Files & animation:** `file_move`, `file_rename`, `file_duplicate`, `file_delete`,
  `animation_keys`, `animation_key_insert`, `animation_key_delete`, `animation_key_move`.
- **Sprite art & sprite sheets:** `sprite_art_preview`, `sprite_art_create_sibling`,
  `sprite_art_convert`, `sprite_frames_info`, `sprite_frames_add_from_sheet`,
  `sprite_frames_animation_add`, `sprite_frames_animation_set`.
- **TileSets & tile brushes:** `tileset_info`, `tilemap_cells`, `tileset_atlas_add`,
  `tileset_atlas_set_property`, `tileset_tiles_auto`, `tileset_tiles_create`, `tileset_tiles_remove`,
  `tileset_alternative_create`, `tilemap_paint`, `tilemap_paint_terrain`.
- **Playtesting, GPU mode & export:** `game_run` (input timelines, probes,
  camera bounds, sampled obstruction and mesh picks via `game_run.view_3d`,
  contacts, area overlaps, collision filters and rays via `game_run.physics_3d`,
  movement, stalls, navigation and animation via `game_run.motion_3d`,
  movement, camera and pursuit verdicts via `game_run.checks_3d`, stop
  conditions, game-context tools, WAV capture, silence checks, GPU screenshots and two to four named
  Windows instances with per-player timelines, probes and captures, optional
  loopback ENet, replication and reconnect checks), `game_stop` (all or one named instance),
  `export_preset_create`, `project_export`, `game_run_template` (one official
  Windows export with up to four players, action plans and loopback checks).
- **Handoff & add-ons:** `handoff_status`, `handoff_prepare`, `handoff_apply`,
  `handoff_revert`, `live_status`, `live_call`, `addons_list`, `addons_enable`, `addons_disable`,
  `addons_manifest_draft`, `addons_manifest_save`, `addons_manifest_pin`, `job_list`,
  `job_status`, `job_result`, `job_cancel`.
- **Verified adapters:** `addons_adapter_draft`, `addons_adapter_record`,
  `addons_adapter_save`, `addons_adapter_verify`.

Never assume a tool exists: read `tools/list`.

Before editing, choose an observable success condition. Read back the saved
change, then use `game_run` with inputs and timed probes to check its effect.
Check how the run ended, inspect errors and warnings and compare the actual
sample with the expected value. Report missing evidence as inconclusive.
For repeatable checks on a materialized copy, use `rah_check.py --verify`
with `--plans`. The `expect` rules belong to that checker alone.
Use `--learn` on a trusted baseline to generate replayable checks, then
review their coverage and add rules for any requirements they miss.
Use `rah_check.py --deep` for a detailed Markdown report and replay JSON
in the work root. This is the terminal default. With captured output,
request `--deep` explicitly or keep the default JSON for automation.
Deep uses adaptive discovery when generating cases. Use
`rah_check.py --report CHECK.json --project PROJECT` to explain saved
evidence without replay. Matching project text adds partial source excerpts
and tentative callers. Read `diagnosis.brief` for group IDs and
`diagnosis.causes` for the groups behind each hypothesis. Check the original
cases before claiming a cause. For offline timelines use either `tick` (whole
physics ticks) or `t` (seconds) per event. The final sample has no input tick.
Keep the JSON for replay, `diagnosis.text` for every group and
`diagnosis.submission` for a Markdown report without another run.
Use `--brief` or `--submission` for text alone. Add `--watch 120` to
`--verify --plans rules.json` before editing to replay failing scenarios
automatically on saves, followed by the remaining checks when those pass.
Alternatively use `--repair failed.json` with a complete saved report after
editing. Quote `repair.text` and check `repair.verified` before claiming
a verified fix. Report any untested or inconclusive cases.

For visual regression tests, save an approved capture's `screenshots_sha256`.
Pass its folder name and hash in `artifact_collect.compare` on the next run
and check `comparison.passed`. See the guide's "Visual regression checks".

For a 3D playtest, add `checks_3d` to one noninteractive `game_run` that
ends on its duration. Request `movement`, `camera` or `pursuit` beside the
`motion_3d`, `view_3d` and `physics_3d` samplers each one reads, with 3 to
8 sample times. A typical movement and camera request looks like this.

```json
{"scene":"res://grove.tscn","duration":6,"timeline":[{"t":0.5,"action":"move_forward"},{"t":4,"action":"move_forward","pressed":false}],"motion_3d":{"at":[1,2,3,3.5,5,5.5],"nodes":["Ranger/Model","Ranger/Model/AnimationPlayer"],"forward_axis":"-z"},"view_3d":{"at":[1,3.5,5.5],"nodes":["Ranger/Model/Body"],"clearance":true},"checks_3d":{"movement":{"model":"Ranger/Model","player":"Ranger/Model/AnimationPlayer","walk":"locomotion/walk","idle":"locomotion/idle"},"camera":{"subject":"Ranger/Model/Body"}}}
```

Read `checks_3d.passed` and each section's `status` and `findings`. Only
`passed` counts. `incomplete` means the evidence was missing or cut short.
Measure damage and attacks with probes and judge feel from captures. See
the guide's "Automated 3D playtest checks" for pursuit and the criteria.

## Verified adapters (add-on buttons)

A manifest tool calls an add-on's method, which may do less than its button. A verified
adapter records the button itself and checks the tool against that recording. Use one
when the person needs that certainty, or when a result carries a `recommendations` entry
with `kind: "verified_adapter"` (tell the person; do not start recording unasked).

1. `addons_adapter_draft {addon}`: the add-on's drivable controls with their locators.
2. `addons_adapter_record {addon, op, steps, samples, ...}`: a job. It runs in a scratch
   replay editor, never in yours, and returns a `staging` id and the `route`: `method`
   when the bound method did the same as the button on every sample, else `button`.
3. `addons_adapter_save {addon, staging}`: writes `res://rah/adapters/<id>/`.
4. `addons_adapter_verify {addon}`: a job. It replays the recordings and marks each op.

Only a `verified` op is callable. After an add-on update its tool answers
`adapter_unverified` until verification finishes, and `adapter_mismatch` when the add-on
no longer does what was recorded. Report a mismatch with its `diff`; record again only
when the person agrees the new behaviour is right. The four tools are sandbox tools, not
live ones. Details: [guide.md](guide.md), "Add-on tools".

## Live mode (the person's own RAH editor)

`live_status` reports availability, the open scenes, the current scene's history and the recorded
outcome of a `call_id`; it changes nothing. `live_call` performs one edit on the scene the person
has open in their own **RAH** editor (bridge add-on 0.4.0 enabled), one undo step per call, so
they watch it happen and can undo it.
Stock Redot has no live mode: `live_status` says `supported: false` and `live_call` answers
`unsupported` (`stock_editor`); use handoff there.

- **Never saved.** `save` is forced to `false`; `save: true` is refused. The scene is left
  unsaved for the person to save. Your sandbox workspace never sees live edits.
- **Current tab only.** The scene must be the one tab the person is looking at
  (`live_status.current_scene`). Otherwise `not_open` (`no_scene`, `unnamed_scene`,
  `not_current` with `current`, `not_open`). Ask the person to switch tabs.
- **Core editing tools that run no project code** (`live_status.tools`): node edits (not
  `node_instance`, `node_attach_script` or `node_detach_script`), built-in resources of that
  scene, animation keys, sprites and SpriteFrames, TileSets and brushes, `editor_undo`,
  `editor_redo` and a set of reads (not `config_warnings`, `resource_read` or `script_validate`;
  `class_docs` answers for built-in classes only). Files, saves,
  scripts, add-on tools, game runs and other scenes are `unsupported` with a `reason`
  (`files`, `save`, `project_code`, `object_value`, `external_resource`, `resource_history`,
  `addon`, `not_live`): do those in the sandbox and hand off. A scene that holds a `@tool`
  script is `project_code` for every call that touches its objects. `node_duplicate` refuses a
  node that is, or holds, an instance of another scene (`project_code`). The animation key
  tools need the person to have the `AnimationPlayer` and the animation open in the Animation
  panel already (`not_ready`, `animation_panel_untargeted`): live mode never opens it, because
  opening applies the animation's pose to the scene, which no undo step takes back.
- **Your undo steps only.** `editor_undo` and `editor_redo` step actions live calls made.
  The person's own next action, or any action after the person edited, undid or redid
  anything, is `conflict` (`person_action`): leave it to them. While the person has undone
  edits waiting to be redone, a live write is refused (`redo_stack_present`).
- **`busy`** (editor scanning, a dialog open, the person typing or dragging, a handoff
  finishing, another live call) changed nothing: wait and try again.
- **`unknown_outcome`** (no answer arrived) may have edited the scene. Call `live_status` with
  the same `call_id` before anything else: `found: true` is the exact recorded answer (failures
  too); `found: false` is **unknown, not "did not run"**: read the scene and its history, then use
  a new `call_id`. Repeating a `live_call` with a recorded `call_id` and arguments never edits
  twice.
- **`version_mismatch`** (`redot_version`, `live_api`, `rah_version`): the person's RAH editor
  is another release, live API or build than your sandbox. Rebuild or update so both match.
- After the person saves live edits the sandbox does not have them. Hand off first, then
  start a new session (the launcher's `--fresh` discards the workspace).

See the Live mode section of the guide.

## First moves

1. Call `host_info`. Check these fields:
   - `ready`: must be `true` before you do real work.
   - `redot.tag`: the Redot release the sandbox was built from, for example
     `redot-26.3-stable`. Use only APIs that exist in this release.
   - `rah_version` and `patch_series`: the build stamp. Compare them after a rebuild to
     be sure you are not talking to an old build.
   - `mode`: `data` (headless, no pixels) or `gpu` (hidden window, real renderer).
   - `session` and `pid`: which sandbox you are talking to.
   - `project.name` and `tool_count`.
2. Call `tools/list`. It is the real tool surface of this build. Read the descriptions and
   input schemas, and use the annotations (`readOnlyHint`, `destructiveHint`,
   `idempotentHint`).
3. Call `guide` for the preamble and table of contents, then pass `section` to read the
   parts you need (or `section: "all"` for the full manual).
4. Call `known_issues` before you diagnose anything odd. It lists known engine and editor
   defects, with what you would see and what to do.
5. Listen for `notifications/tools/list_changed`. When it arrives, call `tools/list`
   again.

Then learn the project: `project_info`, `file_list`, `scene_read`. Use `class_docs` to
check an API before you rely on it.

## Reading the project

- **Paths** are `res://` only. A `..` segment, anything under `res://.godot/`, `user://`
  and absolute paths are refused.
- **Values** are plain JSON for simple types. Anything else is `{"type", "text"}`, where
  `text` is the `.tscn` form, for example `Vector2(100, 50)`. Long values are cut and marked
  `truncated`.
- **Long lists** take `limit` and `offset` and return `total` and `truncated`.
- **`scene_read` shows stored values only.** For an instanced or inherited node those are
  the overrides, not everything the node has at run time.
- **`config_warnings` instantiates the scene** the way the editor opens it. `scene_read`
  does not.
- **`script_validate` accepts `source`** to check text without writing it.
- **Read saved import settings** with `resource_read` on the source asset, for example
  `{"path":"res://art/dot.png"}`. The result gives the importer in `import.importer`
  and saved options in `import.params`. Without import metadata, `import` is null.
  Use `import_set_options` only to change settings and reimport the asset.
- **To see what one action logged,** call `log_mark`, do the action, then `log_read` with
  `since` set to the mark's `seq`.

## Writing

- **Every write call is a transaction.** RAH records the files that changed. The result has
  `transaction` (`{id, changed}`, or `null` if no file changed) and `new_warnings`
  (configuration warnings the call added; information, not a failure).
- **`invariant_failed` means the files were already restored.** Nothing is left to clean
  up. Read `details`, change the request, call again.
- **`node_set_property` saves by default.** With `save: false` the edit is only in the
  editor: `scene_read` will not show it, and `scene_close` refuses the scene unless
  `discard: true`. Call `scene_save` to keep it. `value` is JSON-native or
  `{"type", "text"}`.
- **Two undos.** `editor_undo` and `editor_redo` step through one scene's editor history.
  `transaction_revert` restores file bytes: `{id}` for one transaction (`conflict` if later
  ones touched the same files; `cascade: true` takes them too), `{to: N}` for everything
  after N. `to: 0` is the session's starting state: the workspace once the editor was
  ready, before your first write. A revert is itself a transaction, so it can be reverted.

## Ground rules

- **The sandbox works on a copy.** Your changes are in the session's workspace, not in the
  person's project. Nothing reaches their project until `handoff_apply` runs through the
  bridge add-on (review changes with `handoff_prepare` first).
- **Never edit the person's project directly.** Not with shell commands, not with file
  tools, not while the sandbox runs. Work through the RAH tools.
- **Files are truth.** What counts is what is saved in the workspace. Editor memory,
  including unsaved edits and editor undo history, is lost if the sandbox restarts. The
  transaction history is kept. Read results back from files when it matters.
- **Check `host_info.ready` and the Redot tag** at the start, and again after any restart.
  Do not rely on Godot documentation or memory for what exists in this Redot build.
- **Read error text and logs before you retry.** An error names what was wrong. Retrying
  the same call with the same arguments will fail the same way.
- **Arguments are checked strictly.** An unknown, misspelt or missing argument is refused
  and named. Fix the field. Do not add extra fields to see if they are ignored.
- **One call at a time.** The sandbox runs calls one after another.
- **Motion, feel and taste go to the person.** You can check that a game runs, that
  values change as expected and that nothing logs errors. You cannot judge whether it
  feels good. Say what you did and ask the person to look.
- **Do not change the person's settings or secrets.** Do not ask for tokens. Do not
  print the launcher's session token if you ever see it.

## Reading tool errors

There are two layers.

1. **Protocol error.** A JSON-RPC `error` object. Code `-32602` means the arguments
   were wrong, and the message names the field. Other codes: `-32601` unknown method,
   `-32600` bad request or server not initialised, `-32700` bad JSON, `-32603` internal
   (for example the editor was not ready in time, or the sandbox restarted during your
   call).
2. **Tool error.** A normal result with `isError: true`. The text holds the engine's own
   message, then a `details:` line if there is structured detail (the tools put an
   error `code` there, such as `bad_path`, `not_found`, `bad_argument`, `busy`, `conflict`,
   `unsaved` or `invariant_failed`), then a `log:` block with
   the log lines captured during the call. Read the whole text. The cause is often in the
   log lines, not in the first line.

Every tool result also carries `_meta["rah/log"]`, the log lines captured during that
call, even when it succeeded. Warnings there matter. Lines from `_meta["rah/late_log"]`
were logged after an earlier call returned. Treat them as belonging to that earlier call.
On a local update channel, also check `notifications/message` for
`params.data.late_log`. These entries came from a private supervisor check
and can include startup warnings. Keep them across upgrades. `log_read`
only covers the current editor's recent log.

## When the sandbox restarts

If a call fails with `-32603` and says the sandbox stopped and was restarted:

1. Do not repeat the call at once. Call `host_info` and wait for `ready: true`. The `pid`
   will be new.
2. Re-read anything you need from the workspace files.
3. Then repeat the call, once. If it crashes the sandbox again, stop and report the call,
   the arguments and the log. The launcher gives up after more than 3 restarts in 10
   minutes.

## Reporting back to the person

- Say what changed, in which files, and what you checked.
- Quote the exact error text for anything that failed. Do not paraphrase it.
- Say plainly what you could not test.
- Do not include paths from your own machine in anything you publish. Use `res://`
  paths or placeholders.
