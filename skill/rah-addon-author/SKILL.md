---
name: rah-addon-author
description: Add optional RAH support to a Redot add-on using explicit callable operations, shipped manifests or handlers, shipped verified adapter recordings, game tools and offline compatibility tests while preserving stock Redot loading.
---

# Author optional RAH support

Read the running build's `guide` (**Add-on tools**), `tools/list` and class docs.
In the RAH repository, consult the example
fixtures in `tests/fixtures/addon_api/` and
`tests/fixtures/differential/addons/rah_ct/`. Installed Redot behaviour is
authoritative. Keep the add-on usable in stock 26.3 and exports.

Add-on API 1 is frozen. Use integer `api = 1` for editor and game descriptors
and the manifest. Omission selects API 1. Pass the handler separately. Let RAH
write versioned adapter files and reverify them after editor or add-on upgrades.

## Choose and implement operations

Choose 3-10 useful operations. Use tier-0 tools for the add-on's node/resource
types, properties, settings and importers; do not wrap every core editor operation.
Follow the porting rule: factor the add-on's existing implementation into callable
logic with explicit inputs. Both its UI and agent entry point call that logic.
Do not copy button logic into a wrapper or depend on selection, dialogs, held
keys or ambient UI state. A new data query need not pretend to replace a button.

Prefer a manifest for existing synchronous methods. Use a registered handler for
custom validation, explicit editor state, undo or async work. A handler accepts
`(args: Dictionary, ctx: Object)` (one argument also works) and returns a
Dictionary or the registry's `make_error(message, details)`. Use
`ctx.call("get_undo_redo")` when the corresponding editor operation records undo;
create one undo action with matching do/undo methods and commit it. RAH's file
transaction is not a substitute for editor undo. Compare the button and tool on
representative inputs, including undo and saved data, if the tool replaces a UI action.

Set `readOnlyHint` truthfully. Declare all applicable `requires`: `network`,
`external_process`, `external_side_effects`, `person`, `gpu`, `restart`, `secrets`,
`dependency:<nonempty name>`. Sign-in usually needs several flags, not just
`network`. This is declaration-based denial, not an OS sandbox or secret store.
Never return credentials. Use strict schemas and document failure cases.
Schemas accept only `type`, `properties`, `required`, `items`, `enum`,
`description`, `default`, `title` and `additionalProperties`; other keywords such
as `minimum`/`maximum` are refused at registration, so validate ranges in the
handler. Prefer JSON-shaped arguments and returns (untyped `Array`, `Dictionary`,
`String`, numbers): typed values such as `PackedStringArray` cross the protocol as
encoded `{type, text}` objects, which agents handle poorly.

## Optional registration in each binding

Never name a RAH-only type in a stock-parsed script or link against RAH classes.
Look up the singleton by string at runtime and dynamically call its public methods:

```gdscript
@tool
extends EditorPlugin

func _enter_tree() -> void:
	if Engine.has_singleton("RAHRegistry"):
		var registry: Object = Engine.get_singleton("RAHRegistry")
		registry.call("register_tool", {
			"api": 1, "name": "example_status",
			"description": "Read this plugin's status.",
			"input_schema": {"type": "object", "properties": {},
				"additionalProperties": false},
			"annotations": {"readOnlyHint": true}, "requires": []
		}, _status)

func _exit_tree() -> void:
	if Engine.has_singleton("RAHRegistry"):
		Engine.get_singleton("RAHRegistry").call("unregister_tools", "example")

func _status(_args: Dictionary, _ctx: Object) -> Dictionary:
	return {"ready": true}
```

Here the add-on's manifest id is `example`. Script ownership comes from the
handler object's script under `res://addons/<folder>/`; names must start with
`<id>_`. Use an instance method of an object whose script lives in the add-on's
folder: a static Callable has no script object, so it is treated as compiled in the
editor (it then needs `addon_id`) and skips the ownership check in games. Do not
keep handler objects in GDScript static variables; they can leak at exit on 26.3. An optional descriptor
`addon_id` must match. Registration has two arguments, descriptor and Callable;
`handler` is not a descriptor field. Check the registration return code in real
integration code. Unregister on plugin exit; keep handler objects alive.
Descriptor keys must be String values, not StringName. When building descriptors
incrementally in GDScript use `descriptor["api"] = 1` and other quoted index keys;
dot assignment to a new key can create a StringName that strict validation rejects.

