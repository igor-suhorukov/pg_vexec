#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Optional external S3 check after the Parquet build, using an isolated cluster.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
. "$here/lib.sh"
: "${VPQ_ICEBERG_TEST_BUCKET:?Set VPQ_ICEBERG_TEST_BUCKET to a disposable S3 bucket}"
W="$(mktemp -d "${TMPDIR:-/tmp}/iceberg-s3-XXXXXX")"
server_init "$W" "shared_preload_libraries='vexec,vexec_parquet'"
server_start "$W"
trap 'server_stop "$W"' EXIT
export PGHOST="$W/sock"
"${VPQ_PYTHON:-/opt/arrow/bin/python}" "$here/../../modules/vexec_parquet/test/data/iceberg_s3.py"
