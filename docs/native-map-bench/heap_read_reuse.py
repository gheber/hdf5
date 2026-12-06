#!/usr/bin/env python3
"""Test native-map GET value reuse without modifying production sources.

All generated sources, objects, libraries, maps and logs belong in --output,
which must be outside the checkout. See heap-read-reuse-report.md. Native timing
runs are sequential and must not overlap other builds, tests or profilers.
"""
import argparse
import collections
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
spec = importlib.util.spec_from_file_location("reuse_heap", Path(__file__).with_name("heap_block_sweep.py"))
heap = importlib.util.module_from_spec(spec)
spec.loader.exec_module(heap)
VARIANTS = ("baseline", "reuse")
SOURCES = ("H5Mnative.c", "H5Mbtree.c", "H5Mnativeprivate.h")
CASES = ("identical", "integer_endian", "integer_width", "float_width", "string_padding", "string_width")


def save(path, value):
    with path.open("x") as stream:
        json.dump(value, stream, indent=2)
        stream.write("\n")


def load(path):
    return json.loads(path.read_text())


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(argv, log, *, cwd=None, env=None, expect=0):
    with log.open("x") as stream:
        stream.write("# " + shlex.join([str(arg) for arg in argv]) + "\n")
        stream.flush()
        result = subprocess.run([str(arg) for arg in argv], cwd=cwd, env=env,
                                stdout=stream, stderr=subprocess.STDOUT)
    text = log.read_text()
    if expect is not None and result.returncode != expect:
        raise RuntimeError(f"exit {result.returncode}: {log}\n{text[-4000:]}")
    return result.returncode, text


def environment(out, variant):
    return dict(os.environ, LD_LIBRARY_PATH=str(out / variant))


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise RuntimeError(f"Unrecognized source: expected one occurrence of {old!r}")
    return source.replace(old, new, 1)


def variant_sources(repo):
    baseline = {name: (repo / "src" / name).read_text() for name in SOURCES}
    reuse = dict(baseline)
    reuse["H5Mnativeprivate.h"] = replace_once(reuse["H5Mnativeprivate.h"],
        "    size_t           pair_size;\n", "    size_t           pair_size;\n"
        "    uint8_t         *value_out; /* GET-only storage, owned by the current operation */\n")
    reuse["H5Mnative.c"] = replace_once(reuse["H5Mnative.c"],
        "    ud.pair_size = pair_size;\n", "    ud.pair_size = pair_size;\n"
        "    ud.value_out = op == H5VL_MAP_GET_VAL ? pair + key_size : NULL;\n")
    reuse["H5Mnative.c"] = replace_once(reuse["H5Mnative.c"],
        "        if (H5M__pair_read(heap, &old, pair_size, pair) < 0 ||\n"
        "            H5M__convert(map->info->val_type, val_mem, pair + key_size, value_out) < 0)",
        "        if (H5M__convert(map->info->val_type, val_mem, pair + key_size, value_out) < 0)")
    reuse["H5Mbtree.c"] = replace_once(reuse["H5Mbtree.c"],
        "        op->cmp = (c < 0) ? -1 : (c > 0) ? 1 : 0;\n",
        "        op->cmp = (c < 0) ? -1 : (c > 0) ? 1 : 0;\n"
        "        /* Copy only a full-key match; heap storage is borrowed until this callback returns. */\n"
        "        if (op->cmp == 0 && op->ud->value_out)\n"
        "            H5MM_memcpy(op->ud->value_out, (const uint8_t *)obj + op->ud->key_size,\n"
        "                        obj_len - op->ud->key_size);\n")
    for source in (baseline["H5Mnative.c"], reuse["H5Mnative.c"]):
        assert source.count("hc.checksum_dblocks         = true;") == 2
        assert source.count("hc.managed.max_direct_size  = H5O_FHEAP_MAN_MAX_DIRECT_SIZE;") == 2
    return {"baseline": baseline, "reuse": reuse}


def compile_copy(command, directory, name):
    result, i = [], 0
    while i < len(command):
        arg = command[i]
        if arg == "-MD":
            i += 1
        elif arg in ("-MT", "-MF"):
            i += 2
        elif arg in ("-o", "-c"):
            result += [arg, str(directory / (name + ".o" if arg == "-o" else name))]
            i += 2
        else:
            result.append(arg)
            i += 1
    return result


