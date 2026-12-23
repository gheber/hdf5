#!/usr/bin/env python3
"""End-to-end regression for bench/offline_report.py. Usage: test_offline_report.py RUNNER BUILD_DIR SCRATCH

Runs the real runner once on the real build (smallest trial counts), then checks the refusals on
fake build directories whose executables are stubs. Nothing here touches a network.
"""
import json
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

if failures:
    sys.exit(1)
print("offline_report: all checks passed")
