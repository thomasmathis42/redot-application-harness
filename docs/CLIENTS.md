# Connecting an MCP client to RAH

RAH is an MCP server over stdio. Your client starts the launcher (`rah`) as a child
process. The launcher starts the RAH editor (the sandbox) and relays MCP to it.

This page covers the Windows launcher (`rah`). The Linux launcher isn't implemented yet.

## Headless plans without an editor

Use `tools/rah_run.py` for repeated tests on a **trusted, already playable**
project. It starts one player per plan using the bundled Redot executable,
the same timeline parser and physics sampler as `game_run`, and an in-process
debugger with no editor connection. It needs Python 3.10 or later, no desktop
input and no MCP session. A source checkout needs `--redot <RAH editor>`.
Use the regular launcher for imports, edits, interactive runs and exports.

From the package root, give it an existing, separate work directory and
one plan or an array of 1–32 plans on standard input. For example, save
this as `plan.json` outside the project.

```json
{"duration":1,"probes":[{"path":".:position:x","at":[0,0.5,1]}]}
```

```sh
python -B tools/rah_run.py --project example --work-root scratch --jobs 2 < plan.json
```

The player starts at the main scene. Plans support `duration` (default 5 seconds),
`fps` (default 60 render frames per second), `timeline`, `probes`, `until`,
`view_3d`, `physics_3d` and `motion_3d`. The project sets the physics rate.
Use `--jobs` from 1 (default) to 4 for independent copies in parallel.
Each plan has a 1 MiB input limit and a 16 MiB output limit. The player
timeout defaults to 45 wall seconds and can be set with `--timeout` up to 900.

In offline `rah_run.py` and `rah_check.py` timelines, give each input
either `t` in seconds or `tick` as a zero-based integer. At 60 physics Hz
this holds the project's `east` action from tick 12 through tick 29.

```json
{"duration":1,"timeline":[{"tick":12,"action":"east"},{"t":0.5,"action":"east","pressed":false}]}
```

The runner uses `physics/common/physics_ticks_per_second` in `project.godot`
and `override.cfg` (default 60 Hz). Changing render `fps` leaves ticks alone.
Use seconds for feature-specific physics overrides and MCP `game_run`.
Tick replays require the same rate as the original report. A different
rate reported by the player invalidates the result. Durations, probe
schedules and expectation times remain in seconds.

Both commands check JSON, plan fields, probe schedules and input events across the whole
batch before launching a player. A bad timeline rejects the batch with
the plan and event index. Keep events in time order. A one-second run at
60 Hz accepts inputs on ticks 0 through 59. A release at 1 second rounds
to tick 60, which is available for a final probe only. Extend the run to
include that input or release earlier. The player still validates names,
property resolution and project-specific behavior.

Read one JSON result or an array in input order. Check `ok`, `ended_by`,
`errors`, `warnings` and any `console_errors` or `console_warnings`. A clean
early exit is distinct from reaching the duration. Inspect probe values to
decide whether the game met the objective. A rejected plan, a script error,
an incomplete exchange, truncation or a nonzero exit fails the command.
`timing_ns.prepare` measures setup and copying. `timing_ns.player` measures
process startup through exit. For parallel batches measure wall time around
the command, since the player intervals overlap.

For a timing rejection, inspect `error.details` (the MCP error's `details`
block for `game_run`). Use `argument`, `reason` and `guidance` to locate the
field and correct it. When `reason` is `unordered`, check all the event indices
in `unordered_indices` before retrying. Equal times keep their original order.
The list includes up to 32 indices and `unordered_count` gives the total.

The runner copies the project including any existing imports, skipping
`.git` and `.rah_run`. Links and reparse points are refused. Keep source
and import data stable while it runs. Copies and per-player environment
directories are temporary. **This is not a security sandbox.** Project code
and native extensions run with the caller's permissions. The editor launcher's
process and access restrictions do not apply. Use external isolation if needed.

For faster iteration on a trusted project, add `--persistent` to either
`rah_run.py` or `rah_check.py`. A compatible batch of action timelines and
scalar probes at one frame rate shares one headless player and one project
copy. Each plan starts the scene again. The runner retries the batch in
separate players if it cannot confirm a clean, complete exchange. Use
`batch_index` and `batch_size` on runner results or `batched_cases` in a
check report to see when reuse succeeded. Shared timings are averages.
The batch timeout scales with the number of plans. The runner falls back
to fresh players for autoloads, mismatched physics and render rates,
detected static script state or timer use, and several other cases where
resetting the scene alone could change the result.

Process state can outlive the scene, including static variables, engine
frame counters, cached resources and files saved by the game. In a batch,
the scene enters an already running tree, so it can miss startup signals
such as the root window becoming ready. Use the
default fresh players for projects that depend on startup state and to
confirm a fix before release.

