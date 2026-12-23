#!/usr/bin/env python3
"""End-to-end regression for bench/offline_report.py. Usage: test_offline_report.py RUNNER BUILD_DIR SCRATCH

Runs the real runner once on the real build (smallest trial counts), then checks the refusals on
fake build directories whose executables are stubs. Nothing here touches a network.
"""
import csv
import io
import json
import runpy
import os
import shutil
import subprocess
import sys
import time

runner, build, scratch = (os.path.abspath(a) for a in sys.argv[1:4])
shutil.rmtree(scratch, ignore_errors=True)
os.makedirs(scratch)
failures = []


def check(cond, what):
    if not cond:
        failures.append(what)
        print("FAIL: " + what)


def run(build_dir, out, *extra, env=None):
    return subprocess.run([sys.executable, runner, "--build-dir", build_dir, "--output", out, *extra],
                          capture_output=True, text=True, timeout=600, env=env)


def fake_build(name, cache_extra="", stub="#!/bin/sh\nexit 1\n"):
    d = os.path.join(scratch, name)
    os.makedirs(d)
    with open(os.path.join(d, "CMakeCache.txt"), "w") as f:
        f.write("CMAKE_BUILD_TYPE:STRING=Debug\nOBJSTORE_ENABLE_TEST_HOOKS:BOOL=ON\n"
                "OBJSTORE_LIVE_S3_SLOTS:BOOL=ON\nOBJSTORE_LIVE_S3_READ:BOOL=OFF\n"
                "OBJSTORE_LIVE_S3_SMOKE:BOOL=OFF\n" + cache_extra)
    for b in ("bench_s3_discovery", "bench_native_traffic"):
        p = os.path.join(d, b)
        with open(p, "w") as f:
            f.write(stub)
        os.chmod(p, 0o755)
    return d


# 1. Real end-to-end run.
secret = "sk-test-secret-value"
env = dict(os.environ, AWS_SECRET_ACCESS_KEY=secret, AWS_ACCESS_KEY_ID=secret)
out = os.path.join(scratch, "report")
r = run(build, out, "--measured", "2", "--warmup", "1", env=env)
check(r.returncode == 0, "real run exits 0: " + r.stderr)
names = ["discovery.csv", "manifest.json"] + [n % p for p in ("fixed", "hybrid") for n in (
    "native_traffic_%s.csv", "native_amplification_%s.csv", "native_trials_%s.csv")]
if r.returncode == 0:
    check(sorted(os.listdir(out)) == sorted(names), "report directory holds exactly the expected files")
    m = json.load(open(os.path.join(out, "manifest.json")))
    check(m["status"] == "complete" and m["parameters"]["measured"] == 2 and m["parameters"]["warmup"] == 1, "manifest status")
    check(set(m["binaries"]) == {"bench_s3_discovery", "bench_native_traffic"}
          and all(len(b["sha256"]) == 64 for b in m["binaries"].values()), "binary digests recorded")
    check(set(m["files"]) == set(names) - {"manifest.json"}, "every output has a digest")
    mt = os.path.getmtime(os.path.join(out, "manifest.json"))
    check(all(os.path.getmtime(os.path.join(out, n)) <= mt for n in names), "manifest written last")
    blob = open(os.path.join(out, "manifest.json")).read()
    check(secret not in blob and "AWS_" not in blob, "no credentials or environment in the manifest")
    check(m["build"]["live_switches"] == {"OBJSTORE_LIVE_S3_READ": "OFF", "OBJSTORE_LIVE_S3_SMOKE": "OFF"}, "live switches recorded OFF")
    before = open(os.path.join(out, "discovery.csv")).read()
    r2 = run(build, out, "--measured", "1", "--warmup", "0")
    check(r2.returncode != 0 and "overwrite" in r2.stderr, "existing output is refused")
    check(open(os.path.join(out, "discovery.csv")).read() == before, "refused run leaves files unchanged")

# 2. Argument bounds.
for extra in (("--measured", "0"), ("--measured", "101"), ("--warmup", "21"), ("--warmup", "-1")):
    r = run(build, os.path.join(scratch, "bad"), *extra)
    check(r.returncode != 0 and not os.path.exists(os.path.join(scratch, "bad")), "rejects " + " ".join(extra))

# 3. Live switch on, or a live executable present.
d = fake_build("live_on", "OBJSTORE_LIVE_S3_READ:BOOL=ON\n")
r = run(d, os.path.join(scratch, "o1"))
check(r.returncode != 0 and "OBJSTORE_LIVE_S3_READ" in r.stderr and not os.path.exists(os.path.join(scratch, "o1")),
      "live read switch refused before any output")
d = fake_build("live_bin")
open(os.path.join(d, "test_store_s3_live_smoke"), "w").close()
r = run(d, os.path.join(scratch, "o2"))
check(r.returncode != 0 and "live executable" in r.stderr, "live executable refused")

# 4. A failing benchmark leaves no manifest and no csv.
d = fake_build("failing")
o = os.path.join(scratch, "o3")
r = run(d, o)
check(r.returncode != 0 and not os.path.exists(os.path.join(o, "manifest.json"))
      and not [n for n in os.listdir(o) if n.endswith(".csv")], "failed child: no manifest, no csv")

# 5. Output that fails validation leaves no manifest.
d = fake_build("garbage", stub="#!/bin/sh\necho nonsense\n")
o = os.path.join(scratch, "o4")
r = run(d, o)
check(r.returncode != 0 and not os.path.exists(os.path.join(o, "manifest.json")), "invalid output: no manifest")

# 6. Synthetic sweep: keep the full matrix and rank boundary cheap under Debug.
report = runpy.run_path(runner)
header = report["SWEEP_HEADER"]


def synthetic(name, policy, argv, stage, trial):
    _, mode, size, alignment = argv
    size = int(size)
    address = 1048576 + (4 if alignment == "shifted" else 0)
    last = (address + size - 1) // 4096
    elapsed = 999 if stage == "warmup" else 21 - trial
    extents = int(policy == "hybrid" and size == 1048576 and alignment == "aligned")
    row = [policy, alignment, 2048, (address - 2048) // 4, address, 256, last, last - 255, size,
           2, 32, 4, 512, 1, 0, 400, 1, 256, 1, 112, 1, 64, 1, 80, extents,
           6291456, 2, 9437184, 1, 0, elapsed]
    return ",".join(header) + "\n" + ",".join(map(str, row)) + "\n"


