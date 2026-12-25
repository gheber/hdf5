#!/usr/bin/env python3
"""Offline synthetic, optional ATL03 child-commit, and read-only store replay workloads."""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time
import unittest

DEFAULT_VFD_POLICY = "validation=reuse;cache_bytes=8388608;locality=adaptive;concurrency=2"
HEX64_RE = re.compile(r"^[0-9a-f]{64}$")
OBJREF_RE = re.compile(r"\((DATASET|GROUP|DATATYPE)\s+\d+\s+\"")
DATA_ITEM_RE = re.compile(r"(?:\(\s*(\d+)\s*\):\s*)?([^,\s]+)")

STATS_KEYS = frozenset((
    "read_calls", "read_bytes", "page_hits", "page_misses",
    "admissions", "evictions", "rejections", "invalidations",
    "prefetch_pages", "prefetch_admitted", "prefetch_used", "prefetch_unused",
    "warm_check_reused", "warm_check_fresh", "coalesced_runs", "coalesced_pages",
    "http_head", "http_get", "http_body_bytes", "http_peak",
))

SYNTHETIC_SHAPE = (512, 512)
SYNTHETIC_CHUNKS = (64, 64)
SYNTHETIC_SELECTIONS = (
    {"name": "tile_2d", "args": ["-d", "/data", "-s", "48,48", "-c", "32,32"]},
    {"name": "row_band", "args": ["-d", "/data", "-s", "200,0", "-c", "4,512"]},
    {"name": "strided_grid", "args": ["-d", "/data", "-s", "7,11", "-S", "64,64", "-c", "8,8", "-k", "2,2"]},
)

ATL03_DATASET = "/gt1l/heights/h_ph"
ATL03_CHILD_ELEM0 = -123.25


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat().replace("+00:00", "Z")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def normalize_dump(stdout: str) -> str:
    head, sep, body = stdout.partition("\n")
    if head.startswith('HDF5 "') and head.endswith('" {'):
        filename = head[6:-3]
        head = 'HDF5 "<FILE>" {'
        if filename:
            body = body.replace(f'"{filename}/', '"<FILE>/')
    body = OBJREF_RE.sub(r"(\1 <REF> \"", body)
    return head + sep + body


def parse_data_items(stdout: str) -> list[str]:
    dataset = re.split(r'\bATTRIBUTE\s+"', stdout, maxsplit=1)[0]
    block = re.search(r"\bDATA\s*\{([^{}]*)\}", dataset)
    if not block:
        raise ValueError("h5dump output lacks a complete DATA block")
    # h5dump labels line starts, not necessarily every value.
    values = []
    for i, field in enumerate(block[1].split(",")):
        item = DATA_ITEM_RE.fullmatch(field.strip())
        if not item or (i == 0 and item[1] is None):
            raise ValueError(f"invalid ATL03 near field at {i}: {field!r}")
        if item[1] is not None and int(item[1]) != i:
            raise ValueError(f"expected ATL03 near index {i}, got {item[1]}")
        float(item[2])  # Validate but retain the exact %.9g token, including signed zero.
        values.append(item[2])
    return values


def parse_stats_stderr(stderr: str) -> dict:
    lines = [line.strip() for line in stderr.splitlines() if line.strip()]
    if len(lines) != 1:
        raise RuntimeError(f"expected single stats JSON line on stderr, got {len(lines)}: {stderr!r}")
    stats = json.loads(lines[0])
    if set(stats.keys()) != STATS_KEYS:
        raise RuntimeError(f"unexpected stats keys: {sorted(stats.keys())}")
    return stats


