# Building RAH

The full editor launcher and release workflow target Windows with MSVC.
For offline checks on Linux x86-64, see the experimental runner below.
Run these commands from the repository root.

## Linux headless runner

Use Python 3.11 or later, Git, Clang 16 or later with C++20 and libstdc++,
SCons 4 and pkg-config. Start with a clean local Redot checkout at the
`redot-26.3-stable` commit pinned in `tools/rah_build.py`. Use a new build
directory outside both repositories. Run the build as an ordinary user.

```sh
python3 -B tools/rah_linux.py --source "$REDOT_SOURCE" --work-root "$BUILD" --jobs 2
mkdir -p "$SCRATCH"
python3 -B "$BUILD/rah/tools/rah_check.py" --project tests/fixtures/playtest --work-root "$SCRATCH" --learn > rules.json
python3 -B "$BUILD/rah/tools/rah_check.py" --project tests/fixtures/playtest --work-root "$SCRATCH" --verify --plans rules.json
python3 -B tests/benchmarks/linux_runner.py --runtime "$BUILD/rah" --work-root "$SCRATCH"
```

The builder makes a private clone, applies the editor patches, checks the
boundary and stages the module. Use `--prepare-only` on a fresh directory
to check those steps without compiling. A full build places the native
editor binary and its Python tools in `rah/`. Keep that directory together.
The offline player uses the editor's engine code without the editor UI.
It needs no X11, Wayland, GPU session or MCP server. The Windows launcher,
bridge, template exports and interactive tools are outside this build.
Use only trusted projects. A disposable copy isolates project edits but
project code still runs with the caller's permissions.

The benchmark unsets display variables and checks both a win and a loss.
It compares complete reports for three batches of eight plans per worker
count and requires an intentionally wrong result to fail. Rates use the
median elapsed time including process startup and project copies. Child
CPU covers the whole experiment. Peak RSS is for the largest child process,
so it cannot establish total memory use across concurrent players. Measure
again on the intended host under its actual CPU and memory limits.

## Prerequisites

- Windows with Visual Studio Build Tools and the MSVC C++ toolchain.
- Python 3.11 or later, SCons, Git and pytest (for the Python helper tests).
- Redot's Windows build dependencies for `redot-26.3-stable`, as described in its
  compiling-for-Windows documentation. The build enables D3D12.

## Local configuration

Copy `tools/build.example.ini` to `tools/build.local.ini`. The local file is
git-ignored. Fill in the example's keys:

| Section | Keys |
|---|---|
| `paths` | `work`: a work folder outside this repository; `redot_source`: an optional local clone containing the pinned commit. Leave it empty to use the official repository. |
| `build` | `jobs`: parallel build jobs; `cache_path`: optional SCons object cache shared by the stock, rah and reference stages (off when empty). |
| `windows` | `vsdevcmd`: the Build Tools setup script; `msvc_version`: the installed MSVC version; `scons_pythonpath`: optional SCons package folder. |
| `windows` | Dependency folders: `angle_libs`, `accesskit_sdk_path`, `mesa_libs` and `agility_sdk_path`. For Mesa, use the base folder; the build appends `-x86_64-msvc`. |
| `templates` | Only for the `parity` gate: `tpz`, the official export templates archive (`.tpz`) of the pinned release, and `sha512`, its published SHA-512 as 128 hex digits. See "Export templates" below. |

Keep machine paths in the local config only.

## Build stages

Run the stages in this order:

```sh
python tools/rah_build.py source
python tools/rah_build.py stock
python tools/rah_build.py rah
python tools/rah_build.py launcher
```

With no stage arguments, `python tools/rah_build.py` runs all four stages.
Use `--config <config file>` to select another local config.

The `source` stage creates `<work folder>/src` at the pinned Redot commit.
The `stock` and `rah` stages reset that checkout, so don't keep edits there.
The `rah` stage applies the patches and copies `engine/modules/rah` into `modules/rah`.
It also copies `skill/guide.md` into the staged module as embedded data.

| Output | Location |
|---|---|
| Stock editor, separate PDBs and dependencies | `<work folder>/stock` |
| RAH editor, dependencies and `rah.exe` launcher | `<work folder>/rah` |
| Build logs | `<work folder>` |

MSVC path stripping goes through `CL`, using `/d1trimfile`. The launcher is compiled
from its own folder with a relative source path.

