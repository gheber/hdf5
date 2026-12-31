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
    check(m["build"]["live_switches"] == {"OBJSTORE_LIVE_S3_READ": "OFF", "OBJSTORE_LIVE_S3_SMOKE": "OFF",
                                           "OBJSTORE_LIVE_S3_BENCH": "OFF"}, "live switches recorded OFF")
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

d = fake_build("bench_on", "OBJSTORE_LIVE_S3_BENCH:BOOL=ON\n")
o = os.path.join(scratch, "bench_switch")
r = run(d, o)
check(r.returncode != 0 and "OBJSTORE_LIVE_S3_BENCH" in r.stderr and not os.path.exists(o),
      "live benchmark switch refused before any output")
d = fake_build("bench_bin")
open(os.path.join(d, "bench_s3_live"), "w").close()
o = os.path.join(scratch, "bench_binary")
r = run(d, o)
check(r.returncode != 0 and "bench_s3_live" in r.stderr and not os.path.exists(o),
      "stale live benchmark refused even in an older build")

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

# 6b. node_total, from valid_node_size: a node is 64 or a multiple of four in [88, 12320].
node_total = report["node_total"]
for count, size in ((1, 64), (1, 88), (1, 112), (1, 152), (1, 12304), (1, 12320), (2, 128), (2, 152),
                    (2, 176), (2, 12384), (3, 112 + 152 + 12320), (3, 3 * 12320), (10 ** 18, 64 * 10 ** 18)):
    check(node_total(count, size), f"node_total accepts ({count}, {size})")
for count, size in ((1, 0), (1, 60), (1, 68), (1, 84), (1, 153), (1, 12324), (2, 132), (2, 136), (2, 24644),
                    (0, 0), (0, 88), (-1, 88), (1, -88), (10 ** 18, 64 * 10 ** 18 + 4)):
    check(not node_total(count, size), f"node_total refuses ({count}, {size})")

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
        # The superblock fills the prefix when the dataset starts in page zero.
        whole = size // MIB - int(offset >= 4096 and offset % MIB != 0)
        native = whole if big and workload == "full_rewrite" else 0
        nodes = 1 if height == 1 else 1 + leaf
    else:
        parent = scaling_model(policy, size, "full_rewrite", offset)["child"]
        height = parent[0]
        leaf = parent[2] + (2 if big else 0)
        native = parent[3] - 2 if big else 0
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
            check(int(full["native_extents"]) == n // MIB
                  and int(r["native_extents"]) == int(r["parent_native_extents"]) - 2
                  and int(r["leaf_nodes"]) == int(full["leaf_nodes"]) + 2, f"demotion {pol} {n}")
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
check(scaling_fails("native_extents", 15), "demotion must remove exactly two native extents")
check(scaling_fails("leaf_nodes", 2), "demotion must add exactly two leaves")
check(scaling_fails("node_bytes", 12320 * 3 + 1, case=("fixed", 262144, "tail_4k")), "node bytes not a multiple of node size")
check(scaling_fails("native_extents", 0, case=("hybrid", 16777216, "full_rewrite")), "hybrid full_rewrite without native extents")
check(scaling_fails("native_extents", 17, case=("hybrid", 16777216, "full_rewrite")), "native_extents above whole_extents")
check(not scaling_fails("native_extents", 16, case=("hybrid", 16777216, "full_rewrite")), "native_extents equal to whole_extents")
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

# 13. M7.9b.5 reads: synthetic rows from a small model, then single-row, matrix and manifest checks.
RLAYOUTS = ("contiguous", "chunk_64k", "scaleoffset_64k")
RCACHES = ("default", "raw_off")
RPATTERNS = {"seq_full": (16, 4194304), "hot_tile": (16, 262144), "strided_col": (16, 65536),
             "random_4k": (32, 131072)}
check(tuple(report["READ_LAYOUTS"]) == RLAYOUTS and tuple(report["READ_CACHES"]) == RCACHES
      and report["READ_PATTERNS"] == RPATTERNS and list(report["READ_PATTERNS"]) == list(RPATTERNS),
      "reads constants and order")
# Written out column by column, independently of the runner's generated header.
rheader = ("policy layout cache pattern filter dataset_bytes chunk_rows chunk_cols chunk_bytes storage_bytes "
           "commit_eof commit_height tree_nodes leaf_nodes native_extents logical_calls logical_bytes "
           "cold_open_get_calls cold_open_get_bytes "
           "cold_vfd_draw_read_bytes cold_vfd_meta_read_bytes cold_get_calls cold_get_bytes cold_node_get_calls "
           "cold_node_get_bytes cold_stat_calls cold_stat_bytes "
           "warm_vfd_draw_read_bytes warm_vfd_meta_read_bytes warm_get_calls warm_get_bytes warm_node_get_calls "
           "warm_node_get_bytes warm_stat_calls warm_stat_bytes "
           "reopen_vfd_draw_read_bytes reopen_vfd_meta_read_bytes reopen_get_calls reopen_get_bytes "
           "reopen_node_get_calls reopen_node_get_bytes reopen_stat_calls reopen_stat_bytes "
           "cold_ns warm_ns reopen_ns").split()
check(len(rheader) == 46 and report["READS_HEADER"] == rheader, "reads header is the 46 columns of the native mode")
check(tuple(report["READS_COMMIT"]) == ("storage_bytes", "commit_eof", "commit_height", "tree_nodes", "leaf_nodes",
                                          "native_extents"), "reads commit fields")
check(tuple(report["READS_LOGICAL"]) == (
    "filter", "dataset_bytes", "chunk_rows", "chunk_cols", "chunk_bytes", "storage_bytes", "commit_eof",
    "logical_calls", "logical_bytes", "cold_vfd_draw_read_bytes", "cold_vfd_meta_read_bytes",
    "warm_vfd_draw_read_bytes", "warm_vfd_meta_read_bytes", "reopen_vfd_draw_read_bytes",
    "reopen_vfd_meta_read_bytes"), "reads logical fields")
RSCOPE = ("vfd_draw_read_bytes", "vfd_meta_read_bytes", "get_calls", "get_bytes", "node_get_calls",
          "node_get_bytes", "stat_calls", "stat_bytes")
RDATA = 4194304


def reads_values(policy, layout, cache, pattern):
    """One self-consistent row. Independent of the runner. Commit fields depend on policy and layout only."""
    filt, crows, ccols, cbytes = LAYOUTS[layout]
    li, hy = RLAYOUTS.index(layout), policy == "hybrid"
    calls, logical = RPATTERNS[pattern]
    if filt == "none":
        storage, eof, height, nodes, leaf, native = RDATA, RDATA + 8192, 2, 2, 1, int(hy)
    else:
        storage, eof, height, nodes, leaf, native = 1000000, 1040000, 1, 1, 1, 0
    read = {"seq_full": storage, "hot_tile": 262144, "strided_col": 131072, "random_4k": 196608}[pattern]
    read += 4096 * li + (8192 if cache == "raw_off" else 0) + (512 if hy else 0)
    cold = dict(vfd_draw_read_bytes=logical, vfd_meta_read_bytes=4096 + li, get_calls=6,
                get_bytes=16320 + read, node_get_calls=1, node_get_bytes=12320, stat_calls=1, stat_bytes=0)
    if layout != "contiguous" and cache == "default" and pattern == "hot_tile":
        warm = dict(vfd_draw_read_bytes=0, vfd_meta_read_bytes=0, get_calls=0, get_bytes=0, node_get_calls=0,
                    node_get_bytes=0, stat_calls=0, stat_bytes=0)
    else:
        warm = dict(vfd_draw_read_bytes=logical // 2, vfd_meta_read_bytes=1024, get_calls=2, get_bytes=read // 2,
                    node_get_calls=0, node_get_bytes=0, stat_calls=1, stat_bytes=0)
    v = dict(policy=policy, layout=layout, cache=cache, pattern=pattern, filter=filt, dataset_bytes=RDATA,
             chunk_rows=crows, chunk_cols=ccols, chunk_bytes=cbytes, storage_bytes=storage, commit_eof=eof,
             commit_height=height, tree_nodes=nodes, leaf_nodes=leaf, native_extents=native, logical_calls=calls,
             logical_bytes=logical, cold_open_get_calls=2, cold_open_get_bytes=16320)
    for scope, d in (("cold", cold), ("warm", warm), ("reopen", cold)):
        v.update({scope + "_" + k: x for k, x in d.items()})
    v.update(cold_ns=5, warm_ns=6, reopen_ns=7)
    return v


def reads_text(policy, layout, cache, pattern, mirror=True, **ov):
    """ov values may be callables of the row. A cold scope field is copied to reopen unless mirror is False."""
    v = reads_values(policy, layout, cache, pattern)
    for k, x in ov.items():
        x = x(v) if callable(x) else x
        v[k] = x
        if mirror and k.startswith("cold_") and k[5:] in RSCOPE:
            v["reopen_" + k[5:]] = x
    return ",".join(rheader) + "\n" + ",".join(str(v[k]) for k in rheader) + "\n"


RCASES = [(p, l, c, n) for p in ("fixed", "hybrid") for l in RLAYOUTS for c in RCACHES for n in RPATTERNS]
check(len(RCASES) == 48, "48 reads cases")
for case in RCASES:
    try:
        report["validate_reads"](reads_text(*case), *case)
    except report["ReportError"] as e:
        check(False, "the model row is valid for " + repr(case) + ": " + str(e))

REAL_ELAPSED = {"cold_ns": lambda v: 999, "warm_ns": lambda v: 999, "reopen_ns": lambda v: 999}


def synthetic_reads(name, policy, argv, stage, trial):
    check(argv[1] == "reads" and len(argv) == 5 and name == "native_reads_samples.csv", "reads argv")
    if stage == "warmup":
        return reads_text(policy, *argv[2:5], **REAL_ELAPSED)
    return reads_text(policy, *argv[2:5], cold_ns=21 - trial, warm_ns=7 * trial,
                      reopen_ns=1000 * ((13 * trial) % 20 + 1) + 5)


rfiles = report["run_reads"]("bench_native_traffic", 20, 1, synthetic_reads)
rsum = list(csv.DictReader(io.StringIO(rfiles["native_reads.csv"])))
rraw = list(csv.DictReader(io.StringIO(rfiles["native_reads_samples.csv"])))
check(set(rfiles) == {"native_reads.csv", "native_reads_samples.csv"}, "reads output files")
check(len(rsum) == 48 and len(rraw) == 48 * 21 == 1008 and sum(r["stage"] == "warmup" for r in rraw) == 48,
      "reads matrix and raw samples")
check(list(rraw[0])[:2] == ["stage", "trial"] and list(rraw[0])[2:] == rheader, "reads samples header")
RSUMMARY = ["storage_ratio", "cold_read_amplification", "cold_data_read_amplification", "warm_read_amplification",
            "reopen_read_amplification", "cold_node_get_share", "warm_vs_cold_get_ratio",
            "warm_vs_cold_data_get_ratio", "reopen_vs_cold_get_ratio", "cold_get_bytes_vs_default",
            "cold_get_bytes_vs_contiguous", "cold_get_bytes_vs_fixed", "samples", "median_cold_ns",
            "p95_cold_ns", "median_warm_ns", "p95_warm_ns", "median_reopen_ns", "p95_reopen_ns"]
check(len(RSUMMARY) == 19 and len(list(rsum[0])) == 62 and list(rsum[0]) == rheader[:43] + RSUMMARY,
      "reads summary header is 43 non-timing columns plus 19 derived columns")
check([(r["policy"], r["layout"], r["cache"], r["pattern"]) for r in rsum] == RCASES, "reads row order")
check([(r["stage"], r["trial"]) for r in rraw[:21]] == [("warmup", "1")] + [("measured", str(i)) for i in range(1, 21)]
      and rraw[0]["cold_ns"] == "999" and rraw[1]["cold_ns"] == "20" and rraw[1]["warm_ns"] == "7"
      and rraw[2]["reopen_ns"] == str(1000 * (26 % 20 + 1) + 5), "reads raw sample order and timing columns")
# Warmups hold 999 in every timer. Distinct sequences: cold 20..1, warm 7..140, reopen a permutation of 1005..20005.
check(all((r["samples"], r["median_cold_ns"], r["p95_cold_ns"], r["median_warm_ns"], r["p95_warm_ns"],
           r["median_reopen_ns"], r["p95_reopen_ns"]) == ("20", "10", "19", "73", "133", "10505", "19005")
          for r in rsum), "reads warmup exclusion, floor median and nearest rank per timer")
rby = {(r["policy"], r["layout"], r["cache"], r["pattern"]): r for r in rsum}
for (pol, lay, cache_, pat), r in rby.items():
    n = lambda k: int(r[k])
    cold, openb, warm, lb = n("cold_get_bytes"), n("cold_open_get_bytes"), n("warm_get_bytes"), n("logical_bytes")
    d = rby[(pol, lay, "default", pat)]
    flat, fx = rby[(pol, "contiguous", cache_, pat)], rby[("fixed", lay, cache_, pat)]
    check(float(r["storage_ratio"]) == n("storage_bytes") / n("dataset_bytes")
          and float(r["cold_read_amplification"]) == cold / lb
          and float(r["cold_data_read_amplification"]) == (cold - openb) / lb
          and float(r["warm_read_amplification"]) == warm / lb
          and float(r["reopen_read_amplification"]) == n("reopen_get_bytes") / lb
          and float(r["cold_node_get_share"]) == n("cold_node_get_bytes") / cold
          and float(r["warm_vs_cold_get_ratio"]) == warm / cold
          and float(r["warm_vs_cold_data_get_ratio"]) == warm / (cold - openb)
          and float(r["reopen_vs_cold_get_ratio"]) == 1.0
          and float(r["cold_get_bytes_vs_default"]) == cold / int(d["cold_get_bytes"])
          and float(r["cold_get_bytes_vs_contiguous"]) == cold / int(flat["cold_get_bytes"])
          and float(r["cold_get_bytes_vs_fixed"]) == cold / int(fx["cold_get_bytes"]), f"reads ratios {pol} {lay} {cache_} {pat}")
