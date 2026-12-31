"""Compare stock releases, then exercise a pinned RAH recording in both editor layouts."""

from __future__ import annotations

import json
from pathlib import Path
import shutil

import rah_build
import rah_crashes

from .adapters import AdapterRun, adapters_case
from .addons import addons_stock_exit
from .common import CONSOLE_EXE, REPO, addons_stock_diagnostic, fresh_fixture, isolated_env, record, run_bounded
from .core import dump_api


def _surface(api: dict) -> dict:
    """Index named entries independently of dump order. Arguments remain ordered."""
    if not api.get("classes") or not api.get("redot_header", {}).get("precision"):
        raise RuntimeError("incomplete Redot API dump")
    if any(c["name"] == "RAHRegistry" for c in api["classes"]):
        raise RuntimeError("upstream comparison requires stock builds")
    surface = {"redot_header": {"precision": api["redot_header"]["precision"]}}

    def index(prefix, rows):
        for row in rows:
            if prefix.endswith(".operators"):
                name = row["name"] + "(" + row.get("right_type", "") + ")"
            else:
                name = next((row[k] for k in ("name", "member", "build_configuration", "index") if k in row), None)
            key = f"{prefix}.{name}"
            if name is None or key in surface:
                raise RuntimeError("missing or duplicate Redot API entry")
            surface[key] = {}
            for field, value in row.items():
                if field in ("methods", "signals", "properties", "constants", "enums", "values", "members",
                             "operators", "constructors", "classes", "sizes"):
                    index(key + "." + field, value)
                else:
                    surface[key][field] = value

    for section, rows in api.items():
        if section not in ("header", "redot_header"):
            index(section, rows)
    return surface


def api_changes(before: dict, after: dict) -> list[str]:
    old, new = _surface(before), _surface(after)
    changes = []
    for key, row in old.items():
        if key not in new:
            changes.append(key + " removed")
        elif row != new[key]:
            fields = []
            for field in sorted(row.keys() | new[key].keys()):
                if field in row and field in new[key] and row[field] == new[key][field]:
                    continue
                if field in ("inherits", "precision") or (field == "value" and isinstance(row.get(field), int)):
                    fields.append(f"{field} {row.get(field)} -> {new[key].get(field)}")
                else:
                    fields.append(field)
            changes.append(key + " changed " + ", ".join(fields))
    return sorted(changes)


def probe_changes(before: dict, after: dict) -> list[str]:
    problems = []
    if before["methods"] != after["methods"]:
        problems.append("manifest method signatures changed")
    if before["root"] != after["root"]:
        problems.append("saved dock root changed")
    if before["parent"] != after["parent"]:
        problems.append(f"dock parent {before['parent']} -> {after['parent']} (review root discovery)")
    return problems


def _probe(editor: Path, tmp: Path, name: str, sample: dict, *, stock_control: bool = False) -> dict:
    project = fresh_fixture(tmp, name, "adapters")
    addon = project / "addons" / "adapter_fixture"
    shutil.copyfile(REPO / "tests/tools/fixtures/upstream_probe.gd", addon / "probe.gd")
    with (addon / "plugin.gd").open("a", encoding="utf-8") as script:
        script.write('\nfunc _ready() -> void:\n\tpreload("probe.gd").run(self, _dock)\n')
    (project / "sample.json").write_text(json.dumps(sample), encoding="utf-8")
    code, output = run_bounded([str(editor), "--headless", "--audio-driver", "Dummy", "--editor", "--quit-after", "60"],
                               project, isolated_env(tmp / (name + "-user")), 120, merge_output=True)
    marker = "RAH upstream fixture quit"
    # Only the pinned stock control may use the existing post-quit E21 classification.
    problems = addons_stock_exit(code, "stock" if stock_control else "strict", marker in output.splitlines(),
                                 output, name, [], marker=marker, identity=rah_crashes.addon_identity(project))
    if problems:
        raise RuntimeError(problems[0])
    report = project / "probe.json"
    stamped = project / "stamped.txt"
    if not report.is_file() or not stamped.is_file() or stamped.read_bytes() != b"v1:first":
        raise RuntimeError(f"{name} failed to resolve the saved controls or reproduce the button output")
    return json.loads(report.read_text(encoding="utf-8"))


def gate_upstream(cfg: rah_build.Config, tmp: Path, candidate: Path | None) -> None:
    if not candidate or not candidate.is_file():
        raise RuntimeError("upstream requires --upstream-editor pointing to a stock console executable")
    candidate = candidate.resolve()
    for folder in ("stock", "rah"):
        marker = json.loads((cfg.work / folder / "build.json").read_text(encoding="utf-8"))
        if marker.get("commit") != rah_build.REDOT_COMMIT:
            raise RuntimeError(f"{folder} build does not match the pinned release")
    baseline = cfg.work / "stock" / CONSOLE_EXE
    old = dump_api(baseline, tmp / "upstream-base")
    new = dump_api(candidate, tmp / "upstream-candidate")
    changes = api_changes(old, new)
    versions = " -> ".join(a["redot_header"]["version_full_name"] for a in (old, new))
    record("upstream-api", not changes, f"{versions}, {len(changes)} changed or removed entries")
    for change in changes:
        print("  " + addons_stock_diagnostic(change))

    sample = {}

    def capture(harness):
        run = AdapterRun(harness)
        run.surface()
        run.draft()
        run.method_route()
        sample.update(run.recorded("stamp_note", "first"))
        run.shutdown(1)  # Only stamp_note is recorded in this scenario.

    problems = adapters_case(cfg, tmp / "upstream-record", capture)
    if problems:
        raise RuntimeError("API 1 recording failed: " + "; ".join(problems))
    before = _probe(cfg.work / "rah" / CONSOLE_EXE, tmp, "pinned", sample)
    after = _probe(candidate, tmp, "candidate", sample, stock_control=candidate.samefile(baseline))
    problems = probe_changes(before, after)
    record("upstream-adapter", not problems, "saved controls and button output reproduced; " +
           ("; ".join(problems) if problems else "manifest signatures and dock layout match"))
