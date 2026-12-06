#!/usr/bin/env python3
"""Isolated persistent native-map storage handles; no production source edits.

Use external --output directories. Run native timings sequentially, without
concurrent builds, tests or profilers. See persistent-handles-report.md.
"""
import argparse
import collections
import difflib
import importlib.util
import json
import os
from pathlib import Path
import re
import statistics
import sys

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("handle_support", Path(__file__).with_name("heap_read_reuse.py"))
support = importlib.util.module_from_spec(spec)
spec.loader.exec_module(support)
VARIANTS = ("baseline", "persistent")
SOURCES = support.SOURCES
save, load, digest, run = support.save, support.load, support.digest, support.run


def change_function(source, start, end, edits):
    a, b = source.index(start), source.index(end, source.index(start) + len(start))
    part = source[a:b]
    for old, new in edits:
        part = support.replace_once(part, old, new)
    return source[:a] + part + source[b:]


def variant_sources(repo):
    baseline = {n: (repo / "src" / n).read_text() for n in SOURCES}
    source = baseline["H5Mnative.c"]
    source = support.replace_once(source,
        "/* Experimental serial native maps. The index and heap are opened per operation,\n"
        " * so no per-handle copy of mutable storage state can hide another handle's writes.\n */",
        "/* Experimental per-map storage wrappers share mutable cache headers. */")
    source = support.replace_once(source, "    hid_t                mapl_id;\n",
        "    hid_t                mapl_id;\n    H5HF_t              *heap;\n    H5B2_t              *tree;\n")
    transfer = "    map->heap = heap;\n    map->tree = tree;\n    heap = NULL;\n    tree = NULL;\n    ret_value = map;"
    create_close = '''    /* Finish fallible storage cleanup before publishing the new handle. */
    if (H5B2_close(tree) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CLOSEERROR, NULL, "can't close map index");
    tree = NULL;
    if (H5HF_close(heap) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CLOSEERROR, NULL, "can't close map heap");
    heap = NULL;
'''
    source = change_function(source, "static H5M_native_t *\nH5M__native_create(",
        "/* Like H5G_open", [(create_close, ""), ("    ret_value          = map;", transfer)])
    open_close = '''    /* The caller still owns loc until all fallible storage cleanup is done. */
    if (H5B2_close(tree) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CLOSEERROR, NULL, "can't close map index");
    tree = NULL;
    if (H5HF_close(heap) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CLOSEERROR, NULL, "can't close map heap");
    heap = NULL;
'''
    source = change_function(source, "H5M_native_t *\nH5M_native_open(", "herr_t\nH5M_native_close(",
        [(open_close, ""), ("    ret_value = map;", transfer)])
    source = change_function(source, "herr_t\nH5M_native_close(", "static H5M_native_t *\nH5M__open_name(", [
        ("    assert(map && map->shared && map->shared->count);\n", '''    assert(map && map->shared && map->shared->count);
    /* Release storage while this map still owns a live file location. */
    if (map->tree && H5B2_close(map->tree) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close retained map index");
    map->tree = NULL;
    if (map->heap && H5HF_close(map->heap) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close retained map heap");
    map->heap = NULL;
''')])
    ordinary_close = '''    if (tree && H5B2_close(tree) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map index");
    if (heap && H5HF_close(heap) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map heap");
'''
    source = change_function(source, "static herr_t\nH5M__operate(", "static herr_t\nH5M__get(", [
        ("    H5HF_t          *heap = NULL;", "    H5HF_t          *heap = map->heap;"),
        ("    H5B2_t          *tree = NULL;", "    H5B2_t          *tree = map->tree;"),
        ('''    if (H5M_native_storage_open(map->oloc.file, map->info, &heap, &tree) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTOPENOBJ, FAIL, "can't open map storage");
''', ""), (ordinary_close, "")])
    source = change_function(source, "static herr_t\nH5M__get(", "static herr_t\nH5M__iterate(", [
        ("    H5B2_t         *tree   = NULL;", "    H5B2_t         *tree   = map->tree;"),
        ("    H5HF_t         *heap   = NULL;\n", ""),
        ('''            if (H5M_native_storage_open(map->oloc.file, map->info, &heap, &tree) < 0 ||
                H5B2_get_nrec(tree, &args->get.args.get_count.count) < 0)''',
         "            if (H5B2_get_nrec(tree, &args->get.args.get_count.count) < 0)"),
        (ordinary_close, "")])
    source = support.replace_once(source, "#define H5B2_FRIEND\n", "#define H5B2_FRIEND\n#define H5HF_FRIEND\n")
    source = support.replace_once(source, '#include "H5Iprivate.h"\n', '#include "H5Iprivate.h"\n#include "H5HFpkg.h"\n')
    helper = '''/* The huge-object tracker is shared and can outlive its original H5F_t. */
static void
H5M__storage_file(H5HF_t *heap, H5F_t *f)
{
    heap->hdr->f = f;
    if (heap->hdr->huge_bt2)
        H5B2_patch_file(heap->hdr->huge_bt2, f);
}

'''
    source = support.replace_once(source, "/* Validate both storage headers before invoking any record callbacks. */", helper + "/* Validate both storage headers before invoking any record callbacks. */")
    source = change_function(source, "herr_t\nH5M_native_storage_open(", "static herr_t\nH5M__check_file(", [
        ('done:\n', '    H5M__storage_file(*heap, f);\ndone:\n')])
    source = change_function(source, "static herr_t\nH5M__operate(", "static herr_t\nH5M__get(", [
        ('    ud.heap      = heap;', '    H5M__storage_file(heap, map->oloc.file);\n    ud.heap      = heap;')])
    source = change_function(source, "herr_t\nH5M_native_close(", "static H5M_native_t *\nH5M__open_name(", [
        ('    /* Release storage while this map still owns a live file location. */', '''    /* No inner tracker may retain this file context after its map closes. */
    if (map->heap) {
        H5M__storage_file(map->heap, map->oloc.file);
        if (H5HF__huge_term(map->heap->hdr) < 0)
            HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't release shared huge-object tracker");
    }
    /* Release storage while this map still owns a live file location. */''')])
    source = change_function(source, "herr_t\nH5M_native_close(", "static H5M_native_t *\nH5M__open_name(", [
        ('    FUNC_ENTER_NOAPI(FAIL)', '    FUNC_ENTER_NOAPI_TAG(map->oloc.addr, FAIL)'),
        ('    FUNC_LEAVE_NOAPI(ret_value)', '    FUNC_LEAVE_NOAPI_TAG(ret_value)')])
    assert source.count("hc.checksum_dblocks         = true;") == 2
    assert source.count("hc.managed.max_direct_size  = H5O_FHEAP_MAN_MAX_DIRECT_SIZE;") == 2
    assert source.count("H5M__pair_read(heap, &old, pair_size, pair)") == 1
    return {"baseline": baseline, "persistent": {**baseline, "H5Mnative.c": source}}


