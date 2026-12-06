#!/usr/bin/env python3
"""Measure native map heap block caps without changing production source.

Requires an up-to-date Ninja shared HDF5 build with the map API enabled.
All generated source, objects, libraries, maps, and results go under --output.
Stages: build, tools, tests-build, generate, timings, inserts, check, profile, summary.
See heap-block-report.md for the measured procedure and its limits.
"""

import argparse
import difflib
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import statistics
import struct
import subprocess

CAPS = (64, 32, 16, 8)
WORKLOADS = ((10000, 64), (100000, 64))
INSPECTOR = r'''
#define H5O_FRIEND
#define H5HF_FRIEND
#include "H5private.h"
#include "H5ACprivate.h"
#include "H5CXprivate.h"
#include "H5HFpkg.h"
#include "H5Mnativeprivate.h"
#include "H5Oprivate.h"
#include "H5VLprivate.h"
#include <stdio.h>
#include <stdlib.h>
#define REQUIRE(c) do { if (!(c)) return 2; } while (0)
int main(int argc, char **argv)
{
    H5CX_node_t ctx = {{0}, NULL};
    H5O_loc_t *loc;
    H5O_map_t *info;
    H5HF_t *heap;
    hid_t fapl, file, map;
    REQUIRE(argc == 2);
    REQUIRE(H5open() >= 0);
    REQUIRE((fapl = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
    REQUIRE(H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    REQUIRE((file = H5Fopen(argv[1], H5F_ACC_RDONLY, fapl)) >= 0);
    REQUIRE((map = H5Mopen(file, "m", H5P_DEFAULT)) >= 0);
    REQUIRE(H5CX_push(&ctx) >= 0);
    REQUIRE((loc = H5M_native_oloc(H5VL_object(map))) != NULL);
    REQUIRE(H5AC_ignore_tags(loc->file) >= 0);
    REQUIRE((info = H5O_msg_read(loc, H5O_MAP_ID, NULL)) != NULL);
    REQUIRE((heap = H5HF_open(loc->file, info->heap_addr)) != NULL);
    printf("{\"heap_addr\":%llu,\"max_direct_size\":%llu,\"max_man_size\":%u,"
           "\"checksums\":%u,\"direct_overhead\":%zu,\"managed_objects\":%llu}\n",
           (unsigned long long)info->heap_addr,
           (unsigned long long)heap->hdr->man_dtable.cparam.max_direct_size,
           heap->hdr->max_man_size, (unsigned)heap->hdr->checksum_dblocks,
           (size_t)H5HF_MAN_ABS_DIRECT_OVERHEAD(heap->hdr),
           (unsigned long long)heap->hdr->man_nobjs);
    REQUIRE(H5HF_close(heap) >= 0);
    H5O_msg_free(H5O_MAP_ID, info);
    REQUIRE(H5CX_pop(false) >= 0);
    REQUIRE(H5Mclose(map) >= 0 && H5Fclose(file) >= 0 && H5Pclose(fapl) >= 0);
    return 0;
}
'''


