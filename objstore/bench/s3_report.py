#!/usr/bin/env python3
"""M7.9d: run one matched S3 read benchmark. Loopback unless explicitly authorized."""

import argparse
import csv
import hashlib
import io
import json
import os
import re
import subprocess
import sys
from datetime import datetime, timezone
from decimal import Decimal
from pathlib import Path

RUNNER = Path(__file__).resolve()
SOURCE = RUNNER.parents[1]
TIMEOUT = 180
REGION = "us-east-2"
RATE = Decimal("0.0000004000")
HEADER = (
    "trial,phase,logical_bytes,s3_http_total_calls,s3_put_total_calls,s3_put_200_calls,"
    "s3_put_412_calls,s3_put_other_calls,s3_read_total_calls,s3_head_200_calls,s3_get_200_calls,"
    "s3_get_206_calls,s3_get_404_calls,s3_read_other_calls,request_body_bytes,response_2xx_bytes,"
    "response_4xx_bytes,acquire_total_ns,ttfb_median_ns,ttfb_p95_ns,http_stream_total_ns,elapsed_ns"
)
# Matched M7.8 fixture: logical bytes, HEAD 200, GET 200, GET 206, successful body bytes.
PHASES = {
    "open": (0, 15, 2, 9, 28979),
    "slab_cold": (64, 3, 0, 2, 4100),
    "slab_repeat": (64, 3, 0, 2, 4100),
    "full": (32768, 27, 0, 18, 36900),
    "close": (0, 0, 0, 0, 0),
}
TIMERS = HEADER.split(",")[-5:]

# --sweep: same fixture, 1 warmup + 7 measured sessions. Offsets are absolute file bytes; the benchmark
# verifies the dataset data start at 2048. Phase tuple: logical bytes, HEAD, GET 200, GET 206, body.
SWEEP_HEADER = HEADER.replace("logical_bytes,", "logical_bytes,file_offset,", 1)
SWEEP_TRIALS = 7
SWEEP_OFFSETS = {"open": 0, "within64": 8448, "straddle64": 20448, "aligned4k": 24576, "shifted4k": 28676,
                 "small16x64": 4608, "contig1024": 12800, "full32k": 2048, "close": 0}
SWEEP_PHASES = {
    "open": PHASES["open"],
    "within64": (64, 3, 0, 2, 4100),
    "straddle64": (64, 6, 0, 4, 8200),
    "aligned4k": (4096, 3, 0, 2, 4100),
    "shifted4k": (4096, 6, 0, 4, 8200),
    "small16x64": (1024, 48, 0, 32, 65600),  # 16 adjacent 64 byte reads
    "contig1024": (1024, 3, 0, 2, 4100),     # equal length (1024 bytes), disjoint pages, one read
    "full32k": (32768, 27, 0, 18, 36900),
    "close": PHASES["close"],
}


class Parser(argparse.ArgumentParser):
    def error(self, message):
        # argparse's default diagnostic echoes invalid arguments, including paths.
        self.print_usage(sys.stderr)
        self.exit(2, "Invalid arguments. Supply all four live options together or none.\n")


def arguments(argv):
    parser = Parser(prog="s3_report.py", description=__doc__, allow_abbrev=False)
    parser.add_argument("--build-dir", required=True, metavar="DIR")
    parser.add_argument("--output", required=True, metavar="DIR")
    parser.add_argument("--allow-live-s3-read", action="store_true")
    parser.add_argument("--bucket")
    parser.add_argument("--region", choices=[REGION])
    parser.add_argument("--profile", help="Live only: select the CRT default chain profile via AWS_PROFILE")
    parser.add_argument("--sweep", action="store_true", help="Run the fixed read-geometry sweep (1+7 sessions)")
    options = [arg.partition("=")[0] for arg in argv if arg.startswith("--")]
    if len(options) != len(set(options)):
        parser.error("duplicate option")
    args = parser.parse_args(argv)
    if not args.build_dir or not args.output:
        parser.error("empty directory")
    if args.allow_live_s3_read:
        bucket = args.bucket or ""
        if (args.region != REGION or not re.fullmatch(r"[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]", bucket)
                or any(pair in bucket for pair in ("..", ".-", "-."))
                or not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]*", args.profile or "")):
            parser.error("invalid live options")
    elif any(value is not None for value in (args.bucket, args.region, args.profile)):
        parser.error("missing authorization")
    return args