files = report["run_sweep"]("bench_native_traffic", 20, 1, synthetic)
summary = list(csv.DictReader(io.StringIO(files["native_sweep.csv"])))
raw = list(csv.DictReader(io.StringIO(files["native_sweep_samples.csv"])))
expected = {(p, a, n) for p in ("fixed", "hybrid") for a in ("aligned", "shifted")
            for n in (4, 64, 512, 1024, 2048, 4096, 8192, 16384, 65536, 262144, 1048576, 4194304)}
check(len(summary) == 48 and {(r["policy"], r["alignment"], int(r["logical_bytes"])) for r in summary} == expected,
      "sweep matrix")
check(len(raw) == 48 * 21 and sum(r["stage"] == "warmup" for r in raw) == 48, "sweep raw samples")
check(all((r["samples"], r["median_transaction_ns"], r["p95_transaction_ns"]) == ("20", "10", "19")
          for r in summary), "warmup exclusion, floor median and nearest rank")
check([float(summary[0][k + "_amplification"]) for k in ("transfer", "immutable_storage", "update_get",
       "total", "post_read")] == [128, 100, 8, 136, 1.5], "sweep amplification denominators")

for field in ("policy", "alignment", "logical_bytes", "file_address", "pages", "post_logical_bytes",
              "update_put_calls", "update_put_bytes", "created_immutable_bytes", "transaction_ns", "post_get_calls"):
    def corrupt(*args, **kwargs):
        text = synthetic(*args, **kwargs)
        if kwargs["stage"] == "warmup":
            return text
        columns, row = text.splitlines()
        values = row.split(",")
        # A different positive GET count is valid by itself, but must match the warmup.
        values[header.index(field)] = "3" if field == "post_get_calls" else "0"
        return columns + "\n" + ",".join(values) + "\n"

    try:
        report["run_sweep"]("bench_native_traffic", 1, 1 if field == "post_get_calls" else 0, corrupt)
        check(False, "accepted invalid sweep " + field)
    except report["ReportError"]:
        pass

# 7. M7.9b.2 locality: hand-written geometry, independent of the runner's own plan table.
# case: (logical calls, span bytes, first page, last page, unique pages, touched extents)
GEOMETRY = {
    "single_64k": (1, 65536, 256, 271, 16, 1),
    "adjacent_4k_x16": (16, 65536, 256, 271, 16, 1),
    "strided_4k_x16": (16, 249856, 256, 316, 16, 1),
    "regions_4k_x16": (16, 802816, 256, 451, 16, 1),
    "adjacent_256b_x256": (256, 65536, 256, 271, 16, 1),
    "page_strided_256b_x256": (256, 1044736, 256, 511, 256, 1),
    "spread_4k_x16": (16, 3936256, 256, 1216, 16, 4),
}
check(list(report["LOCALITY_CASES"]) == list(GEOMETRY), "locality case list and order")
lheader = report["LOCALITY_HEADER"]


def locality_row(policy_, case_, elapsed=5, **override):
    calls, span, first, last, unique, extents = GEOMETRY[case_]
    v = dict(policy=policy_, case=case_, dataset_offset=2048, start_element=261632, file_address=1048576,
             logical_calls=calls, logical_bytes=65536, span_bytes=span, first_page=first, last_page=last,
             span_pages=last - first + 1, unique_pages=unique, touched_extents=extents, native_extents=0,
             update_get_calls=2, update_get_bytes=32, update_put_calls=4, update_put_bytes=512,
             update_stat_calls=1, update_stat_bytes=0, created_immutable_bytes=400, pack_calls=1,
             pack_bytes=256, node_calls=1, node_bytes=112, commit_calls=1, commit_bytes=64, ref_calls=1,
             ref_bytes=80, post_logical_bytes=6291456, post_get_calls=2, post_get_bytes=9437184,
             post_stat_calls=1, post_stat_bytes=0, transaction_ns=elapsed)
    v.update(override)
    return ",".join(lheader) + "\n" + ",".join(str(v[k]) for k in lheader) + "\n"


def synthetic_locality(name, policy, argv, stage, trial):
    check(argv[1] == "locality" and len(argv) == 3, "locality argv")
    return locality_row(policy, argv[2], 999 if stage == "warmup" else 21 - trial)


lfiles = report["run_locality"]("bench_native_traffic", 20, 1, synthetic_locality)
lsummary = list(csv.DictReader(io.StringIO(lfiles["native_locality.csv"])))
lraw = list(csv.DictReader(io.StringIO(lfiles["native_locality_samples.csv"])))
check(len(lsummary) == 14 and len(lraw) == 14 * 21, "locality matrix and raw samples")
check([(r["policy"], r["case"]) for r in lsummary] == [(p, c) for p in ("fixed", "hybrid") for c in GEOMETRY],
      "locality row order")
check(all((r["samples"], r["median_transaction_ns"], r["p95_transaction_ns"]) == ("20", "10", "19")
          for r in lsummary), "locality warmup exclusion, floor median and nearest rank")
regions = lsummary[3]
check(float(regions["span_amplification"]) == 802816 / 65536 and float(regions["page_density"]) == 16 / 196
      and float(regions["transfer_amplification"]) == 512 / 65536 and float(regions["put_bytes_vs_single"]) == 1.0
      and float(regions["post_read_amplification"]) == 1.5, "locality ratios")
spread = lsummary[6]
check(spread["case"] == "spread_4k_x16" and int(spread["span_pages"]) == 961
      and int(spread["unique_pages"]) == 16 and int(spread["touched_extents"]) == 4
      and float(spread["span_amplification"]) == 3936256 / 65536
      and float(spread["page_density"]) == 16 / 961, "spread_4k_x16 geometry and ratios")


def locality_fails(field, value, case="regions_4k_x16", policy="fixed", mode="always"):
    def corrupt(name, pol, argv, stage, trial):
        if mode == "later" and trial == 1 and stage == "warmup":
            return locality_row(pol, argv[2])
        extra = {field: value} if pol == policy and argv[2] == case else {}
        return locality_row(pol, argv[2], **extra)
    try:
        report["run_locality"]("bench_native_traffic", 1, 1 if mode == "later" else 0, corrupt)
    except report["ReportError"]:
        return True
    return False


for field, value in (("logical_calls", 15), ("logical_bytes", 65535), ("span_bytes", 65536), ("first_page", 255),
                     ("last_page", 450), ("span_pages", 195), ("unique_pages", 17), ("touched_extents", 2),
                     ("native_extents", 2), ("dataset_offset", 0), ("file_address", 2097152),
                     ("post_logical_bytes", 1), ("update_put_calls", 5), ("update_put_bytes", 511),
                     ("pack_calls", 0), ("ref_bytes", 81), ("commit_calls", 2), ("created_immutable_bytes", 0),
                     ("created_immutable_bytes", 600), ("update_get_calls", 0), ("post_get_bytes", 0),
                     ("update_stat_bytes", 1), ("transaction_ns", 0)):
    check(locality_fails(field, value), "accepted invalid locality " + field)
