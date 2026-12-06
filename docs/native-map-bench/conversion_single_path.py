#!/usr/bin/env python3
"""Isolated conversion-path reuse experiment. See conversion-single-path-report.md.

Build all three variants from the same objects; never modify production source.
Run native cases sequentially, with no builds or profilers beside them.
"""
import argparse
import collections
import difflib
import importlib.util
import itertools
import json
import os
from pathlib import Path
import re
import statistics
import sys

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location(
    "conversion_fallback", Path(__file__).with_name("conversion_fallback.py"))
fb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fb)
fp, heap = fb.fp, fb.fp.heap
VARIANTS = ("baseline", "fast", "single")
COMPARISONS = (("single", "fast"), ("single", "baseline"), ("fast", "baseline"))
ORIGINAL_SOURCES = fp.variant_sources


def variant_sources(source):
    sources = ORIGINAL_SOURCES(source)
    fast = sources["fast"]
    old = "    if (H5T_noop_conv(src, dst)) {"
    new = '''    if (NULL == (path = H5T_path_find(src, dst)))
        HGOTO_ERROR(H5E_MAP, H5E_CANTCONVERT, FAIL, "can't find map conversion path");
    if (H5T_path_noop(path)) {'''
    fallback = "    if (NULL == (path = H5T_path_find(src, dst)) || H5T_convert(path, src, dst, 1, 0, 0, buf, bkg) < 0)"
    assert fast.count(old) == fast.count(fallback) == 1
    sources["single"] = fast.replace(old, new).replace(fallback,
        "    if (H5T_convert(path, src, dst, 1, 0, 0, buf, bkg) < 0)")
    return sources


# Reuse the existing build, validation, byte-verification and case machinery with
# an explicit third variant. This process-local setting never alters old scripts.
fp.VARIANTS = fb.VARIANTS = VARIANTS
fp.variant_sources = variant_sources


def build(repo, base, out):
    out.mkdir(parents=True, exist_ok=False)
    fp.build(repo, base, out)
    libs = ["-L" + str(base / "bin"), "-Wl,-rpath," + str(base / "bin"), "-lhdf5", "-lm", "-ldl"]
    for name in ("map_convert_bench", "map_convert_policy"):
        heap.run(heap.tool_flags(repo, base) + ["-Wall", "-Wextra", "-Wconversion", "-Werror",
                 str(repo / f"docs/native-map-bench/{name}.c")] + libs + ["-o", str(out / name)],
                 out / f"{name}-build.txt")
    heap.run(heap.tool_flags(repo, base) + ["-I" + str(out),
             str(repo / "test/native_map_convert.c"), str(repo / "test/h5test.c"),
             str(repo / "test/testframe.c")] + libs + ["-o", str(out / "native_map_convert")],
             out / "native_map_convert-build.txt")
    meta = fp.manifest(out)
    for name in ("map_convert_bench", "map_convert_policy", "native_map_convert", "map_heap_inspect"):
        meta["tools_sha256"][name] = fp.digest(out / name)
    meta.update(driver_source_sha256=fp.digest(Path(__file__)),
                header_sha256=fp.digest(base / "src/H5pubconf.h"),
                supporting_source_sha256={p: fp.digest(repo / p) for p in (
                    "docs/native-map-bench/map_convert_bench.c", "docs/native-map-bench/map_convert_policy.c",
                    "test/native_map.c", "test/native_map_convert.c", "src/H5T.c")},
                helper_sha256={p.name: fp.digest(p) for p in (
                    Path(fb.__file__), Path(fp.__file__), Path(heap.__file__))},
                variant_descriptions={"baseline": "original scratch-buffer conversion",
                                      "fast": "landed separate no-op check",
                                      "single": "resolve once and reuse path"},
                cpus_allowed=sorted(os.sched_getaffinity(0)))
    fb.save(out / "manifest.json", meta)
    source = variant_sources((repo / "src/H5Mnative.c").read_text())["fast"]
    (out / "single/refinement.diff").write_text("".join(difflib.unified_diff(
        source.splitlines(True), (out / "single/H5Mnative.c").read_text().splitlines(True),
        fromfile="landed/H5Mnative.c", tofile="single/H5Mnative.c")))
    print("Built three libraries from common base-build objects and all check programs.", flush=True)


