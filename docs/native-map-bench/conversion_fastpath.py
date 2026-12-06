#!/usr/bin/env python3
"""Isolated H5M__convert no-op experiment. See conversion-fastpath-report.md.

Only copied H5Mnative.c is changed. Build output must be outside the repository.
Stages can be run separately, but wall-time trials must not overlap other work.
"""
import argparse
import difflib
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

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("heap_sweep", Path(__file__).with_name("heap_block_sweep.py"))
heap = importlib.util.module_from_spec(spec)
spec.loader.exec_module(heap)

VARIANTS = ("baseline", "fast")
ENTRIES = (10000, 100000)
ANCHOR = '    n = MAX(H5T_get_size(src), H5T_get_size(dst));'
FAST_PATH = '''    /* Use the datatype layer's no-op policy, including forced conversions. */
    if (H5T_noop_conv(src, dst)) {
        H5MM_memcpy(out, in, H5T_get_size(src));
        HGOTO_DONE(SUCCEED);
    }
'''


SINGLE_PATH = '''    /* Use the datatype layer's no-op policy, including forced conversions. */
    if (NULL == (path = H5T_path_find(src, dst)))
        HGOTO_ERROR(H5E_MAP, H5E_CANTCONVERT, FAIL, "can't find map conversion path");
    if (H5T_path_noop(path)) {
        H5MM_memcpy(out, in, H5T_get_size(src));
        HGOTO_DONE(SUCCEED);
    }
'''
CONVERT_ONLY = "    if (H5T_convert(path, src, dst, 1, 0, 0, buf, bkg) < 0)"
FIND_AND_CONVERT = ("    if (NULL == (path = H5T_path_find(src, dst)) || "
                    "H5T_convert(path, src, dst, 1, 0, 0, buf, bkg) < 0)")


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def env_for(out, variant):
    env = os.environ.copy()
    env["LD_LIBRARY_PATH"] = str(out / variant)
    return env


def manifest(out):
    return json.loads((out / "manifest.json").read_text())


def variant_sources(source):
    """Reconstruct the original and separate-check helpers from any known revision."""
    if source.count(SINGLE_PATH + ANCHOR) == 1:
        if source.count(CONVERT_ONLY) != 1:
            raise RuntimeError("source has an unrecognized single-path fallback")
        source = source.replace(SINGLE_PATH, FAST_PATH, 1).replace(
            CONVERT_ONLY, FIND_AND_CONVERT, 1)
    if source.count(FAST_PATH + ANCHOR) == 1:
        baseline = source.replace(FAST_PATH, "", 1).replace(
            "/* Nontrivial conversions use a separate aligned buffer, never the caller's storage. */",
            "/* Conversion uses a separate aligned buffer, never the caller's storage. */")
    elif "H5T_noop_conv(" in source or "H5T_path_noop(" in source:
        raise RuntimeError("source has an unrecognized no-op fast path; cannot construct the baseline")
    else:
        baseline = source
    if baseline.count(ANCHOR) != 1:
        raise RuntimeError("conversion allocation anchor must occur exactly once")
    fast = baseline.replace(ANCHOR, FAST_PATH + ANCHOR).replace(
        "/* Conversion uses a separate aligned buffer, never the caller's storage. */",
        "/* Nontrivial conversions use a separate aligned buffer, never the caller's storage. */")
    return {"baseline": baseline, "fast": fast}