The stock stage enables `debug_symbols=yes`; MSVC writes separate PDBs beside
both executables. Its pinned source, optimization (`speed_trace`, `/O2`), tests,
features and path trimming otherwise match the existing stock configuration.
`/PDBALTPATH:%_PDB%` records only the PDB basename in the executable. Keep the
matching PDBs in `<work folder>/stock` so the Windows crash handler resolves
function names. The gates set a child-only `_NT_SYMBOL_PATH` to that directory
when an adjacent PDB is present; no global symbol settings are changed. They are
local test artifacts, never release assets. The stock
fingerprint and artifact hashes include the symbol options and PDBs, so an older
unsymbolized build or a missing/mismatched PDB requires rebuilding stock.

`stock` resets the shared checkout; run `rah` afterwards to restore its patches
before the boundary gate. Do not run builders concurrently against that checkout.

## Portable Windows alpha

Use a separate configuration with a **new, empty work folder** and set
`portable = yes` under `[build]`. Leave the optional SDK paths empty.
This profile omits Direct3D 12, the ANGLE libraries, AccessKit integration,
the OpenXR module and native tests. The editor looks for Blender in the
Windows program directories at runtime. It uses the system OpenGL driver or
Vulkan for graphics. Headless data mode needs neither a GPU nor a display.

```sh
python tools/rah_build.py --config <portable config> rah launcher
python tools/rah_package.py --config <portable config> --no-channel <new output folder>
```

Run native tests and API comparison on the development profile. Test the
actual portable ZIP separately on a clean Windows VM using the first session
in `LOCAL.md`. Check the digest before extraction. Inspect the archive
members, including binary strings and debug records, for build paths before
distributing it. A successful local package smoke test alone is insufficient.

### Check a release for private paths

To scan the staged files, run `python -B tools/check_release.py` from the repository
root. To run the same check before local commits, enable the included hook with
`git config --local core.hooksPath .githooks` in a new clone. Check for existing
hooks first. The check reads staged blobs, including names and embedded archives.
If a check fails, its entry number is one-based in the output of `git ls-files -s`
or the order of members inside the archive. Inspect that entry locally.

Before distributing files, pass the final archives to the same checker.

```sh
python -B tools/check_release.py <source.zip> <windows.zip>
python -B tools/test_check_release.py
```

Keep checksums alongside the ZIPs. The scanner looks for path patterns. It cannot
identify every personal name, private link or licensing issue. Review the file
list, notices and build metadata separately.

## Reference build

The differential tests compare RAH's saves with goldens produced by a *reference
build*: stock Redot plus the crash-fix patches 0001-0003, the test-only friend lines in
`engine/reference/patches` and the `engine/reference/modules/rah_reference` driver
module. It never contains `modules/rah`, and nothing under `engine/reference` is part
of the shipped series (the boundary checker rejects it in the `rah` stage).

```sh
python tools/rah_build.py reference
python tools/rah_reference.py
```

The reference build also deletes permanently where the editor would use the system trash, so the file-operation cases never touch your recycle bin.

The `reference` stage is not in the default stage list. It resets the checkout like the
other stages, builds with the same flags and path stripping, and writes
`<work folder>/reference` with a `build.json` naming the reference series hash.
`tools/rah_reference.py` refuses to run against a build whose hash is stale.

The stages share one checkout, so a reference build after a RAH build recompiles the
files that include the three patched headers. To keep both builds without that cost,
use a second local config whose `work` folder is a sibling of the main one and whose
`redot_source` points at the main work folder's `src` checkout (the clone shares
objects); then pass `--config` to both tools and `--stock <main work folder>/stock` to
`rah_reference.py`, which needs the stock binary for the structural dumps.

