"""Offline unit and CLI regression tests for objstore/tools/s3_contract.py."""

from __future__ import annotations

import ast
import copy
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TOOLS_DIR = Path(__file__).resolve().parents[2] / "tools"
SCRIPT = TOOLS_DIR / "s3_contract.py"
sys.path.insert(0, str(TOOLS_DIR))
import s3_contract as contract  # noqa: E402

BUCKET = "example-objstore-m83"
ACCOUNT_ID = "123456789012"
REGION = "us-east-2"
PREFIX = "experiments/publish/1797980844724749545"
SHA256 = "a" * 64

SANITIZED_ENV = {
    "PATH": os.defpath,
    "LC_ALL": "C",
    "HOME": "/nonexistent",
    "AWS_EC2_METADATA_DISABLED": "true",
    "AWS_PROFILE": "private-profile",
    "AWS_ACCESS_KEY_ID": "private-access-key",
    "AWS_SECRET_ACCESS_KEY": "private-secret-key",
    "AWS_SESSION_TOKEN": "private-session-token",
}


def valid_target() -> contract.ContractTarget:
    return contract.make_target(BUCKET, ACCOUNT_ID, REGION, PREFIX)


def valid_evidence(**overrides: object) -> dict:
    doc = {
        "schema_version": 1,
        "bucket": BUCKET,
        "account_id": ACCOUNT_ID,
        "region": REGION,
        "prefix": PREFIX,
        "bucket_type": "general-purpose",
        "versioning": "enabled",
        "dedicated_bucket": True,
        "dedicated_prefix": True,
        "no_prefix_reuse": True,
        "lifecycle_absent": True,
        "replication_absent": True,
        "control_plane_separated": True,
        "bucket_owner_enforced": True,
        "public_access_blocked": True,
    }
    doc.update(overrides)
    return doc


def valid_policy() -> dict:
    return contract.generate_policy(
        BUCKET,
        PREFIX,
        account_id=ACCOUNT_ID,
        region=REGION,
    )


def arn_matches_s3_object(resource_arn: str, bucket: str, key: str) -> bool:
    """Fixed offline check for exact or ``<prefix>/*`` S3 object ARN coverage."""
    prefix = f"arn:aws:s3:::{bucket}/"
    if not resource_arn.startswith(prefix):
        return False
    pattern = resource_arn[len(prefix):]
    if pattern.endswith("/*") and "*" not in pattern[:-2]:
        stem = pattern[:-1]  # includes trailing '/'
        return key.startswith(stem)
    if "*" not in pattern:
        return key == pattern
    raise AssertionError(f"unexpected wildcard pattern: {resource_arn}")


class OfflineIsolationTests(unittest.TestCase):
    def test_no_network_sdk_or_subprocess_imports(self) -> None:
        tree = ast.parse(SCRIPT.read_text(encoding="utf-8"), filename=str(SCRIPT))
        forbidden = {
            "boto3",
            "botocore",
            "http",
            "requests",
            "socket",
            "ssl",
            "subprocess",
            "urllib",
            "urllib3",
        }
        imported: set[str] = set()
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    imported.add(alias.name.split(".")[0])
            elif isinstance(node, ast.ImportFrom) and node.module:
                imported.add(node.module.split(".")[0])
        self.assertTrue(imported.isdisjoint(forbidden), imported & forbidden)

    def test_module_docstring_documents_scope_invocation_and_limits(self) -> None:
        doc = contract.__doc__ or ""
        for heading in ("Scope", "Invocation", "Limits"):
            self.assertIn(heading, doc)
        for topic in (
            "If-None-Match: *",
            "single PUT only",
            "multipart initiation",
            "lifecycle_absent",
            "replication_absent",
            "control_plane_separated",
            "no_prefix_reuse",
            "not a general AWS IAM policy evaluator",
            "read-only",
        ):
            self.assertIn(topic, doc)


