# Redot Application Harness v0.1.0-alpha.1

**Unsigned Windows x86-64 preview for Redot 26.3 stable.** Includes the launcher,
editor, example, optional bridge, skills and offline manual. This build targets
headless use and omits Direct3D 12, ANGLE, AccessKit and OpenXR.
GPU and interactive workflows need separate testing.

## Install and try it

1. Verify the ZIP's SHA-256, then extract it to a new folder.
2. In PowerShell, run `.\rah.exe version` from the extracted `rah` folder.
   Expect `rah 0.1.0-alpha.1 (Redot 26.3)`.
3. [Connect an MCP client](../LOCAL.md#first-session) and try the example.

Use trusted projects only. Scripts and native extensions run with your permissions.
Back up your game before using the experimental [bridge](BRIDGE.md).

## Headless checker

The [standalone checker](../LOCAL.md#check-a-game-automatically) needs Python 3.10+.
Single interactive checks default to Deep Markdown with input timing, observations
and [possible causes](CLIENTS.md#diagnose-and-verify-a-repair). Confirm causes in code.
Keep replay JSON private. Redirected output defaults to JSON.
Use `--deep` for Markdown or `--brief` for a summary.

## Night Line diagnosis benchmark

Each method found eight seeded causes in each of six faulty trials and passed
both clean controls. The 48 findings span 12 recurring faults.
Times are medians from ticket opening on faulty builds.

| Method | First supported diagnosis | All eight causes | Finished report | Causes logged by 30 s |
| --- | ---: | ---: | ---: | ---: |
| Stock Redot 26.3 | 35.08 s | 42.94 s | 63.18 s | 9/48 |
| RAH Quick | 31.38 s | 37.79 s | 59.17 s | 18/48 |
| RAH Deep | 23.88 s | 23.88 s | 48.99 s | 48/48 |

Deep logged all eight causes in one batch per trial. Neither RAH mode met
the targets of 50% less time to first diagnosis and 75% less to full diagnosis
and report completion.

All 24 headless trials used one development game and a known-good reference.
Stock used custom GDScript drivers. Quick and Deep showed the same comparison
at different lengths. Quick was experimental and is absent from this release.
The scorer knew the method, and concurrent runs may have affected timing.
The test measured neither repairs nor compute costs.
