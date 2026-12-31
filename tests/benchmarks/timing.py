"""Record one benchmark trial's event times and report every trial.

    python -B timing.py start  <logs>/<trial>.jsonl [--deadline-seconds N]
    python -B timing.py mark   <logs>/<trial>.jsonl <event>
    python -B timing.py run    <logs>/<trial>.jsonl -- <runner> [args...]
    python -B timing.py report <logs>            (or a single log)

Keep all trials of a comparison in one private folder outside the repository,
with neutral file names. A log holds only event names, integer nanosecond
clocks and the deadline. One caller writes each log, one command at a time, and
every command of a trial runs on the same host.

Run `start` immediately before dispatching the agent. It records `dispatch` and
refuses an existing log, so a trial cannot be restarted. Then mark each event
as it happens:

    ready               the agent's first usable action, marked explicitly
    first_test_request  just before the agent first asks for a test
    runner_start        just before each runner call, after any test request
    runner_end          when that call returns, including failures
    first_finding       first observation of a real fault
    diagnosis           the cause is stated
    submission          the answer is handed in
    report              the agent's final report, ends the trial
    interrupted         the agent expired or was stopped, ends the trial instead

Use run in place of a runner_start and runner_end pair. It inherits standard
streams, records the wait even on failure and returns the runner's exit code.
Mark first_test_request at the actual request, before any queueing.
Runner calls repeat but cannot overlap. Leave out events that never happened.
`mark` records events in any order and `report` judges them.

`report` prints JSON. Times are nanoseconds and `elapsed_ns` counts from
dispatch. Derived durations are null when an event they need is missing:

    end_to_end_ns   dispatch to report
    startup_ns      dispatch to ready
    pre_request_ns  dispatch to first_test_request
    agent_active_ns ready to report, including runner waits
    runner_total_ns sum of the runner intervals
    nonrunner_ns    agent_active_ns less runner_total_ns. This residual covers
                    everything outside the runner, such as tool calls, queues
                    and client overhead. It does not measure model thinking.

The deadline always counts from dispatch, so a late `ready` earns no extra time.
Submission and report are each `met`, `missed`, `not_submitted` (reported
without submitting), `unknown` or `none` (no deadline).

Status is `complete`, `incomplete` (no ready, no report or an open runner),
`interrupted` or `invalid` (malformed, duplicate or disordered events, or
clocks that disagree). Only complete trials are comparable. A missed deadline
or an absent finding is a result and stays comparable. A folder report lists
and counts every .jsonl log in it. Quote those counts with any comparison.

Exit 0 means success, and for `report` that every trial is comparable. Exit 1
means some trial is not. Exit 2 means a usage or file error.
"""

import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

SECOND = 1_000_000_000
MILESTONES = ("dispatch", "ready", "first_test_request", "first_finding", "diagnosis", "submission", "report")
ENDINGS = ("report", "interrupted")
MARKS = MILESTONES[1:] + ("runner_start", "runner_end", "interrupted")
# Checked when both events exist. A finding may come from reading code, before any test request.
ORDER = tuple(("ready", later) for later in MILESTONES[2:] + ("runner_start",)) + (
    ("first_test_request", "runner_start"), ("first_finding", "diagnosis"), ("diagnosis", "submission"))
# Between two events the wall and monotonic clocks should advance together. A larger gap
# suggests a restart, a suspended host, a clock change or a log written on two hosts.
CLOCK_TOLERANCE = 5 * SECOND


def read_clocks():
    return {"mono_ns": time.monotonic_ns(), "wall_ns": time.time_ns()}


def append(path, entry, mode):
    with path.open(mode) as stream:
        stream.seek(0, 2)
        stream.write(json.dumps(entry).encode("ascii") + b"\n")


def parse(data):
    events, problems = [], []
    for number, line in enumerate(data.splitlines(), 1):
        try:
            entry = json.loads(line)
            deadline = entry.get("deadline_ns")
            if (entry["event"] not in ("dispatch",) + MARKS
                    or type(entry["mono_ns"]) is not int or type(entry["wall_ns"]) is not int
                    or deadline is not None and (type(deadline) is not int or deadline <= 0)):
                raise ValueError
            events.append(entry)
        except (AttributeError, KeyError, TypeError, ValueError):
            problems.append(f"line {number} is malformed")
    if not events or events[0]["event"] != "dispatch":
        problems.append("the first event is not dispatch")
        events = []
    return events, problems


def deadline_state(limit, at, last, event):
    if limit is None:
        return "none"
    if at.get(event, last) > limit:
        return "missed"
    if event in at:
        return "met"
    return "not_submitted" if "report" in at else "unknown"


