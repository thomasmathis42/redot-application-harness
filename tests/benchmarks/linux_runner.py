"""Compare independent headless players in the Linux runtime on the playtest fixture."""

import argparse
import json
import os
from pathlib import Path
import resource
import statistics
import subprocess
import sys
import tempfile
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", required=True, type=Path, help="staged rah directory")
    parser.add_argument("--work-root", required=True, type=Path, help="existing scratch directory")
    args = parser.parse_args()
    fixture = Path(__file__).resolve().parents[1] / "fixtures" / "playtest"
    check = args.runtime.resolve() / "tools" / "rah_check.py"
    env = os.environ.copy()
    for key in ("DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY"):
        env.pop(key, None)

    with tempfile.TemporaryDirectory(dir=args.work_root.resolve(strict=True)) as tmp:
        def invoke(*flags, code=0):
            proc = subprocess.run([sys.executable, "-B", str(check), "--project", str(fixture),
                                   "--work-root", tmp, "--timeout", "20", *flags],
                                  env=env, capture_output=True, timeout=180)
            if proc.returncode != code or proc.stderr:
                raise RuntimeError(f"checker exited {proc.returncode}, expected {code}")
            return json.loads(proc.stdout)

        # Include both outcomes independently of the rules inferred from the game.
        plans = Path(tmp) / "plans.json"
        moves = [{"duration": 2, "timeline": [{"t": 0, "action": action},
                                               {"t": 1.8, "action": action, "pressed": False}]}
                 for action in ("move_right", "move_left")]
        plans.write_text(json.dumps(moves), encoding="utf-8")
        learned = invoke("--learn", "--plans", str(plans))
        for plan, outcome in zip(learned, ("win", "loss"), strict=True):
            plan["expect"].append({"at": 1.9, "path": "GameState.result", "op": "eq", "value": outcome})
        plans.write_text(json.dumps(learned * 4), encoding="utf-8")
        rows = {1: [], 4: []}
        baseline = None
        for jobs in (1, 4, 4, 1, 1, 4):
            start = time.perf_counter()
            report = invoke("--verify", "--plans", str(plans), "--jobs", str(jobs))
            rows[jobs].append(time.perf_counter() - start)
            if report["verification"]["verified"] != 8 or report["warning_cases"] or report["batched_cases"]:
                raise RuntimeError("expected eight clean independent runs")
            if baseline is None:
                baseline = report
            elif baseline != report:
                raise RuntimeError("verification changed across replays")

        learned[0]["expect"][-1]["value"] = "loss"
        plans.write_text(json.dumps(learned), encoding="utf-8")
        control = invoke("--verify", "--plans", str(plans), code=1)
        if [case["verification"] for case in control["cases"]] != ["mismatch", "verified"]:
            raise RuntimeError("incorrect outcome did not fail in isolation")
        usage = resource.getrusage(resource.RUSAGE_CHILDREN)
        print(json.dumps({"cases_per_batch": 8, "seconds": rows,
                          "cases_per_second": {k: 8 / statistics.median(v) for k, v in rows.items()},
                          "child_cpu_seconds_total": usage.ru_utime + usage.ru_stime,
                          "largest_child_rss_kib": usage.ru_maxrss}))


if __name__ == "__main__":
    main()
