#!/usr/bin/env python3
"""M8.3: offline AWS S3 bucket policy generator and strict comparison checker.

Scope
-----
Generates and strictly checks a known, Deny-only AWS S3 bucket policy profile
for one dedicated general-purpose bucket in the standard ``aws`` commercial
partition and one dedicated protected prefix. It makes no network, AWS SDK, or
AWS CLI calls, accepts no credentials or secrets, emits no ``Allow`` grants,
and changes no production admission gate (the public S3 store and VFD plug-in
remain read-only).

Writes use a single PUT only, with ``If-None-Match: *``. The policy denies
multipart initiation because ``CreateMultipartUpload`` cannot supply that header.

The generated guardrail profile enforces four ``Effect: "Deny"`` statements
for ``Principal: "*"`` across both ``arn:aws:s3:::<bucket>/<prefix>`` and
``arn:aws:s3:::<bucket>/<prefix>/*`` (covering the bare prefix key, the
``_reserved`` marker, ``lineage/slots/<branch>/<slot>``, immutable dependencies
under ``lineage/{packs,nodes,commits}/...`` and ``{packs,nodes,commits}/...``,
``external/...``, and any other object key beneath ``<prefix>/``):

1. ``DenyPutObjectMissingIfNoneMatch``: denies ``s3:PutObject`` when
   ``s3:if-none-match`` is absent (``Null: {"s3:if-none-match": "true"}``).
2. ``DenyPutObjectIfNoneMatchNotWildcard``: denies ``s3:PutObject`` when
   ``s3:if-none-match`` is not literal ``*``
   (``StringNotEquals: {"s3:if-none-match": "*"}``). Keeping ``Null`` and
   ``StringNotEquals`` in separate statements is mandatory because IAM
   logically ANDs multiple operators inside a single ``Condition`` block.
3. ``DenyObjectDeletes``: unconditionally denies ``s3:DeleteObject`` (including
   versioned delete-marker creation) and ``s3:DeleteObjectVersion``.
4. ``DenyReplicationWritesAndDeletes``: unconditionally denies
   ``s3:ReplicateObject`` and ``s3:ReplicateDelete`` (replication destination
   writes and deletes bypass ``s3:PutObject`` and ``s3:DeleteObject``).

Because an S3 bucket policy alone cannot prevent S3 Lifecycle expiration,
observe bucket ownership/region/type, prevent control-plane policy removal, or
prove that a prefix was never previously populated, ``check`` also requires a
trusted offline deployment evidence JSON object (``schema_version: 1``) with:

- ``bucket``, ``account_id`` (12-digit owner), ``region``, ``prefix`` matching
  the target exactly;
- ``bucket_type`` equal to ``"general-purpose"``;
- ``versioning`` equal to ``"enabled"`` or ``"disabled"`` (never ``"suspended"``);
- boolean ``true`` for ``dedicated_bucket``, ``dedicated_prefix``,
  ``no_prefix_reuse``, ``lifecycle_absent``, ``replication_absent``,
  ``control_plane_separated``, ``bucket_owner_enforced``, and
  ``public_access_blocked``.

Invocation
----------
Generate canonical bucket policy JSON (stdout, or exclusive new ``--output``)::

    python3 -B objstore/tools/s3_contract.py generate \\
        --bucket example-bucket --account-id 123456789012 \\
        --region us-east-2 --prefix objstore/run-01 [--output policy.json]

Check exported bucket policy JSON and trusted offline deployment evidence JSON::

    python3 -B objstore/tools/s3_contract.py check \\
        --bucket example-bucket --account-id 123456789012 \\
        --region us-east-2 --prefix objstore/run-01 \\
        --policy policy.json --evidence evidence.json

Exit status is ``0`` when valid, ``1`` on contract, policy, evidence, or file
rejection, and ``2`` on CLI usage error.

Limits
------
- Strict profile comparison, not a general AWS IAM policy evaluator. Any
  ``Allow`` grant, extra statement, negative element (``NotPrincipal``,
  ``NotAction``, ``NotResource``), policy variable, wildcard action, weakened
  condition, or narrowed resource is rejected rather than simulated.
- Offline only: trusts the supplied deployment evidence record and cannot
  detect live AWS configuration drift after export or protect against principals
  with control-plane access (``PutBucketPolicy``, ``DeleteBucketPolicy``,
  ``PutLifecycleConfiguration``, ``PutReplicationConfiguration``).
- Deny-only bucket policies grant no permissions; caller principals still need
  least-privilege IAM identity policies in the owning account (including read
  and ``s3:ListBucket`` where definite ``404 NoSuchKey`` responses are required
  for slot discovery) without control-plane rights.
- Restricted to ``aws`` commercial partition general-purpose buckets; directory
  buckets (``--x-s3``), table buckets (``--table-s3``), access points, China
  (``cn-*``), GovCloud (``us-gov-*``), and ISO regions are refused.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import errno
import json
import os
import re
import stat
import sys

POLICY_VERSION = "2012-10-17"
EVIDENCE_SCHEMA_VERSION = 1
PARTITION = "aws"
BUCKET_TYPE = "general-purpose"
ALLOWED_VERSIONING = ("disabled", "enabled")

# AWS S3 general-purpose bucket policies have a hard 20 KiB service limit.
MAX_POLICY_BYTES = 20480
MAX_EVIDENCE_BYTES = 65536
MAX_PREFIX_BYTES = 512

STATEMENT_SIDS = (
    "DenyPutObjectMissingIfNoneMatch",
    "DenyPutObjectIfNoneMatchNotWildcard",
    "DenyObjectDeletes",
    "DenyReplicationWritesAndDeletes",
)

REQUIRED_EVIDENCE_FLAGS = (
    "dedicated_bucket",
    "dedicated_prefix",
    "no_prefix_reuse",
    "lifecycle_absent",
    "replication_absent",
    "control_plane_separated",
    "bucket_owner_enforced",
    "public_access_blocked",
)

EXPECTED_EVIDENCE_KEYS = frozenset({
    "schema_version",
    "bucket",
    "account_id",
    "region",
    "prefix",
    "bucket_type",
    "versioning",
    *REQUIRED_EVIDENCE_FLAGS,
})

RESERVED_LAYOUT_SEGMENTS = frozenset({
    "_reserved",
    "lineage",
    "external",
    "slots",
    "packs",
    "nodes",
    "commits",
    "refs",
})

ALLOWED_POLICY_ACTIONS = frozenset({
    "s3:PutObject",
    "s3:DeleteObject",
    "s3:DeleteObjectVersion",
    "s3:ReplicateObject",
    "s3:ReplicateDelete",
})

FORBIDDEN_BUCKET_PREFIXES = ("xn--", "sthree-")
FORBIDDEN_BUCKET_SUFFIXES = ("-s3alias", "--ol-s3", "--x-s3", "--table-s3")
NON_COMMERCIAL_REGION_PREFIXES = (
    "cn-",
    "us-gov-",
    "us-iso-",
    "us-isob-",
    "us-isof-",
    "eu-isoe-",
)

_BUCKET_RE = re.compile(r"[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]")
_IPV4_SHAPE_RE = re.compile(r"[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+")
_ACCOUNT_ID_RE = re.compile(r"[0-9]{12}")
_REGION_RE = re.compile(r"[a-z]{2}(?:-[a-z]+)+-[1-9][0-9]*")
_PREFIX_SEGMENT_RE = re.compile(r"[A-Za-z0-9._-]+")
_ACCESS_KEY_SHAPE_RE = re.compile(r"(?:AKIA|ASIA|ABIA|ACCA)[A-Z0-9]{16}")
_SID_RE = re.compile(r"[A-Za-z0-9]{1,64}")


class ContractError(ValueError):
    """Raised when an input, JSON payload, evidence record, or policy fails validation."""


@dataclass(frozen=True)
class ContractTarget:
    """Validated deployment target identity for a dedicated bucket and prefix."""

    bucket: str
    account_id: str
    region: str
    prefix: str


def _has_control_char(text: str) -> bool:
    return any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in text)


def _check_no_control_chars(node: object, what: str) -> None:
    # Track only ancestors: separate statements may share a Resource list.
    active: set[int] = set()
    stack = [(node, False)]
    while stack:
        item, leaving = stack.pop()
        if leaving:
            active.remove(id(item))
            continue
        if type(item) in (dict, list):
            if id(item) in active:
                raise ContractError(f"{what}: cyclic container")
            active.add(id(item))
            stack.append((item, True))
        if type(item) is str:
            if _has_control_char(item):
                raise ContractError(f"{what}: control characters are forbidden")
        elif type(item) is dict:
            for key, value in item.items():
                if type(key) is not str or _has_control_char(key):
                    raise ContractError(f"{what}: invalid object key")
                stack.append((value, False))
        elif type(item) is list:
            stack.extend((value, False) for value in item)


def loads_strict_json(
    raw: bytes | str,
    *,
    max_bytes: int = MAX_EVIDENCE_BYTES,
    what: str = "JSON",
) -> dict:
    """Parse a UTF-8 JSON object while rejecting BOM, duplicate keys, control chars, and NaN/Infinity."""
    if type(raw) is bytes:
        if not raw:
            raise ContractError(f"{what}: empty JSON input")
        if len(raw) > max_bytes:
            raise ContractError(f"{what}: JSON input exceeds maximum byte size")
        if raw.startswith(b"\xef\xbb\xbf"):
            raise ContractError(f"{what}: UTF-8 BOM is forbidden")
        try:
            text = raw.decode("utf-8", errors="strict")
        except UnicodeDecodeError as exc:
            raise ContractError(f"{what}: invalid UTF-8 encoding") from exc
    elif type(raw) is str:
        if not raw:
            raise ContractError(f"{what}: empty JSON input")
        if raw.startswith("\ufeff"):
            raise ContractError(f"{what}: UTF-8 BOM is forbidden")
        encoded = raw.encode("utf-8", errors="strict")
        if len(encoded) > max_bytes:
            raise ContractError(f"{what}: JSON input exceeds maximum byte size")
        text = raw
    else:
        raise ContractError(f"{what}: expected bytes or str")

    for ch in text:
        code = ord(ch)
        if (code < 0x20 and ch not in "\t\n\r") or code == 0x7F:
            raise ContractError(f"{what}: raw control characters are forbidden")

    def unique_pairs(pairs: list[tuple[str, object]]) -> dict:
        out: dict[str, object] = {}
        for key, value in pairs:
            if key in out:
                raise ContractError(f"{what}: duplicate JSON key")
            out[key] = value
        return out

    def reject_constant(_token: str) -> None:
        raise ContractError(f"{what}: non-finite JSON constant is forbidden")

    try:
        parsed = json.loads(
            text,
            object_pairs_hook=unique_pairs,
            parse_constant=reject_constant,
        )
    except ContractError:
        raise
    except (json.JSONDecodeError, RecursionError, ValueError) as exc:
        raise ContractError(f"{what}: malformed JSON document") from exc

    if type(parsed) is not dict:
        raise ContractError(f"{what}: top-level JSON value must be an object")
    _check_no_control_chars(parsed, what)
    return parsed


def validate_bucket(bucket: str) -> str:
    """Validate a dedicated general-purpose AWS S3 bucket name."""
    if type(bucket) is not str:
        raise ContractError("invalid bucket: expected string")
    if not (3 <= len(bucket) <= 63) or not _BUCKET_RE.fullmatch(bucket):
        raise ContractError("invalid bucket: must be 3..63 lowercase DNS characters")
    if ".." in bucket or ".-" in bucket or "-." in bucket:
        raise ContractError("invalid bucket: ambiguous dot or hyphen adjacency")
    if _IPV4_SHAPE_RE.fullmatch(bucket):
        raise ContractError("invalid bucket: IPv4 address format is forbidden")
    if bucket.startswith(FORBIDDEN_BUCKET_PREFIXES):
        raise ContractError("invalid bucket: reserved AWS bucket prefix")
    if bucket.endswith(FORBIDDEN_BUCKET_SUFFIXES):
        raise ContractError("invalid bucket: non-general-purpose bucket suffix")
    return bucket


def validate_account_id(account_id: str) -> str:
    """Validate a 12-digit AWS account ID."""
    if type(account_id) is not str:
        raise ContractError("invalid account_id: expected 12-digit string")
    if not _ACCOUNT_ID_RE.fullmatch(account_id) or account_id == "000000000000":
        raise ContractError("invalid account_id: expected nonzero 12-digit AWS account ID")
    return account_id


def validate_region(region: str) -> str:
    """Validate a standard commercial ``aws`` partition region name."""
    if type(region) is not str:
        raise ContractError("invalid region: expected string")
    if not (1 <= len(region) <= 32):
        raise ContractError("invalid region: length out of bounds")
    if region.startswith(NON_COMMERCIAL_REGION_PREFIXES):
        raise ContractError("invalid region: non-aws partition region is unsupported")
    if not _REGION_RE.fullmatch(region):
        raise ContractError("invalid region: must match standard AWS region syntax")
    return region


def validate_prefix(prefix: str) -> str:
    """Validate a dedicated protected S3 key prefix without wildcards or path ambiguities."""
    if type(prefix) is not str:
        raise ContractError("invalid prefix: expected string")
    if not prefix:
        raise ContractError("invalid prefix: empty prefix is forbidden")
    if len(prefix) > MAX_PREFIX_BYTES:
        raise ContractError("invalid prefix: exceeds maximum prefix length")
    if "*" in prefix or "?" in prefix:
        raise ContractError("invalid prefix: wildcards are forbidden")
    if "$" in prefix or "{" in prefix or "}" in prefix:
        raise ContractError("invalid prefix: policy variable syntax is forbidden")
    if "\\" in prefix or "%" in prefix or ":" in prefix:
        raise ContractError("invalid prefix: path ambiguity characters are forbidden")
    if prefix.startswith("/") or prefix.endswith("/") or "//" in prefix:
        raise ContractError("invalid prefix: leading, trailing, or doubled slash is forbidden")

    for segment in prefix.split("/"):
        if segment in ("", ".", ".."):
            raise ContractError("invalid prefix: dot or empty path segment is forbidden")
        if not _PREFIX_SEGMENT_RE.fullmatch(segment):
            raise ContractError("invalid prefix: unsafe characters in path segment")
        if segment in RESERVED_LAYOUT_SEGMENTS:
            raise ContractError("invalid prefix: overlaps internal object-store layout segment")
        if _ACCESS_KEY_SHAPE_RE.fullmatch(segment):
            raise ContractError("invalid prefix: credential-shaped segment is forbidden")
    return prefix


def make_target(bucket: str, account_id: str, region: str, prefix: str) -> ContractTarget:
    """Validate all target coordinates and construct an immutable ContractTarget."""
    return ContractTarget(
        bucket=validate_bucket(bucket),
        account_id=validate_account_id(account_id),
        region=validate_region(region),
        prefix=validate_prefix(prefix),
    )


def protected_object_arns(bucket: str, prefix: str) -> tuple[str, str]:
    """Return the exact S3 object ARN pair covering ``<prefix>`` and ``<prefix>/*``."""
    b = validate_bucket(bucket)
    p = validate_prefix(prefix)
    base = f"arn:{PARTITION}:s3:::{b}/{p}"
    return (base, f"{base}/*")


def generate_policy(
    bucket: str,
    prefix: str,
    *,
    account_id: str | None = None,
    region: str | None = None,
) -> dict:
    """Generate the canonical Deny-only S3 bucket policy for ``(bucket, prefix)``."""
    validate_bucket(bucket)
    validate_prefix(prefix)
    if account_id is not None:
        validate_account_id(account_id)
    if region is not None:
        validate_region(region)

    resources = list(protected_object_arns(bucket, prefix))
    return {
        "Version": POLICY_VERSION,
        "Statement": [
            {
                "Sid": STATEMENT_SIDS[0],
                "Effect": "Deny",
                "Principal": "*",
                "Action": "s3:PutObject",
                "Resource": list(resources),
                "Condition": {
                    "Null": {
                        "s3:if-none-match": "true",
                    },
                },
            },
            {
                "Sid": STATEMENT_SIDS[1],
                "Effect": "Deny",
                "Principal": "*",
                "Action": "s3:PutObject",
                "Resource": list(resources),
                "Condition": {
                    "StringNotEquals": {
                        "s3:if-none-match": "*",
                    },
                },
            },
            {
                "Sid": STATEMENT_SIDS[2],
                "Effect": "Deny",
                "Principal": "*",
                "Action": [
                    "s3:DeleteObject",
                    "s3:DeleteObjectVersion",
                ],
                "Resource": list(resources),
            },
            {
                "Sid": STATEMENT_SIDS[3],
                "Effect": "Deny",
                "Principal": "*",
                "Action": [
                    "s3:ReplicateObject",
                    "s3:ReplicateDelete",
                ],
                "Resource": list(resources),
            },
        ],
    }


def render_policy(
    bucket: str,
    prefix: str,
    *,
    account_id: str | None = None,
    region: str | None = None,
) -> str:
    """Render the canonical Deny-only S3 bucket policy as deterministic UTF-8 JSON text."""
    policy = generate_policy(bucket, prefix, account_id=account_id, region=region)
    rendered = json.dumps(policy, indent=2) + "\n"
    if len(rendered.encode("utf-8")) > MAX_POLICY_BYTES:
        raise ContractError("rendered policy exceeds S3 20 KiB bucket policy size limit")
    return rendered


def validate_evidence(evidence: dict, target: ContractTarget) -> None:
    """Validate trusted offline deployment evidence against ``target`` and retention prerequisites."""
    if type(target) is not ContractTarget:
        raise ContractError("invalid target: expected ContractTarget")
    checked_target = make_target(target.bucket, target.account_id, target.region, target.prefix)

    if type(evidence) is not dict:
        raise ContractError("evidence: top-level value must be an object")
    _check_no_control_chars(evidence, "evidence")

    missing = sorted(EXPECTED_EVIDENCE_KEYS - evidence.keys())
    if missing:
        raise ContractError(f"evidence: missing required field '{missing[0]}'")
    unknown = evidence.keys() - EXPECTED_EVIDENCE_KEYS
    if unknown:
        raise ContractError("evidence: unknown field is forbidden")

    schema_version = evidence["schema_version"]
    if type(schema_version) is not int or schema_version != EVIDENCE_SCHEMA_VERSION:
        raise ContractError("evidence: unsupported schema_version")

    ev_bucket = validate_bucket(evidence["bucket"])
    if ev_bucket != checked_target.bucket:
        raise ContractError("evidence: bucket does not match target")

    ev_account = validate_account_id(evidence["account_id"])
    if ev_account != checked_target.account_id:
        raise ContractError("evidence: account_id does not match target")

    ev_region = validate_region(evidence["region"])
    if ev_region != checked_target.region:
        raise ContractError("evidence: region does not match target")

    ev_prefix = validate_prefix(evidence["prefix"])
    if ev_prefix != checked_target.prefix:
        raise ContractError("evidence: prefix does not match target")

    bucket_type = evidence["bucket_type"]
    if type(bucket_type) is not str or bucket_type != BUCKET_TYPE:
        raise ContractError("evidence: bucket_type must be 'general-purpose'")

    versioning = evidence["versioning"]
    if type(versioning) is not str or versioning not in ALLOWED_VERSIONING:
        raise ContractError("evidence: versioning must be 'enabled' or 'disabled'")

    for flag in REQUIRED_EVIDENCE_FLAGS:
        val = evidence[flag]
        if type(val) is not bool or val is not True:
            raise ContractError(f"evidence: '{flag}' must be boolean true")


def _normalize_actions(raw_action: object) -> frozenset[str]:
    if type(raw_action) is str:
        items = [raw_action]
    elif type(raw_action) is list and raw_action:
        items = raw_action
    else:
        raise ContractError("policy: Action must be a non-empty string or list of strings")

    seen: set[str] = set()
    for item in items:
        if type(item) is not str or not item:
            raise ContractError("policy: Action entry must be a non-empty string")
        if "*" in item or "?" in item:
            raise ContractError("policy: wildcard Action is forbidden")
        if item not in ALLOWED_POLICY_ACTIONS:
            raise ContractError("policy: unsupported Action in strict profile")
        if item in seen:
            raise ContractError("policy: duplicate Action entry")
        seen.add(item)
    return frozenset(seen)


def _normalize_resources(raw_resource: object, expected_resources: frozenset[str]) -> frozenset[str]:
    if type(raw_resource) is not list or len(raw_resource) != 2:
        raise ContractError("policy: Resource must be the exact two-ARN protected prefix list")
    seen: set[str] = set()
    for item in raw_resource:
        if type(item) is not str or not item:
            raise ContractError("policy: Resource entry must be a non-empty string")
        if "$" in item or "{" in item or "}" in item or "?" in item:
            raise ContractError("policy: policy variables and '?' wildcards in Resource are forbidden")
        if item in seen:
            raise ContractError("policy: duplicate Resource entry")
        seen.add(item)
    resources = frozenset(seen)
    if resources != expected_resources:
        raise ContractError("policy: Resource does not match exact protected prefix scope")
    return resources


def _normalize_condition(stmt: dict) -> tuple:
    if "Condition" not in stmt:
        return ()
    cond = stmt["Condition"]
    if type(cond) is not dict or len(cond) != 1:
        raise ContractError("policy: Condition must contain exactly one operator block")
    ((operator, clause),) = cond.items()
    if type(operator) is not str or type(clause) is not dict or len(clause) != 1:
        raise ContractError("policy: Condition operator must map to a single condition key")
    ((cond_key, cond_val),) = clause.items()
    if type(cond_key) is not str or type(cond_val) is not str:
        raise ContractError("policy: Condition key and value must be strings")
    return ((operator, ((cond_key, cond_val),)),)


def check_policy(policy: dict, *, bucket: str, prefix: str) -> None:
    """Strictly compare ``policy`` against the canonical Deny-only protected-prefix profile."""
    validate_bucket(bucket)
    validate_prefix(prefix)

    if type(policy) is not dict:
        raise ContractError("policy: top-level value must be an object")
    _check_no_control_chars(policy, "policy")
    try:
        serialized = json.dumps(policy)
    except (TypeError, ValueError) as exc:
        raise ContractError("policy: non-serializable policy object") from exc
    if len(serialized.encode("utf-8")) > MAX_POLICY_BYTES:
        raise ContractError("policy: exceeds S3 20 KiB bucket policy size limit")

    if "Version" not in policy or "Statement" not in policy:
        raise ContractError("policy: missing required top-level Version or Statement")
    if set(policy.keys()) != {"Version", "Statement"}:
        raise ContractError("policy: unknown top-level field is forbidden")
    if type(policy["Version"]) is not str or policy["Version"] != POLICY_VERSION:
        raise ContractError("policy: Version must be '2012-10-17'")

    statements = policy["Statement"]
    if type(statements) is not list or not statements:
        raise ContractError("policy: Statement must be a non-empty list")

    expected_resources = frozenset(protected_object_arns(bucket, prefix))
    required_rules = {
        (
            frozenset({"s3:PutObject"}),
            expected_resources,
            (("Null", (("s3:if-none-match", "true"),)),),
        ): "put_missing_if_none_match",
        (
            frozenset({"s3:PutObject"}),
            expected_resources,
            (("StringNotEquals", (("s3:if-none-match", "*"),)),),
        ): "put_if_none_match_not_star",
        (
            frozenset({"s3:DeleteObject", "s3:DeleteObjectVersion"}),
            expected_resources,
            (),
        ): "delete_object_and_version",
        (
            frozenset({"s3:ReplicateObject", "s3:ReplicateDelete"}),
            expected_resources,
            (),
        ): "replicate_write_and_delete",
    }

    allowed_stmt_keys = {"Sid", "Effect", "Principal", "Action", "Resource", "Condition"}
    required_stmt_keys = {"Sid", "Effect", "Principal", "Action", "Resource"}
    seen_sids: set[str] = set()
    matched_rules: set[str] = set()

    for stmt in statements:
        if type(stmt) is not dict:
            raise ContractError("policy: each Statement entry must be an object")
        if any(neg in stmt for neg in ("NotPrincipal", "NotAction", "NotResource")):
            raise ContractError("policy: negative IAM elements are forbidden")
        if not required_stmt_keys.issubset(stmt.keys()):
            raise ContractError("policy: statement missing required field")
        if not set(stmt.keys()).issubset(allowed_stmt_keys):
            raise ContractError("policy: statement contains unknown field")

        sid = stmt["Sid"]
        if type(sid) is not str or not _SID_RE.fullmatch(sid):
            raise ContractError("policy: Sid must be 1..64 ASCII alphanumeric characters")
        if sid in seen_sids:
            raise ContractError("policy: duplicate statement Sid")
        seen_sids.add(sid)

        effect = stmt["Effect"]
        if effect == "Allow":
            raise ContractError("policy: grants are forbidden; Effect must be 'Deny'")
        if type(effect) is not str or effect != "Deny":
            raise ContractError("policy: statement Effect must be 'Deny'")

        principal = stmt["Principal"]
        if type(principal) is not str or principal != "*":
            raise ContractError("policy: statement Principal must be '*'")

        actions = _normalize_actions(stmt["Action"])
        resources = _normalize_resources(stmt["Resource"], expected_resources)
        condition = _normalize_condition(stmt)

        signature = (actions, resources, condition)
        rule_name = required_rules.get(signature)
        if rule_name is None:
            raise ContractError("policy: weakened, extra, or unrecognized statement")
        if rule_name in matched_rules:
            raise ContractError("policy: duplicate guardrail rule")
        matched_rules.add(rule_name)

    for rule_name in required_rules.values():
        if rule_name not in matched_rules:
            raise ContractError(f"policy: missing required guardrail '{rule_name}'")


def check_contract(
    *,
    target: ContractTarget,
    policy: dict | bytes | str,
    evidence: dict | bytes | str,
) -> None:
    """Validate target coordinates, trusted offline deployment evidence, and bucket policy together."""
    if type(target) is not ContractTarget:
        raise ContractError("invalid target: expected ContractTarget")
    checked_target = make_target(target.bucket, target.account_id, target.region, target.prefix)

    if type(evidence) in (bytes, str):
        evidence_doc = loads_strict_json(evidence, max_bytes=MAX_EVIDENCE_BYTES, what="evidence")
    elif type(evidence) is dict:
        evidence_doc = evidence
    else:
        raise ContractError("evidence: expected dict, bytes, or str")

    validate_evidence(evidence_doc, checked_target)

    if type(policy) in (bytes, str):
        policy_doc = loads_strict_json(policy, max_bytes=MAX_POLICY_BYTES, what="policy")
    elif type(policy) is dict:
        policy_doc = policy
    else:
        raise ContractError("policy: expected dict, bytes, or str")

    check_policy(policy_doc, bucket=checked_target.bucket, prefix=checked_target.prefix)


def _read_regular_file(path_str: str, *, max_bytes: int, what: str) -> bytes:
    if not path_str or _has_control_char(path_str):
        raise ContractError(f"{what}: invalid file path")
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(path_str, flags)
    except OSError as exc:
        if exc.errno == errno.ELOOP:
            raise ContractError(f"{what}: symlinked file is forbidden") from exc
        raise ContractError(f"{what}: cannot open input file") from exc
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise ContractError(f"{what}: input path must be a regular file")
        if st.st_size > max_bytes:
            raise ContractError(f"{what}: file exceeds maximum byte size")
        chunks: list[bytes] = []
        total = 0
        while True:
            chunk = os.read(fd, min(65536, max_bytes + 1 - total))
            if not chunk:
                break
            chunks.append(chunk)
            total += len(chunk)
            if total > max_bytes:
                raise ContractError(f"{what}: file exceeds maximum byte size")
        return b"".join(chunks)
    finally:
        os.close(fd)


def _write_exclusive_file(path_str: str, data: bytes) -> None:
    if not path_str or _has_control_char(path_str):
        raise ContractError("output: invalid file path")
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(path_str, flags, 0o600)
    except OSError as exc:
        raise ContractError("output: cannot create exclusive output file") from exc
    try:
        view = memoryview(data)
        written = 0
        while written < len(data):
            n = os.write(fd, view[written:])
            if n <= 0:
                raise ContractError("output: short write")
            written += n
    finally:
        os.close(fd)


class _SafeArgumentParser(argparse.ArgumentParser):
    def error(self, message: str) -> None:  # noqa: ARG002
        # Never echo raw CLI argument values, which could contain paths or secrets.
        sys.stderr.write(
            "usage: s3_contract.py {generate,check} --bucket BUCKET "
            "--account-id ACCOUNT_ID --region REGION --prefix PREFIX [...]\n"
        )
        raise SystemExit(2)


def _parse_args(argv: list[str]) -> argparse.Namespace:
    if "--" in argv:
        _SafeArgumentParser(prog="s3_contract.py", add_help=False).error("end-of-options forbidden")
    option_names = [arg.partition("=")[0] for arg in argv if arg.startswith("-")]
    if len(option_names) != len(set(option_names)):
        _SafeArgumentParser(prog="s3_contract.py", add_help=False).error("duplicate option")

    parser = _SafeArgumentParser(prog="s3_contract.py", allow_abbrev=False, add_help=True)
    subparsers = parser.add_subparsers(dest="command", parser_class=_SafeArgumentParser)
    subparsers.required = True

    def add_target_args(sub: argparse.ArgumentParser) -> None:
        sub.add_argument("--bucket", required=True)
        sub.add_argument("--account-id", required=True)
        sub.add_argument("--region", required=True)
        sub.add_argument("--prefix", required=True)

    gen = subparsers.add_parser("generate", allow_abbrev=False)
    add_target_args(gen)
    gen.add_argument("--output")

    chk = subparsers.add_parser("check", allow_abbrev=False)
    add_target_args(chk)
    chk.add_argument("--policy", required=True)
    chk.add_argument("--evidence", required=True)

    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = _parse_args(sys.argv[1:] if argv is None else list(argv))
    try:
        target = make_target(args.bucket, args.account_id, args.region, args.prefix)
        if args.command == "generate":
            rendered = render_policy(
                target.bucket,
                target.prefix,
                account_id=target.account_id,
                region=target.region,
            )
            if args.output is not None:
                _write_exclusive_file(args.output, rendered.encode("utf-8"))
            else:
                try:
                    sys.stdout.write(rendered)
                    sys.stdout.flush()
                except OSError:
                    if __name__ == "__main__":
                        # Do not retry buffered output at shutdown and exit with 120.
                        sys.stdout = None
                    raise
            return 0

        evidence_raw = _read_regular_file(args.evidence, max_bytes=MAX_EVIDENCE_BYTES, what="evidence")
        policy_raw = _read_regular_file(args.policy, max_bytes=MAX_POLICY_BYTES, what="policy")
        check_contract(target=target, policy=policy_raw, evidence=evidence_raw)
        return 0
    except ContractError as exc:
        sys.stderr.write(f"s3_contract error: {exc}\n")
        return 1
    except OSError:
        sys.stderr.write("s3_contract error: I/O failure\n")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