def environment(profile=None):
    # No ambient secrets, provider overrides, proxy, loader or HDF5 settings.
    env = {"PATH": os.defpath, "LC_ALL": "C", "HOME": "/nonexistent", "AWS_EC2_METADATA_DISABLED": "true"}
    if profile:
        env.update(HOME=str(Path.home()), AWS_PROFILE=profile)
    return env


def check_build(cache, build, live):
    expected = {"CMAKE_HOME_DIRECTORY": str(SOURCE), "CMAKE_CACHEFILE_DIR": str(build),
                "CMAKE_BUILD_TYPE": "Release", "OBJSTORE_WITH_HDF5": "ON", "OBJSTORE_WITH_S3": "ON",
                "OBJSTORE_ENABLE_TEST_HOOKS": "ON", "OBJSTORE_LIVE_S3_READ": "OFF",
                "OBJSTORE_LIVE_S3_SMOKE": "OFF", "OBJSTORE_LIVE_S3_BENCH": "ON" if live else "OFF"}
    for line in cache.decode().splitlines():
        match = re.fullmatch(r"(\w+):\w+=(.*)", line)
        if match and match[1] in expected:
            if expected[match[1]] != match[2]:
                raise ValueError("wrong build")
            expected[match[1]] = None  # Also reject duplicates.
    if any(expected.values()):
        raise ValueError("incomplete build")


def phase_counts(sweep, live):
    table = SWEEP_PHASES if sweep else PHASES
    if live:
        return table
    # The retained live commit has a dense leaf. The loopback seed now
    # writes a bitmap and nine page slots instead, fetched once at open.
    *counts, body = table["open"]
    return {**table, "open": (*counts, body - 12320 + 64 + 9 * 48)}


def samples(raw, sweep=False, live=False):
    # Only the collector's canonical ASCII representation can reach the output file.
    phase_table = phase_counts(sweep, live)
    count = SWEEP_TRIALS + 1 if sweep else 4
    lines = raw.decode("ascii").split("\n")
    if len(lines) != count * len(phase_table) + 2 or lines[0] != (SWEEP_HEADER if sweep else HEADER) or lines[-1]:
        raise ValueError("invalid header or incomplete run")
    trials = []
    rows = iter(lines[1:-1])
    for trial in range(count):
        phases = {}
        for phase, (logical, heads, gets, ranges, body) in phase_table.items():
            calls = heads + gets + ranges
            prefix = [trial, phase, logical, *([SWEEP_OFFSETS[phase]] if sweep else []),
                      calls, 0, 0, 0, 0, calls, heads, gets, ranges, 0, 0, 0, body, 0]
            fields = next(rows).split(",")
            if fields[:-5] != list(map(str, prefix)) or not all(
                    re.fullmatch(r"0|[1-9][0-9]{0,11}", t) for t in fields[-5:]):
                raise ValueError("unexpected sample")
            timers = tuple(map(int, fields[-5:]))
            acquire, median, p95, stream, elapsed = timers
            if not elapsed or acquire + stream > elapsed:
                raise ValueError("invalid elapsed time")
            if calls:
                # Bound the sum using positive TTFBs, the two middle values
                # (even n uses their floored mean), and nearest-rank p95.
                below = (calls - 1) // 2
                tail = calls // 20 + 1
                minimum = below + (calls - below - tail) * median + tail * p95
                if not acquire or not 0 < median <= p95 or stream < minimum:
                    raise ValueError("invalid HTTP times")
            elif any(timers[:-1]):
                raise ValueError("unattributed HTTP time")
            phases[phase] = timers
        trials.append(phases)
    if sum(times[-1] for trial in trials for times in trial.values()) > TIMEOUT * 10**9:
        raise ValueError("exceeded run time")
    return trials


def cost(count):
    return format(RATE * count, "f")