class PositiveContractTests(unittest.TestCase):
    def test_shared_resource_list_is_not_a_cycle(self) -> None:
        policy = valid_policy()
        statements = policy["Statement"]
        statements[1]["Resource"] = statements[0]["Resource"]
        contract.check_policy(policy, bucket=BUCKET, prefix=PREFIX)

    def test_generated_policy_structure_and_prefix_coverage(self) -> None:
        rendered = contract.render_policy(
            BUCKET,
            PREFIX,
            account_id=ACCOUNT_ID,
            region=REGION,
        )
        self.assertTrue(rendered.endswith("\n"))
        self.assertLessEqual(len(rendered.encode("utf-8")), contract.MAX_POLICY_BYTES)
        self.assertEqual(
            rendered,
            contract.render_policy(BUCKET, PREFIX, account_id=ACCOUNT_ID, region=REGION),
        )

        policy = contract.loads_strict_json(rendered, max_bytes=contract.MAX_POLICY_BYTES)
        self.assertEqual(policy["Version"], "2012-10-17")
        statements = policy["Statement"]
        self.assertEqual(len(statements), 4)
        for stmt in statements:
            self.assertEqual(stmt["Effect"], "Deny")
            self.assertEqual(stmt["Principal"], "*")

        expected_arns = [
            f"arn:aws:s3:::{BUCKET}/{PREFIX}",
            f"arn:aws:s3:::{BUCKET}/{PREFIX}/*",
        ]
        for stmt in statements:
            self.assertEqual(stmt["Resource"], expected_arns)

        # Every statement covers bare prefix, reservation marker, slots, native and external dependencies.
        covered_keys = (
            PREFIX,
            f"{PREFIX}/",
            f"{PREFIX}/_reserved",
            f"{PREFIX}/lineage/slots/main/1",
            f"{PREFIX}/lineage/slots/feature_branch.1/42",
            f"{PREFIX}/lineage/packs/{SHA256}",
            f"{PREFIX}/lineage/nodes/{SHA256}",
            f"{PREFIX}/lineage/commits/{SHA256}",
            f"{PREFIX}/packs/{SHA256}",
            f"{PREFIX}/nodes/{SHA256}",
            f"{PREFIX}/commits/{SHA256}",
            f"{PREFIX}/external/atl03/base.h5",
        )
        for key in covered_keys:
            with self.subTest(covered_key=key):
                for stmt in statements:
                    self.assertTrue(
                        any(arn_matches_s3_object(arn, BUCKET, key) for arn in stmt["Resource"]),
                        key,
                    )

        # Sibling prefixes and bucket-root keys are never matched by the scoped ARNs.
        outside_keys = (
            "_reserved",
            "other/_reserved",
            f"{PREFIX}-sibling/_reserved",
            f"{PREFIX}2/lineage/slots/main/1",
            "experiments/publish/_reserved",
        )
        for key in outside_keys:
            with self.subTest(outside_key=key):
                for stmt in statements:
                    self.assertFalse(
                        any(arn_matches_s3_object(arn, BUCKET, key) for arn in stmt["Resource"]),
                        key,
                    )

    def test_strict_check_accepts_canonical_and_equivalent_profile_encodings(self) -> None:
        target = valid_target()
        for versioning in ("enabled", "disabled"):
            evidence = valid_evidence(versioning=versioning)
            contract.check_contract(
                target=target,
                policy=contract.render_policy(BUCKET, PREFIX),
                evidence=json.dumps(evidence),
            )

        # Reordered statements, singleton Action list, reordered 2-element Action/Resource lists, custom Sids.
        policy = valid_policy()
        policy["Statement"].reverse()
        for idx, stmt in enumerate(policy["Statement"]):
            stmt["Sid"] = f"GuardrailRule{idx + 1}"
            stmt["Resource"] = list(reversed(stmt["Resource"]))
            if isinstance(stmt["Action"], str):
                stmt["Action"] = [stmt["Action"]]
            else:
                stmt["Action"] = list(reversed(stmt["Action"]))
        contract.check_contract(target=target, policy=policy, evidence=valid_evidence())