- **Engine C++ module:** use `Engine::get_singleton()->has_singleton("RAHRegistry")`
  and `get_singleton_object`, then `Object::call` with a Dictionary and Callable.
  Bind the handler using ordinary ClassDB/Callable facilities. Compile editor
  integration behind `TOOLS_ENABLED`; no RAH header or linker dependency.
- **godot-cpp or redot-cpp GDExtension:** use its Engine wrapper's `has_singleton` and
  `get_singleton`, then dynamic `Object::call`. Bind handlers with the extension's
  normal method registration, not RAH C++ symbols. Use the binding revision pinned by the add-on. Older redot-cpp
  commits crash on `Array{...}` literals, so build `Array`s explicitly if you pin one.
- **Rust gdext:** use the pinned binding's Engine singleton lookup and dynamic
  `call` with Variant arguments and a Callable to a registered method. Do not
  import generated RAH types or assume the binding contains this editor-only API.

Compiled handlers without scripts must supply `addon_id` matching a current
project add-on's manifest id (or folder name): an enabled plugin, or a GDExtension
loaded from `res://addons/<folder>/`. Own registration in the
plugin lifecycle, after enablement is reflected in project settings; runtime
enable may require deferred registration. Identity is declarative, not authentication.

For async editor operations use `long_running: true`, return a Dictionary when
finished, report progress and observe `ctx.call("is_cancelled")`. Clients use
`job_status`, `job_result` and `job_cancel`. Generated methods are synchronous;
a coroutine requires a registered job handler. Forced cancellation has quarantine
limits; do not promise that cancellation automatically undoes successful writes.

## Ship a manifest and pin it

Place `rah_tools.cfg` at the add-on folder root, `res://addons/<folder>/rah_tools.cfg`
(beside `plugin.cfg` when there is one), with `[rah] api = 1` and a stable lowercase/underscore `id`. A GDExtension loaded from
`res://addons/<folder>/` counts as an add-on without a `plugin.cfg`; do not add an
empty editor plugin just to be discovered. Its compiled handlers declare that `id`
as `addon_id`, and a `plugin:<id>` target names its native `EditorPlugin` class. Sections `[tool.<key>]` generate `<id>_<key>`; do not
duplicate a manually registered name. A manifest may contain just `[rah]` when
all tools are registered handlers. Descriptors also accept `api: 1`.

From `tests/fixtures/addon_api/addons/rah_demo/rah_tools.cfg`:

```ini
[rah]
api = 1
id = "rah_demo"

[tool.add]
class = "DemoMath"
method = "add"
object = ""
annotations = {"readOnlyHint": true, "idempotentHint": true}
requires = []
```

`DemoMath.add` is a global script class's static method, documented with
`## Adds two integers.` Prefer `##` method comments or extension class docs over
manifest `description` overrides. Metadata supplies argument names, types and
defaults. Generated results wrap the encoded return as `{value: ...}`.

Targets: empty `object` means static; `resource:res://...` means an existing
project resource; `plugin:<id>` or `autoload:<Name>` means this add-on's current
editor plugin or `@tool` autoload. The last two may omit `class`; otherwise use
their global script class or native base. Script-class lookups elsewhere need a
global class; resource scripts need editor execution support (`@tool` in GDScript).
Editor targets require instance methods; a static query needs a global script
class with empty `object` instead. Test EditorPlugin instance methods in an editor
process: ordinary games cannot instantiate EditorPlugin. Pure static query helpers
can also be tested in ordinary game processes. Editor targets only admit the
add-on's custom declared methods, excluding names
starting with `_`, lifecycle/native overrides and inherited EditorPlugin/Node/Object
APIs. Singleton targets have a narrow reviewed allowlist, native static targets
are refused, and RID and variadic methods are unsupported. Object arguments use
project resource or `{scene, node}` addresses. Read the guide for exact limits.