## Automatic headless checks

For a trusted, already playable project, start with one command. Use an
existing scratch directory separate from both projects. The same isolation
limits, Python version and executable selection as the headless runner apply.

```sh
python -B tools/rah_check.py --project example --work-root scratch --jobs 4
```

The player inspects the main scene after startup. It discovers project input
actions, public scalar GDScript fields without getters, positions of scripted
spatial nodes and label text. The scan covers up to 256 nodes, 64 actions and
64 probe paths. Check `catalog_truncated`, `actions` and `paths` for coverage.
To inspect the catalog alone, use `{"discover":true,"duration":0.1}` in
`rah_run.py`. The scan skips other viewports and unstable generated node names.

The checker runs up to 16 two-second cases by default. Set `--limit` from
1 to 32. Cases include idle, single actions, directional pairs, repeated
presses and pause sequences when the actions suggest them. Actions named
for quitting or exiting are skipped. By default each case gets its own player. If an automatic
probe disappears, the checker retries once without that node's probes and
reports the coverage loss. In reference mode this requires the same missing
probe on both sides. Explicit plans always stay strict.
The report groups findings by case. For a case without expectations, pass
its `replay` object to `rah_run.py`. To replay an expectation, use
`rah_check.py` with the same project and work root and add
`--verify --retest failed.json --case plan-0`, substituting the saved report
and case name. Runtime errors and incomplete data fail the check.
Warnings are advisory. For example, combined movement at least 30% faster
than either of two similar perpendicular inputs may be intentional. A matched
pause test can also flag a tap that changes state only after play resumes.

For a regression check, use a known-good copy with the same input names,
scene paths and physics tick rate. Discovery uses that copy so a missing
action or property in the candidate cannot silently remove it from the test.

```sh
python -B tools/rah_check.py --project candidate --reference good --work-root scratch --jobs 4
```

The two projects get identical plans. A difference reports the first
sampled frame for each affected property, the expected and actual values
and a script path from the reference when available. Numeric comparisons
use absolute tolerance (`--tolerance`, default 0.00001). A failed reference
or one without usable samples cannot establish agreement. Differences can
also reflect intentional edits or randomness. Check the replay before
assigning a cause. `difference_cases` counts cases with differing observations.
These count toward `error_cases` even when the game ran successfully. For
example, changing two collision layers together may preserve gameplay while
changing a sampled layer number. The command exits with 1 for error findings and 0 for
completed checks with only warnings or no findings.

For a faster edit loop, save the report and rerun its findings.

```sh
python -B tools/rah_check.py --project example --work-root scratch --persistent --adaptive > check.json
python -B tools/rah_check.py --project example --work-root scratch --persistent --retest check.json --case idle
```

`--adaptive` starts with idle, individual inputs, one directional pair and
available pause controls. It uses movement interruptions and changes from
idle to try new routes, offsets, interactions and return trips within the
case limit. After an apparent pickup or other delayed change it can try
the same interaction at different distances in separate runs. If an
earlier route was blocked, it tries approaching that way again after the
change. This can expose an interaction that succeeds too far away.

The checker also looks for untried combinations such as opposing directions
and boosting against a blocked direction. It reads attached GDScript for
simple comparisons such as `depth >= 95` and `abs(depth - 41) <= 6`.
When idle and single inputs show steady movement along one clear axis,
it projects up to six seconds ahead. It can stop at the edge, visit an
earlier switch on the return trip, try an interaction again and restart.
When a switch precedes a goal, one route taps the switch for a single
physics tick and continues to the goal. A separate route starts fresh
and holds the switch for two ticks near its center. This keeps a repeated
toggle from undoing the change before the goal. Spare cases try neighboring
ticks independently so an earlier press cannot consume the item. These trips take up to
30 seconds each. Acceleration, obstacles and ambiguous or indirect checks
can leave ranges untested.

In an adaptive check report, `coverage.scheduled` lists the chosen follow-ups
and `coverage.deferred` lists alternatives left out of the budget. For each
selected range, `nearest_edge_error` is the smallest observed distance to
either edge in game units. Zero means an exact sample and null means no
usable sample. For an interaction this uses the frame just before a press.
The `inside` and `outside` flags refer to strict distances on either side.
These observations describe input coverage. They cannot confirm that a
particular branch executed or that the interaction succeeded.
Independent holds use a case each. Check the deferred list for displaced
routes such as a restart after timeout. Increase `--limit` up to 32 to
schedule more of them.

