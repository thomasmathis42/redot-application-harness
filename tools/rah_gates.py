#!/usr/bin/env python3
"""Run RAH's build gates (design, sections 14 and 17).

Gates:
  boundary   The patched checkout only changes editor-only code.
  unit       RAH's doctest suite and 3D editor regression checks pass.
  api        The RAH editor's extension API equals stock's, plus RAH classes only.
  upstream   Compare a candidate stock editor with pinned stock and probe API 1 (--upstream-editor).
  run        A bounded headless editor run of the fixture is clean.
  mcp        The launcher starts a sandbox and the MCP surface behaves as specified.
  protocol   M1 read tools, fixture facts, confinement and embedded docs.
  edit       M2a scene writes, invariants, undo and persistent transactions.
  nodes      M2b node operations, refusals, undo and transactions.
  differential Stock parity for M2 node operations, undo/redo and exact revert.
  handoff    Bridge discovery, atomic handoff and exact revert in stock and RAH.
  live       Live edits in a person's RAH editor (one undo step, never saved) and
             stock Redot's unsupported answer.
  playtest   Deterministic game timelines, probes, termination and containment.
  gpu        Graphical playtests, captures and mode switching.
  parity     In-process export, and the official template run matching a data-mode
             playtest (needs the [templates] inputs). Includes GPU delivery unless
             --headless is set.
  addons     Add-on groups, handlers, jobs, generated tools and stock compatibility.
  adapters   Verified adapters: recording, method-or-button routing, measured side effects,
             unknown-dialog refusal and version-bump drift detection.
  compat     Opt-in four-level add-on specs (compat:<id> selects one).
  cubism     Alias for compat:cubism (private inputs required).
  restart    A sandbox killed mid-session is replaced, and the session carries on.
  isolation  Two sandboxes on one project share no user data, settings or debugger
             port with each other or with the person's own editor.
  paths      The binaries contain no machine paths.

Every editor process runs with isolated APPDATA, LOCALAPPDATA and TEMP folders, so the
gates never touch the person's own editor settings.

Usage:
  python tools/rah_gates.py [--config FILE] [--headless] [gate ...]
"""

from __future__ import annotations

import argparse
import http.client
import http.server
import os
import secrets
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import types
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
if str(REPO / "tools") not in sys.path:
    sys.path.insert(0, str(REPO / "tools"))

import check_boundary  # noqa: E402
import rah_build  # noqa: E402
import rah_crashes  # noqa: E402
import rah_diff  # noqa: E402
import rah_reference  # noqa: E402