def build(repo, base, out):
    if (out / "manifest.json").exists():
        raise RuntimeError("build already completed; use a new output directory")
    heap.run(["cmake", "--build", base, "--target", "hdf5-shared", "--parallel", "6"], out / "base-build.txt")
    obj = "src/CMakeFiles/hdf5-shared.dir/H5Mnative.c.o"
    compile_cmd = shlex.split(next(line for line in heap.query(base, obj) if " -c " in line and "H5Mnative.c" in line))
    link_cmd = shlex.split(next(line for line in heap.query(base, "bin/libhdf5.so.1000.0.0") if " -shared " in line))
    assert link_cmd[:2] == [":", "&&"] and link_cmd[-2:] == ["&&", ":"]
    link_cmd = [arg for arg in link_cmd[2:-2] if not arg.startswith("-Wl,--dependency-file=")]
    worktree_source = (repo / "src/H5Mnative.c").read_text()
    sources = variant_sources(worktree_source)
    source = sources["baseline"]
    assert source.count("hc.checksum_dblocks         = true;") == 2
    assert source.count("hc.managed.max_direct_size  = H5O_FHEAP_MAN_MAX_DIRECT_SIZE;") == 2
    for variant in VARIANTS:
        directory = out / variant
        directory.mkdir(exist_ok=True)
        changed = sources[variant]
        (directory / "H5Mnative.c").write_text(changed)
        (directory / "source.diff").write_text("".join(difflib.unified_diff(source.splitlines(True),
            changed.splitlines(True), fromfile="original/H5Mnative.c", tofile=f"{variant}/H5Mnative.c")))
        cmd = []
        i = 0
        while i < len(compile_cmd):
            arg = compile_cmd[i]
            if arg == "-MD":
                i += 1
            elif arg in ("-MT", "-MF"):
                i += 2
            elif arg in ("-o", "-c"):
                cmd.extend([arg, str(directory / ("H5Mnative.o" if arg == "-o" else "H5Mnative.c"))])
                i += 2
            else:
                cmd.append(arg)
                i += 1
        heap.run(cmd, directory / "compile.txt", cwd=base)
        cmd = list(link_cmd)
        cmd[cmd.index("-o") + 1] = str(directory / "libhdf5.so.1000")
        assert cmd.count(obj) == 1
        cmd[cmd.index(obj)] = str(directory / "H5Mnative.o")
        heap.run(cmd, directory / "link.txt", cwd=base)
        print(f"built {variant}", flush=True)
    heap.build_tools(repo, base, out)
    build_checks(repo, base, out)
    objects = {arg: digest(base / arg) for arg in link_cmd if arg.endswith(".o") and arg != obj}
    meta = {"source_sha256": hashlib.sha256(source.encode()).hexdigest(),
            "worktree_source_sha256": hashlib.sha256(worktree_source.encode()).hexdigest(),
            "datatype_source_sha256": digest(repo / "src/H5T.c"), "base_build": str(base),
            "compile_command": compile_cmd, "link_command": link_cmd, "reused_objects_sha256": objects,
            "variants": {v: {"source_sha256": digest(out / v / "H5Mnative.c"),
                              "library_sha256": digest(out / v / "libhdf5.so.1000")} for v in VARIANTS},
            "tools_sha256": {name: digest(out / name) for name in ("map_lookup_profile", "native_map", "map_convert_check")},
            "platform": platform.platform(), "cpus": os.cpu_count(),
            "compiler": subprocess.check_output(["cc", "--version"], text=True).splitlines()[0]}
    (out / "manifest.json").write_text(json.dumps(meta, indent=2) + "\n")


def build_checks(repo, base, out):
    if (out / "checks-passed.json").exists() or any(out.glob("timings_cache*")):
        raise RuntimeError("cannot replace a test binary after accepted checks or timings")
    libs = ["-L" + str(base / "bin"), "-Wl,-rpath," + str(base / "bin"), "-lhdf5", "-lm", "-ldl"]
    heap.run(heap.tool_flags(repo, base) + [str(repo / "docs/native-map-bench/map_convert_check.c")] +
             libs + ["-o", str(out / "map_convert_check")], out / "conversion-test-build.txt")
    if (out / "manifest.json").is_file():
        meta = manifest(out)
        meta["tools_sha256"]["map_convert_check"] = digest(out / "map_convert_check")
        (out / "manifest.json").write_text(json.dumps(meta, indent=2) + "\n")


def validate_binaries(out):
    meta = manifest(out)
    for variant in VARIANTS:
        assert digest(out / variant / "libhdf5.so.1000") == meta["variants"][variant]["library_sha256"]
    for name, expected in meta["tools_sha256"].items():
        assert digest(out / name) == expected