support.VARIANTS = VARIANTS
support.variant_sources = variant_sources


def environment(out, variant):
    temporary = out / "tool-tmp"
    temporary.mkdir(exist_ok=True)
    return dict(os.environ, LD_LIBRARY_PATH=str(out / variant), TMPDIR=str(temporary))


def build(repo, base, out):
    support.build(repo, base, out)
    meta = load(out / "manifest.json")
    flags = support.heap.tool_flags(repo, base)
    if "-DNDEBUG" not in meta["compile_commands"]["H5Mnative.c"]:
        flags.remove("-DNDEBUG")
    libs = ["-L" + str(base / "bin"), "-Wl,-rpath," + str(base / "bin"), "-lhdf5", "-lm", "-ldl"]
    path = repo / "docs/native-map-bench/map_handle_check.c"
    support.build_step(flags + ["-Wall", "-Wextra", "-Wconversion", "-Werror", path] + libs +
        ["-o", out / "map_handle_check"], out / "map_handle_check.compile.txt", out / "map_handle_check")
    save(out / "handle-manifest.json", {"driver_sha256": digest(Path(__file__)),
        "check_source_sha256": digest(path), "check_binary_sha256": digest(out / "map_handle_check"),
        "support_driver_sha256": digest(Path(support.__file__))})


