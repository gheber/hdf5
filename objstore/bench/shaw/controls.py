#!/usr/bin/env python3
"""Local h5py reference controls for the six D. E. Shaw style workloads.

Backends compared on one edit trace per case:
  inplace  - ordinary HDF5 file edited in place (no history)
  copies   - whole-file copy of the file after every durable close (history)
Model     - numpy arrays held in memory; the independent oracle for every check.

No versioned_hdf5, no network, no C++.  See README.md.
"""
import argparse, hashlib, json, os, platform, random, resource, shutil
import statistics, subprocess, sys, time
from pathlib import Path

import h5py
import numpy as np

SEED = 17
HERE = Path(__file__).resolve()


def default_out():
    for p in HERE.parents:
        if p.name == "worktrees":
            return p.parent / "build/objstore/release/shaw-002846-controls"
    return Path("build/objstore/release/shaw-002846-controls").resolve()


# ---------------------------------------------------------------- helpers
def rng_for(*key):
    return np.random.default_rng([SEED, *key])


def lsha(a):
    h = hashlib.sha256()
    h.update(f"{a.shape}{a.dtype}".encode())
    h.update(np.ascontiguousarray(a).tobytes())
    return h.hexdigest()


def fsha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def fsync(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def snap(src, dst):
    shutil.copyfile(src, dst)
    fsync(dst)
    return os.path.getsize(dst)


def stats(xs):
    if not xs:
        return None
    xs = sorted(xs)
    return {"n": len(xs), "median": statistics.median(xs),
            "p95": xs[min(len(xs) - 1, int(0.95 * len(xs)))],
            "max": xs[-1], "total": sum(xs)}


def free_guard(path, need):
    free = shutil.disk_usage(path).free
    if free < need + (10 << 30):
        raise SystemExit(f"refusing: need {need} B + 10 GiB margin, free {free}")


def check_equal(path, model, label, fails):
    """Reopen read-only, compare every dataset to the numpy model."""
    with h5py.File(path, "r") as f:
        if set(f.keys()) != set(model):
            fails.append(f"{label}: dataset names {sorted(f.keys())}")
            return
        for k, m in model.items():
            d = f[k][...]
            if d.shape != m.shape or not np.array_equal(d, m):
                fails.append(f"{label}: {k} mismatch shape {d.shape} vs {m.shape}")


def versions_info():
    return {"h5py": h5py.__version__, "numpy": np.__version__,
            "hdf5": h5py.version.hdf5_version, "python": platform.python_version(),
            "machine": platform.machine(), "cpus": os.cpu_count(),
            "platform": platform.platform(), "versioned_hdf5": None}


def meta(**kw):
    return {"seed": SEED, "compression": "off", "cache_state": "warm OS page cache, no drop",
            "durability": "h5py close + fsync(file); copies fsync'd", **kw}


# ---------------------------------------------------------------- history builders
# Each builder returns dict(snaps, models, times, fails, ...). Edit traces are
# generated completely before any timing starts.
def build_append(wd, versions=99):
    wd.mkdir(parents=True, exist_ok=True)
    live = wd / "live.h5"
    fails, t_edit, t_copy, sizes, models, snaps = [], [], [], [], [], []
    m = np.zeros((1, 10, 2), np.int64)
    trace = [i for i in range(1, versions + 1)]  # value assigned at step i
    trace_digest = hashlib.sha256(str(trace).encode()).hexdigest()
    t_init = time.perf_counter()
    with h5py.File(live, "w") as f:
        f.create_dataset("data", data=m, chunks=(600, 2, 4), maxshape=(None,) * 3, dtype="i8")
    fsync(live)
    init_s = time.perf_counter() - t_init
    p = wd / "v000.h5"
    sizes.append(snap(live, p)); snaps.append(p); models.append({"data": m.copy()})
    for i in trace:
        t0 = time.perf_counter()
        with h5py.File(live, "r+") as f:
            d = f["data"]
            d.resize((1, 10 * (i + 1), 2))
            d[:, -10:, :] = i
        fsync(live)
        t_edit.append(time.perf_counter() - t0)
        m = np.concatenate([m, np.full((1, 10, 2), i, np.int64)], axis=1)
        check_equal(live, {"data": m}, f"append v{i}", fails)
        p = wd / f"v{i:03d}.h5"
        t0 = time.perf_counter()
        sizes.append(snap(live, p)); snaps.append(p)
        t_copy.append(time.perf_counter() - t0)
        models.append({"data": m.copy()})
    if m.shape != (1, 1000, 2) and versions == 99:
        fails.append(f"final shape {m.shape}")
    # earlier tails survive in every snapshot
    for v, (p, mod) in enumerate(zip(snaps, models)):
        check_equal(p, mod, f"append snapshot {v}", fails)
    return dict(snaps=snaps, models=models, fails=fails, trace_digest=trace_digest,
                init_s=init_s, edit_close_s=stats(t_edit), copy_s=stats(t_copy),
                inplace_bytes=os.path.getsize(live), copies_bytes=sum(sizes), sizes=sizes)


def corr_trace(rng, n0, k, versions, mode, variable, add=0):
    """List of per-version ops: (kind, positions, values[3, k]). Positions refer
    to the array length AFTER the structural change of that version."""
    ops, n = [], n0
    for v in range(versions):
        grow = shrink = 0
        if variable:
            c = v % 3
            grow, shrink = (10 if c == 1 else 0), (10 if c == 2 else 0)
        if add:
            grow = add
        n = n + grow - shrink
        kk = min(k, n)
        if mode == "recent":
            w = 1.0 / (np.arange(n) + 1.0); w /= w.sum()
            rank = rng.choice(n, kk, replace=False, p=w)
            pos = n - 1 - rank
        else:
            pos = rng.choice(n, kk, replace=False)
        ops.append((grow, shrink, pos, rng.random((3, kk)), rng.random((3, max(grow, 0)))))
    return ops


def build_corrections(wd, k, mode, versions=100, variable=False, n0=5000, add=0):
    wd.mkdir(parents=True, exist_ok=True)
    live = wd / "live.h5"
    rng = rng_for(2, k, 0 if mode == "recent" else 1, int(variable), add)
    init = rng.random((3, n0))
    ops = corr_trace(rng, n0, k, versions, mode, variable, add)
    dg = hashlib.sha256(init.tobytes())
    for g, s, pos, val, nv in ops:
        dg.update(np.array([g, s]).tobytes() + pos.tobytes() + val.tobytes() + nv.tobytes())
    names = ["x", "y", "value"]
    fails, t_edit, t_copy, sizes, snaps, models, touched = [], [], [], [], [], [], []
    mod = {nm: init[i].copy() for i, nm in enumerate(names)}
    t0 = time.perf_counter()
    with h5py.File(live, "w") as f:
        for nm in names:
            f.create_dataset(nm, data=mod[nm], chunks=(1000,), maxshape=(None,))
    fsync(live)
    init_s = time.perf_counter() - t0
    p = wd / "v000.h5"
    sizes.append(snap(live, p)); snaps.append(p); models.append({a: b.copy() for a, b in mod.items()})
    for v, (g, s, pos, val, nv) in enumerate(ops, 1):
        t0 = time.perf_counter()
        with h5py.File(live, "r+") as f:
            for i, nm in enumerate(names):
                d = f[nm]
                n_old = d.shape[0]
                if g or s:
                    d.resize((n_old + g - s,))
                if g:
                    d[n_old:] = nv[i]
                order = np.sort(pos)  # h5py fancy index needs increasing order
                d[order.tolist()] = val[i][np.argsort(pos)]
        fsync(live)
        t_edit.append(time.perf_counter() - t0)
        for i, nm in enumerate(names):
            a = mod[nm]
            if s:
                a = a[:-s]
            if g:
                a = np.concatenate([a, nv[i]])
            a = a.copy(); a[pos] = val[i]; mod[nm] = a
        touched.append(len({int(x) // 1000 for x in pos}))
        check_equal(live, mod, f"corr v{v}", fails)
        p = wd / f"v{v:03d}.h5"
        t0 = time.perf_counter()
        sizes.append(snap(live, p)); snaps.append(p)
        t_copy.append(time.perf_counter() - t0)
        models.append({a: b.copy() for a, b in mod.items()})
    for v, (p, mm) in enumerate(zip(snaps, models)):
        check_equal(p, mm, f"corr snapshot {v}", fails)
    return dict(snaps=snaps, models=models, fails=fails, trace_digest=dg.hexdigest(),
                init_s=init_s, edit_close_s=stats(t_edit), copy_s=stats(t_copy),
                inplace_bytes=os.path.getsize(live), copies_bytes=sum(sizes), sizes=sizes,
                distinct_chunks_touched_per_version=stats([float(x) for x in touched]),
                chunk_len=1000)


def probe(snaps, models, rng, what):
    """Historical reads: latest, first, middle, seeded random version; each reads one
    value, a slice crossing a chunk boundary, and the whole array. Warm cache."""
    n = len(snaps)
    sel = [("latest", n - 1), ("first", 0), ("middle", n // 2), ("random", int(rng.integers(0, n)))]
    rows, fails = [], []
    for label, v in sel:
        mod = models[v]
        row = {"which": label, "version": v}
        with h5py.File(snaps[v], "r") as f:
            for nm, m in mod.items():
                d = f[nm]
                ch = d.chunks
                idx = tuple(int(rng.integers(0, s)) for s in m.shape)
                t0 = time.perf_counter(); x = d[idx]; t1 = time.perf_counter()
                sl = None
                for ax, (c, s) in enumerate(zip(ch, m.shape)):
                    if c < s:  # boundary at c (<s)
                        sl = [slice(None)] * m.ndim
                        sl[ax] = slice(max(0, c - 2), min(s, c + 2)); sl = tuple(sl); break
                if sl is None:
                    sl = (slice(None),) * m.ndim
                    row.setdefault("no_boundary", []).append(nm)
                t2 = time.perf_counter(); y = d[sl]; t3 = time.perf_counter()
                z = d[...]; t4 = time.perf_counter()
                ok = (x == m[idx]) and np.array_equal(y, m[sl]) and np.array_equal(z, m)
                if not ok:
                    fails.append(f"{what} probe v{v} {nm} mismatch")
                row.setdefault("datasets", {})[nm] = {
                    "value_s": t1 - t0, "slice_s": t3 - t2, "full_s": t4 - t3,
                    "slice": str(sl), "ok": bool(ok)}
        rows.append(row)
    return rows, fails


# ---------------------------------------------------------------- workloads
def wl1(a, out):
    wd = out / "work" / "wl1"
    h = build_append(wd, versions=99)
    res = dict(workload=1, name="repeated reopen, 99 appends", meta=meta(
        shape_start=[1, 10, 2], chunks=[600, 2, 4], dtype="int64", fill="0 (default)"),
        **{k: h[k] for k in ("trace_digest", "init_s", "edit_close_s", "copy_s",
                              "inplace_bytes", "copies_bytes")},
        versions=len(h["snaps"]), final_shape=list(h["models"][-1]["data"].shape), fails=h["fails"])
    # Separate sub-case: grow (2,15220,2)->(3,15222,2), no assignments, verify fill.
    res["resize_only_subcase"] = "see workload 5 (same geometry)"
    cleanup(wd, a)
    return res


def wl2(a, out):
    cases, allfails = [], []
    plan = [(10, "recent", False), (1000, "recent", False)]
    if a.extras:
        plan += [(10, "uniform", False), (1000, "uniform", False),
                 (10, "recent", True), (1000, "recent", True)]
    for k, mode, var in plan:
        wd = out / "work" / f"wl2-{mode}-{k}{'-var' if var else ''}"
        h = build_corrections(wd, k, mode, a.versions2, var)
        c = dict(k=k, mode=mode, variable=var, versions=a.versions2, fails=h["fails"],
                 **{x: h[x] for x in ("trace_digest", "init_s", "edit_close_s", "copy_s",
                                       "inplace_bytes", "copies_bytes",
                                       "distinct_chunks_touched_per_version")})
        c["copies_bytes_per_changed_logical_byte"] = (
            (h["copies_bytes"] - h["sizes"][0]) / (a.versions2 * k * 3 * 8))
        cases.append(c); allfails += h["fails"]
        cleanup(wd, a)
    return dict(workload=2, name="recent-biased corrections", cases=cases, fails=allfails,
                meta=meta(arrays=3, entries=5000, dtype="float64", chunks=[1000], note=
                          "chunk len 1000 is a control choice; distinct chunks touched tracked"))


def wl3(a, out):
    shape, ch = (2, 15220, 2), (600, 2, 4)
    free_guard(out, 2 * 146_000_000 * (a.versions3 + 2))
    cases, allfails = [], []
    for mode in ("sparse30", "full"):
        wd = out / "work" / f"wl3-{mode}"; wd.mkdir(parents=True, exist_ok=True)
        live = wd / "live.h5"
        rng = rng_for(3, 0)
        base = rng.random(shape, dtype=np.float32)
        edits = []
        for v in range(a.versions3):
            cols = np.sort(rng.choice(shape[1], 30, replace=False)) if mode == "sparse30" \
                else np.arange(shape[1])
            edits.append((cols, rng.random((2, len(cols), 2), dtype=np.float32)))
        dg = hashlib.sha256(base.tobytes())
        for c_, v_ in edits:
            dg.update(c_.tobytes() + v_.tobytes())
        fails, t_edit, t_copy, snaps, sizes, models = [], [], [], [], [], []
        t0 = time.perf_counter()
        with h5py.File(live, "w") as f:
            f.create_dataset("data", data=base, chunks=ch, maxshape=(None,) * 3)
        fsync(live); init_s = time.perf_counter() - t0
        p = wd / "v000.h5"; sizes.append(snap(live, p)); snaps.append(p)
        m = base.copy(); models.append({"data": m.copy()})
        for v, (cols, vals) in enumerate(edits, 1):
            t0 = time.perf_counter()
            with h5py.File(live, "r+") as f:
                d = f["data"]
                if mode == "full":
                    d[...] = vals
                else:
                    for j, c in enumerate(cols.tolist()):  # sorted distinct columns
                        d[:, c, :] = vals[:, j, :]
            fsync(live); t_edit.append(time.perf_counter() - t0)
            m = m.copy(); m[:, cols, :] = vals
            check_equal(live, {"data": m}, f"wl3 {mode} v{v}", fails)
            p = wd / f"v{v:03d}.h5"
            t0 = time.perf_counter(); sizes.append(snap(live, p)); snaps.append(p)
            t_copy.append(time.perf_counter() - t0); models.append({"data": m.copy()})
        for v, (p, mm) in enumerate(zip(snaps, models)):
            check_equal(p, mm, f"wl3 {mode} snapshot {v}", fails)
        n_changed = 30 * 4 * 4 if mode == "sparse30" else int(np.prod(shape)) * 4
        cases.append(dict(mode=mode, edits_logical_elems=n_changed // 4, versions=a.versions3,
                          trace_digest=dg.hexdigest(), init_s=init_s,
                          edit_close_s=stats(t_edit), copy_s=stats(t_copy),
                          file_bytes_initial=sizes[0], inplace_bytes=os.path.getsize(live),
                          copies_bytes=sum(sizes),
                          copies_added_bytes_per_changed_logical_byte=
                          (sum(sizes) - sizes[0]) / (a.versions3 * n_changed),
                          fails=fails))
        allfails += fails
        cleanup(wd, a)
    return dict(workload=3, name="30 scattered columns vs full replacement", cases=cases,
                fails=allfails, meta=meta(shape=list(shape), chunks=list(ch), dtype="float32",
                note=f"{a.versions3} edit versions (upstream-scale 200 needs ~29 GB of copies per mode: "
                     "use --versions3 only with disk space); h5py writes one slice per column; "
                     "fallback point is not applicable to a plain file."))


def wl4(a, out):
    res = {"workload": 4, "name": "historical reads", "traces": [], "fails": []}
    wd = out / "work" / "wl4"
    for name, build in (("append99", lambda w: build_append(w, 99)),
                        ("corrections10x100", lambda w: build_corrections(w, 10, "recent", 100))):
        h = build(wd / name)
        rows, fails = probe(h["snaps"], h["models"], rng_for(4, len(name)), name)
        res["traces"].append({"trace": name, "versions": len(h["snaps"]), "probes": rows,
                              "fails": h["fails"] + fails})
        res["fails"] += h["fails"] + fails
        cleanup(wd / name, a)
    res["meta"] = meta(note="reads on whole-file snapshots (warm cache); in-place control has only 'latest'")
    return res


def wl5(a, out):
    wd = out / "work" / "wl5"; wd.mkdir(parents=True, exist_ok=True)
    cases, allfails = [], []
    for fill in (0, -7):
        live = wd / f"live{fill}.h5"
        rng = rng_for(5, abs(fill))
        base = rng.integers(1, 1000, (2, 15220, 2), dtype=np.int32)
        fails, stages, snaps, models = [], [], [], []
        with h5py.File(live, "w") as f:
            f.create_dataset("data", data=base, chunks=(300, 100, 2), maxshape=(None,) * 3,
                             fillvalue=fill, dtype="i4")
        fsync(live)
        m = base.copy()

        def stage(name, newshape):
            nonlocal m
            t0 = time.perf_counter()
            with h5py.File(live, "r+") as f:
                f["data"].resize(newshape)
            fsync(live); dt = time.perf_counter() - t0
            new = np.full(newshape, fill, np.int32)
            sl = tuple(slice(0, min(a_, b_)) for a_, b_ in zip(m.shape, newshape))
            new[sl] = m[sl]  # model: survivors keep data, everything else is fill
            m = new
            p = wd / f"{fill}-{name}.h5"
            sz = snap(live, p); snaps.append(p); models.append({"data": m.copy()})
            check_equal(live, {"data": m}, f"wl5 fill{fill} {name}", fails)
            stages.append({"stage": name, "shape": list(newshape), "resize_s": dt,
                           "file_bytes": sz, "logical_sha": lsha(m)})
        models.append({"data": m.copy()}); p0 = wd / f"{fill}-v0.h5"; snap(live, p0); snaps.append(p0)
        stage("grow", (3, 15222, 2))
        stage("shrink", (1, 15000, 2))
        stage("regrow", (3, 15222, 2))
        # hidden-bytes check: regrown region must be exactly fill (not old data)
        with h5py.File(live, "r") as f:
            d = f["data"][...]
        if not (d[1:, :, :] == fill).all() or not (d[:, 15000:, :] == fill).all():
            fails.append(f"fill {fill}: resurrected data after regrow")
        for v, (p, mm) in enumerate(zip(snaps, models)):
            check_equal(p, mm, f"wl5 fill{fill} snapshot {v}", fails)
        cases.append(dict(fill=fill, stages=stages, fails=fails)); allfails += fails
    cleanup(wd, a)
    return dict(workload=5, name="resize-only fill, shrink and regrowth", cases=cases, fails=allfails,
                meta=meta(shape="(2,15220,2)->(3,15222,2)->(1,15000,2)->(3,15222,2)",
                          chunks=[300, 100, 2], dtype="int32", fills=[0, -7],
                          note="partial final chunks on axis 1 (15222 % 100) and axis 0 (chunk 300 > shape)"))


def wl6(a, out):
    wd = out / "work" / "wl6"; wd.mkdir(parents=True, exist_ok=True)
    rng = rng_for(6, 0)
    shape = (2, 15220, 2)
    A = rng.random(shape, dtype=np.float32)
    fails, rows = [], []

    def mk(path, arr):
        with h5py.File(path, "w") as f:
            f.create_dataset("data", data=arr, chunks=(300, 100, 2), maxshape=(None,) * 3)
        fsync(path)

    def edit(src, dst, seedkey):
        r = rng_for(6, seedkey)
        cols = np.sort(r.choice(shape[1], 30, replace=False)); vals = r.random((2, 30, 2), dtype=np.float32)
        snap(src, dst)
        with h5py.File(dst, "r+") as f:
            for j, c in enumerate(cols.tolist()):
                f["data"][:, c, :] = vals[:, j, :]
        fsync(dst)
        with h5py.File(src, "r") as f:
            m = f["data"][...]
        m[:, cols, :] = vals
        return m

    def rec(name, path, model, parent=None):
        check_equal(path, {"data": model}, name, fails)
        sz = os.path.getsize(path); fs = fsha(path)
        rows.append({"version": name, "bytes": sz, "file_sha": fs, "logical_sha": lsha(model),
                     "added_bytes": sz, "parent": parent})
        return fs

    pa = wd / "A.h5"; mk(pa, A); fa = rec("A", pa, A)
    pb = wd / "B.h5"; B = edit(pa, pb, 1); rec("B", pb, B, "A")
    # unchanged: open read-write, change nothing, close; then whole-file copy
    pu = wd / "U.h5"; snap(pb, pu)
    with h5py.File(pu, "r+") as f:
        pass
    fsync(pu)
    fu = rec("unchanged(B)", pu, B, "B")
    rows[-1]["file_sha_equals_parent"] = (fu == rows[1]["file_sha"])
    rows[-1]["new_version_created"] = True  # a whole-file copy always makes a new file
    # restore A after A, B
    pr = wd / "R.h5"; snap(pa, pr); fr = rec("restoreA", pr, A, "A")
    rows[-1]["file_sha_equals_A"] = (fr == fa)
    if fr != fa: fails.append("restore A not byte-equal")
    # independent fork from A
    px = wd / "forkX.h5"; X = edit(pa, px, 2); rec("forkX", px, X, "A")
    py = wd / "forkY.h5"; Y = edit(pa, py, 3); rec("forkY", py, Y, "A")
    if lsha(X) == lsha(Y): fails.append("forks identical")
    check_equal(pa, {"data": A}, "A after forks", fails)
    check_equal(pb, {"data": B}, "B after forks", fails)
    if fsha(pa) != fa: fails.append("A bytes changed")
    total = sum(r["added_bytes"] for r in rows)
    cleanup(wd, a)
    return dict(workload=6, name="unchanged, restore A, independent fork (whole-file copies)",
                versions=rows, total_retained_bytes=total, fails=fails,
                meta=meta(shape=list(shape), chunks=[300, 100, 2], dtype="float32",
                          note="every version costs a full file; no page-level sharing"))


def cleanup(path, a):
    if not a.keep:
        shutil.rmtree(path, ignore_errors=True)


WL = {1: wl1, 2: wl2, 3: wl3, 4: wl4, 5: wl5, 6: wl6}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=Path, default=default_out())
    ap.add_argument("--only", type=int, choices=range(1, 7))
    ap.add_argument("--versions2", type=int, default=100)
    ap.add_argument("--versions3", type=int, default=3, help="edit versions per mode (file is ~146 MB per copy)")
    ap.add_argument("--extras", action="store_true", help="wl2: add uniform and variable-size runs")
    ap.add_argument("--keep", action="store_true", help="keep per-version snapshot files")
    a = ap.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    if a.only is None:  # priority order, one process per workload (clean peak RSS)
        bad = 0
        for n in range(1, 7):
            cmd = [sys.executable, str(HERE), "--only", str(n), "--out", str(a.out),
                   "--versions2", str(a.versions2), "--versions3", str(a.versions3)]
            cmd += (["--extras"] if a.extras else []) + (["--keep"] if a.keep else [])
            bad += subprocess.call(cmd) != 0
        sumr = []
        for n in range(1, 7):
            pth = a.out / f"report-wl{n}.json"
            if pth.exists():
                r = json.loads(pth.read_text())
                sumr.append(f"wl{n} {r['name']}: fails={len(r['fails'])} wall={r['wall_s']:.1f}s "
                            f"peak_rss_mb={r['peak_rss_mb']:.0f}")
            else:
                sumr.append(f"wl{n}: NO REPORT")
        (a.out / "summary.txt").write_text("\n".join(sumr) + "\n")
        print("\n".join(sumr))
        sys.exit(1 if bad else 0)
    t0 = time.perf_counter()
    r = WL[a.only](a, a.out)
    r.update(wall_s=time.perf_counter() - t0, versions_info=versions_info(),
             peak_rss_mb=resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1024,
             args={k: str(v) for k, v in vars(a).items()})
    (a.out / f"report-wl{a.only}.json").write_text(json.dumps(r, indent=1, default=str))
    print(f"wl{a.only}: fails={len(r['fails'])} wall={r['wall_s']:.1f}s")
    for f in r["fails"][:10]:
        print("  FAIL", f)
    sys.exit(1 if r["fails"] else 0)


if __name__ == "__main__":
    main()