`rah_reference.py` runs every case in `tests/differential/cases.json` on a fresh copy
of the case's fixture (`tests/fixtures/differential`, `tests/fixtures/files` for the `files-*` cases, `tests/fixtures/art2d` for the `art-*` cases or `tests/fixtures/tiles` for the `tiles-*` cases) with isolated user data, `--audio-driver Dummy`, a wall-clock timeout and
`--quit-after` as a backstop, then writes the raw outputs to
`tests/differential/golden/<case>/` (see the tool's docstring for the layout). Goldens
are scanned for machine paths before they are written; review them before committing.

## Local Windows package

Use Python 3.11 or newer. Build the current RAH editor followed by the launcher
with `python tools/rah_build.py rah launcher`. The editor stage replaces the
build marker. The launcher stage completes it with the launcher hashes.
After the gates below pass, choose a new output
directory outside the repository, with an existing parent.

```text
python tools/rah_package.py "<new output directory>"
```

To also update a trusted local installation, add `--channel "<channel>"`
to the package command. To publish automatically on each successful package,
set `channel` under `[paths]` in the local build configuration. Relative paths
start at the configuration folder. Pass `--no-channel` for a standalone test build.
Use the same channel folder and a new output folder
for every release. Keep both outside the repository. The packager verifies
the extracted build, copies the exact files into a directory named by their
digest and atomically selects that release. The channel retains earlier
versions for rollback. Never edit installed releases or put projects in
the versions folder. See [local updates](CLIENTS.md#local-updates-on-windows).

The command produces a portable ZIP, a SHA-256 sidecar and a ready-to-use
`rah` folder. It refuses to replace a folder. Compare `Get-FileHash` on the
ZIP with the sidecar before copying it. See the extracted README for the
[first session](../LOCAL.md). Keep packages and local settings out of Git.

Packaging compares the current module, guide, launcher sources and extracted
binaries with their SHA-256 build records. It reads every ZIP entry and
scans the extracted files for machine identifiers. It starts the packaged
launcher with isolated user data and a system-only PATH, checks the embedded
manual and issues against the shipped files, changes the example label,
runs the game, reverts the transaction and rechecks every installed file.
This exercises a fresh profile on the build machine. Before distributing to
others, repeat the README on a clean Windows installation without build tools.
Check native dependencies, signing, third-party notices and redistribution
terms for the exact SDK binaries. The local ZIP is unsigned.

### Moving to a new Redot release

1. Keep the previous ZIP, source pin and work folder. Run the [upstream
   comparison](#comparing-a-new-upstream-release) with the old editor as a
   control, then the new stock editor. Resolve changed APIs and dock paths
   before accepting old recordings. The 26.4 alpha comparison requires a
   port of editor code and dock discovery.
2. In a separate build folder, pin the new official tag and full commit in
   `tools/rah_build.py`. Update launcher version checks, bridge compatibility,
   dependency versions and export template hash. Rebase patches in order
   under the new tag. Drop fixes that upstream now provides after checking
   the original reproductions. Review the editor boundary and reference driver.
3. Build stock, RAH, launcher and reference from the new pin. Review any
   regenerated differential results against stock. Keep the original API 1
   fixtures. Update the guide, skills, issue workarounds and first-session
   instructions, then rebuild the embedded documents.
4. Run `python -m pytest tests/tools`, `python tools/rah_gates.py` and
   `python tools/rah_gates.py compat`. Resolve failures and any new warnings.
   Test a fresh package and the bridge against a backed-up project. Switch
   both executables together. To roll back, restore the prior pair and its
   bridge, and start a separate session on the backed-up source.

## Gates and tests

After building, run the default gates:

```sh
python tools/rah_gates.py
```

The gates are:

| Gate | What it checks |
|---|---|
| `boundary` | Only editor code changes. Package hashes match the build inputs and binaries. |
| `unit` | Editor doctests and 3D collision, MeshLibrary and occluder checks. |
| `api` | Stock extension API compatibility and stable RAH API 1 signatures. |
| `run` | Clean headless fixture runs before and after import. |
| `mcp` | Launcher tools and ordered replies across a call longer than the write deadline. |
| `protocol` | Schemas, fixture data, errors, paging, source integrity, logs and embedded docs. |
| `edit` | Writes, invariants, undo, transaction persistence and recovery after interruption. |
| `nodes` | Accepted and refused edits, saved and live state, undo and byte-exact restoration. |
| `differential` | Compare saves, undo and redo with [stock reference files](../tests/differential/README.md). |
| `handoff` | Bridge conflicts and transaction recovery in stock and RAH editors. |
| `live` | Live edits in RAH, refusal in stock and handoff recovery in both. |
| `playtest` | Timelines, probes, input, audio, replication, simulated outages and cleanup. |
| `addons` | Add-on manifests, capabilities, jobs and generated tools. |
| `adapters` | Recorded editor actions, refusal paths, restoration and clean shutdown. |
| `gpu` | Rendering, captures, process cleanup and recovery on an interactive Windows desktop. |
| `parity` | Export safeguards and gameplay comparisons with official Windows players. Requires `[templates]`. |
| `restart` | Session recovery after editor termination and preservation of earlier logs. |
| `isolation` | Separate user data, settings and debugger ports for each sandbox. |
| `paths` | Shipped files contain no machine-specific paths. |

The default list is 19 gate names on Windows (17 elsewhere, without `gpu` and `parity`).
`handoff` prints two results, `handoff-stock` and `handoff-rah`, so a default Windows run
prints 20.

Run one or more by name, for example `python tools/rah_gates.py unit restart`.

### Headless verification

Use `python tools/rah_gates.py --headless` to run the defaults without
opening a graphical editor or player. On Windows this selects 18 gate
names and reports 19 results because `handoff` checks stock and RAH
separately. A passing run prints eight skips. Two are specific to
`--headless` and cover `gpu` and the graphical part of `parity`. Both
editors also skip text tabs, staging capacity exhaustion and scan limits
in ordinary and headless runs. Skips do not count toward the total.

For delivery alone, run `python tools/rah_gates.py --headless parity`.
This still requires the official templates. It checks the exported player,
multiplayer, compiled script padding, the cold source rebuild and channel
rollback. It cannot verify graphical texture import, revert or the S3TC
pack produced in GPU mode.

### Maintaining add-on API 1

Add-on API 1 is frozen for Redot 26.3. Unversioned descriptors and manifests use API 1.

| Input | Version | Contract |
|---|---|---|
| `RAHRegistry.register_tool` and `RAHGameRegistry.register_game_tool` | Optional integer `api = 1` | Descriptor fields, schema rules, defaults, handler signatures, context methods and results in the [add-on guide](../skill/rah-addon-author/SKILL.md) |
| Shipped and overlay `rah_tools.cfg` | Optional integer `[rah] api = 1` | Group identity, target selection, generated argument and result conventions, pin validation and precedence |
| Project and shipped `adapter.cfg` | Required integer `[rah] api = 1` | Operation fields, routes, samples, inputs and verification rules |
| `rah.adapter.recording` JSON | Required numeric `rah_api` equal to 1 | Locators, steps, dialog handlers, expected outcomes, side effects and fixture blob references |

Unknown versions are refused. A reader must never reinterpret them as API 1.
New tools can use new names. Existing add-ons retain their API 1 contract.
This version does not pin Redot's own classes, editor layout, an add-on's
implementation, or the MCP and live protocols. Changed methods and UI controls
still require the drift checks. Reading an old recording grants no
permission to skip verification.

Run `python tools/rah_gates.py api unit addons adapters compat` after changing
the registration or adapter code. The default `api` and `adapters` gates use
the original 26.3 inputs in `tests/fixtures/api_1/`.

- `bindings.json` lists the 14 add-on methods and the registry signal captured
  from the pre-freeze extension API. New names are allowed. Existing argument
  order, types, defaults and method hashes must still match.
- `adapter_fixture/` holds the original adapter config and three samples. A
  separate sandbox loads them with no saved verification state, replays both
  routes and calls the tools. Verification must leave these files unchanged.

Keep these inputs unchanged when updating the writer. Add separate fixtures
for a new version and retain the API 1 checks.

### Comparing a new upstream release

Before changing the pin, build the candidate stock Redot editor separately with
the same platform, precision and modules as the pinned stock build. Keep both
existing stock and RAH binaries in place. Run the optional comparison with a
trusted candidate console executable.

```text
python tools/rah_gates.py --upstream-editor "<candidate stock console>" upstream
```

- `upstream-api` compares the two stock extension API dumps. New names and
  reordered declarations are allowed. Changed or removed entries require
  review, including enum values, inheritance, method hashes, ordered arguments
  and built-in layouts. A change can be intentional or covered by a compatibility
  binding. The separate `api` gate still requires exact stock parity on one release.
- `upstream-adapter` uses the pinned RAH sandbox to register and call a manifest
  tool and save a fresh API 1 recording. A fixture probe checks both manifest
  method signatures, resolves the saved input and button, and compares the bytes
  written in the pinned RAH and candidate stock editors. A changed dock parent
  fails the check even when the probe can recover the title through a wrapper.
  Review root discovery and control ownership before reusing recordings.

For a same-version control, supply the pinned stock console itself. Only that
control uses the add-on suite's known stock shutdown exceptions after the fixture
exits. A separate candidate must exit cleanly.

Both checks must pass for a clean comparison. Investigate failures before
upgrading. Stock cannot run the RAH registry or its full replay verifier.
After porting the patches and module, rerun the default gates and `compat`
against the new release, including the adapter recordings.

### Differential tests

`differential` needs the existing RAH build and the stock console editor under
`<work>/stock` for structural dumps; it never needs the reference build at gate time.
It runs up to four independent sandboxes at once, pins each case's settings in its
temporary fixture copy, and checks complete sandbox logs, including shutdown. Missing
stock, stale/incomplete goldens, uncovered differences, or failed exact restores fail
the gate. Raw saves, deterministic UIDs/IDs, line endings, per-label sidecars and hidden
files, undo history, and the current step-plan SHA-256 are checked. Reviewed procedure
differences live in `engine/expected_differences.cfg`; each entry must match an observed
difference during the full run. Delete diagnostics are compared to each case's reference
log (including order and duplicates); E19 is not globally allowlisted. The `log:` filename
prefix scopes E20 exclusively to reference-only cyclic-refusal leak lines in the two
cyclic cases. Shared fixture preparation pins identical plugin bytes on both sides. See
`tests/differential/README.md` for golden regeneration and comparison details.

### Export templates

The `parity` gate cold-exports the playtest fixture with `main.tscn` active.
Only `viewport.tscn` contains the `Preview` viewport. The export must leave
the tabs unchanged and report no editor diagnostics. The `mcp` gate reads
separate copies with an unsaved edit, checks both export refusals and undo,
and instantiates a broken copy to confirm the missing path still gets logged.

The `parity` gate (and any use of `project_export` or `game_run_template`) needs the
official export templates for the pinned release. They are never committed. Put the
downloaded `.tpz` outside this repository and set `tpz` and `sha512` in the `[templates]`
section of `tools/build.local.ini`. The gate verifies the hash, then installs only the
Windows templates into the *sandbox's* isolated user data, in
`export_templates/<version>` (for 26.3-stable: `26.3.stable`), after the sandbox has
started. Your own editor's user data is never touched: the installer accepts only the
`appdata` folder of a launcher session (the launcher writes a `rah-sandbox` marker next to
it), refuses any link or junction in the path, replaces an installed file whose bytes differ
from the verified archive, and publishes the whole set with one rename under a lock. The same
installation works for a sandbox you run yourself, once the launcher has started its session:

```sh
python tools/rah_templates.py install --user-data <sandbox APPDATA>
```

where `<sandbox APPDATA>` is `<data root>/workspaces/<project id>/<session>/user/appdata`
(`host_info.project.path` names the workspace; the user data is its sibling `user`
folder). Without the templates, `project_export` and `game_run_template` return
`templates_missing` with the expected folder name.

The `gpu` gate's crash-during-switch case uses a launcher test seam: with `--test-tools`, the
launcher environment variable `RAH_TEST_SWITCH_HOLD_MS` (milliseconds) delays performing a
pending mode switch so the gate can kill the sandbox inside that window. It has no effect
without `--test-tools`, and the gates are the only users.

The observer's negative self-tests briefly show tiny (8x8) windows, one of which also takes
the foreground, for about 70 ms each. Don't run the gate while typing into another window.

Run the Python helper tests without building:

```sh
python -m pytest tests/tools
```

## Optional compatibility gates

`python tools/rah_gates.py compat` runs all `tests/compat/*/spec.json` specs;
`python tools/rah_gates.py compat:joystick` runs one. These gates are outside
the default list. `cubism` remains an alias of `compat:cubism`, including all
original Cubism checks described below. No add-on repository is cloned, modified
or built by the gate itself.

Gate runs on one logon session are serialized by a named mutex (all checkouts and work
directories share it), because concurrent stock editors bind the same default editor
ports. A second run prints `waiting for another gate run to finish` and continues when
the first exits.

Inputs default to `<work>/compat/<id>/addon/<addon folder>`, where `<work>` is
`[paths] work` from the ignored `tools/build.local.ini`. Override an input with
`[compat] <id>.<input>` (for example `joystick.addon`, `cubism.addon` or
`cubism.model`). The addon override may name the container or the add-on folder
itself. Other inputs default to `<work>/compat/<id>/<input>/`. Keep machine paths
in the ignored local config only. Missing required files/directories produce
`not run: inputs missing` and a failed gate, never a skipped pass. The legacy
Cubism environment and `[cubism]` settings below remain fallbacks; an explicit
`[compat]` override takes precedence.

C++ extension inputs (Cubism, Orchestrator, the Git plugin, LimboAI, Spout,
Steam) are built with the binding source and commit each add-on pins. Never build them against Redot-Engine/redot-cpp or
godotengine/godot-cpp. Unmodified third-party inputs (Voxel Tools) use their release builds.

Each spec has a minimal `project/` with the plugin enabled and no add-on payload.
The gate copies inputs into disposable projects and never writes back to them.
The joystick pilot uses a **copy**, not a link, of
`<work>/compat/joystick/src/addons/cuedot-joystick` at
`<work>/compat/joystick/addon/cuedot-joystick`; refresh that copy after changes.
Its local `rah-tools` branch ships four pinned editor methods and three opt-in
game tools. It never signs in or opens a connection during these tests.

The four levels are:

1. **Loads:** stock editor import and game run, followed by a RAH sandbox with the
   same enabled plugin. Zero diagnostics are allowed before the fixture's exact
   exit marker. Only known stock shutdown patterns after the marker are reported
   as `STOCK-EXIT-26.3` notes. A post-marker access violation passes only when
   its complete symbolized backtrace matches an E21 signature in
   `engine/known_crashes.cfg`; a `[NOTE]` names that signature. Any tested add-on
   script or declared native-library frame fails immediately with sanitized
   frames. Unknown traces (including unsymbolized traces) require a clean
   fresh-copy rerun, at most two retries. Crashes before the exit marker fail.
   No crash classification excuses diagnostics outside the existing rules. The RAH
   editor's full startup-to-shutdown logs and launcher stderr must be clean.
2. **Data:** spec tier-0 calls create or edit add-on data, verify the transaction
   envelope and read back values. `handoff_prepare` must list each changed file.
   Identical structural dump scripts load the saved files in RAH and stock 26.3;
   their full JSON structures must match. Dumps instantiate scenes without
   entering their trees. Stock dumps use the same classifier and policy;
   unknown-crash retries use fresh copies.
3. **Tools:** every shipped editor tool appears in the spec and is called with
   checked results or an expected tool-error code. Read-only core readbacks
   (`resource_read`, `scene_read`, `property_list`, `node_get_property`) may follow a
   tool call to verify its effect and must carry an expectation. Stale, rejected and
   unpinned entries fail. Network, person, external-side-effect and secret tools
   must expect `denied`; the launcher denies all four capabilities. Core
   `game_run` still needs `external_process` to launch its instrumented child. An add-on with
   no agent operations supplies `no_operations_reason` and still checks its
   `addons_list` group. Cubism also runs its original supplemental assertions.
4. **Game:** a bounded offline `game_run` uses the add-on. An editor-only add-on
   instead gives a factual `no_runtime_surface` reason; the run still has to be clean with
   the add-on installed, and the result says it proved only that. Exit code, diagnostics
   and spec expectations must match, including every registered game tool and its
   timeline result or denial. No live-service behaviour is certified.

Spec format (see the two pilots for complete executable examples):

- `id`: spec folder name, lowercase letters/digits/underscores; `addon`: the
  payload's folder name; `group`: its manifest id.
- `inputs`: input-name objects with required relative `files` and optional
  `directories`. Optional `destination` copies a non-addon input into that relative
  project directory. Cubism's model setup additionally requires exactly one
  top-level `*.model3.json` and imports the native baseline before the RAH session.
- `loads`: exact `editor_marker` and `game_marker` strings. A test-only editor
  driver can quit stock after imports and leave the RAH sandbox running.
- `data`: `operations` entries `{tool, arguments, expect}` using tier-0 tools,
  plus `files` listing changed project-relative scene/resource files to hand off
  and compare. Each mutation requires an expected-value readback before the next
  mutation; only supported tier-0 data calls are allowed.
- `tools`: optional `overlay: {manifest: "<spec-relative cfg>", inventory: [{class, method}]}`
  requires a first-load notice, pages and checks the draft inventory, saves and pins
  the overlay with transaction checks, and verifies handoff and unchanged add-on bytes.
  Optional `refused_manifest` and positive `refused_count` check that an invalid-only
  save rejects every entry and leaves project files unchanged.
  `calls` entries `{tool, arguments, expect}` or
  `{tool, arguments, error: "denied"}`. For no operations use an empty list and a
  factual `no_operations_reason`. Optional `requires` asserts the exact declared
  capability set. `supplemental: "cubism"` retains the original
  pilot's schema/lifecycle/refusal/containment/revert suite.
- `game`: optional `mode` (`data` or `gpu`), `arguments` for `game_run` and `expect`
  for its structured result.
  Its expected `calls` cover every registered game tool. Optional `prints` checks
  exact output lines in order, independent of debugger batching.
- `adapters` (required): which of the add-on's editor buttons are recorded as
  verified adapters, or why none can be. Exactly one of:
  - `recordings`: a non-empty list of `adapters/<op>.json` files. The spec's `adapters/`
    folder must hold exactly these files and nothing else.
  - `no_recordings_reason`: a non-blank sentence, for an add-on with no editor control
    that can be recorded offline.

  Optional `not_recordable` lists controls left out, each `{control, reason}` with
  `reason` one of `network`, `person`, `secrets`, `external_process`, `no_editor_ui` or
  `binary_only`. No other key is allowed, and no value may hold a local path.
- `expect` objects match recursively as subsets; arrays require the exact length,
  order and recursively matching values, and scalar types/values are exact.
  Cubism's exact string token `$model` expands to its copied source resource path.
- A level that needs GPU mode may instead specify
  `{"deferred": "<specific GPU reason>", "requires": ["gpu"]}`.
  Loads cannot be deferred. A deferred level makes the run incomplete and failing.
  Other failures must be repaired, not deferred. Both
  pilots currently run all four levels; rendering and live-service certification
  remain outside this offline data-mode coverage.

Adapter recordings (`tests/compat/<id>/adapters/<op>.json`) are the inputs of
`addons_adapter_record`, written by hand for RAH's own tests. They never hold add-on
or model bytes:

- `format`: `"rah.compat.adapter"`; `api`: `1`; `group`: the spec's group; `op`: the
  file's name (`[a-z0-9_]`, with `<group>_<op>` at most 64 characters).
- `mode`: `golden` or `differential`. A `differential` recording has a `binding`, the
  generated tool the button is compared with; it must be a tool of the group that
  `tools.calls` covers. `manifest:<key>` is shorthand for `<group>_<key>`. A `golden`
  recording has no `binding`, routes to the button and needs `expect`, an outcome
  subset with any of `files`, `history`, `settings`, `log`, `dialogs_seen`,
  `undo_check` and `idempotent`.
- `steps` (1 to 64): `{action, target, ...}` as in `addons_adapter_record`. `action` is
  `press`, `menu`, `set`, `select` or `wait`; `target` is a locator
  `{root, class, path?, text?}` with no `@arg:` token; a `wait` step has no target and a
  `set` step needs `value`. The other step keys are `item`, `submit`, `index`, `text`,
  `column`, `frames`, `until`, `timeout_frames` and `timeout_s`.
- `roots`: optional aliases, `{"$name": {kind, class}}`, with `kind` one of `dock`,
  `bottom`, `main`, `inspector`, `container` or `tool_menu`. A step's `root` may name an
  alias; the gate finds the one root of that kind and class in the draft, then the one
  control matching the locator, and fails if either is missing or ambiguous.
  `lazy_roots` lists roots that exist only once the editor state is applied; a step in
  one needs an explicit `path`.
- `samples` (1 to 16): `{name, args?, fixtures?}`; a fixture is `{path, text}` with a
  `res://` path. Recordings carry text fixtures only.
- `dialogs`: handlers `{class, title?, text_contains?, owner?, max?, button?, path?,
  fields?}`.
- Optional `description`, `context` (`data` or `gpu`, the replay editor's mode), `base`
  (`project` or `minimal`), `isolation` (`reset` or `restart`), `timeout_s` (1 to 600),
  `route` (the expected route: `method` by default for `differential`, `button` for
  `golden`), `route_policy`, `inputs`, `arg_kinds`, `method_args`, `declared_read_only`,
  `equivalence_ignore`, `compare` and `editor_state` (`scenes`, `current`, `selection`,
  `edit`, `main_screen`, `files`).
- `requires`: the capabilities the operation is expected to need. A denied capability
  and `external_process` are not allowed.

The gate's `adapters` stage runs after the `tools` level and before the `game` level,
so the stages run in the order `loads`, `data`, `tools`, `adapters`, `game`. It pages
`addons_adapter_draft` (the
inventory must be complete, with nothing refused), then for each recording runs
`addons_adapter_record`, checks the route, the per-sample reports, the comparisons of a
`differential` recording and that the measured requirements equal `requires`, saves
with `addons_adapter_save` as a project adapter inside a checked transaction, checks
that the saved recordings hold no local path, started no child process and match
`expect`, and finally runs one `addons_adapter_verify` in which every op must be
`verified`. A failure is reported by a fixed code (for example `unknown_dialog`,
`native_dialog`, `ui_changed`, `timeout`, `not_addon_control`, `ambiguous_owner`), never
by server text. Before any editor starts, `load_spec` checks every recording against the
native rules: each step has a valid `action` (a `wait` step's `until` can only be
`idle`; `kind` and `control` are not step keys), `arg_kinds` values are `res_path`,
`node_address`, `scene_path` or `plain` and name declared `inputs`, `compare` values are
`bytes`, `normalized`, `exists` or `ignore`, a dialog `owner` is `addon` or
`stock_picker`, and a dialog field `path` is a non-empty relative path without `..`.
The summary line reads `adapters (<N> verified)` for a spec that replayed recordings and
`adapters: none` for one that only gave a `no_recordings_reason`.

Offline is a discipline, not a sandbox. Specs declare what each tool and recording
needs; the session denies `network`, `person`, `external_side_effects` and `secrets`,
and a recording may neither declare nor measure any of them or `external_process`. For
the network that is the whole guarantee: declared capabilities, no OS firewall. Child
processes are enforced by the OS where the launcher can: on Windows the replay sandbox
runs in a Job Object limited to one process (`ActiveProcessLimit = 1`) whenever
`external_process` is denied for it, so a button that starts a child process is refused
instead of measured afterwards. The compat session itself cannot deny `external_process`
because core `game_run` needs it for its instrumented child; there a recording that
starts one fails when the measured requirements are compared with the declared ones.

Run the Python helper regressions with
`python -m pytest tests/tools`. Skills for overlay users and add-on
authors are in `skill/rah-manifest/` and `skill/rah-addon-author/`.

### Unmodified Voxel Tools input

The 14th spec, `compat:voxel`, uses the upstream Godot release without a RAH port.
Download `GodotVoxelExtension.zip` from
[Zylann/godot_voxel v1.7x](https://github.com/Zylann/godot_voxel/releases/tag/v1.7x).
Verify the archive before extracting:

```powershell
(Get-FileHash "<download folder>/GodotVoxelExtension.zip" -Algorithm SHA256).Hash.ToLower()
```

The exact expected SHA-256 is
`600737572a5e25541ba6f503e842a3717ba19afafa5474510a6ceff995a1d2d8`.
Extract only the archive's `addons/zylann.voxel/` tree, unchanged, into
`<work>/compat/voxel/addon/zylann.voxel/`. Keep its `voxel.gdextension`, `.uid`,
`bin/`, `editor/icons/` and license. There is no `plugin.cfg` or shipped
`rah_tools.cfg`; do not add either. An input override is `[compat] voxel.addon`.
The gate copies this payload into disposable projects and verifies that the add-on's
bytes remain unchanged. Its reviewed test manifest lives outside the payload and is
saved through `addons_manifest_save` to
`res://rah/addons/zylann_voxel/rah_tools.cfg`, then pinned and called. The fallback id
normalizes the dot; the original folder is unchanged. All four levels run offline.
The Spout spec runs its game level in GPU mode; all levels remain offline.

## Optional Cubism gate

`python tools/rah_gates.py cubism` tests the native Cubism add-on with private,
locally supplied inputs. It is **outside the default gate list**. Missing inputs
produce `not run: inputs missing`, a failed gate and a nonzero exit; a missing
licensed fixture never counts as a pass.

Build Cubism from `<work>/compat/cubism/src` and copy its `demo/addons/gd_cubism`
payload to `<work>/compat/cubism/addon/gd_cubism`, matching the other add-ons.
Set `RAH_CUBISM_MODEL=<SDK>/Samples/Resources/Haru` or configure `[cubism] model`
in the ignored local build config. An add-on override is optional; legacy
`RAH_CUBISM_ADDON` and `[cubism] addon` settings remain supported. Environment values take
precedence. The addon folder must contain its Windows debug DLL, editor files,
`plugin.cfg`, `rah_plugin.gd` and `rah_tools.cfg`. The model folder must contain
exactly one top-level `*.model3.json` and all its dependencies. Use the current
RAH and stock 26.3 builds; the Cubism DLL retains its pinned 26.2 binding ABI.

The gate copies these inputs into a disposable project, imports and runs it in
stock headless with isolated user data, then launches RAH against the same
project and DLL bytes. It checks all four schemas, live plugin disable/re-enable
and tool-list notifications, malformed calls and rejected paths/options, read
containment (project bytes and parent directory listing), failed imports, non-default
import options, new and overwritten destinations, complete resource/sidecar
transactions and exact byte revert. The fixture uses a test-only script handler
to call the existing editor plugin API; no general write route is added.
The RAH session's full editor logs and launcher stderr are checked from startup
through shutdown with zero errors or warnings and no stock shutdown allowances.
Stock diagnostics must be absent before the orderly exit marker; only the
existing known stock shutdown patterns after that marker are reported as notes.
No SDK, model, Core library or built DLL belongs in the repository or fixture.

Known limits of the gate: the failed-import case stops before any output is
written, so rollback of a partly written import is not exercised; escaped symlink
targets are covered by the add-on's path checks but not by the gate; texture
serialization uses a sandbox-private temporary file that can remain after a crash
or a failed create/delete (it never touches the project); and unusual registry
changes (two add-ons sharing an id, or re-entrant enable/disable) are outside the
normal lifecycle test.