check(locality_fails("update_get_bytes", 33, mode="later"), "accepted a locality repeat with changed non-timing fields")
check(locality_fails("policy", "hybrid"), "accepted the wrong policy")
# Logical writes must agree between map policies.
check(locality_fails("unique_pages", 16, case="strided_4k_x16", policy="hybrid") is False,
      "identical policies are accepted")
check(locality_fails("native_extents", 1, policy="fixed"), "fixed policy cannot report native extents")
check(locality_fails("touched_extents", 1, case="spread_4k_x16"), "wrong touched_extents for spread_4k_x16")
check(locality_fails("span_pages", 960, case="spread_4k_x16"), "wrong span_pages for spread_4k_x16")
check(locality_fails("native_extents", 5, case="spread_4k_x16", policy="hybrid"),
      "hybrid native_extents above touched_extents refused")
check(locality_fails("native_extents", 1, case="spread_4k_x16", policy="fixed"),
      "fixed policy cannot report native extents on spread_4k_x16")
try:
    report["run_locality"]("bench_native_traffic", 1, 0, lambda name, pol, argv, stage, trial:
                           locality_row(pol, argv[2], **({"native_extents": GEOMETRY[argv[2]][5]}
                                                         if pol == "hybrid" else {})))
    check(True, "hybrid native extent within touched extents accepted")
except report["ReportError"]:
    check(False, "hybrid native extent within touched extents accepted")

# 8. Real locality run: smallest trial counts, both policies, and the native CLI refusals.
out = os.path.join(scratch, "locality")
r = run(build, out, "--locality", "--measured", "1", "--warmup", "0", env=env)
check(r.returncode == 0, "real locality run exits 0: " + r.stderr)
if r.returncode == 0:
    m = json.load(open(os.path.join(out, "manifest.json")))
    check(m["milestone"] == "M7.9b.2" and m["parameters"]["locality"] is True
          and set(m["parameters"]["locality_cases"]) == set(GEOMETRY), "locality manifest")
    check("native_locality.csv" in m["files"] and "native_locality_samples.csv" in m["files"]
          and "native_sweep.csv" not in m["files"], "locality files digested, sweep absent")
    check(all(c["argv"][1] == "locality" for c in m["commands"] if c["output"].startswith("native_locality")
              and len(c["argv"]) == 3), "locality commands recorded")
    check(sum(c["output"] == "native_locality_samples.csv" for c in m["commands"]) == 14, "fourteen locality commands")
    rows = list(csv.DictReader(open(os.path.join(out, "native_locality.csv"))))
    check(len(rows) == 14 and all(int(x["logical_bytes"]) == 65536 for x in rows), "real locality rows")
    spread_rows = [x for x in rows if x["case"] == "spread_4k_x16"]
    check(len(spread_rows) == 2 and all((int(x["unique_pages"]), int(x["span_pages"]), int(x["touched_extents"]))
                                        == (16, 961, 4) for x in spread_rows), "real spread_4k_x16 geometry")
    check("AWS_" not in json.dumps(m) and secret not in json.dumps(m), "no credentials in the locality manifest")
    check(all(float(x["update_put_bytes"]) > 0 for x in rows), "real locality put traffic")
traffic = os.path.join(build, "bench_native_traffic")
for bad in ([], ["nonsense"], ["single_64k", "x"], ["SINGLE_64K"], [""]):
    p = subprocess.run([traffic, "locality", *bad], capture_output=True, text=True, timeout=60, cwd=scratch)
    check(p.returncode == 2 and p.stdout == "", "native locality refuses " + repr(bad))
p = subprocess.run([traffic, "locality", "single_64k"], capture_output=True, text=True, timeout=60, cwd=scratch,
                   env=dict(os.environ, OBJSTORE_TEST_MAP="other"))
check(p.returncode == 2, "native locality refuses an unknown map policy")

# 9. M7.9b.3 scaling: synthetic rows from a small model of the tree, then corruption and CLI refusals.
SIZES = (262144, 524288, 1048576, 4194304, 16777216, 33554432)
WORKLOADS = ("tail_4k", "full_rewrite", "demote_4k")
check(tuple(report["SCALING_SIZES"]) == SIZES and tuple(report["SCALING_WORKLOADS"]) == WORKLOADS
      and report["NODE_BYTES"] == 12320, "scaling constants")
sheader = report["SCALING_HEADER"]
check(len(sheader) == 39 and sheader[0] == "policy" and sheader[-1] == "transaction_ns", "scaling header width")
MIB = 1 << 20