def make_synthetic_fixtures(fixtures_dir: Path) -> dict[str, Path]:
    import h5py
    import numpy as np

    fixtures_dir.mkdir(parents=True, exist_ok=True)
    rows = np.arange(SYNTHETIC_SHAPE[0], dtype=np.int32)[:, None]
    cols = np.arange(SYNTHETIC_SHAPE[1], dtype=np.int32)[None, :]
    values = ((rows * 131 + cols * 17) % 512) - 256

    contiguous_path = fixtures_dir / "contiguous.h5"
    compressed_path = fixtures_dir / "compressed_chunked.h5"

    with h5py.File(contiguous_path, "w", track_times=False) as f:
        f.create_dataset("data", data=values, dtype="<i4", track_times=False)

    with h5py.File(compressed_path, "w", track_times=False) as f:
        f.create_dataset(
            "data",
            data=values,
            dtype="<i4",
            chunks=SYNTHETIC_CHUNKS,
            compression="gzip",
            compression_opts=4,
            shuffle=True,
            track_times=False,
        )

    if compressed_path.stat().st_size >= contiguous_path.stat().st_size:
        raise RuntimeError("compressed_chunked fixture is not smaller than contiguous fixture")

    return {"contiguous": contiguous_path, "compressed_chunked": compressed_path}


