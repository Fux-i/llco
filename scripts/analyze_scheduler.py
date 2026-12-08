#!/usr/bin/env python3
"""Summarize paired independent runs; never pool per-run latency quantiles."""
import argparse
import csv
import json
from pathlib import Path
import statistics


def metric(row, name):
    m = row["measurement"]
    if name == "cpu_ns_per_task":
        return m["cpu_s"] * 1e9 / m["completed"]
    if name == "acceptance":
        return m["accepted"] / m["attempted"]
    if name == "task_imbalance":
        counts = m["engine_tasks"]
        return max(counts) / (sum(counts) / len(counts))
    if name == "work_imbalance":
        units = m["engine_work_units"]
        return max(units) / (sum(units) / len(units)) if sum(units) else 0
    if name == "process_wall_s":
        return row["wall_seconds"]
    value = m
    for part in name.split("."):
        value = value[part]
    return value


def summarize(rows):
    groups = {}
    for row in rows:
        if "error" in row or row["exit_code"]:
            raise ValueError("failed run present")
        repeats = groups.setdefault(row["case_id"], {}).setdefault(row["version"], {})
        if row["repeat"] in repeats:
            raise ValueError(f"duplicate run for {row['case_id']}")
        repeats[row["repeat"]] = row
    metrics = ["tasks_s", "cpu_ns_per_task", "acceptance", "task_imbalance", "work_imbalance", "process_wall_s",
               "submit_us.p50", "submit_us.p99", "start_delay_us.p50", "start_delay_us.p99",
               "short_start_delay_us.p99", "start_delay_us.max", "accepted", "rejected", "drain_ms"]
    output = []
    for case, versions in sorted(groups.items()):
        if set(versions) != {"old", "new"} or set(versions["old"]) != set(versions["new"]):
            raise ValueError(f"unpaired runs for {case}")
        repeats = sorted(versions["old"])
        if len(repeats) != 5:
            raise ValueError(f"expected 5 repeats for {case}, found {len(repeats)}")
        config = versions["old"][repeats[0]]["measurement"]
        keys = ("scenario", "engines", "producers", "iterations", "latency")
        for version in versions.values():
            for run in version.values():
                if any(run["measurement"][key] != config[key] for key in keys):
                    raise ValueError(f"inconsistent configuration for {case}")
        for name in metrics:
            if ("delay" in name or name.startswith("submit_us")) and not config["latency"]:
                continue
            old = [metric(versions["old"][r], name) for r in repeats]
            new = [metric(versions["new"][r], name) for r in repeats]
            ratios = [b / a for a, b in zip(old, new) if a != 0]
            output.append(dict(case_id=case, scenario=config["scenario"], engines=len(config["engines"]),
                               producers=len(config["producers"]), iterations=config["iterations"],
                               latency=config["latency"], metric=name, old_median=statistics.median(old),
                               old_min=min(old), old_max=max(old), new_median=statistics.median(new),
                               new_min=min(new), new_max=max(new),
                               paired_ratio_median=statistics.median(ratios) if ratios else "",
                               paired_ratio_min=min(ratios) if ratios else "", paired_ratio_max=max(ratios) if ratios else "",
                               ranges_overlap=not (max(old) < min(new) or max(new) < min(old))))
    return output


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("runs", type=Path)
    p.add_argument("output", type=Path)
    args = p.parse_args()
    rows = [json.loads(line) for line in args.runs.read_text().splitlines() if line.strip()]
    summary = summarize(rows)
    args.output.mkdir(parents=True, exist_ok=True)
    with (args.output / "summary.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(summary[0]))
        writer.writeheader()
        writer.writerows(summary)
    (args.output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(dict(runs=len(rows), cases=len({r["case_id"] for r in rows}), metrics=len(summary))))


if __name__ == "__main__":
    main()