first = rby[("fixed", "contiguous", "default", "seq_full")]
check(first["cold_get_bytes"] == "4210624" and float(first["cold_read_amplification"]) == 4210624 / 4194304
      and float(first["cold_data_read_amplification"]) == 1.0 and float(first["warm_read_amplification"]) == 0.5
      and float(first["warm_vs_cold_data_get_ratio"]) == 0.5 and float(first["storage_ratio"]) == 1.0
      and first["cold_get_bytes_vs_default"] == "1.0" and first["cold_get_bytes_vs_contiguous"] == "1.0"
      and first["cold_get_bytes_vs_fixed"] == "1.0", "hand-computed ratios of the first row")
off = rby[("fixed", "contiguous", "raw_off", "seq_full")]
check(float(off["cold_get_bytes_vs_default"]) == 4218816 / 4210624, "raw_off against default ratio")
check(float(rby[("hybrid", "contiguous", "default", "seq_full")]["cold_get_bytes_vs_fixed"]) == 4211136 / 4210624,
      "hybrid against fixed ratio")
so = rby[("fixed", "scaleoffset_64k", "default", "hot_tile")]
check(float(so["storage_ratio"]) == 1000000 / 4194304 and float(so["cold_get_bytes_vs_contiguous"]) == (
    16320 + 262144 + 8192) / (16320 + 262144), "scaleoffset storage ratio and contiguous ratio")
zero = rby[("fixed", "chunk_64k", "default", "hot_tile")]
check(zero["warm_get_bytes"] == "0" and float(zero["warm_read_amplification"]) == 0.0
      and float(zero["warm_vs_cold_get_ratio"]) == 0.0, "chunk cache hot tile has zero warm ratios")

# 13a. Single rows through validate_reads alone, so matrix-level checks cannot mask them.
DEF = ("hybrid", "chunk_64k", "default", "random_4k")


def reads_row_error(case=DEF, **ov):
    """The ReportError message when validate_reads refuses the row, None when it accepts it."""
    # An identity override replaces only that cell of an otherwise valid row of `case`; the validator is
    # still told `case`, so nothing else in the row (geometry, traffic) moves with it.
    cells = {k: ov.pop(k) for k in ("policy", "layout", "cache", "pattern") if k in ov}
    text = reads_text(*case, **ov)
    if cells:
        head, row, _ = text.split("\n")
        row = row.split(",")
        for k, x in cells.items():
            row[rheader.index(k)] = x
        text = head + "\n" + ",".join(row) + "\n"
    try:
        report["validate_reads"](text, *case)
    except report["ReportError"] as e:
        return str(e)
    return None


def reads_row_fails(case=DEF, **ov):
    return reads_row_error(case, **ov) is not None


def bad_row(what, expected, case=DEF, **ov):
    """The row must be refused, and by the rule named in `expected` (a substring of the message)."""
    err = reads_row_error(case, **ov)
    check(err is not None and expected in err, f"invalid reads row refused for the wrong reason: {what}: "
          f"expected {expected!r}, got {err!r}")


def good(what, case=DEF, **ov):
    err = reads_row_error(case, **ov)
    check(err is None, f"rejected valid reads row: {what}: {err!r}")


good("a timing change", cold_ns=7, warm_ns=1, reopen_ns=99)
ID = "wrong policy, layout, cache, pattern or filter"
INT = "not a plain integer"
SHAPE = "dataset or chunk shape"
for what, expected, ov in (
        ("wrong policy", ID, dict(policy="fixed")), ("wrong layout", ID, dict(layout="contiguous")),
        ("wrong cache", ID, dict(cache="raw_off")), ("wrong pattern", ID, dict(pattern="seq_full")),
        ("wrong filter", ID, dict(filter="scaleoffset")), ("empty filter", ID, dict(filter="")),
        ("non-integer", INT, dict(logical_bytes="x")), ("negative", INT, dict(cold_get_bytes="-1")),
        ("empty field", INT, dict(warm_get_bytes="")), ("fraction", INT, dict(cold_get_calls="1.5")),
        ("plus sign", INT, dict(cold_get_calls="+6")), ("padded", INT, dict(cold_get_calls=" 6")),
        ("too long", INT, dict(cold_get_bytes="1" * 20)),
        ("dataset bytes", SHAPE, dict(dataset_bytes=1)), ("chunk rows", SHAPE, dict(chunk_rows=64)),
        ("chunk cols", SHAPE, dict(chunk_cols=64)), ("chunk bytes", SHAPE, dict(chunk_bytes=1)),
        ("logical calls", "logical reads", dict(logical_calls=16)),
        ("logical bytes", "logical reads", dict(logical_bytes=131071))):
    bad_row(what, expected, **ov)
bad_row("seq_full with 32 calls", "logical reads", ("fixed", "contiguous", "default", "seq_full"), logical_calls=32)
bad_row("hot_tile with the random_4k bytes", "logical reads", ("fixed", "contiguous", "default", "hot_tile"), logical_bytes=131072)
bad_row("chunk size on contiguous", "dataset or chunk shape", ("fixed", "contiguous", "default", "seq_full"), chunk_rows=128, chunk_cols=128,
    chunk_bytes=65536)
# Storage and end of file.
bad_row("uncompressed storage below the dataset", "uncompressed storage", storage_bytes=RDATA - 1)
bad_row("uncompressed storage above the dataset", "uncompressed storage", storage_bytes=RDATA + 1, commit_eof=RDATA + 9000)
SOC = ("fixed", "scaleoffset_64k", "default", "random_4k")
good("scaleoffset model row", SOC)
# A valid height-2 tree and an end of file above the storage: only the storage rule can refuse it.
bad_row("scaleoffset storage equal to the dataset", "compressed storage", SOC, storage_bytes=RDATA, commit_eof=RDATA + 8192,
    commit_height=2, tree_nodes=2)
bad_row("scaleoffset storage of zero", "compressed storage", SOC, storage_bytes=0)
good("scaleoffset storage one below the dataset", SOC, storage_bytes=RDATA - 1, commit_eof=RDATA + 8192,
     commit_height=2, tree_nodes=2)
bad_row("commit_eof equal to the storage", "end of file", commit_eof=RDATA)
bad_row("commit_eof below the storage", "end of file", commit_eof=RDATA - 1)
bad_row("scaleoffset commit_eof equal to the storage", "end of file", SOC, commit_eof=1000000)
good("scaleoffset commit_eof one above the storage", SOC, commit_eof=1000001)
# Radix tree against the end of file: mapped pages 1026, regions 5, whole extents 4.
H2 = ("hybrid", "chunk_64k", "default", "random_4k")
bad_row("tree height 0", "tree shape", commit_height=0)
bad_row("tree height 9", "tree shape", commit_height=9)
bad_row("zero leaves", "tree shape", leaf_nodes=0, tree_nodes=1)
bad_row("leaves above nodes", "tree shape", leaf_nodes=3, tree_nodes=2)
bad_row("height-1 tree over 1 MiB of pages", "height-1 tree", commit_height=1, tree_nodes=1, leaf_nodes=1, native_extents=0)
good("height-1 tree within 256 pages", SOC)
bad_row("height-1 tree with two nodes", "height-1 tree", SOC, tree_nodes=2)
bad_row("height-1 tree with two leaves", "height-1 tree", SOC, tree_nodes=2, leaf_nodes=2)
# 1 MiB end of file: 256 pages, one whole extent, so the native extent count itself is in range.
bad_row("height-1 tree with a native extent", "height-1 tree", ("hybrid", "scaleoffset_64k", "default", "random_4k"),
    native_extents=1, commit_eof=1048576)
bad_row("height-2 tree_nodes other than 1 + leaf_nodes (high)", "height-2 tree", tree_nodes=3)
bad_row("height-2 tree_nodes other than 1 + leaf_nodes (low)", "height-2 tree", leaf_nodes=2, tree_nodes=2)
good("height-2 tree with three leaves", leaf_nodes=3, tree_nodes=4, native_extents=1)
bad_row("height-2 leaves above the regions", "height-2 tree", leaf_nodes=6, tree_nodes=7, native_extents=0)
bad_row("height-2 leaves and extents above the regions", "height-2 tree", leaf_nodes=5, tree_nodes=6, native_extents=1)
good("height-2 leaves and extents at the regions", leaf_nodes=1, tree_nodes=2, native_extents=4)
good("height-2 leaves and extents exactly at the regions", leaf_nodes=4, tree_nodes=5, native_extents=1)
bad_row("height-2 leaves and extents one above the regions", "height-2 tree", leaf_nodes=4, tree_nodes=5, native_extents=2)
bad_row("height 3 on a 4 MiB end of file", "height-3 page range", commit_height=3, tree_nodes=3, leaf_nodes=1)
BIG = dict(commit_eof=300000000, commit_height=3, tree_nodes=3, leaf_nodes=1)  # 73,243 pages, 287 regions, 286 whole extents
# Height 2 addresses at most 65,536 pages (256 leaves of 256 pages).
good("height-2 tree at the 65,536 page ceiling", commit_eof=65536 * 4096)
bad_row("height-2 tree above the 65,536 page ceiling", "height-2 page ceiling", commit_eof=65536 * 4096 + 1)
good("height-3 tree above 65,536 pages", **BIG)
bad_row("height-3 tree_nodes below (height - 1) + leaves", "height-3 interior lower bound", **{**BIG, "tree_nodes": 2})
bad_row("height-3 tree_nodes below (height - 1) + leaves for 2 leaves", "height-3 interior lower bound", **{**BIG, "leaf_nodes": 2})
# 73,243 pages need 2 level-one nodes and 1 root above the leaves: at most 3 interior nodes.
good("height-3 tree with four leaves and the maximum of three interior nodes", **{**BIG, "tree_nodes": 7, "leaf_nodes": 4})
bad_row("height-3 tree with four leaves and four interior nodes", "height-3 interior-node upper bound", **{**BIG, "tree_nodes": 8, "leaf_nodes": 4})
good("height-3 tree with one leaf and the maximum of three interior nodes", **{**BIG, "tree_nodes": 4})
bad_row("height-3 tree with one leaf and four interior nodes", "height-3 interior-node upper bound", **{**BIG, "tree_nodes": 5})
good("height-3 tree at the 2^24 page ceiling", commit_eof=(1 << 24) * 4096, commit_height=3, tree_nodes=3)
bad_row("height-3 tree above the 2^24 page ceiling", "height-3 page range", commit_eof=(1 << 24) * 4096 + 1, commit_height=3, tree_nodes=3)
good("hybrid native_extents at whole_extents (height 3)", **{**BIG, "native_extents": 286})
bad_row("hybrid native_extents above whole_extents (height 3)", "height-3 leaf coverage", **{**BIG, "native_extents": 287})
bad_row("fixed map with native extents", "fixed map with native extents", ("fixed", "chunk_64k", "default", "random_4k"), native_extents=1)
bad_row("fixed map with native extents (height 3)", "fixed map with native extents", ("fixed", "chunk_64k", "default", "random_4k"), native_extents=1, **BIG)
bad_row("hybrid native_extents above whole_extents plus regions", "height-2 tree", native_extents=5)
# Cold pass.
bad_row("no cold open GET calls", "cold open traffic", cold_open_get_calls=0)
bad_row("no cold open GET bytes", "cold open traffic", cold_open_get_bytes=0)
# chunk_64k default hot_tile has no warm traffic, so the warm-versus-cold rules cannot fire first.
HOTZ = ("hybrid", "chunk_64k", "default", "hot_tile")
bad_row("cold GET calls equal to the open calls", "cold read traffic", HOTZ, cold_get_calls=2)
bad_row("cold GET bytes equal to the open bytes", "cold read traffic", HOTZ, cold_get_bytes=16320)
bad_row("cold draw read bytes of zero", "cold VFD reads", cold_vfd_draw_read_bytes=0)
bad_row("cold meta read bytes of zero", "cold VFD reads", cold_vfd_meta_read_bytes=0)
bad_row("no cold node GETs", "cold node GETs above tree nodes", cold_node_get_calls=0, cold_node_get_bytes=0)
bad_row("cold node GET calls above tree_nodes", "cold node GETs above tree nodes", cold_node_get_calls=3, cold_node_get_bytes=3 * 12320)
good("cold node GET calls at tree_nodes", cold_node_get_calls=2, cold_node_get_bytes=2 * 12320)
# tree_nodes is large enough (4) that only the comparison with the cold GET calls can refuse this row.
NOWARM = dict(warm_get_calls=0, warm_get_bytes=0, warm_stat_calls=0, warm_vfd_draw_read_bytes=0)
TREE4 = dict(tree_nodes=4, leaf_nodes=3)
bad_row("cold node GET calls above cold GET calls", "cold node GETs above cold GETs", cold_open_get_calls=1, cold_get_calls=2, cold_node_get_calls=3,
    cold_node_get_bytes=3 * 12320, **TREE4, **NOWARM)
good("cold node GET calls at cold GET calls", cold_open_get_calls=1, cold_get_calls=3, cold_node_get_calls=3,
     cold_node_get_bytes=3 * 12320, **TREE4, **NOWARM)
bad_row("cold node GET bytes not a multiple of 12,320 (high)", "cold node GET bytes", cold_node_get_bytes=12321)
bad_row("cold node GET bytes not a multiple of 12,320 (low)", "cold node GET bytes", cold_node_get_bytes=12319)
bad_row("cold node GET bytes of zero with calls", "cold node GET bytes", cold_node_get_bytes=0)
bad_row("cold node GET bytes equal to total GET bytes", "node bytes not below total GET bytes", cold_open_get_bytes=100, cold_get_bytes=12320, warm_get_bytes=1000)
good("cold node GET bytes one below total GET bytes", cold_open_get_bytes=100, cold_get_bytes=12321, warm_get_bytes=1000)
SEQ = ("hybrid", "chunk_64k", "default", "seq_full")
good("seq_full cold GET bytes at the storage", SEQ, cold_get_bytes=RDATA, warm_get_bytes=1000)
bad_row("seq_full cold GET bytes below the storage", "full read smaller than the storage", SEQ, cold_get_bytes=RDATA - 1, warm_get_bytes=1000)
good("other patterns may read less than the storage", cold_get_bytes=RDATA - 1)
bad_row("seq_full below a scaleoffset storage", "full read smaller than the storage", ("fixed", "scaleoffset_64k", "default", "seq_full"),
    cold_get_bytes=999999, warm_get_bytes=1000)
