#!/usr/bin/env python3
"""M7.9a.5: one offline command that runs the M7.9a benchmarks and records a validated report.

Runs only bench_s3_discovery (IPv4 loopback emulator) and bench_native_traffic (local store) from an
existing build directory: csv, amplification and trials for the fixed and hybrid map policies. It has
no endpoint or credential input and passes the children a minimal environment. See
docs/history/m79a-report.md, docs/history/m79b-modification.md, docs/history/m79b-locality.md, docs/history/m79b-scaling.md, docs/history/m79b-layout.md, docs/history/m79b-reads.md, docs/history/m79b-workloads.md and docs/history/m79c-history.md.
"""
import argparse
import csv
import hashlib
import io
import json
import os
import platform
import subprocess
import sys
import time

SCHEMA = 1
POLICIES = ("fixed", "hybrid")
MAX_MEASURED, MAX_WARMUP = 100, 20
TIMEOUT_S = 900

# These mirror the fixed workload of the benchmarks (docs/history/m79a-*.md). The benchmarks check the same
# values themselves; checking them again here catches a truncated or edited output file.
REF_SIZE, MARKER, MISS = 80, 5, 37
SLOT_CASES = (0, 1, 10, 100)
DISCOVERY_HEADER = ["slots", "operation", "selected_slot", "get", "head", "put", "request_body_bytes",
                    "response_body_bytes", "elapsed_ns"]
CSV_HEADER = ["run", "kind", "phase", "name", "calls", "bytes", "stored_bytes", "elapsed_ns"]
AMP_HEADER = ["policy", "scope", "direction", "logical_calls", "logical_bytes", "get_calls", "get_bytes",
              "put_calls", "put_bytes", "stat_calls", "created_immutable_bytes", "byte_amplification"]
TRIAL_HEADER = ["run", "phase", "samples", "min_ns", "median_ns", "p95_ns", "max_ns"]
RUN_NAME = "native_read_update"
READ_SUFFIXES = ("begin", "open", "full", "slab", "close", "release")
UPDATE_STEPS = ("begin", "open", "write", "close", "decide", "publish", "release")
PHASES = (["pin"] + ["base_" + s for s in READ_SUFFIXES] + ["update_" + s for s in UPDATE_STEPS] +
          ["new_" + s for s in READ_SUFFIXES] + ["old_" + s for s in READ_SUFFIXES] + ["end"])
DATASET_BYTES, SLAB_BYTES, WRITE_BYTES = 262144, 4096, 4096
SCOPES = ("base_full", "base_slab", "update", "new_full", "new_slab", "old_full", "old_slab")
LIVE_SWITCHES = ("OBJSTORE_LIVE_S3_READ", "OBJSTORE_LIVE_S3_SMOKE", "OBJSTORE_LIVE_S3_BENCH")
LIVE_BINARIES = ("test_store_s3_live_read", "test_store_s3_live_smoke", "bench_s3_live")


class ReportError(Exception):
    pass


def need(cond, message):
    if not cond:
        raise ReportError(message)


def rows_of(text, header, what):
    need(text.endswith("\n"), what + ": output does not end with a newline")
    rows = list(csv.reader(io.StringIO(text)))
    need(rows and rows[0] == header, what + ": unexpected header")
    for r in rows[1:]:
        need(len(r) == len(header), what + ": wrong column count in row " + repr(r))
    return rows[1:]


def integer(text, what):
    need(text.isascii() and text.isdigit() and len(text) <= 19, what + ": not a plain integer: " + repr(text))
    return int(text)


def validate_discovery(text):
    rows = rows_of(text, DISCOVERY_HEADER, "discovery")
    need(len(rows) == 2 * len(SLOT_CASES), "discovery: expected %d rows" % (2 * len(SLOT_CASES)))
    for i, n in enumerate(SLOT_CASES):
        setup, scan = ([integer(c, "discovery") if j != 1 else c for j, c in enumerate(r)]
                       for r in rows[2 * i:2 * i + 2])
        need(setup[:2] == [n, "setup"] and scan[:2] == [n, "get_ref"], "discovery: case order for %d" % n)
        need(setup[2] == 0, "discovery: setup selects no slot")
        need(scan[2] == n, "discovery: wrong selected slot for %d" % n)
        need(setup[3:8] == [1, 0, n + 1, MARKER + n * REF_SIZE, MARKER], "discovery: setup counts for %d" % n)
        need(scan[3:8] == [n + 1, 0, 0, 0, n * REF_SIZE + MISS], "discovery: get_ref counts for %d" % n)
        need(setup[8] > 0 and scan[8] > 0, "discovery: elapsed must be positive")


def parse_csv(text):
    rows = rows_of(text, CSV_HEADER, "csv")
    seen, phases, cells = set(), [], []
    for r in rows:
        need(r[0] == RUN_NAME, "csv: unexpected run name")
        kind, phase, name = r[1], r[2], r[3]
        need(kind in ("logical", "vfd", "store", "phase"), "csv: unknown kind " + kind)
        need((kind, phase, name) not in seen, "csv: duplicate row %s/%s/%s" % (kind, phase, name))
        seen.add((kind, phase, name))
        calls, nbytes, stored = (integer(c, "csv") for c in r[4:7])
        if kind == "phase":
            need(name == "elapsed" and calls == nbytes == stored == 0, "csv: malformed phase row")
            integer(r[7], "csv")
            phases.append(phase)
        else:
            need(r[7] == "", "csv: timing on a counting row")
            need(stored <= nbytes, "csv: stored bytes exceed bytes")
            cells.append((kind, phase, name, calls, nbytes, stored))
    need(phases == PHASES, "csv: phase list or order differs from the workload")
    for c in cells:
        need(c[1] in PHASES, "csv: counted row in unknown phase " + c[1])
    return cells


def validate_csv(text):
    cells = parse_csv(text)
    logical = {(c[1], c[2]): c[3:5] for c in cells if c[0] == "logical"}
    want = {}
    for r in ("base", "new", "old"):
        want[(r + "_full", "H5Dread")] = (1, DATASET_BYTES)
        want[(r + "_slab", "H5Dread")] = (1, SLAB_BYTES)
    want[("update_write", "H5Dwrite")] = (2, WRITE_BYTES)
    need(logical == want, "csv: logical calls differ from the workload")
    refs = [c for c in cells if c[0] == "store" and c[2] == "put_ref"]
    need(len(refs) == 1 and refs[0][1] == "update_publish" and refs[0][3] == 1, "csv: expected one put_ref in update_publish")
    for c in cells:
        if c[0] == "store" and c[2].startswith("put_"):
            need(not c[1].startswith(("base_", "new_", "old_")), "csv: store put in a read phase")
        if c[0] == "vfd" and c[2].startswith("write_"):
            need(not c[1].startswith(("base_", "new_", "old_")), "csv: VFD write in a read phase")
        if not (c[0] == "store" and c[2].startswith("put_immutable")):
            need(c[5] == 0, "csv: stored bytes on a row that cannot create objects")
    need(any(c[0] == "store" and c[2].startswith("get_") and c[1].endswith("_full") for c in cells),
         "csv: no store get in a full read")
    return cells


def recompute_amplification(cells):
    out = {}
    for scope in SCOPES:
        write = scope == "update"
        app = [0, 0]
        gets, puts, stats, created = [0, 0], [0, 0], 0, 0
        for kind, phase, name, calls, nbytes, stored in cells:
            if not (phase.startswith("update_") if write else phase == scope):
                continue
            if kind == "logical" and name == ("H5Dwrite" if write else "H5Dread"):
                app[0] += calls
                app[1] += nbytes
            elif kind == "store" and name.startswith("get_"):
                gets[0] += calls
                gets[1] += nbytes
            elif kind == "store" and name.startswith("put_"):
                puts[0] += calls
                puts[1] += nbytes
                if name.startswith("put_immutable"):
                    created += stored
            elif kind == "store" and name.startswith("stat_"):
                stats += calls
        out[scope] = ("write" if write else "read", app, gets, puts, stats, created)
    return out


def validate_amplification(text, cells, policy):
    rows = rows_of(text, AMP_HEADER, "amplification")
    need([r[1] for r in rows] == list(SCOPES), "amplification: scope list or order differs")
    want = recompute_amplification(cells)
    for r in rows:
        need(r[0] == policy, "amplification: policy column is not " + policy)
        direction, app, gets, puts, stats, created = want[r[1]]
        got = [integer(c, "amplification") for c in r[3:11]]
        need(r[2] == direction, "amplification: wrong direction in " + r[1])
        need(got == [app[0], app[1], gets[0], gets[1], puts[0], puts[1], stats, created],
             "amplification: %s does not match the csv rows" % r[1])
        need(app[1] > 0 and r[11] != "", "amplification: ratio missing in " + r[1])
        ratio = float(r[11])
        expect = (puts[1] if direction == "write" else gets[1]) / app[1]
        need(abs(ratio - expect) <= 1e-12 * max(1.0, expect), "amplification: ratio mismatch in " + r[1])


def validate_trials(text, measured):
    rows = rows_of(text, TRIAL_HEADER, "trials")
    need([r[1] for r in rows] == PHASES, "trials: phase list or order differs")
    for r in rows:
        need(r[0] == RUN_NAME, "trials: unexpected run name")
        samples, lo, med, p95, hi = (integer(c, "trials") for c in r[2:7])
        need(samples == measured, "trials: %s has %d samples, expected %d" % (r[1], samples, measured))
        need(lo <= med <= p95 <= hi, "trials: statistics out of order in " + r[1])
        need(measured >= 20 or p95 == hi, "trials: p95 must equal max below 20 samples")


SWEEP_SIZES = (4, 64, 512, 1024, 2048, 4096, 8192, 16384, 65536, 262144, 1048576, 4194304)
ALIGNMENTS = ("aligned", "shifted")
EXTENT, PAGE, WORD = 1 << 20, 4096, 4
SWEEP_HEADER = (
    "policy alignment dataset_offset start_element file_address first_page last_page pages logical_bytes "
    "update_get_calls update_get_bytes update_put_calls update_put_bytes update_stat_calls update_stat_bytes "
    "created_immutable_bytes pack_calls pack_bytes node_calls node_bytes commit_calls commit_bytes "
    "ref_calls ref_bytes native_extents post_logical_bytes post_get_calls post_get_bytes post_stat_calls "
    "post_stat_bytes transaction_ns").split()