Other movement tests take up to four seconds. With a restart, retry or replay
action and a visible countdown of over two and up to 30 seconds, the
checker can also change state, wait for the estimated timeout and restart.
This case takes up to 31 seconds of simulated time. It samples both sides
of the restart so a learned check can catch stale inventory or a clock
that resets incorrectly. The checker estimates expiry from the longest
recognized clock ticking down at one second per second or one tick per
physics frame. Check the replay
to confirm the game actually reached a result and accepted the restart.

With a reference, only its scripts and observations choose the routes
and supply the range measurements. Both
copies then get the same inputs and samples. See `adaptive_cases` for the
number of new routes. Use a reference or learned rules to detect silent
gameplay differences. The generated inputs alone cannot establish which
outcome is correct.

`--retest` skips discovery. It reruns cases with errors or warnings and
includes the controls needed to check them. Use `--case NAME` one or more
times to select specific cases instead, including clean ones. A clean
report requires an explicit selection. Keep the same `--reference` and
`--tolerance` settings. Retests require the original probes, including
any dropped during an automatic retry. A passing subset only covers
those cases. Run the full check again after changing the input map,
scene paths or observable fields.

Use `--plans-only` to emit a JSON array and `--plans plans.json` to reuse
an array of 1 to 32 plans, including longer hand-authored routes. Without
a reference the checker can flag runtime failures and suspect motion, but
it cannot infer scoring rules or victory conditions. A clean run covers
only the tested inputs, times and observed properties.

### Diagnose and verify a repair

**Deep** is the default terminal report for a single check. It prints
detailed Markdown and saves replayable JSON in the work root. Use `--deep`
to request the same output through a pipe. Keep the evidence file private
because it contains project inputs and observations.

```sh
python -B tools/rah_check.py --project candidate --work-root scratch --persistent --verify --plans rules.json
python -B tools/rah_check.py --report scratch/rah-check-EXAMPLE.json --project candidate
```

Replace the example filename with the one printed after the live report.
`--report` reads the saved evidence without starting a player. It shows input
timing, related findings, affected groups and possible writers. Explicit
rules supply earlier observations and passing values on the same frame.
Reference comparisons without rules can include sampled numeric and
boolean values for context. These observations carry no pass verdict.
The optional `--project` adds partial code excerpts and possible callers
only when the indexed project text still matches. For a function called
in a condition, Deep can show a nearby check or return statement from a
single matching definition. These name matches do not prove which code
ran. Older reports without a source fingerprint still show the
recorded evidence.

A live Deep check automatically uses adaptive discovery within the
case limit. With explicit plans, retests or repairs it respects the
requested cases. Reading a saved report never schedules new cases.

For automation, redirected output defaults to JSON. Use `--json` in a
terminal to obtain the same data. Add `--adaptive` for adaptive discovery with JSON output. For a
compact text view with group IDs, use `--brief` or `diagnosis.brief`.
When timing is available,
action presses use physics ticks and show their length up to the observation.
Values come from the recorded comparison. A possible writer is a place to
inspect. A single cause can produce several leads and one lead can include
independent problems.

Keep the full JSON for replay. `diagnosis.causes` lists the underlying
group IDs, representative finding, suggested sites and rationale. The checker
looks for recurring numeric edits in matching text fields, display values
that mirror state changes, and related changes with a common input handler.
It keeps the original findings, verdicts and `--group` selections intact.
Use a group ID such as `g2` for a retest. Cause IDs are local to one report.
For a Markdown handoff, take `diagnosis.submission` from the same JSON.
It gives the verdict, scope, one example per suggested cause, affected
case counts, input timing and possible writers. Keep the full JSON for
all findings and retests. To emit only Markdown on the initial run use
`--submission` in place of `--brief`.

All report formats keep the check's exit code. Argument and discovery
failures still return JSON. Learning, plan generation and watch mode use
their existing JSON formats and cannot be combined with text options.

Read `diagnosis.text` for one line per group, with the first
observation, related changes, recent inputs and possible source locations
when available. `affected_cases` lists the scenarios with findings.
Check the original case evidence before acting on a suggested cause.

