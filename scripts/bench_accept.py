#!/usr/bin/env python3
"""Run on edi, from the directory holding v{0,1,2}/server and both load binaries."""
import json
import random
import socket
import subprocess as sp
import sys
from pathlib import Path


def client(kind, port, conns, warmup):
    if kind == "short":
        args = ["taskset", "-c", "8", "./accept_load", port, str(conns),
                "150" if warmup else "1000"]
        return json.loads(sp.check_output(args, timeout=8))
    args = ["taskset", "-c", "8,10", "./echo_load", "--port", port, "--size", "4096",
            "--conns", str(conns), "--depth", "1", "--threads", "2", "--cpus", "8,10",
            "--warmup", "0", "--seconds", "1", "--csv"]
    row = sp.check_output(args, text=True, timeout=8).strip().split(",")
    return dict(ok=int(row[4]), rps=float(row[5]), p50_us=float(row[6]),
                p99_us=float(row[7]), p999_us=float(row[8]), errors=int(row[-1]))


def trial(kind, engines, conns, variant):
    version, mode = variant.split("-")
    # CPU 10 runs the short-connection probe thread; engines pin themselves to 2/4/6.
    cpu = "10" if kind == "short" else "0"
    args = ["taskset", "-c", cpu, f"./{version}/server", str(engines), mode, kind]
    with sp.Popen(args, stdin=sp.PIPE, stdout=sp.PIPE, text=True) as server:
        try:
            port = str(int(server.stdout.readline()))
            warm = client(kind, port, conns, True)
            server.stdin.write("s")
            server.stdin.flush()
            result = client(kind, port, conns, False)
            stats, _ = server.communicate("q", timeout=5)
            if server.returncode:
                raise RuntimeError((args, server.returncode))
        finally:
            if server.poll() is None:
                server.kill()
    accepted, errors, rearmed, cpu, probes, p99, cancel, stop = stats.split()
    return dict(kind=kind, engines=engines, conns=conns, variant=variant, **result,
                rearmed=int(rearmed),
                warm_errors=warm["errors"], warm_ok=warm["ok"], accepted=int(accepted),
                server_errors=int(errors), cpu_s=float(cpu), probes=int(probes),
                probe_p99_us=float(p99), cancel_us=float(cancel), stop_us=float(stop))


def main():
    if socket.gethostname() != "edi" or not Path("/etc/NIXOS").exists():
        sys.exit("run on the NixOS benchmark host edi")
    quick = "--quick" in sys.argv
    cases = [("short", n, c) for n in (1, 3) for c in (1, 16, 64, 256)]
    cases.extend(("long", n, 384) for n in (1, 3))
    variants = ["v0-one", "v1-one", "v2-one", "v2-multi"]
    rng = random.Random(20261226)
    for rep in range(1 if quick else 5):
        rng.shuffle(cases)
        for case in cases:
            if quick and case not in [("short", 1, 256), ("long", 3, 384)]:
                continue
            rng.shuffle(variants)
            for variant in variants:
                result = trial(*case, variant)
                print(json.dumps(dict(rep=rep + 1, **result)), flush=True)


if __name__ == "__main__":
    main()