def validate_sweep(text, policy, alignment, size):
    case = f"sweep {policy} {alignment} {size}"
    rows = rows_of(text, SWEEP_HEADER, case)
    need(len(rows) == 1, case + ": expected one row")
    row = rows[0]
    need(row[:2] == [policy, alignment], case + ": wrong policy or alignment")
    r = dict(zip(SWEEP_HEADER[2:], (integer(c, case) for c in row[2:])))
    offset = r["dataset_offset"]
    address = ((offset + EXTENT - 1) // EXTENT) * EXTENT + (WORD if alignment == "shifted" else 0)
    first, last = address // PAGE, (address + size - 1) // PAGE
    need(r["logical_bytes"] == size and r["post_logical_bytes"] == 6 * EXTENT, case + ": logical bytes")
    need(offset > 0 and offset % WORD == 0 and offset + WORD * r["start_element"] == address
         and r["file_address"] == address and address + size <= offset + 6 * EXTENT, case + ": address")
    need((r["first_page"], r["last_page"], r["pages"]) == (first, last, last - first + 1), case + ": pages")
    need(r["native_extents"] <= (last // 256 - first // 256 + 1 if policy == "hybrid" else 0),
         case + ": native extents")
    if policy == "hybrid" and alignment == "aligned" and size == EXTENT:
        need(r["native_extents"] == 1, case + ": missing native extent")
    parts = ("pack", "node", "commit", "ref")
    for unit in ("calls", "bytes"):
        values = [r[p + "_" + unit] for p in parts]
        need(all(values) and sum(values) == r["update_put_" + unit], case + ": PUT " + unit)
    need(r["commit_calls"] == r["ref_calls"] == 1 and r["ref_bytes"] == REF_SIZE, case + ": publication")
    need(0 < r["created_immutable_bytes"] <= r["update_put_bytes"] - r["ref_bytes"], case + ": storage")
    for scope in ("update", "post"):
        need(r[scope + "_get_calls"] and r[scope + "_get_bytes"] and not r[scope + "_stat_bytes"],
             case + ": " + scope + " traffic")
    need(r["transaction_ns"] > 0, case + ": transaction time")
    return {"policy": policy, "alignment": alignment, **r}


# M7.9b.2: 64 KiB of logical writes in one transaction, placed differently. Offsets are bytes from
# the first 1 MiB file boundary. They are written out again here, independently of the C++ table.
LOCALITY_BYTES = 65536
LOCALITY_CASES = {
    "single_64k": [(0, 65536)],
    "adjacent_4k_x16": [(i * 4096, 4096) for i in range(16)],
    "strided_4k_x16": [(i * 16384, 4096) for i in range(16)],
    "regions_4k_x16": [((i // 4) * 262144 + (i % 4) * 4096, 4096) for i in range(16)],
    "adjacent_256b_x256": [(i * 256, 256) for i in range(256)],
    "page_strided_256b_x256": [(i * 4096, 256) for i in range(256)],
    "spread_4k_x16": [(i * 262144, 4096) for i in range(16)],
}
LOCALITY_HEADER = (
    "policy case dataset_offset start_element file_address logical_calls logical_bytes span_bytes first_page "
    "last_page span_pages unique_pages touched_extents native_extents update_get_calls update_get_bytes "
    "update_put_calls update_put_bytes update_stat_calls update_stat_bytes created_immutable_bytes pack_calls "
    "pack_bytes node_calls node_bytes commit_calls commit_bytes ref_calls ref_bytes post_logical_bytes "
    "post_get_calls post_get_bytes post_stat_calls post_stat_bytes transaction_ns").split()


def locality_geometry(case, address):
    writes = LOCALITY_CASES[case]
    pages, extents = set(), set()
    for off, size in writes:
        pages.update(range((address + off) // PAGE, (address + off + size - 1) // PAGE + 1))
        extents.update(range((address + off) // EXTENT, (address + off + size - 1) // EXTENT + 1))
    lo, hi = address + writes[0][0], address + writes[-1][0] + writes[-1][1] - 1
    return {"calls": len(writes), "span": hi - lo + 1, "first": lo // PAGE, "last": hi // PAGE,
            "unique": len(pages), "extents": len(extents)}


def validate_locality(text, policy, case):
    what = f"locality {policy} {case}"
    rows = rows_of(text, LOCALITY_HEADER, what)
    need(len(rows) == 1, what + ": expected one row")
    row = rows[0]
    need(row[:2] == [policy, case], what + ": wrong policy or case")
    r = dict(zip(LOCALITY_HEADER[2:], (integer(c, what) for c in row[2:])))
    offset = r["dataset_offset"]
    address = ((offset + EXTENT - 1) // EXTENT) * EXTENT
    g = locality_geometry(case, address)
    need(offset > 0 and offset % WORD == 0 and r["file_address"] == address
         and offset + WORD * r["start_element"] == address
         and address + g["span"] <= offset + 6 * EXTENT, what + ": address")
    need(r["logical_calls"] == g["calls"] and r["logical_bytes"] == LOCALITY_BYTES, what + ": logical writes")
    need(r["post_logical_bytes"] == 6 * EXTENT, what + ": post read size")
    need((r["span_bytes"], r["first_page"], r["last_page"]) == (g["span"], g["first"], g["last"]), what + ": span")
    need(r["span_pages"] == g["last"] - g["first"] + 1 and r["unique_pages"] == g["unique"], what + ": pages")
    need(r["unique_pages"] <= r["span_pages"] and r["touched_extents"] == g["extents"], what + ": extents")
    need(r["native_extents"] <= (r["touched_extents"] if policy == "hybrid" else 0), what + ": native extents")
    parts = ("pack", "node", "commit", "ref")
    for unit in ("calls", "bytes"):
        values = [r[p + "_" + unit] for p in parts]
        need(all(values) and sum(values) == r["update_put_" + unit], what + ": PUT " + unit)
    need(r["commit_calls"] == r["ref_calls"] == 1 and r["ref_bytes"] == REF_SIZE, what + ": publication")
    need(0 < r["created_immutable_bytes"] <= r["update_put_bytes"] - r["ref_bytes"], what + ": storage")
    for scope in ("update", "post"):
        need(r[scope + "_get_calls"] and r[scope + "_get_bytes"] and not r[scope + "_stat_bytes"],
             what + ": " + scope + " traffic")
    need(r["transaction_ns"] > 0, what + ": transaction time")
    return {"policy": policy, "case": case, **r}


def run_locality(traffic, measured, warmup, execute):
    raw, summary = io.StringIO(), io.StringIO()
    samples = csv.writer(raw, lineterminator="\n")
    results = csv.writer(summary, lineterminator="\n")
    samples.writerow(["stage", "trial"] + LOCALITY_HEADER)
    results.writerow(LOCALITY_HEADER[:-1] + ["span_amplification", "page_density", "transfer_amplification",
                     "immutable_storage_amplification", "update_get_amplification", "total_amplification",
                     "post_read_amplification", "put_bytes_vs_single", "created_bytes_vs_single",
                     "samples", "median_transaction_ns", "p95_transaction_ns"])
    logical = {}
    for policy in POLICIES:
        single = None
        for case in LOCALITY_CASES:
            argv = [traffic, "locality", case]
            baseline, times = None, []
            for i in range(-warmup, measured):
                stage = "warmup" if i < 0 else "measured"
                trial = i + 1 + (warmup if i < 0 else 0)
                text = execute("native_locality_samples.csv", policy, argv, stage=stage, trial=trial)
                r = validate_locality(text, policy, case)
                elapsed = r.pop("transaction_ns")
                if baseline is None:
                    baseline = r
                need(r == baseline, f"locality {policy} {case}: non-timing fields changed")
                samples.writerow([stage, trial, *r.values(), elapsed])
                if i >= 0:
                    times.append(elapsed)
            times.sort()
            median = (times[(measured - 1) // 2] + times[measured // 2]) // 2
            p95 = times[(95 * measured + 99) // 100 - 1]
            if single is None:
                single = r
            put, get = r["update_put_bytes"], r["update_get_bytes"]
            results.writerow([*r.values(), r["span_bytes"] / LOCALITY_BYTES, r["unique_pages"] / r["span_pages"],
                              put / LOCALITY_BYTES, r["created_immutable_bytes"] / LOCALITY_BYTES,
                              get / LOCALITY_BYTES, (put + get) / LOCALITY_BYTES,
                              r["post_get_bytes"] / r["post_logical_bytes"], put / single["update_put_bytes"],
                              r["created_immutable_bytes"] / single["created_immutable_bytes"],
                              measured, median, p95])
            logical[(policy, case)] = {k: r[k] for k in ("dataset_offset", "logical_calls", "logical_bytes",
                                                         "span_bytes", "span_pages", "unique_pages",
                                                         "touched_extents")}
    for case in LOCALITY_CASES:
        need(logical[("fixed", case)] == logical[("hybrid", case)], f"locality {case}: logical fields differ by policy")
    return {"native_locality_samples.csv": raw.getvalue(), "native_locality.csv": summary.getvalue()}


def run_sweep(traffic, measured, warmup, execute):
    raw, summary = io.StringIO(), io.StringIO()
    samples = csv.writer(raw, lineterminator="\n")
    results = csv.writer(summary, lineterminator="\n")
    samples.writerow(["stage", "trial"] + SWEEP_HEADER)
    results.writerow(SWEEP_HEADER[:-1] + ["transfer_amplification", "immutable_storage_amplification",
                     "update_get_amplification", "total_amplification", "post_read_amplification",
                     "samples", "median_transaction_ns", "p95_transaction_ns"])
    for policy in POLICIES:
        for size in SWEEP_SIZES:
            for alignment in ALIGNMENTS:
                argv = [traffic, "sweep", str(size), alignment]
                baseline, times = None, []
                for i in range(-warmup, measured):
                    stage = "warmup" if i < 0 else "measured"
                    trial = i + 1 + (warmup if i < 0 else 0)
                    text = execute("native_sweep_samples.csv", policy, argv, stage=stage, trial=trial)
                    r = validate_sweep(text, policy, alignment, size)
                    elapsed = r.pop("transaction_ns")
                    if baseline is None:
                        baseline = r
                    need(r == baseline, f"sweep {policy} {alignment} {size}: non-timing fields changed")
                    samples.writerow([stage, trial, *r.values(), elapsed])
                    if i >= 0:
                        times.append(elapsed)
                times.sort()
                median = (times[(measured - 1) // 2] + times[measured // 2]) // 2
                p95 = times[(95 * measured + 99) // 100 - 1]
                put, get = r["update_put_bytes"], r["update_get_bytes"]
                results.writerow([*r.values(), put / size, r["created_immutable_bytes"] / size, get / size,
                                  (put + get) / size, r["post_get_bytes"] / r["post_logical_bytes"],
                                  measured, median, p95])
    return {"native_sweep_samples.csv": raw.getvalue(), "native_sweep.csv": summary.getvalue()}


# M7.9b.3: dataset size and mapping policy. Geometry is recomputed here from the row's own offset.
SCALING_SIZES = (262144, 524288, 1048576, 4194304, 16777216, 33554432)
SCALING_WORKLOADS = ("tail_4k", "full_rewrite", "demote_4k")
# A full dense leaf. Only a node of exactly this size is eliminated by extent promotion.
NODE_BYTES = 12320


# One stored node is dense (12320), bitmap (64 + 48 * n) or a compact leaf (a multiple of four, at
# least 88), as in valid_node_size (include/objstore/format.hpp). A CSV column only sums the nodes.
def node_total(count, size):
    # Each node is 64 or in [88, 12320] in steps of four. Let j nodes be the second kind: they cover
    # every multiple of four from 88 * j to 12320 * j, so solve for j instead of looping over count.
    extra = size - 64 * count
    if count < 1 or size % 4 or extra < 0:
        return False
    return extra == 0 or max(1, -(-extra // (NODE_BYTES - 64))) <= min(count, extra // 24)


MAX_TREE_HEIGHT = 8
SCALING_HEADER = (
    "policy dataset_bytes workload dataset_offset start_element file_address logical_calls logical_bytes "
    "first_page last_page pages parent_height parent_tree_nodes parent_native_extents commit_height tree_nodes "
    "leaf_nodes native_extents update_get_calls update_get_bytes update_put_calls update_put_bytes "
    "update_stat_calls update_stat_bytes created_immutable_bytes pack_calls pack_bytes node_calls node_bytes "
    "commit_calls commit_bytes ref_calls ref_bytes post_logical_bytes post_get_calls post_get_bytes "
    "post_stat_calls post_stat_bytes transaction_ns").split()
SCALING_LOGICAL = ("dataset_offset", "start_element", "file_address", "logical_calls", "logical_bytes",
                   "first_page", "last_page", "pages", "post_logical_bytes")


def validate_scaling(text, policy, size, workload):
    case = f"scaling {policy} {size} {workload}"
    rows = rows_of(text, SCALING_HEADER, case)
    need(len(rows) == 1, case + ": expected one row")
    row = rows[0]
    need(row[0] == policy and row[2] == workload and integer(row[1], case) == size,
         case + ": wrong policy, size or workload")
    r = dict(zip(SCALING_HEADER[3:], (integer(c, case) for c in row[3:])))
    offset = r["dataset_offset"]
    need(offset > 0 and offset % WORD == 0, case + ": dataset offset is zero or not word aligned")
    need(r["logical_calls"] == 1 and r["post_logical_bytes"] == size, case + ": logical calls or post read size")
    if workload == "tail_4k":
        nbytes, address = PAGE, offset + size - PAGE
    elif workload == "full_rewrite":
        nbytes, address = size, offset
    else:
        unit = EXTENT if size >= 4 * EXTENT else PAGE
        nbytes, address = PAGE, ((offset + unit - 1) // unit) * unit
    first, last = address // PAGE, (address + nbytes - 1) // PAGE
    need(r["logical_bytes"] == nbytes and r["file_address"] == address
         and r["start_element"] == (address - offset) // WORD, case + ": address or logical bytes")
    need((r["first_page"], r["last_page"], r["pages"]) == (first, last, last - first + 1), case + ": pages")
    if policy == "fixed":
        need(r["parent_native_extents"] == 0 and r["native_extents"] == 0, case + ": fixed map with native extents")
    # The first dataset page also holds the superblock. Reusing that staged page keeps
    # the first 256 pages contiguous, even though the dataset starts partway into page zero.
    first_region = (offset // PAGE + 255) // 256
    whole_extents = max(0, (offset + size) // EXTENT - first_region)
    need(r["native_extents"] <= (whole_extents if policy == "hybrid" and workload != "tail_4k" else 0),
         case + ": native extents")
    if policy == "hybrid" and size == 4 * EXTENT and workload != "tail_4k":
        expected = (2, 2, 1, 4) if workload == "full_rewrite" else (2, 4, 3, 2)
        need((r["commit_height"], r["tree_nodes"], r["leaf_nodes"], r["native_extents"]) == expected,
             case + ": hybrid tree layout")
    if workload != "demote_4k":
        need(r["parent_height"] == r["parent_tree_nodes"] == r["parent_native_extents"] == 0,
             case + ": parent tree on a workload without a parent")
    else:
        need(1 <= r["parent_height"] <= MAX_TREE_HEIGHT and r["parent_tree_nodes"] >= 1, case + ": missing parent tree")
    need(1 <= r["commit_height"] <= MAX_TREE_HEIGHT and 1 <= r["leaf_nodes"] <= r["tree_nodes"], case + ": tree shape")
    if r["commit_height"] == 1:
        need(r["tree_nodes"] == 1 and r["leaf_nodes"] == 1 and r["native_extents"] == 0 and last < 256,
             case + ": height-1 tree")
    else:
        need(r["tree_nodes"] >= 1 + r["leaf_nodes"], case + ": tree above height 1")
    need(r["update_put_calls"] == sum(r[p + "_calls"] for p in ("pack", "node", "commit", "ref"))
         and r["update_put_bytes"] == sum(r[p + "_bytes"] for p in ("pack", "node", "commit", "ref")),
         case + ": PUT breakdown")
    need(r["pack_calls"] >= 1 and r["pack_bytes"] > 0 and r["node_calls"] >= 1
         and node_total(r["node_calls"], r["node_bytes"]), case + ": pack or node PUTs")
    need(r["commit_calls"] == 1 and r["commit_bytes"] > 0 and r["ref_calls"] == 1 and r["ref_bytes"] == REF_SIZE,
         case + ": publication")
    need(0 < r["created_immutable_bytes"] <= r["update_put_bytes"] - r["ref_bytes"], case + ": storage")
    need(r["post_get_calls"] > 0 and r["post_get_bytes"] >= r["post_logical_bytes"], case + ": post read traffic")
    for scope in ("update", "post"):
        need(r[scope + "_get_calls"] > 0 and r[scope + "_get_bytes"] > 0 and r[scope + "_stat_bytes"] == 0,
             case + ": " + scope + " traffic")
    need(r["transaction_ns"] > 0, case + ": transaction time")
    return {"policy": policy, "dataset_bytes": size, "workload": workload, **r}


def run_scaling(traffic, measured, warmup, execute):
    raw, summary = io.StringIO(), io.StringIO()
    samples = csv.writer(raw, lineterminator="\n")
    results = csv.writer(summary, lineterminator="\n")
    samples.writerow(["stage", "trial"] + SCALING_HEADER)
    results.writerow(SCALING_HEADER[:-1] + [
        "write_fraction", "transfer_amplification", "immutable_storage_amplification", "update_get_amplification",
        "total_amplification", "node_put_share", "post_read_amplification", "put_bytes_vs_fixed",
        "node_bytes_vs_fixed", "post_get_bytes_vs_fixed", "samples", "median_transaction_ns",
        "p95_transaction_ns"])
    done = {}
    for policy in POLICIES:
        for size in SCALING_SIZES:
            for workload in SCALING_WORKLOADS:
                what = f"scaling {policy} {size} {workload}"
                argv = [traffic, "scaling", str(size), workload]
                baseline, times = None, []
                for i in range(-warmup, measured):
                    stage = "warmup" if i < 0 else "measured"
                    trial = i + 1 + (warmup if i < 0 else 0)
                    text = execute("native_scaling_samples.csv", policy, argv, stage=stage, trial=trial)
                    r = validate_scaling(text, policy, size, workload)
                    elapsed = r.pop("transaction_ns")
                    if baseline is None:
                        baseline = r
                    need(r == baseline, what + ": non-timing fields changed")
                    samples.writerow([stage, trial, *r.values(), elapsed])
                    if i >= 0:
                        times.append(elapsed)
                times.sort()
                median = (times[(measured - 1) // 2] + times[measured // 2]) // 2
                p95 = times[(95 * measured + 99) // 100 - 1]
                done[(policy, size, workload)] = r
                if workload == "demote_4k":
                    parent = done[(policy, size, "full_rewrite")]
                    need((r["parent_height"], r["parent_tree_nodes"], r["parent_native_extents"])
                         == (parent["commit_height"], parent["tree_nodes"], parent["native_extents"]),
                         what + ": parent tree differs from the full_rewrite result")
                    if policy == "hybrid" and size >= 4 * EXTENT:
                        # The superblock and the aligned data edit are in distinct extents.
                        need(parent["native_extents"] >= 2 and r["native_extents"] == parent["native_extents"] - 2
                             and r["leaf_nodes"] == parent["leaf_nodes"] + 2, what + ": extent demotion")
                fixed = done[("fixed", size, workload)]
                put, get, nbytes = r["update_put_bytes"], r["update_get_bytes"], r["logical_bytes"]
                results.writerow([*r.values(), nbytes / size, put / nbytes, r["created_immutable_bytes"] / nbytes,
                                  get / nbytes, (put + get) / nbytes, r["node_bytes"] / put,
                                  r["post_get_bytes"] / r["post_logical_bytes"], put / fixed["update_put_bytes"],
                                  r["node_bytes"] / fixed["node_bytes"], r["post_get_bytes"] / fixed["post_get_bytes"],
                                  measured, median, p95])
    for size in SCALING_SIZES:
        for workload in SCALING_WORKLOADS:
            f, h = done[("fixed", size, workload)], done[("hybrid", size, workload)]
            need(all(f[k] == h[k] for k in SCALING_LOGICAL), f"scaling {size} {workload}: logical fields differ by policy")
    return {"native_scaling_samples.csv": raw.getvalue(), "native_scaling.csv": summary.getvalue()}


LAYOUT_DATASET_BYTES, LAYOUT_TILE_BYTES = 4194304, 65536
LAYOUTS = {
    "contiguous": ("none", 0, 0, 0), "chunk_1k": ("none", 16, 16, 1024), "chunk_4k": ("none", 32, 32, 4096),
    "chunk_64k": ("none", 128, 128, 65536), "chunk_1m": ("none", 512, 512, 1048576),
    "scaleoffset_64k": ("scaleoffset", 128, 128, 65536),
}
LAYOUT_WORKLOADS = {"tile_64k": 65536, "band_64k": 65536, "full_expand": 4194304, "full_compact": 4194304}
LAYOUT_HEADER = (
    "policy layout workload filter dataset_bytes chunk_rows chunk_cols chunk_bytes logical_calls logical_bytes "
    "base_storage_bytes child_storage_bytes parent_eof commit_eof commit_height tree_nodes leaf_nodes "
    "native_extents update_vfd_draw_read_bytes update_vfd_meta_read_bytes update_vfd_draw_write_bytes "
    "update_vfd_meta_write_bytes update_get_calls update_get_bytes update_put_calls update_put_bytes "
    "update_stat_calls update_stat_bytes created_immutable_bytes pack_calls pack_bytes node_calls node_bytes "
    "commit_calls commit_bytes ref_calls ref_bytes tile_logical_bytes tile_get_calls tile_get_bytes "
    "tile_stat_calls tile_stat_bytes post_logical_bytes post_get_calls post_get_bytes post_stat_calls "
    "post_stat_bytes transaction_ns").split()
LAYOUT_LOGICAL = (
    "filter", "dataset_bytes", "chunk_rows", "chunk_cols", "chunk_bytes", "logical_calls",
    "logical_bytes", "base_storage_bytes", "child_storage_bytes", "parent_eof", "commit_eof",
    "update_vfd_draw_read_bytes", "update_vfd_meta_read_bytes", "update_vfd_draw_write_bytes",
    "update_vfd_meta_write_bytes", "tile_logical_bytes", "post_logical_bytes")

def validate_layout(text, policy, layout, workload):
    case = f"layout {policy} {layout} {workload}"
    rows = rows_of(text, LAYOUT_HEADER, case)
    need(len(rows) == 1, case + ": expected one row")
    row = rows[0]
    filt, crows, ccols, cbytes = LAYOUTS[layout]
    need(row[:4] == [policy, layout, workload, filt], case + ": wrong policy, layout, workload or filter")
    r = dict(zip(LAYOUT_HEADER[4:], (integer(c, case) for c in row[4:])))
    need(r["dataset_bytes"] == LAYOUT_DATASET_BYTES
         and (r["chunk_rows"], r["chunk_cols"], r["chunk_bytes"]) == (crows, ccols, cbytes),
         case + ": dataset or chunk shape")
    need(r["logical_calls"] == 1 and r["logical_bytes"] == LAYOUT_WORKLOADS[workload], case + ": logical write")
    need(r["tile_logical_bytes"] == LAYOUT_TILE_BYTES and r["post_logical_bytes"] == LAYOUT_DATASET_BYTES,
         case + ": tile or post read size")
    base, child = r["base_storage_bytes"], r["child_storage_bytes"]
    if filt == "none":
        need(base == child == LAYOUT_DATASET_BYTES, case + ": uncompressed storage")
        need(r["update_vfd_draw_write_bytes"] >= r["logical_bytes"], case + ": raw writes below logical bytes")
    else:
        need(0 < base < LAYOUT_DATASET_BYTES, case + ": compressed base storage")
        if workload == "full_compact":
            need(0 < child < base, case + ": filtered data did not shrink")
        else:
            need(child > base and r["commit_eof"] > r["parent_eof"], case + ": filtered data did not expand")
    need(r["parent_eof"] > base and r["commit_eof"] > child, case + ": end of file")
    need(r["update_vfd_meta_read_bytes"] > 0 and r["update_vfd_draw_write_bytes"] > 0, case + ": VFD traffic")
    mapped_pages = (r["commit_eof"] + PAGE - 1) // PAGE
    regions, whole_extents = (mapped_pages + 255) // 256, mapped_pages // 256
    height = r["commit_height"]
    need(1 <= height <= MAX_TREE_HEIGHT and 1 <= r["leaf_nodes"] <= r["tree_nodes"], case + ": tree shape")
    if height == 1:
        need(r["tree_nodes"] == 1 and r["leaf_nodes"] == 1 and r["native_extents"] == 0 and mapped_pages <= 256,
             case + ": height-1 tree")
    elif height == 2:
        need(r["tree_nodes"] == 1 + r["leaf_nodes"] and r["leaf_nodes"] + r["native_extents"] <= regions,
             case + ": height-2 tree")
    else:
        need(mapped_pages > (1 << (8 * (height - 1))) and r["tree_nodes"] >= (height - 1) + r["leaf_nodes"],
             case + ": tree above height 2")
    if policy == "fixed":
        need(r["native_extents"] == 0, case + ": fixed map with native extents")
    else:
        need(r["native_extents"] <= whole_extents, case + ": native extents")
    parts = ("pack", "node", "commit", "ref")
    need(r["update_put_calls"] == sum(r[p + "_calls"] for p in parts)
         and r["update_put_bytes"] == sum(r[p + "_bytes"] for p in parts), case + ": PUT breakdown")
    need(r["pack_calls"] >= 1 and r["pack_bytes"] > 0 and r["node_calls"] >= 1
         and node_total(r["node_calls"], r["node_bytes"]), case + ": pack or node PUTs")
    need(r["commit_calls"] == 1 and r["commit_bytes"] > 0 and r["ref_calls"] == 1 and r["ref_bytes"] == REF_SIZE,
         case + ": publication")
    need(0 < r["created_immutable_bytes"] <= r["update_put_bytes"] - r["ref_bytes"], case + ": storage")
    for scope in ("update", "tile", "post"):
        need(r[scope + "_get_calls"] > 0 and r[scope + "_get_bytes"] > 0 and r[scope + "_stat_calls"] > 0
             and r[scope + "_stat_bytes"] == 0, case + ": " + scope + " traffic")
    need(r["post_get_bytes"] >= child, case + ": post read smaller than the child storage")
    need(r["transaction_ns"] > 0, case + ": transaction time")
    return {"policy": policy, "layout": layout, "workload": workload, "filter": filt, **r}


def run_layout(traffic, measured, warmup, execute):
    raw, summary = io.StringIO(), io.StringIO()
    samples = csv.writer(raw, lineterminator="\n")
    results = csv.writer(summary, lineterminator="\n")
    samples.writerow(["stage", "trial"] + LAYOUT_HEADER)
    results.writerow(LAYOUT_HEADER[:-1] + [
        "storage_ratio", "eof_delta_bytes", "non_dataset_eof_bytes", "vfd_meta_write_share",
        "transfer_amplification", "immutable_storage_amplification", "update_get_amplification",
        "total_amplification", "tile_read_amplification", "post_read_amplification",
        "put_bytes_vs_contiguous", "tile_get_bytes_vs_contiguous", "post_get_bytes_vs_contiguous",
        "put_bytes_vs_fixed", "post_get_bytes_vs_fixed", "samples", "median_transaction_ns",
        "p95_transaction_ns"])
    done = {}
    for policy in POLICIES:
        for layout in LAYOUTS:
            first = None
            for workload in LAYOUT_WORKLOADS:
                what = f"layout {policy} {layout} {workload}"
                argv = [traffic, "layout", layout, workload]
                baseline, times = None, []
                for i in range(-warmup, measured):
                    stage = "warmup" if i < 0 else "measured"
                    trial = i + 1 + (warmup if i < 0 else 0)
                    text = execute("native_layout_samples.csv", policy, argv, stage=stage, trial=trial)
                    r = validate_layout(text, policy, layout, workload)
                    elapsed = r.pop("transaction_ns")
                    if baseline is None:
                        baseline = r
                    need(r == baseline, what + ": non-timing fields changed")
                    samples.writerow([stage, trial, *r.values(), elapsed])
                    if i >= 0:
                        times.append(elapsed)
                times.sort()
                median = (times[(measured - 1) // 2] + times[measured // 2]) // 2
                p95 = times[(95 * measured + 99) // 100 - 1]
                if first is None:
                    first = (r["base_storage_bytes"], r["parent_eof"])
                need((r["base_storage_bytes"], r["parent_eof"]) == first,
                     what + ": base storage or parent EOF differs between workloads")
                done[(policy, layout, workload)] = r
                flat, fixed = done[(policy, "contiguous", workload)], done[("fixed", layout, workload)]
                logical, put, get = r["logical_bytes"], r["update_put_bytes"], r["update_get_bytes"]
                draw_w, meta_w = r["update_vfd_draw_write_bytes"], r["update_vfd_meta_write_bytes"]
                results.writerow([
                    *r.values(), r["child_storage_bytes"] / r["dataset_bytes"], r["commit_eof"] - r["parent_eof"],
                    r["commit_eof"] - r["child_storage_bytes"], meta_w / (draw_w + meta_w), put / logical,
                    r["created_immutable_bytes"] / logical, get / logical, (put + get) / logical,
                    r["tile_get_bytes"] / r["tile_logical_bytes"], r["post_get_bytes"] / r["post_logical_bytes"],
                    put / flat["update_put_bytes"], r["tile_get_bytes"] / flat["tile_get_bytes"],
                    r["post_get_bytes"] / flat["post_get_bytes"], put / fixed["update_put_bytes"],
                    r["post_get_bytes"] / fixed["post_get_bytes"], measured, median, p95])
    for layout in LAYOUTS:
        for workload in LAYOUT_WORKLOADS:
            f, h = done[("fixed", layout, workload)], done[("hybrid", layout, workload)]
            need(all(f[k] == h[k] for k in LAYOUT_LOGICAL), f"layout {layout} {workload}: logical fields differ by policy")
    return {"native_layout_samples.csv": raw.getvalue(), "native_layout.csv": summary.getvalue()}


# M7.9b.5: read patterns and cache modes. Mirrors the tables of bench_native_traffic reads.
READ_LAYOUTS = ("contiguous", "chunk_64k", "scaleoffset_64k")
READ_CACHES = ("default", "raw_off")
# pattern: (logical calls, logical bytes)
READ_PATTERNS = {"seq_full": (16, 4194304), "hot_tile": (16, 262144), "strided_col": (16, 65536),
                 "random_4k": (32, 131072)}
READS_SCOPE_FIELDS = ("vfd_draw_read_bytes", "vfd_meta_read_bytes", "get_calls", "get_bytes", "node_get_calls",
                      "node_get_bytes", "stat_calls", "stat_bytes")
READS_HEADER = (
    ["policy", "layout", "cache", "pattern", "filter", "dataset_bytes", "chunk_rows", "chunk_cols", "chunk_bytes",
     "storage_bytes", "commit_eof", "commit_height", "tree_nodes", "leaf_nodes", "native_extents",
     "logical_calls", "logical_bytes", "cold_open_get_calls", "cold_open_get_bytes"] +
    [s + "_" + f for s in ("cold", "warm", "reopen") for f in READS_SCOPE_FIELDS] +
    ["cold_ns", "warm_ns", "reopen_ns"])
READS_COMMIT = ("storage_bytes", "commit_eof", "commit_height", "tree_nodes", "leaf_nodes", "native_extents")
READS_LOGICAL = ("filter", "dataset_bytes", "chunk_rows", "chunk_cols", "chunk_bytes", "storage_bytes", "commit_eof",
                 "logical_calls", "logical_bytes", "cold_vfd_draw_read_bytes", "cold_vfd_meta_read_bytes",
                 "warm_vfd_draw_read_bytes", "warm_vfd_meta_read_bytes", "reopen_vfd_draw_read_bytes",
                 "reopen_vfd_meta_read_bytes")


def validate_reads(text, policy, layout, cache, pattern):
    case = f"reads {policy} {layout} {cache} {pattern}"
    rows = rows_of(text, READS_HEADER, case)
    need(len(rows) == 1, case + ": expected one row")
    row = rows[0]
    filt, crows, ccols, cbytes = LAYOUTS[layout]
    need(row[:5] == [policy, layout, cache, pattern, filt], case + ": wrong policy, layout, cache, pattern or filter")
    r = dict(zip(READS_HEADER[5:], (integer(c, case) for c in row[5:])))
    need(r["dataset_bytes"] == LAYOUT_DATASET_BYTES
         and (r["chunk_rows"], r["chunk_cols"], r["chunk_bytes"]) == (crows, ccols, cbytes),
         case + ": dataset or chunk shape")
    need((r["logical_calls"], r["logical_bytes"]) == READ_PATTERNS[pattern], case + ": logical reads")
    storage = r["storage_bytes"]
    if filt == "none":
        need(storage == LAYOUT_DATASET_BYTES, case + ": uncompressed storage")
    else:
        need(0 < storage < LAYOUT_DATASET_BYTES, case + ": compressed storage")
    need(r["commit_eof"] > storage, case + ": end of file")
    mapped_pages = (r["commit_eof"] + PAGE - 1) // PAGE
    regions, whole_extents = (mapped_pages + 255) // 256, mapped_pages // 256
    height = r["commit_height"]
    need(1 <= height <= MAX_TREE_HEIGHT and 1 <= r["leaf_nodes"] <= r["tree_nodes"], case + ": tree shape")
    if height == 1:
        need(r["tree_nodes"] == 1 and r["leaf_nodes"] == 1 and r["native_extents"] == 0 and mapped_pages <= 256,
             case + ": height-1 tree")
    elif height == 2:
        need(r["tree_nodes"] == 1 + r["leaf_nodes"] and r["leaf_nodes"] + r["native_extents"] <= regions,
             case + ": height-2 tree")
        need(mapped_pages <= 1 << 16, case + ": height-2 page ceiling")
    else:
        need((1 << (8 * (height - 1))) < mapped_pages <= (1 << (8 * height)),
             case + ": height-%d page range" % height)
        need(r["leaf_nodes"] + r["native_extents"] <= regions, case + ": height-%d leaf coverage" % height)
        need(r["tree_nodes"] >= (height - 1) + r["leaf_nodes"],
             case + ": height-%d interior lower bound" % height)
        # Interior level lv holds ceil(pages / 2^(8 * (lv + 1))) nodes: a level-lv node spans 2^(8 * (lv + 1)) pages.
        max_interior = sum((mapped_pages + (1 << (8 * (lv + 1))) - 1) // (1 << (8 * (lv + 1)))
                           for lv in range(1, height))
        need(r["tree_nodes"] <= r["leaf_nodes"] + max_interior,
             case + ": height-%d interior-node upper bound" % height)
    if policy == "fixed":
        need(r["native_extents"] == 0, case + ": fixed map with native extents")
    else:
        need(r["native_extents"] <= whole_extents, case + ": native extents")
    # Cold pass: open and read of the first session.
    need(r["cold_open_get_calls"] >= 1 and r["cold_open_get_bytes"] > 0, case + ": cold open traffic")
    need(r["cold_vfd_draw_read_bytes"] > 0 and r["cold_vfd_meta_read_bytes"] > 0, case + ": cold VFD reads")
    need(r["cold_get_calls"] > r["cold_open_get_calls"] and r["cold_get_bytes"] > r["cold_open_get_bytes"],
         case + ": cold read traffic")
    need(1 <= r["cold_node_get_calls"] <= r["tree_nodes"], case + ": cold node GETs above tree nodes")
    need(r["cold_node_get_calls"] <= r["cold_get_calls"], case + ": cold node GETs above cold GETs")
    need(node_total(r["cold_node_get_calls"], r["cold_node_get_bytes"]), case + ": cold node GET bytes")
    need(r["cold_node_get_bytes"] < r["cold_get_bytes"], case + ": node bytes not below total GET bytes")
    if pattern == "seq_full":
        need(r["cold_get_bytes"] >= storage, case + ": full read smaller than the storage")
    need(r["cold_stat_calls"] >= 1 and r["cold_stat_bytes"] == 0, case + ": cold STAT")
    # Warm pass: same session, after the cold pass.
    need(r["warm_node_get_calls"] == 0 and r["warm_node_get_bytes"] == 0, case + ": warm node GETs")
    need(r["warm_stat_bytes"] == 0, case + ": warm STAT bytes")
    need((r["warm_get_calls"] == 0) == (r["warm_get_bytes"] == 0)
         and (r["warm_stat_calls"] == 0) == (r["warm_get_calls"] == 0), case + ": warm GET and STAT agreement")
    need(r["warm_get_calls"] <= r["cold_get_calls"] - r["cold_open_get_calls"]
         and r["warm_get_bytes"] <= r["cold_get_bytes"] - r["cold_open_get_bytes"], case + ": warm above cold read")
    need(r["warm_vfd_draw_read_bytes"] <= r["cold_vfd_draw_read_bytes"]
         and r["warm_vfd_meta_read_bytes"] <= r["cold_vfd_meta_read_bytes"], case + ": warm VFD above cold")
    if layout != "contiguous" and cache == "default" and pattern == "hot_tile":
        need(r["warm_vfd_draw_read_bytes"] == 0 and r["warm_vfd_meta_read_bytes"] == 0
             and r["warm_get_calls"] == 0 and r["warm_get_bytes"] == 0 and r["warm_stat_calls"] == 0,
             case + ": chunk cache did not serve the warm hot tile")
    if cache == "raw_off" or (layout == "contiguous" and pattern == "seq_full"):
        need(r["warm_vfd_draw_read_bytes"] > 0 and r["warm_get_calls"] > 0 and r["warm_get_bytes"] > 0
             and r["warm_stat_calls"] > 0, case + ": warm read must reach the store")
    # The native pack fixture has no other source for raw data below the VFD than a store GET.
    need(r["warm_vfd_draw_read_bytes"] == 0 or r["warm_get_calls"] > 0,
         case + ": warm VFD raw read without store GET")
    # Reopen pass: fresh session on the same store, so it repeats the cold pass.
    for k in READS_SCOPE_FIELDS:
        need(r["reopen_" + k] == r["cold_" + k], case + ": reopen_%s differs from cold" % k)
    need(r["cold_ns"] > 0 and r["warm_ns"] > 0 and r["reopen_ns"] > 0, case + ": time")
    return {"policy": policy, "layout": layout, "cache": cache, "pattern": pattern, "filter": filt, **r}


def run_reads(traffic, measured, warmup, execute):
    raw, summary = io.StringIO(), io.StringIO()
    samples = csv.writer(raw, lineterminator="\n")
    results = csv.writer(summary, lineterminator="\n")
    samples.writerow(["stage", "trial"] + READS_HEADER)
    results.writerow(READS_HEADER[:-3] + [
        "storage_ratio", "cold_read_amplification", "cold_data_read_amplification", "warm_read_amplification",
        "reopen_read_amplification", "cold_node_get_share", "warm_vs_cold_get_ratio",
        "warm_vs_cold_data_get_ratio", "reopen_vs_cold_get_ratio", "cold_get_bytes_vs_default",
        "cold_get_bytes_vs_contiguous", "cold_get_bytes_vs_fixed", "samples", "median_cold_ns", "p95_cold_ns",
        "median_warm_ns", "p95_warm_ns", "median_reopen_ns", "p95_reopen_ns"])
    timers = ("cold_ns", "warm_ns", "reopen_ns")
    done = {}
    for policy in POLICIES:
        for layout in READ_LAYOUTS:
            for cache in READ_CACHES:
                for pattern in READ_PATTERNS:
                    what = f"reads {policy} {layout} {cache} {pattern}"
                    argv = [traffic, "reads", layout, cache, pattern]
                    baseline, times = None, {k: [] for k in timers}
                    for i in range(-warmup, measured):
                        stage = "warmup" if i < 0 else "measured"
                        trial = i + 1 + (warmup if i < 0 else 0)
                        text = execute("native_reads_samples.csv", policy, argv, stage=stage, trial=trial)
                        r = validate_reads(text, policy, layout, cache, pattern)
                        elapsed = [r.pop(k) for k in timers]
                        if baseline is None:
                            baseline = r
                        need(r == baseline, what + ": non-timing fields changed")
                        samples.writerow([stage, trial, *r.values(), *elapsed])
                        if i >= 0:
                            for k, v in zip(timers, elapsed):
                                times[k].append(v)
                    stats = []
                    for k in timers:
                        t = sorted(times[k])
                        stats += [(t[(measured - 1) // 2] + t[measured // 2]) // 2, t[(95 * measured + 99) // 100 - 1]]
                    done[(policy, layout, cache, pattern)] = r
                    # Rows are visited in (cache, pattern) order, so the default row of the same
                    # pattern and the contiguous / fixed rows of earlier loops already exist.
                    default = done[(policy, layout, "default", pattern)]
                    flat = done[(policy, "contiguous", cache, pattern)]
                    fixed = done[("fixed", layout, cache, pattern)]
                    logical, cold, openb = r["logical_bytes"], r["cold_get_bytes"], r["cold_open_get_bytes"]
                    warm = r["warm_get_bytes"]
                    results.writerow([
                        *r.values(), r["storage_bytes"] / r["dataset_bytes"], cold / logical,
                        (cold - openb) / logical, warm / logical, r["reopen_get_bytes"] / logical,
                        r["cold_node_get_bytes"] / cold, warm / cold, warm / (cold - openb),
                        r["reopen_get_bytes"] / cold, cold / default["cold_get_bytes"],
                        cold / flat["cold_get_bytes"], cold / fixed["cold_get_bytes"], measured, *stats])
            group = [done[(policy, layout, c, p)] for c in READ_CACHES for p in READ_PATTERNS]
            need(all(g[k] == group[0][k] for g in group for k in READS_COMMIT),
                 f"reads {policy} {layout}: commit fields differ between cache and pattern cases")
    for layout in READ_LAYOUTS:
        for cache in READ_CACHES:
            for pattern in READ_PATTERNS:
                f, h = done[("fixed", layout, cache, pattern)], done[("hybrid", layout, cache, pattern)]
                need(all(f[k] == h[k] for k in READS_LOGICAL),
                     f"reads {layout} {cache} {pattern}: logical fields differ by policy")
    return {"native_reads_samples.csv": raw.getvalue(), "native_reads.csv": summary.getvalue()}


# M7.9b.6: one summary over the five workload suites, with rules that tie the suites together.
M79B_SUMMARY_HEADER = (
    "suite milestone policy direction cases samples promoted_cases total_native_extents primary_metric "
    "min_primary_amplification max_primary_amplification secondary_metric min_secondary_amplification "
    "max_secondary_amplification total_primary_bytes primary_bytes_vs_fixed min_median_ns max_median_ns").split()
# suite: (milestone, summary file, key columns that name a case, cases per policy)
M79B_SUITES = {
    "sweep": ("M7.9b.1", "native_sweep.csv", ("alignment", "logical_bytes"), 24),
    "locality": ("M7.9b.2", "native_locality.csv", ("case",), 7),
    "scaling": ("M7.9b.3", "native_scaling.csv", ("dataset_bytes", "workload"), 18),
    "layout": ("M7.9b.4", "native_layout.csv", ("layout", "workload"), 24),
    "reads": ("M7.9b.5", "native_reads.csv", ("layout", "cache", "pattern"), 24),
}
M79B_EXPECTED_KEYS = {
    "sweep": [(a, str(n)) for n in SWEEP_SIZES for a in ALIGNMENTS],
    "locality": [(c,) for c in LOCALITY_CASES],
    "scaling": [(str(n), w) for n in SCALING_SIZES for w in SCALING_WORKLOADS],
    "layout": [(l, w) for l in LAYOUTS for w in LAYOUT_WORKLOADS],
    "reads": [(l, c, p) for l in READ_LAYOUTS for c in READ_CACHES for p in READ_PATTERNS],
}
# The sweep and locality suites place the same 64 KiB aligned write; the field names differ in one column.
M79B_SWEEP_LOCALITY = (("dataset_offset", "dataset_offset"), ("file_address", "file_address"), ("pages", "span_pages"),
                       ("native_extents", "native_extents"), ("update_get_calls", "update_get_calls"),
                       ("update_get_bytes", "update_get_bytes"), ("update_put_calls", "update_put_calls"),
                       ("update_put_bytes", "update_put_bytes"),
                       ("created_immutable_bytes", "created_immutable_bytes"), ("post_get_calls", "post_get_calls"),
                       ("post_get_bytes", "post_get_bytes"))
# The reads fixture is a full write of the dataset, the same tree as the layout full_expand child.
M79B_LAYOUT_READS = (("child_storage_bytes", "storage_bytes"), ("commit_eof", "commit_eof"),
                     ("commit_height", "commit_height"), ("tree_nodes", "tree_nodes"),
                     ("leaf_nodes", "leaf_nodes"), ("native_extents", "native_extents"))


def m79b_int(row, name, what):
    return integer(row.get(name) or "", "m79b %s %s" % (what, name))


def m79b_suite(outputs, suite, measured):
    milestone, name, keys, count = M79B_SUITES[suite]
    expected = M79B_EXPECTED_KEYS[suite]
    expected_set = set(expected)
    need(name in outputs, "m79b: missing suite output " + name)
    text = outputs[name]
    need(text.endswith("\n"), "m79b: %s does not end with a newline" % name)
    raw_rows = list(csv.reader(io.StringIO(text)))
    need(raw_rows and len(raw_rows[0]) == len(set(raw_rows[0])) and all(raw_rows[0]),
         "m79b: %s has a missing or duplicate header column" % name)
    header = raw_rows[0]
    for raw in raw_rows[1:]:
        need(len(raw) == len(header), "m79b: %s has wrong column count in row %r" % (name, raw))
    rows = [dict(zip(header, raw)) for raw in raw_rows[1:]]
    by = {p: {} for p in POLICIES}
    for r in rows:
        need(r.get("policy") in by, "m79b: %s has an unknown policy %r" % (suite, r.get("policy")))
        key = tuple(r.get(k) for k in keys)
        need(None not in key and "" not in key and key not in by[r["policy"]],
             "m79b: %s has a missing or duplicate case %r" % (suite, key))
        need(key in expected_set, "m79b: %s has an unexpected case %r" % (suite, key))
        by[r["policy"]][key] = r
    for p in POLICIES:
        need(len(by[p]) == count, "m79b: %s has %d %s rows, expected %d" % (suite, len(by[p]), p, count))
        need(list(by[p]) == expected, "m79b: %s %s case order differs from the workload matrix" % (suite, p))
    for r in rows:
        need(r.get("samples") == str(measured), "m79b: %s samples %s differ from measured %d" % (suite, r.get("samples"), measured))
    return by


def m79b_pairs(by, skip=lambda key: False):
    return [(key, by["fixed"][key], by["hybrid"][key]) for key in by["fixed"] if not skip(key)]


def summarize_m79b(outputs, measured):
    suites = {s: m79b_suite(outputs, s, measured) for s in M79B_SUITES}
    num = m79b_int
    for s in M79B_SUITES:
        for k, f in suites[s]["fixed"].items():
            what = "%s %s" % (s, "/".join(k))
            need(num(f, "native_extents", what) == 0, "m79b: %s fixed row has native extents" % what)
    # Extent promotion on a fresh parent saves exactly one node per native extent.
    fresh = []
    for s in ("sweep", "locality", "scaling", "layout"):
        fresh += [(s, k, f, h) for k, f, h in m79b_pairs(suites[s], (lambda k: k[1] == "demote_4k") if s == "scaling" else (lambda k: False))]
    need(len(fresh) == 67, "m79b: expected 67 fresh-parent policy pairs, found %d" % len(fresh))
    for field in ("update_put_bytes", "node_bytes", "post_get_bytes"):
        for s, k, f, h in fresh:
            what = "%s %s" % (s, "/".join(k))
            saved = num(f, field, what) - num(h, field, what)
            need(saved == num(h, "native_extents", what) * NODE_BYTES,
                 "m79b: %s fresh-parent %s saving %d is not native_extents * %d" % (what, field, saved, NODE_BYTES))
    # Demoting an inherited extent costs no PUT bytes and leaves its node GETs in the next read.
    demote = [(k, f, h) for k, f, h in m79b_pairs(suites["scaling"]) if k[1] == "demote_4k"]
    need(len(demote) == 6, "m79b: expected 6 demote_4k policy pairs, found %d" % len(demote))
    for k, f, h in demote:
        what = "scaling " + "/".join(k)
        need(num(f, "update_put_bytes", what) == num(h, "update_put_bytes", what),
             "m79b: %s demotion update_put_bytes differs between policies" % what)
        saved = num(f, "post_get_bytes", what) - num(h, "post_get_bytes", what)
        need(saved == num(h, "native_extents", what) * NODE_BYTES,
             "m79b: %s demotion post_get_bytes saving %d is not native_extents * %d" % (what, saved, NODE_BYTES))
    # Reads: a native extent can only remove node GETs, and only as many as it has extents.
    for k, f, h in m79b_pairs(suites["reads"]):
        what = "reads " + "/".join(k)
        node_saved = num(f, "cold_node_get_bytes", what) - num(h, "cold_node_get_bytes", what)
        need(num(f, "cold_get_bytes", what) - num(h, "cold_get_bytes", what) == node_saved,
             "m79b: %s cold GET saving differs from the node GET saving" % what)
        avoided = num(f, "cold_node_get_calls", what) - num(h, "cold_node_get_calls", what)
        need(0 <= avoided <= num(h, "native_extents", what),
             "m79b: %s avoided node GET calls %d are outside 0..native_extents" % (what, avoided))
        need(node_saved == avoided * NODE_BYTES,
             "m79b: %s cold node GET byte saving %d is not avoided_calls * %d" % (what, node_saved, NODE_BYTES))
        need(num(f, "warm_get_bytes", what) == num(h, "warm_get_bytes", what),
             "m79b: %s warm_get_bytes differs between policies" % what)
    # The same point measured by two suites.
    for p in POLICIES:
        a, b = suites["sweep"][p][("aligned", "65536")], suites["locality"][p][("single_64k",)]
        for fa, fb in M79B_SWEEP_LOCALITY:
            need(num(a, fa, "sweep") == num(b, fb, "locality"),
                 "m79b: %s sweep aligned 65536 and locality single_64k differ in %s" % (p, fa))
        for layout in ("contiguous", "chunk_64k"):
            a = suites["layout"][p][(layout, "full_expand")]
            for k, b in suites["reads"][p].items():
                if k[0] != layout:
                    continue
                for fa, fb in M79B_LAYOUT_READS:
                    need(num(a, fa, "layout") == num(b, fb, "reads"),
                         "m79b: %s layout %s full_expand and reads %s differ in %s" % (p, layout, "/".join(k), fb))
    out = io.StringIO()
    w = csv.writer(out, lineterminator="\n")
    w.writerow(M79B_SUMMARY_HEADER)
    for p in POLICIES:
        for s, (milestone, _, _, _) in M79B_SUITES.items():
            rows = list(suites[s][p].values())
            read = s == "reads"
            what = s
            for r in rows:
                need(num(r, "logical_bytes", what) > 0, "m79b: %s logical_bytes must be positive" % what)
                need(num(r, "median_cold_ns" if read else "median_transaction_ns", what) > 0,
                     "m79b: %s median time must be positive" % what)
            if read:
                primary = [num(r, "cold_get_bytes", what) / num(r, "logical_bytes", what) for r in rows]
                secondary = [num(r, "warm_get_bytes", what) / num(r, "logical_bytes", what) for r in rows]
                total = sum(num(r, "cold_get_bytes", what) for r in rows)
                times = [num(r, "median_cold_ns", what) for r in rows]
            else:
                primary = [num(r, "update_put_bytes", what) / num(r, "logical_bytes", what) for r in rows]
                secondary = [(num(r, "update_put_bytes", what) + num(r, "update_get_bytes", what))
                             / num(r, "logical_bytes", what) for r in rows]
                total = sum(num(r, "update_put_bytes", what) for r in rows)
                times = [num(r, "median_transaction_ns", what) for r in rows]
            fixed_total = sum(num(r, "cold_get_bytes" if read else "update_put_bytes", what)
                              for r in suites[s]["fixed"].values())
            need(fixed_total > 0, "m79b: %s fixed total primary bytes must be positive" % what)
            extents = [num(r, "native_extents", what) for r in rows]
            w.writerow([s, milestone, p, "read" if read else "write", len(rows), measured,
                        sum(e > 0 for e in extents), sum(extents),
                        "cold_read_amplification" if read else "transfer_amplification", min(primary), max(primary),
                        "warm_read_amplification" if read else "total_amplification", min(secondary), max(secondary),
                        total, total / fixed_total, min(times), max(times)])
    return out.getvalue()


# M7.9c: slot publication scaling (loopback emulator) and native commit-chain history (local store).
PRECOND_BYTES = 18  # len("PreconditionFailed")
SLOT_STEP_DEPTHS = (0, 1, 4, 16, 64, 100)
SLOT_CHAIN_DEPTHS = (1, 4, 8, 16)
SLOT_HISTORY_HEADER = ("kind depth operation outcome selected_slot get head put request_body_bytes "
                       "response_body_bytes elapsed_ns").split()
SLOT_TEXT_COLUMNS = ("kind", "operation", "outcome")


def slot_history_plan():
    plan = []
    for n in SLOT_STEP_DEPTHS:
        plan += [("step", n, "get_ref", "not_found" if n == 0 else "ok", n, n + 1, 0, 0, 0, 80 * n + 37),
                 ("step", n, "put_ref", "ok", n + 1, n + 1, 0, 1, 80, 80 * n + 37),
                 ("step", n, "stale_put_ref", "lost", 0, n + 2, 0, 1, 80, 80 * (n + 1) + 37 + PRECOND_BYTES)]
    for m in SLOT_CHAIN_DEPTHS:
        plan.append(("chain", m, "publish_chain", "ok", m, m * (m + 1) // 2, 0, m, 80 * m,
                     40 * m * (m - 1) + 37 * m))
    return plan


def validate_slot_history(text):
    rows = rows_of(text, SLOT_HISTORY_HEADER, "slot_history")
    plan = slot_history_plan()
    need(len(rows) == len(plan), "slot_history: expected %d rows, found %d" % (len(plan), len(rows)))
    out = []
    for raw, want in zip(rows, plan):
        r = {k: (c if k in SLOT_TEXT_COLUMNS else integer(c, "slot_history"))
             for k, c in zip(SLOT_HISTORY_HEADER, raw)}
        what = "slot_history %s %s depth %d" % (want[0], want[2], want[1])
        need((r["kind"], r["depth"], r["operation"]) == want[:3], what + ": row order or identity differs")
        got = (r["outcome"], r["selected_slot"], r["get"], r["head"], r["put"], r["request_body_bytes"],
               r["response_body_bytes"])
        need(got == want[3:], what + ": counts %r differ from the slot formula %r" % (got, want[3:]))
        need(r["elapsed_ns"] > 0, what + ": elapsed must be positive")
        out.append(r)
    return out


def percentile_stats(times, measured):
    times = sorted(times)
    return (times[(measured - 1) // 2] + times[measured // 2]) // 2, times[(95 * measured + 99) // 100 - 1]


def run_slot_history(discovery, measured, warmup, execute):
    raw, summary = io.StringIO(), io.StringIO()
    samples = csv.writer(raw, lineterminator="\n")
    results = csv.writer(summary, lineterminator="\n")
    samples.writerow(["stage", "trial"] + SLOT_HISTORY_HEADER)
    results.writerow(SLOT_HISTORY_HEADER[:-1] + ["total_http_requests", "gets_per_publication", "samples",
                                                 "median_elapsed_ns", "p95_elapsed_ns"])
    baseline, times = None, None
    for i in range(-warmup, measured):
        stage = "warmup" if i < 0 else "measured"
        trial = i + 1 + (warmup if i < 0 else 0)
        text = execute("slot_history_samples.csv", None, [discovery, "slots"], stage=stage, trial=trial)
        rows = validate_slot_history(text)
        fixed = [[r[k] for k in SLOT_HISTORY_HEADER[:-1]] for r in rows]
        if baseline is None:
            baseline, times = fixed, [[] for _ in rows]
        need(fixed == baseline, "slot_history: non-timing fields changed between trials")
        for r in rows:
            samples.writerow([stage, trial, *(r[k] for k in SLOT_HISTORY_HEADER)])
        if i >= 0:
            for t, r in zip(times, rows):
                t.append(r["elapsed_ns"])
    for fields, t in zip(baseline, times):
        r = dict(zip(SLOT_HISTORY_HEADER, fields))
        median, p95 = percentile_stats(t, measured)
        results.writerow(fields + [r["get"] + r["head"] + r["put"], r["get"] / r["put"] if r["put"] > 0 else 0.0,
                                   measured, median, p95])
    return {"slot_history_samples.csv": raw.getvalue(), "slot_history.csv": summary.getvalue()}


HISTORY_DEPTHS = (1, 4, 16, 64)
HISTORY_WORKLOADS = ("hot_4k", "rolling_4k", "cross_extent_4k")
HISTORY_DATASET_BYTES, HISTORY_STEP_BYTES = 4194304, 4096
HISTORY_TIMERS = ("first_ns", "last_ns", "chain_ns", "branch_ns", "tip_ns", "mid_ns", "origin_ns", "reconcile_ns")
HISTORY_HEADER = (
    "policy depth workload dataset_bytes dataset_offset step_logical_bytes total_logical_bytes unique_pages "
    "touched_extents origin_height origin_tree_nodes origin_native_extents tip_height tip_tree_nodes "
    "tip_leaf_nodes tip_native_extents first_get_bytes first_put_bytes last_get_calls last_get_bytes "
    "last_put_calls last_put_bytes last_node_bytes last_created_immutable_bytes total_get_calls "
    "total_get_bytes total_put_calls total_put_bytes total_created_immutable_bytes stored_packs "
    "stored_pack_bytes stored_nodes stored_node_bytes stored_commits stored_commit_bytes "
    "stored_immutable_bytes branch_get_calls branch_get_bytes tip_get_calls tip_get_bytes tip_node_get_calls "
    "mid_get_calls mid_get_bytes origin_get_calls origin_get_bytes origin_node_get_calls "
    "reconcile_commit_get_calls reconcile_get_calls reconcile_get_bytes").split() + list(HISTORY_TIMERS)
HISTORY_ORIGIN = ("dataset_offset", "origin_height", "origin_tree_nodes", "origin_native_extents",
                  "origin_get_calls", "origin_get_bytes", "origin_node_get_calls")
HISTORY_GROWTH = ("stored_commits", "stored_immutable_bytes", "total_put_bytes", "reconcile_get_calls",
                  "reconcile_get_bytes")
HISTORY_LOGICAL = ("dataset_bytes", "dataset_offset", "step_logical_bytes", "total_logical_bytes", "unique_pages",
                   "touched_extents", "stored_commits")


def validate_history(text, policy, depth, workload):
    case = f"history {policy} {depth} {workload}"
    rows = rows_of(text, HISTORY_HEADER, case)
    need(len(rows) == 1, case + ": expected one row")
    row = rows[0]
    need(row[0] == policy and row[2] == workload and integer(row[1], case) == depth,
         case + ": wrong policy, depth or workload")
    r = dict(zip(HISTORY_HEADER[3:], (integer(c, case) for c in row[3:])))
    need(r["dataset_bytes"] == HISTORY_DATASET_BYTES, case + ": dataset_bytes is not 4 MiB")
    offset = r["dataset_offset"]
    need(offset > 0 and offset % WORD == 0, case + ": dataset offset is zero or not word aligned")
    base = ((offset + EXTENT - 1) // EXTENT) * EXTENT
    need(base + 3 * EXTENT <= offset + HISTORY_DATASET_BYTES,
         case + ": dataset offset leaves no room for 3 extents")
    need(r["step_logical_bytes"] == HISTORY_STEP_BYTES, case + ": step_logical_bytes")
    need(r["total_logical_bytes"] == HISTORY_STEP_BYTES * depth, case + ": total_logical_bytes")
    pages, extents = {"hot_4k": (1, 1), "rolling_4k": (depth, 1),
                      "cross_extent_4k": (depth, min(depth, 3))}[workload]
    need((r["unique_pages"], r["touched_extents"]) == (pages, extents), case + ": unique_pages or touched_extents")
    # Height-2 radix bounds from the offset alone.
    end = offset + HISTORY_DATASET_BYTES
    regions = ((end + PAGE - 1) // PAGE + 255) // 256
    need(r["origin_height"] == 2 and r["tip_height"] == 2, case + ": tree height is not 2")
    need(r["tip_tree_nodes"] == 1 + r["tip_leaf_nodes"], case + ": tip tree nodes differ from 1 + leaves")
    if policy == "fixed":
        need(r["origin_native_extents"] == 0 and r["tip_native_extents"] == 0, case + ": fixed map with native extents")
        need(1 <= r["tip_leaf_nodes"] <= regions, case + ": fixed tip leaf bounds")
    else:
        # The origin promotes page zero's region too. Every chain demotes it once,
        # in addition to the distinct data extents touched by the workload.
        need(r["origin_native_extents"] == 4, case + ": origin native extents")
        want = 4 - 1 - extents
        need(r["tip_native_extents"] == want, case + ": tip native extents")
        need(r["tip_leaf_nodes"] == 2 + extents and r["tip_leaf_nodes"] + want == regions,
             case + ": hybrid tip leaf bounds")
    need(2 <= r["origin_tree_nodes"] <= 1 + regions - r["origin_native_extents"],
         case + ": origin tree node bounds")
    # Update accounting.
    need(r["first_get_bytes"] > 0, case + ": first update GET bytes")
    need(r["first_put_bytes"] > REF_SIZE, case + ": first update PUT bytes")
    need(r["last_get_calls"] > 0 and r["last_get_bytes"] > 0, case + ": last update GET traffic")
    need(r["last_put_calls"] >= 4, case + ": last update PUT calls")
    need(r["last_put_bytes"] > r["last_node_bytes"] + REF_SIZE, case + ": last update PUT bytes")
    need(any(node_total(n, r["last_node_bytes"]) for n in range(1, 4)), case + ": last node bytes")
    need(0 < r["last_created_immutable_bytes"] <= r["last_put_bytes"] - REF_SIZE, case + ": last created bytes")
    if depth == 1:
        need(r["first_get_bytes"] == r["last_get_bytes"] and r["first_put_bytes"] == r["last_put_bytes"],
             case + ": single step first and last update differ")
        need(r["total_get_calls"] == r["last_get_calls"] and r["total_get_bytes"] == r["last_get_bytes"]
             and r["total_put_calls"] == r["last_put_calls"] and r["total_put_bytes"] == r["last_put_bytes"]
             and r["total_created_immutable_bytes"] == r["last_created_immutable_bytes"],
             case + ": single step totals differ from the last update")
    else:
        need(r["total_get_calls"] >= r["last_get_calls"] + (depth - 1)
             and r["total_get_bytes"] >= r["first_get_bytes"] + r["last_get_bytes"],
             case + ": cumulative GET totals")
        need(r["total_put_calls"] >= r["last_put_calls"] + 4 * (depth - 1)
             and r["total_put_bytes"] >= r["first_put_bytes"] + r["last_put_bytes"],
             case + ": cumulative PUT totals")
        need(0 < r["total_created_immutable_bytes"] <= r["total_put_bytes"] - depth * REF_SIZE,
             case + ": cumulative created bytes")
    # Stored lineage.
    need(r["stored_commits"] == depth + 2, case + ": stored commits")
    need(r["stored_commit_bytes"] > 0, case + ": stored commit bytes")
    need(r["stored_packs"] >= 2 and r["stored_pack_bytes"] >= HISTORY_DATASET_BYTES, case + ": stored packs")
    need(r["stored_nodes"] >= r["tip_tree_nodes"], case + ": stored nodes below tip tree nodes")
    need(node_total(r["stored_nodes"], r["stored_node_bytes"]), case + ": stored node bytes")
    need(r["stored_immutable_bytes"] == r["stored_pack_bytes"] + r["stored_node_bytes"] + r["stored_commit_bytes"],
         case + ": stored immutable bytes differ from the parts")
    # Cold reads.
    need(r["tip_get_calls"] > 0 and r["tip_get_bytes"] >= HISTORY_DATASET_BYTES, case + ": tip read traffic")
    need(1 <= r["tip_node_get_calls"] <= r["tip_tree_nodes"], case + ": tip node GETs")
    need(r["branch_get_calls"] == r["tip_get_calls"] + 1 and r["branch_get_bytes"] == r["tip_get_bytes"] + REF_SIZE,
         case + ": branch read is not the tip read plus one ref")
    need(r["mid_get_calls"] > 0 and r["mid_get_bytes"] >= HISTORY_DATASET_BYTES, case + ": mid read traffic")
    need(r["origin_get_calls"] > 0 and r["origin_get_bytes"] >= HISTORY_DATASET_BYTES, case + ": origin read traffic")
    need(1 <= r["origin_node_get_calls"] <= r["origin_tree_nodes"], case + ": origin node GETs")
    if depth == 1:
        need((r["mid_get_calls"], r["mid_get_bytes"]) == (r["origin_get_calls"], r["origin_get_bytes"]),
             case + ": single step mid read differs from the origin read")
    # Reconciliation ancestry walk.
    need(r["reconcile_commit_get_calls"] == depth + 2, case + ": reconcile commit GET calls")
    need(r["reconcile_get_calls"] == depth + 3, case + ": reconcile GET calls")
    need(r["reconcile_get_bytes"] > REF_SIZE + (depth + 2) * 100, case + ": reconcile GET bytes")
    for t in HISTORY_TIMERS:
        need(r[t] > 0, case + ": timer %s must be positive" % t)
    need(r["chain_ns"] >= r["last_ns"] and r["chain_ns"] >= r["first_ns"], case + ": chain time below an update time")
    return {"policy": policy, "depth": depth, "workload": workload, **r}


def run_history(traffic, measured, warmup, execute):
    raw, summary = io.StringIO(), io.StringIO()
    samples = csv.writer(raw, lineterminator="\n")
    results = csv.writer(summary, lineterminator="\n")
    samples.writerow(["stage", "trial"] + HISTORY_HEADER)
    stats_header = [p + t for t in HISTORY_TIMERS for p in ("median_", "p95_")]
    results.writerow(HISTORY_HEADER[:-len(HISTORY_TIMERS)] + [
        "last_transfer_amplification", "cumulative_transfer_amplification", "lineage_storage_per_dataset",
        "branch_vs_tip_get_overhead_bytes", "tip_read_amplification", "mid_read_amplification",
        "origin_read_amplification", "tip_vs_origin_get_ratio", "stored_bytes_vs_fixed",
        "origin_get_bytes_vs_fixed", "tip_get_bytes_vs_fixed", "samples"] + stats_header)
    done = {}
    for policy in POLICIES:
        for depth in HISTORY_DEPTHS:
            for workload in HISTORY_WORKLOADS:
                what = f"history {policy} {depth} {workload}"
                argv = [traffic, "history", str(depth), workload]
                baseline, times = None, {k: [] for k in HISTORY_TIMERS}
                for i in range(-warmup, measured):
                    stage = "warmup" if i < 0 else "measured"
                    trial = i + 1 + (warmup if i < 0 else 0)
                    text = execute("native_history_samples.csv", policy, argv, stage=stage, trial=trial)
                    r = validate_history(text, policy, depth, workload)
                    elapsed = [r.pop(k) for k in HISTORY_TIMERS]
                    if baseline is None:
                        baseline = r
                    need(r == baseline, what + ": non-timing fields changed")
                    samples.writerow([stage, trial, *r.values(), *elapsed])
                    if i >= 0:
                        for k, v in zip(HISTORY_TIMERS, elapsed):
                            times[k].append(v)
                stats = []
                for k in HISTORY_TIMERS:
                    stats += percentile_stats(times[k], measured)
                done[(policy, depth, workload)] = r
                fixed = done[("fixed", depth, workload)]
                ds = r["dataset_bytes"]
                results.writerow([
                    *r.values(), r["last_put_bytes"] / r["step_logical_bytes"],
                    r["total_put_bytes"] / r["total_logical_bytes"], r["stored_immutable_bytes"] / ds,
                    r["branch_get_bytes"] - r["tip_get_bytes"], r["tip_get_bytes"] / ds, r["mid_get_bytes"] / ds,
                    r["origin_get_bytes"] / ds, r["tip_get_bytes"] / r["origin_get_bytes"],
                    r["stored_immutable_bytes"] / fixed["stored_immutable_bytes"],
                    r["origin_get_bytes"] / fixed["origin_get_bytes"], r["tip_get_bytes"] / fixed["tip_get_bytes"],
                    measured, *stats])
    for policy in POLICIES:
        cases = [(d, w) for d in HISTORY_DEPTHS for w in HISTORY_WORKLOADS]
        ref = tuple(done[(policy, *cases[0])][f] for f in HISTORY_ORIGIN)
        for d, w in cases:
            need(tuple(done[(policy, d, w)][f] for f in HISTORY_ORIGIN) == ref,
                 f"history {policy} {d} {w}: origin tree or read differs from the other cases")
        for w in HISTORY_WORKLOADS:
            for field in HISTORY_GROWTH:
                seq = [done[(policy, d, w)][field] for d in HISTORY_DEPTHS]
                need(all(a < b for a, b in zip(seq, seq[1:])),
                     f"history {policy} {w}: {field} does not increase with depth")
        base = done[(policy, 1, HISTORY_WORKLOADS[0])]
        for w in HISTORY_WORKLOADS[1:]:
            other = done[(policy, 1, w)]
            need({k: v for k, v in other.items() if k != "workload"} == {k: v for k, v in base.items() if k != "workload"},
                 f"history {policy} depth 1 {w}: differs from {HISTORY_WORKLOADS[0]} on the same single edit")
    for d in HISTORY_DEPTHS:
        for w in HISTORY_WORKLOADS:
            f, h = done[("fixed", d, w)], done[("hybrid", d, w)]
            need(all(f[k] == h[k] for k in HISTORY_LOGICAL), f"history {d} {w}: logical fields differ by policy")
    return {"native_history_samples.csv": raw.getvalue(), "native_history.csv": summary.getvalue()}


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def read_cache(build):
    values = {}
    with open(os.path.join(build, "CMakeCache.txt"), encoding="utf-8", errors="replace") as f:
        for line in f:
            if line[:1] in "/#\n" or "=" not in line or ":" not in line.split("=", 1)[0]:
                continue
            key, value = line.rstrip("\n").split("=", 1)
            values[key.split(":", 1)[0]] = value
    return values


def check_build(build):
    need(os.path.isdir(build), "build directory not found: " + build)
    cache = read_cache(build)
    for name in LIVE_SWITCHES:
        need(cache.get(name, "OFF").upper() in ("OFF", "FALSE", "NO", "0", "N", ""),
             name + " is not OFF in CMakeCache.txt; refusing")
    for name in LIVE_BINARIES:
        need(not os.path.exists(os.path.join(build, name)), "live executable present, refusing: " + name)
    for name in ("OBJSTORE_ENABLE_TEST_HOOKS", "OBJSTORE_LIVE_S3_SLOTS"):
        need(cache.get(name, "OFF").upper() in ("ON", "TRUE", "YES", "1", "Y"), name + " must be ON in the build")
    return cache


def git_state(source):
    def git(*args):
        r = subprocess.run(("git", "-C", source) + args, capture_output=True, text=True, timeout=60,
                           env={"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "LC_ALL": "C"})
        return r.stdout.strip() if r.returncode == 0 else None
    status = git("status", "--porcelain", "--untracked-files=normal")
    return {"commit": git("rev-parse", "HEAD"), "branch": git("rev-parse", "--abbrev-ref", "HEAD"),
            "dirty": None if status is None else bool(status)}


def child_env(policy):
    # Only what a dynamically linked binary needs. Nothing else is inherited or recorded.
    env = {"LC_ALL": "C"}
    for name in ("PATH", "LD_LIBRARY_PATH"):
        if name in os.environ:
            env[name] = os.environ[name]
    if policy:
        env["OBJSTORE_TEST_MAP"] = policy
    return env


def run_command(argv, policy, cwd):
    start = time.monotonic()
    p = subprocess.run(argv, cwd=cwd, env=child_env(policy), capture_output=True, text=True, timeout=TIMEOUT_S)
    return p, time.monotonic() - start


def create_new(path, text):
    with open(path, "x", encoding="utf-8", newline="") as f:
        f.write(text)
        f.flush()
        os.fsync(f.fileno())


def utc_now():
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def main(argv=None):
    ap = argparse.ArgumentParser(description="Run the offline M7.9a benchmarks and write a validated report.",
                                 allow_abbrev=False)
    ap.add_argument("--build-dir", required=True, help="existing M7.9a build directory")
    ap.add_argument("--output", required=True, help="new report directory (must not exist)")
    ap.add_argument("--measured", type=int, default=5, help="measured trials, 1..%d" % MAX_MEASURED)
    ap.add_argument("--warmup", type=int, default=1, help="excluded warmup trials, 0..%d" % MAX_WARMUP)
    ap.add_argument("--sweep", action="store_true", help="also run all 48 M7.9b.1 modification cases")
    ap.add_argument("--locality", action="store_true", help="also run the 14 M7.9b.2 locality cases")
    ap.add_argument("--scaling", action="store_true", help="also run the 36 M7.9b.3 dataset size cases")
    ap.add_argument("--layout", action="store_true", help="also run the 48 M7.9b.4 dataset layout cases")
    ap.add_argument("--reads", action="store_true", help="also run the 48 M7.9b.5 read pattern and cache cases")
    ap.add_argument("--m79b", action="store_true",
                    help="run all five M7.9b workload suites (194 cases) and write m79b_summary.csv")
    ap.add_argument("--history", action="store_true",
                    help="also run the M7.9c slot publication and native history scaling cases")
    args = ap.parse_args(argv)
    if args.m79b:
        args.sweep = args.locality = args.scaling = args.layout = args.reads = True
    try:
        need(1 <= args.measured <= MAX_MEASURED, "--measured must be in [1, %d]" % MAX_MEASURED)
        need(0 <= args.warmup <= MAX_WARMUP, "--warmup must be in [0, %d]" % MAX_WARMUP)
        build = os.path.abspath(args.build_dir)
        out = os.path.abspath(args.output)
        cache = check_build(build)
        binaries = {n: os.path.join(build, n) for n in ("bench_s3_discovery", "bench_native_traffic")}
        for n, p in binaries.items():
            need(os.path.isfile(p) and os.access(p, os.X_OK), "missing benchmark executable: " + n)
        need(not os.path.lexists(out), "output already exists, refusing to overwrite: " + out)
        need(os.path.isdir(os.path.dirname(out)), "parent of the output directory does not exist")
        os.mkdir(out)  # fails if another process created it meanwhile
        work = os.path.join(out, ".work")
        os.mkdir(work)

        started = utc_now()
        binary_info = {n: {"path": p, "sha256": sha256_file(p), "bytes": os.path.getsize(p)}
                       for n, p in binaries.items()}
        trial_args = ["--measured", str(args.measured), "--warmup", str(args.warmup)]
        plan = [("discovery.csv", None, [binaries["bench_s3_discovery"]], validate_discovery, "discovery")]
        for policy in POLICIES:
            traffic = binaries["bench_native_traffic"]
            plan += [("native_traffic_%s.csv" % policy, policy, [traffic, "csv"], None, "csv"),
                     ("native_amplification_%s.csv" % policy, policy, [traffic, "amplification"], None, "amp"),
                     ("native_trials_%s.csv" % policy, policy, [traffic, "trials"] + trial_args, None, "trials")]
        outputs, commands = {}, []

        def execute(name, policy, argv_, **metadata):
            p, seconds = run_command(argv_, policy, work)
            need(p.returncode == 0, "%s exited with status %d: %s" % (os.path.basename(argv_[0]), p.returncode,
                                                                   p.stderr.strip()[-500:]))
            need(p.stderr == "", "%s wrote to stderr: %s" % (os.path.basename(argv_[0]), p.stderr.strip()[-500:]))
            commands.append({"output": name, "argv": [os.path.basename(argv_[0])] + argv_[1:],
                             "env": {"OBJSTORE_TEST_MAP": policy} if policy else {}, "exit_status": p.returncode,
                             "seconds": round(seconds, 3), **metadata})
            return p.stdout

        for name, policy, argv_, _, tag in plan:
            outputs[name] = execute(name, policy, argv_)

        validate_discovery(outputs["discovery.csv"])
        logical = {}
        for policy in POLICIES:
            cells = validate_csv(outputs["native_traffic_%s.csv" % policy])
            validate_amplification(outputs["native_amplification_%s.csv" % policy], cells, policy)
            validate_trials(outputs["native_trials_%s.csv" % policy], args.measured)
            logical[policy] = [c for c in cells if c[0] == "logical"]
        need(logical["fixed"] == logical["hybrid"], "logical calls differ between map policies")

        if args.sweep:
            outputs.update(run_sweep(traffic, args.measured, args.warmup, execute))
        if args.locality:
            outputs.update(run_locality(traffic, args.measured, args.warmup, execute))
        if args.scaling:
            outputs.update(run_scaling(traffic, args.measured, args.warmup, execute))
        if args.layout:
            outputs.update(run_layout(traffic, args.measured, args.warmup, execute))
        if args.reads:
            outputs.update(run_reads(traffic, args.measured, args.warmup, execute))
        if args.history:
            outputs.update(run_slot_history(binaries["bench_s3_discovery"], args.measured, args.warmup, execute))
            outputs.update(run_history(traffic, args.measured, args.warmup, execute))
        if args.m79b:
            outputs["m79b_summary.csv"] = summarize_m79b(outputs, args.measured)
        need(not os.listdir(work), "benchmarks left files in the scratch directory")
        os.rmdir(work)
        files = {}
        for name, text in outputs.items():
            create_new(os.path.join(out, name), text)
            files[name] = {"sha256": hashlib.sha256(text.encode()).hexdigest(), "bytes": len(text.encode())}
        source = cache.get("CMAKE_HOME_DIRECTORY", "")
        manifest = {
            "schema": SCHEMA, "status": "complete", "milestone": "M7.9a.5",
            "started_utc": started, "finished_utc": utc_now(),
            "invocation": ["offline_report.py"] + list(sys.argv[1:] if argv is None else argv),
            "parameters": {"measured": args.measured, "warmup": args.warmup, "policies": list(POLICIES)},
            "build": {"dir": build, "type": cache.get("CMAKE_BUILD_TYPE"),
                      "live_switches": {n: cache.get(n, "OFF") for n in LIVE_SWITCHES},
                      "test_hooks": cache.get("OBJSTORE_ENABLE_TEST_HOOKS"),
                      "cmake_source": source, "cmake_cache_sha256": sha256_file(os.path.join(build, "CMakeCache.txt"))},
            "source": git_state(source) if source else None,
            "binaries": binary_info,
            "runner": {"sha256": sha256_file(os.path.abspath(__file__)), "python": platform.python_version()},
            "host": {"system": platform.system(), "release": platform.release(), "machine": platform.machine(),
                     "cpus": os.cpu_count()},
            "commands": commands, "files": files,
            "validation": "discovery counts, csv coverage and workload, amplification recomputed from csv, "
                          "trials coverage and ordering",
        }
        if args.sweep:
            manifest["milestone"] = "M7.9b.1"
            manifest["parameters"].update(sweep=True, sizes=SWEEP_SIZES, alignments=ALIGNMENTS)
            manifest["validation"] += ", sweep geometry, accounting and repeat stability"
        if args.locality:
            manifest["milestone"] = "M7.9b.2"
            manifest["parameters"].update(locality=True, locality_bytes=LOCALITY_BYTES,
                                          locality_cases={k: v for k, v in LOCALITY_CASES.items()})
            manifest["validation"] += (", locality write plan, span and unique pages, extents, PUT breakdown, "
                                       "non-timing repeat stability and policy agreement")
        if args.scaling:
            manifest["milestone"] = "M7.9b.3"
            manifest["parameters"].update(scaling=True, scaling_sizes=list(SCALING_SIZES),
                                          scaling_workloads=list(SCALING_WORKLOADS))
            manifest["validation"] += (", scaling geometry recomputed from the dataset offset, tree height and "
                                       "extent demotion lineage, PUT accounting, non-timing repeat stability "
                                       "and policy agreement")
        if args.layout:
            manifest["milestone"] = "M7.9b.4"
            manifest["parameters"].update(
                layout=True,
                layouts={k: {"filter": v[0], "chunk_rows": v[1], "chunk_cols": v[2], "chunk_bytes": v[3]}
                         for k, v in LAYOUTS.items()},
                layout_workloads=dict(LAYOUT_WORKLOADS),
            )
            manifest["validation"] += (
                ", layout storage and EOF bounds, filter shrinkage/expansion, tree and extent bounds, "
                "VFD and PUT accounting, tile and full-read traffic, non-timing repeat stability "
                "and policy agreement"
            )
        if args.reads:
            manifest["milestone"] = "M7.9b.5"
            manifest["parameters"].update(
                reads=True, read_layouts=list(READ_LAYOUTS), read_caches=list(READ_CACHES),
                read_patterns={k: {"calls": v[0], "logical_bytes": v[1]} for k, v in READ_PATTERNS.items()})
            manifest["validation"] += (
                ", reads storage and EOF bounds, tree and extent bounds, cold, warm and reopen store and VFD "
                "accounting, cache effects, " +
                ("non-timing repeat stability" if args.measured + args.warmup >= 2
                 else "single-trial schema and cross-pass checks") + " and policy agreement")
        if args.m79b:
            if args.measured + args.warmup < 2:
                # One run per case cannot show repeat stability; the suite wording above would overstate it.
                manifest["validation"] = (manifest["validation"]
                                          .replace("non-timing repeat stability and policy agreement",
                                                   "single-trial schema checks and policy agreement")
                                          .replace("accounting and repeat stability",
                                                   "accounting and single-trial schema checks"))
            manifest["milestone"] = "M7.9b.6"
            manifest["parameters"]["m79b"] = True
            manifest["validation"] += (", cross-suite case counts and samples, fresh-parent extent node savings, "
                                       "inherited-extent demotion, read node savings bound and overlapping-point agreement")
        if args.history:
            manifest["milestone"] = "M7.9c"
            manifest["parameters"].update(history=True, history_depths=list(HISTORY_DEPTHS),
                                          history_workloads=list(HISTORY_WORKLOADS),
                                          slot_step_depths=list(SLOT_STEP_DEPTHS),
                                          slot_chain_depths=list(SLOT_CHAIN_DEPTHS))
            manifest["validation"] += (
                ", slot publication formulas for step and chain cases, history tree bounds, update, storage, "
                "cold read and reconciliation accounting, origin read invariance across depth, growth with depth, "
                "same-edit agreement at depth 1, " +
                ("non-timing repeat stability" if args.measured + args.warmup >= 2
                 else "single-trial schema checks") + " and policy agreement")
        tmp = os.path.join(out, "manifest.json.tmp")
        create_new(tmp, json.dumps(manifest, indent=2, sort_keys=True) + "\n")
        os.rename(tmp, os.path.join(out, "manifest.json"))  # last: its presence means the report is complete
        print("report complete: " + out)
        return 0
    except (ReportError, subprocess.TimeoutExpired, OSError) as e:
        print("offline_report: " + str(e), file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