For automatic feedback, start a bounded check on a trusted working copy
before editing. Use [learned rules](#learn-regression-rules-from-a-trusted-project)
or plans with explicit expectations. Keep the rules, scratch directory and
any captured output outside the project.

```sh
python -B tools/rah_check.py --project candidate --work-root scratch --persistent --verify --plans rules.json --watch 120
```

The checker emits one JSON object per line, starting with the full check.
It exits immediately on success. After a failure it waits up to 120 seconds
for edits, looking for stable changes to file names, sizes, modification
times or file identities. Save normally without preserving timestamps.
The wait accepts 1 to 900 seconds. A batch already running may finish
after the deadline, subject to the usual player timeout. An expired wait
ends with `watch_timeout` and exit code 1.

After each settled save, `focused_cases` run first. These include the
original failures, inconclusive cases and any regressions seen during the
watch. If any still fail, the report lists skipped cases in `not_rerun`.
Once those checks pass, the checker runs all remaining cases on the same
edit. It discards results if it sees a change during replay. The original
expectations stay frozen throughout.

For a single replay after editing, pass one complete failing report saved
from `--verify --plans`. Use the same tolerance and a trusted report.

```sh
python -B tools/rah_check.py --project candidate --work-root scratch --persistent --repair failed.json
```

Use `repair.text` for the summary and `repair.evidence` for representative
observations matched by case name and rule index. The lists `fixed`,
`remaining`, `regressions`, `untested` and `inconclusive` count cases.
Only a complete passing suite with comparable before and after observations
can set `repair.verified` and make `--repair` exit 0. Watch mode exits 0
when the current suite passes. If the initial run lacked usable samples,
the current suite can pass while the repair remains unverified.

### Investigate and rerun a group

The report includes `groups`. Each group suggests a shared cause for
repeated differences or changes that first appeared together. Read `first`
for a representative case, frame and values. `count` counts findings, and
`members` maps case names to zero-based indexes in their original `findings`
lists. One defect can produce several groups. Unrelated properties can also
change on the same tick. The original findings and verdicts stay intact.

Check `sites` for likely GDScript writers with a project-relative script,
function and line. A writer can be downstream of the defect. Follow its
inputs before editing. Static lookup can miss dynamic calls and native
code, and an empty list means there was no suitable hint.
When the most recent action press before the sample has a unique literal
check in the indexed scene scripts, `input_handler` points to that check.
It offers another place to look when the writer receives the wrong input.
Neither hint proves that the reported code ran.

For a learned suite, save the full failing report. After an edit, use an ID
from that report to repeat the affected scenarios and their controls.

```sh
python -B tools/rah_check.py --project candidate --work-root scratch --persistent --verify --plans rules.json > failed.json
python -B tools/rah_check.py --project candidate --work-root scratch --persistent --verify --retest failed.json --group g1
```

Repeat `--group` to combine groups. Each case runs once in its original
order with the original expectations. IDs belong to the saved report and
can change on the next run. Use either `--group` or `--case`. Retest
reports list omitted cases under `not_rerun`, including earlier omissions
in a chain of retests. A targeted `ok` applies only to the selected cases.
Run the original full suite before accepting the repair.

### Learn regression rules from a trusted project

When a known-good project is available, record its behavior once and reuse
the checks after edits. Keep the output and scratch directory outside both
projects. Check the first command's exit status before using its output.

```sh
python -B tools/rah_check.py --project good --work-root scratch --adaptive --learn > rules.json
python -B tools/rah_check.py --project candidate --work-root scratch --verify --plans rules.json --jobs 4
```

Replace `--adaptive` with `--plans inputs.json` for your own routes.
For each plan without `probes`, the checker discovers properties and
samples at nine evenly spaced times, including the start and end.
Supply explicit probes for short events, autoloads or other specific checks.
Existing `expect` rules are refused. Learning takes a single project and
cannot be combined with `--verify`, `--reference`, `--retest` or `--plans-only`.

The checker replays the selected inputs twice and emits a JSON array of
plans with up to 128 equality checks each. It prioritizes state changes
and final values. A property that disagrees between recordings is omitted.
Use the same numeric `--tolerance` for recording and replay. Only stable
scalar observations are eligible. Incomplete runs, missing evidence or
a plan with no usable observation stop generation. Review the values for
relevance and sensitive game data before sharing them. Two runs can agree
on a bug. Keep independent checks for intended behavior such as a win.

### Checking gameplay rules

Add `expect` to a plan for `rah_check.py --plans` when you know the rule.
The checker schedules the observations and checks them without a reference
project. For example, save this array as `rules.json` for the playtest fixture.

```json
[
  {
    "duration": 2,
    "timeline": [
      {"t": 0, "action": "move_right", "pressed": true},
      {"t": 1.8, "action": "move_right", "pressed": false}
    ],
    "expect": [
      {"at": 0.5, "path": "Player:position:x", "op": "gt", "value": 90},
      {"at": 1.9, "path": "GameState.result", "op": "eq", "value": "win"}
    ]
  }
]
```

```sh
python -B tools/rah_check.py --project tests/fixtures/playtest --work-root scratch --redot "$RAH_EDITOR" --verify --plans rules.json
```

Set `RAH_EDITOR` to the matching RAH editor executable for this source checkout.
`expect` belongs to the checker. For MCP `game_run`, use `probes` and compare
the returned samples yourself.

Use `--verify` with `--plans` or `--retest` to require an explicit rule for
every selected case. The checker rejects a batch with a missing rule before
launching the player. It returns an `error` and exits with 1. Duplicate JSON
keys are also rejected. Omit `--verify` for discovery or `--plans-only`.

Read `verification` for the totals and `cases[].verification` for each verdict.

| Verdict | How to interpret it |
| --- | --- |
| `verified` | All explicit rules passed. Review any warnings in `findings`. |
| `mismatch` | A value broke a rule or samples differed from a trusted reference. Check the inputs before assigning a cause. |
| `inconclusive` | A failed run, missing evidence or an invalid comparison prevents a verdict, even if another rule failed. |
| `unchecked` | The case ran cleanly without explicit rules. This includes a matching reference alone. |

With `--verify`, exit code 0 requires every case to be verified. Without it,
`ok` can be true for unchecked cases. Neither mode tests behavior outside
the specified observations.

Schedule the last input **before** the final physics frame. For a release at
0.8 seconds in a 60 Hz project, use a duration of at least 0.817 seconds.
Observations can include the final frame. Times round to the nearest physics
tick. Each plan accepts 1 to 128 rules. Rules share probes with explicit
sample times. A repeating probe needs a separate slot for the same path.
The player allows 128 probe slots per plan.

- Use `eq` or `ne` for a number, string, boolean or null. Numeric equality
  uses `--tolerance`. A null expectation checks whether an observed value is
  null. Otherwise a type mismatch fails even for `ne`.
- Use `lt`, `le`, `gt` or `ge` for numeric bounds and `contains` for a
  nonempty, case-sensitive substring. Missing evidence never satisfies a rule.
- Read `expectation_results` in request order. Each entry gives the frame,
  status and, when available, the observed value. Displayed strings may be
  shortened. A `type`, `redacted` or `missing` result means the observation
  could not support the requested comparison.
- A rejected or failed run reports `invalid_run` for its rules. Check
  `ok` and the case findings before interpreting `expectation_failures`.
  A run that never executed can have zero comparisons fail. The command
  exits with 1 for a rejected run or a failed rule. Save the report and
  use `--retest` to repeat the same inputs and expectations after repairs.

## What you need

- `<rah launcher>`: the `rah` executable.
- `<RAH editor>`: the RAH editor build of Redot, from the same release the launcher
  targets. The launcher's `rah version` prints that release. The launcher refuses an
  editor that runs in self-contained mode (an `_sc_` file next to it), because such an
  editor ignores the isolated user data.
- `<project folder>`: a Redot project (it has a `project.godot`).

## Local updates on Windows

The optional local channel keeps one stdio connection while replacing the
launcher and editor together. It needs trusted Python 3.11 or newer and a
channel created by the local packager. For a fixed portable installation,
use [the normal command](#the-command).

Register the Python executable once. Use these arguments, replacing the
placeholders locally.

```json
["-I", "-B", "<channel>/rah_channel.py", "--project", "<channel>/example",
 "--session", "example"]
```

For an existing session retain the original project path, session ID and
data root. Changing the source path selects a different workspace. Keep the
source folder available between upgrades. Keep both template options for
checked delivery. The channel selects the editor. It deliberately rejects
`--fresh` and `--redot`. Use an explicit projects catalog outside the release folders.

An existing connection keeps its original project aliases. If the
`--projects` file changes or becomes unreadable, the supervisor defers
live updates. This includes whitespace changes and edits that keep an
alias but point it at a different folder. Restore the original bytes
to resume updates, or reconnect to load the new catalog. Keep project
folders and links stable too. The supervisor checks the catalog bytes
only. To revoke an alias, close sessions that already loaded it.

Close any writer before connecting. Windows may temporarily refuse
edits to the catalog during startup and replacement. If another program
already has it open for writing, a new connection can fail and an
existing one will defer the update until the file is available again.

After publishing, make a standalone `host_info` or `tools/list` request.
The supervisor waits for an idle connection and checks the editor's dirty
history and outstanding jobs. Save edits and fetch job results first.
Return to the initial project and original mode and disable active add-on
groups. A session with new private aliases needs a fresh connection to
adopt an update. Reopen those projects by their original aliases.
Saved files and transaction history survive. Open tabs, undo history and
transient handles do not. No client edit is replayed.

The supervisor checks editor readiness before hashing the new and fallback
releases and again just before shutdown. If an edit becomes unsaved during
verification, discovery stays with the running editor. Save the edit and
repeat discovery to retry.

A running editor checks unsaved script and shader text
alongside undo history. The final upgrade check also asks each editor
plugin about unsaved changes for named open scenes and the project.
An ordinary `host_info` call does not run project hooks, so a plugin can
still defer an update when `upgrade_ready` is true. Save or discard the
plugin's changes and check for diagnostics before retrying discovery.
Save work before disconnecting or switching projects or modes. These
actions do not ask project plugins for permission to close.

On the final check, a ready editor holds its current frame until the
launcher requests shutdown or forwards another call. This keeps plugins
from running another frame between readiness and shutdown. A refused
upgrade resumes the session through the original discovery call. If an
older fallback editor cannot hold the frame, reconnect for the update.
The supervisor discards a reply past its 30-second deadline. The editor
resumes independently after 45 seconds if the supervisor stalls.
For diagnostics from workers or shutdown callbacks, check the old log.

After startup the supervisor checks initialization, the running module
digest, session identity and tool discovery.
The `host_info.tool_count` total includes registered tools in disabled
add-ons. The supervisor checks that `tools/list` omits those tools and
includes every tool from enabled add-ons.
If the editor returns an error or takes more than 30 seconds to answer
a pre-upgrade check, the supervisor defers the update and forwards
discovery to the current launcher. After a timeout it waits for the
late reply before trying another upgrade check.
One-time add-on notices collected by private checks
arrive as `notifications/message` with a `params.data.notices` array.
The supervisor sends startup notices after the client initializes.

Listen for `notifications/message` with a `params.data.late_log` array
as well. These are delayed editor warnings and errors collected by a
private `host_info` check. Keep the entries in order across batches of
up to 64. A check that times out can still report them when its reply
arrives. A replacement editor can report its own startup diagnostics
before `notifications/tools/list_changed`. Only accepted editors send
these notifications. Public tool replies still carry their own
`_meta["rah/late_log"]`. An editor restart clears the in-memory log,
so retain the notifications if you need them for later diagnosis.
For warnings that arise after the last check, consult the previous
editor's `sandbox-<n>.log` on disk.

On a new connection, the supervisor also reports buttons the accepted
editor still marks `hung` because of an interrupted call. Each affected
operation gets one `adapter_hung` notice at startup, even if a rejected
editor already consumed the original warning. The reminder can recur
on later connections until verification records a new verdict. A failed
verification can end the reminder while the button stays disabled.
Check `transaction_list` for partial changes and wait for
`addons_adapter_verify` to succeed before repeating the action. Check
`addons_list` even if there was no warning. A different recording or
an older editor may lack the saved interruption reason.
A bad release leaves the current child running or restarts its predecessor.
Inspect warning notifications and compare `host_info.build_id` with the module
digest in `build.json`. On replacement the client receives
`notifications/tools/list_changed`. Clients that cache schemas must refresh
their catalog before using new arguments. Changes to the Python supervisor
itself take effect on the next connection.

If the launcher stops unexpectedly, the supervisor ends the connection
even when the client is still waiting for a reply. It reports `-32603`
for unanswered requests. An **unknown outcome** means a write may have
reached disk. Reconnect with the same project, session and data root,
then inspect the workspace and `transaction_list` before retrying.
If the error says the request was never forwarded, you can send it again
after reconnecting. The supervisor never retries a call for you.

Only use a channel controlled by the local operator. Anyone who can replace the channel or its supervisor can run code
with the operator's permissions. Rollback
restores the software. It does not undo changes from trusted project code.

## The command

```
<rah launcher> serve --project <project folder> --redot <RAH editor> [options]
```

| Option | Meaning |
|---|---|
| `--project <dir>` | The project to work on. The launcher copies it and never changes it. Required. |
| `--projects <file>` | Trusted alias catalog. Defaults to `rah-projects.json` beside the launcher if present. |
| `--redot <executable>` | The RAH editor build. Required. |
| `--mode <data\|gpu>` | Sandbox mode. `data` (headless, default) or `gpu` (hidden window, real renderer, muted audio, no taskbar button). |
| `--allow-mode-switch` | Automatically restart the sandbox in GPU mode when a GPU-only tool is called from data mode. |
| `--session <id>` | Name a session, or reopen an earlier one and its workspace. Letters, digits, `-` and `_` only. Default: a new id each run. |
| `--fresh` | Copy the project again even if the workspace exists. Work in the old workspace is lost. |
| `--deny <capabilities>` | Deny a comma-separated set of tool capabilities (for example `network,person,external_side_effects,secrets`). |
| `--data-root <dir>` | Where workspaces and logs live. Default: the user's local app data folder, in a folder named `rah`. |
| `--startup-timeout <s>` | How long to wait for the editor to start listening. Default 600. |
| `--call-timeout <s>` | Restart the sandbox if a tool call goes unanswered for this many seconds. Default 1800. |

Other commands:

- `<rah launcher> version` prints the launcher version and the Redot release it targets.
- `<rah launcher> clean [--older-than <days>] [--dry-run] [--force] [--data-root <dir>]` removes idle workspaces (default 30 days), protecting workspaces with pending or unhanded-off transactions unless `--force` is given.

To hand workspace changes back to the person's editor, enable the bridge add-on described in [BRIDGE.md](BRIDGE.md).
With the bridge add-on (0.4.0 or later) enabled in a RAH editor, the agent's `live_status` and `live_call` tools can also edit the scene that editor has open, one undo step per call and never saved; stock Redot answers `unsupported` and handoff stays the way in. The launcher needs no option for it: live calls travel from the sandbox to the bridge, never through the MCP client. See the "Live mode" section of [BRIDGE.md](BRIDGE.md).

Use absolute paths for `--project`, `--redot` and `--data-root`. Many clients start
servers from a working directory you do not control.

## Creating a project

Call `project_create` with `{"project":"demo"}` and refresh the tool list. The
launcher starts an empty project with the compatibility renderer. Names use
1-48 lowercase ASCII letters, digits, underscores and dashes, starting with a
letter. Configured aliases and `initial` are reserved. No host path is accepted.
The same rules for pending jobs and edits apply as for switching projects.

Use `project_switch` to return to a created project on the same connection.
After reconnecting, call `project_create` again with the same alias, session,
startup project and data root to resume it. This is session data, subject to
`rah clean`. There is no original project for bridge handoff. Use project_snapshot and
project_materialize before cleanup to keep an independent source folder.

The portable launcher accepts `--template-config <ini> --template-python <exe>`
together. Use a trusted Python 3.11+ executable and the private template
configuration described in the local installation guide. The installer checks
the archive and isolated destination on every project launch. A failed install
blocks that launch. Neither input can be supplied over MCP.

## Batch assembly

For a blank project, write scripts and import assets first. Create dependent
resources in one `resource_create_many` call, listing each dependency before
its users. Use one `scene_build` per new scene. Build child scenes first and
reference them with `instance` in their parent. Set the main scene and window
options together with `settings_set_many`. The [guide](../skill/guide.md#building-in-batches)
includes the request shapes, limits and examples.

Each call runs through the sandbox write pipeline once. A rejected resource
batch rolls back earlier saves in that call. Scene construction uses a private
tree and leaves open tabs alone. Settings are checked before saving and restored
in memory on rejection. To undo a completed batch, use `transaction_revert`
with its transaction id. Restart after reverting project settings.

## Delivering a project on Windows

The launcher accepts `--delivery-root <folder>`. Choose a dedicated output
folder outside the source projects and managed sessions. The default is
`deliveries` under the launcher data root. A client can name a new child of
this folder. It cannot choose a parent path or replace an existing file.
Published output survives session cleanup. Removing deliveries is a separate
operator action.

1. Save edits and collect jobs. Call `project_snapshot {}` and retain the
   returned `snapshot` hash. The snapshot lives in this project's session
   until reset or cleanup. Repeating an unchanged snapshot reuses the copy.
2. Use `project_materialize {"snapshot":"<hash>","name":"My Game"}` to save
   a project ready to open. Use `project_package` with the same arguments
   to create `My Game.zip` with project.godot at the archive root.
3. After project_export, pass `{"export_id":"<id>","name":"Release"}` to
   project_package for a playable ZIP. To copy loose files, pass
   `{"artifact_id":"<id>","name":"Build"}` to artifact_collect. It accepts
   export_id, a game_run run_id with screenshots, or an adapter recording
   staging ID. Collect these before switching or restarting the editor.
   Adapter output contains the recorded samples without staging blobs.

Only project_snapshot works with external_side_effects denied. All four tools
check hashes and refuse links. Destinations are staged and published only
after verification. Deliveries are outside editor undo and transaction revert.
The returned files map lists relative paths and SHA-256 values. The ZIP response
adds the archive's SHA-256. Review content before sharing. The filename filter
skips editor caches, version control folders, common credential files and
signing keys. It cannot find secrets embedded in scripts or exported packs.
See the bundled manual for size limits.

## Switching projects

The launcher reads its catalog once at startup. Keep this UTF-8 JSON file in a
trusted location outside the project. Use an explicit `--projects` file for
clients that should have different access. An empty object limits access to existing
source trees to the startup project. Every listed project can run code as your user.

```json
{"game":"../my-game","demo":"../other-game"}
```

Folders are absolute or relative to the catalog. Each should contain
`project.godot`. Aliases are case-sensitive and use ASCII letters, digits,
underscores and dashes. The launcher reserves `initial` for `--project`.

1. Read `host_info.project_alias` and `host_info.projects`. Save or discard
   unsaved edits and fetch outstanding job results.
2. Call `project_switch` with `{"project":"game"}`. Wait for the result
   before sending new work. The launcher starts the new sandbox and checks
   its identity before retiring the old one. Allow time for initial imports.
3. Check the returned host information and refresh `tools/list`. A successful
   change emits `notifications/tools/list_changed`. Selecting the current
   alias keeps the same editor. Use `{"project":"initial"}` to return.

The connection keeps its session name, mode and capability restrictions.
Each project has separate files, transactions, user data and bridge identity.
Returning resumes saved work, including edits awaiting handoff. `--fresh`
applies only at startup. Editor undo history, job handles and add-on group
selections reset when the editor changes. An unavailable folder, a locked
session or a failed startup leaves the current project connected.

## Generic configuration

Most clients take a JSON file with an `mcpServers` object:

```json
{
  "mcpServers": {
    "rah": {
      "command": "<rah launcher>",
      "args": [
        "serve",
        "--project", "<project folder>",
        "--redot", "<RAH editor>"
      ]
    }
  }
}
```

Notes:

- Replace the three placeholders with real paths on your machine. In JSON, write each
  backslash as `\\`, or use forward slashes.
- To keep work between runs, add `"--session", "<session id>"` to `args`.
- Some clients use a different top-level key than `mcpServers`, or a `type` field such as
  `"type": "stdio"`. Check your client's documentation. The command and arguments are
  the same.
- Do not put anything in `env` for RAH. The launcher sets the sandbox's environment itself.

## Clients that add stdio servers from the command line

Put the launcher command after `--`, so the client does not read RAH's options as its
own.

Claude Code:

```
claude mcp add rah -- <rah launcher> serve --project <project folder> --redot <RAH editor>
```

Codex CLI:

```
codex mcp add rah -- <rah launcher> serve --project <project folder> --redot <RAH editor>
```

For other clients, add a stdio server with the same command and arguments.

## First start

The first start of a session copies the project and imports it, so it can take a while on
a large project. The launcher waits up to `--startup-timeout` seconds for the editor.
`tools/list` and `tools/call` wait for the editor to be ready (up to 600 seconds).
If your client has its own connection or tool-call timeout, raise it to match.

To check the connection, run `tools/list` and call `host_info`. `ready` should be `true`.

## stdout and stderr

- **stdout** carries only MCP messages, one JSON object per line. Nothing else is
  written there, so a client can read it directly.
- **stderr** carries the launcher's own log lines, each starting with `[rah]`. Most
  clients show it as server log output.

The sandbox's own output does not go to either. It goes to a log file.

## Where session logs live

```
<data root>/workspaces/<project id>/<session>/logs
```

By default `<data root>` is the folder named `rah` inside the user's local app data
folder. `<project id>` is a stable hash of the project's location, so every session of one
project is under the same folder.

In that folder:

- `launcher.log`: the launcher's log lines (also sent to stderr).
- `sandbox-<n>.log` records one sandbox's stdout and stderr. Numbering starts at 1
  in each project's session folder and continues after the highest existing
  number when you restart, switch back or use `--fresh`. Match the filename
  in `launcher.log` to the sandbox generation, which starts over in each
  launcher process.

- `replay-<n>.log` records one adapter replay editor's stdout and stderr.
  Replay numbers follow the same rule in their own sequence. Match the
  filename in `launcher.log` to the replay request and run. Several samples
  can share one editor and log.

Back up important logs before upgrading or rolling back. Both series grow as
long as the session stays in use. Archive or remove old logs while the
session is closed to reclaim space.

Next to `logs` are `project` (the workspace copy) and `user` (the sandbox's isolated user
data).

## Troubleshooting

| Symptom | Check |
|---|---|
| Client says the server exited at once | stderr, then `launcher.log`. Common causes: no `project.godot` in `--project`, the editor path is wrong, an `_sc_` file next to the editor, a bad session id. |
| "the sandbox did not start" | The newest `sandbox-<n>.log`. |
| "this session is already in use by another launcher" | Disconnect the other client or use a different session name. Each named workspace has one writer. |
| `host_info` shows `ready: false` | Wait. The editor is still loading or importing. |
| "the sandbox stopped ... and was restarted" | The sandbox crashed. See the restart section of [the guide](../skill/guide.md). |
| "the sandbox stopped more than 3 times in 10 minutes" | The launcher gave up. Read the `sandbox-<n>.log` files. |

When you report a problem, quote the log lines, but replace any local paths with
placeholders first.