def check(out):
    fb.validate(out)
    if (out / "checks-passed.json").exists():
        raise RuntimeError("Checks already complete")
    sentinels = {"native_map": "All map tests passed.",
                 "native_map_convert": "All map conversion tests passed.",
                 "map_convert_check": "All conversion experiment checks passed.",
                 "map_convert_policy": "All single-path policy probes passed."}
    for variant in VARIANTS:
        env = fp.env_for(out, variant)
        programs = ("map_convert_bench", "native_map", "native_map_convert",
                    "map_convert_check", "map_convert_policy")
        for name in programs:
            loaded = heap.run(["ldd", out / name], out / variant / f"{name}-loaded-library.txt", env=env)
            assert str(out / variant / "libhdf5.so.1000") in loaded.stdout
        for name in programs[1:]:
            directory = out / variant / name
            log = directory / "result.txt"
            receipt = directory / "receipt.json"
            expected = {"binary_sha256": fp.digest(out / name),
                        "library_sha256": fp.digest(out / variant / "libhdf5.so.1000")}
            if log.is_file():
                assert receipt.is_file(), f"Unreceipted check retained; inspect before retry: {log}"
                recorded = fb.load(receipt)
                assert all(recorded[k] == v for k, v in expected.items()), receipt
                assert recorded["result_sha256"] == fp.digest(log), receipt
                text = log.read_text()
                assert sentinels[name] in text, f"Failed check retained; inspect before retry: {log}"
            else:
                directory.mkdir()
                text = heap.run([out / name], log, cwd=directory, env=env).stdout
            assert sentinels[name] in text
            if name == "native_map_convert":
                assert text.count(" PASSED") == 18
            elif name == "map_convert_policy":
                assert text.count("PASS ") == 3
            if not receipt.exists():
                fb.save(receipt, {**expected, "result_sha256": fp.digest(log)})
        print(f"{variant}: native map, 18 conversion groups, focused checks and 3 policy probes passed",
              flush=True)
    fb.save(out / "checks-passed.json", {"variants": VARIANTS, "native_map": True,
            "native_map_convert_groups": 18, "focused_checks": True, "policy_probe_groups": 3})


def data(out, previous):
    fb.validate(out)
    assert (out / "checks-passed.json").is_file()
    if (out / "data.json").exists():
        raise RuntimeError("Data already prepared")
    original = fb.load(previous / "data.json")
    for case in fb.CASES:
        for n in fb.ENTRIES:
            path = fb.data_path(out, case, n)
            old = previous / path.name
            assert fp.digest(old) == original[path.name]["sha256"]
            # A separate hard link prevents old experiment cleanup from losing data;
            # the benchmark always opens these files read-only and verifies hashes.
            os.link(old, path)
    fb.save(out / "data.json", original)
    fb.save(out / "data-provenance.json", {"source": str(previous),
            "manifest_sha256": fp.digest(previous / "data.json"), "link_type": "hardlink"})
    for case in fb.CASES:
        for n in fb.ENTRIES:
            for mode in fb.MODES:
                for variant in VARIANTS:
                    log = out / f"smoke_{case}_{mode}_n{n}_{variant}.txt"
                    heap.run(fb.command(out, case, mode, n, 512, 1), log, env=fp.env_for(out, variant))
                    fb.parse(log, case, mode, n, 512, 1)
    observations = []
    for case in fb.CASES:
        for n in fb.ENTRIES:
            path = fb.data_path(out, case, n)
            for variant in VARIANTS:
                result = heap.run([out / "map_heap_inspect", path],
                         out / f"heap_{case}_n{n}_{variant}.txt", env=fp.env_for(out, variant))
                info = json.loads(result.stdout)
                assert info["checksums"] == 1 and info["max_direct_size"] == 65536
                assert info["max_man_size"] == 4096
                observations.append({"case": case, "entries": n, "variant": variant, **info})
    fb.save(out / "heap-validation.json", observations)
    fb.save(out / "data-passed.json", {"smoke_processes": 72, "all_results_verified": True})
    print("All 72 smoke processes passed; checksums and original heap geometry confirmed.", flush=True)