def build_step(argv, log, target, **kwargs):
    # Existing binaries are not proof of a successful, compatible build.
    if target.exists():
        raise RuntimeError(f"Refusing a pre-existing build artifact: {target}")
    run(argv, log, **kwargs)
    assert target.is_file()


def build(repo, base, out):
    if (out / "manifest.json").exists():
        raise RuntimeError("Build is already sealed; use a new output directory")
    out.mkdir(parents=True, exist_ok=False)
    run(["cmake", "--build", base, "--target", "hdf5-shared", "--parallel", 6], out / "base-build.txt")
    commands = {}
    for name in SOURCES[:2]:
        target = "src/CMakeFiles/hdf5-shared.dir/" + name + ".o"
        commands[name] = shlex.split(next(s for s in heap.query(base, target) if " -c " in s and name in s))
    command = shlex.split(next(s for s in heap.query(base, "bin/libhdf5.so.1000.0.0") if " -shared " in s))
    assert command[:2] == [":", "&&"] and command[-2:] == ["&&", ":"]
    link = [arg for arg in command[2:-2] if not arg.startswith("-Wl,--dependency-file=")]
    replacements = {"src/CMakeFiles/hdf5-shared.dir/" + name + ".o": name for name in SOURCES[:2]}
    sources = variant_sources(repo)
    for variant in VARIANTS:
        directory = out / variant
        directory.mkdir(exist_ok=True)
        diffs = []
        for name in SOURCES:
            path = directory / name
            if path.exists():
                assert path.read_text() == sources[variant][name], "Cannot mix source revisions"
            else:
                path.write_text(sources[variant][name])
            diffs += difflib.unified_diff(sources["baseline"][name].splitlines(True),
                sources[variant][name].splitlines(True), fromfile="baseline/" + name, tofile=variant + "/" + name)
        (directory / "source.diff").write_text("".join(diffs))
        for name in SOURCES[:2]:
            # The source copy finds its adjacent changed private header before any -I path.
            build_step(compile_copy(commands[name], directory, name), directory / (name + ".compile.txt"),
                       directory / (name + ".o"), cwd=base)
        cmd = list(link)
        cmd[cmd.index("-o") + 1] = str(directory / "libhdf5.so.1000")
        for obj, name in replacements.items():
            assert cmd.count(obj) == 1
            cmd[cmd.index(obj)] = str(directory / (name + ".o"))
        build_step(cmd, directory / "link.txt", directory / "libhdf5.so.1000", cwd=base)
    flags = heap.tool_flags(repo, base)
    if "-DNDEBUG" not in commands["H5Mnative.c"]:
        flags.remove("-DNDEBUG")
    libs = ["-L" + str(base / "bin"), "-Wl,-rpath," + str(base / "bin"), "-lhdf5", "-lm", "-ldl"]
    (out / "map_heap_inspect.c").write_text(heap.INSPECTOR)
    (out / "H5srcdir_str.h").write_text((repo / "test/H5srcdir_str.h.in").read_text().replace("@srcdir@", str(repo / "test")))
    tools = {}
    for name in ("map_lookup_profile", "map_convert_bench", "map_heap_inspect"):
        source = out / (name + ".c") if name == "map_heap_inspect" else repo / "docs/native-map-bench" / (name + ".c")
        build_step(flags + [str(source)] + libs + ["-o", out / name], out / (name + ".compile.txt"), out / name)
        tools[name] = digest(out / name)
    for variant in VARIANTS:
        for name in ("native_map", "native_map_convert", "native_map_policy", "map_get_reuse_check"):
            source = (repo / "docs/native-map-bench" if name == "map_get_reuse_check" else repo / "test") / (name + ".c")
            test_sources = [source]
            if name.startswith("native_map"):
                test_sources += [repo / "test/h5test.c", repo / "test/testframe.c"]
            # The private test's user-data structure must match this variant's header.
            cmd = flags[:1] + ["-I" + str(out / variant), "-I" + str(out)] + flags[1:]
            if name == "map_get_reuse_check":
                cmd += ["-Wall", "-Wextra", "-Wconversion", "-Werror"]
            binary = out / variant / name
            build_step(cmd + test_sources + libs + ["-o", binary],
                       out / variant / (name + ".compile.txt"), binary)
            tools[variant + "/" + name] = digest(binary)
    save(out / "manifest.json", {"base_build": str(base), "compile_commands": commands, "link_command": link,
        "driver_sha256": digest(Path(__file__)), "header_sha256": digest(base / "src/H5pubconf.h"),
        "supporting_sources": {str(p.relative_to(repo)): digest(p) for p in (
            repo / "src/H5T.c", repo / "docs/native-map-bench/map_get_reuse_check.c",
            repo / "docs/native-map-bench/map_convert_bench.c", repo / "docs/native-map-bench/map_lookup_profile.c")},
        "variants": {v: {"library": digest(out / v / "libhdf5.so.1000"),
                          "sources": {n: digest(out / v / n) for n in SOURCES}} for v in VARIANTS},
        "reused_objects": {arg: digest(base / arg) for arg in link if arg.endswith(".o") and arg not in replacements},
        "tools": tools, "platform": platform.platform(), "cpus_allowed": sorted(os.sched_getaffinity(0)),
        "compiler": subprocess.check_output(["cc", "--version"], text=True).splitlines()[0]})
    print("Built isolated baseline and reuse libraries and all check programs.", flush=True)


