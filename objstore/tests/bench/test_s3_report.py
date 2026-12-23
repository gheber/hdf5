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
                     [LIVE[0], "bad/bucket", "us-east-2"], [LIVE[0], "bucket", "us-west-2"]):
            with self.subTest(args=args):
                refusal(self, "bench_s3_live", args, b"usage: bench_s3_live --allow-live-s3-read BUCKET us-east-2\n")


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


class Report(unittest.TestCase):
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
        for key, total in (("s3_read_total_calls", 324), ("response_2xx_bytes", 296316), ("s3_put_total_calls", 0)):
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
        self.assertEqual(summary[-1]["response_2xx_bytes"], "74079")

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
        refusal(self, "bench_s3_loopback", [LIVE[0], LIVE[2], LIVE[4]], b"usage: bench_s3_loopback (no arguments)\n")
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
        for i, (payload, status) in enumerate(((self.raw, 1), (self.raw[:300], 0), (b"private-stdout", 0), (self.raw, 0))):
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


if __name__ == "__main__":
    # Never discover live tests by default. Manual mode only checks usage errors.
    suite = LiveRefusals if sys.argv[1:] == ["--live-refusals"] else Report
    unittest.main(argv=[sys.argv[0]], defaultTest=suite.__name__)