bad_row("no cold STAT calls", "cold STAT", cold_stat_calls=0)
bad_row("cold STAT bytes", "cold STAT", cold_stat_bytes=1)
# Warm pass.
bad_row("warm node GET calls", "warm node GETs", warm_node_get_calls=1)
bad_row("warm node GET bytes", "warm node GETs", warm_node_get_bytes=12320)
bad_row("warm node GET calls and bytes", "warm node GETs", warm_node_get_calls=1, warm_node_get_bytes=12320)
bad_row("warm STAT bytes", "warm STAT bytes", warm_stat_bytes=1)
bad_row("warm GET calls of zero with bytes", "warm GET and STAT agreement", warm_get_calls=0)
bad_row("warm GET bytes of zero with calls", "warm GET and STAT agreement", warm_get_bytes=0)
bad_row("warm STAT calls of zero with GETs", "warm GET and STAT agreement", warm_stat_calls=0)
# Raw data read below the VFD must come from the store on this fixture.
bad_row("warm raw VFD reads without any store traffic", "warm VFD raw read without store GET", warm_vfd_draw_read_bytes=1, warm_get_calls=0, warm_get_bytes=0,
    warm_stat_calls=0)
good("no warm raw VFD reads and no store traffic", warm_vfd_draw_read_bytes=0, warm_get_calls=0, warm_get_bytes=0,
     warm_stat_calls=0)
FLAT_HOT = ("fixed", "contiguous", "default", "hot_tile")
good("contiguous hot_tile with no warm GETs and no STATs", FLAT_HOT, warm_vfd_draw_read_bytes=0, warm_get_calls=0,
     warm_get_bytes=0, warm_stat_calls=0)
bad_row("warm STAT calls without warm GETs", "warm GET and STAT agreement", FLAT_HOT, warm_vfd_draw_read_bytes=0, warm_get_calls=0, warm_get_bytes=0)
bad_row("warm GET calls above the cold read calls", "warm above cold read", warm_get_calls=5)
good("warm GET calls at the cold read calls", warm_get_calls=4)
CB = reads_values(*DEF)
READ = CB["cold_get_bytes"] - CB["cold_open_get_bytes"]
good("warm GET bytes at the cold read bytes", warm_get_bytes=READ)
bad_row("warm GET bytes above the cold read bytes", "warm above cold read", warm_get_bytes=READ + 1)
bad_row("warm GET bytes above total cold bytes", "warm above cold read", warm_get_bytes=CB["cold_get_bytes"] + 1)
bad_row("warm draw bytes above cold", "warm VFD above cold", warm_vfd_draw_read_bytes=CB["cold_vfd_draw_read_bytes"] + 1)
bad_row("warm meta bytes above cold", "warm VFD above cold", warm_vfd_meta_read_bytes=CB["cold_vfd_meta_read_bytes"] + 1)
good("warm VFD bytes equal to cold", warm_vfd_draw_read_bytes=CB["cold_vfd_draw_read_bytes"],
     warm_vfd_meta_read_bytes=CB["cold_vfd_meta_read_bytes"])
for pol in ("fixed", "hybrid"):
    for lay in ("chunk_64k", "scaleoffset_64k"):
        hot = (pol, lay, "default", "hot_tile")
        good(f"{pol} {lay} default hot_tile with every warm counter zero", hot)
        # Every other warm counter is already zero in the base row, so only the hot-tile rule applies.
        bad_row(f"{pol} {lay} default hot_tile with warm draw bytes", "chunk cache did not serve the warm hot tile", hot, warm_vfd_draw_read_bytes=1)
        bad_row(f"{pol} {lay} default hot_tile with warm meta bytes", "chunk cache did not serve the warm hot tile", hot, warm_vfd_meta_read_bytes=1,
            warm_vfd_draw_read_bytes=0, warm_get_calls=0, warm_get_bytes=0, warm_stat_calls=0)
        bad_row(f"{pol} {lay} default hot_tile with warm GETs and STATs", "chunk cache did not serve the warm hot tile", hot, warm_get_calls=1, warm_get_bytes=1,
            warm_stat_calls=1)
        bad_row(f"{pol} {lay} default hot_tile with only warm STAT calls", "warm GET and STAT agreement", hot, warm_stat_calls=1)
        # Only the cache mode differs: raw_off must reach the store, so zero is refused there.
        off = (pol, lay, "raw_off", "hot_tile")
        zero = dict(warm_vfd_draw_read_bytes=0, warm_vfd_meta_read_bytes=0, warm_get_calls=0, warm_get_bytes=0,
                    warm_stat_calls=0)
        bad_row(f"{pol} {lay} raw_off hot_tile with every warm counter zero", "warm read must reach the store", off, **zero)
        bad_row(f"{pol} {lay} raw_off hot_tile with zero warm draw bytes and positive warm GETs", "warm read must reach the store", off,
            warm_vfd_draw_read_bytes=0)
        bad_row(f"{pol} {lay} raw_off hot_tile with zero warm store traffic", "warm read must reach the store", off, warm_vfd_draw_read_bytes=0,
            warm_get_calls=0, warm_get_bytes=0, warm_stat_calls=0)
        bad_row(f"{pol} {lay} raw_off hot_tile with zero warm GET calls", "warm read must reach the store", off, warm_get_calls=0, warm_get_bytes=0,
            warm_stat_calls=0)
        bad_row(f"{pol} {lay} raw_off hot_tile with zero warm STAT calls", "warm read must reach the store", off, warm_stat_calls=0, warm_get_calls=0,
            warm_get_bytes=0)
for lay in RLAYOUTS:
    for pat in RPATTERNS:
        off = ("hybrid", lay, "raw_off", pat)
        bad_row(f"raw_off {lay} {pat} warm draw bytes of zero", "warm read must reach the store", off, warm_vfd_draw_read_bytes=0)
        bad_row(f"raw_off {lay} {pat} warm GET bytes of zero", "warm read must reach the store", off, warm_get_calls=0, warm_get_bytes=0, warm_stat_calls=0)
FLAT_SEQ = ("fixed", "contiguous", "default", "seq_full")
bad_row("contiguous seq_full warm draw bytes of zero", "warm read must reach the store", FLAT_SEQ, warm_vfd_draw_read_bytes=0)
bad_row("contiguous seq_full with no warm GETs", "warm read must reach the store", FLAT_SEQ, warm_get_calls=0, warm_get_bytes=0, warm_stat_calls=0)
bad_row("contiguous seq_full with no warm GET bytes only", "warm GET and STAT agreement", FLAT_SEQ, warm_get_bytes=0)
good("contiguous hot_tile may be served without the store", FLAT_HOT, warm_vfd_draw_read_bytes=0, warm_vfd_meta_read_bytes=0,
     warm_get_calls=0, warm_get_bytes=0, warm_stat_calls=0)
# Reopen pass: each field must equal the cold field exactly, in both directions.
for k in RSCOPE:
    for delta in (1, -1):
        base = reads_values(*DEF)["cold_" + k]
        if base + delta < 0:
            continue
        bad_row(f"reopen_{k} {delta:+d} from cold", "differs from cold", mirror=False, **{"reopen_" + k: base + delta})
good("reopen equal to cold", mirror=False)
bad_row("cold STAT bytes mirrored to reopen", "cold STAT", cold_stat_bytes=1)
bad_row("reopen STAT bytes alone", "differs from cold", mirror=False, reopen_stat_bytes=1)
# Timing.
for t in ("cold_ns", "warm_ns", "reopen_ns"):
    bad_row("zero " + t, "time", **{t: 0})
    bad_row("negative " + t, INT, **{t: "-5"})
# Malformed text.
good_text = reads_text(*DEF)
for bad_text in ("", "nonsense\n", good_text.rstrip("\n"), good_text * 2, good_text.replace("policy", "Policy", 1),
                 good_text.splitlines()[0] + "\n", good_text.splitlines()[1] + "\n",
                 good_text.splitlines()[0] + "\n" + good_text.splitlines()[1].rsplit(",", 1)[0] + "\n",
                 good_text.splitlines()[0] + "\n" + good_text.splitlines()[1] + ",1\n",
                 good_text.splitlines()[0].replace(",reopen_ns", "") + "\n" + good_text.splitlines()[1].rsplit(",", 1)[0] + "\n"):
    try:
        report["validate_reads"](bad_text, *DEF)
        check(False, "validate_reads accepted malformed text " + repr(bad_text[:40]))
    except report["ReportError"]:
        pass
check(report["validate_reads"](good_text, *DEF)["logical_bytes"] == 131072, "validate_reads accepts a valid row")


# 13b. The whole matrix through run_reads. A message is returned so the refusing check can be named.
def reads_matrix_fails(hit=None, mode="always", **ov):
    def execute(name, policy, argv, stage, trial):
        key = (policy, argv[2], argv[3], argv[4])
        if mode == "later" and stage == "warmup":
            return reads_text(*key)
        return reads_text(*key, **(ov if hit is not None and hit(key) else {}))
    try:
        report["run_reads"]("bench_native_traffic", 1, 1 if mode == "later" else 0, execute)
    except report["ReportError"] as e:
        return str(e)
    return None


check(reads_matrix_fails(lambda k: True, cold_ns=9) is None, "a valid matrix is accepted")
# Repeat stability: valid alone, different from the warmup.
LATER = ("fixed", "chunk_64k", "default", "random_4k")
LATER_SO = ("fixed", "scaleoffset_64k", "default", "random_4k")
for key, field, value in ((LATER, "cold_get_bytes", lambda v: v["cold_get_bytes"] + 1),
                          (LATER, "warm_get_bytes", lambda v: v["warm_get_bytes"] - 1),
                          (LATER, "cold_vfd_draw_read_bytes", lambda v: v["cold_vfd_draw_read_bytes"] + 1),
                          (LATER_SO, "storage_bytes", 999999)):
    check(not reads_row_fails(key, **{field: value}), "the repeat change is valid alone: " + field)
    msg = reads_matrix_fails(lambda k: k == key, mode="later", **{field: value})
    check(msg is not None and "non-timing fields changed" in msg, "repeat instability refused: " + field + " " + repr(msg))
check(reads_matrix_fails(lambda k: k == LATER, mode="later", cold_ns=1, warm_ns=2, reopen_ns=3) is None,
      "timing changes between trials are accepted")
# Shared commit fields. Each drifted row is valid alone. tree_nodes and leaf_nodes (and the height) are coupled by the
# height rules, so their drifts change two fields at once.
DRIFT = (("storage_bytes", ("fixed", "scaleoffset_64k", "raw_off", "strided_col"), dict(storage_bytes=999000)),
         ("commit_eof", ("fixed", "contiguous", "raw_off", "strided_col"), dict(commit_eof=RDATA + 8193)),
         ("commit_height", ("fixed", "scaleoffset_64k", "raw_off", "strided_col"), dict(commit_height=2, tree_nodes=2)),
         ("tree_nodes", ("fixed", "contiguous", "raw_off", "strided_col"), dict(tree_nodes=3, leaf_nodes=2)),
         ("leaf_nodes", ("hybrid", "chunk_64k", "raw_off", "strided_col"), dict(tree_nodes=3, leaf_nodes=2)),
         ("native_extents", ("hybrid", "contiguous", "raw_off", "strided_col"), dict(native_extents=2)),
         ("native_extents", ("hybrid", "chunk_64k", "default", "seq_full"), dict(native_extents=0)))
for field, key, ov in DRIFT:
    check(not reads_row_fails(key, **ov), f"the {field} drift row is valid alone")
    msg = reads_matrix_fails(lambda k: k == key, **ov)
    check(msg is not None and "commit fields differ" in msg, f"shared commit drift refused: {field} {key} {msg!r}")
check(all(f in report["READS_COMMIT"] for f, _, _ in DRIFT) and {f for f, _, _ in DRIFT} == set(report["READS_COMMIT"]),
      "every shared commit field has a drift case")
# Cross-policy agreement. The field changes in all eight rows of one hybrid layout, so every row is valid alone and
# the shared commit fields agree. Fields pinned by single-row rules (filter, shape, logical calls and bytes) cannot
# be changed in a valid row; those are covered by the single-row tests above.
bump = lambda name: (lambda v: v[name] + 1)
POLICY_CASES = (("storage_bytes", "scaleoffset_64k", dict(storage_bytes=999000)),
                ("commit_eof", "contiguous", dict(commit_eof=RDATA + 8193)),
                ("commit_eof", "scaleoffset_64k", dict(commit_eof=1040001)),
                ("cold_vfd_draw_read_bytes", "chunk_64k", dict(cold_vfd_draw_read_bytes=bump("cold_vfd_draw_read_bytes"))),
                ("cold_vfd_meta_read_bytes", "scaleoffset_64k", dict(cold_vfd_meta_read_bytes=bump("cold_vfd_meta_read_bytes"))),
                ("warm_vfd_draw_read_bytes", "contiguous", dict(warm_vfd_draw_read_bytes=bump("warm_vfd_draw_read_bytes"))),
                ("warm_vfd_meta_read_bytes", "contiguous", dict(warm_vfd_meta_read_bytes=bump("warm_vfd_meta_read_bytes"))))
for field, layout, ov in POLICY_CASES:
    rows8 = [("hybrid", layout, c, p) for c in RCACHES for p in RPATTERNS]
    check(all(not reads_row_fails(k, **ov) for k in rows8), f"every hybrid {layout} row is valid alone with {field} changed")
    msg = reads_matrix_fails(lambda k: k[:2] == ("hybrid", layout), **ov)
    check(msg is not None and "logical fields differ by policy" in msg, f"policy disagreement refused: {field} {layout} {msg!r}")
    # One row alone would be a shared-commit or single-row failure instead, which proves the eight-row form isolates it.
    one = reads_matrix_fails(lambda k: k == ("hybrid", layout, "default", "seq_full"), **ov)
    check(one is not None and ("commit fields differ" in one or "differ by policy" in one),
          f"one-row form refused by a cross-row rule: {field} {layout} {one!r}")
# The fixed policy as the changed side must be refused the same way.
msg = reads_matrix_fails(lambda k: k[:2] == ("fixed", "contiguous"), warm_vfd_draw_read_bytes=bump("warm_vfd_draw_read_bytes"))
check(msg is not None and "logical fields differ by policy" in msg, "policy disagreement with fixed as the changed side")

# 13c. Manifest text with stubs: the runner has no stable-repeat claim for a single trial.
import types
patched = runpy.run_path(runner)
pg = patched["main"].__globals__


def fake_command(argv, policy, cwd):
    text = reads_text(policy, *argv[2:5]) if len(argv) == 5 and argv[1] == "reads" else "stub\n"
    return types.SimpleNamespace(returncode=0, stdout=text, stderr=""), 0.001