In a sandbox with the plugin enabled, call `addons_list`, then
`addons_manifest_pin {addon: "<id>"}`. Review `accepted`, `rejected`, `written`
and the transaction. Copy the resulting shipped manifest from the sandbox back
into the add-on source for review; pinning edits only the sandbox copy. Then
restart against that source and confirm no stale/rejected/unpinned entries.
The sandbox works on a copy: find it through `host_info.project.path`. An empty
manifest (only `[rah]`) has nothing to pin. If the add-on's repository commits
`.uid` files, commit the `.uid` generated for every new script too.
Pins cover signatures/defaults and description overrides, not implementation
equivalence. Review and repin deliberately after changes. GDScript rescans are
bounded and advisory; compiled bodies are unscanned. The rescan reads up to 1024
add-on scripts; a scan cut short is listed as `scan_limited`, not warned. It matches
calls by method name across the add-on, so a same-named method elsewhere that
touches files or the network makes a warning appear for your entry; give pure
helpers distinctive names or keep them in the exposed script.

Groups start hidden: `addons_enable {addons: ["<id>"]}` makes their descriptors
appear in `tools/list`. Manifest methods are generated lazily on first enable;
an empty `addons_list.tools`/`generated` before enable does not establish missing
support. Enable first, then inspect those lists and all drift fields. Test schemas,
defaults, results, errors and declared
denial. Before a denial probe, compare the tool's `requires` with
`host_info.denied`; call it only when every relevant risky capability is denied.
Otherwise leave it untested and report why. `addons_disable` hides tools; restart
resets visibility. Check logs and
transactions as well as return values.

## Running-game operations

Register synchronous one-argument handlers through guarded runtime lookup of
`RAHGameRegistry` and `call("register_game_tool", descriptor, handler)` from an
autoload or game script. Set `"contexts": ["game"]` so the descriptor states where
it runs (the default is data and GPU editor sandboxes). It exists only in instrumented `--rah-game` playtests,
before autoload `_ready`. No editor groups, generated methods, undo, transactions,
jobs or context argument exist there. Use that registry's `make_error` for failures.
Add-on scripts enforce the same manifest/folder prefix; editor plugin enablement
is not required. Do not register async network requests as synchronous game tools.
Tool names are unique per game process. For add-ons with multiple client instances,
provide an explicit opt-in on one selected instance rather than registering the
same names from every instance's `_ready`. Keep that instance alive for the run;
the game registry has no public unregistration method.

Exercise with `game_run.timeline` entries
`{t: 0, call: "rah_demo_score_add", args: {amount: 3}}`, as in the fixture's
`demo_game.gd`. Check `game_tools` and each `calls` result/error, not just exit code.
Declare network and other requirements on game tools too; denial is inherited.
For offline tests deny `network`, `person`, `external_side_effects` and `secrets`
as applicable. Core `game_run` itself requires `external_process`; denying that
capability also denies launching the playtest, before any add-on tool runs.

## Stock and compatibility checks

Run a fresh minimal project with the add-on enabled in both RAH and stock 26.3.
Use isolated user data, `--audio-driver Dummy`, bounded `--quit-after` (at least 2)
and a wall timeout, never `-d`. The fixture must not sign in, restore credentials
or contact services automatically. RAH requires zero diagnostics through shutdown.
Stock requires zero before its orderly exit marker; only known stock shutdown
patterns after it may be noted. A positively identified post-quit E21 is noted;
an unknown crash gets at most two fresh-copy retries.

In RAH, add `tests/compat/<id>/spec.json` and a minimal `project/` containing no
add-on payload. Fixture pitfalls seen in ports: a plugin that calls
`add_autoload_singleton` in `_enter_tree` rewrites `project.godot` unless the fixture
already declares those autoloads; the first scene save in a fresh project can resave
resources the plugin holds (ship them in the bytes 26.3 writes); and RAH's invariant
checker instantiates and frees add-on scenes outside the tree, so `_notification`
and `_exit_tree` code must tolerate never having been ready or parented. Follow `docs/BUILDING.md`'s compatibility spec format and the
Cubism/joystick examples. Supply inputs via `<work>/compat/<id>/addon/` or the
ignored config's `[compat]` overrides; keep SDKs, models and binaries out of RAH.
Cover all four levels: loads in both editors; tier-0 creation/property writes,
readback, handoff and matching stock dumps; every shipped tool's result or declared
denial; and a clean offline `game_run` using the add-on. Only GPU-dependent work
may be explicitly deferred to M6c with a reason; the run is incomplete and fails
until every level runs. Run `compat:<id>`, then `compat`.

