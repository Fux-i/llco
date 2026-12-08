#!/usr/bin/env python3
"""Run frozen old/new scheduler binaries sequentially; retain every process result."""

import argparse
import csv
import hashlib
import json
from pathlib import Path
import random
import subprocess
import time


def cases(iterations):
    short, medium, long = iterations
    engine_axis = [("4", "2"), ("4,6", "2"), ("4,6,8,10", "2")]
    layouts = engine_axis + [("10", "2"), ("10", "2,4"), ("10", "2,4,6,8"), ("8,10", "2,4")]
    result = []

    def add(scenario, layout, work, latency=0, batch=1024, label=None):
        engines, producers = layout
        result.append(dict(id=label or f"{scenario}-e{engines.replace(',', '_')}-p{producers.replace(',', '_')}-i{work}-l{latency}",
                           scenario=scenario, engines=engines, producers=producers,
                           iterations=work, long_iterations=long, latency=latency, batch=batch))

    for layout in layouts:
        for work in (0, short):
            add("uniform", layout, work)
    for layout in engine_axis:
        for work in (medium, long):
            add("uniform", layout, work)
        add("uniform", layout, short, 1)
        for scenario in ("mixed", "clustered"):
            add(scenario, layout, short)
            if layout != engine_axis[0]:
                add(scenario, layout, short, 1)
        add("idle", layout, 0, 1, 1)
        add("timer", layout, short, 0, 256)
        add("overload", layout, 0, 0, 65536)
    add("uniform", layouts[5], short, 1)
    for layout in engine_axis[1:]:
        add("busy", layout, short, 1)
        add("burst", layout, short, 1, 4096)
    add("timer", engine_axis[-1], short, 1, 256)
    add("overload", engine_axis[-1], 0, 1, 65536)
    return result


def validate(row):
    for key in ("attempted", "accepted", "rejected", "completed"):
        if key not in row:
            raise ValueError(f"missing counter {key}")
    if row["attempted"] != row["accepted"] + row["rejected"]:
        raise ValueError("attempted != accepted + rejected")
    if row["accepted"] != row["completed"]:
        raise ValueError("accepted != completed")
    if row.get("checksum_errors", -1) != 0:
        raise ValueError("checksum validation failed or absent")
    if row.get("affinity_errors", -1) != 0:
        raise ValueError("CPU affinity validation failed or absent")
    if sum(row.get("engine_tasks", [])) != row["completed"]:
        raise ValueError("per-engine task counts disagree with completed")
    if row.get("scenario") != "overload" and row["rejected"]:
        raise ValueError("normal workload rejected tasks")


def run_one(root, case, version, seconds, warmup, sample_limit, output, repeat, remaining):
    command = [str(root / f"scheduler_{version}")]
    for key in ("scenario", "engines", "producers", "iterations", "long_iterations", "latency", "batch"):
        command += ["--" + key.replace("_", "-"), str(case[key])]
    command += ["--seconds", str(seconds), "--warmup", str(warmup), "--samples", str(sample_limit), "--seed", "42", "--gap-us", "1000"]
    before = time.monotonic()
    timed_out = False
    try:
        proc = subprocess.run(command, text=True, capture_output=True,
                              timeout=min(remaining, max(60, seconds + warmup + 30)))
    except subprocess.TimeoutExpired as error:
        timed_out = True
        stdout = error.stdout or ""
        stderr = error.stderr or ""
        proc = subprocess.CompletedProcess(command, 124,
            stdout.decode() if isinstance(stdout, bytes) else stdout,
            stderr.decode() if isinstance(stderr, bytes) else stderr)
    elapsed = time.monotonic() - before
    stem = f"{case['id']}-r{repeat}-{version}"
    (output / (stem + ".stdout")).write_text(proc.stdout)
    (output / (stem + ".stderr")).write_text(proc.stderr)
    record = dict(case_id=case["id"], repeat=repeat, version=version,
                  command=command, wall_seconds=elapsed, exit_code=proc.returncode,
                  utc=time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()))
    if proc.returncode:
        record["error"] = "process timeout" if timed_out else "nonzero process exit"
    else:
        try:
            record["measurement"] = json.loads(proc.stdout.strip().splitlines()[-1])
            validate(record["measurement"])
        except (ValueError, KeyError, IndexError) as error:
            record["error"] = str(error)
    with (output / "runs.jsonl").open("a") as stream:
        stream.write(json.dumps(record) + "\n")
    if "error" in record:
        raise RuntimeError(f"{stem}: {record['error']}; see raw output")
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--iterations", required=True, help="calibrated short,medium,long counts")
    parser.add_argument("--stage", choices=("plan", "smoke", "pilot", "formal"), required=True)
    parser.add_argument("--max-seconds", type=int, default=3600)
    args = parser.parse_args()
    work = list(map(int, args.iterations.split(",")))
    if len(work) != 3 or not 0 < work[0] < work[1] < work[2]:
        parser.error("iterations must be three increasing positive integers")
    matrix = cases(work)
    repeats = 5 if args.stage == "formal" else 1
    seconds, warmup = (5, 2) if args.stage == "formal" else ((0.5, 0.1) if args.stage == "pilot" else (0.02, 0))
    plan = dict(stage=args.stage, cases=matrix, repeats=repeats, seconds=seconds, warmup=warmup,
                seed=42, max_seconds=args.max_seconds, estimated_active_seconds=len(matrix) * 2 * repeats * (seconds + warmup))
    if args.stage == "plan":
        plan.update(repeats=5, seconds=5, warmup=2, estimated_active_seconds=len(matrix) * 70)
        print(json.dumps(plan, indent=2))
        return
    args.output.mkdir(parents=True, exist_ok=False)
    (args.output / "plan.json").write_text(json.dumps(plan, indent=2) + "\n")
    hashes = {f"scheduler_{v}": hashlib.sha256((args.root / f"scheduler_{v}").read_bytes()).hexdigest() for v in ("old", "new")}
    (args.output / "binary-sha256.json").write_text(json.dumps(hashes, indent=2) + "\n")
    started = time.monotonic()
    runs = []
    for repeat in range(repeats):
        ordered = list(matrix)
        random.Random(42 + repeat).shuffle(ordered)
        for index, case in enumerate(ordered):
            versions = ("old", "new") if (repeat + index) % 2 == 0 else ("new", "old")
            for version in versions:
                remaining = args.max_seconds - (time.monotonic() - started)
                if remaining <= 0:
                    raise RuntimeError("time budget reached; partial results retained")
                row = run_one(args.root, case, version, seconds, warmup, 20000, args.output, repeat, remaining)
                runs.append(row)
                print(f"{len(runs)}/{len(matrix)*2*repeats} {case['id']} {version} {row['wall_seconds']:.2f}s", flush=True)
    scalar_rows = []
    for run in runs:
        flat = {key: run[key] for key in ("case_id", "repeat", "version", "wall_seconds", "utc")}
        flat.update({k: v for k, v in run["measurement"].items() if not isinstance(v, (dict, list))})
        scalar_rows.append(flat)
    fields = sorted(set().union(*(row.keys() for row in scalar_rows)))
    with (args.output / "runs.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        writer.writerows(scalar_rows)
    print(json.dumps(dict(runs=len(runs), elapsed_seconds=time.monotonic()-started)))


if __name__ == "__main__":
    main()
