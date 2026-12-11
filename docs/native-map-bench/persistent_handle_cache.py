#!/usr/bin/env python3
"""Rerun the corrected lookup harness against the retained persistent-handle pair.

All output is external. Stages are sequential: build, check, timings (one cache
and operation per invocation), trace, audit. Trace/check timings are not evidence.
The previous artifact directory must contain the repaired, sealed experiment.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import platform
import re
import shlex
import statistics
import subprocess
import sys
import time

sys.dont_write_bytecode = True
VARIANTS = ("baseline", "persistent")
CACHES = (0, 1, 8, 64)
OPS = ("get", "exists")
N, NLOOK, PASSES = 100000, 20000, 4
FIXTURE = "bytes_n100000_v64.h5"


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def load(path):
    return json.loads(path.read_text())


def save(path, value):
    with path.open("x") as stream:
        json.dump(value, stream, indent=2)
        stream.write("\n")


def env(out, previous, variant, **extra):
    # Driver or connector overrides would make this a different experiment.
    result = {k: v for k, v in os.environ.items()
              if not k.startswith("HDF5_") and k not in ("LD_PRELOAD", "LD_LIBRARY_PATH", "LOOKUP_CHECK_BAD_AT")}
    return dict(result, LD_LIBRARY_PATH=str(previous / variant), TMPDIR=str(out / "tool-tmp"), **extra)


def run(out, stem, argv, *, environment=None, expected=0, cwd=None):
    """Reuse completed receipts, never silently rerun a completed measurement."""
    argv = [str(arg) for arg in argv]
    log, receipt = out / (stem + ".txt"), out / (stem + ".json")
    if receipt.exists():
        value = load(receipt)
        assert value["argv"] == argv and value["expected_exit"] == expected
        assert value["exit_code"] == expected and value["log_sha256"] == sha(log), stem
        return log.read_text()
    if log.exists():
        raise RuntimeError(f"Indeterminate step: inspect {log} before retrying")
    started = time.monotonic()
    with log.open("x") as stream:
        stream.write("# " + shlex.join(argv) + "\n")
        stream.flush()
        result = subprocess.run(argv, cwd=cwd or out, env=environment,
                                stdout=stream, stderr=subprocess.STDOUT)
    save(receipt, {"argv": argv, "exit_code": result.returncode, "expected_exit": expected,
                   "duration_seconds": time.monotonic() - started, "log_sha256": sha(log)})
    if result.returncode != expected:
        raise RuntimeError(f"exit {result.returncode}: {log}\n{log.read_text()[-6000:]}")
    return log.read_text()


def validate(out):
    meta = load(out / "manifest.json")
    for key, expected in meta["inputs"].items():
        assert sha(Path(key)) == expected, key
    for key, expected in meta["outputs"].items():
        assert sha(out / key) == expected, key
    return meta, Path(meta["previous"])


def build(repo, previous, out, trials):
    assert not out.is_relative_to(repo)
    out.mkdir(parents=True, exist_ok=False)
    (out / "tool-tmp").mkdir()
    old = load(previous / "manifest.json")
    base = Path(old["base_build"])
    inputs = {}

    def seal(path, expected=None):
        value = sha(path)
        if expected is not None:
            assert value == expected, path
        inputs[str(path)] = value

    seal(previous / "manifest.json")
    seal(previous / "data.json")
    seal(previous / FIXTURE, load(previous / "data.json")[FIXTURE]["sha256"])
    seal(base / "src/H5pubconf.h", old["header_sha256"])
    seal(previous / "map_handle_check_v2", load(previous / "focused-v2-passed.json")["binary_sha256"])
    seal(previous / "map_heap_inspect", old["tools"]["map_heap_inspect"])
    for v in VARIANTS:
        seal(previous / v / "libhdf5.so.1000", old["variants"][v]["library"])
        for name, expected in old["variants"][v]["sources"].items():
            seal(previous / v / name, expected)
    spec = importlib.util.spec_from_file_location("persistent_source", repo / "docs/native-map-bench/persistent_handles.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    generated = module.variant_sources(repo)
    for v in VARIANTS:
        for name, text in generated[v].items():
            assert text == (previous / v / name).read_text(), (v, name)
    for name in ("H5Mnative.c", "H5Mbtree.c", "H5Mnativeprivate.h"):
        seal(repo / "src" / name)
    outputs = {}
    names = ("map_lookup_profile", "map_lookup_profile_check", "map_cache_trace")
    for name in names:
        path = repo / "docs/native-map-bench" / (name + ".c")
        seal(path)
        (out / path.name).write_bytes(path.read_bytes())
        outputs[path.name] = sha(out / path.name)
    (out / Path(__file__).name).write_bytes(Path(__file__).read_bytes())
    outputs[Path(__file__).name] = sha(out / Path(__file__).name)
    flags = ["cc", "-O2", "-g", "-DNDEBUG", "-D_POSIX_C_SOURCE=200809L",
             "-DH5_BUILT_AS_DYNAMIC_LIB", "-Wall", "-Wextra", "-Werror",
             "-I" + str(repo / "src"), "-I" + str(base / "src"),
             "-I" + str(repo / "src/H5FDsubfiling")]
    for name in names:
        run(out, name + ".compile", flags + ["-MMD", "-MF", out / (name + ".d"), out / (name + ".c"),
            "-L" + str(base / "bin"), "-Wl,-rpath," + str(base / "bin"), "-lhdf5", "-lm", "-ldl", "-o", out / name])
        outputs[name] = sha(out / name)
        # Record every non-system header used by the fresh public-API harnesses.
        dependencies = shlex.split((out / (name + ".d")).read_text().replace("\\\n", " ").split(":", 1)[1])
        for dependency in dependencies:
            path = Path(dependency)
            if not path.is_relative_to(out):
                seal(path)
    save(out / "manifest.json", {"previous": str(previous), "base_build": str(base),
        "trials": trials, "cpu": min(os.sched_getaffinity(0)), "inputs": inputs, "outputs": outputs,
        "platform": platform.platform(), "compiler": subprocess.check_output(["cc", "--version"], text=True).splitlines()[0],
        "entries": N, "lookups": NLOOK, "passes": PASSES, "value_bytes": 64,
        "caches_mib": CACHES, "operations": OPS,
        "removed_environment_keys": sorted(k for k in os.environ if k.startswith("HDF5_") or k in ("LD_PRELOAD", "LD_LIBRARY_PATH", "LOOKUP_CHECK_BAD_AT")),
        "scope": "Retained historical controlled libraries, fresh corrected harness; not a current-HEAD library rebuild"})
    print("Built the corrected harness, call-count checker and cache diagnostic; all retained sources and hashes match.", flush=True)


def command(out, previous, tool, op, cache, *, nlook=NLOOK, passes=PASSES, pattern="random"):
    return [out / tool, "lookup", previous / FIXTURE, N, nlook, passes, op, pattern, cache, 64]


def parse(text, op, *, nlook=NLOOK, passes=PASSES):
    rows = [dict(re.findall(r"(\w+)=([^\s]+)", line)) for line in text.splitlines() if line.startswith("op=")]
    assert len(rows) == passes
    for p, row in enumerate(rows, 1):
        assert (row["op"], int(row["pass"]), int(row["lookups"]), row["verified"]) == (op, p, nlook, "yes"), row
        assert float(row["per_op"]) > 0 and 0 <= float(row["mdc_hit_rate"]) <= 1
    return rows


def check(out):
    meta, previous = validate(out)
    count = 0
    for v in VARIANTS:
        environment = env(out, previous, v)
        for tool in ("map_lookup_profile", "map_lookup_profile_check", "map_cache_trace"):
            text = run(out, f"ldd-{v}-{tool}", ["ldd", out / tool], environment=environment)
            assert str(previous / v / "libhdf5.so.1000") in text
        directory = out / ("lifetime-" + v)
        directory.mkdir(exist_ok=True)
        text = run(out, "lifetime-" + v, [previous / "map_handle_check_v2", int(v == "persistent")],
                   environment=environment, cwd=directory)
        assert "All persistent-handle checks passed." in text and not list(directory.glob("*.h5"))
        text = run(out, "heap-" + v, [previous / "map_heap_inspect", previous / FIXTURE], environment=environment)
        row = json.loads(next(line for line in text.splitlines() if line.startswith("{")))
        assert row["checksums"] == 1 and row["max_direct_size"] == 65536 and row["max_man_size"] == 4096
        for op in OPS:
            for cache in CACHES:
                text = run(out, f"count-{v}-{op}-c{cache}", command(out, previous, "map_lookup_profile_check", op, cache), environment=environment)
                parse(text, op)
                assert (f"Lookup check passed: timed_get={NLOOK * PASSES if op == 'get' else 0} "
                        f"timed_exists={NLOOK * PASSES if op == 'exists' else 0} untimed_exists=1") in text
                count += 1
            for pattern in ("random", "same"):
                marker = "FAILED memcmp(" if op == "get" else "FAILED exs[i] "
                for bad_at in range(21):
                    text = run(out, f"bad-{v}-{op}-{pattern}-{bad_at}",
                        command(out, previous, "map_lookup_profile_check", op, 0, nlook=7, passes=3, pattern=pattern),
                        environment=env(out, previous, v, LOOKUP_CHECK_BAD_AT=str(bad_at)), expected=2)
                    assert marker in text and text.count("verified=yes") == bad_at // 7
    validate(out)
    save(out / "checks-passed.json", {"full_workload_call_count_runs": count, "fault_rejections": 168,
        "lifetime_groups_per_variant": 24, "variants": VARIANTS, "trace_or_checked_times_used": False})
    print(f"{count} full-workload call-count checks, 168 bad-output rejections, and both 24-group lifetime checks passed.", flush=True)


def paired(values):
    ratios = [a / b for a, b in zip(values["persistent"], values["baseline"])]
    return {"medians": {v: statistics.median(values[v]) for v in VARIANTS},
            "paired_percent": 100 * (statistics.median(ratios) - 1),
            "paired_range_percent": [100 * (min(ratios) - 1), 100 * (max(ratios) - 1)],
            "faster_pairs": sum(ratio < 1 for ratio in ratios), "values": values}


def summarize(logs, op, cache):
    fields = {f: {v: [] for v in VARIANTS} for f in ("first_us", "later_us", "open_us")}
    by_pass = [{v: [] for v in VARIANTS} for _ in range(PASSES)]
    final_cache = {v: [] for v in VARIANTS}
    for v in VARIANTS:
        for text in logs[v]:
            rows = parse(text, op)
            if cache:
                assert all(int(row["mdc_max"]) == cache * 1024 * 1024 for row in rows)
            if cache == 64:
                assert all(float(row["mdc_hit_rate"]) == 1 for row in rows[1:])
            times = [float(row["per_op"]) for row in rows]
            fields["first_us"][v].append(times[0])
            fields["later_us"][v].append(statistics.median(times[1:]))
            fields["open_us"][v].append(float(re.search(r"open file\+map: ([0-9.]+) us", text)[1]))
            for p, value in enumerate(times):
                by_pass[p][v].append(value)
            final_cache[v].append([{key: row[key] for key in ("mdc_max", "mdc_cur", "mdc_entries", "mdc_hit_rate")} for row in rows])
    return {"operation": op, "cache_mib": cache, "trials": len(logs["baseline"]),
            **{field: paired(values) for field, values in fields.items()},
            "passes": [paired(values) for values in by_pass], "cache_per_pass": final_cache}


def timings(out, op, cache, trial_stop=None):
    meta, previous = validate(out)
    assert (out / "checks-passed.json").exists()
    stop = meta["trials"] if trial_stop is None else trial_stop
    if not 1 <= stop <= meta["trials"]:
        raise ValueError("trial-stop must be within the configured trials")
    logs = {v: [] for v in VARIANTS}
    for trial in range(stop):
        for v in VARIANTS if trial % 2 == 0 else VARIANTS[::-1]:
            text = run(out, f"timing-{op}-c{cache}-{v}-t{trial}",
                ["taskset", "-c", meta["cpu"]] + command(out, previous, "map_lookup_profile", op, cache),
                environment=env(out, previous, v))
            logs[v].append(text)
    validate(out)
    if stop < meta["trials"]:
        print(f"{op} cache={cache}: trials 0..{stop - 1} completed; receipts retained.", flush=True)
        return
    result = summarize(logs, op, cache)
    save(out / f"summary-{op}-c{cache}.json", result)
    print(json.dumps({"operation": op, "cache_mib": cache,
        "first": result["first_us"], "later": result["later_us"]}), flush=True)


def trace(out):
    meta, previous = validate(out)
    assert all((out / f"summary-{op}-c{cache}.json").exists() for op in OPS for cache in CACHES)
    results = []
    for op in OPS:
        for v in VARIANTS:
            text = run(out, f"trace-{op}-{v}", ["taskset", "-c", meta["cpu"]] +
                command(out, previous, "map_cache_trace", op, 0), environment=env(out, previous, v))
            rows = parse(text, op)
            samples = [dict(re.findall(r"(\w+)=([^\s]+)", line)) for line in text.splitlines() if line.startswith("cache_sample ")]
            assert len(samples) == PASSES * (1 + NLOOK // 100)
            expected = f"Cache trace verified: timed_get={NLOOK * PASSES if op == 'get' else 0} timed_exists={NLOOK * PASSES if op == 'exists' else 0} untimed_exists=1 samples={len(samples)}"
            assert expected in text
            config = [dict(re.findall(r"(\w+)=([^\s]+)", line)) for line in text.splitlines() if line.startswith("cache_config ")]
            assert len(config) == 1 and int(config[0]["epoch_length"]) == 50000
            changes, ends = [], []
            last = None
            for sample in samples:
                if sample["maximum"] != last:
                    changes.append(sample)
                    last = sample["maximum"]
                if int(sample["lookup"]) == NLOOK:
                    ends.append(sample)
            # Snapshot queries do not change any cache outcome at pass boundaries.
            timing_rows = load(out / f"summary-{op}-c0.json")["cache_per_pass"][v][0]
            for end, row in zip(ends, timing_rows):
                assert (end["maximum"], end["current"], end["entries"]) == (row["mdc_max"], row["mdc_cur"], row["mdc_entries"])
                assert abs(float(end["hit"]) - float(row["mdc_hit_rate"])) < 0.000051
            results.append({"operation": op, "variant": v, "configuration": config[0],
                "size_changes": changes, "pass_ends": ends, "samples": samples,
                "timing_values_used": False, "cache_outcomes_match_uninstrumented": True})
    validate(out)
    save(out / "cache-traces.json", results)
    print(json.dumps([{k: v for k, v in row.items() if k != "samples"} for row in results], indent=2), flush=True)


def audit(out):
    meta, previous = validate(out)
    summaries, receipts = [], 0
    for op in OPS:
        for cache in CACHES:
            logs = {v: [] for v in VARIANTS}
            for v in VARIANTS:
                for trial in range(meta["trials"]):
                    stem = f"timing-{op}-c{cache}-{v}-t{trial}"
                    receipt = load(out / (stem + ".json"))
                    assert receipt["exit_code"] == receipt["expected_exit"] == 0
                    assert sha(out / (stem + ".txt")) == receipt["log_sha256"]
                    logs[v].append((out / (stem + ".txt")).read_text())
                    receipts += 1
            result = summarize(logs, op, cache)
            assert load(out / f"summary-{op}-c{cache}.json") == result
            summaries.append(result)
    for path in out.glob("*.json"):
        value = load(path)
        if isinstance(value, dict) and "log_sha256" in value:
            assert value["exit_code"] == value["expected_exit"] and sha(path.with_suffix(".txt")) == value["log_sha256"]
    assert load(out / "checks-passed.json")["fault_rejections"] == 168
    assert len(load(out / "cache-traces.json")) == 4
    save(out / "timings.json", summaries)
    save(out / "audit-passed.json", {"timing_processes": receipts, "timed_passes": receipts * PASSES,
        "timed_map_calls": receipts * PASSES * NLOOK, "cases": len(summaries),
        "all_timing_summaries_recomputed": True, "all_receipt_logs_hashed": True,
        "sealed_inputs_unchanged": True, "diagnostic_times_used": False})
    print(f"Audit passed: {receipts} timing processes, {receipts * PASSES} verified passes; all inputs unchanged.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", choices=("build", "check", "timings", "trace", "audit"))
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--previous", type=Path)
    parser.add_argument("--trials", type=int, default=8)
    parser.add_argument("--operation", choices=OPS)
    parser.add_argument("--cache", type=int, choices=CACHES)
    parser.add_argument("--trial-stop", type=int, help="run/reuse trials before this index; repeat with a larger stop to continue")
    args = parser.parse_args()
    repo, out = Path(__file__).resolve().parents[2], args.output.resolve()
    if out.is_relative_to(repo) or not 2 <= args.trials <= 20:
        parser.error("external output required; trials must be 2..20")
    if args.stage == "build":
        if args.previous is None:
            parser.error("build requires --previous")
        build(repo, args.previous.resolve(), out, args.trials)
    elif args.stage == "timings":
        if args.operation is None or args.cache is None:
            parser.error("timings requires --operation and --cache")
        timings(out, args.operation, args.cache, args.trial_stop)
    else:
        {"check": check, "trace": trace, "audit": audit}[args.stage](out)


if __name__ == "__main__":
    main()