def timings(out, case, mode, entries, trials, lookups, passes):
    fb.validate(out)
    assert (out / "data-passed.json").is_file()
    path = fb.data_path(out, case, entries)
    assert fp.digest(path) == fb.load(out / "data.json")[path.name]["sha256"]
    cpu = min(os.sched_getaffinity(0))
    directory = out / f"timings_{case}_{mode}_n{entries}"
    directory.mkdir()
    # The six permutations balance each pair's order and each variant's position.
    permutations = list(itertools.permutations(VARIANTS))
    orders = [list(permutations[i % len(permutations)]) for i in range(trials)]
    fb.save(directory / "case.json", {"case": case, "mode": mode, "entries": entries,
            "trials": trials, "lookups": lookups, "passes": passes, "cpu": cpu, "orders": orders})
    for trial, order in enumerate(orders):
        for variant in order:
            log = directory / f"{variant}_trial{trial}.txt"
            heap.run(["taskset", "-c", cpu] + fb.command(out, case, mode, entries, lookups, passes),
                     log, env=fp.env_for(out, variant))
            fb.parse(log, case, mode, entries, lookups, passes)
        print(f"{case} {mode} n={entries}: triple {trial + 1}/{trials} verified", flush=True)
    assert fp.digest(path) == fb.load(out / "data.json")[path.name]["sha256"]
    fb.save(directory / "complete.json", {"complete": True})


def summary(out):
    fb.validate(out)
    results = []
    for directory in sorted(out.glob("timings_*")):
        assert (directory / "complete.json").is_file(), directory
        case = fb.load(directory / "case.json")
        row = {"directory": directory.name, **case}
        for field in ("wall_us", "cpu_us"):
            values = {}
            for variant in VARIANTS:
                logs = [directory / f"{variant}_trial{t}.txt" for t in range(case["trials"])]
                assert set(logs) == set(directory.glob(f"{variant}_trial*.txt"))
                values[variant] = [statistics.median(p[field] for p in fb.parse(
                    log, case["case"], case["mode"], case["entries"], case["lookups"], case["passes"]))
                    for log in logs]
            result = {v: {"median": statistics.median(xs), "range": [min(xs), max(xs)], "trials": xs}
                      for v, xs in values.items()}
            result["comparisons"] = {}
            for candidate, reference in COMPARISONS:
                ratios = [a / b for a, b in zip(values[candidate], values[reference])]
                result["comparisons"][f"{candidate}_vs_{reference}"] = {
                    "paired_percent": 100 * (statistics.median(ratios) - 1),
                    "paired_range_percent": [100 * (min(ratios) - 1), 100 * (max(ratios) - 1)],
                    "paired_ratios": ratios, "candidate_faster_triples": sum(r < 1 for r in ratios)}
            row[field] = result
        results.append(row)
        w = row["wall_us"]
        print(f"{case['case']:15} {case['mode']:5} {case['entries']:6}: " +
              " ".join(f"{v}={w[v]['median']:.6f}" for v in VARIANTS) + " | " +
              " ".join(f"{k}={v['paired_percent']:+.2f}%" for k, v in w['comparisons'].items()))
    fb.save(out / "summary.json", results)


