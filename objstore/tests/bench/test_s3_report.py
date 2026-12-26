"""Offline report regression. The live target is never run by CTest."""

import csv
import hashlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from decimal import Decimal
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "bench"))
import s3_report as report

BUILD = Path(sys.argv.pop(1)).resolve()
LIVE = ["--allow-live-s3-read", "--bucket", "private-bucket", "--region", "us-east-2", "--profile", "private-user"]
ENV = {"PATH": os.defpath, "HOME": "/nonexistent", "AWS_EC2_METADATA_DISABLED": "true"}


def refusal(test, binary, args, usage):
    result = subprocess.run([BUILD / binary, *args], env=ENV, capture_output=True, timeout=5)
    test.assertEqual((result.returncode, result.stdout, result.stderr), (2, b"", usage))


class LiveRefusals(unittest.TestCase):
    def test_usage_only(self):
        for args in ([], ["bucket", "us-east-2"], ["--wrong", "bucket", "us-east-2"],
                     [LIVE[0], "bad/bucket", "us-east-2"], [LIVE[0], "bucket", "us-west-2"],
                     [LIVE[0], "bucket", "us-east-2", "--sweeps"],
                     [LIVE[0], "bucket", "us-east-2", "--cache"],
                     ["--wrong", "bucket", "us-east-2", "--sweep"]):
            with self.subTest(args=args):
                refusal(self, "bench_s3_live", args, b"usage: bench_s3_live --allow-live-s3-read BUCKET us-east-2 [--sweep]\n")


def invoke(build, out, *args):
    # A hostile ambient profile and provider overrides must not enter either child.
    env = dict(ENV, AWS_PROFILE="private-ambient", AWS_ACCESS_KEY_ID="private-key",
               AWS_SECRET_ACCESS_KEY="private-secret", AWS_SESSION_TOKEN="private-token",
               AWS_CONFIG_FILE="private-config", AWS_SHARED_CREDENTIALS_FILE="private-creds",
               HTTPS_PROXY="private-proxy", HDF5_DRIVER="private-driver", OBJSTORE_TRIALS="9")
    return subprocess.run([sys.executable, "-B", report.RUNNER, "--build-dir", build, "--output", out, *args],
                          env=env, capture_output=True, timeout=190)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


# The loopback seed writes a bitmap leaf with nine pages. The pinned live leaf is dense.
LOOPBACK_LEAF = 32 + 32 + 9 * 48
LIVE_LEAF = 32 + 256 * 48
# Open fetches the commit, leaf, pack header and page zero with its CRC (four times without cache).
PAGE_BYTES = 4096 + 4
CACHED_OPEN = 195 + LOOPBACK_LEAF + 64 + PAGE_BYTES
LOOPBACK_OPEN = CACHED_OPEN + 3 * PAGE_BYTES
BASELINE_BYTES = LOOPBACK_OPEN + (1 + 1 + 9) * PAGE_BYTES
SWEEP_BYTES = LOOPBACK_OPEN + (1 + 2 + 1 + 2 + 16 + 1 + 9) * PAGE_BYTES


def live_samples(test, raw, sweep=False):
    # Only the open body size differs. Neither mode may accept the other fixture.
    rows = list(csv.reader(io.StringIO(raw.decode())))
    body = rows[0].index("response_2xx_bytes")
    for row in rows[1:]:
        if row[1] == "open":
            test.assertEqual(int(row[body]), LOOPBACK_OPEN)
            row[body] = str(LOOPBACK_OPEN - LOOPBACK_LEAF + LIVE_LEAF)
    out = io.StringIO()
    csv.writer(out, lineterminator="\n").writerows(rows)
    dense = out.getvalue().encode()
    with test.assertRaises(ValueError):
        report.samples(raw, sweep, live=True)
    with test.assertRaises(ValueError):
        report.samples(dense, sweep)
    return dense