def summarize(data):
    """Summarize the bytes of one log. Problems never quote the log's contents."""
    events, problems = parse(data)
    at, first, runners = {}, {}, []
    opened, previous, elapsed = None, None, 0
    for index, entry in enumerate(events):
        name = entry["event"]
        elapsed = entry["mono_ns"] - events[0]["mono_ns"]
        if previous:
            step = entry["mono_ns"] - previous["mono_ns"]
            if step < 0:
                problems.append(f"the monotonic clock went backwards at {name}")
            elif abs(entry["wall_ns"] - previous["wall_ns"] - step) > CLOCK_TOLERANCE:
                problems.append(f"the clocks disagree at {name}")
            if previous["event"] in ENDINGS:
                problems.append(f"{name} follows {previous['event']}")
        previous = entry
        first.setdefault(name, index)
        if name == "runner_start":
            if opened is not None:
                problems.append("runner_start while a runner was open")
            opened = elapsed
        elif name == "runner_end":
            if opened is None:
                problems.append("runner_end without runner_start")
            else:
                runners.append({"start_ns": opened, "end_ns": elapsed})
            opened = None
        elif name in at:
            problems.append(f"{name} is recorded twice")
        else:
            at[name] = elapsed
    for earlier, later in ORDER:
        if earlier in first and later in first and first[later] < first[earlier]:
            problems.append(f"{later} precedes {earlier}")
    if "runner_start" in first and "first_test_request" not in first:
        problems.append("runner_start without first_test_request")

    if problems:
        status = "invalid"
    elif "interrupted" in at:
        status = "interrupted"
    elif "ready" not in at or "report" not in at or opened is not None:
        status = "incomplete"
    else:
        status = "complete"

    def span(start, end):
        return at[end] - at[start] if not problems and start in at and end in at else None

    active = span("ready", "report")
    runner_total = None if problems or opened is not None else sum(r["end_ns"] - r["start_ns"] for r in runners)
    limit = events[0].get("deadline_ns") if events else None
    return {
        "status": status,
        "comparable": status == "complete",
        "problems": problems,
        "deadline_ns": limit,
        "deadline": {event: "unknown" if problems else deadline_state(limit, at, elapsed, event)
                     for event in ("submission", "report")},
        "elapsed_ns": {event: at.get(event) for event in MILESTONES + ("interrupted",)},
        "runner_intervals": runners,
        "end_to_end_ns": span("dispatch", "report"),
        "startup_ns": span("dispatch", "ready"),
        "pre_request_ns": span("dispatch", "first_test_request"),
        "agent_active_ns": active,
        "runner_total_ns": runner_total,
        "nonrunner_ns": None if active is None or runner_total is None else active - runner_total,
    }


def report(path):
    logs = sorted(path.glob("*.jsonl")) if path.is_dir() else [path]
    if not logs:
        raise FileNotFoundError
    trials = [{"trial": log.stem, **summarize(log.read_bytes())} for log in logs]
    counts = {"trials": len(trials)}
    for status in ("complete", "incomplete", "interrupted", "invalid"):
        counts[status] = sum(trial["status"] == status for trial in trials)
    counts["deadline_missed"] = sum("missed" in trial["deadline"].values() for trial in trials)
    return {"counts": counts, "trials": trials}


def log_path(text):
    # A folder report only finds this suffix. Any other name would hide the trial.
    if not text.endswith(".jsonl"):
        raise argparse.ArgumentTypeError("the log name must end in .jsonl")
    return Path(text)


def positive(text):
    value = int(text)
    if value <= 0:
        raise ValueError
    return value


def main(argv=None):
    clocks = read_clocks()  # Before parsing, so the time is as close to the event as possible.
    parser = argparse.ArgumentParser(description="Record and report benchmark trial times.")
    commands = parser.add_subparsers(dest="command", required=True)
    start = commands.add_parser("start", help="create a log and record dispatch")
    start.add_argument("log", type=log_path)
    start.add_argument("--deadline-seconds", type=positive, metavar="N", help="whole seconds from dispatch")
    mark = commands.add_parser("mark", help="record one event")
    mark.add_argument("log", type=log_path)
    mark.add_argument("event", choices=MARKS)
    run = commands.add_parser("run", help="measure a runner command without logging its arguments or output")
    run.add_argument("log", type=log_path)
    run.add_argument("runner", nargs=argparse.REMAINDER)
    commands.add_parser("report", help="summarize a log or every log in a folder").add_argument("path", type=Path)
    args = parser.parse_args(argv)
    try:
        if args.command == "start":
            entry = {"event": "dispatch", **clocks}
            if args.deadline_seconds:
                entry["deadline_ns"] = args.deadline_seconds * SECOND
            append(args.log, entry, "xb")
        elif args.command == "mark":
            append(args.log, {"event": args.event, **clocks}, "r+b")
        elif args.command == "run":
            if not args.runner:
                parser.error("expected a runner command")
            append(args.log, {"event": "runner_start", **read_clocks()}, "r+b")
            try:
                return subprocess.run(args.runner).returncode
            finally:
                append(args.log, {"event": "runner_end", **read_clocks()}, "r+b")
        else:
            result = report(args.path)
            print(json.dumps(result, indent=2))
            return 0 if result["counts"]["complete"] == result["counts"]["trials"] else 1
    except OSError as error:
        # The message would include the path.
        print(f"timing: {type(error).__name__}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
