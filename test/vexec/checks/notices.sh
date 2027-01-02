#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# Check project and bundled source headers, plus the notices we distribute.
# A file may have multiple copyright holders. Check its license separately.
set -u
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$here/../../.." && pwd)"
cd "$ROOT" || exit 1

third_party() {
	case "$1" in
		modules/vexec/batch/arrow_abi.h|modules/vexec/pgxs/include/cb_*.h|modules/vexec/pgxs/include/gp_*.h|modules/vexec_test/nanoarrow/*) return 0 ;;
		modules/vexec_flight/src/arrow_abi.h|modules/vexec_flight/proto/*.proto|modules/vexec_flight/proto/README) return 0 ;;
	esac
	return 1
}

requires_copyright() {
	case "$1" in
		# Shared headers that must match external checkouts byte for byte.
		*/pg_otel_probe_api.h|include/vexec_source.h|include/vexec_sink.h) return 1 ;;
		*.c|*.h|*.cpp|*.inc|*.rs|*.cu|*.comp|*.control|*--*.sql|cli/pgvexec/pgvexec-lance) return 0 ;;
	esac
	return 1
}

# Pin the upstream blocks, leaving project text and additional credits free
# to change. The Arrow extracts use the common ASF attribution, Cloudberry
# includes the VMware notice, and PostgreSQL supplies the full COPYRIGHT.
check_notice() {
	local title=$1 last=$2 expected=$3 actual
	actual=$(sed -n "/^$title\$/,/^$last/p" NOTICE | sha256sum)
	if [[ ${actual%% *} != "$expected" ]]; then
		echo "  NOTICE: missing or changed $title attribution"
		fail=1
	fi
}

fail=0
n=0
grep -Fxq 'Created by Igor Suhorukov' NOTICE && grep -Fxq 'https://github.com/igor-suhorukov/pg_vexec' NOTICE || {
	echo '  NOTICE: missing creator or project URL'
	fail=1
}
check_notice 'Apache Arrow' 'The Apache Software Foundation (' \
	6f2792eda3e0456c316cca815fbf4c088f9fe97e8b1a0b44300e0449a15da696
check_notice 'Apache Arrow nanoarrow' 'The Apache Software Foundation (' \
	09026abb630fd06cb418815d48535cd46cb102fe6fc307debb586fa2ac49482e
check_notice 'Apache Cloudberry (Incubating)' 'Copyright (c) 2004-2020' \
	c769387691f08edfbae959d15563d77f46f839365672185e35f6de1ee2f2b59c
check_notice 'PostgreSQL Database Management System' 'PROVIDE MAINTENANCE,' \
	3d6af92ff8a4c2cdf69afb1cf44edea727922f5cd0cf8b5f72b11cdecac8fdfd

while IFS= read -r f; do
	# Data fixtures, generated lockfiles and patch context are not source headers.
	case "$f" in
		modules/vexec_parquet/test/data/pg_lake/LICENSE)
			echo "0d542e0c8804e39aa7f37eb00da5a762149dc682d7829451287e11b938e94594  $f" |
				sha256sum --check --status || { echo "  $f: unexpected license text"; fail=1; }
			continue ;;
		modules/vexec_parquet/test/data/pg_lake/test_types/*|*/Cargo.lock|*.json|*.md|*/.gitattributes|*/requirements.txt) continue ;;
		modules/pg_dump_parquet/*.patch|modules/vexec_duckdb/patches/*.patch|cli/pgvexec/pgvexec) continue ;;
	esac
	n=$((n + 1))
	if [ "$f" = LICENSE ] || [ "$f" = modules/vexec_matview/LICENSE ]; then
		echo "cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30  $f" |
			sha256sum --check --status || { echo "  $f: unexpected license text"; fail=1; }
		continue
	fi
	if third_party "$f"; then
		if ! grep -q "Licensed to the Apache Software Foundation" "$f" && [ "$(basename "$f")" != README ]; then
			echo "  $f: a copied file without its Apache-2.0 notice"
			fail=1
		fi
		continue
	fi
	header=$(head -5 "$f")
	if requires_copyright "$f" && ! grep -Eq 'SPDX-FileCopyrightText: [0-9]{4}(-[0-9]{4})? [[:alnum:]]' <<< "$header"; then
		echo "  $f: missing SPDX copyright holder"
		fail=1
	fi
	license=Apache-2.0
	case "$f" in
		modules/vexec/exec/aggtrans.c|modules/vexec/plan/join.c|modules/vexec_flight/src/hba.c)
			license='Apache-2.0 AND PostgreSQL'
			if ! grep -Fq 'Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group' "$f" \
				|| ! grep -Fq 'Portions Copyright (c) 1994, Regents of the University of California' "$f" \
				|| ! grep -Fq "$f" NOTICE; then
				echo "  $f: incomplete PostgreSQL attribution"
				fail=1
			fi ;;
	esac
	tag=$(grep -o 'SPDX-License-Identifier: .*' <<< "$header")
	if [[ ${tag% \*/} != "SPDX-License-Identifier: $license" ]]; then
		echo "  $f: expected SPDX-License-Identifier: $license in its first lines"
		fail=1
	fi
	# this check names the notices it looks for
	[ "$f" = test/vexec/checks/notices.sh ] && continue
	if grep -n -i -E "licensed under|licensed to|GNU (Affero |Lesser )?General Public|AGPL|Timescale License|Huawei|openGauss Global" "$f" \
		| grep -v -i -E "openGauss's|openGauss (is|was|and|,)|from reading openGauss|reading openGauss|openGauss-server/" ; then
		echo "  $f: unexpected third-party notice"
		fail=1
	fi
done < <(git ls-files --cached --others --exclude-standard LICENSE modules include cli examples mcp test/vexec docker/Dockerfile.vexec docker/Dockerfile.vanillaorca docker/vexec.yml \
	| grep -v -E '/(expected|results)/|\.out$|/(corpus-)?kept/|/(README\.md|\.gitignore)$')
echo "notices: $n files, $([ $fail -eq 0 ] && echo "source headers and third-party notices verified" || echo "some failed")"
exit $fail