def generate(out):
    if (out / "data.json").exists():
        raise RuntimeError("data already generated")
    validate_binaries(out)
    hashes = {}
    for n in ENTRIES:
        data = out / f"n{n}.h5"
        heap.run([out / "map_lookup_profile", "build", data, n, 64], out / f"generate_n{n}.txt",
                 env=env_for(out, "baseline"))
        hashes[str(n)] = {"sha256": digest(data), "bytes": data.stat().st_size}
    (out / "data.json").write_text(json.dumps(hashes, indent=2) + "\n")
    print("Generated one common baseline file per entry count.", flush=True)


def check(out):
    validate_binaries(out)
    for variant in VARIANTS:
        env = env_for(out, variant)
        loaded = heap.run(["ldd", out / "map_lookup_profile"], out / variant / "loaded-library.txt", env=env)
        assert str(out / variant / "libhdf5.so.1000") in loaded.stdout
        for n in ENTRIES:
            result = heap.run([out / "map_heap_inspect", out / f"n{n}.h5"],
                              out / variant / f"inspect_n{n}.txt", env=env)
            info = json.loads(result.stdout)
            assert info["checksums"] == 1 and info["max_direct_size"] == 65536 and info["managed_objects"] == n
        testdir = out / variant / "tests"
        testdir.mkdir(exist_ok=True)
        heap.run([out / "native_map"], testdir / "native-map.txt", cwd=testdir, env=env)
        heap.run([out / "map_convert_check"], testdir / "conversion-check.txt", cwd=testdir, env=env)
        data = out / variant / "written.h5"
        heap.run([out / "map_lookup_profile", "build", data, 1000, 64],
                 testdir / "write.txt", env=env)
    for writer in VARIANTS:
        for reader in VARIANTS:
            heap.run([out / "map_lookup_profile", "lookup", out / writer / "written.h5", 1000,
                      1000, 1, "get", "random", 64, 64],
                     out / reader / "tests" / f"read_{writer}.txt", env=env_for(out, reader))
    (out / "checks-passed.json").write_text(json.dumps({"variants": list(VARIANTS), "native_map": True,
                  "conversion_checks": True, "cross_read": True, "checksums": True}) + "\n")
    print("Both variants passed native map, conversion, and cross-read checks.", flush=True)


def timings(out, cache, pattern, trials, lookups=20000, pin=False):
    validate_binaries(out)
    assert (out / "checks-passed.json").is_file()
    for n, info in json.loads((out / "data.json").read_text()).items():
        assert digest(out / f"n{n}.h5") == info["sha256"]
    cpu = min(os.sched_getaffinity(0)) if pin else None
    if cpu is not None:
        os.sched_setaffinity(0, {cpu})
    suffix = f"_{lookups}_cpu{cpu}" if lookups != 20000 or pin else ""
    case = out / f"timings_cache{cache}_{pattern}{suffix}"
    case.mkdir()  # A case cannot overwrite or mix an earlier trial set.
    (case / "case.json").write_text(json.dumps({"cache": cache, "pattern": pattern, "trials": trials,
                                                "lookups": lookups, "passes": 4, "cpu": cpu}) + "\n")
    for trial in range(trials):
        variants = VARIANTS if trial % 2 == 0 else VARIANTS[::-1]
        for n in ENTRIES:
            for variant in variants:
                heap.run([out / "map_lookup_profile", "lookup", out / f"n{n}.h5", n, lookups, 4,
                          "get", pattern, cache, 64], case / f"{variant}_n{n}_trial{trial}.txt",
                         env=env_for(out, variant))
        print(f"cache={cache} pattern={pattern} trial {trial + 1}/{trials} verified", flush=True)
    (case / "complete.json").write_text('{"complete": true}\n')


