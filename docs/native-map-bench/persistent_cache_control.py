#!/usr/bin/env python3
"""Control the cache epoch reset policy after persistent_handle_cache.py stages.

Use the same external --output directory. Run build, timings for each operation,
trace, then audit. Only the first pass resets cache hit-rate/resize-epoch counters.
The normal harness remains unchanged. These controls are reported separately.
"""
import argparse
from pathlib import Path
import importlib.util
import json
import re
import statistics
import sys

sys.dont_write_bytecode = True
REPO = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("control_support", Path(__file__).with_name("persistent_handle_cache.py"))
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
ROOT = OUT = None


def context():
    meta, previous = m.validate(ROOT)
    return meta, previous


def build():
    meta, previous = context()
    OUT.mkdir()
    (OUT / "map_lookup_profile.c").write_bytes((ROOT / "map_lookup_profile.c").read_bytes())
    (OUT / Path(__file__).name).write_bytes(Path(__file__).read_bytes())
    source = REPO / "docs/native-map-bench/map_lookup_continuous.c"
    (OUT / source.name).write_bytes(source.read_bytes())
    trace = (ROOT / "map_cache_trace.c").read_text()
    old = "    result = H5Freset_mdc_hit_rate_stats(file);"
    assert trace.count(old) == 1
    trace = "/* CONTROL: only the first pass resets the resize epoch. */\n" + trace.replace(
        old, "    result = trace_pass == 0 ? H5Freset_mdc_hit_rate_stats(file) : 0;", 1)
    (OUT / "map_cache_trace_continuous.c").write_text(trace)
    command = m.load(ROOT / "map_lookup_profile.compile.json")["argv"]
    for name in ("map_lookup_continuous", "map_cache_trace_continuous"):
        replacements = {str(ROOT / "map_lookup_profile.c"): str(OUT / (name + ".c")),
                        str(ROOT / "map_lookup_profile.d"): str(OUT / (name + ".d")),
                        str(ROOT / "map_lookup_profile"): str(OUT / name)}
        args = [replacements.get(arg, arg) for arg in command]
        m.run(OUT, name + ".compile", args)
    hashes = {path.name: m.sha(path) for path in OUT.iterdir() if path.is_file()}
    m.save(OUT / "manifest.json", {"parent_manifest_sha256": m.sha(ROOT / "manifest.json"),
        "source": str(source), "source_sha256": m.sha(source), "files_sha256": hashes,
        "definition": "One real reset before pass one; later harness reset calls are no-ops. All lookup loops and saved-result verification are unchanged."})
    print("Continuous-epoch control binaries compiled successfully with strict warnings.", flush=True)


def validate():
    meta, previous = context()
    manifest = m.load(OUT / "manifest.json")
    assert m.sha(ROOT / "manifest.json") == manifest["parent_manifest_sha256"]
    assert m.sha(Path(manifest["source"])) == manifest["source_sha256"]
    for name, digest in manifest["files_sha256"].items():
        assert m.sha(OUT / name) == digest, name
    return meta, previous


def summarize(logs, op):
    summary = m.summarize(logs, op, 0)
    all_passes = {v: [statistics.mean(float(row["per_op"]) for row in m.parse(text, op))
                      for text in logs[v]] for v in m.VARIANTS}
    summary["all_passes_us"] = m.paired(all_passes)
    return summary


def timings(op):
    meta, previous = validate()
    logs = {v: [] for v in m.VARIANTS}
    for trial in range(meta["trials"]):
        for v in m.VARIANTS if trial % 2 == 0 else m.VARIANTS[::-1]:
            args = ["taskset", "-c", meta["cpu"], OUT / "map_lookup_continuous", "lookup",
                    previous / m.FIXTURE, m.N, m.NLOOK, m.PASSES, op, "random", 0, 64]
            text = m.run(OUT, f"timing-{op}-{v}-t{trial}", args, environment=m.env(ROOT, previous, v))
            assert "Epoch control verified: real_resets=1 skipped_resets=3" in text
            logs[v].append(text)
    summary = summarize(logs, op)
    m.save(OUT / ("summary-" + op + ".json"), summary)
    validate()
    print(op, json.dumps({"per_pass_paired_percent": [row["paired_percent"] for row in summary["passes"]],
                         "all_passes": summary["all_passes_us"]}), flush=True)