def repair(repo, previous, out):
    # Keep the failed prototype and all successful builds. Only its changed
    # H5Mnative object and candidate link need repair; helpers have the same ABI.
    validate(previous)
    out.mkdir(parents=True, exist_ok=False)
    meta = load(previous / "manifest.json")
    base = Path(meta["base_build"])
    for name, expected in meta["reused_objects"].items():
        assert digest(base / name) == expected, name
    generated = variant_sources(repo)
    for name in SOURCES:
        assert generated["baseline"][name] == (previous / "baseline" / name).read_text()
    for v in VARIANTS:
        directory = out / v
        directory.mkdir()
        for name in SOURCES:
            (directory / name).write_text(generated[v][name])
        (directory / "source.diff").write_text("".join(difflib.unified_diff(
            generated["baseline"]["H5Mnative.c"].splitlines(True), generated[v]["H5Mnative.c"].splitlines(True),
            fromfile="baseline/H5Mnative.c", tofile=v + "/H5Mnative.c")))
        for name in ("native_map", "native_map_convert", "native_map_policy", "map_get_reuse_check"):
            os.link(previous / v / name, directory / name)
        if v == "baseline":
            os.link(previous / v / "libhdf5.so.1000", directory / "libhdf5.so.1000")
        else:
            cmd = support.compile_copy(meta["compile_commands"]["H5Mnative.c"], directory, "H5Mnative.c")
            support.build_step(cmd, directory / "H5Mnative.c.compile.txt", directory / "H5Mnative.c.o", cwd=base)
            cmd = list(meta["link_command"])
            cmd[cmd.index("-o") + 1] = str(directory / "libhdf5.so.1000")
            tree_root = previous
            while not (tree_root / v / "H5Mbtree.c.o").is_file():
                tree_root = Path(load(tree_root / "manifest.json")["repair_parent"])
            os.link(tree_root / v / "H5Mbtree.c.o", directory / "H5Mbtree.c.o")
            for name in SOURCES[:2]:
                obj = "src/CMakeFiles/hdf5-shared.dir/" + name + ".o"
                cmd[cmd.index(obj)] = str(directory / (name + ".o"))
            support.build_step(cmd, directory / "link.txt", directory / "libhdf5.so.1000", cwd=base)
    for name in ("map_lookup_profile", "map_convert_bench", "map_heap_inspect", "map_handle_check"):
        os.link(previous / name, out / name)
    meta["variants"] = {v: {"library": digest(out / v / "libhdf5.so.1000"),
        "sources": {n: digest(out / v / n) for n in SOURCES}} for v in VARIANTS}
    meta["repair_parent"] = str(previous)
    meta["repair_parent_manifest_sha256"] = digest(previous / "manifest.json")
    save(out / "manifest.json", meta)
    handle_meta = load(previous / "handle-manifest.json")
    handle_meta["driver_sha256"] = digest(Path(__file__))
    handle_meta["repair_parent"] = str(previous)
    save(out / "handle-manifest.json", handle_meta)
    print("Repaired only the candidate native-map object and link; retained all prior artifacts.", flush=True)


def validate(out):
    support.validate(out)
    assert digest(out / "map_handle_check") == load(out / "handle-manifest.json")["check_binary_sha256"]


def check(out):
    validate(out)
    for v in VARIANTS:
        env = environment(out, v)
        _, text = run(["ldd", out / "map_handle_check"], out / v / "handle-loaded-library.txt", env=env)
        assert str(out / v / "libhdf5.so.1000") in text
        programs = [("native_map", "All map tests passed."),
                    ("native_map_convert", "All map conversion tests passed."),
                    ("native_map_policy", "All map conversion policy tests passed."),
                    ("map_get_reuse_check", "All heap-read reuse checks passed."),
                    ("map_handle_check", "All persistent-handle checks passed.")]
        for name, sentinel in programs:
            directory = out / v / (name + "-run")
            directory.mkdir()
            cmd = [out / name, int(v == "persistent")] if name == "map_handle_check" else [out / v / name]
            _, text = run(cmd, directory / "result.txt", cwd=directory, env=env)
            assert sentinel in text and not list(directory.glob("*.h5"))
        print(v + ": all five correctness programs passed", flush=True)
    save(out / "checks-passed.json", {"variants": VARIANTS, "programs": [x[0] for x in programs]})