pg["run_command"] = fake_command
for name in ("validate_discovery", "validate_csv", "validate_amplification", "validate_trials"):
    pg[name] = lambda *a, **k: []
for tag, measured_, warmup_, stable in (("one", 1, 0, False), ("two", 2, 0, True), ("warm", 1, 1, True)):
    d = fake_build("reads_stub_" + tag)
    o = os.path.join(scratch, "reads_stub_out_" + tag)
    code = patched["main"](["--build-dir", d, "--output", o, "--reads", "--measured", str(measured_), "--warmup", str(warmup_)])
    check(code == 0, "stub reads run exits 0 for " + tag)
    if code == 0:
        m = json.load(open(os.path.join(o, "manifest.json")))
        claim = "non-timing repeat stability" in m["validation"]
        check(m["milestone"] == "M7.9b.5" and m["parameters"]["reads"] is True, "stub manifest milestone " + tag)
        check(claim == stable, f"repeat stability claim for measured={measured_} warmup={warmup_}: {m['validation']!r}")
        check(("single-trial schema and cross-pass checks" in m["validation"]) == (not stable), "single-trial wording " + tag)
        check(sum(c["output"] == "native_reads_samples.csv" for c in m["commands"]) == 48 * (measured_ + warmup_),
              "stub command count " + tag)
        check(m["parameters"]["read_layouts"] == list(RLAYOUTS) and m["parameters"]["read_caches"] == list(RCACHES)
              and m["parameters"]["read_patterns"] == {k: {"calls": v[0], "logical_bytes": v[1]} for k, v in RPATTERNS.items()},
              "stub manifest reads parameters " + tag)
# A report without --reads keeps its earlier text and files.
d = fake_build("reads_stub_none")
o = os.path.join(scratch, "reads_stub_out_none")
check(patched["main"](["--build-dir", d, "--output", o, "--measured", "1", "--warmup", "0"]) == 0
      and "reads" not in json.load(open(os.path.join(o, "manifest.json")))["parameters"]
      and not any(n.startswith("native_reads") for n in os.listdir(o)), "no reads files or parameters without --reads")

# 14. Real reads run (smallest trial counts), then the native CLI refusals.
t0 = time.monotonic()
out = os.path.join(scratch, "reads")
r = run(build, out, "--reads", "--measured", "1", "--warmup", "0", env=env)
print("real reads run: %.1f s" % (time.monotonic() - t0))
check(r.returncode == 0, "real reads run exits 0: " + r.stderr)
if r.returncode == 0:
    m = json.load(open(os.path.join(out, "manifest.json")))
    check(m["milestone"] == "M7.9b.5" and m["parameters"]["reads"] is True
          and m["parameters"]["read_layouts"] == list(RLAYOUTS) and m["parameters"]["read_caches"] == list(RCACHES)
          and m["parameters"]["read_patterns"] == {k: {"calls": v[0], "logical_bytes": v[1]} for k, v in RPATTERNS.items()},
          "reads manifest")
    check("non-timing repeat stability" not in m["validation"] and "single-trial schema and cross-pass checks" in m["validation"],
          "a single trial makes no repeat stability claim")
    check("native_reads.csv" in m["files"] and "native_reads_samples.csv" in m["files"]
          and not any(k in m["files"] for k in ("native_sweep.csv", "native_locality.csv", "native_scaling.csv", "native_layout.csv")),
          "reads files digested, others absent")
    check(sum(c["output"] == "native_reads_samples.csv" for c in m["commands"]) == 48, "48 reads commands")
    check(all(c["argv"][1] == "reads" and len(c["argv"]) == 5 for c in m["commands"] if c["output"] == "native_reads_samples.csv"),
          "reads commands recorded with layout, cache and pattern")
    rows = list(csv.DictReader(open(os.path.join(out, "native_reads.csv"))))
    check(len(rows) == 48 and list(rows[0]) == rheader[:43] + RSUMMARY, "real reads rows and header")
    check([(x["policy"], x["layout"], x["cache"], x["pattern"]) for x in rows] == RCASES, "real reads row order")
    check(all(int(x["cold_get_bytes"]) > 0 and int(x["cold_node_get_calls"]) >= 1 for x in rows), "real reads cold traffic")
    hot = [x for x in rows if x["layout"] != "contiguous" and x["cache"] == "default" and x["pattern"] == "hot_tile"]
    check(len(hot) == 4 and all(x["warm_get_bytes"] == "0" for x in hot), "real chunk cache hot tile is served without GETs")
    check(all(int(x["warm_get_bytes"]) > 0 for x in rows if x["cache"] == "raw_off"), "real raw_off warm reads reach the store")
    check("AWS_" not in json.dumps(m) and secret not in json.dumps(m), "no credentials in the reads manifest")
for bad_args in ([], ["contiguous"], ["contiguous", "default"], ["contiguous", "default", "seq_full", "extra"],
                 ["nonsense", "default", "seq_full"], ["chunk_4k", "default", "seq_full"],
                 ["contiguous", "nonsense", "seq_full"], ["contiguous", "default", "nonsense"],
                 ["CONTIGUOUS", "default", "seq_full"], ["contiguous", "DEFAULT", "seq_full"],
                 ["contiguous", "default", "SEQ_FULL"], ["", "", ""], ["contiguous", "default", ""]):
    p = subprocess.run([traffic, "reads", *bad_args], capture_output=True, text=True, timeout=60, cwd=scratch)
    check(p.returncode == 2 and p.stdout == "", "native reads refuses " + repr(bad_args))
for policy_value in ("other", ""):
    p = subprocess.run([traffic, "reads", "contiguous", "default", "seq_full"], capture_output=True, text=True,
                       timeout=60, cwd=scratch, env=dict(os.environ, OBJSTORE_TEST_MAP=policy_value))
    check(p.returncode == 2 and p.stdout == "", "native reads refuses map policy " + repr(policy_value))

# 15. M7.9b.6 consolidated summary. Synthetic 194-case matrices carry only the columns the summary reads, so
# this section starts no benchmark process. The rows satisfy the cross-suite rules by construction, in code
# that is independent of the runner.
NB = 12320
MI = 1 << 20
m6header = "suite milestone policy direction cases samples promoted_cases total_native_extents primary_metric " \
           "min_primary_amplification max_primary_amplification secondary_metric min_secondary_amplification " \
           "max_secondary_amplification total_primary_bytes primary_bytes_vs_fixed min_median_ns max_median_ns".split()
check(report["M79B_SUMMARY_HEADER"] == m6header and len(m6header) == 18, "m79b summary header")
M6_SUITES = ("sweep", "locality", "scaling", "layout", "reads")
M6_FILES = {"sweep": "native_sweep.csv", "locality": "native_locality.csv", "scaling": "native_scaling.csv",
            "layout": "native_layout.csv", "reads": "native_reads.csv"}
M6_MILESTONE = {"sweep": "M7.9b.1", "locality": "M7.9b.2", "scaling": "M7.9b.3", "layout": "M7.9b.4",
                "reads": "M7.9b.5"}
M6_READ_EXT = {"contiguous": 2, "chunk_64k": 2, "scaleoffset_64k": 1}


def m6_traffic(policy, ext, put, node, post):
    """Fresh-parent traffic: a hybrid native extent removes exactly one node from each of the three counters."""
    cut = ext * NB if policy == "hybrid" else 0
    return dict(native_extents=ext if policy == "hybrid" else 0, update_put_bytes=put - cut,
                node_bytes=node - cut, post_get_bytes=post - cut)