def validate(out):
    meta = load(out / "manifest.json")
    for v in VARIANTS:
        assert digest(out / v / "libhdf5.so.1000") == meta["variants"][v]["library"]
        for n in SOURCES:
            assert digest(out / v / n) == meta["variants"][v]["sources"][n]
    for n, expected in meta["tools"].items():
        assert digest(out / n) == expected


def check(out):
    validate(out)
    sentinels = {"native_map": "All map tests passed.",
        "native_map_convert": "All map conversion tests passed.",
        "native_map_policy": "All map conversion policy tests passed.",
        "map_get_reuse_check": "All heap-read reuse checks passed."}
    for variant in VARIANTS:
        env = environment(out, variant)
        _, text = run(["ldd", out / "map_convert_bench"], out / variant / "loaded-library.txt", env=env)
        assert str(out / variant / "libhdf5.so.1000") in text
        for name, sentinel in sentinels.items():
            directory = out / variant / (name + "-run")
            directory.mkdir()
            _, text = run([out / variant / name], directory / "result.txt", cwd=directory, env=env)
            assert sentinel in text
            if name == "native_map_convert":
                assert text.count(" PASSED") == 18
        print(variant + ": all native-map, conversion, policy and reuse checks passed", flush=True)
    save(out / "checks-passed.json", {"variants": VARIANTS, "programs": list(sentinels)})


def data(out, previous):
    validate(out)
    assert (out / "checks-passed.json").is_file()
    original = load(previous / "data.json")
    info = {}
    for case in CASES:
        for n in (10000, 100000):
            name = f"{case}_n{n}.h5"
            assert digest(previous / name) == original[name]["sha256"]
            path = out / name
            os.link(previous / name, path)
            info[name] = {**original[name], "source": str(previous / name)}
    for n, value in ((10000, 64), (100000, 64), (1000, 4096)):
        path = out / f"bytes_n{n}_v{value}.h5"
        run([out / "map_lookup_profile", "build", path, n, value], out / (path.stem + ".build.txt"),
            env=environment(out, "baseline"))
        info[path.name] = {"sha256": digest(path), "bytes": path.stat().st_size}
    for variant in VARIANTS:
        for path in (out / name for name in info):
            _, text = run([out / "map_heap_inspect", path],
                out / variant / (path.stem + ".heap.txt"), env=environment(out, variant))
            row = json.loads(next(s for s in text.splitlines() if s.startswith("{")))
            assert row["checksums"] == 1 and row["max_direct_size"] == 65536 and row["max_man_size"] == 4096
    save(out / "data.json", info)
    print("Prepared common files; both readers confirm checksums and unchanged heap geometry.", flush=True)


def parse_conversion(path, case, mode, n, lookups, passes):
    rows = [json.loads(s) for s in path.read_text().splitlines() if s.startswith("{")]
    assert len(rows) == passes
    for p, row in enumerate(rows, 1):
        assert (row["case"], row["mode"], row["entries"], row["lookups"], row["pass"]) == (case, mode, n, lookups, p)
        assert row["verified"] and row["mdc_hit_rate"] == 1.0
        assert row["value_equal"] == int(case == "identical")
        assert row["key_equal"] == int(case == "identical" or mode == "value")
    return rows


