---
name: rah-manifest
description: Use an enabled third-party Redot add-on with RAH by reviewing callable methods and saving a conservative overlay manifest when the add-on ships none, and by recording a verified adapter when a button's real behaviour must be proven.
---

# Use an add-on without RAH support

Start with `host_info`, `tools/list` and `guide` from the running RAH build. Use
the guide's **Add-on tools** section as the API reference. Inspect the add-on's
source and method docs before exposing operations; project code runs with the
editor's rights. A manifest is an allowlist, not a security boundary.

1. Call `addons_list {}`. Its structured result is `{value: [...]}`. Find the
   add-on's group id. A fallback folder id is lowercased with each non-`[a-z0-9_]`
   character replaced by `_` (`zylann.voxel` becomes `zylann_voxel`); explicit shipped
   ids remain unchanged. Collisions are refused. Discovery includes an enabled plugin
   or a GDExtension loaded from
   `res://addons/<folder>/`. Inspect `manifest`, `overlay`, `stale`,
   `unpinned`, `warnings`, `unscanned`, `scan_limited` and `rejected`. If `manifest` is `shipped`,
   use and review that manifest: overlay saving is refused. A shipped manifest
   takes precedence over an existing overlay (`shadowed`). Groups start hidden.
2. For `manifest: "missing"`, call `addons_manifest_draft {addon: "<id>"}`.
   Follow its returned format, porting and refusal rules. Page its method inventory
   with `limit` (default 100, maximum 500) and `offset` while `truncated` is true.
   The inventory covers global script classes and loaded extension classes; it
   is not a list of every possible plugin-instance method. Read plugin source too.
3. Choose only operations needed for the task. Prefer tier-0 core tools for scene
   nodes, resource properties, settings and import options. An exposed method must
   use explicit arguments rather than current selection, held keys or a dialog.
   Call the add-on's implementation; do not copy its button logic. Omit operations
   needing a code port and explain that gap to the person.
4. Write ConfigFile text with `[rah] api = 1`, the discovered `id`, and one
   `[tool.<key>]` per reviewed synchronous method. Use method docs by default;
   add a `description` override only when documentation is unavailable. Generated
   tool names are `<id>_<key>`. For example, the `rah_demo` fixture exposes:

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

   This illustrates the format; that fixture already ships its own manifest.
   Empty `object` requires a static method. `resource:res://...` targets a project
   resource (script resources must execute in the editor, e.g. `@tool`).
   `plugin:<id>` and `autoload:<Name>` target this add-on's existing editor plugin
   or tool autoload; `class` may be omitted for those two targets. Only the
   add-on's declared custom instance methods are eligible (statics need a global
   script class with empty `object`): inherited native integration,
   dispatch and lifecycle APIs and names beginning with `_` are refused.
   In the RAH repository, `tests/fixtures/addon_api/addons/rah_plain/plugin.gd` illustrates a documented
   plugin query. Singleton targets have a narrow allowlist; arbitrary native
   static methods, RID and variadic signatures are refused. Native resource targets
   may expose public instance methods declared directly by this add-on's loaded
   extension class; inherited Resource/Object APIs and foreign classes are refused. Read the draft's
   refusal rules rather than trying to bypass them.
5. Set `requires` conservatively after following helper calls in source:
   `network`, `external_process`, `external_side_effects`, `person`, `gpu`,
   `restart`, `secrets`, or `dependency:<nonempty name>`. Unknown flags are refused.
   Declare browser sign-in and credential access as well as network use where
   relevant. Set `readOnlyHint` only when the operation does not write. Denial
   trusts these declarations; the bounded GDScript rescan is advisory and compiled
   methods are `unscanned`. It matches calls by method name across the add-on, so a
   warning can come from a same-named method elsewhere: read the method before
   adding a flag, and treat `scan_limited` as missing evidence, not a clean result.
6. Call `addons_manifest_save {addon: "<id>", text: "<ConfigFile text>"}`.
   Inspect `accepted`, `rejected`, `written` and the transaction. Invalid entries
   are omitted; no valid entry means no write. The overlay is saved at
   `res://rah/addons/<id>/rah_tools.cfg` with signature/description pins and the
   plugin version. `handoff_prepare` includes it for review and handoff.
7. Call `addons_manifest_pin {addon: "<id>"}` when explicitly repinning a reviewed
   manifest. It pins the shipped manifest if present, otherwise the project overlay;
   it never creates an add-on manifest when pinning an overlay. Inspect accepted and
   rejected entries and the transaction. Save already pins newly drafted entries.