def run(argv, log, *, cwd=None, env=None, expect=0):
    result = subprocess.run([str(a) for a in argv], cwd=cwd, env=env,
                            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    log.write_text("# " + shlex.join([str(a) for a in argv]) + "\n" + result.stdout)
    if expect is not None and result.returncode != expect:
        raise RuntimeError(f"exit {result.returncode}: {log}\n{result.stdout[-4000:]}")
    return result


def env_for(out, cap):
    env = os.environ.copy()
    env["LD_LIBRARY_PATH"] = str(out / f"cap{cap}")
    return env


def query(build, target):
    text = subprocess.check_output(["ninja", "-C", str(build), "-t", "commands", target], text=True)
    return text.splitlines()


def build_variants(repo, base, out):
    run(["cmake", "--build", base, "--target", "hdf5-shared", "--parallel", "6"],
        out / "baseline-build.txt")
    obj_name = "src/CMakeFiles/hdf5-shared.dir/H5Mnative.c.o"
    compile_lines = query(base, obj_name)
    compile_cmd = shlex.split(next(line for line in compile_lines if " -c " in line and "H5Mnative.c" in line))
    link_lines = query(base, "bin/libhdf5.so.1000.0.0")
    link_cmd = shlex.split(next(line for line in link_lines if " -shared " in line))
    assert link_cmd[:2] == [":", "&&"] and link_cmd[-2:] == ["&&", ":"]
    link_cmd = [arg for arg in link_cmd[2:-2] if not arg.startswith("-Wl,--dependency-file=")]
    source = (repo / "src/H5Mnative.c").read_text()
    anchor = "hc.managed.max_direct_size  = H5O_FHEAP_MAN_MAX_DIRECT_SIZE;"
    assert source.count(anchor) == 2
    assert source.count("hc.checksum_dblocks         = true;") == 2
    assert source.count("hc.max_man_size             = H5O_FHEAP_MAX_MAN_SIZE;") == 2
    manifest = {"source_sha256": hashlib.sha256(source.encode()).hexdigest(),
                "base_build": str(base), "caps_kib": list(CAPS),
                "checksums": True, "max_man_size": 4096,
                "compile_command": compile_cmd, "link_command": link_cmd}
    for cap in CAPS + (4,):
        variant = out / f"cap{cap}"
        variant.mkdir(exist_ok=True)
        changed = source if cap == 64 else source.replace(anchor, f"hc.managed.max_direct_size  = ({cap} * 1024);")
        src = variant / "H5Mnative.c"
        src.write_text(changed)
        (variant / "source.diff").write_text("".join(difflib.unified_diff(
            source.splitlines(True), changed.splitlines(True), fromfile="original/H5Mnative.c",
            tofile=f"cap{cap}/H5Mnative.c")))
        cmd = []
        i = 0
        while i < len(compile_cmd):
            arg = compile_cmd[i]
            if arg == "-MD":
                i += 1
                continue
            if arg in ("-MT", "-MF"):
                i += 2
                continue
            if arg in ("-o", "-c"):
                cmd.extend([arg, str(variant / "H5Mnative.o") if arg == "-o" else str(src)])
                i += 2
                continue
            cmd.append(arg)
            i += 1
        run(cmd, variant / "compile.txt", cwd=base)
        cmd = list(link_cmd)
        cmd[cmd.index("-o") + 1] = str(variant / "libhdf5.so.1000")
        assert cmd.count(obj_name) == 1
        cmd[cmd.index(obj_name)] = str(variant / "H5Mnative.o")
        run(cmd, variant / "link.txt", cwd=base)
        symlink = variant / "libhdf5.so"
        if not symlink.is_symlink():
            symlink.symlink_to("libhdf5.so.1000")
        print(f"built cap={cap} KiB with checksums enabled", flush=True)
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    build_tools(repo, base, out)


def tool_flags(repo, base):
    return ["cc", "-O2", "-g", "-DNDEBUG", "-D_POSIX_C_SOURCE=200809L",
            "-DH5_BUILT_AS_DYNAMIC_LIB", "-I" + str(repo / "src"), "-I" + str(base / "src"),
            "-I" + str(repo / "src/H5FDsubfiling"), "-I" + str(repo / "test")]


def build_tools(repo, base, out):
    common = tool_flags(repo, base)
    libs = ["-L" + str(base / "bin"), "-Wl,-rpath," + str(base / "bin"), "-lhdf5", "-lm", "-ldl"]
    run(common + [str(repo / "docs/native-map-bench/map_lookup_profile.c")] + libs +
        ["-o", str(out / "map_lookup_profile")], out / "harness-build.txt")
    (out / "map_heap_inspect.c").write_text(INSPECTOR)
    run(common + [str(out / "map_heap_inspect.c")] + libs +
        ["-o", str(out / "map_heap_inspect")], out / "inspector-build.txt")
    build_tests(repo, base, out)


def build_tests(repo, base, out):
    template = (repo / "test/H5srcdir_str.h.in").read_text()
    (out / "H5srcdir_str.h").write_text(template.replace("@srcdir@", str(repo / "test")))
    common = tool_flags(repo, base) + ["-I" + str(out)]
    libs = ["-L" + str(base / "bin"), "-Wl,-rpath," + str(base / "bin"), "-lhdf5", "-lm", "-ldl"]
    run(common + [str(repo / "test/native_map.c"), str(repo / "test/h5test.c"),
                  str(repo / "test/testframe.c")] + libs + ["-o", str(out / "native_map")],
        out / "native-map-build.txt")


def data_name(out, cap, n, value):
    return out / f"cap{cap}/n{n}_v{value}.h5"


def generate(out):
    for cap in CAPS:
        for n, value in WORKLOADS:
            run([out / "map_lookup_profile", "build", data_name(out, cap, n, value), n, value],
                out / f"cap{cap}/generate_n{n}_v{value}.txt", env=env_for(out, cap))
        print(f"generated cap={cap} maps", flush=True)


def timings(out, cache, trials):
    if any(out.glob(f"cap*/timing_*_cache{cache}_trial*.txt")):
        raise RuntimeError("timings already exist for this cache; use a fresh output directory")
    for trial in range(trials):
        # Reverse traversal on alternate trials to reduce ordering bias.
        caps = CAPS if trial % 2 == 0 else CAPS[::-1]
        for cap in caps:
            for n, value in WORKLOADS:
                log = out / f"cap{cap}/timing_n{n}_v{value}_cache{cache}_trial{trial}.txt"
                run([out / "map_lookup_profile", "lookup", data_name(out, cap, n, value), n,
                     20000, 4, "get", "random", cache, value], log, env=env_for(out, cap))
        print(f"cache={cache} MiB trial={trial + 1}/{trials} verified", flush=True)


def inserts(out, trials):
    for trial in range(trials):
        caps = CAPS if trial % 2 == 0 else CAPS[::-1]
        for cap in caps:
            path = out / f"cap{cap}/insert_trial{trial}.h5"
            run([out / "map_lookup_profile", "build", path, 100000, 64],
                out / f"cap{cap}/insert_trial{trial}.txt", env=env_for(out, cap))
            run([out / "map_lookup_profile", "lookup", path, 100000, 256, 1,
                 "get", "random", 64, 64],
                out / f"cap{cap}/insert_trial{trial}_verify.txt", env=env_for(out, cap))
        print(f"creation trial={trial + 1}/{trials} verified", flush=True)


def check(out):
    observations = []
    for cap in CAPS:
        env = env_for(out, cap)
        loaded = run(["ldd", out / "map_lookup_profile"], out / f"cap{cap}/loaded-library.txt", env=env)
        assert str(out / f"cap{cap}/libhdf5.so.1000") in loaded.stdout
        for n, value in WORKLOADS:
            data = data_name(out, cap, n, value)
            result = run([out / "map_heap_inspect", data],
                         out / f"cap{cap}/inspect_n{n}_v{value}.txt", env=env)
            info = json.loads(result.stdout)
            assert info["max_direct_size"] == cap * 1024 and info["checksums"] == 1
            assert info["max_man_size"] == 4096 and info["managed_objects"] == n
            observations.append({"cap_kib": cap, "entries": n, "value_bytes": value,
                                 "file_bytes": data.stat().st_size, **info})
        testdir = out / f"cap{cap}/tests"
        testdir.mkdir(exist_ok=True)
        run([out / "native_map"], testdir / "native-map.txt", cwd=testdir, env=env)
        data = data_name(out, cap, 100000, 64)
        info = next(row for row in observations if row["cap_kib"] == cap and row["entries"] == 100000)
        raw = bytearray(data.read_bytes())
        offset = 0
        blocks = 0
        while True:
            offset = raw.find(b"FHDB", offset)
            if offset < 0:
                break
            if raw[offset + 4] == 0 and struct.unpack_from("<Q", raw, offset + 5)[0] == info["heap_addr"]:
                raw[offset + info["direct_overhead"] - 4] ^= 1
                blocks += 1
            offset += 4
        assert blocks > 0
        corrupt = out / f"cap{cap}/corrupt-checksum.h5"
        corrupt.write_bytes(raw)
        result = run([out / "map_lookup_profile", "lookup", corrupt, 100000, 1, 1,
                      "get", "same", 0, 64], out / f"cap{cap}/corrupt-checksum.txt", env=env, expect=None)
        assert result.returncode != 0 and "incorrect metadata checksum after all read attempts" in result.stdout
        print(f"cap={cap}: native map tests passed; stored checksum flag and corruption rejection verified", flush=True)
    result = run([out / "map_lookup_profile", "build", out / "cap4/refused.h5", 1, 64],
                 out / "cap4/creation-refusal.txt", env=env_for(out, 4), expect=None)
    assert result.returncode != 0 and "not large enough to hold all managed blocks" in result.stdout
    (out / "storage.json").write_text(json.dumps(observations, indent=2) + "\n")
    print("4 KiB cap refused with the unchanged 4096-byte managed-object threshold", flush=True)


def profile(out, caps=CAPS):
    for cap in caps:
        run(["valgrind", "--tool=callgrind", "--collect-atstart=no", "--toggle-collect=H5Mget",
             "--callgrind-out-file=" + str(out / f"cap{cap}/callgrind.out"),
             out / "map_lookup_profile", "lookup", data_name(out, cap, 100000, 64),
             100000, 5000, 2, "get", "random", 1, 64],
            out / f"cap{cap}/callgrind.txt", env=env_for(out, cap))
        run(["callgrind_annotate", "--inclusive=yes", "--threshold=100", "--auto=no",
             out / f"cap{cap}/callgrind.out"], out / f"cap{cap}/callgrind-inclusive.txt")
        print(f"cap={cap}: callgrind complete", flush=True)


def summary(out):
    rows = []
    for cap in CAPS:
        for n, value in WORKLOADS:
            for cache in (0, 1, 4, 64):
                trials = []
                for path in sorted((out / f"cap{cap}").glob(f"timing_n{n}_v{value}_cache{cache}_trial*.txt")):
                    passes = []
                    for line in path.read_text().splitlines():
                        if line.startswith("op=get"):
                            fields = dict(re.findall(r"(\w+)=([^ ]+)", line))
                            assert fields["verified"] == "yes"
                            passes.append({"us": float(fields["per_op"]), "hit": float(fields["mdc_hit_rate"]),
                                           "max": int(fields["mdc_max"]), "cur": int(fields["mdc_cur"])})
                    assert len(passes) == 4
                    trials.append(passes)
                if not trials:
                    continue
                first = [p[0]["us"] for p in trials]
                warm = [statistics.median(p[i]["us"] for i in (1, 2, 3)) for p in trials]
                row = {"cap_kib": cap, "entries": n, "value_bytes": value, "cache_mib": cache,
                       "trials": len(trials), "first_us": statistics.median(first),
                       "first_min": min(first), "first_max": max(first),
                       "later_us": statistics.median(warm), "later_min": min(warm), "later_max": max(warm),
                       "first_hit": statistics.median(p[0]["hit"] for p in trials),
                       "later_hit": statistics.median(statistics.median(p[i]["hit"] for i in (1, 2, 3))
                                                      for p in trials),
                       "last_cache_max": statistics.median(p[3]["max"] for p in trials),
                       "last_cache_cur": statistics.median(p[3]["cur"] for p in trials)}
                rows.append(row)
                print(json.dumps(row))
    (out / "summary.json").write_text(json.dumps(rows, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", choices=("build", "tools", "tests-build", "generate", "timings", "inserts", "check", "profile", "summary"))
    parser.add_argument("--base-build", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--cache", type=int, choices=(0, 1, 4, 64), default=0)
    parser.add_argument("--trials", type=int, default=5)
    parser.add_argument("--cap", type=int, choices=CAPS, help="one cap for the profile stage")
    args = parser.parse_args()
    if not 1 <= args.trials <= 20:
        parser.error("--trials must be between 1 and 20")
    repo = Path(__file__).resolve().parents[2]
    base, out = args.base_build.resolve(), args.output.resolve()
    if out.is_relative_to(repo):
        parser.error("--output must be outside the repository")
    out.mkdir(parents=True, exist_ok=True)
    if args.stage in ("build", "generate") and any(out.glob("cap*/timing_*.txt")):
        parser.error("cannot rebuild or regenerate after timing; use a fresh output directory")
    if args.stage == "build":
        build_variants(repo, base, out)
    elif args.stage == "tools":
        build_tools(repo, base, out)
    elif args.stage == "tests-build":
        build_tests(repo, base, out)
    elif args.stage == "generate":
        generate(out)
    elif args.stage == "timings":
        timings(out, args.cache, args.trials)
    elif args.stage == "inserts":
        inserts(out, args.trials)
    elif args.stage == "check":
        check(out)
    elif args.stage == "profile":
        profile(out, (args.cap,) if args.cap is not None else CAPS)
    else:
        summary(out)


if __name__ == "__main__":
    main()