def profile(out, variants):
    validate_binaries(out)
    for variant in variants:
        for n in ENTRIES:
            for passes in (1, 2):
                stem = out / variant / f"callgrind_n{n}_p{passes}"
                if stem.with_suffix(".out").exists():
                    raise RuntimeError(f"profile already exists: {stem}")
                heap.run(["valgrind", "--tool=callgrind", "--collect-atstart=no", "--toggle-collect=H5Mget",
                          "--callgrind-out-file=" + str(stem.with_suffix(".out")), out / "map_lookup_profile",
                          "lookup", out / f"n{n}.h5", n, 5000, passes, "get", "random", 64, 64],
                         stem.with_suffix(".txt"), env=env_for(out, variant))
                heap.run(["callgrind_annotate", "--inclusive=yes", "--threshold=100", "--auto=no",
                          stem.with_suffix(".out")], stem.with_suffix(".inclusive.txt"))
            print(f"Profiled {variant} n={n}", flush=True)


def parse_passes(path, expected):
    rows = []
    for line in path.read_text().splitlines():
        if line.startswith("op=get"):
            fields = dict(re.findall(r"(\w+)=([^ ]+)", line))
            assert fields["verified"] == "yes" and fields["pattern"] == expected["pattern"]
            assert int(fields["pass"]) == len(rows) + 1 and int(fields["lookups"]) == expected["lookups"]
            rows.append({"us": float(fields["per_op"]), "hit": float(fields["mdc_hit_rate"])})
    assert len(rows) == expected["passes"]
    return rows


def summary(out):
    rows = []
    for case in sorted(out.glob("timings_cache*")):
        assert (case / "complete.json").is_file(), f"incomplete case: {case}"
        expected = json.loads((case / "case.json").read_text())
        for n in ENTRIES:
            per_variant = {}
            for variant in VARIANTS:
                paths = [case / f"{variant}_n{n}_trial{t}.txt" for t in range(expected["trials"])]
                assert set(case.glob(f"{variant}_n{n}_trial*.txt")) == set(paths)
                data = [parse_passes(path, expected) for path in paths]
                if expected["cache"] == 64:
                    assert all(pass_["hit"] == 1 for trial in data for pass_ in trial[1:])
                first = [trial[0]["us"] for trial in data]
                later = [statistics.median(pass_["us"] for pass_ in trial[1:]) for trial in data]
                per_variant[variant] = {"first_us": statistics.median(first), "first_range": [min(first), max(first)],
                                        "later_us": statistics.median(later), "later_range": [min(later), max(later)],
                                        "later_trials": later}
            ratios = [a / b for a, b in zip(per_variant["baseline"]["later_trials"], per_variant["fast"]["later_trials"])]
            row = {"entries": n, **expected, **per_variant,
                   "paired_speedup": statistics.median(ratios), "paired_range": [min(ratios), max(ratios)]}
            rows.append(row)
            print(json.dumps(row))
    (out / "summary.json").write_text(json.dumps(rows, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", choices=("build", "tests-build", "generate", "check", "timings", "profile", "summary"))
    parser.add_argument("--base-build", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--cache", type=int, choices=(0, 1, 64), default=64)
    parser.add_argument("--pattern", choices=("random", "same"), default="random")
    parser.add_argument("--trials", type=int, default=9)
    parser.add_argument("--lookups", type=int, default=20000)
    parser.add_argument("--pin", action="store_true", help="pin timing processes to the first allowed CPU")
    parser.add_argument("--variant", choices=VARIANTS, help="one variant for the profile stage")
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[2]
    base, out = args.base_build.resolve(), args.output.resolve()
    if out.is_relative_to(repo) or not 1 <= args.trials <= 20 or not 1 <= args.lookups <= 1000000:
        parser.error("output must be external; trials must be 1..20 and lookups 1..1000000")
    out.mkdir(parents=True, exist_ok=True)
    if args.stage == "build":
        build(repo, base, out)
    elif args.stage == "tests-build":
        build_checks(repo, base, out)
    elif args.stage == "generate":
        generate(out)
    elif args.stage == "check":
        check(out)
    elif args.stage == "timings":
        timings(out, args.cache, args.pattern, args.trials, args.lookups, args.pin)
    elif args.stage == "profile":
        profile(out, (args.variant,) if args.variant else VARIANTS)
    else:
        summary(out)


if __name__ == "__main__":
    main()