from gates import SUBMODULES as _SUBMODULES  # noqa: E402
from gates.common import (  # noqa: E402, F401
    CONSOLE_EXE,
    EDITOR_EXE,
    FIXTURE,
    GATE_MUTEX,
    KNOWN_WARNINGS,
    MCPClient,
    ProcessJob,
    REPO,
    addons_stock_diagnostic,
    canonical,
    crash_detail,
    fresh_fixture,
    gate_lock,
    initialize,
    inside,
    isolated_env,
    load_known_warnings,
    problem_lines,
    record,
    results,
    run_bounded,
    start_client,
    stock_crash,
)
from gates.protocol import (  # noqa: E402, F401
    M1_ARGUMENTS,
    M1_TOOLS,
    PROTOCOL_PATH,
    gate_protocol,
    protocol_dependency_problems,
    protocol_error_code,
    protocol_error_details,
    protocol_has_path,
    protocol_schema_problems,
    protocol_snapshot,
)
from gates.system import (  # noqa: E402, F401
    ABSOLUTE_PATH,
    effective_path_problems,
    file_state,
    gate_isolation,
    gate_paths,
    gate_restart,
    gate_unit,
    scan_bytes,
    snapshot,
)
from gates.edit import (  # noqa: E402, F401
    M2A_READ_ONLY,
    M2A_TOOLS,
    PIPELINE_KEYS,
    edit_action_names,
    edit_descriptor_problems,
    edit_invariant_problems,
    edit_transaction_problems,
    edit_wait_pending,
    gate_edit,
)
from gates.handoff import (  # noqa: E402, F401
    HandoffFailure,
    HandoffTestHooks,
    gate_handoff,
    handoff_bridge_file,
    handoff_case,
    handoff_check_exit,
    handoff_clean,
    handoff_exit_output,
    handoff_fake_listener,
    handoff_finish_pending,
    handoff_header_auth,
    handoff_helper_quit_end,
    handoff_http,
    handoff_http_raw,
    handoff_install_quit_helper,
    handoff_partial_snapshot,
    handoff_pending_age,
    handoff_pending_probe,
    handoff_request_quit,
    handoff_require,
    handoff_restored_sidecars,
    handoff_round_five,
    handoff_round_four,
    handoff_round_three,
    handoff_round_two,
    handoff_sample_present,
    handoff_scenario,
    handoff_second_person,
    handoff_sidecar_actions,
    handoff_simultaneous_people,
    handoff_slow_sender,
    handoff_stage,
    handoff_unchanged,
    handoff_wait_bridge,
    handoff_wait_ready,
    handoff_warning,
    handoff_watchdog,
)
from gates.live import (  # noqa: E402, F401
    ENVELOPE_KEYS,
    LIVE_ADAPTER_TOOLS,
    LIVE_DESCRIPTOR_TOOLS,
    LIVE_PROJECT_CODE,
    LIVE_READS,
    LIVE_TOOLS,
    LIVE_WRITES,
    RING,
    TOOL_SCENE,
    LiveHarness,
    LiveSession,
    gate_live,
    live_actions,
    live_cache,
    live_cache_changes,
    live_call_args,
    live_case,
    live_edit_ops,
    live_extra_scenario,
    live_fake_bridge,
    live_oversized,
    live_prepare,
    live_rah_scenario,
    live_real_writes,
    live_sha,
    live_shutdown_leaks,
    live_stock_scenario,
)
from gates.playtest import (  # noqa: E402, F401
    PlaytestFailure,
    PlaytestProcess,
    gate_playtest,
    playtest_args_valid,
    playtest_exchange,
    playtest_exit,
    playtest_instances,
    playtest_intervention,
    playtest_job_pids,
    playtest_motion,
    playtest_process_args,
    playtest_reply,
    playtest_require,
    playtest_rows,
    playtest_suite,
    playtest_terminal,
    playtest_trace,
    playtest_transition,
)
from gates.nodes import (  # noqa: E402, F401
    M2B_NODE_TOOLS,
    NODES_CASE_IDS,
    NUMBER,
    gate_nodes,
    nodes_cases,
    nodes_descriptor_problems,
    nodes_history_state,
    nodes_prepare_fixture,
    nodes_structure_equal,
    nodes_transform_equal,
)
from gates.addons import (  # noqa: E402, F401
    ADDON_GENERATED,
    ADDON_MANUAL,
    AddonsFailure,
    addons_call,
    addons_game,
    addons_generated,
    addons_group,
    addons_listing,
    addons_m6_group,
    addons_overlays,
    addons_pending_cancel,
    addons_rah_clean,
    addons_recommendation,
    addons_reply,
    addons_request,
    addons_require,
    addons_status,
    addons_stock,
    addons_stock_exit,
    addons_stock_phase,
    addons_suite,
    addons_transaction,
    addons_wait_job,
    gate_addons,
)
from gates.adapters import (  # noqa: E402, F401
    ADAPTER_CONTROLS,
    ADAPTER_CORE,
    ADAPTER_DOCK,
    ADAPTER_ID,
    ADAPTER_STEP_KEYS,
    ADAPTER_UNDO_ACTION,
    ADAPTER_V2,
    AdapterFailure,
    AdapterHarness,
    AdapterRun,
    adapters_case,
    adapters_code,
    adapters_diagnostics,
    adapters_require,
    adapters_scenario,
    gate_adapters,
)
from gates.differential import (  # noqa: E402, F401
    ANIMATION_GUARD_SCENES,
    DIFFERENTIAL_DECISIONS,
    DIFFERENTIAL_ROOT,
    DifferentialFailure,
    FILE_CASE_LABEL,
    SPRITE_FRAMES_WRITE_OPERATIONS,
    _selection_list,
    differential_animation_guards,
    differential_art_guards,
    differential_tile_guards,
    differential_case,
    differential_compare,
    differential_file_case,
    differential_golden,
    differential_history,
    differential_prepare,
    differential_result_problems,
    differential_safety,
    differential_selection,
    differential_tool,
    gate_differential,
)
from gates.gpu import (  # noqa: E402, F401
    GPU_PIXEL_TOLERANCE,
    gate_gpu,
    gpu_addon_fixture,
    gpu_captures,
    gpu_close,
    gpu_command_line,
    gpu_fixture_color,
    gpu_fixture_marker_x,
    gpu_frame_problems,
    gpu_kill,
    gpu_launch,
    gpu_make_junction,
    gpu_remove_junction,
    gpu_run,
    gpu_switch_block_and_crash,
)
from gates.cubism import (  # noqa: E402, F401
    CUBISM_OPTIONS,
    CUBISM_TOOLS,
    cubism_adversarial,
    cubism_checks,
    cubism_failed_import,
    cubism_inputs,
    cubism_lifecycle,
    cubism_parent_listing,
    cubism_project,
    cubism_rah_diagnostics,
    cubism_refused,
    cubism_schemas,
    cubism_stock,
    cubism_stock_phase,
    cubism_transaction,
    cubism_unchanged,
    gate_cubism,
)
from gates.parity import (  # noqa: E402, F401
    PARITY_ARGS,
    PARITY_AUTOPLAY,
    PARITY_AUTO_SIGN,
    PARITY_AUTO_SIGN_PRESET,
    PARITY_CUSTOM,
    PARITY_ENV,
    PARITY_EXIT,
    PARITY_EXTENSION,
    PARITY_NONCE,
    PARITY_OUTCOME,
    PARITY_PRESET,
    PARITY_RUN_FOLDER,
    PARITY_SIGNED,
    PARITY_SIGNED_PRESET,
    gate_parity,
    parity_compare,
    parity_contained_runs,
    parity_custom_preset,
    parity_export_problems,
    parity_export_run,
    parity_extension_run,
    parity_fresh_problems,
    parity_groups,
    parity_delivery,
    parity_install_templates,
    parity_log_bound_problems,
    parity_log_facts,
    parity_refusals,
    parity_sandbox_diagnostics,
    process_peak_memory,
)
from gates.upstream import gate_upstream  # noqa: E402
from gates.core import (  # noqa: E402, F401
    IGNORED_HEADER_FIELDS,
    api_header_problems,
    dump_api,
    gate_api,
    gate_boundary,
    gate_mcp,
    gate_run,
    mcp_blocked_call_problems,
)


