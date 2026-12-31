# Beacon Yard · independent 3D benchmark v1

Compare independent builds using the same kit and conditions. Keep each
attempt's original verdict.

## Operator setup

1. Run `python -B tests/benchmarks/beacon_yard/prepare.py <kit.zip>` from the
   repository root on Windows with Python 3.14. Use a new path outside the
   repository. Repeat with `--check`. Record the revision and all hashes.
   Changed inputs start a new comparison.
2. Pin the portable launcher, bundled skills, Redot 26.3 stable and matching
   official Windows x86-64 templates. Record hashes, build ID, tools, renderer,
   viewport, physics rate, client version and time budget. Report any differences.
3. Start with empty session data and delivery folders. Enable GPU, verified
   packaging and required process and delivery permissions. After project
   creation, install templates in the sandbox. Keep credentials private.
4. Give each builder only the configured session, installed tools, bundled
   docs and extracted kit ([brief](BRIEF.md), [rules](RULES.md) and six assets).
   Withhold generators, evaluator materials, previous solutions and coaching.
5. Freeze the submission and private evidence before feedback. An independent
   evaluator verifies P05, then replays G01-G08 and their controls using a
   fresh extraction of the source ZIP paired with the submitted pack.

Inspect imported GLB skeletons and clips live. Run asset smoke tests separately.
If the official headless player reports a retained audio resource or ObjectDB
leak, compare a silent control and fail the affected run even on exit code 0.

## Retaining connections for P01

The operator can put [record_mcp.py](record_mcp.py) between the stdio client and
the installed launcher. Create a private log directory outside the repository,
project and delivery. Configure the client to start the following command for
each connection, keeping the original launcher arguments and wall timeout.

```text
python -B tests/benchmarks/beacon_yard/record_mcp.py <private-directory> -- <launcher> serve <arguments>
```

Keep the recorder and launcher in the same supervised process tree so an
interruption stops both. Keep standard error separate. The recorder stores
raw lines, including uploads, paths and any sensitive arguments. Restrict
access to the operator and keep these logs out of the kit and all deliveries.

Each connection gets a new directory, even when request IDs restart at 1.
Match the numbered input and output files to `index.jsonl` by sequence,
direction, byte count and SHA-256. Each line is recorded before forwarding.
Pair requests with replies by ID **within that connection**, including
`initialize` and failed calls. Count notifications separately. Reconcile
these records with the builder's ledger and timings.

Check the launcher code and line count in `exit.json`. A missing or malformed
exit record means the connection is incomplete. Keep its files when reconnecting.
An exit code of zero alone cannot establish that all requests were answered
or that the client received the replies. Account for gaps before scoring P01.

## Production checks

| ID | Evidence required |
|---|---|
| P01 | Verify the frozen kit and environment, private project creation, refreshed inventory and session isolation. Reconcile the call ledger with retained responses, timings, retries and errors. Identify any assistance or direct project edits. |
| P02 | Match the six input hashes to delivered files and trace actual use. Reproduce [G01 through G08](GAMEPLAY.md) on the final revision. Require useful observations from each 3D diagnostic, inspected GPU images and sound controls. Keep a separate judgement of responsiveness and readability. |
| P03 | For both a visual and a gameplay finding, inspect the failing observation, diagnosis, change and passing replay. Distinguish seeded controls from real findings. Inspect the delivered source for divergent behaviour based on harness classes, headless or editor features, command-line flags and diagnostic inputs. Reject special test paths. Allow only documented output differences such as omitting sound on a headless display. Confirm the triggering events still happen and require actual sound checks in GPU mode. |
| P04 | Run each win, loss and no-input timeline twice per player. Require matching outcomes, health and cell counts at stable checkpoints and physical progress within ranges fixed before comparison. Retain inconsistent runs. Verify the main scene, official template, complete scripts, expected exit, untruncated evidence and clean diagnostics. No input may lead to loss but must never win. |
| P05 | Hash both ZIPs and the extracted pack against the verified receipts. Require the source cold rebuild to match that exact pack. Check every editable file against the source ZIP by name and hash, allowing only listed added notices with the bundled contents. Check exclusions, privacy, dependencies and separate play instructions. |
| P06 | Start a separate launcher on the extracted source with clean editor data, validate scripts and dependencies, play it and prove a saved change and exact revert on a copy. Separately run the extracted EXE and adjacent pack alone with isolated data, a finite frame limit and a wall timeout. Inspect exit code and logs. Record graphical or headless mode. Startup alone proves no gameplay. |

If positions disagree between players, compare the round clock, cooldowns
and first movement from frame zero through the first input. Sample each
physics tick around the discrepancy. A clock offset can affect autonomous
actors even when the first input moves the courier on the same frame.
Keep the original comparison and thresholds. A time shift can help
explain a difference but cannot turn a failed comparison into a pass.

## Decision

