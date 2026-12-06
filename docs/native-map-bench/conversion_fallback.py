#!/usr/bin/env python3
"""Measure the genuine-conversion fallback against retained, verified library variants.

See conversion-fallback-report.md. All binaries, data and results are external.
Native timing cases run sequentially; do not run builds or profilers beside them.
The "both" mode avoids concealing fallback cost with a no-op key conversion.
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import platform
import shutil
import statistics
import subprocess
import sys

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location(
    "conversion_fastpath", Path(__file__).with_name("conversion_fastpath.py"))
fp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fp)

CASES = ("identical", "integer_endian", "integer_width", "float_width", "string_padding", "string_width")
VARIANTS = ("baseline", "fast")
ENTRIES = (10000, 100000)
MODES = ("both", "value")


def save(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n")


def load(path):
    return json.loads(path.read_text())


def prepare(repo, base, libraries, out):
    # Frozen libraries retain precisely the comparison from the original experiment.
    # Hashes, copied sources and their original compilation/link provenance must agree.
    original = fp.manifest(libraries)
    sources = fp.variant_sources((repo / "src/H5Mnative.c").read_text())
    assert fp.digest(repo / "src/H5T.c") == original["datatype_source_sha256"]
    assert "-O2" in original["compile_command"] and "-DNDEBUG" in original["compile_command"]
    out.mkdir(parents=True, exist_ok=False)
    for variant in VARIANTS:
        old = libraries / variant
        info = original["variants"][variant]
        assert fp.digest(old / "libhdf5.so.1000") == info["library_sha256"]
        assert fp.digest(old / "H5Mnative.c") == info["source_sha256"]
        assert (old / "H5Mnative.c").read_text() == sources[variant]
        directory = out / variant
        directory.mkdir()
        for filename in ("libhdf5.so.1000", "H5Mnative.c", "source.diff", "compile.txt", "link.txt"):
            shutil.copy2(old / filename, directory / filename)
    save(out / "original-library-manifest.json", original)
    libs = ["-L" + str(base / "bin"), "-Wl,-rpath," + str(base / "bin"), "-lhdf5", "-lm", "-ldl"]
    fp.heap.run(fp.heap.tool_flags(repo, base) + ["-Wall", "-Wextra", "-Wconversion", "-Werror",
                str(repo / "docs/native-map-bench/map_convert_bench.c")] + libs +
                ["-o", str(out / "map_convert_bench")], out / "harness-build.txt")
    shutil.copy2(base / "bin/native_map_convert", out / "native_map_convert")
    manifest = {"library_provenance": str(libraries / "manifest.json"),
                "library_manifest_sha256": fp.digest(libraries / "manifest.json"),
                "variants": original["variants"], "base_build": str(base),
                "header_sha256": fp.digest(base / "src/H5pubconf.h"),
                "datatype_source_sha256": fp.digest(repo / "src/H5T.c"),
                "tools_sha256": {name: fp.digest(out / name) for name in
                                 ("map_convert_bench", "native_map_convert")},
                "benchmark_source_sha256": fp.digest(repo / "docs/native-map-bench/map_convert_bench.c"),
                "driver_source_sha256": fp.digest(Path(__file__)),
                "platform": platform.platform(), "compiler": original["compiler"],
                "cpus_allowed": sorted(os.sched_getaffinity(0)), "cache_mib": 64}
    save(out / "manifest.json", manifest)
    for variant in VARIANTS:
        result = fp.heap.run(["ldd", out / "map_convert_bench"], out / variant / "loaded-library.txt",
                             env=fp.env_for(out, variant))
        assert str(out / variant / "libhdf5.so.1000") in result.stdout
        directory = out / variant / "regression"
        directory.mkdir()
        result = fp.heap.run([out / "native_map_convert"], directory / "result.txt", cwd=directory,
                             env=fp.env_for(out, variant))
        assert result.stdout.count(" PASSED") == 18
    print("Prepared frozen -O2 -DNDEBUG variants; all 18 conversion regression groups passed in both.",
          flush=True)


def validate(out):
    fp.validate_binaries(out)
    meta = load(out / "manifest.json")
    for v in VARIANTS:
        assert fp.digest(out / v / "H5Mnative.c") == meta["variants"][v]["source_sha256"]


def data_path(out, case, entries):
    return out / f"{case}_n{entries}.h5"


def generate(out):
    validate(out)
    if (out / "data.json").exists():
        raise RuntimeError("Data already generated; use a new output directory")
    data = {}
    for case in CASES:
        for entries in ENTRIES:
            path = data_path(out, case, entries)
            fp.heap.run([out / "map_convert_bench", "build", path, entries, case],
                        out / f"generate_{case}_n{entries}.txt", env=fp.env_for(out, "baseline"))
            data[path.name] = {"sha256": fp.digest(path), "bytes": path.stat().st_size}
        print(f"Generated and independently checked all {case} representations.", flush=True)
    save(out / "data.json", data)


def parse(path, case, mode, entries, lookups, passes):
    rows = [json.loads(s) for s in path.read_text().splitlines() if s.startswith("{")]
    assert len(rows) == passes, path
    for i, row in enumerate(rows, 1):
        assert row["case"] == case and row["mode"] == mode and row["entries"] == entries
        assert row["lookups"] == lookups and row["pass"] == i and row["verified"]
        assert row["mdc_hit_rate"] == 1.0
        assert row["value_equal"] == int(case == "identical")
        assert row["key_equal"] == int(mode == "value" or case == "identical")
    return rows


def command(out, case, mode, entries, lookups, passes):
    return [out / "map_convert_bench", "lookup", data_path(out, case, entries),
            entries, case, mode, lookups, passes]


def timings(out, case, mode, entries, trials, lookups, passes):
    validate(out)
    data = load(out / "data.json")
    path = data_path(out, case, entries)
    assert fp.digest(path) == data[path.name]["sha256"]
    cpu = min(os.sched_getaffinity(0))
    directory = out / f"timings_{case}_{mode}_n{entries}_l{lookups}_t{trials}"
    directory.mkdir()
    expected = {"case": case, "mode": mode, "entries": entries, "trials": trials,
                "lookups": lookups, "passes": passes, "cpu": cpu}
    save(directory / "case.json", expected)
    for trial in range(trials):
        order = VARIANTS if trial % 2 == 0 else VARIANTS[::-1]
        for variant in order:
            log = directory / f"{variant}_trial{trial}.txt"
            fp.heap.run(["taskset", "-c", cpu] + command(out, case, mode, entries, lookups, passes),
                        log, env=fp.env_for(out, variant))
            parse(log, case, mode, entries, lookups, passes)
        print(f"{case} {mode} n={entries}: pair {trial + 1}/{trials} verified", flush=True)
    assert fp.digest(path) == data[path.name]["sha256"]
    save(directory / "complete.json", {"complete": True})


def summary(out):
    validate(out)
    results = []
    for directory in sorted(out.glob("timings_*")):
        if not (directory / "complete.json").is_file():
            raise RuntimeError(f"Incomplete case: {directory}")
        spec = load(directory / "case.json")
        row = {"directory": directory.name, **spec}
        for field in ("wall_us", "cpu_us"):
            values = {}
            for variant in VARIANTS:
                paths = [directory / f"{variant}_trial{i}.txt" for i in range(spec["trials"])]
                assert set(paths) == set(directory.glob(f"{variant}_trial*.txt"))
                values[variant] = [statistics.median(p[field] for p in parse(
                    path, spec["case"], spec["mode"], spec["entries"], spec["lookups"], spec["passes"]))
                    for path in paths]
            ratios = [b / a for a, b in zip(values["baseline"], values["fast"])]
            row[field] = {v: {"median": statistics.median(xs), "range": [min(xs), max(xs)], "trials": xs}
                          for v, xs in values.items()}
            row[field].update(paired_ratio=statistics.median(ratios),
                              paired_percent=100 * (statistics.median(ratios) - 1),
                              paired_range=[min(ratios), max(ratios)], paired_ratios=ratios,
                              fast_slower_pairs=sum(r > 1 for r in ratios))
        results.append(row)
        print(json.dumps({k: v for k, v in row.items() if k != "cpu_us"}))
    save(out / "summary.json", results)


def profile(out, case, mode, entries):
    validate(out)
    lookups = 2000
    directory = out / f"profile_{case}_{mode}_n{entries}"
    assert fp.digest(data_path(out, case, entries)) == load(out / "data.json")[
        data_path(out, case, entries).name]["sha256"]
    directory.mkdir(exist_ok=True)
    if (directory / "complete.json").exists():
        raise RuntimeError(f"Profile already complete: {directory}")
    totals = {}
    for variant in VARIANTS:
        stem = directory / variant
        if not stem.with_suffix(".out").is_file():
            fp.heap.run(["valgrind", "--tool=callgrind", "--instr-atstart=no", "--collect-atstart=no",
                         "--toggle-collect=measured_batch",
                         "--callgrind-out-file=" + str(stem.with_suffix(".out"))]
                        + command(out, case, mode, entries, lookups, 1), stem.with_suffix(".txt"),
                        env=fp.env_for(out, variant))
        parse(stem.with_suffix(".txt"), case, mode, entries, lookups, 1)
        lines = stem.with_suffix(".out").read_text().splitlines()
        assert "events: Ir" in lines and lines.count("part: 1") == 1
        assert sum(s.startswith("part:") for s in lines) == 1, "Multipart profile unsupported"
        recorded = [int(s.split(":", 1)[1]) for s in lines if s.startswith("totals:")]
        assert len(recorded) == 1 and recorded[0] > lookups * 1000, "Empty or incomplete profile"
        totals[variant] = recorded[0]
        assert f"Collected : {recorded[0]}" in stem.with_suffix(".txt").read_text()
        if not stem.with_suffix(".inclusive.txt").is_file():
            fp.heap.run(["callgrind_annotate", "--inclusive=yes", "--threshold=100", "--auto=no",
                         stem.with_suffix(".out")], stem.with_suffix(".inclusive.txt"))
        annotation = stem.with_suffix(".inclusive.txt").read_text()
        assert any("(100.0%)" in s and ":measured_batch " in s for s in annotation.splitlines())
    result = {"case": case, "mode": mode, "entries": entries, "lookups": lookups, "totals": totals,
              "instructions_per_lookup": {v: n / lookups for v, n in totals.items()},
              "delta_per_lookup": (totals["fast"] - totals["baseline"]) / lookups,
              "delta_percent": 100 * (totals["fast"] / totals["baseline"] - 1)}
    assert min(totals.values()) > lookups * 1000, "Empty or incomplete profile"
    save(directory / "complete.json", result)
    print(json.dumps(result), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", choices=("prepare", "generate", "timings", "summary", "profile"))
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--libraries", type=Path)
    parser.add_argument("--base-build", type=Path)
    parser.add_argument("--case", choices=CASES)
    parser.add_argument("--mode", choices=MODES, default="both")
    parser.add_argument("--entries", type=int, choices=ENTRIES, default=10000)
    parser.add_argument("--trials", type=int, default=9)
    parser.add_argument("--lookups", type=int, default=100000)
    parser.add_argument("--passes", type=int, default=3)
    args = parser.parse_args()
    repo, out = Path(__file__).resolve().parents[2], args.output.resolve()
    if out.is_relative_to(repo) or not 1 <= args.trials <= 30 or not 1 <= args.lookups <= 1000000:
        parser.error("Output must be external; trials 1..30 and lookups 1..1000000")
    if not 1 <= args.passes <= 10:
        parser.error("Passes must be 1..10")
    if args.stage == "prepare":
        if args.base_build is None or args.libraries is None:
            parser.error("prepare requires --base-build and --libraries")
        prepare(repo, args.base_build.resolve(), args.libraries.resolve(), out)
    elif args.stage == "generate":
        generate(out)
    elif args.stage == "summary":
        summary(out)
    elif args.case is None:
        parser.error("timings and profile require --case")
    elif args.stage == "timings":
        timings(out, args.case, args.mode, args.entries, args.trials, args.lookups, args.passes)
    else:
        profile(out, args.case, args.mode, args.entries)


if __name__ == "__main__":
    main()