def check_cached(test, raw, *flags):
    run = subprocess.run([BUILD / "bench_s3_loopback", *flags, "--cache"], env=ENV,
                         capture_output=True, check=True, timeout=180)
    test.assertFalse(run.stderr)
    control = list(csv.DictReader(io.StringIO(raw.decode())))
    cached = list(csv.DictReader(io.StringIO(run.stdout.decode())))
    test.assertEqual(len(control), len(cached))
    # HEADs, total requests, response bytes. All nine pages fit in the cache.
    # One pack HEAD per homogeneous run within a read. Cold runs also fetch data and CRCs.
    one_page = (1, 3, 4100)
    two_pages = (1, 3, 8200)
    warm_run = (1, 1, 0)
    expected = {"open": (6, 11, CACHED_OPEN), "full": (4, 8, 28700),
                "slab_cold": one_page, "slab_repeat": warm_run,
                "within64": one_page, "straddle64": two_pages,
                "aligned4k": one_page, "shifted4k": two_pages,
                "small16x64": (16, 18, 4100), "contig1024": one_page,
                "full32k": warm_run, "close": (0, 0, 0)}
    counts = ("s3_head_200_calls", "s3_read_total_calls", "response_2xx_bytes")
    for before, after in zip(control, cached):
        for key in ("trial", "phase", "logical_bytes", "file_offset"):
            test.assertEqual(before.get(key), after.get(key))
        phase = before["phase"]
        with test.subTest(trial=after["trial"], phase=phase):
            for key in ("s3_put_total_calls", "s3_get_404_calls", "s3_read_other_calls",
                        "request_body_bytes", "response_4xx_bytes"):
                test.assertEqual(after[key], "0", key)
            test.assertEqual(after["s3_http_total_calls"], after["s3_read_total_calls"])
            test.assertEqual(after["s3_get_200_calls"], before["s3_get_200_calls"])
            test.assertEqual(sum(int(after[k]) for k in ("s3_head_200_calls", "s3_get_200_calls", "s3_get_206_calls")),
                             int(after["s3_read_total_calls"]))
            test.assertEqual(tuple(int(after[k]) for k in counts), expected[phase])