def conversion_command(out, case, mode, n, lookups, passes):
    return [out / "map_convert_bench", "lookup", out / f"{case}_n{n}.h5", n, case, mode, lookups, passes]


def timings(out, trials, lookups):
    validate(out)
    data_info = load(out / "data.json")
    for name, info in data_info.items():
        assert digest(out / name) == info["sha256"]
    cpu = min(os.sched_getaffinity(0))
    results = []
    cases = [(case, "both", n) for case in CASES for n in (10000, 100000)]
    cases += [(case, "value", 100000) for case in CASES if case != "identical"]
    for case, mode, n in cases:
        directory = out / f"warm_{case}_{mode}_n{n}"
        directory.mkdir()
        values = {v: {"wall_us": [], "cpu_us": []} for v in VARIANTS}
        for trial in range(trials):
            for v in VARIANTS if trial % 2 == 0 else VARIANTS[::-1]:
                log = directory / f"{v}_trial{trial}.txt"
                run(["taskset", "-c", cpu] + conversion_command(out, case, mode, n, lookups, 3), log, env=environment(out, v))
                rows = parse_conversion(log, case, mode, n, lookups, 3)
                for field in ("wall_us", "cpu_us"):
                    values[v][field].append(statistics.median(row[field] for row in rows))
        result = {"case": case, "mode": mode, "entries": n, "lookups": lookups, "passes": 3,
                  "trials": trials, "cpu": cpu, "values": values}
        for field in ("wall_us", "cpu_us"):
            ratios = [a / b for a, b in zip(values["reuse"][field], values["baseline"][field])]
            result[field] = {v: statistics.median(values[v][field]) for v in VARIANTS}
            result[field].update(paired_percent=100 * (statistics.median(ratios) - 1),
                paired_range_percent=[100 * (min(ratios) - 1), 100 * (max(ratios) - 1)],
                faster_pairs=sum(r < 1 for r in ratios))
        save(directory / "complete.json", result)
        results.append(result)
        print(json.dumps({k: v for k, v in result.items() if k != "values"}), flush=True)
    # Original 8-byte-key / 64-byte-value workload: fresh opens, three later passes.
    byte_cases = [(10000, 64, 64, "get"), (100000, 64, 64, "get"),
                  (100000, 64, 0, "get"), (100000, 64, 1, "get"),
                  (100000, 64, 64, "exists"), (1000, 4096, 64, "get")]
    for n, value, cache, op in byte_cases:
        directory = out / f"bytes_n{n}_v{value}_c{cache}_{op}"
        directory.mkdir()
        values = {v: [] for v in VARIANTS}
        nl = 20000 if value == 64 else 5000
        for trial in range(trials):
            for v in VARIANTS if trial % 2 == 0 else VARIANTS[::-1]:
                log = directory / f"{v}_trial{trial}.txt"
                run(["taskset", "-c", cpu, out / "map_lookup_profile", "lookup",
                     out / f"bytes_n{n}_v{value}.h5", n, nl, 4, op, "random", cache, value],
                    log, env=environment(out, v))
                rows = [dict(re.findall(r"(\w+)=([^ ]+)", s)) for s in log.read_text().splitlines() if s.startswith("op=")]
                assert len(rows) == 4 and all(row["verified"] == "yes" and int(row["lookups"]) == nl for row in rows)
                if cache == 64:
                    assert all(float(row["mdc_hit_rate"]) == 1.0 for row in rows[1:])
                values[v].append({"first_us": float(rows[0]["per_op"]),
                    "later_us": statistics.median(float(row["per_op"]) for row in rows[1:]),
                    "later_hit": statistics.median(float(row["mdc_hit_rate"]) for row in rows[1:])})
        result = {"entries": n, "value_bytes": value, "cache_mib": cache, "operation": op,
                  "lookups": nl, "passes": 4, "trials": trials, "cpu": cpu, "values": values}
        for field in ("first_us", "later_us"):
            ratios = [a[field] / b[field] for a, b in zip(values["reuse"], values["baseline"])]
            result[field] = {v: statistics.median(row[field] for row in values[v]) for v in VARIANTS}
            result[field].update(paired_percent=100 * (statistics.median(ratios) - 1),
                paired_range_percent=[100 * (min(ratios) - 1), 100 * (max(ratios) - 1)],
                faster_pairs=sum(r < 1 for r in ratios))
        save(directory / "complete.json", result)
        results.append(result)
        print(json.dumps({k: v for k, v in result.items() if k != "values"}), flush=True)
    for name, info in data_info.items():
        assert digest(out / name) == info["sha256"]
    save(out / "timings.json", results)