def trace():
    meta, previous = validate()
    rows = []
    for op in m.OPS:
        for v in m.VARIANTS:
            text = m.run(OUT, f"trace-{op}-{v}", ["taskset", "-c", meta["cpu"],
                OUT / "map_cache_trace_continuous", "lookup", previous / m.FIXTURE, m.N,
                m.NLOOK, m.PASSES, op, "random", 0, 64], environment=m.env(ROOT, previous, v))
            samples = [dict(re.findall(r"(\w+)=([^\s]+)", line)) for line in text.splitlines()
                       if line.startswith("cache_sample ")]
            assert len(samples) == 804 and "Cache trace verified:" in text
            changes, ends, last = [], [], None
            for sample in samples:
                if sample["maximum"] != last:
                    changes.append(sample)
                    last = sample["maximum"]
                if int(sample["lookup"]) == m.NLOOK:
                    ends.append(sample)
            expected = m.load(OUT / ("summary-" + op + ".json"))["cache_per_pass"][v][0]
            for end, row in zip(ends, expected):
                assert (end["maximum"], end["current"], end["entries"]) == (row["mdc_max"], row["mdc_cur"], row["mdc_entries"])
                assert abs(float(end["hit"]) - float(row["mdc_hit_rate"])) < 0.000051
            rows.append({"operation": op, "variant": v, "changes": changes, "pass_ends": ends,
                         "cache_outcomes_match_uninstrumented": True, "samples": samples})
    m.save(OUT / "traces.json", rows)
    for path in OUT.glob("*.json"):
        value = m.load(path)
        if isinstance(value, dict) and "log_sha256" in value:
            assert value["exit_code"] == value["expected_exit"] and m.sha(path.with_suffix(".txt")) == value["log_sha256"]
    validate()
    processes = len(m.OPS) * len(m.VARIANTS) * meta["trials"]
    m.save(OUT / "verified-results.json", {"native_timing_processes": processes,
        "verified_timed_passes": processes * m.PASSES,
        "timed_map_calls": processes * m.PASSES * m.NLOOK,
        "diagnostic_runs": len(m.OPS) * len(m.VARIANTS), "diagnostic_times_used": False,
        "all_hashes_intact": True, "sampling_resolution_lookups": 100,
        "only_difference_from_corrected_harness": "Do not reset cache epoch at later pass boundaries."})
    print(json.dumps([{key: value for key, value in row.items() if key != "samples"} for row in rows], indent=2), flush=True)


def audit():
    meta, previous = validate()
    for op in m.OPS:
        logs = {v: [] for v in m.VARIANTS}
        for v in m.VARIANTS:
            for trial in range(meta["trials"]):
                stem = f"timing-{op}-{v}-t{trial}"
                receipt = m.load(OUT / (stem + ".json"))
                assert receipt["exit_code"] == 0 and m.sha(OUT / (stem + ".txt")) == receipt["log_sha256"]
                text = (OUT / (stem + ".txt")).read_text()
                assert "Epoch control verified: real_resets=1 skipped_resets=3" in text
                logs[v].append(text)
        assert summarize(logs, op) == m.load(OUT / ("summary-" + op + ".json"))
    assert len(m.load(OUT / "traces.json")) == 4
    assert m.load(OUT / "verified-results.json")["diagnostic_times_used"] is False
    processes = len(m.OPS) * len(m.VARIANTS) * meta["trials"]
    print(f"Continuous control audit passed: all {processes} native process summaries recomputed from hashed logs.", flush=True)


def main():
    global ROOT, OUT
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", choices=("build", "timings", "trace", "audit"))
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--operation", choices=m.OPS)
    args = parser.parse_args()
    ROOT = args.output.resolve()
    OUT = ROOT / "continuous-control"
    if ROOT.is_relative_to(REPO):
        parser.error("output must be external")
    if args.stage == "timings":
        if args.operation is None:
            parser.error("timings requires --operation")
        timings(args.operation)
    else:
        {"build": build, "trace": trace, "audit": audit}[args.stage]()


if __name__ == "__main__":
    main()