def m6_matrix(measured=20):
    suites = {s: [] for s in M6_SUITES}
    for policy in POLICIES6:
        t = {s: 0 for s in M6_SUITES}

        def add(suite, **v):
            v.update(policy=policy, samples=measured)
            v["median_transaction_ns" if suite != "reads" else "median_cold_ns"] = \
                (1000 if policy == "fixed" else 900) + 10 * t[suite]
            t[suite] += 1
            suites[suite].append(v)
        sweep_rows = {}
        for size in report["SWEEP_SIZES"]:
            for al in ("aligned", "shifted"):
                ext = size // MI if al == "aligned" and size >= MI else 0
                v = dict(alignment=al, logical_bytes=size, dataset_offset=2048, file_address=MI, pages=size // 4096 + 1,
                         update_get_calls=2, update_get_bytes=4096 * (1 + (size % 4096 != 0)), update_put_calls=4,
                         created_immutable_bytes=size + 900, post_get_calls=3,
                         **m6_traffic(policy, ext, 5000 + 2 * size, 10 * NB, 3 * size + 100000))
                sweep_rows[(al, size)] = v
                add("sweep", **v)
        for i, case in enumerate(report["LOCALITY_CASES"]):
            if case == "single_64k":
                v = dict(sweep_rows[("aligned", 65536)])
                v.pop("alignment")
                v["span_pages"] = v.pop("pages")
                v["case"] = case
            else:
                v = dict(case=case, logical_bytes=65536, dataset_offset=2048, file_address=MI, span_pages=20 + i,
                         update_get_calls=2, update_get_bytes=8192 + 4096 * i, update_put_calls=4,
                         created_immutable_bytes=70000 + i, post_get_calls=3,
                         **m6_traffic(policy, int(case == "page_strided_256b_x256"), 90000 + 100 * i, 10 * NB,
                                      400000 + i))
            add("locality", **v)
        for size in report["SCALING_SIZES"]:
            big = size >= 4 * MI
            for w in report["SCALING_WORKLOADS"]:
                nbytes = size if w == "full_rewrite" else 4096
                if w == "demote_4k":
                    ext = 2 if big and policy == "hybrid" else 0
                    v = dict(update_put_bytes=7000 + size // 8, node_bytes=6 * NB,
                             post_get_bytes=2 * size + 50000 - ext * NB, native_extents=ext)
                else:
                    ext = size // MI - 1 if big and w == "full_rewrite" else 0
                    v = m6_traffic(policy, ext, 7000 + size // 8 + nbytes, 40 * NB, 2 * size + 50000)
                add("scaling", dataset_bytes=size, workload=w, logical_bytes=nbytes, update_get_bytes=4096, **v)
        for li, layout in enumerate(report["LAYOUTS"]):
            for w, nbytes in report["LAYOUT_WORKLOADS"].items():
                ext = 2 if w == "full_expand" else int(layout == "chunk_1m")
                add("layout", layout=layout, workload=w, logical_bytes=nbytes, child_storage_bytes=4194304,
                    commit_eof=4202496, commit_height=2, tree_nodes=2, leaf_nodes=1, update_get_bytes=8192 + li,
                    **m6_traffic(policy, ext, 20000 + nbytes + 1000 * li, 3 * NB, 5000000 + li))
        for li, layout in enumerate(report["READ_LAYOUTS"]):
            for cache in report["READ_CACHES"]:
                for pat, (_, lb) in report["READ_PATTERNS"].items():
                    n = t["reads"]
                    ext = M6_READ_EXT[layout] if policy == "hybrid" else 0
                    avoided = int(ext > 0)
                    common = dict(layout=layout, cache=cache, pattern=pat, logical_bytes=lb, warm_get_bytes=1000 * n,
                                  commit_eof=4202496 if li < 2 else 1040000,
                                  storage_bytes=4194304 if li < 2 else 900000, commit_height=2 if li < 2 else 1,
                                  tree_nodes=2 if li < 2 else 1, leaf_nodes=1, native_extents=ext)
                    add("reads", cold_node_get_calls=3 - avoided, cold_node_get_bytes=(3 - avoided) * NB,
                        cold_get_bytes=150000 + 5000 * n - avoided * NB, **common)
    return suites


POLICIES6 = ("fixed", "hybrid")


def m6_render(suites):
    out = {}
    for s, rows in suites.items():
        cols = list(dict.fromkeys(k for r in rows for k in r))
        buf = io.StringIO()
        w = csv.DictWriter(buf, cols, lineterminator="\n")
        w.writeheader()
        w.writerows(rows)
        out[M6_FILES[s]] = buf.getvalue()
    return out


def m6_find(suites, suite, policy, **kw):
    hit = [r for r in suites[suite] if r["policy"] == policy and all(r.get(k) == v for k, v in kw.items())]
    assert len(hit) == 1, (suite, policy, kw, len(hit))
    return hit[0]


t0 = time.monotonic()
msuites = m6_matrix(20)
check([len(msuites[s]) for s in M6_SUITES] == [48, 14, 36, 48, 48], "m79b synthetic row counts")
m6 = list(csv.DictReader(io.StringIO(report["summarize_m79b"](m6_render(msuites), 20))))
check([(r["policy"], r["suite"]) for r in m6] == [(p, s) for p in POLICIES6 for s in M6_SUITES], "m79b row order")
check(sum(int(r["cases"]) for r in m6) == 194 and all(r["cases"] == str(c) for r, c in zip(m6, [24, 7, 18, 24, 24] * 2)),
      "m79b case counts")
check(all(r["samples"] == "20" and r["milestone"] == M6_MILESTONE[r["suite"]] for r in m6), "m79b samples, milestones")
check(all(r["direction"] == ("read" if r["suite"] == "reads" else "write") for r in m6), "m79b directions")
check(all((r["primary_metric"], r["secondary_metric"]) == (("cold_read_amplification", "warm_read_amplification")
          if r["suite"] == "reads" else ("transfer_amplification", "total_amplification")) for r in m6), "m79b metrics")
check(all(r["promoted_cases"] == "0" and r["total_native_extents"] == "0" and r["primary_bytes_vs_fixed"] == "1.0"
          for r in m6[:5]), "m79b fixed rows have no promotion and ratio 1.0")
check(all(int(r["promoted_cases"]) > 0 and int(r["total_native_extents"]) > 0 and float(r["primary_bytes_vs_fixed"]) < 1.0
          for r in m6[5:]), "m79b hybrid rows promote and save bytes")
# Hand-checked values. Hybrid sweep: aligned 1 MiB (1 extent) and 4 MiB (4 extents) are the only promotions.
hs = m6[5]
check((hs["promoted_cases"], hs["total_native_extents"]) == ("2", "5"), "m79b hybrid sweep promotions")
check(hs["min_median_ns"] == "900" and hs["max_median_ns"] == "1130" and m6[0]["max_median_ns"] == "1230"
      and m6[1]["max_median_ns"] == "1060" and m6[2]["max_median_ns"] == "1170" and m6[4]["min_median_ns"] == "1000",
      "m79b median bounds")
fs, fl = m6[0], m6[1]
check(int(fs["total_primary_bytes"]) == sum(5000 + 2 * n for n in report["SWEEP_SIZES"]) * 2, "m79b fixed sweep bytes")
check(float(hs["primary_bytes_vs_fixed"]) == int(hs["total_primary_bytes"]) / int(fs["total_primary_bytes"])
      and int(fs["total_primary_bytes"]) - int(hs["total_primary_bytes"]) == 5 * NB, "m79b hybrid sweep ratio")
check(float(fs["min_primary_amplification"]) == (5000 + 2 * 4194304) / 4194304
      and float(fs["max_primary_amplification"]) == (5000 + 8) / 4
      and float(fs["max_secondary_amplification"]) == (5000 + 8 + 8192) / 4, "m79b fixed sweep amplification")
check(float(fl["max_primary_amplification"]) == (5000 + 2 * 65536) / 65536 and
      float(m6[6]["primary_bytes_vs_fixed"]) == int(m6[6]["total_primary_bytes"]) / int(fl["total_primary_bytes"])
      and int(fl["total_primary_bytes"]) - int(m6[6]["total_primary_bytes"]) == NB, "m79b locality values")
rd_f = [r for r in msuites["reads"] if r["policy"] == "fixed"]
check(float(m6[4]["min_primary_amplification"]) == min(r["cold_get_bytes"] / r["logical_bytes"] for r in rd_f)
      and float(m6[4]["max_secondary_amplification"]) == max(r["warm_get_bytes"] / r["logical_bytes"] for r in rd_f)
      and int(m6[4]["total_primary_bytes"]) == sum(r["cold_get_bytes"] for r in rd_f), "m79b reads fixed values")
check(int(m6[4]["total_primary_bytes"]) - int(m6[9]["total_primary_bytes"]) == 24 * NB
      and (m6[9]["promoted_cases"], m6[9]["total_native_extents"]) == ("24", "40"), "m79b reads hybrid values")
check(int(m6[2]["total_primary_bytes"]) - int(m6[7]["total_primary_bytes"]) == 3 * 0 + (3 + 15 + 31) * NB
      and m6[7]["promoted_cases"] == "6" and m6[7]["total_native_extents"] == str(3 + 15 + 31 + 3 * 2),
      "m79b scaling hybrid values")


def m6_refused(what, expected, mutate, drop=None):
    suites = m6_matrix(20)
    mutate(suites)
    outputs = m6_render(suites)
    if drop:
        del outputs[drop]
    try:
        report["summarize_m79b"](outputs, 20)
    except report["ReportError"] as e:
        check(expected in str(e), f"m79b refusal for the wrong reason: {what}: expected {expected!r}, got {str(e)!r}")
        return
    check(False, "m79b accepted: " + what)


def m6_set(suite, policy, field, delta, **kw):
    def mutate(suites):
        m6_find(suites, suite, policy, **kw)[field] += delta
    return mutate


m6_refused("missing suite", "missing suite output native_scaling.csv", lambda s: None, drop="native_scaling.csv")
m6_refused("missing sweep", "missing suite output native_sweep.csv", lambda s: None, drop="native_sweep.csv")
m6_refused("short suite", "has 23 hybrid rows, expected 24", lambda s: s["reads"].pop())
m6_refused("short locality", "has 6 fixed rows, expected 7", lambda s: s["locality"].remove(s["locality"][6]))
m6_refused("samples", "samples 19 differ from measured 20", m6_set("layout", "hybrid", "samples", -1,
                                                                  layout="chunk_1m", workload="tile_64k"))
FRESH = {"sweep": dict(alignment="aligned", logical_bytes=1048576), "locality": dict(case="page_strided_256b_x256"),
         "scaling": dict(dataset_bytes=33554432, workload="full_rewrite"),
         "layout": dict(layout="chunk_64k", workload="full_expand")}
for suite_, kw_ in FRESH.items():
    for field_, tag_ in (("update_put_bytes", "update_put_bytes saving"), ("node_bytes", "node_bytes saving"),
                         ("post_get_bytes", "post_get_bytes saving")):
        for d_ in (1, -1):
            m6_refused(f"{suite_} {field_} {d_:+d}", f"m79b: {suite_} " + "/".join(map(str, kw_.values())) + " fresh-parent " + tag_,
                       m6_set(suite_, "hybrid", field_, d_, **kw_))
m6_refused("fixed side put", "fresh-parent update_put_bytes saving", m6_set("sweep", "fixed", "update_put_bytes", 5,
                                                                         alignment="shifted", logical_bytes=4))
m6_refused("demote put", "demotion update_put_bytes differs", m6_set("scaling", "hybrid", "update_put_bytes", 1,
                                                                   dataset_bytes=16777216, workload="demote_4k"))
m6_refused("demote put small", "demotion update_put_bytes differs", m6_set("scaling", "fixed", "update_put_bytes", 1,
                                                                         dataset_bytes=262144, workload="demote_4k"))
m6_refused("demote post", "demotion post_get_bytes saving", m6_set("scaling", "hybrid", "post_get_bytes", 1,
                                                                 dataset_bytes=33554432, workload="demote_4k"))
m6_refused("demote post small", "demotion post_get_bytes saving", m6_set("scaling", "hybrid", "post_get_bytes", -1,
                                                                       dataset_bytes=262144, workload="demote_4k"))
RK = dict(layout="chunk_64k", cache="default", pattern="seq_full")
m6_refused("reads cold bytes", "cold GET saving differs from the node GET saving",
           m6_set("reads", "hybrid", "cold_get_bytes", 1, **RK))
m6_refused("reads cold bytes fixed", "cold GET saving differs from the node GET saving",
           m6_set("reads", "fixed", "cold_get_bytes", -1, **RK))


def m6_too_many(suites):
    r = m6_find(suites, "reads", "hybrid", **RK)
    r["cold_node_get_calls"] -= 2
    r["cold_node_get_bytes"] -= 2 * NB
    r["cold_get_bytes"] -= 2 * NB


m6_refused("reads avoided calls above extents", "avoided node GET calls 3 are outside 0..native_extents", m6_too_many)


def m6_negative(suites):
    r = m6_find(suites, "reads", "hybrid", **RK)
    r["cold_node_get_calls"] += 4
    r["cold_node_get_bytes"] += 4 * NB
    r["cold_get_bytes"] += 4 * NB


m6_refused("reads avoided calls below zero", "avoided node GET calls -3 are outside", m6_negative)


def m6_unaligned_node_bytes(suites):
    for pol_ in POLICIES6:
        r = m6_find(suites, "reads", pol_, **RK)
        d = 7 if pol_ == "fixed" else 0
        r["cold_node_get_bytes"] += d
        r["cold_get_bytes"] += d


m6_refused("reads unaligned node byte saving", "cold node GET byte saving", m6_unaligned_node_bytes)
m6_refused("reads warm bytes", "warm_get_bytes differs between policies",
           m6_set("reads", "hybrid", "warm_get_bytes", 1, layout="scaleoffset_64k", cache="raw_off", pattern="random_4k"))
m6_refused("fixed row native extents", "fixed row has native extents",
           m6_set("locality", "fixed", "native_extents", 1, case="strided_4k_x16"))


def m6_unknown_case(suites):
    for pol_ in POLICIES6:
        m6_find(suites, "reads", pol_, layout="contiguous", cache="default", pattern="seq_full")["layout"] = "bogus"


m6_refused("substituted unknown case across both policies", "has an unexpected case ('bogus'", m6_unknown_case)


def m6_swapped_order(suites):
    suites["locality"][0], suites["locality"][1] = suites["locality"][1], suites["locality"][0]


m6_refused("out-of-order cases", "locality fixed case order differs", m6_swapped_order)
for bad_csv, msg in (("policy,case,policy\n", "missing or duplicate header column"),
                     ("policy,case\nfixed,single_64k,extra\n", "wrong column count")):
    try:
        outs = m6_render(m6_matrix(20))
        outs["native_locality.csv"] = bad_csv
        report["summarize_m79b"](outs, 20)
        check(False, "m79b accepted malformed CSV: " + msg)
    except report["ReportError"] as e:
        check(msg in str(e), f"m79b malformed CSV wrong message: expected {msg!r}, got {str(e)!r}")
m6_refused("zero logical_bytes denominator", "locality logical_bytes must be positive",
           lambda s: [m6_find(s, "locality", p, case="strided_4k_x16").update(logical_bytes=0) for p in POLICIES6])
m6_refused("zero median time", "locality median time must be positive",
           m6_set("locality", "fixed", "median_transaction_ns", -1010, case="adjacent_4k_x16"))
m6_refused("zero fixed primary bytes denominator", "scaling fixed total primary bytes must be positive",
           lambda s: [r.update(update_put_bytes=0, native_extents=0, node_bytes=40 * NB, post_get_bytes=50000)
                      for r in s["scaling"]])
for field_ in ("update_get_calls", "update_get_bytes", "created_immutable_bytes", "post_get_calls", "dataset_offset",
               "file_address", "update_put_calls"):
    m6_refused("overlap " + field_, "sweep aligned 65536 and locality single_64k differ in " + field_,
               m6_set("locality", "hybrid", field_, 1, case="single_64k"))
for field_ in ("update_put_bytes", "post_get_bytes"):
    m6_refused("overlap " + field_, "sweep aligned 65536 and locality single_64k differ in " + field_,
               lambda s, f=field_: [m6_find(s, "locality", p, case="single_64k").__setitem__(f,
                   m6_find(s, "locality", p, case="single_64k")[f] + 1) for p in POLICIES6])


def m6_overlap_extents(suites):
    r = m6_find(suites, "locality", "hybrid", case="single_64k")
    r["native_extents"] += 1
    for f in ("update_put_bytes", "node_bytes", "post_get_bytes"):
        r[f] -= NB


m6_refused("overlap native_extents", "hybrid sweep aligned 65536 and locality single_64k differ in native_extents",
           m6_overlap_extents)
m6_refused("overlap pages", "locality single_64k differ in pages", m6_set("locality", "fixed", "span_pages", 1, case="single_64k"))
for lay_ in ("contiguous", "chunk_64k"):
    for field_, rfield_ in (("commit_eof", "commit_eof"), ("tree_nodes", "tree_nodes"), ("leaf_nodes", "leaf_nodes"),
                            ("commit_height", "commit_height"), ("storage_bytes", "storage_bytes"),
                            ("native_extents", "native_extents")):
        for pol_ in POLICIES6:
            if rfield_ == "native_extents" and pol_ == "fixed":
                continue
            m6_refused(f"reads {lay_} {field_} {pol_}",
                       f"{pol_} layout {lay_} full_expand and reads {lay_}/raw_off/hot_tile differ in {rfield_}",
                       m6_set("reads", pol_, field_, 1, layout=lay_, cache="raw_off", pattern="hot_tile"))
m6_refused("reads layout overlap points at the layout field", "differ in storage_bytes",
           m6_set("layout", "fixed", "child_storage_bytes", 1, layout="contiguous", workload="full_expand"))
# The scaleoffset reads fixture is not the layout full_expand child, so it is not tied to it.
m6_set("reads", "fixed", "commit_eof", 1, layout="scaleoffset_64k", cache="raw_off", pattern="hot_tile")(msuites)
try:
    report["summarize_m79b"](m6_render(msuites), 20)
except report["ReportError"] as e:
    check(False, "scaleoffset reads commit fields are not tied to layout: " + str(e))

# 15b. --m79b through main() with stubbed children: every suite function runs its commands through the stub.
p6 = runpy.run_path(runner)
p6g = p6["main"].__globals__
M6_COUNTS = {"sweep": 48, "locality": 14, "scaling": 36, "layout": 48, "reads": 48}
M6_STATE = {"seen_envs": []}


def m6_fake_command(argv, policy, cwd):
    M6_STATE["seen_envs"].append(p6["child_env"](policy))
    return types.SimpleNamespace(returncode=0, stdout="stub\n", stderr=""), 0.001


def m6_fake_suite(suite):
    def run(traffic, measured, warmup, execute):
        raw = M6_FILES[suite].replace(".csv", "_samples.csv")
        for i in range(M6_COUNTS[suite]):
            for k in range(-warmup, measured):
                execute(raw, POLICIES6[i // (M6_COUNTS[suite] // 2)], [traffic, suite, str(i)],
                        stage="warmup" if k < 0 else "measured", trial=k + 1 + (warmup if k < 0 else 0))
        return {raw: "stage,trial\n", M6_FILES[suite]: m6_render(M6_STATE["suites"])[M6_FILES[suite]]}
    return run


p6g["run_command"] = m6_fake_command
for name in ("validate_discovery", "validate_csv", "validate_amplification", "validate_trials"):
    p6g[name] = lambda *a, **k: []
for suite_ in M6_SUITES:
    p6g["run_" + suite_] = m6_fake_suite(suite_)
M6_NAMES = (["discovery.csv"] + [n % p for p in POLICIES6 for n in ("native_traffic_%s.csv", "native_amplification_%s.csv",
            "native_trials_%s.csv")] + [f for s in M6_SUITES for f in (M6_FILES[s], M6_FILES[s].replace(".csv", "_samples.csv"))]
            + ["m79b_summary.csv"])
check(len(M6_NAMES) == 18, "eighteen m79b output files")
old_aws = os.environ.get("AWS_SECRET_ACCESS_KEY")
os.environ["AWS_SECRET_ACCESS_KEY"] = secret
try:
    for measured_, warmup_, extra_flags in ((1, 0, []), (1, 1, ["--sweep", "--reads"]), (2, 1, [])):
        tag = f"{measured_}_{warmup_}_{len(extra_flags)}"
        M6_STATE["suites"] = m6_matrix(measured_)
        M6_STATE["seen_envs"].clear()
        d = fake_build("m79b_stub_" + tag)
        o = os.path.join(scratch, "m79b_out_" + tag)
        code = p6["main"](["--build-dir", d, "--output", o, "--m79b", *extra_flags, "--measured", str(measured_),
                           "--warmup", str(warmup_)])
        check(code == 0, "stub m79b run exits 0 for " + tag)
        if code:
            continue
        m = json.load(open(os.path.join(o, "manifest.json")))
        check(m["milestone"] == "M7.9b.6" and m["parameters"]["m79b"] is True
              and all(m["parameters"][s] is True for s in M6_SUITES), "m79b manifest milestone and flags " + tag)
        check(sorted(os.listdir(o)) == sorted(M6_NAMES + ["manifest.json"]), "m79b report holds exactly 18 files and the manifest " + tag)
        check(set(m["files"]) == set(M6_NAMES) and all(len(v["sha256"]) == 64 for v in m["files"].values()), "m79b digests " + tag)
        check(open(os.path.join(o, "m79b_summary.csv")).read() == report["summarize_m79b"](m6_render(M6_STATE["suites"]), measured_)
              and len(list(csv.DictReader(open(os.path.join(o, "m79b_summary.csv"))))) == 10, "m79b summary file " + tag)
        check(len(m["commands"]) == 7 + 194 * (measured_ + warmup_), "m79b command count " + tag)
        blob = json.dumps(m)
        check(secret not in blob and "AWS_" not in blob, "no credentials in the m79b manifest " + tag)
        check(M6_STATE["seen_envs"] and all("AWS_SECRET_ACCESS_KEY" not in e and secret not in str(e)
                                            for e in M6_STATE["seen_envs"]), "child_env scrubs AWS credentials " + tag)
        v = m["validation"]
        check("cross-suite" in v and "fresh-parent extent node savings" in v, "m79b cross-suite wording " + tag)
        if measured_ + warmup_ >= 2:
            check("repeat stability" in v and "single-trial schema checks" not in v, "m79b multi-trial wording " + tag)
        else:
            check("repeat stability" not in v and "single-trial" in v, "m79b single-trial wording: " + v)
finally:
    if old_aws is None:
        os.environ.pop("AWS_SECRET_ACCESS_KEY", None)
    else:
        os.environ["AWS_SECRET_ACCESS_KEY"] = old_aws
# Cross-suite validation failure through main() writes no manifest and no CSV.
bad_suites = m6_matrix(1)
m6_find(bad_suites, "locality", "hybrid", case="single_64k")["update_get_calls"] += 1
M6_STATE["suites"] = bad_suites
d = fake_build("m79b_stub_fail")
o = os.path.join(scratch, "m79b_out_fail")
check(p6["main"](["--build-dir", d, "--output", o, "--m79b", "--measured", "1", "--warmup", "0"]) == 1
      and not os.path.exists(os.path.join(o, "manifest.json"))
      and not [n for n in os.listdir(o) if n.endswith(".csv")], "failed m79b summary leaves no manifest or csv")
# Without --m79b, even all five individual flags keep the M7.9b.5 milestone and omit m79b_summary.csv.
M6_STATE["suites"] = m6_matrix(1)
for tag, flags in (("reads_only", ["--reads"]),
                   ("all_five", ["--sweep", "--locality", "--scaling", "--layout", "--reads"])):
    d = fake_build("m79b_stub_none_" + tag)
    o = os.path.join(scratch, "m79b_out_none_" + tag)
    check(p6["main"](["--build-dir", d, "--output", o, *flags, "--measured", "1", "--warmup", "0"]) == 0
          and json.load(open(os.path.join(o, "manifest.json")))["milestone"] == "M7.9b.5"
          and "m79b" not in json.load(open(os.path.join(o, "manifest.json")))["parameters"]
          and not os.path.exists(os.path.join(o, "m79b_summary.csv")), "no summary without --m79b: " + tag)

# 16a. M7.9c slot publication: synthetic trials, then single-output and matrix refusals.
RE = report["ReportError"]
SH = report["SLOT_HISTORY_HEADER"]
check(SH == "kind depth operation outcome selected_slot get head put request_body_bytes response_body_bytes "
            "elapsed_ns".split() and len(SH) == 11, "slot history header")
# Rows written out here independently of the runner's plan:
# key -> (outcome, selected_slot, get, head, put, request_body_bytes, response_body_bytes)
SLOT_LITERAL = {
    ("step", 0, "get_ref"): ("not_found", 0, 1, 0, 0, 0, 37),
    ("step", 0, "stale_put_ref"): ("lost", 0, 2, 0, 1, 80, 135),
    ("step", 16, "get_ref"): ("ok", 16, 17, 0, 0, 0, 1317),
    ("step", 16, "put_ref"): ("ok", 17, 17, 0, 1, 80, 1317),
    ("step", 100, "stale_put_ref"): ("lost", 0, 102, 0, 1, 80, 8135),
    ("chain", 1, "publish_chain"): ("ok", 1, 1, 0, 1, 80, 37),
    ("chain", 4, "publish_chain"): ("ok", 4, 10, 0, 4, 320, 628),
    ("chain", 8, "publish_chain"): ("ok", 8, 36, 0, 8, 640, 2536),
    ("chain", 16, "publish_chain"): ("ok", 16, 136, 0, 16, 1280, 10192),
}
SLOT_ORDER = ([("step", n, op) for n in (0, 1, 4, 16, 64, 100) for op in ("get_ref", "put_ref", "stale_put_ref")]
              + [("chain", m_, "publish_chain") for m_ in (1, 4, 8, 16)])


def slot_values(key):
    kind_, n, op = key
    if kind_ == "chain":
        return ("ok", n, n * (n + 1) // 2, 0, n, 80 * n, 40 * n * (n - 1) + 37 * n)
    return {"get_ref": ("not_found" if n == 0 else "ok", n, n + 1, 0, 0, 0, 80 * n + 37),
            "put_ref": ("ok", n + 1, n + 1, 0, 1, 80, 80 * n + 37),
            "stale_put_ref": ("lost", 0, n + 2, 0, 1, 80, 80 * (n + 1) + 37 + 18)}[op]


check(all(slot_values(k) == v for k, v in SLOT_LITERAL.items()), "slot test model matches the literal rows")


def slot_text(elapsed=lambda i: 5, edit=None):
    lines = [",".join(SH)]
    for i, key in enumerate(SLOT_ORDER):
        v = slot_values(key)
        row = dict(zip(SH, [key[0], key[1], key[2], v[0]] + [str(x) for x in v[1:]] + [elapsed(i)]))
        if edit:
            edit(i, row)
        lines.append(",".join(str(row[c]) for c in SH))
    return "\n".join(lines) + "\n"


def slot_refused(msg, text):
    try:
        report["validate_slot_history"](text)
        check(False, "slot history accepted: " + msg)
    except RE as e:
        check(msg in str(e), f"slot history wrong message: expected {msg!r}, got {str(e)!r}")


MULT = (1, 3, 7, 9, 11, 13, 17, 19)  # all coprime to 20, so trials 1..20 map onto a permutation of 1..20


def slot_synth(name, policy, argv, stage, trial):
    check(name == "slot_history_samples.csv" and policy is None and argv == ["bench_s3_discovery", "slots"],
          "slot history command shape")
    return slot_text(lambda i: 10 ** 9 if stage == "warmup" else (i + 1) * 1000 + (trial * MULT[i % 8]) % 20 + 1)


sfiles_h = report["run_slot_history"]("bench_s3_discovery", 20, 1, slot_synth)
shs = list(csv.DictReader(io.StringIO(sfiles_h["slot_history.csv"])))
shr = list(csv.DictReader(io.StringIO(sfiles_h["slot_history_samples.csv"])))
check(list(sfiles_h) == ["slot_history_samples.csv", "slot_history.csv"], "slot history output names")
check(len(shs) == 22 and len(shr) == 22 * 21, "slot history row counts")
check(list(shs[0]) == SH[:-1] + ["total_http_requests", "gets_per_publication", "samples", "median_elapsed_ns",
                                  "p95_elapsed_ns"], "slot history summary header")
check(list(shr[0]) == ["stage", "trial"] + SH, "slot history samples header")
check({(r["stage"], r["trial"]) for r in shr[:22]} == {("warmup", "1")}
      and {(r["stage"], r["trial"]) for r in shr[22:44]} == {("measured", "1")} and shr[-1]["trial"] == "20",
      "slot history stages and trial numbers")
check([(r["kind"], int(r["depth"]), r["operation"]) for r in shs] == SLOT_ORDER, "slot history row order")
for i, r in enumerate(shs):
    key = SLOT_ORDER[i]
    v = slot_values(key)
    check((r["outcome"], *(int(r[c]) for c in ("selected_slot", "get", "head", "put", "request_body_bytes",
                                                "response_body_bytes"))) == v, f"slot history values {key}")
    check(int(r["total_http_requests"]) == v[2] + v[3] + v[4], f"slot history total requests {key}")
    check(abs(float(r["gets_per_publication"]) - (v[2] / v[4] if v[4] else 0.0)) < 1e-12,
          f"slot history GETs per publication {key}")
    check(r["samples"] == "20" and int(r["median_elapsed_ns"]) == (i + 1) * 1000 + 10
          and int(r["p95_elapsed_ns"]) == (i + 1) * 1000 + 19, f"slot history median and p95 {key}")
byk = {(r["kind"], int(r["depth"]), r["operation"]): r for r in shs}
check(float(byk[("step", 16, "put_ref")]["gets_per_publication"]) == 17.0
      and float(byk[("step", 16, "stale_put_ref")]["gets_per_publication"]) == 18.0
      and float(byk[("step", 16, "get_ref")]["gets_per_publication"]) == 0.0
      and float(byk[("chain", 16, "publish_chain")]["gets_per_publication"]) == 8.5
      and float(byk[("chain", 4, "publish_chain")]["gets_per_publication"]) == 2.5, "slot history GET ratios")
check(all(int(r["elapsed_ns"]) == 10 ** 9 for r in shr[:22]), "warmup elapsed kept in samples only")
two = list(csv.DictReader(io.StringIO(report["run_slot_history"](
    "d", 2, 0, lambda n, p, a, stage, trial: slot_text(lambda i: trial))["slot_history.csv"])))
check(two[0]["median_elapsed_ns"] == "1" and two[0]["p95_elapsed_ns"] == "2", "slot floor median and nearest-rank p95")

check(len(report["validate_slot_history"](slot_text())) == 22, "valid slot history passes")
slot_refused("wrong column count", slot_text().replace("step,0,get_ref,not_found,0,1,0,0,0,37,5", "step,0,get_ref", 1))
slot_refused("unexpected header", slot_text().replace("kind,", "type,", 1))
slot_refused("does not end with a newline", slot_text()[:-1])
slot_refused("expected 22 rows, found 21", slot_text().rsplit("\n", 2)[0] + "\n")
slot_refused("expected 22 rows, found 23", slot_text() + slot_text().splitlines()[-1] + "\n")
slot_refused("not a plain integer", slot_text(edit=lambda i, r: r.update(get="-1") if i == 4 else None))
slot_refused("not a plain integer", slot_text(edit=lambda i, r: r.update(elapsed_ns="1.5") if i == 4 else None))
slot_refused("elapsed must be positive", slot_text(elapsed=lambda i: 0 if i == 21 else 5))
slot_refused("elapsed must be positive", slot_text(elapsed=lambda i: 0 if i == 0 else 5))
slot_refused("row order or identity differs", slot_text(edit=lambda i, r: r.update(depth=2) if i == 3 else None))
swapped = slot_text().splitlines()
swapped[1], swapped[2] = swapped[2], swapped[1]
slot_refused("row order or identity differs", "\n".join(swapped) + "\n")
for col_ in ("get", "head", "put", "request_body_bytes", "response_body_bytes", "selected_slot"):
    slot_refused("differ from the slot formula",
                 slot_text(edit=lambda i, r, c=col_: r.update({c: int(r[c]) + 1}) if i == 7 else None))
# Wrong formulas: a stale PUT without the 18 byte PreconditionFailed body, a wrong outcome, a short chain.
slot_refused("differ from the slot formula",
             slot_text(edit=lambda i, r: r.update(response_body_bytes=int(r["response_body_bytes"]) - 18) if i == 2 else None))
slot_refused("differ from the slot formula", slot_text(edit=lambda i, r: r.update(outcome="ok") if i == 2 else None))
slot_refused("differ from the slot formula", slot_text(edit=lambda i, r: r.update(outcome="ok") if i == 0 else None))
slot_refused("differ from the slot formula",
             slot_text(edit=lambda i, r: r.update(get=int(r["get"]) - 1) if i == 21 else None))

# Repeat drift: each text is valid alone and the formulas pin every non-timing field, so drift can only be
# shown by letting one trial's parsed rows differ after validation.
real_validate = report["run_slot_history"].__globals__["validate_slot_history"]
calls_ = {"n": 0}


def drifting_validate(text):
    rows_ = real_validate(text)
    calls_["n"] += 1
    if calls_["n"] == 2:
        rows_[5]["get"] += 1
    return rows_


report["run_slot_history"].__globals__["validate_slot_history"] = drifting_validate
try:
    report["run_slot_history"]("d", 1, 1, lambda n, p, a, stage, trial: slot_text())
    check(False, "slot history accepted repeat drift")
except RE as e:
    check("non-timing fields changed between trials" in str(e), "slot history drift message: " + str(e))
finally:
    report["run_slot_history"].__globals__["validate_slot_history"] = real_validate
for bad_ in (lambda n, p, a, stage, trial: slot_text(elapsed=lambda i: 0), lambda n, p, a, stage, trial: "nonsense\n"):
    try:
        report["run_slot_history"]("d", 1, 0, bad_)
        check(False, "run_slot_history accepted bad output")
    except RE:
        pass
check(real_validate is report["run_slot_history"].__globals__["validate_slot_history"], "slot validator restored")

# 16b. M7.9c native history: a model of one valid row, then single-row and matrix refusals.
HH = report["HISTORY_HEADER"]
HT = ("first_ns", "last_ns", "chain_ns", "branch_ns", "tip_ns", "mid_ns", "origin_ns", "reconcile_ns")
check(len(HH) == 57 and HH[-8:] == list(HT) and HH[46] == "reconcile_commit_get_calls"
      and "reconcile_walk_commits" not in HH, "history header: 57 columns with the renamed reconcile column")
HPOL, HDEPTHS, HWORK = ("fixed", "hybrid"), (1, 4, 16, 64), ("hot_4k", "rolling_4k", "cross_extent_4k")
HCASES = [(p, d, w) for p in HPOL for d in HDEPTHS for w in HWORK]
NODE = 12320
DS = 4194304


def hist_model(policy, d, w, offset=2048):
    # offset 2048: 1025 pages, 5 regions, 4 origin extents including page zero.
    hyb = policy == "hybrid"
    native = (3 - min(d, 3) if w == "cross_extent_4k" else 2) if hyb else 0
    leaf = 5 - native
    onodes, onative, ocalls, obytes, onodecalls = (2, 4, 2064, 4256187, 2) if hyb else (6, 0, 2064, 4293147, 6)
    tip_bytes = obytes + 12000
    nodes = onodes + 2 * d
    packs_b = DS + 4096 * d
    commits_b = 199 * (d + 2)
    v = dict(policy=policy, depth=d, workload=w, dataset_bytes=DS, dataset_offset=offset, step_logical_bytes=4096,
             total_logical_bytes=4096 * d, unique_pages={"hot_4k": 1}.get(w, d),
             touched_extents={"hot_4k": 1, "rolling_4k": 1}.get(w, min(d, 3)),
             origin_height=2, origin_tree_nodes=onodes, origin_native_extents=onative,
             tip_height=2, tip_tree_nodes=1 + leaf, tip_leaf_nodes=leaf, tip_native_extents=native,
             first_get_bytes=111311, first_put_bytes=33247, last_get_calls=22, last_get_bytes=111311,
             last_put_calls=6, last_put_bytes=33247, last_node_bytes=2 * NODE, last_created_immutable_bytes=29003,
             total_get_calls=22 * d, total_get_bytes=111311 * d, total_put_calls=6 * d, total_put_bytes=33247 * d,
             total_created_immutable_bytes=29003 * d, stored_packs=d + 2, stored_pack_bytes=packs_b,
             stored_nodes=nodes, stored_node_bytes=nodes * NODE, stored_commits=d + 2, stored_commit_bytes=commits_b,
             stored_immutable_bytes=packs_b + nodes * NODE + commits_b,
             branch_get_calls=2068, branch_get_bytes=tip_bytes + 80, tip_get_calls=2067, tip_get_bytes=tip_bytes,
             tip_node_get_calls=2, mid_get_calls=ocalls + (0 if d == 1 else 2),
             mid_get_bytes=obytes + (0 if d == 1 else 100), origin_get_calls=ocalls, origin_get_bytes=obytes,
             origin_node_get_calls=onodecalls, reconcile_commit_get_calls=d + 2, reconcile_get_calls=d + 3,
             reconcile_get_bytes=80 + 199 * (d + 2))
    v.update(zip(HT, (1000, 2000, 3000, 4000, 4000, 4000, 4000, 4000)))
    return v


def hist_text(policy, d, w, v=None, **ov):
    v = v or hist_model(policy, d, w)
    for k, x in ov.items():
        check(k in v, "history override names a real column: " + k)
        v[k] = x
    return ",".join(HH) + "\n" + ",".join(str(v[c]) for c in HH) + "\n"


check(hist_model("hybrid", 4, "cross_extent_4k")["tip_native_extents"] == 0
      and hist_model("hybrid", 1, "hot_4k")["tip_native_extents"] == 2, "history model follows the observed shape")


def hist_ok(policy, d, w):
    try:
        report["validate_history"](hist_text(policy, d, w), policy, d, w)
    except RE as e:
        check(False, f"history model row {policy} {d} {w} is valid: {e}")


for case_ in HCASES:
    hist_ok(*case_)
check(report["validate_history"](hist_text("hybrid", 4, "cross_extent_4k"), "hybrid", 4, "cross_extent_4k")["depth"] == 4,
      "validate_history returns the parsed row")


def hist_refused(msg, policy="hybrid", d=4, w="cross_extent_4k", call=None, text=None, **ov):
    try:
        report["validate_history"](text if text is not None else hist_text(policy, d, w, **ov), *(call or (policy, d, w)))
        check(False, "history accepted: " + msg)
    except RE as e:
        check(msg in str(e), f"history wrong message: expected {msg!r}, got {str(e)!r}")


hist_refused("wrong policy, depth or workload", call=("fixed", 4, "cross_extent_4k"))
hist_refused("wrong policy, depth or workload", call=("hybrid", 16, "cross_extent_4k"))
hist_refused("wrong policy, depth or workload", call=("hybrid", 4, "hot_4k"))
hist_refused("not a plain integer", dataset_offset="-1")
hist_refused("not a plain integer", dataset_offset="2048.0")
hist_refused("dataset_bytes is not 4 MiB", dataset_bytes=DS - 1)
hist_refused("dataset offset is zero or not word aligned", dataset_offset=0)
hist_refused("dataset offset is zero or not word aligned", dataset_offset=2050)
# "leaves no room for 3 extents" cannot fire: base - offset < EXTENT and the dataset is 4 extents.
hist_refused(": step_logical_bytes", step_logical_bytes=4095)
hist_refused(": total_logical_bytes", total_logical_bytes=16383)
hist_refused("unique_pages or touched_extents", unique_pages=3)
hist_refused("unique_pages or touched_extents", touched_extents=1)
hist_refused("unique_pages or touched_extents", d=4, w="hot_4k", unique_pages=4)
hist_refused("unique_pages or touched_extents", d=4, w="rolling_4k", touched_extents=2)
hist_refused("tree height is not 2", origin_height=3)
hist_refused("tree height is not 2", tip_height=1)
hist_refused("tip tree nodes differ from 1 + leaves", tip_tree_nodes=7)
hist_refused("fixed map with native extents", policy="fixed", origin_native_extents=1)
hist_refused("fixed map with native extents", policy="fixed", tip_native_extents=1)
hist_refused("fixed tip leaf bounds", policy="fixed", tip_leaf_nodes=6, tip_tree_nodes=7)
hist_refused("fixed tip leaf bounds", policy="fixed", tip_leaf_nodes=0, tip_tree_nodes=1)
hist_refused("origin native extents", origin_native_extents=3)
hist_refused("tip native extents", tip_native_extents=1)
hist_refused("tip native extents", d=1, w="hot_4k", tip_native_extents=3)
hist_refused("hybrid tip leaf bounds", tip_leaf_nodes=6, tip_tree_nodes=7)
hist_refused("origin tree node bounds", origin_tree_nodes=3)
hist_refused("origin tree node bounds", origin_tree_nodes=1)
hist_refused("origin tree node bounds", policy="fixed", origin_tree_nodes=7)
hist_refused("first update GET bytes", first_get_bytes=0)
hist_refused("first update PUT bytes", first_put_bytes=80)
hist_refused("last update GET traffic", last_get_calls=0)
hist_refused("last update GET traffic", last_get_bytes=0)
hist_refused("last update PUT calls", last_put_calls=3)
hist_refused("last update PUT bytes", last_put_bytes=24640 + 80)
hist_refused("last node bytes", last_node_bytes=NODE - 1)
hist_refused("last node bytes", last_node_bytes=NODE + 1)
hist_refused("last node bytes", last_node_bytes=0)
hist_refused("last created bytes", last_created_immutable_bytes=0)
hist_refused("last created bytes", last_created_immutable_bytes=33247 - 79)
hist_refused("single step first and last update differ", d=1, w="hot_4k", first_get_bytes=111312)
hist_refused("single step first and last update differ", d=1, w="hot_4k", first_put_bytes=33248)
for field_ in ("total_get_calls", "total_get_bytes", "total_put_calls", "total_put_bytes", "total_created_immutable_bytes"):
    hist_refused("single step totals differ from the last update", d=1, w="hot_4k",
                 **{field_: hist_model("hybrid", 1, "hot_4k")[field_] + 1})
hist_refused("cumulative GET totals", total_get_calls=3)
# depth 4: 24 = last + 2 exceeds depth but is below last + (depth - 1) = 25.
hist_refused("cumulative GET totals", total_get_calls=22 + 2)
hist_refused("cumulative GET totals", total_get_bytes=111311 * 2 - 1)
hist_refused("cumulative PUT totals", total_put_calls=15)
# depth 4: 17 = last + 11 exceeds 4 * depth = 16 yet is below last + 4 * 3 = 18.
hist_refused("cumulative PUT totals", total_put_calls=6 + 11)
hist_refused("cumulative PUT totals", total_put_bytes=33247 * 2 - 1)
hist_refused("cumulative created bytes", total_created_immutable_bytes=0)
hist_refused("cumulative created bytes", total_created_immutable_bytes=33247 * 4 - 320 + 1)
hist_refused("stored commits", stored_commits=5)
hist_refused("stored commit bytes", stored_commit_bytes=0)
hist_refused("stored packs", stored_packs=1)
hist_refused("stored packs", stored_pack_bytes=DS - 1)
hist_refused("stored nodes below tip tree nodes", stored_nodes=5, stored_node_bytes=5 * NODE)
hist_refused("stored node bytes", stored_node_bytes=hist_model("hybrid", 4, "cross_extent_4k")["stored_node_bytes"] + 1)
hist_refused("stored immutable bytes differ", stored_immutable_bytes=hist_model("hybrid", 4, "cross_extent_4k")["stored_immutable_bytes"] + 1)
hist_refused("tip read traffic", tip_get_calls=0)
hist_refused("tip read traffic", tip_get_bytes=DS - 1)
hist_refused("tip node GETs", tip_node_get_calls=0)
hist_refused("tip node GETs", tip_node_get_calls=7)
hist_refused("branch read is not the tip read plus one ref", branch_get_calls=2067)
hist_refused("branch read is not the tip read plus one ref", branch_get_bytes=hist_model("hybrid", 4, "cross_extent_4k")["tip_get_bytes"] + 81)
hist_refused("mid read traffic", mid_get_calls=0)
hist_refused("mid read traffic", mid_get_bytes=DS - 1)
hist_refused("origin read traffic", origin_get_calls=0)
hist_refused("origin read traffic", origin_get_bytes=DS - 1)
hist_refused("origin node GETs", origin_node_get_calls=0)
hist_refused("origin node GETs", origin_node_get_calls=3)
hist_refused("single step mid read differs from the origin read", d=1, w="hot_4k", mid_get_calls=2065)
hist_refused("single step mid read differs from the origin read", d=1, w="hot_4k", mid_get_bytes=4256188)
hist_refused("reconcile commit GET calls", reconcile_commit_get_calls=5)
hist_refused("reconcile GET calls", reconcile_get_calls=6)
hist_refused("reconcile GET bytes", reconcile_get_bytes=80 + 600)
for t_ in HT:
    hist_refused("timer %s must be positive" % t_, **{t_: 0})
hist_refused("chain time below an update time", chain_ns=1500)
hist_refused("chain time below an update time", chain_ns=999, first_ns=1000)
good_ = hist_text("hybrid", 4, "cross_extent_4k")
hist_refused("does not end with a newline", text=good_[:-1])
hist_refused("unexpected header", text=good_.replace("policy,", "pol,", 1))
hist_refused("wrong column count", text=good_.replace(",1000,2000", "", 1))
hist_refused("expected one row", text=good_ + good_.splitlines()[1] + "\n")
hist_refused("expected one row", text=good_.splitlines()[0] + "\n")
hist_refused("not a plain integer", text=good_.replace(",4000\n", ",4e3\n"))


def hperm(k, trial):
    return (trial * MULT[k]) % 20 + 1


def hist_synth(mut=None, seen=None):
    def execute(name, policy, argv, stage, trial):
        check(name == "native_history_samples.csv" and argv[:2] == ["bench_native_traffic", "history"]
              and len(argv) == 4, "history command shape")
        if seen is not None:
            seen.append((policy, argv[2], argv[3], stage, trial))
        d, w = int(argv[2]), argv[3]
        v = hist_model(policy, d, w)
        ci = HCASES.index((policy, d, w))
        for k, t in enumerate(HT):
            v[t] = 10 ** 9 if stage == "warmup" else (k + 1) * 1000 + ci * 100000 + hperm(k, trial)
        if mut:
            mut(policy, d, w, stage, trial, v)
        return hist_text(policy, d, w, v)
    return execute


seen_ = []
hfiles = report["run_history"]("bench_native_traffic", 20, 1, hist_synth(seen=seen_))
hsum = list(csv.DictReader(io.StringIO(hfiles["native_history.csv"])))
hraw = list(csv.DictReader(io.StringIO(hfiles["native_history_samples.csv"])))
check(list(hfiles) == ["native_history_samples.csv", "native_history.csv"], "history output names")
check(len(seen_) == 24 * 21 and [s[:3] for s in seen_[:21]] == [("fixed", "1", "hot_4k")] * 21
      and seen_[0][3:] == ("warmup", 1) and seen_[1][3:] == ("measured", 1) and seen_[-1][3:] == ("measured", 20),
      "history runs 24 cases of 21 trials in matrix order")
check([(r["policy"], int(r["depth"]), r["workload"]) for r in hsum] == HCASES, "history summary row order")
check(len(hsum) == 24 and len(hraw) == 24 * 21, "history row counts")
STAT_COLS = [p + t for t in HT for p in ("median_", "p95_")]
DERIVED = ["last_transfer_amplification", "cumulative_transfer_amplification", "lineage_storage_per_dataset",
           "branch_vs_tip_get_overhead_bytes", "tip_read_amplification", "mid_read_amplification",
           "origin_read_amplification", "tip_vs_origin_get_ratio", "stored_bytes_vs_fixed", "origin_get_bytes_vs_fixed",
           "tip_get_bytes_vs_fixed", "samples"]
check(list(hsum[0]) == HH[:49] + DERIVED + STAT_COLS and len(STAT_COLS) == 16, "history summary header")
check(list(hraw[0]) == ["stage", "trial"] + HH and not {"first_ns", "median_first_ns"} - set(list(hraw[0]) + list(hsum[0])),
      "history samples header")
check(all(r["stage"] == "warmup" for r in hraw[:1]) and hraw[1]["stage"] == "measured"
      and {int(r["first_ns"]) for r in hraw if r["stage"] == "warmup"} == {10 ** 9}, "history warmups only in samples")
for ci, r in enumerate(hsum):
    p_, d_, w_ = HCASES[ci]
    m_, f_ = hist_model(p_, d_, w_), hist_model("fixed", d_, w_)
    near = lambda name, want: check(abs(float(r[name]) - want) <= 1e-12 * max(1.0, abs(want)), f"history {HCASES[ci]} {name}")
    near("last_transfer_amplification", m_["last_put_bytes"] / 4096)
    near("cumulative_transfer_amplification", m_["total_put_bytes"] / (4096 * d_))
    near("lineage_storage_per_dataset", m_["stored_immutable_bytes"] / DS)
    near("branch_vs_tip_get_overhead_bytes", 80)
    near("tip_read_amplification", m_["tip_get_bytes"] / DS)
    near("mid_read_amplification", m_["mid_get_bytes"] / DS)
    near("origin_read_amplification", m_["origin_get_bytes"] / DS)
    near("tip_vs_origin_get_ratio", m_["tip_get_bytes"] / m_["origin_get_bytes"])
    near("stored_bytes_vs_fixed", m_["stored_immutable_bytes"] / f_["stored_immutable_bytes"])
    near("origin_get_bytes_vs_fixed", m_["origin_get_bytes"] / f_["origin_get_bytes"])
    near("tip_get_bytes_vs_fixed", m_["tip_get_bytes"] / f_["tip_get_bytes"])
    check(r["samples"] == "20", f"history samples {HCASES[ci]}")
    for k, t in enumerate(HT):
        base = (k + 1) * 1000 + ci * 100000
        check(int(r["median_" + t]) == base + 10 and int(r["p95_" + t]) == base + 19, f"history {HCASES[ci]} {t} median and p95")
    check(all(r[c] == str(m_[c]) for c in HH[3:49]), f"history {HCASES[ci]} non-timing fields")
check(float(hsum[0]["stored_bytes_vs_fixed"]) == 1.0 and float(hsum[12]["origin_get_bytes_vs_fixed"]) < 1.0,
      "history fixed baseline ratios")
# Timers are summarised independently: the eight sequences are issued in different orders.
check(len({tuple(hperm(k, t) for t in range(1, 21)) for k in range(8)}) == 8, "history timer sequences differ")


def hist_matrix_refused(msg, mut, measured=2, warmup=1):
    try:
        report["run_history"]("bench_native_traffic", measured, warmup, hist_synth(mut))
        check(False, "history matrix accepted: " + msg)
    except RE as e:
        check(msg in str(e), f"history matrix wrong message: expected {msg!r}, got {str(e)!r}")


def drift(p_, d_, w_, when):
    def mut(p, d, w, stage, trial, v):
        if (p, d, w, stage, trial) == (p_, d_, w_) + when:
            v["tip_get_bytes"] += 1
            v["branch_get_bytes"] += 1
    return mut


hist_matrix_refused("history fixed 4 hot_4k: non-timing fields changed", drift("fixed", 4, "hot_4k", ("measured", 2)))
hist_matrix_refused("history hybrid 64 cross_extent_4k: non-timing fields changed",
                    drift("hybrid", 64, "cross_extent_4k", ("warmup", 1)))
check(report["run_history"]("bench_native_traffic", 1, 0, hist_synth()) is not None, "history single trial passes")


def always(p_, d_, w_, **ov):
    def mut(p, d, w, stage, trial, v):
        if (p, d, w) == (p_, d_, w_):
            v.update(ov)
    return mut


hist_matrix_refused("history fixed depth 1 rolling_4k: differs from hot_4k on the same single edit",
                    always("fixed", 1, "rolling_4k", stored_packs=4, stored_pack_bytes=DS + 4096 * 3,
                           stored_immutable_bytes=hist_model("fixed", 1, "rolling_4k")["stored_immutable_bytes"] + 4096 * 2))
hist_matrix_refused("history hybrid depth 1 cross_extent_4k: differs from hot_4k on the same single edit",
                    always("hybrid", 1, "cross_extent_4k", last_get_calls=23, total_get_calls=23))
hist_matrix_refused("history hybrid 16 hot_4k: origin tree or read differs",
                    always("hybrid", 16, "hot_4k", origin_get_bytes=4256188, mid_get_bytes=4256188 + 100,
                           tip_get_bytes=4268187 + 1, branch_get_bytes=4268187 + 81))
hist_matrix_refused("history fixed 64 cross_extent_4k: origin tree or read differs",
                    always("fixed", 64, "cross_extent_4k", origin_get_calls=2065, mid_get_calls=2067))
hist_matrix_refused("history hybrid 4 rolling_4k: origin tree or read differs", always("hybrid", 4, "rolling_4k", dataset_offset=4096))


def shrink_storage(p_, d_, w_):
    m = hist_model(p_, d_, w_)
    return always(p_, d_, w_, stored_nodes=m["tip_tree_nodes"], stored_node_bytes=m["tip_tree_nodes"] * NODE,
                  stored_pack_bytes=DS, stored_immutable_bytes=DS + m["tip_tree_nodes"] * NODE + m["stored_commit_bytes"])


hist_matrix_refused("history fixed hot_4k: stored_immutable_bytes does not increase with depth",
                    shrink_storage("fixed", 16, "hot_4k"))
hist_matrix_refused("history hybrid cross_extent_4k: stored_immutable_bytes does not increase with depth",
                    shrink_storage("hybrid", 64, "cross_extent_4k"))
hist_matrix_refused("history fixed rolling_4k: reconcile_get_bytes does not increase with depth",
                    always("fixed", 16, "rolling_4k", reconcile_get_bytes=20000))
hist_matrix_refused("history hybrid hot_4k: total_put_bytes does not increase with depth",
                    always("hybrid", 4, "hot_4k", total_put_bytes=600000))
hist_matrix_refused("history hybrid 4 rolling_4k: stored commits",
                    always("hybrid", 4, "rolling_4k", stored_commits=7))
hist_matrix_refused("history hybrid 4 hot_4k: origin tree or read differs from the other cases", always("hybrid", 4, "hot_4k", dataset_offset=4096))
hist_matrix_refused("history fixed 16 rolling_4k: stored commits", always("fixed", 16, "rolling_4k", stored_commits=19))
# A uniform offset change for one policy keeps its origin constant but breaks the cross-policy agreement.
hist_matrix_refused("logical fields differ by policy",
                    lambda p, d, w, stage, trial, v: v.update(dataset_offset=4096) if p == "hybrid" else None)

# 16c. --history through main() with stubbed children.
H_STATE = {"slots": 0, "history": 0, "fail": None}
H_SUMMARY_FILES = ("slot_history_samples.csv", "slot_history.csv", "native_history_samples.csv", "native_history.csv")


def h_fake_slots(discovery, measured, warmup, execute):
    H_STATE["slots"] += 1
    if H_STATE["fail"] == "slots":
        raise p6g["ReportError"]("slot_history: injected failure")
    for k in range(-warmup, measured):
        execute("slot_history_samples.csv", None, [discovery, "slots"], stage="warmup" if k < 0 else "measured",
                trial=k + 1 + (warmup if k < 0 else 0))
    return {"slot_history_samples.csv": "stage,trial\n", "slot_history.csv": "kind\n"}


def h_fake_history(traffic, measured, warmup, execute):
    H_STATE["history"] += 1
    if H_STATE["fail"] == "history":
        raise p6g["ReportError"]("history: injected failure")
    for pol_ in POLICIES6:
        for d_ in HDEPTHS:
            for w_ in HWORK:
                for k in range(-warmup, measured):
                    execute("native_history_samples.csv", pol_, [traffic, "history", str(d_), w_],
                            stage="warmup" if k < 0 else "measured", trial=k + 1 + (warmup if k < 0 else 0))
    return {"native_history_samples.csv": "stage,trial\n", "native_history.csv": "policy\n"}


p6g["run_slot_history"], p6g["run_history"] = h_fake_slots, h_fake_history
M6_STATE["suites"] = m6_matrix(1)
for measured_, warmup_, flags_ in ((1, 0, []), (2, 1, []), (1, 0, ["--m79b"]), (2, 1, ["--m79b"]), (1, 1, ["--sweep", "--history"])):
    flags_ = list(flags_)
    tag = f"{measured_}_{warmup_}_{'_'.join(f.strip('-') for f in flags_) or 'alone'}"
    if "--history" not in flags_:
        flags_.append("--history")
    M6_STATE["suites"] = m6_matrix(measured_)
    H_STATE.update(slots=0, history=0, fail=None)
    d = fake_build("history_stub_" + tag)
    o = os.path.join(scratch, "history_out_" + tag)
    code = p6["main"](["--build-dir", d, "--output", o, *flags_, "--measured", str(measured_), "--warmup", str(warmup_)])
    check(code == 0 and H_STATE["slots"] == 1 and H_STATE["history"] == 1, "stub history run exits 0 for " + tag)
    if code:
        continue
    m = json.load(open(os.path.join(o, "manifest.json")))
    pr, v = m["parameters"], m["validation"]
    check(m["milestone"] == "M7.9c" and pr["history"] is True and pr["history_depths"] == list(HDEPTHS)
          and pr["history_workloads"] == list(HWORK) and pr["slot_step_depths"] == [0, 1, 4, 16, 64, 100]
          and pr["slot_chain_depths"] == [1, 4, 8, 16], "history manifest milestone and parameters " + tag)
    combined = "--m79b" in flags_
    csvs = sorted(n for n in os.listdir(o) if n.endswith(".csv"))
    check(len(csvs) == (22 if combined else 11 + (2 if "--sweep" in flags_ else 0)) and set(H_SUMMARY_FILES) <= set(csvs)
          and set(m["files"]) == set(csvs) and all(len(x["sha256"]) == 64 for x in m["files"].values()),
          f"history csv files digested ({len(csvs)}) " + tag)
    if combined:
        check(pr.get("m79b") is True and all(pr[s] is True for s in M6_SUITES) and "m79b_summary.csv" in m["files"],
              "m79b parameters survive --history " + tag)
        check(len(m["commands"]) == 7 + 194 * (measured_ + warmup_) + 25 * (measured_ + warmup_), "combined command count " + tag)
    elif flags_ == ["--history"]:
        check(len(m["commands"]) == 7 + (1 + 24) * (measured_ + warmup_), "history command count " + tag)
        check(sum(c["output"] == "slot_history_samples.csv" for c in m["commands"]) == measured_ + warmup_
              and all(c["env"] == {} and c["argv"] == ["bench_s3_discovery", "slots"]
                      for c in m["commands"] if c["output"] == "slot_history_samples.csv"), "slot commands " + tag)
        check(all(c["env"] == {"OBJSTORE_TEST_MAP": c["env"]["OBJSTORE_TEST_MAP"]} and c["argv"][:2] == ["bench_native_traffic", "history"]
                  for c in m["commands"] if c["output"] == "native_history_samples.csv"), "history commands " + tag)
    if measured_ + warmup_ >= 2:
        check("non-timing repeat stability" in v and "single-trial schema checks" not in v, "history multi-trial wording " + tag)
    elif combined:
        check("repeat stability" not in v and "single-trial" in v, "history single-trial wording with --m79b: " + v)
    else:
        check("repeat stability" not in v and "single-trial schema checks" in v, "history single-trial wording: " + v)
    check("slot publication" in v and "history tree bounds" in v and secret not in json.dumps(m), "history validation wording " + tag)
# Without --history, neither runner is called and the milestone stays as before.
H_STATE.update(slots=0, history=0, fail=None)
d = fake_build("history_stub_off")
o = os.path.join(scratch, "history_out_off")
M6_STATE["suites"] = m6_matrix(1)
check(p6["main"](["--build-dir", d, "--output", o, "--m79b", "--measured", "1", "--warmup", "0"]) == 0
      and H_STATE["slots"] == H_STATE["history"] == 0
      and json.load(open(os.path.join(o, "manifest.json")))["milestone"] == "M7.9b.6"
      and "history" not in json.load(open(os.path.join(o, "manifest.json")))["parameters"]
      and not any("history" in n for n in os.listdir(o)), "no history output without --history")
# A failed history validation leaves no manifest and no csv.
for which_ in ("slots", "history"):
    H_STATE.update(slots=0, history=0, fail=which_)
    d = fake_build("history_stub_fail_" + which_)
    o = os.path.join(scratch, "history_out_fail_" + which_)
    check(p6["main"](["--build-dir", d, "--output", o, "--history", "--measured", "1", "--warmup", "0"]) == 1
          and not os.path.exists(os.path.join(o, "manifest.json"))
          and not [n for n in os.listdir(o) if n.endswith(".csv")], "failed history validation leaves no manifest or csv: " + which_)
H_STATE["fail"] = None

# 16d. Real binaries, one run each, then the native CLI refusals.
t0 = time.monotonic()
discovery = os.path.join(build, "bench_s3_discovery")
p = subprocess.run([discovery, "slots"], capture_output=True, text=True, timeout=120, cwd=scratch,
                   env={"PATH": os.environ.get("PATH", ""), "LC_ALL": "C"})
check(p.returncode == 0 and p.stderr == "", "real discovery slots exits 0 quietly: " + p.stderr)
try:
    check(len(report["validate_slot_history"](p.stdout)) == 22, "real slot history output validates")
except RE as e:
    check(False, "real slot history output validates: " + str(e))
p = subprocess.run([traffic, "history", "4", "cross_extent_4k"], capture_output=True, text=True, timeout=120, cwd=scratch,
                   env={"PATH": os.environ.get("PATH", ""), "LC_ALL": "C", "OBJSTORE_TEST_MAP": "hybrid"})
check(p.returncode == 0 and p.stderr == "", "real native history exits 0 quietly: " + p.stderr)
try:
    hr_ = report["validate_history"](p.stdout, "hybrid", 4, "cross_extent_4k")
    check(hr_["stored_commits"] == 6 and hr_["touched_extents"] == 3 and hr_["tip_native_extents"] == 0
          and hr_["reconcile_get_calls"] == 7, "real native history values")
except RE as e:
    check(False, "real native history output validates: " + str(e))
for bad_args in (["bad"], ["slots", "extra"], [""], ["SLOTS"]):
    p = subprocess.run([discovery, *bad_args], capture_output=True, text=True, timeout=60, cwd=scratch)
    check(p.returncode == 2 and p.stdout == "", "discovery refuses " + repr(bad_args))
for bad_args in ([], ["4"], ["2", "hot_4k"], ["65", "hot_4k"], ["4", "bad"], ["4", "HOT_4K"], ["4", "hot_4k", "extra"],
                 ["0", "hot_4k"], ["", ""]):
    p = subprocess.run([traffic, "history", *bad_args], capture_output=True, text=True, timeout=60, cwd=scratch)
    check(p.returncode == 2 and p.stdout == "", "native history refuses " + repr(bad_args))
for policy_value in ("other", ""):
    p = subprocess.run([traffic, "history", "4", "hot_4k"], capture_output=True, text=True, timeout=60, cwd=scratch,
                       env=dict(os.environ, OBJSTORE_TEST_MAP=policy_value))
    check(p.returncode == 2 and p.stdout == "", "native history refuses map policy " + repr(policy_value))
print("real history binary checks: %.1f s" % (time.monotonic() - t0))


if failures:
    sys.exit(1)
print("offline_report: all checks passed")