class Report(unittest.TestCase):
    def test_cached(self):
        check_cached(self, self.raw)

    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(dir=BUILD, prefix="private-path-")
        cls.addClassCleanup(temp.cleanup)
        cls.root = Path(temp.name)
        cls.out = cls.root / "report"
        result = invoke(BUILD, cls.out)
        if result.returncode or result.stderr or result.stdout:
            raise AssertionError("default loopback report failed or printed diagnostics")
        cls.raw = (cls.out / "samples.csv").read_bytes()
        cls.cache = (BUILD / "CMakeCache.txt").read_bytes()

    def test_report(self):
        manifest = json.loads((self.out / "manifest.json").read_bytes())
        self.assertEqual(manifest["mode"], "loopback")
        self.assertEqual(manifest["binary"], "bench_s3_loopback")
        self.assertEqual(manifest["warmup_trial"], 0)
        self.assertEqual(manifest["measured_trials"], [1, 2, 3])
        self.assertRegex(manifest["source"]["commit"], r"^[a-f0-9]{40}$")
        self.assertIsInstance(manifest["source"]["dirty"], bool)
        self.assertLess(manifest["start_utc"], manifest["end_utc"])
        for name, path in (("runner", report.RUNNER), ("binary", BUILD / "bench_s3_loopback"),
                           ("cmake_cache", BUILD / "CMakeCache.txt")):
            self.assertEqual(manifest[name + "_sha256"], digest(path))
        for name in ("samples.csv", "summary.csv"):
            self.assertEqual(manifest["files"][name]["sha256"], digest(self.out / name))
        pricing = manifest["pricing"]
        self.assertIn("modeled", pricing["basis"])
        self.assertEqual(pricing["usd_per_get_or_head"], "0.0000004000")
        self.assertEqual(pricing["measured_session"], {"requests": 81, "usd": "0.0000324000"})
        self.assertEqual(pricing["measured_trials"], {"requests": 243, "usd": "0.0000972000"})
        self.assertEqual(pricing["full_run_including_warmup"], {"requests": 324, "usd": "0.0001296000"})
        rows = list(csv.DictReader(io.StringIO(self.raw.decode())))
        self.assertEqual(len(rows), 20)
        for key, total in (("s3_read_total_calls", 324), ("response_2xx_bytes", 4 * BASELINE_BYTES), ("s3_put_total_calls", 0)):
            self.assertEqual(sum(int(r[key]) for r in rows), total)
        summary = list(csv.DictReader((self.out / "summary.csv").read_text().splitlines()))
        self.assertEqual([r["phase"] for r in summary], ["open", "slab_cold", "slab_repeat", "full", "close", "session"])
        for line in summary:
            phase = line["phase"]
            for timer in report.TIMERS:
                values = [line[f"{timer}_{stat}"] for stat in ("min", "median", "max")]
                if phase == "session" and timer.startswith("ttfb_"):
                    self.assertEqual(values, [""] * 3)
                    continue
                sums = [sum(int(r[timer]) for r in rows if r["trial"] == t and phase in ("session", r["phase"]))
                        for t in ("1", "2", "3")]
                self.assertEqual(list(map(int, values)), sorted(sums))
        self.assertEqual(summary[-1]["request_usd"], "0.0000324000")
        self.assertEqual(summary[-1]["response_2xx_bytes"], str(BASELINE_BYTES))

    def test_session_median_is_not_sum_of_medians(self):
        trials = report.samples(self.raw)
        for i, trial in enumerate(trials):
            for j, phase in enumerate(trial):
                elapsed = 9000 if i == 0 else 100 + 500 * (i == j + 1)
                trial[phase] = (0, 0, 0, 0, elapsed)
        data, _ = report.summary(trials)
        rows = list(csv.DictReader(data.decode().splitlines()))
        self.assertEqual(rows[0]["elapsed_ns_median"], "100")
        self.assertEqual(rows[-1]["elapsed_ns_median"], "1000")

    def test_bad_samples(self):
        lines = self.raw.splitlines(keepends=True)
        for bad in (self.raw[:-1], self.raw + b"\n", self.raw + b"private-error", self.raw.replace(b"trial", b"phase"),
                    b"".join(lines[:-1]), b"".join(lines[:2] + [lines[3], lines[2]] + lines[4:])):
            with self.assertRaises(ValueError):
                report.samples(bad)
        def reject(index, column, value):
            fields = lines[index].rstrip().split(b",")
            fields[column] = value
            with self.subTest(row=index, column=column, value=value), self.assertRaises(ValueError):
                report.samples(self.raw.replace(lines[index], b",".join(fields) + b"\n"))
        for column in range(17):
            reject(1, column, b"1" if column != 1 else b"full")
        for column in range(17, 22):
            reject(6, column, b"0")
            reject(5, column, b"1" if column != 21 else b"0")
        for value in (b"-1", b"01", b"1.5", b"1 ", b"1e6", b"\xff", b"", b"180000000000"):
            reject(20, -1, value)
        reject(2, 19, b"1")  # p95 below median
        reject(2, 20, lines[2].split(b",")[19])  # p95 alone consumes all stream time
        reject(2, 21, lines[2].split(b",")[20])  # acquisition plus stream exceeds elapsed

    def test_build_guards(self):
        report.check_build(self.cache, BUILD, False)
        with self.assertRaises(ValueError):
            report.check_build(self.cache, BUILD, True)
        for flag in (b"OBJSTORE_LIVE_S3_READ", b"OBJSTORE_LIVE_S3_SMOKE", b"OBJSTORE_LIVE_S3_BENCH",
                     b"OBJSTORE_WITH_S3", b"OBJSTORE_ENABLE_TEST_HOOKS", b"OBJSTORE_WITH_HDF5", b"CMAKE_BUILD_TYPE"):
            line = next(line for line in self.cache.splitlines() if line.startswith(flag + b":"))
            for bad in (b"", line + b"\n" + line, line.split(b"=")[0] + (b"=ON" if line.endswith(b"OFF") else b"=OFF")):
                with self.subTest(flag=flag), self.assertRaises(ValueError):
                    report.check_build(self.cache.replace(line, bad), BUILD, False)

    def test_usage(self):
        refusal(self, "bench_s3_loopback", [LIVE[0], LIVE[2], LIVE[4]], b"usage: bench_s3_loopback [--sweep] [--cache]\n")
        out = self.root / "unused"
        for args in (LIVE[1:], LIVE[:1], LIVE[:1] + LIVE[3:], LIVE[:3] + LIVE[5:], LIVE[:-2],
                     ["--allow-live", *LIVE[1:]], [*LIVE[:-1], ""], [*LIVE[:4], "private-region", *LIVE[5:]],
                     [*LIVE, "--bucket", "other"], [*LIVE[:2], "bad/bucket", *LIVE[3:]], ["--private-unknown"]):
            result = invoke(BUILD, out, *args)
            self.assertEqual(result.returncode, 2)
            self.assertTrue(result.stderr.startswith(b"usage: s3_report.py"))
            self.assertNotIn(b"private-", result.stderr + result.stdout)
            self.assertFalse(out.exists())
        self.assertEqual(invoke(BUILD, out, *LIVE).returncode, 1)  # Offline cache, even with full opt-in.
        self.assertFalse(out.exists())

    def test_fake_child(self):
        # Only a local script ever gets valid live arguments; it has no networking code.
        build = self.root / "fake"
        build.mkdir()
        (build / "CMakeCache.txt").write_bytes(self.cache.replace(bytes(BUILD), bytes(build)).replace(
            b"OBJSTORE_LIVE_S3_BENCH:BOOL=OFF", b"OBJSTORE_LIVE_S3_BENCH:BOOL=ON"))
        child = build / "bench_s3_live"
        child.write_text(f'''#!{sys.executable} -I
import os, sys
from pathlib import Path
with open('attempts', 'a') as f: f.write('x')
assert sys.argv[1:] == ['--allow-live-s3-read', 'private-bucket', 'us-east-2']
assert os.environ['AWS_PROFILE'] == 'private-user'
assert os.environ['AWS_EC2_METADATA_DISABLED'] == 'true'
assert set(os.environ) <= {{'HOME', 'PATH', 'LC_ALL', 'AWS_PROFILE', 'AWS_EC2_METADATA_DISABLED'}}
print('private-stderr', file=sys.stderr)
sys.stdout.buffer.write(Path('reply').read_bytes())
sys.exit(int(Path('status').read_text()))
''')
        child.chmod(0o700)
        self.assertEqual(invoke(build, self.root / "wrong-mode").returncode, 1)
        self.assertFalse((build / "attempts").exists())
        dense = live_samples(self, self.raw)
        for i, (payload, status) in enumerate(((dense, 1), (dense[:300], 0), (b"private-stdout", 0), (dense, 0))):
            (build / "reply").write_bytes(payload)
            (build / "status").write_text(str(status))
            out = self.root / str(i)
            result = invoke(build, out, *LIVE)
            self.assertNotIn(b"private-", result.stdout + result.stderr)
            self.assertEqual((build / "attempts").read_text(), "x" * (i + 1))
            self.assertEqual(result.returncode, int(i != 3))
            self.assertEqual((out / "manifest.json").exists(), i == 3)
            for path in out.iterdir():
                self.assertNotIn(b"private-", path.read_bytes())
        self.assertEqual(json.loads((out / "manifest.json").read_bytes())["mode"], "live")
        self.assertEqual(invoke(build, out, *LIVE).returncode, 1)
        self.assertEqual((build / "attempts").read_text(), "xxxx")

    def test_publish_failure(self):
        out = self.root / "incomplete"
        with patch.object(report, "provenance", return_value={}), patch.object(subprocess, "run") as run, \
                patch.object(Path, "rename", side_effect=OSError("private-path")), \
                patch("sys.stderr", new_callable=io.StringIO) as stderr:
            run.return_value.stdout = self.raw
            self.assertEqual(report.main(["--build-dir", str(BUILD), "--output", str(out)]), 1)
        self.assertTrue((out / "summary.csv").exists())
        self.assertFalse((out / "manifest.json").exists())
        self.assertNotIn("private-", stderr.getvalue())

    def test_timeout(self):
        out = self.root / "timeout"
        error = subprocess.TimeoutExpired("private-command", 180, stderr=b"private-stderr")
        with patch.object(report, "provenance", return_value={}), patch.object(subprocess, "run", side_effect=error) as run, \
                patch("sys.stderr", new_callable=io.StringIO) as stderr:
            self.assertEqual(report.main(["--build-dir", str(BUILD), "--output", str(out)]), 1)
        run.assert_called_once()
        self.assertEqual(run.call_args.kwargs["timeout"], 180)
        self.assertEqual(run.call_args.kwargs["env"], dict(ENV, LC_ALL="C"))
        self.assertNotIn("private-", stderr.getvalue())
        self.assertFalse((out / "manifest.json").exists())