def data(out, previous):
    validate(out)
    assert (out / "checks-passed.json").is_file()
    old = load(previous / "data.json")
    rows = {}
    for name, info in old.items():
        assert digest(previous / name) == info["sha256"]
        os.link(previous / name, out / name)
        rows[name] = {**info, "source": str(previous / name)}
    save(out / "data.json", rows)
    observations = []
    for v in VARIANTS:
        for name in rows:
            _, text = run([out / "map_heap_inspect", out / name], out / v / (name + ".heap.txt"), env=environment(out, v))
            row = json.loads(next(x for x in text.splitlines() if x.startswith("{")))
            assert row["checksums"] == 1 and row["max_direct_size"] == 65536 and row["max_man_size"] == 4096
            observations.append({"variant": v, "file": name, **row})
    save(out / "heap-validation.json", observations)
    print("All shared fixtures verified; heap settings and checksums unchanged.", flush=True)


def paired(values):
    ratios = [a / b for a, b in zip(values["persistent"], values["baseline"])]
    return {"medians": {v: statistics.median(values[v]) for v in VARIANTS},
            "paired_percent": 100 * (statistics.median(ratios) - 1),
            "paired_range_percent": [100 * (min(ratios) - 1), 100 * (max(ratios) - 1)],
            "faster_pairs": sum(x < 1 for x in ratios), "values": values}


def timings(out, trials, lookups):
    validate(out)
    info = load(out / "data.json")
    for name in info:
        assert digest(out / name) == info[name]["sha256"]
    cpu = min(os.sched_getaffinity(0))
    results = []
    for case, mode, n in [(c, "both", n) for c in support.CASES for n in (10000, 100000)] + [
            (c, "value", 100000) for c in support.CASES if c != "identical"]:
        directory = out / f"warm_{case}_{mode}_n{n}"
        directory.mkdir()
        fields = {f: {v: [] for v in VARIANTS} for f in ("wall_us", "cpu_us")}
        for trial in range(trials):
            for v in VARIANTS if trial % 2 == 0 else VARIANTS[::-1]:
                log = directory / f"{v}_trial{trial}.txt"
                run(["taskset", "-c", cpu] + support.conversion_command(out, case, mode, n, lookups, 3), log, env=environment(out, v))
                rows = support.parse_conversion(log, case, mode, n, lookups, 3)
                for f in fields:
                    fields[f][v].append(statistics.median(x[f] for x in rows))
        result = {"case": case, "mode": mode, "entries": n, "lookups": lookups, "passes": 3,
                  "trials": trials, "cpu": cpu, **{f: paired(vs) for f, vs in fields.items()}}
        save(directory / "complete.json", result)
        results.append(result)
        print(case, mode, n, result["wall_us"]["paired_percent"], flush=True)
    cases = [(10000, 64, 64, "get"), (100000, 64, 64, "get"),
             (100000, 64, 0, "get"), (100000, 64, 1, "get"),
             (100000, 64, 64, "exists"), (100000, 64, 0, "exists"),
             (100000, 64, 1, "exists"), (1000, 4096, 64, "get")]
    for n, val, cache, op in cases:
        directory = out / f"bytes_n{n}_v{val}_c{cache}_{op}"
        directory.mkdir()
        nl = 20000 if val == 64 else 5000
        fields = {f: {v: [] for v in VARIANTS} for f in ("first_us", "later_us", "open_us", "later_hit", "last_cache_max", "last_cache_cur")}
        for trial in range(trials):
            for v in VARIANTS if trial % 2 == 0 else VARIANTS[::-1]:
                log = directory / f"{v}_trial{trial}.txt"
                _, text = run(["taskset", "-c", cpu, out / "map_lookup_profile", "lookup",
                    out / f"bytes_n{n}_v{val}.h5", n, nl, 4, op, "random", cache, val], log, env=environment(out, v))
                rows = [dict(re.findall(r"(\w+)=([^ ]+)", s)) for s in text.splitlines() if s.startswith("op=")]
                assert len(rows) == 4 and all(x["verified"] == "yes" and int(x["lookups"]) == nl for x in rows)
                if cache == 64:
                    assert all(float(x["mdc_hit_rate"]) == 1.0 for x in rows[1:])
                fields["first_us"][v].append(float(rows[0]["per_op"]))
                fields["later_us"][v].append(statistics.median(float(x["per_op"]) for x in rows[1:]))
                fields["open_us"][v].append(float(re.search(r"open file\+map: ([0-9.]+) us", text)[1]))
                fields["later_hit"][v].append(statistics.median(float(x["mdc_hit_rate"]) for x in rows[1:]))
                fields["last_cache_max"][v].append(int(rows[-1]["mdc_max"]))
                fields["last_cache_cur"][v].append(int(rows[-1]["mdc_cur"]))
        result = {"entries": n, "value_bytes": val, "cache_mib": cache, "operation": op,
                  "lookups": nl, "passes": 4, "trials": trials, "cpu": cpu,
                  **{f: paired(vs) for f, vs in fields.items()}}
        save(directory / "complete.json", result)
        results.append(result)
        print("bytes", n, val, cache, op, result["first_us"]["paired_percent"], result["later_us"]["paired_percent"], flush=True)
    for name in info:
        assert digest(out / name) == info[name]["sha256"]
    save(out / "timings.json", results)