def atl03_selections_for_length(length: int) -> list[dict]:
    if length < 2:
        raise ValueError(f"{ATL03_DATASET} must contain at least 2 elements, got {length}")
    if length >= 200:
        near_count = 100
        distant_start = length - 100
        distant_count = 100
    else:
        near_count = min(10, length - 1)
        distant_count = min(10, length - 1)
        distant_start = length - distant_count

    selections = [
        {
            "name": "near_head",
            "role": "near",
            "args": ["-d", ATL03_DATASET, "-s", "0", "-c", str(near_count), "--format=%.9g"],
        },
        {
            "name": "distant_tail",
            "role": "distant",
            "args": ["-d", ATL03_DATASET, "-s", str(distant_start), "-c", str(distant_count), "--format=%.9g"],
        },
    ]
    if length >= 400:
        mid_start = length // 4
        mid_stride = max(1, (length // 2) // 50)
        selections.append({
            "name": "distant_strided",
            "role": "distant",
            "args": [
                "-d", ATL03_DATASET,
                "-s", str(mid_start),
                "-S", str(mid_stride),
                "-c", "50",
                "--format=%.9g",
            ],
        })
    return selections


def inspect_atl03_file(path: Path) -> tuple[int, float]:
    import h5py

    with h5py.File(path, "r") as f:
        if ATL03_DATASET not in f:
            raise ValueError(f"missing dataset {ATL03_DATASET} in {path}")
        dset = f[ATL03_DATASET]
        if dset.ndim != 1 or dset.dtype.kind != "f" or dset.dtype.itemsize != 4:
            raise ValueError(f"expected 1D float32 dataset at {ATL03_DATASET}, got shape={dset.shape} dtype={dset.dtype}")
        length = int(dset.shape[0])
        if length < 2:
            raise ValueError(f"expected at least 2 elements in {ATL03_DATASET}, got {length}")
        first = float(dset[0])
    return length, first


def build_vfd_info(commit: str, policy: str, uri: str, region: str | None, loopback_port: int | None) -> str:
    if not HEX64_RE.fullmatch(commit) or commit == "0" * 64:
        raise ValueError(f"invalid 64-digit lowercase commit ID: {commit!r}")
    parts = [f"commit={commit}"]
    if policy:
        parts.extend( field for field in policy.split(";") if field )
    keys = {p.split("=", 1)[0] for p in parts if "=" in p}
    if uri.startswith("s3://"):
        if "region" not in keys:
            if not region:
                raise ValueError(f"S3 store {uri!r} requires --region or manifest 'region'")
            parts.append(f"region={region}")
        if loopback_port is not None and "loopback-port" not in keys:
            parts.append(f"loopback-port={loopback_port}")
    return ";".join(parts)


class Runner:
    def __init__(self, args: argparse.Namespace, output_dir: Path, mode: str) -> None:
        self.args = args
        self.output_dir = output_dir
        self.mode = mode
        self.h5dump = Path(args.h5dump).resolve()
        self.plugin_dir = Path(args.plugin_dir).resolve()
        self.ld_library_path = args.ld_library_path
        self.jsonl_path = output_dir / "results.jsonl"

    def base_env(self, *, s3_live: bool = False, stats: bool = False) -> dict[str, str]:
        if s3_live:
            env = dict(os.environ)
        else:
            env = {
                "PATH": os.environ.get("PATH", os.defpath),
                "HOME": str(self.output_dir),
                "TMPDIR": str(self.output_dir),
                "AWS_EC2_METADATA_DISABLED": "true",
            }
        env["LC_ALL"] = "C"
        env["HDF5_PLUGIN_PATH"] = str(self.plugin_dir)
        if self.ld_library_path:
            existing = env.get("LD_LIBRARY_PATH", "")
            env["LD_LIBRARY_PATH"] = (
                f"{self.ld_library_path}:{existing}" if existing and s3_live else self.ld_library_path
            )
        if stats:
            env["HDF5_OBJSTORE_STATS"] = "1"
        else:
            env.pop("HDF5_OBJSTORE_STATS", None)
        return env

    def log_record(self, record: dict) -> None:
        with self.jsonl_path.open("a", encoding="utf-8") as f:
            f.write(json.dumps(record, sort_keys=True) + "\n")

    def run_cmd(self, argv: list[str], env: dict[str, str]) -> tuple[subprocess.CompletedProcess[str], int]:
        t0 = time.monotonic_ns()
        proc = subprocess.run(
            argv,
            env=env,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=self.args.timeout,
        )
        elapsed_ns = time.monotonic_ns() - t0
        return proc, elapsed_ns

    def import_file(self, fixture: str, h5_path: Path, store_dir: Path) -> str:
        h5objstore = Path(self.args.h5objstore).resolve()
        store_dir.parent.mkdir(parents=True, exist_ok=True)
        argv = [str(h5objstore), "import", str(h5_path), str(store_dir)]
        proc, elapsed_ns = self.run_cmd(argv, self.base_env(s3_live=False, stats=False))
        if proc.returncode != 0:
            raise RuntimeError(f"h5objstore import failed ({proc.returncode}): {proc.stderr.strip()}")
        commit = proc.stdout.strip()
        if not HEX64_RE.fullmatch(commit):
            raise RuntimeError(f"unexpected commit output from h5objstore: {commit!r}")
        self.log_record({
            "argv": argv,
            "commit": commit,
            "comparison": "imported_local_commit",
            "driver": "h5objstore",
            "elapsed_ns": elapsed_ns,
            "elapsed_s": round(elapsed_ns / 1e9, 6),
            "fixture": fixture,
            "mode": self.mode,
            "output_sha256": None,
            "returncode": proc.returncode,
            "selection": None,
            "source_bytes": h5_path.stat().st_size,
            "stats": None,
            "step": "import",
            "timestamp_utc": utc_now(),
            "uri": str(store_dir),
            "verified": True,
            "vfd_info": None,
        })
        return commit

    def dump_sec2(self, fixture: str, selection_name: str, sel_args: list[str], h5_path: Path) -> str:
        argv = [str(self.h5dump), "--filedriver=sec2", *sel_args, str(h5_path)]
        proc, elapsed_ns = self.run_cmd(argv, self.base_env(s3_live=False, stats=False))
        if proc.returncode != 0 or proc.stderr.strip():
            raise RuntimeError(f"sec2 h5dump failed ({proc.returncode}) on {h5_path}: {proc.stderr.strip()}")
        norm = normalize_dump(proc.stdout)
        self.log_record({
            "argv": argv,
            "commit": None,
            "comparison": "sec2_reference",
            "driver": "sec2",
            "elapsed_ns": elapsed_ns,
            "elapsed_s": round(elapsed_ns / 1e9, 6),
            "fixture": fixture,
            "mode": self.mode,
            "output_sha256": sha256_bytes(norm.encode("utf-8")),
            "returncode": proc.returncode,
            "selection": selection_name,
            "stats": None,
            "step": "read",
            "timestamp_utc": utc_now(),
            "uri": str(h5_path),
            "verified": True,
            "vfd_info": None,
        })
        return norm

    def dump_objstore(
        self,
        fixture: str,
        selection_name: str,
        sel_args: list[str],
        uri: str,
        commit: str,
        *,
        region: str | None = None,
        loopback_port: int | None = None,
        page_buffer_size: int | None = None,
    ) -> tuple[str, dict]:
        vfd_info = build_vfd_info(commit, self.args.vfd_policy, uri, region, loopback_port)
        extra = [f"--page-buffer-size={page_buffer_size}"] if page_buffer_size else []
        argv = [str(self.h5dump), "--vfd-name=objstore", f"--vfd-info={vfd_info}", *extra, *sel_args, uri]
        s3_live = uri.startswith("s3://") and loopback_port is None
        proc, elapsed_ns = self.run_cmd(argv, self.base_env(s3_live=s3_live, stats=True))
        if proc.returncode != 0:
            raise RuntimeError(f"objstore h5dump failed ({proc.returncode}) on {fixture}/{selection_name}: {proc.stderr.strip()}")
        stats = parse_stats_stderr(proc.stderr)
        if stats["read_calls"] <= 0 and not page_buffer_size:
            raise RuntimeError(f"expected positive read_calls in stats: {stats}")
        if "validation=reuse" in vfd_info and stats["warm_check_fresh"] != 0:
            raise RuntimeError(f"expected zero warm_check_fresh under validation=reuse: {stats}")
        norm = normalize_dump(proc.stdout)
        return norm, {
            "argv": argv,
            "commit": commit,
            "driver": "objstore",
            "elapsed_ns": elapsed_ns,
            "elapsed_s": round(elapsed_ns / 1e9, 6),
            "fixture": fixture,
            "mode": self.mode,
            "output_sha256": sha256_bytes(norm.encode("utf-8")),
            "returncode": proc.returncode,
            "selection": selection_name,
            "stats": stats,
            "step": "read",
            "timestamp_utc": utc_now(),
            "uri": uri,
            "vfd_info": vfd_info,
        }

    def run_workload_child(self, helper: Path, store_dir: Path, parent_hex: str, journal_dir: Path) -> str:
        journal_dir.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        argv = [str(helper.resolve()), str(store_dir.resolve()), parent_hex, str(journal_dir.resolve())]
        proc, elapsed_ns = self.run_cmd(argv, self.base_env(s3_live=False, stats=False))
        if proc.returncode != 0:
            raise RuntimeError(f"workload_child failed ({proc.returncode}): {proc.stderr.strip()}")
        child_hex = proc.stdout.strip()
        if not HEX64_RE.fullmatch(child_hex) or child_hex == parent_hex:
            raise RuntimeError(f"invalid child commit from workload_child: {child_hex!r}")
        self.log_record({
            "argv": argv,
            "commit": child_hex,
            "comparison": "published_child_commit",
            "driver": "workload_child",
            "elapsed_ns": elapsed_ns,
            "elapsed_s": round(elapsed_ns / 1e9, 6),
            "fixture": "atl03_child",
            "mode": self.mode,
            "output_sha256": None,
            "parent_commit": parent_hex,
            "returncode": proc.returncode,
            "selection": None,
            "stats": None,
            "step": "workload_child",
            "timestamp_utc": utc_now(),
            "uri": str(store_dir),
            "verified": True,
            "vfd_info": None,
        })
        return child_hex


def verify_atl03_child_near(parent_norm: str, child_norm: str, expected_count: int) -> None:
    parent_items = parse_data_items(parent_norm)
    child_items = parse_data_items(child_norm)
    if not (len(parent_items) == len(child_items) == expected_count):
        raise RuntimeError(f"expected {expected_count} near values, got {len(parent_items)} parent and {len(child_items)} child")
    if float(child_items[0]) != ATL03_CHILD_ELEM0:
        raise RuntimeError(f"expected child h_ph[0] == {ATL03_CHILD_ELEM0}, got {child_items[0]!r}")
    if float(parent_items[0]) == ATL03_CHILD_ELEM0:
        raise RuntimeError("parent h_ph[0] unexpectedly equals edited child value -123.25")
    if child_items[1:] != parent_items[1:]:
        raise RuntimeError("child near selection altered elements other than index 0")


class TestNearSelection(unittest.TestCase):
    def test_wrapped_neighbors(self):
        parent = "DATA { (0): 1, 2, 3,\n(3): 4 }"
        verify_atl03_child_near(parent, "DATA { (0): -123.25,\n(1): 2, 3, 4 }", 4)
        with self.assertRaisesRegex(RuntimeError, "altered elements"):
            verify_atl03_child_near(parent, "DATA { (0): -123.25, 99, 3,\n(3): 4 }", 4)

    def test_both_truncated(self):
        with self.assertRaisesRegex(RuntimeError, "expected 3 near values"):
            verify_atl03_child_near("DATA { (0): 1, 2 }", "DATA { (0): -123.25, 2 }", 3)


def near_count(sel: dict) -> int:
    args = sel["args"]
    return int(args[args.index("-c") + 1])


def run_offline_suite(args: argparse.Namespace, output_dir: Path) -> dict:
    if not args.h5objstore:
        raise ValueError("--h5objstore is required unless --replay is used")
    helper = None
    if args.atl03:
        helper = (Path(args.workload_child) if args.workload_child else
                  Path(args.h5objstore).resolve().with_name("workload_child"))
        if not helper.is_file() or not os.access(helper, os.X_OK):
            raise ValueError(f"--atl03 requires an executable --workload-child: {helper}")
    runner = Runner(args, output_dir, mode="run")
    manifest_fixtures: dict[str, dict] = {}

    if not args.skip_synthetic:
        fixtures = make_synthetic_fixtures(output_dir / "fixtures")
        synthetic_outputs: dict[str, dict[str, str]] = {}
        for name, h5_path in fixtures.items():
            store_dir = (output_dir / "stores" / name).resolve()
            commit = runner.import_file(name, h5_path, store_dir)
            synthetic_outputs[name] = {}
            sel_records = []
            for sel in SYNTHETIC_SELECTIONS:
                sec2_norm = runner.dump_sec2(name, sel["name"], sel["args"], h5_path)
                obj_norm, rec = runner.dump_objstore(
                    name,
                    sel["name"],
                    sel["args"],
                    str(store_dir),
                    commit,
                )
                if obj_norm != sec2_norm:
                    raise RuntimeError(f"sec2 mismatch on {name}/{sel['name']}")
                synthetic_outputs[name][sel["name"]] = obj_norm
                rec["verified"] = True
                rec["comparison"] = "matches_sec2"
                runner.log_record(rec)
                sel_records.append({
                    "args": sel["args"],
                    "expected_sha256": rec["output_sha256"],
                    "name": sel["name"],
                })
            manifest_fixtures[name] = {
                "commit": commit,
                "kind": f"synthetic_{name}",
                "selections": sel_records,
                "source_bytes": h5_path.stat().st_size,
                "source_h5": str(h5_path.resolve()),
                "source_sha256": sha256_file(h5_path),
                "uri": str(store_dir),
            }

        for sel in SYNTHETIC_SELECTIONS:
            sname = sel["name"]
            if synthetic_outputs["contiguous"][sname] != synthetic_outputs["compressed_chunked"][sname]:
                raise RuntimeError(f"contiguous vs compressed_chunked value mismatch on {sname}")

    if helper is not None:
        atl03_path = Path(args.atl03).resolve()
        length, first_val = inspect_atl03_file(atl03_path)
        selections = atl03_selections_for_length(length)
        store_dir = (output_dir / "stores" / "atl03").resolve()
        parent_hex = runner.import_file("atl03_parent", atl03_path, store_dir)

        sec2_by_sel: dict[str, str] = {}
        parent_sel_manifest = []
        for sel in selections:
            sname = sel["name"]
            sec2_norm = runner.dump_sec2("atl03_parent", sname, sel["args"], atl03_path)
            sec2_by_sel[sname] = sec2_norm
            obj_norm, rec = runner.dump_objstore(
                "atl03_parent",
                sname,
                sel["args"],
                str(store_dir),
                parent_hex,
                page_buffer_size=args.page_buffer_size,
            )
            if obj_norm != sec2_norm:
                raise RuntimeError(f"ATL03 parent pre-edit sec2 mismatch on {sname}")
            rec["verified"] = True
            rec["comparison"] = "matches_sec2_pre_edit"
            runner.log_record(rec)
            parent_sel_manifest.append({
                "args": sel["args"],
                "expected_sha256": rec["output_sha256"],
                "name": sname,
                "role": sel["role"],
            })

        manifest_fixtures["atl03_parent"] = {
            "commit": parent_hex,
            "dataset_length": length,
            "initial_elem0": first_val,
            "kind": "atl03_parent",
            "selections": parent_sel_manifest,
            "source_bytes": atl03_path.stat().st_size,
            "source_h5": str(atl03_path),
            "uri": str(store_dir),
        }

        journal_dir = output_dir / "journals" / "atl03_child"
        child_hex = runner.run_workload_child(helper, store_dir, parent_hex, journal_dir)

        # Verify parent commit remains unchanged after child publication.
        for sel in selections:
            sname = sel["name"]
            parent_after, rec = runner.dump_objstore(
                "atl03_parent",
                f"{sname}_post_edit",
                sel["args"],
                str(store_dir),
                parent_hex,
                page_buffer_size=args.page_buffer_size,
            )
            if parent_after != sec2_by_sel[sname]:
                raise RuntimeError(f"ATL03 parent changed after child edit on {sname}")
            rec["verified"] = True
            rec["comparison"] = "parent_unchanged_matches_sec2_post_edit"
            runner.log_record(rec)

        # Verify child commit has element 0 == -123.25 and inherited distant data intact.
        child_sel_manifest = []
        for sel in selections:
            sname = sel["name"]
            child_norm, rec = runner.dump_objstore(
                "atl03_child",
                sname,
                sel["args"],
                str(store_dir),
                child_hex,
                page_buffer_size=args.page_buffer_size,
            )
            if sel["role"] == "near":
                verify_atl03_child_near(sec2_by_sel[sname], child_norm, near_count(sel))
                rec["comparison"] = "child_elem0_-123.25_and_neighbors_match_sec2"
            else:
                if child_norm != sec2_by_sel[sname]:
                    raise RuntimeError(f"ATL03 child inherited distant data mismatch on {sname}")
                rec["comparison"] = "child_inherited_distant_matches_sec2"
            rec["verified"] = True
            runner.log_record(rec)
            child_sel_manifest.append({
                "args": sel["args"],
                "expected_sha256": rec["output_sha256"],
                "name": sname,
                "role": sel["role"],
            })

        manifest_fixtures["atl03_child"] = {
            "commit": child_hex,
            "dataset_length": length,
            "edited_elem0": ATL03_CHILD_ELEM0,
            "kind": "atl03_child",
            "parent_commit": parent_hex,
            "selections": child_sel_manifest,
            "uri": str(store_dir),
        }

    return {
        "created_utc": utc_now(),
        "fixtures": manifest_fixtures,
        "mode": "run",
        "results_jsonl": str((output_dir / "results.jsonl").resolve()),
        "schema": "objstore-workloads-v1",
        "vfd_policy": args.vfd_policy,
    }


def parse_manifest_fixtures(raw: dict) -> dict[str, dict]:
    entries = raw.get("fixtures", raw)
    if isinstance(entries, list):
        out = {}
        for item in entries:
            name = item.get("name") or item.get("fixture")
            if not name:
                raise ValueError("list-style manifest fixture entry requires 'name' or 'fixture'")
            out[name] = item
        return out
    if isinstance(entries, dict):
        return {
            k: v for k, v in entries.items()
            if isinstance(v, dict) and "uri" in v and "commit" in v
        }
    raise ValueError("manifest must map fixture names to {uri, commit} objects")


def default_selections_for_fixture(name: str, entry: dict) -> list[dict]:
    if "selections" in entry and entry["selections"]:
        return entry["selections"]
    kind = entry.get("kind", "")
    if name in ("contiguous", "compressed_chunked") or kind.startswith("synthetic"):
        return [dict(s) for s in SYNTHETIC_SELECTIONS]
    if name.startswith("atl03") or kind.startswith("atl03"):
        if "dataset_length" not in entry:
            raise ValueError(f"fixture {name!r} requires selections or dataset_length")
        length = int(entry["dataset_length"])
        return atl03_selections_for_length(length)
    raise ValueError(f"fixture {name!r} has no 'selections' and is not a built-in synthetic or atl03 fixture")


def replay_manifest(args: argparse.Namespace, output_dir: Path) -> dict:
    manifest_path = Path(args.replay).resolve()
    raw = json.loads(manifest_path.read_text(encoding="utf-8"))
    fixtures = parse_manifest_fixtures(raw)
    if not fixtures:
        raise ValueError(f"no valid {{uri, commit}} fixtures found in {manifest_path}")

    runner = Runner(args, output_dir, mode="replay")
    outputs_by_fixture: dict[str, dict[str, str]] = {}
    replayed_summary: dict[str, dict] = {}

    with tempfile.TemporaryDirectory() as td:
        synth_refs: dict[str, Path] = {}
        need_synth_ref = (
            not args.no_sec2
            and any(
                (name in ("contiguous", "compressed_chunked") or entry.get("kind", "").startswith("synthetic"))
                and not (entry.get("source_h5") and Path(entry["source_h5"]).is_file())
                for name, entry in fixtures.items()
            )
        )
        if need_synth_ref:
            synth_refs = make_synthetic_fixtures(Path(td) / "sec2_ref")

        for name, entry in fixtures.items():
            uri = str(entry["uri"])
            commit = str(entry["commit"])
            region = entry.get("region") or args.region
            loopback_port = entry.get("loopback_port") if "loopback_port" in entry else args.loopback_port
            page_buf = None
            if entry.get("kind", name).startswith("atl03"):
                page_buf = entry.get("page_buffer_size") or args.page_buffer_size
            selections = default_selections_for_fixture(name, entry)
            if len(selections) < 2:
                raise ValueError(f"fixture {name!r} must define at least two selection patterns")

            sec2_h5: Path | None = None
            if not args.no_sec2 and entry.get("kind") != "atl03_child" and name != "atl03_child":
                if entry.get("source_h5") and Path(entry["source_h5"]).is_file():
                    sec2_h5 = Path(entry["source_h5"]).resolve()
                elif name in synth_refs:
                    sec2_h5 = synth_refs[name]

            outputs_by_fixture[name] = {}
            for sel in selections:
                sname = sel["name"]
                if sec2_h5 is None and not sel.get("expected_sha256"):
                    raise ValueError(f"replay requires sec2 or expected_sha256 for {name}/{sname}")
                sargs = sel["args"]
                obj_norm, rec = runner.dump_objstore(
                    name,
                    sname,
                    sargs,
                    uri,
                    commit,
                    region=region,
                    loopback_port=loopback_port,
                    page_buffer_size=page_buf,
                )
                checks = []
                if sec2_h5 is not None:
                    sec2_norm = runner.dump_sec2(name, sname, sargs, sec2_h5)
                    if obj_norm != sec2_norm:
                        raise RuntimeError(f"replay sec2 mismatch on {name}/{sname}")
                    checks.append("matches_sec2")
                if sel.get("expected_sha256"):
                    if rec["output_sha256"] != sel["expected_sha256"]:
                        raise RuntimeError(f"replay expected_sha256 mismatch on {name}/{sname}")
                    checks.append("matches_expected_sha256")
                outputs_by_fixture[name][sname] = obj_norm
                rec["verified"] = True
                rec["comparison"] = "+".join(checks)
                runner.log_record(rec)

            replayed_summary[name] = {
                "commit": commit,
                "selections": [s["name"] for s in selections],
                "uri": uri,
            }

    if "contiguous" in outputs_by_fixture and "compressed_chunked" in outputs_by_fixture:
        common = set(outputs_by_fixture["contiguous"]).intersection(outputs_by_fixture["compressed_chunked"])
        for sname in sorted(common):
            if outputs_by_fixture["contiguous"][sname] != outputs_by_fixture["compressed_chunked"][sname]:
                raise RuntimeError(f"replay contiguous vs compressed_chunked mismatch on {sname}")

    if "atl03_parent" in outputs_by_fixture and "atl03_child" in outputs_by_fixture:
        child_entry = fixtures["atl03_child"]
        for sel in default_selections_for_fixture("atl03_child", child_entry):
            sname = sel["name"]
            if sname not in outputs_by_fixture["atl03_parent"]:
                continue
            role = sel.get("role") or ("near" if sname.startswith("near") else "distant")
            if role == "near":
                verify_atl03_child_near(
                    outputs_by_fixture["atl03_parent"][sname],
                    outputs_by_fixture["atl03_child"][sname],
                    near_count(sel),
                )
            elif outputs_by_fixture["atl03_child"][sname] != outputs_by_fixture["atl03_parent"][sname]:
                raise RuntimeError(f"replay ATL03 child distant data mismatch on {sname}")

    return {
        "created_utc": utc_now(),
        "fixtures": replayed_summary,
        "mode": "replay",
        "results_jsonl": str((output_dir / "results.jsonl").resolve()),
        "schema": "objstore-workloads-v1",
        "source_manifest": str(manifest_path),
        "vfd_policy": args.vfd_policy,
    }


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        prog="workloads.py",
        description=__doc__,
        allow_abbrev=False,
    )
    parser.add_argument("--output", required=True, metavar="DIR", help="External output directory for fixtures, stores, and JSONL results")
    parser.add_argument("--replay", metavar="MANIFEST", help="Read-only replay against existing local or S3 stores from a JSON manifest")
    parser.add_argument("--h5objstore", metavar="BIN", help="Path to h5objstore binary (required for offline import mode)")
    parser.add_argument("--plugin-dir", metavar="DIR", help="Directory containing libh5fd_objstore.so (defaults to <h5objstore-dir>/plugins)")
    parser.add_argument("--h5dump", required=True, metavar="BIN", help="Path to HDF5 2.4 h5dump binary")
    parser.add_argument("--ld-library-path", metavar="PATH", help="LD_LIBRARY_PATH for h5dump and helper (defaults to <h5dump-dir>)")
    parser.add_argument("--vfd-policy", default=DEFAULT_VFD_POLICY, help=f"Readonly VFD options appended after commit= (default: {DEFAULT_VFD_POLICY})")
    parser.add_argument("--region", metavar="REGION", help="S3 bucket region for s3:// replay URIs when not specified per fixture")
    parser.add_argument("--loopback-port", type=int, metavar="PORT", help="Optional loopback HTTP port for local S3 emulator tests")
    parser.add_argument("--page-buffer-size", type=int, metavar="BYTES", help="Optional h5dump --page-buffer-size in bytes (for PAGE-allocated ATL03 files)")
    parser.add_argument("--atl03", metavar="FILE", help="Optional ATL03 HDF5 file to import and verify")
    parser.add_argument("--workload-child", metavar="BIN", help="ATL03 helper, defaults to workload_child beside h5objstore")
    parser.add_argument("--skip-synthetic", action="store_true", help="Skip synthetic fixtures when running only --atl03")
    parser.add_argument("--no-sec2", action="store_true", help="Skip local sec2 baseline comparison during remote replay")
    parser.add_argument("--timeout", type=int, default=300, metavar="SEC", help="Per-command timeout in seconds (default: 300)")

    args = parser.parse_args(argv)
    if not args.plugin_dir:
        if args.h5objstore:
            args.plugin_dir = str(Path(args.h5objstore).resolve().parent / "plugins")
        else:
            parser.error("--plugin-dir is required when --h5objstore is omitted")
    if not args.ld_library_path:
        args.ld_library_path = os.environ.get("LD_LIBRARY_PATH") or str(Path(args.h5dump).resolve().parent)
    if not args.replay and args.skip_synthetic and not args.atl03:
        parser.error("nothing to run: --skip-synthetic requires --atl03")
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    output_dir = Path(args.output).resolve()
    if output_dir.exists() and any(output_dir.iterdir()):
        print(f"error: output directory {output_dir} already exists and is not empty", file=sys.stderr)
        return 2
    output_dir.mkdir(mode=0o700, parents=True, exist_ok=True)

    summary = replay_manifest(args, output_dir) if args.replay else run_offline_suite(args, output_dir)
    manifest_out = output_dir / ("replay_summary.json" if args.replay else "manifest.json")
    tmp_out = output_dir / (manifest_out.name + ".tmp")
    tmp_out.write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    tmp_out.rename(manifest_out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