def profile(out, case, mode):
    fb.validate(out)
    entries, lookups = 10000, 2000
    path = fb.data_path(out, case, entries)
    assert fp.digest(path) == fb.load(out / "data.json")[path.name]["sha256"]
    directory = out / f"profile_{case}_{mode}"
    directory.mkdir()
    result = {"case": case, "mode": mode, "entries": entries, "lookups": lookups, "variants": {}}
    for variant in VARIANTS:
        stem = directory / variant
        heap.run(["valgrind", "--tool=callgrind", "--instr-atstart=no", "--collect-atstart=no",
                 "--toggle-collect=measured_batch", "--callgrind-out-file=" + str(stem.with_suffix(".out"))]
                 + fb.command(out, case, mode, entries, lookups, 1), stem.with_suffix(".txt"),
                 env=fp.env_for(out, variant))
        fb.parse(stem.with_suffix(".txt"), case, mode, entries, lookups, 1)
        lines = stem.with_suffix(".out").read_text().splitlines()
        assert "events: Ir" in lines and lines.count("part: 1") == 1
        assert sum(s.startswith("part:") for s in lines) == 1
        totals = [int(s.split(":", 1)[1]) for s in lines if s.startswith("totals:")]
        assert len(totals) == 1 and totals[0] > lookups * 1000
        assert f"Collected : {totals[0]}" in stem.with_suffix(".txt").read_text()
        heap.run(["callgrind_annotate", "--inclusive=yes", "--threshold=100", "--auto=no",
                 stem.with_suffix(".out")], stem.with_suffix(".inclusive.txt"))
        assert any("(100.0%)" in s and ":measured_batch " in s
                   for s in stem.with_suffix(".inclusive.txt").read_text().splitlines())
        names, calls = {}, collections.Counter()
        for line in lines:
            match = re.match(r"(?:c?fn)=\((\d+)\)(?: (.*))?$", line)
            if match and match[2]:
                names[match[1]] = match[2]
        target = None
        for line in lines:
            match = re.match(r"cfn=\((\d+)\)", line)
            if match:
                target = names[match[1]]
            elif line.startswith("calls=") and target:
                calls[target] += int(line.split()[0].split("=")[1])
                target = None
        names = ("H5Mget", "H5T_noop_conv", "H5T_path_find", "H5T_path_noop",
                 "H5T_convert", "H5T__path_table_search")
        observed = {name: calls[name] for name in names}
        assert observed["H5Mget"] == lookups
        if variant == "single":
            assert observed["H5T_path_find"] == 2 * lookups and observed["H5T_noop_conv"] == 0
            expected = 0 if case == "identical" else (1 if mode == "value" else 2) * lookups
            assert observed["H5T_convert"] == observed["H5T__path_table_search"] == expected
        result["variants"][variant] = {"total_instructions": totals[0],
                "instructions_per_lookup": totals[0] / lookups, "calls": observed}
    fb.save(directory / "complete.json", result)
    print(json.dumps(result), flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("stage", choices=("build", "check", "data", "timings", "summary", "profile"))
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--base-build", type=Path)
    p.add_argument("--previous", type=Path)
    p.add_argument("--case", choices=fb.CASES)
    p.add_argument("--mode", choices=fb.MODES, default="both")
    p.add_argument("--entries", choices=fb.ENTRIES, type=int, default=10000)
    p.add_argument("--trials", type=int, default=6)
    p.add_argument("--lookups", type=int, default=100000)
    p.add_argument("--passes", type=int, default=3)
    a = p.parse_args()
    repo, out = Path(__file__).resolve().parents[2], a.output.resolve()
    if out.is_relative_to(repo) or not 1 <= a.trials <= 24 or not 1 <= a.lookups <= 1000000:
        p.error("Output must be external; trials 1..24 and lookups 1..1000000")
    if not 1 <= a.passes <= 10:
        p.error("Passes must be 1..10")
    if a.stage == "build":
        if not a.base_build:
            p.error("build requires --base-build")
        build(repo, a.base_build.resolve(), out)
    elif a.stage == "check":
        check(out)
    elif a.stage == "data":
        if not a.previous:
            p.error("data requires --previous")
        data(out, a.previous.resolve())
    elif a.stage == "summary":
        summary(out)
    elif not a.case:
        p.error("timings and profile require --case")
    elif a.stage == "timings":
        timings(out, a.case, a.mode, a.entries, a.trials, a.lookups, a.passes)
    else:
        profile(out, a.case, a.mode)


if __name__ == "__main__":
    main()