# Submodule bindings a patch that created a new attribute on rah_gates replaced, so deleting that attribute
# puts them back instead of deleting the submodules' own globals.
_SHADOWED: dict[str, list[tuple[types.ModuleType, object]]] = {}


class _GatesModule(types.ModuleType):
    """Keep attribute patches on rah_gates in sync with every gate submodule."""

    def __setattr__(self, name: str, value: object) -> None:
        if name not in self.__dict__ and name not in _SHADOWED:
            _SHADOWED[name] = [(mod, mod.__dict__[name]) for mod in _SUBMODULES if name in mod.__dict__]
        super().__setattr__(name, value)
        for mod in _SUBMODULES:
            if name in mod.__dict__:
                setattr(mod, name, value)

    def __delattr__(self, name: str) -> None:
        super().__delattr__(name)
        for mod, original in _SHADOWED.pop(name, []):
            setattr(mod, name, original)


HEADLESS_DEFAULTS = (
    "boundary", "unit", "api", "run", "mcp", "protocol", "edit", "nodes", "differential",
    "handoff", "live", "playtest", "addons", "adapters", "restart", "isolation", "paths",
)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--config", default=str(REPO / "tools" / "build.local.ini"))
    ap.add_argument("--keep", action="store_true", help="keep the temporary folder")
    ap.add_argument("--upstream-editor", type=Path, help="candidate stock console executable for the upstream gate")
    ap.add_argument("--headless", action="store_true",
                    help="omit GPU checks and reject gates that can start a graphical session")
    ap.add_argument("gates", nargs="*")
    a = ap.parse_args()
    if not a.gates:
        a.gates = list(HEADLESS_DEFAULTS)
        if os.name == "nt":
            if a.headless:
                print("[SKIP] gpu: --headless")
            else:
                a.gates.append("gpu")
            a.gates.append("parity")
    if a.headless:
        # Compatibility specs can request GPU recording or game playback.
        unsupported = [g for g in a.gates if g not in (*HEADLESS_DEFAULTS, "parity", "upstream")]
        if unsupported:
            ap.error("unsupported with --headless: " + ", ".join(unsupported))
    if a.upstream_editor and "upstream" not in a.gates:
        ap.error("--upstream-editor requires the upstream gate")
    cfg = rah_build.Config(Path(a.config))
    cfg.headless = a.headless
    lock = gate_lock(cfg)
    if lock is None:
        record("setup", False, "another gate run held the gate lock for too long")
        return 1
    try:
        tmp = Path(tempfile.mkdtemp(prefix="rah-gates-", dir=cfg.work))
    except OSError:
        record("setup", False, "gate temporary folder unavailable")
        return 1
    try:
        for g in a.gates:
            try:
                if g == "boundary":
                    gate_boundary(cfg)
                elif g == "restart":
                    gate_restart(cfg, tmp)
                elif g == "unit":
                    gate_unit(cfg, tmp)
                elif g == "api":
                    gate_api(cfg, tmp)
                elif g == "upstream":
                    gate_upstream(cfg, tmp, a.upstream_editor)
                elif g == "run":
                    gate_run(cfg, tmp)
                elif g == "mcp":
                    gate_mcp(cfg, tmp)
                elif g == "protocol":
                    gate_protocol(cfg, tmp)
                elif g == "edit":
                    gate_edit(cfg, tmp)
                elif g == "nodes":
                    gate_nodes(cfg, tmp)
                elif g == "differential":
                    gate_differential(cfg, tmp)
                elif g == "handoff":
                    gate_handoff(cfg, tmp)
                elif g == "live":
                    gate_live(cfg, tmp)
                elif g == "playtest":
                    gate_playtest(cfg, tmp)
                elif g == "gpu":
                    gate_gpu(cfg, tmp)
                elif g == "parity":
                    gate_parity(cfg, tmp)
                elif g == "addons":
                    gate_addons(cfg, tmp)
                elif g == "adapters":
                    gate_adapters(cfg, tmp)
                elif g == "compat" or g.startswith("compat:"):
                    import rah_compat
                    rah_compat.run(sys.modules[__name__], cfg, tmp, None if g == "compat" else g[7:])
                elif g == "cubism":
                    gate_cubism(cfg, tmp)
                elif g == "isolation":
                    gate_isolation(cfg, tmp)
                elif g == "paths":
                    gate_paths(cfg)
                else:
                    record(g, False, "unknown gate")
            except Exception as e:  # noqa: BLE001
                record(g, False, str(e) if isinstance(e, RuntimeError) else "inconclusive: gate operation failed")
    finally:
        if not a.keep:
            shutil.rmtree(tmp, ignore_errors=True)
    failed = [r for r in results if not r[1]]
    scope = "headless " if a.headless else ""
    print(f"\n{len(results) - len(failed)}/{len(results)} {scope}gates passed")
    return 1 if failed else 0


sys.modules[__name__].__class__ = _GatesModule
if __name__ == "__main__":
    sys.modules.setdefault("rah_gates", sys.modules[__name__])
    sys.exit(main())
