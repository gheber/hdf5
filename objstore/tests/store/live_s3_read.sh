#!/bin/sh
# M7.8a: stage the M7.4 synthetic pair under a fresh experiments/read/<timestamp>/ prefix and run the
# opt-in live read test against it. See objstore/docs/history/m7-s3.md.
#
# Writes to S3 only with `put-object --if-none-match '*'` (conditional create) on keys under the fresh
# prefix. With --replace it also makes one `--if-match` conditional overwrite of the sidecar this run
# created itself. It never deletes and never touches any other existing object. The test itself issues
# HEAD and GET only. Needs Linux and the AWS CLI (v2 supports --if-none-match and --if-match).
# Credentials come from the AWS CLI profile and the CRT default chain; this script never prints them.
#
# usage: live_s3_read.sh <build-dir> [--replace]
#   --replace  after the normal run, conditionally replace the sidecar of this fresh fixture with
#              different bytes of the same size and check that the old pin still reads the old
#              version and that a pin on the wrong version fails.
set -eu

build=${1:?usage: live_s3_read.sh <build-dir> [--replace]}
replace=${2:-}
profile=${AWS_PROFILE_NAME:-hdf5-objstore}
region=${OBJSTORE_LIVE_S3_REGION:-us-east-2}
bucket=${OBJSTORE_LIVE_S3_BUCKET:-gheber-hdf5-objstore-test}
ts=$(date -u +%Y%m%dT%H%M%SZ)
prefix=experiments/read
test_exe=$build/test_store_s3_live_read
work=$(mktemp -d "${TMPDIR:-/tmp}/objstore_live_read_stage.XXXXXX")
trap 'rm -rf "$work"' EXIT

aws_s3api() { aws s3api --profile "$profile" --region "$region" "$@"; }

"$test_exe" emit "$work"

valid_version() { # a real version ID: not empty, not the CLI's "None", not S3's unversioned "null"
    case $1 in '' | None | null) echo "invalid version ID '$1': is bucket versioning enabled?" >&2; exit 1 ;; esac
}

put() { # put <local file> <key under $prefix/$ts>; prints the version id
    v=$(aws_s3api put-object --bucket "$bucket" --key "$prefix/$ts/$2" --body "$1" \
        --if-none-match '*' --query VersionId --output text)
    valid_version "$v"
    echo "$v"
}
base_ver=$(put "$work/pair.h5" pair.h5)
side_ver=$(put "$work/pair.h5.onion" pair.h5.onion)
echo "staged s3://$bucket/$prefix/$ts/{pair.h5,pair.h5.onion}"

run() { # run <extra env...> -- test arguments
    env AWS_PROFILE="$profile" OBJSTORE_LIVE_S3_BUCKET="$bucket" OBJSTORE_LIVE_S3_REGION="$region" \
        OBJSTORE_LIVE_S3_PREFIX="$prefix" OBJSTORE_LIVE_S3_KEY="$ts" "$@"
}

echo "== pinned versions: import, exact export, native H5Dread, fresh process"
run OBJSTORE_LIVE_S3_BASE_VERSION="$base_ver" OBJSTORE_LIVE_S3_SIDECAR_VERSION="$side_ver" \
    "$test_exe" all

if [ "$replace" = "--replace" ]; then
    # Import once with the old pins and keep the local lineage for the later reads.
    imp=$(mktemp -d "${TMPDIR:-/tmp}/objstore_live_read_hist.XXXXXX")
    trap 'rm -rf "$work" "$imp"' EXIT
    run OBJSTORE_LIVE_S3_BASE_VERSION="$base_ver" OBJSTORE_LIVE_S3_SIDECAR_VERSION="$side_ver" \
        "$test_exe" import "$imp"
    # Conditional create cannot replace. A second create must be refused, which proves the guard.
    if dup=$(aws_s3api put-object --bucket "$bucket" --key "$prefix/$ts/pair.h5.onion" \
        --body "$work/replaced.onion" --if-none-match '*' 2>&1); then
        echo "unexpected: conditional create replaced an existing object" >&2
        exit 1
    fi
    case $dup in
    *PreconditionFailed*) ;;
    *) echo "duplicate PUT failed, but not with PreconditionFailed" >&2; exit 1 ;;
    esac
    echo "second create-if-absent was refused with PreconditionFailed"
    # Replacement of our own fresh fixture, conditional on the exact ETag of the current version.
    etag=$(aws_s3api head-object --bucket "$bucket" --key "$prefix/$ts/pair.h5.onion" \
        --version-id "$side_ver" --query ETag --output text)
    new_ver=$(aws_s3api put-object --bucket "$bucket" --key "$prefix/$ts/pair.h5.onion" \
        --body "$work/replaced.onion" --if-match "$etag" --query VersionId --output text)
    valid_version "$new_ver"
    [ "$new_ver" != "$side_ver" ]
    echo "replaced own sidecar: new version differs from the pinned one"
    echo "== historical pin after replacement: must still read the original bytes"
    run OBJSTORE_LIVE_S3_BASE_VERSION="$base_ver" OBJSTORE_LIVE_S3_SIDECAR_VERSION="$side_ver" \
        "$test_exe" read "$imp"
    # The commit stores its pins, so a read follows the import pins, not the environment. A wrong
    # pin is therefore tested where pins are supplied: at import.
    echo "== wrong pins at import: each must fail with no commit"
    bad=$(mktemp -d "${TMPDIR:-/tmp}/objstore_live_read_bad.XXXXXX")
    trap 'rm -rf "$work" "$imp" "$bad"' EXIT
    echo "-- sidecar pinned to its replacement version (different bytes, digest mismatch)"
    run OBJSTORE_LIVE_S3_BASE_VERSION="$base_ver" OBJSTORE_LIVE_S3_SIDECAR_VERSION="$new_ver" \
        OBJSTORE_LIVE_S3_EXPECT_FAIL=corrupt "$test_exe" import "$bad"
    echo "-- sidecar pinned to the base object's version ID (belongs to another key)"
    run OBJSTORE_LIVE_S3_BASE_VERSION="$base_ver" OBJSTORE_LIVE_S3_SIDECAR_VERSION="$base_ver" \
        OBJSTORE_LIVE_S3_EXPECT_FAIL=not_found "$test_exe" import "$bad"
    [ ! -e "$bad/commit.hex" ]
fi
echo "prefix: s3://$bucket/$prefix/$ts/"