class WeakenedPolicyNegativeTests(unittest.TestCase):
    def assert_policy_rejected(self, policy: object, text_hint: str | None = None) -> None:
        with self.assertRaises(contract.ContractError) as ctx:
            contract.check_contract(target=valid_target(), policy=policy, evidence=valid_evidence())
        if text_hint is not None:
            self.assertIn(text_hint, str(ctx.exception))

    def test_missing_any_required_statement_is_rejected(self) -> None:
        base = valid_policy()
        for index in range(len(base["Statement"])):
            with self.subTest(removed_index=index):
                mutated = copy.deepcopy(base)
                del mutated["Statement"][index]
                self.assert_policy_rejected(mutated, "missing required guardrail")

    def test_merged_null_and_string_not_equals_in_one_statement_is_rejected(self) -> None:
        # IAM logically ANDs multiple operators in one Condition block, breaking If-None-Match enforcement.
        base = valid_policy()
        merged = copy.deepcopy(base["Statement"][0])
        merged["Condition"] = {
            "Null": {"s3:if-none-match": "true"},
            "StringNotEquals": {"s3:if-none-match": "*"},
        }
        mutated = {
            "Version": "2012-10-17",
            "Statement": [merged, base["Statement"][2], base["Statement"][3]],
        }
        self.assert_policy_rejected(mutated, "Condition")

    def test_weakened_put_conditions_are_rejected(self) -> None:
        bad_null_conditions = (
            {},
            {"Null": {}},
            {"Null": {"s3:if-none-match": "false"}},
            {"Null": {"s3:if-none-match": True}},
            {"Null": {"s3:if-none-match": ["true"]}},
            {"Null": {"s3:If-None-Match": "true"}},
            {"Null": {"s3:if-match": "true"}},
            {
                "Null": {"s3:if-none-match": "true"},
                "StringNotEquals": {"aws:PrincipalArn": "arn:aws:iam::123456789012:role/admin"},
            },
        )
        for cond in bad_null_conditions:
            with self.subTest(null_cond=cond):
                mutated = valid_policy()
                mutated["Statement"][0]["Condition"] = copy.deepcopy(cond)
                self.assert_policy_rejected(mutated)

        without_cond = valid_policy()
        del without_cond["Statement"][0]["Condition"]
        self.assert_policy_rejected(without_cond)

        # StringNotLike treats '*' as a match-all wildcard in IAM, neutralizing the Deny.
        bad_star_conditions = (
            {"StringNotLike": {"s3:if-none-match": "*"}},
            {"StringEquals": {"s3:if-none-match": "*"}},
            {"StringNotEqualsIgnoreCase": {"s3:if-none-match": "*"}},
            {"StringNotEqualsIfExists": {"s3:if-none-match": "*"}},
            {"ForAnyValue:StringNotEquals": {"s3:if-none-match": "*"}},
            {"ForAllValues:StringNotEquals": {"s3:if-none-match": "*"}},
            {"StringNotEquals": {"s3:if-none-match": ""}},
            {"StringNotEquals": {"s3:if-none-match": '"*"'}},
            {"StringNotEquals": {"s3:if-none-match": "etag"}},
            {"StringNotEquals": {"s3:if-none-match": ["*"]}},
            {"StringNotEquals": {"s3:If-None-Match": "*"}},
            {"StringNotEquals": {"s3:if-match": "*"}},
            {
                "StringNotEquals": {
                    "s3:if-none-match": "*",
                    "aws:PrincipalArn": "arn:aws:iam::123456789012:role/admin",
                }
            },
        )
        for cond in bad_star_conditions:
            with self.subTest(star_cond=cond):
                mutated = valid_policy()
                mutated["Statement"][1]["Condition"] = copy.deepcopy(cond)
                self.assert_policy_rejected(mutated)

    def test_weakened_delete_or_replication_statements_are_rejected(self) -> None:
        # Omitting DeleteObjectVersion, DeleteObject, ReplicateObject, or ReplicateDelete.
        for stmt_idx, partial_action in (
            (2, ["s3:DeleteObject"]),
            (2, ["s3:DeleteObjectVersion"]),
            (2, "s3:DeleteObject"),
            (3, ["s3:ReplicateObject"]),
            (3, ["s3:ReplicateDelete"]),
            (3, "s3:ReplicateObject"),
        ):
            with self.subTest(stmt_idx=stmt_idx, partial_action=partial_action):
                mutated = valid_policy()
                mutated["Statement"][stmt_idx]["Action"] = partial_action
                self.assert_policy_rejected(mutated)

        # Adding any Condition to unconditional delete or replication Deny weakens retention.
        for stmt_idx in (2, 3):
            for cond in (
                {},
                {"Bool": {"aws:MultiFactorAuthPresent": "false"}},
                {"StringNotEquals": {"aws:PrincipalArn": "arn:aws:iam::123456789012:role/admin"}},
            ):
                with self.subTest(stmt_idx=stmt_idx, cond=cond):
                    mutated = valid_policy()
                    mutated["Statement"][stmt_idx]["Condition"] = copy.deepcopy(cond)
                    self.assert_policy_rejected(mutated)

    def test_grants_principal_narrowing_and_negative_iam_elements_are_rejected(self) -> None:
        # Turning a Deny into Allow.
        allow_instead = valid_policy()
        allow_instead["Statement"][0]["Effect"] = "Allow"
        self.assert_policy_rejected(allow_instead, "grants are forbidden")

        # Appending an Allow grant alongside all four valid Deny statements.
        with_grant = valid_policy()
        with_grant["Statement"].append({
            "Sid": "AllowWriterPut",
            "Effect": "Allow",
            "Principal": {"AWS": f"arn:aws:iam::{ACCOUNT_ID}:role/writer"},
            "Action": "s3:PutObject",
            "Resource": list(contract.protected_object_arns(BUCKET, PREFIX)),
        })
        self.assert_policy_rejected(with_grant, "grants are forbidden")

        # Principal narrowing.
        for bad_principal in (
            {"AWS": "*"},
            {"AWS": f"arn:aws:iam::{ACCOUNT_ID}:root"},
            {"Service": "s3.amazonaws.com"},
            "",
            ["*"],
        ):
            with self.subTest(principal=bad_principal):
                mutated = valid_policy()
                mutated["Statement"][2]["Principal"] = bad_principal
                self.assert_policy_rejected(mutated, "Principal")

        # Negative IAM elements.
        for neg_key, replaced_key, val in (
            ("NotPrincipal", "Principal", {"AWS": f"arn:aws:iam::{ACCOUNT_ID}:root"}),
            ("NotAction", "Action", "s3:GetObject"),
            ("NotResource", "Resource", [f"arn:aws:s3:::{BUCKET}/other/*"]),
        ):
            with self.subTest(neg_key=neg_key):
                mutated = valid_policy()
                del mutated["Statement"][2][replaced_key]
                mutated["Statement"][2][neg_key] = val
                self.assert_policy_rejected(mutated, "negative IAM")

    def test_resource_scope_weakening_and_ambiguities_are_rejected(self) -> None:
        base_arn = f"arn:aws:s3:::{BUCKET}/{PREFIX}"
        bad_resources = (
            f"{base_arn}/*",
            [f"{base_arn}/*"],
            [base_arn],
            [base_arn, base_arn],
            [f"{base_arn}/*", f"{base_arn}/*"],
            [base_arn, f"{base_arn}*"],  # sibling prefix spillover
            [f"arn:aws:s3:::{BUCKET}", f"arn:aws:s3:::{BUCKET}/*"],
            [f"{base_arn}/lineage", f"{base_arn}/lineage/*"],  # misses _reserved and external
            [f"{base_arn}/_reserved", f"{base_arn}/lineage/slots/*"],  # misses packs/nodes/commits
            [f"{base_arn}/lineage/packs/*", f"{base_arn}/lineage/commits/*"],  # misses _reserved/slots/nodes
            [f"arn:aws:s3:::other-bucket/{PREFIX}", f"arn:aws:s3:::other-bucket/{PREFIX}/*"],
            [f"arn:aws:s3:::{BUCKET}/other-prefix", f"arn:aws:s3:::{BUCKET}/other-prefix/*"],
            [f"arn:aws-us-gov:s3:::{BUCKET}/{PREFIX}", f"arn:aws-us-gov:s3:::{BUCKET}/{PREFIX}/*"],
            [f"{base_arn}/${{aws:username}}", f"{base_arn}/*"],
            [base_arn, f"{base_arn}/?"],
        )
        for stmt_idx in range(4):
            for bad_res in bad_resources:
                with self.subTest(stmt_idx=stmt_idx, resource=bad_res):
                    mutated = valid_policy()
                    mutated["Statement"][stmt_idx]["Resource"] = copy.deepcopy(bad_res)
                    self.assert_policy_rejected(mutated, "Resource")

    def test_action_wildcards_duplicates_and_policy_envelope_errors_are_rejected(self) -> None:
        for bad_action in (
            "s3:*",
            "*",
            "s3:DeleteObject*",
            ["s3:DeleteObject", "s3:DeleteObject"],
            ["s3:DeleteObject", "s3:DeleteObjectVersion", "s3:GetObject"],
            [],
            "",
        ):
            with self.subTest(action=bad_action):
                mutated = valid_policy()
                mutated["Statement"][2]["Action"] = copy.deepcopy(bad_action)
                self.assert_policy_rejected(mutated)

        # Duplicate guardrail statement (even with distinct Sid) or extra unrecognized statement.
        dup_rule = valid_policy()
        extra = copy.deepcopy(dup_rule["Statement"][2])
        extra["Sid"] = "DuplicateDeleteRule"
        dup_rule["Statement"].append(extra)
        self.assert_policy_rejected(dup_rule, "duplicate guardrail")

        dup_sid = valid_policy()
        dup_sid["Statement"][1]["Sid"] = dup_sid["Statement"][0]["Sid"]
        self.assert_policy_rejected(dup_sid, "duplicate statement Sid")

        for bad_sid in ("", "bad-sid", "bad sid", "A" * 65, "*"):
            with self.subTest(sid=bad_sid):
                mutated = valid_policy()
                mutated["Statement"][0]["Sid"] = bad_sid
                self.assert_policy_rejected(mutated, "Sid")

        for bad_envelope in (
            {"Version": "2008-10-17", "Statement": valid_policy()["Statement"]},
            {"Statement": valid_policy()["Statement"]},
            {"Version": "2012-10-17"},
            {"Version": "2012-10-17", "Id": "ExtraTopField", "Statement": valid_policy()["Statement"]},
            {"Version": "2012-10-17", "Statement": []},
            {"Version": "2012-10-17", "Statement": valid_policy()["Statement"][0]},
        ):
            with self.subTest(envelope=list(bad_envelope.keys())):
                self.assert_policy_rejected(bad_envelope)

        # Oversized bucket policy (> 20 KiB).
        huge = " " * (contract.MAX_POLICY_BYTES + 10) + json.dumps(valid_policy())
        self.assert_policy_rejected(huge, "exceeds maximum byte size")


