"""Measure host presentation costs and compare matching five-run medians."""
import argparse
import html
import json
import math
import os
from pathlib import Path
import platform
import statistics
import subprocess
import tempfile

SCENES = {"full", "small", "overlap", "offscreen", "identical_shader"}


def measure(binary):
    runs = []
    device = None
    for _ in range(5):
        proc = subprocess.run([binary, "200"], capture_output=True, text=True, timeout=120)
        if proc.returncode:
            raise RuntimeError(f"Benchmark exited {proc.returncode}: {proc.stderr}")
        identity = next((line for line in proc.stderr.splitlines()
                         if "Selected Vulkan device:" in line), None)
        if not identity:
            raise ValueError("Missing Vulkan device identity")
        if device and identity != device:
            raise ValueError("Vulkan device changed during measurement")
        device = identity
        rows = [json.loads(line) for line in proc.stdout.splitlines()]
        run = {row["scenario"]: row for row in rows}
        if run.keys() != SCENES or len(rows) != len(SCENES):
            raise ValueError("Unexpected benchmark scenarios")
        runs.append(run)
    return {"device": device, "host": platform.node(), "iterations": 200,
            "validation": "BENCHMARK_VALIDATE" in os.environ}, runs


def medians(runs):
    result = {}
    for scene in sorted(SCENES):
        key = "ns_per_define" if scene == "identical_shader" else "ns_per_present"
        result[scene] = statistics.median(run[scene][key] for run in runs)
    return result


def compare(current, baseline):
    if current["conditions"] != baseline["conditions"]:
        raise ValueError("Benchmark host, driver, iterations or validation settings differ")
    for report in (current, baseline):
        if report["ns"].keys() != SCENES or any(
                not math.isfinite(v) or v <= 0 for v in report["ns"].values()):
            raise ValueError("Expected positive finite timings for every scenario")
    return [name for name, value in current["ns"].items()
            if value * 100 > baseline["ns"][name] * 115]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--baseline", type=Path)
    args = parser.parse_args()
    conditions, runs = measure(args.binary.resolve())
    revision = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
    dirty = bool(subprocess.check_output(["git", "status", "--porcelain"]))
    report = dict(conditions=conditions, runs=runs, ns=medians(runs), revision=revision, dirty=dirty)
    previous = json.loads(args.baseline.read_text()) if args.baseline else None
    regressions = compare(report, previous) if previous is not None else []
    report.update(regressions=regressions, baseline=previous["ns"] if previous is not None else None)
    Path("artifacts").mkdir(exist_ok=True)
    out = Path(tempfile.mkdtemp(prefix="presentation-", dir="artifacts"))
    (out / "summary.json").write_text(json.dumps(report, indent=2) + "\n")
    rows = []
    for name, value in report["ns"].items():
        before = previous["ns"][name] if previous is not None else "—"
        status = "Regression" if name in regressions else ("Pass" if previous else "Recorded")
        rows.append(f"<tr><td>{name}</td><td>{before}</td><td>{value}</td><td>{status}</td></tr>")
        print(f"{name}: {value} ns ({status})")
    (out / "index.html").write_text(
        '<!doctype html><meta charset="utf-8"><title>Presentation timings</title>'
        '<style>body{font:16px system-ui;margin:4em}td,th{padding:.6em;text-align:left}</style>'
        f'<h1>Host presentation and shader timings</h1><p>{revision} {"(modified)" if dirty else ""}</p>'
        f'<p>{html.escape(conditions["device"])}</p><p>Five-run medians in ns per operation. '
        'Increases above 15% fail.</p><table><tr><th>Scenario</th><th>Baseline</th>'
        '<th>Current</th><th>Result</th></tr>' + "".join(rows) +
        '</table><p><a href="summary.json">Raw measurements and counters</a></p>')
    print(out / "index.html")
    return int(bool(regressions))


if __name__ == "__main__":
    raise SystemExit(main())