def scaling_model(policy, size, workload, offset):
    """Independent of the runner: geometry and a made-up but self-consistent tree."""
    if workload == "tail_4k":
        nbytes, address = 4096, offset + size - 4096
    elif workload == "full_rewrite":
        nbytes, address = size, offset
    else:
        unit = MIB if size >= 4 * MIB else 4096
        nbytes, address = 4096, -(-offset // unit) * unit
    last = (address + nbytes - 1) // 4096
    big = policy == "hybrid" and size >= 4 * MIB
    if workload != "demote_4k":
        height = 1 if last < 256 else 2
        leaf = 1 if height == 1 or workload == "tail_4k" or big else 1 + size // MIB
        whole = max(0, (offset + size) // MIB - -(-offset // MIB))
        native = whole if big and workload == "full_rewrite" else 0
        nodes = 1 if height == 1 else 1 + leaf
    else:
        parent = scaling_model(policy, size, "full_rewrite", offset)["child"]
        height = parent[0]
        leaf = parent[2] + (1 if big else 0)
        native = parent[3] - 1 if big else 0
        nodes = 1 if height == 1 else 1 + leaf
    return {"nbytes": nbytes, "address": address, "child": (height, nodes, leaf, native)}


def scaling_row(policy_, size_, workload_, elapsed=5, offset=2048, **override):
    policy, size, workload = policy_, size_, workload_
    m = scaling_model(policy, size, workload, offset)
    nbytes, address = m["nbytes"], m["address"]
    height, nodes, leaf, native = m["child"]
    if workload == "demote_4k":
        full = scaling_model(policy, size, "full_rewrite", offset)["child"]
        parent = (full[0], full[1], full[3])
    else:
        parent = (0, 0, 0)
    first, last = address // 4096, (address + nbytes - 1) // 4096
    pack, commit, ref = nbytes + 100, 64, 80
    node = nodes * 12320
    put = pack + node + commit + ref
    v = dict(policy=policy, dataset_bytes=size, workload=workload, dataset_offset=offset,
             start_element=(address - offset) // 4, file_address=address, logical_calls=1, logical_bytes=nbytes,
             first_page=first, last_page=last, pages=last - first + 1, parent_height=parent[0],
             parent_tree_nodes=parent[1], parent_native_extents=parent[2], commit_height=height,
             tree_nodes=nodes, leaf_nodes=leaf, native_extents=native, update_get_calls=2, update_get_bytes=32,
             update_put_calls=3 + nodes, update_put_bytes=put, update_stat_calls=1, update_stat_bytes=0,
             created_immutable_bytes=put - ref, pack_calls=1, pack_bytes=pack, node_calls=nodes, node_bytes=node,
             commit_calls=1, commit_bytes=commit, ref_calls=1, ref_bytes=ref, post_logical_bytes=size,
             post_get_calls=2, post_get_bytes=size * 3 // 2, post_stat_calls=1, post_stat_bytes=0,
             transaction_ns=elapsed)
    v.update(override)
    return ",".join(sheader) + "\n" + ",".join(str(v[k]) for k in sheader) + "\n"


def synthetic_scaling(name, policy, argv, stage, trial):
    check(argv[1] == "scaling" and len(argv) == 4, "scaling argv")
    return scaling_row(policy, int(argv[2]), argv[3], 999 if stage == "warmup" else 21 - trial)


sfiles = report["run_scaling"]("bench_native_traffic", 20, 1, synthetic_scaling)
ssum = list(csv.DictReader(io.StringIO(sfiles["native_scaling.csv"])))
sraw = list(csv.DictReader(io.StringIO(sfiles["native_scaling_samples.csv"])))
check(len(ssum) == 36 and len(sraw) == 36 * 21 and sum(r["stage"] == "warmup" for r in sraw) == 36,
      "scaling matrix and raw samples")
check(list(sraw[0])[:2] == ["stage", "trial"] and list(sraw[0])[2:] == sheader, "scaling samples header")
check(list(ssum[0])[:38] == sheader[:-1] and list(ssum[0])[38:] == [
    "write_fraction", "transfer_amplification", "immutable_storage_amplification", "update_get_amplification",
    "total_amplification", "node_put_share", "post_read_amplification", "put_bytes_vs_fixed",
    "node_bytes_vs_fixed", "post_get_bytes_vs_fixed", "samples", "median_transaction_ns",
    "p95_transaction_ns"], "scaling summary header")
check([(r["policy"], int(r["dataset_bytes"]), r["workload"]) for r in ssum]
      == [(p, n, w) for p in ("fixed", "hybrid") for n in SIZES for w in WORKLOADS], "scaling row order")
check(all((r["samples"], r["median_transaction_ns"], r["p95_transaction_ns"]) == ("20", "10", "19")
          for r in ssum), "scaling warmup exclusion, floor median and nearest rank")
by = {(r["policy"], int(r["dataset_bytes"]), r["workload"]): r for r in ssum}
for (pol, n, w), r in by.items():
    put, node = int(r["update_put_bytes"]), int(r["node_bytes"])
    fx = by[("fixed", n, w)]
    nb = int(r["logical_bytes"])
    check(float(r["write_fraction"]) == nb / n and float(r["node_put_share"]) == node / put
          and float(r["transfer_amplification"]) == put / nb
          and float(r["total_amplification"]) == (put + 32) / nb
          and float(r["put_bytes_vs_fixed"]) == put / int(fx["update_put_bytes"])
          and float(r["node_bytes_vs_fixed"]) == node / int(fx["node_bytes"])
          and float(r["post_get_bytes_vs_fixed"]) == 1.0 and float(r["post_read_amplification"]) == 1.5
          and int(r["node_bytes"]) == int(r["node_calls"]) * 12320, f"scaling ratios {pol} {n} {w}")
    if w == "demote_4k":
        full = by[(pol, n, "full_rewrite")]
        check((r["parent_height"], r["parent_tree_nodes"], r["parent_native_extents"])
              == (full["commit_height"], full["tree_nodes"], full["native_extents"]), f"lineage {pol} {n}")
        if pol == "hybrid" and n >= 4 * MIB:
            check(int(full["native_extents"]) > 0 and int(r["native_extents"]) == int(r["parent_native_extents"]) - 1
                  and int(r["leaf_nodes"]) == int(full["leaf_nodes"]) + 1, f"demotion {pol} {n}")
check(float(by[("hybrid", 33554432, "full_rewrite")]["put_bytes_vs_fixed"]) != 1.0
      and by[("fixed", 33554432, "tail_4k")]["put_bytes_vs_fixed"] == "1.0", "hybrid differs from fixed in put bytes")


def scaling_fails(field=None, value=None, case=("hybrid", 16777216, "demote_4k"), mode="always", **ovs):
    ov = dict(ovs)
    if field:
        ov[field] = value

    def corrupt(name, pol, argv, stage, trial):
        key = (pol, int(argv[2]), argv[3])
        if mode == "later" and stage == "warmup":
            return scaling_row(*key)
        return scaling_row(*key, **(ov if key == case else {}))
    try:
        report["run_scaling"]("bench_native_traffic", 1, 1 if mode == "later" else 0, corrupt)
    except report["ReportError"]:
        return True
    return False


check(not scaling_fails("transaction_ns", 7), "a valid override is accepted")
for field, value in (("policy", "fixed"), ("dataset_bytes", 524288), ("workload", "tail_4k"),
                     ("dataset_offset", 0), ("dataset_offset", 2050), ("logical_calls", 2),
                     ("logical_bytes", 8192), ("file_address", 16777216), ("start_element", 1),
                     ("first_page", 1), ("last_page", 1), ("pages", 2), ("post_logical_bytes", 1),
                     ("parent_height", 0), ("parent_tree_nodes", 0), ("parent_tree_nodes", 1),
                     ("parent_native_extents", 0), ("commit_height", 0), ("leaf_nodes", 0),
                     ("native_extents", 3), ("commit_height", 9), ("parent_height", 9), ("ref_bytes", 81),
                     ("update_get_calls", 0), ("update_get_bytes", 0), ("update_stat_bytes", 1),
                     ("post_stat_bytes", 1), ("update_put_calls", 99), ("update_put_bytes", 1),
                     ("pack_calls", 0), ("pack_bytes", 0), ("node_calls", 0), ("node_bytes", 1),
                     ("commit_calls", 2), ("commit_bytes", 0), ("ref_calls", 0), ("ref_bytes", 0),
                     ("created_immutable_bytes", 0), ("post_get_calls", 0), ("post_get_bytes", 1),
                     ("transaction_ns", 0), ("dataset_bytes", "x"), ("update_get_bytes", "-1")):
    check(scaling_fails(field, value), "accepted invalid scaling " + field + "=" + str(value))
check(scaling_fails("native_extents", 1, case=("fixed", 4194304, "full_rewrite")), "fixed map with native extents")
check(scaling_fails("parent_native_extents", 1, case=("fixed", 4194304, "demote_4k")), "fixed parent with native extents")
check(scaling_fails("parent_height", 1, case=("hybrid", 4194304, "tail_4k")), "parent tree on tail_4k")
check(scaling_fails("parent_tree_nodes", 1, case=("hybrid", 4194304, "full_rewrite")), "parent tree on full_rewrite")
check(scaling_fails("commit_height", 1, case=("hybrid", 1048576, "full_rewrite")), "height 1 beyond page 255")
check(scaling_fails("parent_tree_nodes", 3), "demote_4k parent differs from full_rewrite result")
check(scaling_fails("parent_height", 3), "demote_4k parent height differs from full_rewrite")
check(scaling_fails("native_extents", 5), "demotion must remove exactly one native extent")
check(scaling_fails("leaf_nodes", 5), "demotion must add exactly one leaf")
check(scaling_fails("node_bytes", 12320 * 3 + 1, case=("fixed", 262144, "tail_4k")), "node bytes not a multiple of node size")
check(scaling_fails("native_extents", 0, case=("hybrid", 16777216, "full_rewrite")), "hybrid full_rewrite without native extents")
check(scaling_fails("native_extents", 16, case=("hybrid", 16777216, "full_rewrite")), "native_extents above whole_extents")
check(not scaling_fails("native_extents", 15, case=("hybrid", 16777216, "full_rewrite")), "native_extents equal to whole_extents")
check(scaling_fails("update_get_bytes", 33, mode="later"), "accepted a scaling repeat with changed non-timing fields")
check(scaling_fails("update_get_bytes", 33, mode="later", case=("fixed", 262144, "tail_4k")), "repeat instability in the first case")
def disagree(name, pol, argv, stage, trial):
    return scaling_row(pol, int(argv[2]), argv[3], offset=4096 if pol == "hybrid" else 2048)


try:
    report["run_scaling"]("bench_native_traffic", 1, 0, disagree)
    check(False, "accepted policies placing the dataset differently")
except report["ReportError"]:
    pass
for bad_text in ("", "nonsense\n", scaling_row("fixed", 262144, "tail_4k").rstrip("\n"),
                 scaling_row("fixed", 262144, "tail_4k") * 2,
                 scaling_row("fixed", 262144, "tail_4k").replace("policy", "Policy", 1)):
    try:
        report["validate_scaling"](bad_text, "fixed", 262144, "tail_4k")
        check(False, "validate_scaling accepted malformed text")
    except report["ReportError"]:
        pass
check(report["validate_scaling"](scaling_row("fixed", 262144, "tail_4k"), "fixed", 262144, "tail_4k")["pages"] == 2,
      "validate_scaling accepts a valid row")

# 10. Real scaling run (smallest trial counts), then the native CLI refusals.
t0 = time.monotonic()
out = os.path.join(scratch, "scaling")
r = run(build, out, "--scaling", "--measured", "1", "--warmup", "0", env=env)
print("real scaling run: %.1f s" % (time.monotonic() - t0))
check(r.returncode == 0, "real scaling run exits 0: " + r.stderr)
if r.returncode == 0:
    m = json.load(open(os.path.join(out, "manifest.json")))
    check(m["milestone"] == "M7.9b.3" and m["parameters"]["scaling"] is True
          and m["parameters"]["scaling_sizes"] == list(SIZES)
          and m["parameters"]["scaling_workloads"] == list(WORKLOADS), "scaling manifest")
    check("native_scaling.csv" in m["files"] and "native_scaling_samples.csv" in m["files"]
          and "native_sweep.csv" not in m["files"] and "native_locality.csv" not in m["files"],
          "scaling files digested, others absent")
    check(sum(c["output"] == "native_scaling_samples.csv" for c in m["commands"]) == 36, "36 scaling commands")
    rows = list(csv.DictReader(open(os.path.join(out, "native_scaling.csv"))))
    check(len(rows) == 36 and all(int(x["update_put_bytes"]) > 0 for x in rows), "real scaling rows")
    check("AWS_" not in json.dumps(m) and secret not in json.dumps(m), "no credentials in the scaling manifest")
for bad in ([], ["262144"], ["262144", "nonsense"], ["262144", "TAIL_4K"], ["262143", "tail_4k"],
            ["0", "tail_4k"], ["x", "tail_4k"], ["65536", "full_rewrite"], ["262144", "tail_4k", "x"],
            ["", ""]):
    p = subprocess.run([traffic, "scaling", *bad], capture_output=True, text=True, timeout=60, cwd=scratch)
    check(p.returncode == 2 and p.stdout == "", "native scaling refuses " + repr(bad))
for policy_value in ("other", ""):
    p = subprocess.run([traffic, "scaling", "262144", "tail_4k"], capture_output=True, text=True, timeout=60,
                       cwd=scratch, env=dict(os.environ, OBJSTORE_TEST_MAP=policy_value))
    check(p.returncode == 2, "native scaling refuses map policy " + repr(policy_value))

# 11. M7.9b.4 layouts: synthetic rows from a small model, then corruption and policy agreement.
LAYOUTS = {
    "contiguous": ("none", 0, 0, 0), "chunk_1k": ("none", 16, 16, 1024), "chunk_4k": ("none", 32, 32, 4096),
    "chunk_64k": ("none", 128, 128, 65536), "chunk_1m": ("none", 512, 512, 1048576),
    "scaleoffset_64k": ("scaleoffset", 128, 128, 65536),
}
LWORK = {"tile_64k": 65536, "band_64k": 65536, "full_expand": 4194304, "full_compact": 4194304}
check(report["LAYOUTS"] == LAYOUTS and report["LAYOUT_WORKLOADS"] == LWORK
      and list(report["LAYOUTS"]) == list(LAYOUTS) and list(report["LAYOUT_WORKLOADS"]) == list(LWORK),
      "layout tables and order")
check(report["LAYOUT_DATASET_BYTES"] == 4194304 and report["LAYOUT_TILE_BYTES"] == 65536, "layout constants")
lheader = report["LAYOUT_HEADER"]
check(len(lheader) == 48 and lheader[:4] == ["policy", "layout", "workload", "filter"]
      and lheader[-1] == "transaction_ns", "layout header width")
LNAMES = list(LAYOUTS)


def layout_row(policy_, layout_, workload_, elapsed=5, **override):
    policy, layout, workload = policy_, layout_, workload_
    filt, crows, ccols, cbytes = LAYOUTS[layout]
    logical, hy, li = LWORK[workload], policy == "hybrid", LNAMES.index(layout)
    if filt == "none":
        base = child = 4194304
        parent_eof = base + 8192
        commit_eof = parent_eof + 4096
    else:
        base, parent_eof = 1000000, 1100000
        child, commit_eof = (600000, 1099000) if workload == "full_compact" else (1050000, 1200000)
    pack = logical + 100 + 1000 * li + (50 if hy else 0)
    node, commit, ref = 3 * 12320, 64, 80
    put = pack + node + commit + ref
    v = dict(policy=policy, layout=layout, workload=workload, filter=filt, dataset_bytes=4194304,
             chunk_rows=crows, chunk_cols=ccols, chunk_bytes=cbytes, logical_calls=1, logical_bytes=logical,
             base_storage_bytes=base, child_storage_bytes=child, parent_eof=parent_eof, commit_eof=commit_eof,
             commit_height=2, tree_nodes=2, leaf_nodes=1, native_extents=int(hy),
             update_vfd_draw_read_bytes=logical, update_vfd_meta_read_bytes=4096,
             update_vfd_draw_write_bytes=logical + 512, update_vfd_meta_write_bytes=1024 + li,
             update_get_calls=2, update_get_bytes=8192 + li, update_put_calls=6, update_put_bytes=put,
             update_stat_calls=1, update_stat_bytes=0, created_immutable_bytes=put - ref - 10,
             pack_calls=1, pack_bytes=pack, node_calls=3, node_bytes=node, commit_calls=1, commit_bytes=commit,
             ref_calls=1, ref_bytes=ref, tile_logical_bytes=65536, tile_get_calls=2,
             tile_get_bytes=131072 + 1000 * li, tile_stat_calls=1, tile_stat_bytes=0,
             post_logical_bytes=4194304, post_get_calls=2, post_get_bytes=child * 3 // 2 + (7 if hy else 0),
             post_stat_calls=1, post_stat_bytes=0, transaction_ns=elapsed)
    v.update(override)
    return ",".join(lheader) + "\n" + ",".join(str(v[k]) for k in lheader) + "\n"


def synthetic_layout(name, policy, argv, stage, trial):
    check(argv[1] == "layout" and len(argv) == 4, "layout argv")
    return layout_row(policy, argv[2], argv[3], 999 if stage == "warmup" else 21 - trial)


yfiles = report["run_layout"]("bench_native_traffic", 20, 1, synthetic_layout)
ysum = list(csv.DictReader(io.StringIO(yfiles["native_layout.csv"])))
yraw = list(csv.DictReader(io.StringIO(yfiles["native_layout_samples.csv"])))
check(len(ysum) == 48 and len(yraw) == 48 * 21 and sum(r["stage"] == "warmup" for r in yraw) == 48,
      "layout matrix and raw samples")
check(len(yraw) == 1008, "1,008 layout sample rows")
check(list(yraw[0])[:2] == ["stage", "trial"] and list(yraw[0])[2:] == lheader, "layout samples header")
check(list(ysum[0])[:47] == lheader[:-1] and list(ysum[0])[47:] == [
    "storage_ratio", "eof_delta_bytes", "non_dataset_eof_bytes", "vfd_meta_write_share",
    "transfer_amplification", "immutable_storage_amplification", "update_get_amplification",
    "total_amplification", "tile_read_amplification", "post_read_amplification",
    "put_bytes_vs_contiguous", "tile_get_bytes_vs_contiguous", "post_get_bytes_vs_contiguous",
    "put_bytes_vs_fixed", "post_get_bytes_vs_fixed", "samples", "median_transaction_ns",
    "p95_transaction_ns"], "layout summary header")
check([(r["policy"], r["layout"], r["workload"]) for r in ysum]
      == [(p, n, w) for p in ("fixed", "hybrid") for n in LAYOUTS for w in LWORK], "layout row order")
check(all((r["samples"], r["median_transaction_ns"], r["p95_transaction_ns"]) == ("20", "10", "19")
          for r in ysum), "layout warmup exclusion, floor median and nearest rank")
yby = {(r["policy"], r["layout"], r["workload"]): r for r in ysum}
for (pol, lay, w), r in yby.items():
    n = lambda k: int(r[k])
    put, get, lb = n("update_put_bytes"), n("update_get_bytes"), n("logical_bytes")
    flat, fx = yby[(pol, "contiguous", w)], yby[("fixed", lay, w)]
    dw, mw = n("update_vfd_draw_write_bytes"), n("update_vfd_meta_write_bytes")
    check(float(r["storage_ratio"]) == n("child_storage_bytes") / 4194304
          and int(r["eof_delta_bytes"]) == n("commit_eof") - n("parent_eof")
          and int(r["non_dataset_eof_bytes"]) == n("commit_eof") - n("child_storage_bytes")
          and float(r["vfd_meta_write_share"]) == mw / (dw + mw)
          and float(r["transfer_amplification"]) == put / lb
          and float(r["immutable_storage_amplification"]) == n("created_immutable_bytes") / lb
          and float(r["update_get_amplification"]) == get / lb
          and float(r["total_amplification"]) == (put + get) / lb
          and float(r["tile_read_amplification"]) == n("tile_get_bytes") / 65536
          and float(r["post_read_amplification"]) == n("post_get_bytes") / 4194304
          and float(r["put_bytes_vs_contiguous"]) == put / int(flat["update_put_bytes"])
          and float(r["tile_get_bytes_vs_contiguous"]) == n("tile_get_bytes") / int(flat["tile_get_bytes"])
          and float(r["post_get_bytes_vs_contiguous"]) == n("post_get_bytes") / int(flat["post_get_bytes"])
          and float(r["put_bytes_vs_fixed"]) == put / int(fx["update_put_bytes"])
          and float(r["post_get_bytes_vs_fixed"]) == n("post_get_bytes") / int(fx["post_get_bytes"]),
          f"layout ratios {pol} {lay} {w}")
first = yby[("fixed", "contiguous", "tile_64k")]
check(int(first["update_put_bytes"]) == 102740 and float(first["transfer_amplification"]) == 102740 / 65536
      and first["put_bytes_vs_contiguous"] == "1.0" and first["put_bytes_vs_fixed"] == "1.0"
      and int(first["eof_delta_bytes"]) == 4096 and float(first["storage_ratio"]) == 1.0, "contiguous tile values")
shrunk = yby[("fixed", "scaleoffset_64k", "full_compact")]
check(int(shrunk["eof_delta_bytes"]) == -1000 and int(shrunk["non_dataset_eof_bytes"]) == 499000
      and float(shrunk["storage_ratio"]) < 1.0 and float(shrunk["post_read_amplification"]) < 1.0,
      "scaleoffset full_compact shrinks")
grown = yby[("fixed", "scaleoffset_64k", "full_expand")]
check(int(grown["eof_delta_bytes"]) == 100000 and float(grown["storage_ratio"]) < 1.0, "scaleoffset full_expand grows")
hyb = yby[("hybrid", "chunk_1k", "tile_64k")]
check(float(hyb["put_bytes_vs_fixed"]) > 1.0 and float(hyb["put_bytes_vs_contiguous"]) > 1.0
      and float(hyb["post_get_bytes_vs_fixed"]) > 1.0, "hybrid and chunked differ from the baselines")


def row_fails(case=("hybrid", "chunk_64k", "band_64k"), **ov):
    """One row through validate_layout alone, so only the single-row checks can refuse it."""
    try:
        report["validate_layout"](layout_row(*case, **ov), *case)
    except report["ReportError"]:
        return True
    return False


def layout_fails(case=("hybrid", "chunk_64k", "band_64k"), mode="always", **ov):
    """The whole matrix through run_layout. mode: always (the one case), later (not in the warmup),
    layout (every workload of the case's policy and layout)."""
    def corrupt(name, pol, argv, stage, trial):
        key = (pol, argv[2], argv[3])
        if mode == "later" and stage == "warmup":
            return layout_row(*key)
        hit = key == case or (mode == "layout" and key[:2] == case[:2])
        return layout_row(*key, **(ov if hit else {}))
    try:
        report["run_layout"]("bench_native_traffic", 1, 1 if mode == "later" else 0, corrupt)
    except report["ReportError"]:
        return True
    return False


SO = "scaleoffset_64k"
check(not layout_fails(transaction_ns=7) and not row_fails(transaction_ns=7), "a valid layout override is accepted")
for field, value in (("policy", "fixed"), ("layout", "chunk_1k"), ("workload", "tile_64k"), ("filter", "scaleoffset"),
                     ("chunk_rows", 64), ("chunk_cols", 64), ("chunk_bytes", 1), ("dataset_bytes", 1),
                     ("logical_calls", 2), ("logical_bytes", 65535), ("tile_logical_bytes", 1),
                     ("post_logical_bytes", 1), ("base_storage_bytes", 4194303), ("child_storage_bytes", 4194303),
                     ("update_vfd_draw_write_bytes", 1), ("update_vfd_draw_write_bytes", 0),
                     ("update_vfd_meta_read_bytes", 0), ("parent_eof", 4194304), ("commit_eof", 4194304),
                     ("commit_height", 0), ("commit_height", 9), ("leaf_nodes", 0), ("leaf_nodes", 4),
                     ("tree_nodes", 3), ("tree_nodes", 1), ("commit_height", 1), ("native_extents", 5),
                     ("update_put_calls", 99), ("update_put_bytes", 1), ("pack_calls", 0), ("pack_bytes", 0),
                     ("node_calls", 0), ("node_bytes", 12320 * 3 + 1), ("commit_calls", 2), ("commit_bytes", 0),
                     ("ref_calls", 0), ("ref_bytes", 0), ("created_immutable_bytes", 0),
                     ("created_immutable_bytes", 10 ** 9), ("update_get_calls", 0), ("update_get_bytes", 0),
                     ("update_stat_calls", 0), ("update_stat_bytes", 1), ("tile_get_calls", 0),
                     ("tile_get_bytes", 0), ("tile_stat_calls", 0), ("tile_stat_bytes", 1),
                     ("post_get_calls", 0), ("post_get_bytes", 0), ("post_get_bytes", 4194303),
                     ("post_stat_calls", 0), ("post_stat_bytes", 1), ("transaction_ns", 0),
                     ("logical_bytes", "x"), ("update_get_bytes", "-1")):
    check(row_fails(**{field: value}), f"accepted invalid layout {field}={value}")
# Consistent PUT breakdowns that are still wrong.
base_put = int(layout_row("hybrid", "chunk_64k", "band_64k").splitlines()[1].split(",")[lheader.index("update_put_bytes")])
check(row_fails(node_bytes=12320 * 3 + 1, update_put_bytes=base_put + 1), "node bytes not a multiple of 12,320")
check(row_fails(ref_bytes=81, update_put_bytes=base_put + 1), "ref bytes other than 80")
check(row_fails(native_extents=1, case=("fixed", "chunk_64k", "band_64k")), "fixed map with native extents")
mapped = (4194304 + 8192 + 4096 + 4095) // 4096
limit, regions = mapped // 256, (mapped + 255) // 256
check(row_fails(native_extents=limit + 1), "hybrid native_extents above the EOF bound")
check(not row_fails(native_extents=limit), "hybrid native_extents at the EOF bound")
# Radix tree shape against the EOF.
check(row_fails(commit_height=1, tree_nodes=1, leaf_nodes=1), "height-1 tree with native extents")
check(row_fails(commit_height=1, tree_nodes=1, leaf_nodes=1, native_extents=0), "height-1 tree over 1 MiB of pages")
check(not row_fails(case=("fixed", SO, "full_compact"), commit_height=1, tree_nodes=1, leaf_nodes=1,
                    native_extents=0, commit_eof=1048576), "valid height-1 tree")
check(row_fails(case=("fixed", SO, "full_compact"), commit_height=1, tree_nodes=2, leaf_nodes=1, native_extents=0,
                commit_eof=1048576), "height-1 tree with two nodes")
check(row_fails(commit_height=8), "height 8 on a 4 MiB EOF")
check(row_fails(commit_height=3, tree_nodes=3, leaf_nodes=1), "height 3 on a 4 MiB EOF")
check(row_fails(tree_nodes=3, leaf_nodes=1), "height-2 tree_nodes other than 1 + leaf_nodes")
check(row_fails(tree_nodes=1 + regions + 1, leaf_nodes=regions + 1, native_extents=0),
      "height-2 leaves above the region count")
check(row_fails(tree_nodes=1 + regions, leaf_nodes=regions, native_extents=1), "height-2 leaves and extents above regions")
check(not row_fails(tree_nodes=1 + regions - 1, leaf_nodes=regions - 1, native_extents=1), "height-2 leaves and extents at regions")
check(row_fails(case=("fixed", SO, "full_compact"), child_storage_bytes=0, commit_eof=1099000), "scaleoffset full_compact zero child")
# scaleoffset: filtered storage must shrink for full_compact and grow otherwise.
check(row_fails(case=("fixed", SO, "full_compact"), child_storage_bytes=1000000),
      "scaleoffset full_compact child equal to base")
check(row_fails(case=("fixed", SO, "full_compact"), child_storage_bytes=1000001, commit_eof=1099999),
      "scaleoffset full_compact child above base")
for w in ("full_expand", "tile_64k", "band_64k"):
    check(row_fails(case=("fixed", SO, w), child_storage_bytes=1000000), f"scaleoffset {w} child equal to base")
    check(row_fails(case=("fixed", SO, w), child_storage_bytes=999999), f"scaleoffset {w} child below base")
    check(row_fails(case=("fixed", SO, w), commit_eof=1100000), f"scaleoffset {w} commit_eof equal to parent_eof")
    check(row_fails(case=("fixed", SO, w), commit_eof=1099999), f"scaleoffset {w} commit_eof below parent_eof")
check(row_fails(case=("fixed", SO, "full_expand"), base_storage_bytes=0), "scaleoffset with empty base storage")
check(row_fails(case=("fixed", SO, "full_expand"), base_storage_bytes=4194304, child_storage_bytes=4194305,
                   parent_eof=4300000, commit_eof=4400000), "scaleoffset without compression")
check(row_fails(case=("fixed", SO, "full_expand"), parent_eof=1000000), "scaleoffset parent_eof at base storage")
check(row_fails(case=("fixed", SO, "full_expand"), commit_eof=1050000), "scaleoffset commit_eof at child storage")
check(layout_fails(case=("fixed", "chunk_1k", "tile_64k"), mode="later", update_get_bytes=33),
      "accepted a layout repeat with changed non-timing fields")
# Base storage and parent EOF must not move between the workloads of one layout.
check(layout_fails(case=("fixed", SO, "band_64k"), base_storage_bytes=999000), "base storage drift across workloads")
check(layout_fails(case=("fixed", "chunk_64k", "band_64k"), parent_eof=4202497), "parent_eof drift across workloads")
check(layout_fails(case=("fixed", SO, "tile_64k"), parent_eof=1100001), "parent_eof drift from the first workload")
# Logical fields must agree between policies.
for field, value in (("update_vfd_draw_write_bytes", 99999999), ("update_vfd_meta_write_bytes", 1),
                     ("update_vfd_draw_read_bytes", 1), ("update_vfd_meta_read_bytes", 1),
                     ("parent_eof", 4202497), ("commit_eof", 4210000)):
    case = ("hybrid", "chunk_4k", "full_expand")
    check(layout_fails(case=case, **{field: value}), f"policies disagree on {field}")
check(layout_fails(case=("hybrid", SO, "full_compact"), child_storage_bytes=550000, commit_eof=1099000),
      "policies disagree on child storage")
# Consistent across every workload of the hybrid layout, so only the cross-policy agreement can refuse it.
for field, value in (("update_vfd_draw_write_bytes", 99999999), ("update_vfd_meta_read_bytes", 1),
                     ("parent_eof", 4202497), ("commit_eof", 4210000)):
    case = ("hybrid", "chunk_4k", "tile_64k")
    check(not row_fails(case=case, **{field: value}), f"single-policy rows accept {field}={value}")
    check(layout_fails(case=case, mode="layout", **{field: value}), f"policies disagree on {field} in every workload")
for bad_text in ("", "nonsense\n", layout_row("fixed", "contiguous", "tile_64k").rstrip("\n"),
                 layout_row("fixed", "contiguous", "tile_64k") * 2,
                 layout_row("fixed", "contiguous", "tile_64k").replace("policy", "Policy", 1)):
    try:
        report["validate_layout"](bad_text, "fixed", "contiguous", "tile_64k")
        check(False, "validate_layout accepted malformed text")
    except report["ReportError"]:
        pass
check(report["validate_layout"](layout_row("fixed", "contiguous", "tile_64k"), "fixed", "contiguous",
                                "tile_64k")["logical_bytes"] == 65536, "validate_layout accepts a valid row")

# 12. Real layout run (smallest trial counts), then the native CLI refusals.
t0 = time.monotonic()
out = os.path.join(scratch, "layout")
r = run(build, out, "--layout", "--measured", "1", "--warmup", "0", env=env)
print("real layout run: %.1f s" % (time.monotonic() - t0))
check(r.returncode == 0, "real layout run exits 0: " + r.stderr)
if r.returncode == 0:
    m = json.load(open(os.path.join(out, "manifest.json")))
    check(m["milestone"] == "M7.9b.4" and m["parameters"]["layout"] is True
          and set(m["parameters"]["layouts"]) == set(LAYOUTS)
          and m["parameters"]["layout_workloads"] == LWORK, "layout manifest")
    check("native_layout.csv" in m["files"] and "native_layout_samples.csv" in m["files"]
          and not any(k in m["files"] for k in ("native_sweep.csv", "native_locality.csv", "native_scaling.csv")),
          "layout files digested, others absent")
    check(sum(c["output"] == "native_layout_samples.csv" for c in m["commands"]) == 48, "48 layout commands")
    rows = list(csv.DictReader(open(os.path.join(out, "native_layout.csv"))))
    check(len(rows) == 48 and all(int(x["update_put_bytes"]) > 0 for x in rows), "real layout rows")
    check("AWS_" not in json.dumps(m) and secret not in json.dumps(m), "no credentials in the layout manifest")
for bad in ([], ["contiguous"], ["contiguous", "nonsense"], ["nonsense", "tile_64k"], ["deflate_64k", "tile_64k"],
            ["CONTIGUOUS", "tile_64k"], ["contiguous", "TILE_64K"], ["contiguous", "tile_64k", "extra"], ["", ""]):
    p = subprocess.run([traffic, "layout", *bad], capture_output=True, text=True, timeout=60, cwd=scratch)
    check(p.returncode == 2 and p.stdout == "", "native layout refuses " + repr(bad))
for policy_value in ("other", ""):
    p = subprocess.run([traffic, "layout", "contiguous", "tile_64k"], capture_output=True, text=True, timeout=60,
                       cwd=scratch, env=dict(os.environ, OBJSTORE_TEST_MAP=policy_value))
    check(p.returncode == 2 and p.stdout == "", "native layout refuses map policy " + repr(policy_value))

if failures:
    sys.exit(1)
print("offline_report: all checks passed")