def profile(out):
    validate(out)
    # A tool call's temporary directory may disappear before a detached child starts.
    temporary = out / "profile-tmp"
    temporary.mkdir(exist_ok=True)
    data_info = load(out / "data.json")
    results = []
    for case in ("identical", "integer_width", "string_padding"):
        directory = out / ("profile_" + case)
        directory.mkdir()
        fixture = out / f"{case}_n10000.h5"
        assert digest(fixture) == data_info[fixture.name]["sha256"]
        result = {"case": case, "lookups": 2000, "entries": 10000, "variants": {},
                  "profile_driver_sha256": digest(Path(__file__)),
                  "fixture_sha256": digest(fixture)}
        for v in VARIANTS:
            stem = directory / v
            run(["valgrind", "--tool=callgrind", "--instr-atstart=no", "--collect-atstart=no",
                 "--toggle-collect=measured_batch", "--callgrind-out-file=" + str(stem.with_suffix(".out"))]
                 + conversion_command(out, case, "both", 10000, 2000, 1),
                 stem.with_suffix(".txt"), env=dict(environment(out, v), TMPDIR=str(temporary)))
            parse_conversion(stem.with_suffix(".txt"), case, "both", 10000, 2000, 1)
            lines = stem.with_suffix(".out").read_text().splitlines()
            assert "events: Ir" in lines and sum(s.startswith("part:") for s in lines) == 1
            total = [int(s.split(":", 1)[1]) for s in lines if s.startswith("totals:")]
            assert len(total) == 1 and total[0] > 2000 * 1000
            assert f"Collected : {total[0]}" in stem.with_suffix(".txt").read_text()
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
            names = ("H5Mget", "H5M__pair_read", "H5HF_read", "H5HF_get_obj_len", "H5HF_op", "H5T_convert")
            observed = {name: calls[name] for name in names}
            assert observed["H5Mget"] == observed["H5HF_op"] == 2000
            assert observed["H5HF_read"] == observed["H5HF_get_obj_len"] == (2000 if v == "baseline" else 0)
            assert observed["H5T_convert"] == (0 if case == "identical" else 4000)
            run(["callgrind_annotate", "--inclusive=yes", "--threshold=100", "--auto=no",
                 stem.with_suffix(".out")], stem.with_suffix(".inclusive.txt"))
            assert any("(100.0%)" in line and ":measured_batch " in line
                       for line in stem.with_suffix(".inclusive.txt").read_text().splitlines())
            result["variants"][v] = {"instructions_per_lookup": total[0] / 2000, "calls": observed}
        assert digest(fixture) == data_info[fixture.name]["sha256"]
        result["percent"] = 100 * (result["variants"]["reuse"]["instructions_per_lookup"] /
                                   result["variants"]["baseline"]["instructions_per_lookup"] - 1)
        save(directory / "complete.json", result)
        results.append(result)
        print(json.dumps(result), flush=True)
    save(out / "profiles.json", results)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", choices=("build", "check", "data", "timings", "profile"))
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--base-build", type=Path)
    parser.add_argument("--previous", type=Path)
    parser.add_argument("--trials", type=int, default=6)
    parser.add_argument("--lookups", type=int, default=100000)
    args = parser.parse_args()
    repo, out = Path(__file__).resolve().parents[2], args.output.resolve()
    if out.is_relative_to(repo) or not 2 <= args.trials <= 20 or not 1 <= args.lookups <= 1000000:
        parser.error("Output must be external; trials 2..20 and lookups 1..1000000")
    if args.stage == "build":
        if args.base_build is None:
            parser.error("build requires --base-build")
        build(repo, args.base_build.resolve(), out)
    elif args.stage == "check":
        check(out)
    elif args.stage == "data":
        if args.previous is None:
            parser.error("data requires --previous")
        data(out, args.previous.resolve())
    elif args.stage == "timings":
        timings(out, args.trials, args.lookups)
    else:
        profile(out)


if __name__ == "__main__":
    main()