The spec's `adapters` block is required: list the add-on's button recordings
(`adapters/<op>.json`), or give a `no_recordings_reason`, and name the controls that
cannot be recorded offline under `not_recordable`. `docs/BUILDING.md` has the format.

## Ship verified adapter recordings

A manifest calls your methods. A verified adapter proves what your buttons do: RAH
presses the real control on sample inputs in a scratch replay editor, records files,
undo history, settings, errors, dialogs and measured side effects, and replays the
recording whenever your add-on's version or files change. Ship recordings when a tool
replaces a button, when an operation exists only as a button, or when users should not
have to record it themselves. A shipped op beats a user's project op of the same key.

Make the UI recordable first:

- Add controls through `add_control_to_dock`, `add_control_to_bottom_panel`,
  `add_control_to_container` and `add_tool_menu_item`, and give every control a stable
  node name. Locators use names; an auto-generated name is addressed by class and
  index, which breaks when you reorder siblings.
- Use the editor's own dialogs (`AcceptDialog`, `ConfirmationDialog`, `FileDialog`,
  `EditorFileDialog`) with fixed titles. Avoid `OS.alert` and native file dialogs: they
  cannot be answered, and a recording that meets one fails.
- Keep context menus, drag and drop and viewport gestures out of the operations you
  want recorded; API 1 cannot drive them.

Record in the RAH sandbox with the add-on enabled:

1. `addons_adapter_draft {addon}` for your controls' locators and `bindable_tools`.
2. `addons_adapter_record` with `base: "minimal"`, so the recording depends only on
   `project.godot`, the add-ons and the fixtures you pass in `samples`, never on your
   own project's files. Give `binding` and `method_args` where a manifest tool calls the
   same code, declare `network`, `person` and `secrets` in `declared_requires` (they are
   not measured), and answer every dialog with a `dialogs` handler.
3. `addons_adapter_save {addon, staging, target: "shipped"}`.
4. `addons_adapter_verify {addon}`; every op must be `verified`.

The save writes this under `res://addons/<folder>/rah_adapter/`:

```
.gdignore                 keeps the editor from importing the folder; ship it
adapter.cfg               [rah] api = 1, id, pins; one [op.<key>] per operation
blobs/<sha256>            your sample fixtures, content-addressed
<op>/<sample>.json        one recording per sample
```

Commit the whole folder unchanged, `.gdignore` included. Do not edit `adapter.cfg` or a
recording by hand: their bytes are part of each op's fingerprint and unknown keys are
refused. Stock Redot ignores the folder.

Path hygiene:

- `addons_adapter_save` refuses a recording that contains a local system path (a drive
  letter, a home or user folder, a network share). Use `res://` paths in arguments,
  fixtures and dialog handlers, and never type a machine path into a field you record.
- Fixtures are stored as blobs and shipped with your add-on. Keep them small, and keep
  licensed assets, credentials and personal data out of them.
- Read the saved JSON before committing: dialog text and log lines are recorded too.

On every release, run `addons_adapter_verify` against the new version before you
publish. `adapter.cfg` pins the version and a hash of the add-on's files, so a user's
copy always re-verifies after an update; verifying first tells you whether it will
pass. A `mismatch` is either a regression in your button or an intended change. Fix the
first; for the second, record again with `replace: true` on save and ship the new
recording in the same release. `ui_changed` means a control was renamed or moved: draft
and record again.

A `method` route means your method and your button agree on every sample, which is the
porting rule holding. A `button` route is honest too: it tells users the tool presses
the button because the method does less.

Record skill gaps found while porting and correct the instructions against the
actual API. State coverage limits: a manifest calls methods, not buttons, and a
verified adapter proves equivalence on its recorded samples only. Do not use an
adapter to conceal a failed differential check.