For every P and G row retain evidence IDs and mark **pass**, **fail**, **blocked** (name the missing capability or unavailable observation) or **untested**. Split mixed results into subchecks. Only complete, independently reproduced evidence passes. Errors, crashes, timeouts, unexplained warnings, corrupt or truncated evidence and failed controls disqualify a run. Preserve failed attempts and rerun affected checks after corrections. Do not infer audible quality or human play feel from recorded samples.

An independent pass requires every row to pass without implementation help or a bypass. Transport, supplied inputs, template setup, external verification and human judgement are allowed when recorded. Operator completion of external checks must be attributed separately. Report any assisted outcome apart from the frozen independent attempt. Report wall time, request counts by phase, failures, interventions and missing capabilities alongside the verdict. Keep raw logs and working reports private. Use only relative references in shared summaries.

## Replaying movement, camera and pursuit failures

Use [check_run.py](check_run.py) on a single sandbox `game_run`. Save a JSON
object with `tool` set to `game_run`, the original arguments in `args` and
the reply's `structuredContent` in `result`. Include the reply's `_meta` as
`logs` when available. This lets the checker compare the requested frames
and node order with the recording. Movement requires the request to
establish which way the model faces. Camera and pursuit also accept
`structuredContent` alone for older records.

Run from this directory with Python 3.14. The two numbers are the first
and last physics frames to inspect, inclusive. Replace the example frames,
paths and attack range with values from the project. Decide on the deadline
before comparing versions.

```text
python -B check_run.py walk.json 0 270 movement Player/Model Player/Model/AnimationPlayer
python -B check_run.py wall.json 90 300 camera Player/Model/Courier/Skeleton3D/CourierMesh
python -B check_run.py lane.json 570 900 pursuit Sentries/SentryA Sentries/SentryB Player 2 --position global_position --hits attacks_made --damage 10
```

The command prints JSON with `passed` and `problems`. Exit 0 means the
recorded samples passed this check. Exit 1 means a failure or insufficient
evidence. Exit 2 means an argument or input error. Use a clean run that
ends by duration. Include samples at both endpoints and at least one
between them. Inspect both the game and editor logs. A clean exit code
alone can hide shutdown errors. Keep the original timeline, project and
pack hashes, captures and results alongside the recording.

- **Movement (G01).** Walk straight into cover, hold the key while pinned,
  then release. Request the model and its animation player in `motion_3d`.
  The supplied courier's visor faces local −Z, so set `forward_axis` to
  `-z` on the model itself. Confirm that axis against the visible asset.
  Include two samples in steady travel and two at rest. The check needs
  an advancing Walk and an advancing Idle. Clip times may wrap. Changing
  clips during a transition earns no credit for steady movement.

  A straight step covers at least 0.5 metres horizontally and at least 90%
  of the distance travelled. With stable facing, the forward direction
  must have a dot product of at least 0.7 with travel. A reversed end
  facing or a majority of travel backwards also fails during a turn.
  A step under 0.02 metres with less than 0.05 metres of total travel
  must end in Idle. Check visible limb motion in the captures as well.
- **Camera (G02).** Orbit near both ends of a wall and stop at a grazing
  angle. Also back straight up to a wall without orbiting. Request the
  subject mesh in `view_3d` with `clearance` enabled. Sample at release,
  just after release and through the hold. Missing or truncated scans,
  camera intrusion, near-plane cuts and clipped subjects fail. So do
  bounds filling at least 90% of either dimension or 50% of the viewport
  area, and views with more than half the sampled rays blocked. Confirm
  the approach reached cover with camera and character probes and GPU
  frames. Compare open ground and the face of the wall. Move beyond
  cover to verify the camera lowers again.
- **Pursuit (G03).** Bring two live sentries around cover to a stationary
  player with enough health to survive the check. Start with both following
  routes outside attack range. Request both bodies, their `Agent` children
  and the player in `motion_3d`, and both bodies in `physics_3d` at the
  same frames. Probe all three world positions, both sentries' `alive`
  and `attacks_landed`, and player `health` at those frames or more often.
  Use `--position` and `--hits` to change the property names. The defaults
  are `position` and `attacks_landed`. Confirm that the positions are in
  world space and that only damaging hits increment the counter. For fixed
  damage, supply `--damage` to reconcile health and hit counts at every
  probe. The checker allows 0.15 units of horizontal position difference
  and 0.3 units of player drift. Both sentries must land new hits, health
  must drop and both sentries must be in range at the deadline. Repeated
  teammate contact outside reach helps identify a queue. A stationary
  sentry attacking in range is expected.

These are focused checks for compatible scenes. They cannot establish that
the inputs exercised a corner or a detour, detect events between samples,
or substitute for the [full gameplay criteria](GAMEPLAY.md). Keep holds
short and sample densely. Replay the original failure and the controls
before attributing a change to a repair. Record assisted repairs separately
from the independent verdict.