class UnsafeInputAndEvidenceNegativeTests(unittest.TestCase):
    def test_unsafe_buckets_accounts_regions_and_prefixes_are_rejected(self) -> None:
        bad_buckets = (
            "",
            "ab",
            "a" * 64,
            "UpperCaseBucket",
            "-leading-hyphen",
            "trailing-hyphen-",
            ".leading.dot",
            "trailing.dot.",
            "double..dot",
            "dot.-hyphen",
            "hyphen-.dot",
            "192.168.1.10",
            "xn--punycode-bucket",
            "sthree-internal-bucket",
            "dir-bucket--use2-az1--x-s3",
            "table-bucket--table-s3",
            "ap-alias-s3alias",
            "lambda--ol-s3",
            "bucket/with/slash",
            "bucket*wildcard",
            "s3://example-bucket",
            "arn:aws:s3:::example-bucket",
        )
        for bad in bad_buckets:
            with self.subTest(bucket=bad):
                with self.assertRaises(contract.ContractError):
                    contract.validate_bucket(bad)

        for bad_account in ("", "12345678901", "1234567890123", "000000000000", "12345678901a", "*", 123456789012):
            with self.subTest(account_id=bad_account):
                with self.assertRaises(contract.ContractError):
                    contract.validate_account_id(bad_account)  # type: ignore[arg-type]

        for bad_region in (
            "",
            "US-EAST-2",
            "local",
            "loopback",
            "aws-global",
            "us-east-0",
            "us-east-*",
            "cn-north-1",
            "cn-northwest-1",
            "us-gov-west-1",
            "us-gov-east-1",
            "us-iso-east-1",
            "us-isob-east-1",
            "eu-isoe-west-1",
        ):
            with self.subTest(region=bad_region):
                with self.assertRaises(contract.ContractError):
                    contract.validate_region(bad_region)

        bad_prefixes = (
            "",
            "/",
            "/leading",
            "trailing/",
            "double//slash",
            ".",
            "..",
            "./rel",
            "../rel",
            "a/./b",
            "a/../b",
            "a/..",
            "a\\b",
            "*",
            "a/*",
            "a/b*",
            "a/b?",
            "a/${aws:username}",
            "a/{var}",
            "a%2fb",
            "s3://bucket/a",
            "arn:aws:s3:::bucket/a",
            "a b",
            "a\x00b",
            "a/caf\u00e9",
            "a" * (contract.MAX_PREFIX_BYTES + 1),
            "_reserved",
            "run/_reserved",
            "run/lineage",
            "run/lineage/slots",
            "run/external",
            "run/packs",
            "run/nodes",
            "run/commits",
            "run/refs",
            "run/AKIAIOSFODNN7EXAMPLE",
        )
        for bad in bad_prefixes:
            with self.subTest(prefix=bad):
                with self.assertRaises(contract.ContractError):
                    contract.validate_prefix(bad)

    def test_cyclic_policy_and_evidence_are_rejected(self) -> None:
        policy = valid_policy()
        statements = policy["Statement"]
        statements.append(statements)
        with self.assertRaisesRegex(contract.ContractError, "policy: cyclic container"):
            contract.check_policy(policy, bucket=BUCKET, prefix=PREFIX)

        evidence = valid_evidence()
        evidence["versioning"] = evidence
        with self.assertRaisesRegex(contract.ContractError, "evidence: cyclic container"):
            contract.validate_evidence(evidence, valid_target())

    def test_duplicate_json_keys_and_malformed_json_are_rejected(self) -> None:
        # Duplicate key trying to mask Effect: Allow with a trailing Effect: Deny.
        valid_text = contract.render_policy(BUCKET, PREFIX)
        masked_policy = valid_text.replace(
            '"Effect": "Deny"',
            '"Effect": "Allow", "Effect": "Deny"',
            1,
        )
        with self.assertRaises(contract.ContractError) as ctx:
            contract.check_contract(
                target=valid_target(),
                policy=masked_policy,
                evidence=json.dumps(valid_evidence()),
            )
        self.assertIn("duplicate JSON key", str(ctx.exception))

        # Duplicate key in evidence trying to mask lifecycle_absent: false.
        ev_text = json.dumps(valid_evidence()).replace(
            '"lifecycle_absent": true',
            '"lifecycle_absent": false, "lifecycle_absent": true',
        )
        with self.assertRaises(contract.ContractError) as ctx:
            contract.check_contract(
                target=valid_target(),
                policy=valid_text,
                evidence=ev_text,
            )
        self.assertIn("duplicate JSON key", str(ctx.exception))

        for bad_raw in (
            b"",
            b"\xef\xbb\xbf{}",
            b"\xff\xfe",
            b'{"a": NaN}',
            b'{"a": Infinity}',
            b'{"a": "embedded\\u0000nul"}',
            b'{"a": 1} {"b": 2}',
            b"[]",
            b'"string"',
        ):
            with self.subTest(raw=bad_raw):
                with self.assertRaises(contract.ContractError):
                    contract.loads_strict_json(bad_raw)

    def test_missing_unknown_or_unsatisfied_evidence_is_rejected(self) -> None:
        target = valid_target()
        policy = valid_policy()

        # Missing each required field one by one.
        for key in sorted(contract.EXPECTED_EVIDENCE_KEYS):
            with self.subTest(missing_key=key):
                ev = valid_evidence()
                del ev[key]
                with self.assertRaises(contract.ContractError) as ctx:
                    contract.check_contract(target=target, policy=policy, evidence=ev)
                self.assertIn("missing required field", str(ctx.exception))

        # Unknown or secret-carrying field.
        for extra_key in ("unknown_field", "aws_secret_access_key", "profile"):
            with self.subTest(extra_key=extra_key):
                ev = valid_evidence(**{extra_key: "private-secret-value"})
                with self.assertRaises(contract.ContractError) as ctx:
                    contract.check_contract(target=target, policy=policy, evidence=ev)
                self.assertIn("unknown field", str(ctx.exception))
                self.assertNotIn("private-", str(ctx.exception))

        # Schema version traps (including bool True, which is an int subclass in Python).
        for bad_schema in (0, 2, "1", True, False, None):
            with self.subTest(schema_version=bad_schema):
                with self.assertRaises(contract.ContractError):
                    contract.check_contract(
                        target=target,
                        policy=policy,
                        evidence=valid_evidence(schema_version=bad_schema),
                    )

        # Target coordinate mismatches and unsupported bucket_type / versioning states.
        for overrides in (
            {"bucket": "different-bucket"},
            {"account_id": "210987654321"},
            {"region": "us-east-1"},
            {"prefix": "experiments/publish/9999999999999999999"},
            {"bucket_type": "directory"},
            {"bucket_type": ""},
            {"versioning": "suspended"},
            {"versioning": "Enabled"},
            {"versioning": True},
        ):
            with self.subTest(overrides=overrides):
                with self.assertRaises(contract.ContractError):
                    contract.check_contract(
                        target=target,
                        policy=policy,
                        evidence=valid_evidence(**overrides),
                    )

        # Every boolean evidence requirement must be strictly boolean True.
        for flag in contract.REQUIRED_EVIDENCE_FLAGS:
            for bad_val in (False, 1, "true", None, [True]):
                with self.subTest(flag=flag, value=bad_val):
                    with self.assertRaises(contract.ContractError) as ctx:
                        contract.check_contract(
                            target=target,
                            policy=policy,
                            evidence=valid_evidence(**{flag: bad_val}),
                        )
                    self.assertIn(flag, str(ctx.exception))