def profile(out):
    validate(out)
    info = load(out / "data.json")
    results = []
    for case in ("identical", "integer_width", "string_padding"):
        directory = out / ("profile_" + case)
        directory.mkdir()
        fixture = out / f"{case}_n10000.h5"
        assert digest(fixture) == info[fixture.name]["sha256"]
        result = {"case": case, "lookups": 2000, "variants": {}}
        for v in VARIANTS:
            stem = directory / v
            run(["valgrind", "--tool=callgrind", "--instr-atstart=no", "--collect-atstart=no",
                "--toggle-collect=measured_batch", "--callgrind-out-file=" + str(stem.with_suffix(".out"))]
                + support.conversion_command(out, case, "both", 10000, 2000, 1), stem.with_suffix(".txt"), env=environment(out, v))
            support.parse_conversion(stem.with_suffix(".txt"), case, "both", 10000, 2000, 1)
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
            observed = {n: calls[n] for n in ("H5Mget", "H5HF_open", "H5B2_open_checked", "H5HF_close", "H5B2_close", "H5HF_read", "H5HF_get_obj_len", "H5HF_op", "H5T_convert")}
            assert observed["H5Mget"] == observed["H5HF_op"] == observed["H5HF_read"] == observed["H5HF_get_obj_len"] == 2000
            for n in ("H5HF_open", "H5B2_open_checked", "H5HF_close", "H5B2_close"):
                assert observed[n] == (2000 if v == "baseline" else 0), (v, n, observed)
            assert observed["H5T_convert"] == (0 if case == "identical" else 4000)
            run(["callgrind_annotate", "--inclusive=yes", "--threshold=100", "--auto=no", stem.with_suffix(".out")], stem.with_suffix(".inclusive.txt"))
            assert any("(100.0%)" in l and ":measured_batch " in l for l in stem.with_suffix(".inclusive.txt").read_text().splitlines())
            result["variants"][v] = {"instructions_per_lookup": total[0] / 2000, "calls": observed}
        result["percent"] = 100 * (result["variants"]["persistent"]["instructions_per_lookup"] / result["variants"]["baseline"]["instructions_per_lookup"] - 1)
        save(directory / "complete.json", result)
        results.append(result)
        print(json.dumps(result), flush=True)
    save(out / "profiles.json", results)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("stage", choices=("build", "repair", "check", "data", "timings", "profile"))
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--base-build", type=Path)
    p.add_argument("--previous", type=Path)
    p.add_argument("--trials", type=int, default=6)
    p.add_argument("--lookups", type=int, default=100000)
    a = p.parse_args()
    repo, out = Path(__file__).resolve().parents[2], a.output.resolve()
    if out.is_relative_to(repo) or not 2 <= a.trials <= 20 or not 1 <= a.lookups <= 1000000:
        p.error("external output required; trials 2..20, lookups 1..1000000")
    if a.stage == "build":
        if a.base_build is None:
            p.error("build requires --base-build")
        build(repo, a.base_build.resolve(), out)
    elif a.stage == "repair":
        if a.previous is None:
            p.error("repair requires --previous")
        repair(repo, a.previous.resolve(), out)
    elif a.stage == "check":
        check(out)
    elif a.stage == "data":
        if a.previous is None:
            p.error("data requires --previous")
        data(out, a.previous.resolve())
    elif a.stage == "timings":
        timings(out, a.trials, a.lookups)
    else:
        profile(out)


if __name__ == "__main__":
    main()
