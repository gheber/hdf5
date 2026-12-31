#!/usr/bin/env python3
"""Run all six Shaw workloads: native (append binary) and Python controls (controls.py).

Normally started by the `shaw_bench` CMake target (OBJSTORE_BUILD_SHAW_BENCH=ON). Every run
writes into a new directory under --out-root; nothing from an earlier run is reused. Exit status
is nonzero when any step fails, crashes or leaves no report.
"""
import argparse, subprocess, sys, tempfile, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
# (workload numbers of versioned-qualification.md, append case name)
NATIVE = [("1, 4 history", "both"), ("2, 4 history", "recent10"), ("2", "recent1000"), ("3", "sparse30"),
          ("3", "full"), ("5", "regrow"), ("6", "reuse")]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--native", type=Path, help="path to the shaw_append executable")
    ap.add_argument("--out-root", type=Path, required=True, help="parent of the fresh run directory")
    ap.add_argument("--only", choices=["native", "controls"], help="run only one side")
    ap.add_argument("--keep", action="store_true", help="pass --keep to both runners")
    a = ap.parse_args()
    if a.only != "controls" and not (a.native and a.native.is_file()):
        sys.exit("run.py: --native must name the built shaw_append executable")
    a.out_root.mkdir(parents=True, exist_ok=True)
    run = Path(tempfile.mkdtemp(prefix="run.", dir=a.out_root))
    print(f"shaw: output in {run}", flush=True)
    results = []

    def step(name, cmd):
        t0 = time.perf_counter()
        rc = subprocess.call(cmd)
        results.append((name, rc == 0, f"rc={rc}", time.perf_counter() - t0))

    if a.only != "controls":
        nat = run / "native"
        nat.mkdir()
        for wl, case in NATIVE:
            step(f"native:{case} (wl {wl})",
                 [str(a.native), f"--case={case}", f"--out={nat}"] + (["--keep"] if a.keep else []))
            if results[-1][1] and not list(nat.glob(f"report-{'append' if case == 'both' else case}*.jsonl")):
                results[-1] = (results[-1][0], False, results[-1][2] + " no report", results[-1][3])
    if a.only != "native":
        step("controls:all (wl 1-6)",
             [sys.executable, "-B", str(HERE / "controls.py"), "--out", str(run / "controls")]
             + (["--keep"] if a.keep else []))
        if not (run / "controls" / "summary.txt").exists():
            results[-1] = (results[-1][0], False, results[-1][2] + " no summary.txt", results[-1][3])
    print("\nshaw summary")
    for name, ok, why, secs in results:
        print(f"  {'ok  ' if ok else 'FAIL'} {name} {why} {secs:.1f}s")
    bad = [r for r in results if not r[1]]
    print(f"shaw: {len(results) - len(bad)}/{len(results)} steps passed; output {run}")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