class CliExecutionTests(unittest.TestCase):
    def invoke(self, *args: str) -> subprocess.CompletedProcess[bytes]:
        return subprocess.run(
            [sys.executable, "-B", str(SCRIPT), *args],
            env=SANITIZED_ENV,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            timeout=15,
        )

    @unittest.skipUnless(Path("/dev/full").exists(), "requires /dev/full")
    def test_cli_buffered_stdout_failure(self) -> None:
        with open("/dev/full", "wb") as sink:
            result = subprocess.run(
                [sys.executable, "-B", str(SCRIPT), "generate",
                 "--bucket", BUCKET, "--account-id", ACCOUNT_ID,
                 "--region", REGION, "--prefix", PREFIX],
                env=SANITIZED_ENV,
                stdout=sink,
                stderr=subprocess.PIPE,
                timeout=15,
            )
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertEqual(result.stderr, b"s3_contract error: I/O failure\n")

    def test_cli_generate_and_check_roundtrip(self) -> None:
        target_flags = [
            "--bucket", BUCKET,
            "--account-id", ACCOUNT_ID,
            "--region", REGION,
            "--prefix", PREFIX,
        ]
        gen_stdout = self.invoke("generate", *target_flags)
        self.assertEqual(gen_stdout.returncode, 0, gen_stdout.stderr)
        self.assertEqual(gen_stdout.stderr, b"")
        expected = contract.render_policy(BUCKET, PREFIX).encode("utf-8")
        self.assertEqual(gen_stdout.stdout, expected)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            policy_file = root / "policy.json"
            evidence_file = root / "evidence.json"
            evidence_file.write_text(json.dumps(valid_evidence(), indent=2) + "\n", encoding="utf-8")

            gen_file = self.invoke("generate", *target_flags, "--output", str(policy_file))
            self.assertEqual((gen_file.returncode, gen_file.stdout, gen_file.stderr), (0, b"", b""))
            self.assertEqual(policy_file.read_bytes(), expected)

            # Exclusive output refuses overwriting an existing file.
            overwrite = self.invoke("generate", *target_flags, "--output", str(policy_file))
            self.assertEqual(overwrite.returncode, 1)
            self.assertEqual(overwrite.stdout, b"")

            chk_ok = self.invoke(
                "check",
                *target_flags,
                "--policy", str(policy_file),
                "--evidence", str(evidence_file),
            )
            self.assertEqual((chk_ok.returncode, chk_ok.stdout, chk_ok.stderr), (0, b"", b""))

            # Weakened policy file fails with exit status 1 and never leaks sentinel secrets.
            weak = valid_policy()
            del weak["Statement"][3]
            weak_file = root / "weak_policy.json"
            weak_file.write_text(json.dumps(weak), encoding="utf-8")
            chk_weak = self.invoke(
                "check",
                *target_flags,
                "--policy", str(weak_file),
                "--evidence", str(evidence_file),
            )
            self.assertEqual(chk_weak.returncode, 1)
            self.assertEqual(chk_weak.stdout, b"")
            self.assertNotIn(b"private-", chk_weak.stderr)

            # Symlinked policy and evidence files are refused.
            policy_link = root / "policy_link.json"
            policy_link.symlink_to(policy_file)
            chk_link = self.invoke(
                "check",
                *target_flags,
                "--policy", str(policy_link),
                "--evidence", str(evidence_file),
            )
            self.assertEqual(chk_link.returncode, 1)
            self.assertIn(b"symlinked", chk_link.stderr)

            # Directory input path is refused.
            chk_dir = self.invoke(
                "check",
                *target_flags,
                "--policy", str(root),
                "--evidence", str(evidence_file),
            )
            self.assertEqual(chk_dir.returncode, 1)

    def test_cli_usage_refusals_do_not_echo_sensitive_arguments(self) -> None:
        bad_invocations = (
            [],
            ["unknown-cmd"],
            ["generate", "--bucket", BUCKET],
            ["generate", "--buck", BUCKET, "--account-id", ACCOUNT_ID, "--region", REGION, "--prefix", PREFIX],
            [
                "generate",
                "--bucket", BUCKET,
                "--bucket", "private-other-bucket",
                "--account-id", ACCOUNT_ID,
                "--region", REGION,
                "--prefix", PREFIX,
            ],
            [
                "generate",
                "--bucket", BUCKET,
                "--account-id", ACCOUNT_ID,
                "--region", REGION,
                "--prefix", PREFIX,
                "--private-secret-flag=private-secret-value",
            ],
            [
                "generate",
                "--",
                "--bucket", "private-secret-value",
            ],
        )
        for argv in bad_invocations:
            with self.subTest(argv=argv):
                res = self.invoke(*argv)
                self.assertEqual(res.returncode, 2)
                self.assertEqual(res.stdout, b"")
                self.assertTrue(res.stderr.startswith(b"usage: s3_contract.py"))
                self.assertNotIn(b"private-", res.stderr)


if __name__ == "__main__":
    unittest.main()