def summary(trials, sweep=False, live=False):
    phase_table = phase_counts(sweep, live)
    text = io.StringIO()
    writer = csv.writer(text, lineterminator="\n")
    writer.writerow(["phase", "logical_bytes", "s3_head_200_calls", "s3_get_200_calls", "s3_get_206_calls",
                     "response_2xx_bytes", "s3_read_total_calls", "request_usd"] +
                    [f"{timer}_{stat}" for timer in TIMERS for stat in ("min", "median", "max")])
    totals = tuple(map(sum, zip(*phase_table.values())))
    for phase, counts in [*phase_table.items(), ("session", totals)]:
        calls = sum(counts[1:4])
        row = [phase, *counts, calls, cost(calls)]
        for i, timer in enumerate(TIMERS):
            if phase != "session":
                values = [trial[phase][i] for trial in trials[1:]]
            elif timer.startswith("ttfb_"):
                # Phase quantiles cannot be pooled without the individual events.
                row.extend([""] * 3)
                continue
            else:
                values = [sum(t[i] for t in trial.values()) for trial in trials[1:]]
            values.sort()  # Odd count (3 or 7) of measured trials: the middle value is the median.
            row.extend([values[0], values[len(values) // 2], values[-1]])
        writer.writerow(row)
    return text.getvalue().encode(), sum(totals[1:4])


def provenance():
    def git(*args):
        return subprocess.run(["git", *args], cwd=SOURCE, env=environment(), check=True, timeout=30,
                              stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout
    commit = git("rev-parse", "HEAD").strip().decode("ascii")
    if not re.fullmatch(r"[a-f0-9]{40}|[a-f0-9]{64}", commit):
        raise ValueError("invalid revision")
    return {"commit": commit, "dirty": bool(git("status", "--porcelain", "--untracked-files=normal"))}


def utc():
    return datetime.now(timezone.utc).isoformat().replace("+00:00", "Z")


def run(args):
    build = Path(args.build_dir).resolve()
    live = args.allow_live_s3_read
    cache = (build / "CMakeCache.txt").read_bytes()
    check_build(cache, build, live)
    binary = build / ("bench_s3_live" if live else "bench_s3_loopback")
    if binary.is_symlink() or not binary.is_file():
        raise ValueError("missing executable")
    cmd = [binary]
    if live:
        cmd.extend(["--allow-live-s3-read", args.bucket, REGION])
    if args.sweep:
        cmd.append("--sweep")
    measured = SWEEP_TRIALS if args.sweep else 3
    manifest = {"mode": "live" if live else "loopback", "source": provenance(),
                "warmup_trial": 0, "measured_trials": list(range(1, measured + 1)), "binary": binary.name,
                "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
                "runner_sha256": hashlib.sha256(RUNNER.read_bytes()).hexdigest(),
                "cmake_cache_sha256": hashlib.sha256(cache).hexdigest()}
    output = Path(args.output)
    output.mkdir(mode=0o700, parents=True, exist_ok=False)
    manifest["start_utc"] = utc()
    result = subprocess.run(cmd, cwd=build, env=environment(args.profile), timeout=TIMEOUT, check=True,
                            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    manifest["end_utc"] = utc()
    raw = result.stdout
    report, calls = summary(samples(raw, args.sweep, live), args.sweep, live)
    manifest["pricing"] = {
        "scope": "Request-only estimate; no transfer costs or invoice amounts",
        "basis": "live reads" if live else "modeled loopback reads",
        "service": "AWS S3 Standard", "region": REGION, "usage_type": "USE2-Requests-Tier2",
        "url": "https://pricing.us-east-1.amazonaws.com/offers/v1.0/aws/AmazonS3/current/us-east-2/index.json",
        "publicationDate": "2026-12-14T23:07:27Z", "usd_per_get_or_head": cost(1),
        "measured_session": {"requests": calls, "usd": cost(calls)},
        "measured_trials": {"requests": measured * calls, "usd": cost(measured * calls)},
        "full_run_including_warmup": {"requests": (measured + 1) * calls, "usd": cost((measured + 1) * calls)},
    }
    if args.sweep:
        manifest["experiment"] = "sweep"
    manifest["files"] = {}
    for name, data in (("samples.csv", raw), ("summary.csv", report)):
        with (output / name).open("xb") as f:
            f.write(data)
        manifest["files"][name] = {"sha256": hashlib.sha256(data).hexdigest(), "bytes": len(data)}
    pending = output / "manifest.tmp"
    with pending.open("x", encoding="ascii") as f:
        json.dump(manifest, f, indent=2, sort_keys=True)
        f.write("\n")
    pending.rename(output / "manifest.json")


def main(argv=None):
    args = arguments(sys.argv[1:] if argv is None else argv)
    try:
        run(args)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError):
        # Exceptions can include raw CLI values, child output or private paths.
        print("S3 report incomplete; check build, output directory and benchmark. No retry.", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
