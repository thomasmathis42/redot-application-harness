# RAH for Windows x86-64 and Redot 26.3 stable

Extract the entire ZIP to a new folder. Keep the launcher, both editor executables
and any included DLLs together. Run the commands below from the extracted `rah` folder.
No engine checkout, compiler or Python is needed for normal use. This unsigned
local build is for trusted projects. The editor runs project scripts and native
extensions with your permissions. A workspace copy cannot contain their effects.

For automatic upgrades from trusted local packages, see
[local updates on Windows](docs/CLIENTS.md#local-updates-on-windows).
The optional supervisor requires Python 3.11 or newer.

## First session

1. In PowerShell, run `.\rah.exe version`. Expect `rah 0.1.0-alpha.1 (Redot 26.3)`.
2. Add a **stdio** MCP server named `rah` to your client. Use the [client
   instructions](docs/CLIENTS.md) and absolute paths on your machine. Set
   the command to `<bundle>/rah.exe` and use these arguments in order.

   ```json
   ["serve", "--project", "<bundle>/example", "--redot",
    "<bundle>/redot.windows.editor.x86_64.exe", "--session", "example"]
   ```

3. Connect one client. Request `tools/list`, then `host_info` and `project_info`.
   Check for `ready: true`, tag `redot-26.3-stable`, session `example` and
   project `RAH Fixture Minimal`. The workspace path should differ from the source.
4. Ask the agent to follow this exercise.

   > Read res://main.tscn with scene_read. Set Label's text to Ready with
   > node_set_property and save it. Keep the transaction id. Run game_run for
   > one second with a 30-second timeout and
   > `"probes":[{"path":"Label:text","at":[0.5]}]`. Require exit code 0,
   > `ended_by` equal to `duration`, no errors and a sample reading Ready at
   > 0.5 seconds. Review any warnings.
   > Revert that transaction and confirm the label says RAH fixture again.

The [manual](skill/guide.md) and `known_issues.json` are also
available through `guide` and `known_issues`. For skill discovery, copy
`skill/SKILL.md` and `skill/guide.md` into a skill folder named
`redot-agentic-harness`. Copy `skill/rah-manifest` and
`skill/rah-addon-author` alongside it as separate skills.

## Check a game automatically

This optional example plays the bundled project headlessly and checks two rules.
It needs Python 3.10 or newer and works without an editor session or MCP client.
Save this as `rules.json` in the extracted `rah` folder.

```json
[
  {
    "duration": 1,
    "expect": [
      {"at": 0.5, "path": "Label:text", "op": "eq", "value": "RAH fixture"},
      {"at": 0.5, "path": ".:position:x", "op": "gt", "value": 0}
    ]
  }
]
```

Create an empty `scratch` folder beside `example`, then run the checker.

```powershell
New-Item -ItemType Directory -Path scratch
python -B tools/rah_check.py --json --verify --plans rules.json --project example --work-root scratch
```

This tests the original example folder. The rules check the label and a positive
X coordinate at half a second. Expect exit code 0, `"ok":true` and a case whose
`verification` is `verified`.

For a trusted project, [learn rules](docs/CLIENTS.md#learn-regression-rules-from-a-trusted-project)
with `--learn` and save the returned array for later `--verify` runs.
Read `diagnosis.text` to investigate failures. See the
[repair workflow](docs/CLIENTS.md#diagnose-and-verify-a-repair) to recheck
automatically on save or verify a fix against an earlier report.

- `mismatch` means an observed value broke a rule. Compare `expected` and
  `actual` in the case's `findings`.
- `inconclusive` means the run or its samples could not settle the rules. Fix
  the reported error, path or timing and run it again.
- `unchecked` means a clean case had no explicit rules.

`--verify` requires `expect` rules in every plan and fails unless every case is
verified. Change only the expected text in `rules.json` to `Ready` and rerun
the Python command. Expect exit code 1, `"ok":false` and a `mismatch`.
A rejected plan can return a top-level `error` without cases. Review warnings
even on verified runs. Verification covers only the inputs, times and
properties in the plan.

The checker tests a temporary copy, but project code still runs with your
permissions. Keep `scratch` outside the project being tested. From a source
checkout, use `--project tests/fixtures/minimal` and add `--redot <RAH editor>`.
See [gameplay rules](docs/CLIENTS.md#checking-gameplay-rules) for inputs and
other comparisons.

## Use a game

For a new project, call `project_create` with `{"project":"demo"}`. Create a
root with `scene_create`, set the main scene with `settings_set`, and use
`script_write`, `asset_import` and `node_set_properties` to populate it. Save all
edits and call `project_snapshot`, then pass its hash and a new folder name to
`project_materialize`. Use `project_package` for a source or export ZIP and
`artifact_collect` for captures, recordings or loose build files. The launcher
option `--delivery-root <folder>` chooses where they go. See the
[delivery instructions](docs/CLIENTS.md#delivering-a-project-on-windows).

To switch between existing projects on one connection, create `rah-projects.json` beside
`rah.exe` before connecting. For example, `{"game":"../my-game"}` trusts a
sibling folder containing `project.godot`. Only list projects you trust to run.
Check `host_info.projects`, then call `project_switch` with `{"project":"game"}`.
Use `{"project":"initial"}` to return. Save changes and collect job results
first. Check the returned project before editing. See the
[client instructions](docs/CLIENTS.md#switching-projects) for details.

To start directly in a game, set `--project` to its folder. Reusing a session
resumes each project's own workspace. Use a new name to start from updated
source files. Avoid `--fresh` if you still need old edits.

Handoff to the source project requires the optional [bridge](docs/BRIDGE.md).
Back up the game first. Handoff is experimental. For a matching graphical editor
open the bundled editor executable. Use `--mode gpu` for screenshot sessions.
Stock 26.4 is outside this release's compatibility checks.

## Optional Windows exports

Obtain the official matching export templates and their published SHA-512.
In a private INI file outside the bundle, add a `[templates]` section with
`tpz = <archive>` and `sha512 = <published digest>`. With the session running,
use Python 3.11 or newer and the session's isolated user folder, a sibling of
the workspace project folder shown by `host_info`.

```text
python tools/rah_templates.py install --config "<private ini>" --user-data "<session>/user/appdata"
```

For automatic installation, start the portable launcher with both
`--template-config "<private ini>"` and `--template-python "<trusted Python executable>"`.
It verifies and provisions each opened sandbox before starting its editor.
Use an existing export preset or call `export_preset_create` for a first unsigned
Windows Desktop x86_64 preset. Templates, signing data and project add-ons are
separate inputs. Keep credentials out of the bundle.

## Verify a delivery

Use the automatic template setup above with Python 3.11 or newer. With a
trusted project and a saved Windows Desktop preset, call `project_snapshot`,
then `project_package` with the returned snapshot ID.

```json
{"snapshot":"<snapshot hash>","name":"Game-source","verify":true}
```

For the player, use the current `project_export` result.

```json
{"export_id":"<export id>","name":"Game-Windows","verify":true}
```

Both calls add missing Redot notices, scan the staged ZIP and publish only
on success. Windows packages include recognized third-party credits pinned
at export. See the [checked delivery guide](skill/guide.md#checked-windows-delivery)
for the naming rules. The source check also runs a fresh editor import, script validation
and Windows re-export. The Windows ZIP check does not launch the player.
Inspect the receipt's `verification` and `added_notices` fields. Resolve
findings before sharing. Inspect third-party licenses and opaque assets
yourself. Omitting `verify` keeps the original hash-only packaging behavior.

To inspect an existing ZIP without executing project code, run
`python -I tools/rah_verify.py "<archive>" source` or replace `source` with
`windows`. A clean source scan reports `static_only`. Add
`--config "<private ini>"` for a full rebuild of trusted source.

## Update or remove

Stop the client and close the editor. Extract a new build separately and move
the client configuration to it. Keep the previous folder for rollback. Review
the bridge version and reverify adapters before relying on them. To uninstall,
remove the MCP entry and any copied skills, then remove the bundle. Session data
is separate. Preview idle workspaces with `.\rah.exe clean --dry-run` and
preserve pending edits. See [client troubleshooting](docs/CLIENTS.md) for logs.