8. Call `addons_enable {addons: ["<id>"]}`, then `tools/list` and `addons_list`.
   Check generated names, argument schemas, defaults and descriptions. Exercise
   safe calls in the sandbox and inspect results (`{value: ...}` for generated
   methods), logs, transactions and saved data. Test declared risky operations
   under the launcher's `--deny` policy rather than contacting services. Before a
   denial probe, compare the tool's `requires` with `host_info.denied`; call it
   only when every relevant risky capability is denied. Otherwise leave it
   untested and report why.

On an update, review `stale_version`, rejected entries and rescan warnings. A
changed pin refuses the entry as `stale`; review the new implementation before
explicitly saving again. Unpinned entries still work but lack that drift check.
Do not clear a warning merely to make the tool callable.

Explain the coverage: a manifest calls the method, not the add-on's button. The
button may also validate, record undo or refresh UI. Report which operations were
tested and which require an author port or differential test. Pass on
`verified_adapter` recommendations and their reasons. See
`skill/rah-addon-author/SKILL.md` when code changes are appropriate.

## When a manifest is not enough: a verified adapter

A verified adapter records the add-on's actual button and checks a tool against that
recording, again after every add-on update. It is the available proof of button
equivalence, on the recorded inputs only. It costs more than a manifest: each recording
and verification starts a scratch replay editor. Recommend one to the person, and build
it when they agree, in these cases:

- a tool result carries a `recommendations` entry with `kind: "verified_adapter"` (the
  call was rolled back, logged add-on errors, wrote or started more than it declared,
  the rescan found a contradiction, or a pin went stale);
- the manifest tool replaces a button and nobody has compared the two;
- the operation exists only as a button, with no method that takes explicit arguments;
- the person relies on the add-on across updates and wants a changed button caught
  before it is used.

Do not build one for a plain data query, or for an operation tier-0 tools already cover.

1. `addons_adapter_draft {addon: "<id>"}`. Page `controls` while `truncated` is true.
   It lists only controls the add-on itself put into the editor, each with a `locator`
   to copy unchanged, and `bindable_tools`, the manifest tools you can compare against.
2. `addons_adapter_record {addon, op, steps, samples, ...}`. Steps are
   `{action, target, ...}` with `action` one of `press`, `menu`, `set`, `select` or
   `wait`. Give every input explicitly: `inputs` and `arg_kinds`, whole-value
   `@arg:<name>` tokens, `editor_state` for open scenes and selection, and a `dialogs`
   handler for each dialog the button opens. Set `binding` and `method_args` to compare
   with the manifest tool. Use two or more samples that differ in a way that matters. It
   is a job (`job_status`, `job_result`) and runs in the replay sandbox, never in your
   editor. Read `route`, `comparisons`, `requires` and `annotations` in the result.
3. `addons_adapter_save {addon, staging}`. It writes `res://rah/adapters/<id>/`
   (`adapter.cfg`, `<op>/<sample>.json`, `blobs/`, `.gdignore`) in a transaction;
   `handoff_prepare` includes it.
4. `addons_adapter_verify {addon}`, then `addons_list`: every op should be `verified`.

Read the route as a finding. `method` means the method did what the button did on
every sample, and the manifest tool keeps its name, now checked. `button` means they
differ (often undo history) or no method was bound: the tool `<id>_<op>` presses the
real button with your arguments and replaces a manifest tool of the same name. Tell the
person which it was and what differed. Do not list a difference in `equivalence_ignore`
to obtain the `method` route unless the person accepts that difference.

Measured requirements are added to the declared ones: a child process or a write
outside the workspace shows up in `requires` even if you did not declare it. `network`,
`person` and `secrets` are never measured; declare them. A dialog no handler answers is
closed, never confirmed, and fails as `unknown_dialog`.

After an add-on update the adapter's ops become `unverified` and their tools refuse
(`adapter_unverified`) until verification finishes; `addons_enable` returns the
`adapter_jobs` it started. A failed verification (`mismatch`, `ui_changed`,
`unknown_dialog`) leaves the tool disabled with a `diff`, and calls answer
`adapter_mismatch`. Report the diff. Record again only when the person agrees the new
behaviour is correct: a new recording accepts it. The same holds for a call-time
recommendation with `action: "rerecord"`, which means a verified tool gave a result
that differs from its recording.

Not recordable: context menus, drag and drop, viewport gestures, OS-native dialogs and
steps that need a person, such as a browser sign-in. Say so instead of approximating.