class Sweep(unittest.TestCase):
    """The opt-in --sweep experiment: loopback only; the live binary is never run."""

    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(dir=BUILD, prefix="private-path-")
        cls.addClassCleanup(temp.cleanup)
        cls.root = Path(temp.name)
        cls.out = cls.root / "sweep"
        result = invoke(BUILD, cls.out, "--sweep")
        if result.returncode or result.stderr or result.stdout:
            raise AssertionError("loopback sweep failed or printed diagnostics")
        cls.raw = (cls.out / "samples.csv").read_bytes()
        cls.cache = (BUILD / "CMakeCache.txt").read_bytes()
        cls.rows = list(csv.DictReader(io.StringIO(cls.raw.decode())))

    def test_report(self):
        manifest = json.loads((self.out / "manifest.json").read_bytes())
        self.assertEqual((manifest["mode"], manifest["experiment"]), ("loopback", "sweep"))
        self.assertEqual(manifest["warmup_trial"], 0)
        self.assertEqual(manifest["measured_trials"], list(range(1, 8)))
        for name in ("samples.csv", "summary.csv"):
            self.assertEqual(manifest["files"][name]["sha256"], digest(self.out / name))
        for name, path in (("runner", report.RUNNER), ("binary", BUILD / "bench_s3_loopback")):
            self.assertEqual(manifest[name + "_sha256"], digest(path))
        pricing = manifest["pricing"]
        self.assertIn("modeled", pricing["basis"])
        self.assertEqual(pricing["measured_session"], {"requests": 186, "usd": "0.0000744000"})
        self.assertEqual(pricing["measured_trials"], {"requests": 1302, "usd": "0.0005208000"})
        self.assertEqual(pricing["full_run_including_warmup"], {"requests": 1488, "usd": "0.0005952000"})
        # Fixed hard bounds: the benchmark admits at most 2048 requests, so the worst case stays far
        # below one cent at the modeled request price.
        self.assertLess(2048 * report.RATE, Decimal("0.001"))
        self.assertEqual(len(self.rows), 8 * 9)
        for key, total in (("s3_read_total_calls", 1488), ("response_2xx_bytes", 8 * SWEEP_BYTES), ("s3_put_total_calls", 0),
                           ("request_body_bytes", 0), ("s3_get_404_calls", 0), ("s3_read_other_calls", 0)):
            self.assertEqual(sum(int(r[key]) for r in self.rows), total)
        summary = list(csv.DictReader((self.out / "summary.csv").read_text().splitlines()))
        self.assertEqual([r["phase"] for r in summary], [*report.SWEEP_PHASES, "session"])
        for line in summary:
            phase = line["phase"]
            for timer in report.TIMERS:
                values = [line[f"{timer}_{stat}"] for stat in ("min", "median", "max")]
                if phase == "session" and timer.startswith("ttfb_"):
                    self.assertEqual(values, [""] * 3)
                    continue
                sums = sorted(sum(int(r[timer]) for r in self.rows if r["trial"] == str(t) and phase in ("session", r["phase"]))
                              for t in range(1, 8))
                self.assertEqual(list(map(int, values)), [sums[0], sums[3], sums[-1]])  # min, median of 7, max
        self.assertEqual(summary[-1]["request_usd"], "0.0000744000")
        self.assertEqual(summary[-1]["response_2xx_bytes"], str(SWEEP_BYTES))

    def test_cached(self):
        check_cached(self, self.raw, "--sweep")

    def test_geometry(self):
        phases = report.SWEEP_PHASES
        page = 4096
        # Offsets from the benchmark: equal 64 byte reads, one inside a page and one across a boundary.
        within, straddle = report.SWEEP_OFFSETS["within64"], report.SWEEP_OFFSETS["straddle64"]
        self.assertEqual(within // page, (within + 63) // page)
        self.assertEqual(straddle // page + 1, (straddle + 63) // page)
        self.assertEqual(phases["within64"][0], phases["straddle64"][0])
        self.assertLess(phases["within64"][1], phases["straddle64"][1])
        self.assertEqual(report.SWEEP_OFFSETS["aligned4k"] % page, 0)
        self.assertEqual(report.SWEEP_OFFSETS["shifted4k"] % page, 4)
        self.assertEqual(phases["aligned4k"][0], phases["shifted4k"][0])
        self.assertLess(phases["aligned4k"][1], phases["shifted4k"][1])
        self.assertEqual(phases["small16x64"][0], phases["contig1024"][0])  # equal lengths, disjoint pages
        self.assertGreater(phases["small16x64"][4], phases["contig1024"][4])
        self.assertEqual(phases["full32k"][0], 32768)
        # Every measured read lies inside the 32 KiB dataset that starts at file byte 2048.
        for name, offset in report.SWEEP_OFFSETS.items():
            if phases[name][0]:
                self.assertTrue(2048 <= offset and offset + phases[name][0] <= 2048 + 32768, name)
        # The CSV rows carry the same offsets.
        for r in self.rows:
            self.assertEqual(int(r["file_offset"]), report.SWEEP_OFFSETS[r["phase"]])

    def test_bad_samples(self):
        lines = self.raw.splitlines(keepends=True)
        for bad in (self.raw[:-1], self.raw + b"\n", self.raw + b"private-error", self.raw.replace(b"trial", b"phase"),
                    b"".join(lines[:-1]), b"".join(lines[:2] + [lines[3], lines[2]] + lines[4:])):
            with self.assertRaises(ValueError):
                report.samples(bad, True)
        with self.assertRaises(ValueError):
            report.samples(self.raw)  # The baseline parser must not accept the sweep.
        def reject(index, column, value):
            fields = lines[index].rstrip().split(b",")
            fields[column] = value
            with self.subTest(row=index, column=column, value=value), self.assertRaises(ValueError):
                report.samples(self.raw.replace(lines[index], b",".join(fields) + b"\n"), True)
        for column in range(18):  # a counted, non-timing column, including file_offset
            reject(2, column, b"1" if column != 1 else b"full32k")
        reject(len(lines) - 1, -1, b"180000000000")
        reject(len(lines) - 1, 3, b"1")

    def test_guards(self):
        for binary, args in (("bench_s3_loopback", ["--cache", "--cache"]),
                             ("bench_s3_loopback", ["--sweep", "--sweep"]), ("bench_s3_loopback", ["--sweeps"]),
                             ("bench_s3_loopback", ["--sweep", "x"]), ("bench_s3_loopback", [LIVE[0], "--sweep"])):
            refusal(self, binary, args, b"usage: bench_s3_loopback [--sweep] [--cache]\n")
        out = self.root / "unused"
        for args in (["--sweep", "--sweep"], ["--sweep", *LIVE[1:]], ["--sweep=1"], ["--swee"]):
            result = invoke(BUILD, out, *args)
            self.assertEqual(result.returncode, 2)
            self.assertTrue(result.stderr.startswith(b"usage: s3_report.py"))
            self.assertNotIn(b"private-", result.stderr + result.stdout)
            self.assertFalse(out.exists())
        self.assertEqual(invoke(BUILD, out, "--sweep", *LIVE).returncode, 1)  # Offline cache, even with full opt-in.
        self.assertFalse(out.exists())

    def test_fake_live_child(self):
        # The only live-mode child is a local script; it sees exactly the opt-ins plus --sweep.
        build = self.root / "fake"
        build.mkdir()
        (build / "CMakeCache.txt").write_bytes(self.cache.replace(bytes(BUILD), bytes(build)).replace(
            b"OBJSTORE_LIVE_S3_BENCH:BOOL=OFF", b"OBJSTORE_LIVE_S3_BENCH:BOOL=ON"))
        child = build / "bench_s3_live"
        child.write_text(f'''#!{sys.executable} -I
import sys
from pathlib import Path
with open('attempts', 'a') as f: f.write('x')
assert sys.argv[1:] == ['--allow-live-s3-read', 'private-bucket', 'us-east-2', '--sweep']
sys.stdout.buffer.write(Path('reply').read_bytes())
''')
        child.chmod(0o700)
        dense = live_samples(self, self.raw, sweep=True)
        (build / "reply").write_bytes(dense[:300])
        self.assertEqual(invoke(build, self.root / "short", "--sweep", *LIVE).returncode, 1)
        (build / "reply").write_bytes(dense)
        out = self.root / "live"
        self.assertEqual(invoke(build, out, "--sweep", *LIVE).returncode, 0)
        self.assertEqual((build / "attempts").read_text(), "xx")
        manifest = json.loads((out / "manifest.json").read_bytes())
        self.assertEqual((manifest["mode"], manifest["experiment"]), ("live", "sweep"))
        self.assertEqual(manifest["pricing"]["basis"], "live reads")
        for path in out.iterdir():
            self.assertNotIn(b"private-", path.read_bytes())


if __name__ == "__main__":
    # Never discover live tests by default. Manual mode only checks usage errors.
    suites = [LiveRefusals] if sys.argv[1:] == ["--live-refusals"] else [Report, Sweep]
    unittest.main(argv=[sys.argv[0]], defaultTest=[suite.__name__ for suite in suites])
