"""Compare two Linux libdatachannel installs using one rtc_data_benchmark executable."""

import argparse
import csv
import hashlib
import math
import os
from pathlib import Path
import re
import statistics
import subprocess
import sys


def library(bench, directory):
    directory = directory.resolve(strict=True)
    env = os.environ.copy()
    env["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, (str(directory), env.get("LD_LIBRARY_PATH"))))
    listing = subprocess.check_output(["ldd", bench], env=env, text=True)
    match = re.search(r"^\s*libdatachannel\.so\S* => (.+) \(0x", listing, re.MULTILINE)
    if not match:
        raise RuntimeError("benchmark must dynamically link libdatachannel")
    path = Path(match[1]).resolve(strict=True)
    if path.parent != directory:
        raise RuntimeError(f"expected libdatachannel in {directory}, resolved {path}")
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    print(f"{digest}  {path}", file=sys.stderr)
    return env, digest


def measure(bench, env, pairs, rounds, size, window):
    args = [bench, str(pairs), str(rounds), str(size), str(window)]
    output = subprocess.check_output(args, env=env, text=True, timeout=300)
    row = dict(item.split("=", 1) for item in output.split())
    expected = (pairs, rounds, size, window, 2 * pairs * rounds)
    if tuple(int(row[k]) for k in ("pairs", "rounds", "bytes", "window", "messages")) != expected:
        raise RuntimeError(f"unexpected workload: {output}")
    for k in ("messages_per_s", "rtt_p50_us", "rtt_p95_us", "rtt_p99_us", "rtt_max_us"):
        if not math.isfinite(float(row[k])) or float(row[k]) <= 0:
            raise RuntimeError(f"invalid result: {output}")
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("benchmark", type=Path)
    parser.add_argument("before", type=Path, help="baseline install/lib directory")
    parser.add_argument("after", type=Path, help="candidate install/lib directory")
    parser.add_argument("--repeats", type=int, default=6)
    parser.add_argument("--pairs", nargs="+", type=int, default=[1, 8, 32, 64])
    parser.add_argument("--windows", nargs="+", type=int, default=[1, 8])
    parser.add_argument("--bytes", type=int, default=128)
    parser.add_argument("--requests", type=int, default=8192, help="total timed round trips per run")
    args = parser.parse_args()
    if args.repeats < 2 or args.repeats % 2:
        parser.error("use an even number of repetitions to balance execution order")
    if not 5 <= args.bytes <= 65536 or any(not 1 <= w <= 32 for w in args.windows):
        parser.error("invalid payload or window")
    if any(not 1 <= p <= 64 or args.requests % p or not 1 <= args.requests // p <= 100000
           for p in args.pairs):
        parser.error("use 1-64 pairs and an integral 1-100000 requests per pair")
    bench = args.benchmark.resolve(strict=True)
    print(f"{hashlib.sha256(bench.read_bytes()).hexdigest()}  {bench}", file=sys.stderr)
    before, old_digest = library(bench, args.before)
    after, new_digest = library(bench, args.after)
    if old_digest == new_digest:
        parser.error("the two resolved libraries are identical")
    variants = [("before", before), ("after", after)]
    cases = [(p, w) for w in args.windows for p in args.pairs]
    results = {(p, w, v): [] for p, w in cases for v, _ in variants}
    writer = None
    for repeat in range(args.repeats):
        # Reverse both the workload sweep and each matched pair on alternate passes.
        for p, w in (cases if repeat % 2 == 0 else cases[::-1]):
            for v, env in (variants if repeat % 2 == 0 else variants[::-1]):
                row = measure(bench, env, p, args.requests // p, args.bytes, w)
                if writer is None:
                    writer = csv.DictWriter(sys.stdout, ["repeat", "version", *row], lineterminator="\n")
                    writer.writeheader()
                writer.writerow({"repeat": repeat + 1, "version": v, **row})
                sys.stdout.flush()
                results[p, w, v].append(row)
    for p, w in cases:
        print(f"pairs={p} window={w}", end="", file=sys.stderr)
        for k in ("messages_per_s", "rtt_p50_us", "rtt_p95_us", "rtt_p99_us"):
            old, new = (statistics.median(float(r[k]) for r in results[p, w, v]) for v, _ in variants)
            print(f" {k}={old:.1f}->{new:.1f} ({new / old - 1:+.1%})", end="", file=sys.stderr)
        print(file=sys.stderr)


if __name__ == "__main__":
    main()
