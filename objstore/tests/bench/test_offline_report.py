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

if failures:
    sys.exit(1)
print("offline_report: all checks passed")
