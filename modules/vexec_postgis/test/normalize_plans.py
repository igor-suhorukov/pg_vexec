#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Normalize scan names in a temporary copy of PostGIS's core SQL tests."""

from pathlib import Path
import re
import sys


QNODES = re.compile(
    rb"(\bCREATE OR REPLACE FUNCTION qnodes\(q text\) RETURNS text\s+"
    rb"LANGUAGE 'plpgsql' AS\s+\$\$)(.*?)(\$\$;)",
    re.IGNORECASE | re.DOTALL,
)
GUARD = b"    IF mat IS NOT NULL THEN\n"
CANONICALIZE = b"""      mat[1] := CASE mat[1]
        WHEN 'Vec Seq Scan' THEN 'Seq Scan'
        WHEN 'Vec Bitmap Heap Scan' THEN 'Bitmap Heap Scan'
        ELSE mat[1]
      END;
"""


def normalize_qnodes(match):
    body = match[2]
    if CANONICALIZE not in body:
        if body.count(GUARD) != 1:
            raise ValueError("unrecognized qnodes scan extraction")
        body = body.replace(GUARD, GUARD + CANONICALIZE)
    return match[1] + body + match[3]


def main(core):
    count = 0
    for sql in sorted(core.glob("*.sql")):
        source = sql.read_bytes()
        try:
            normalized = QNODES.sub(normalize_qnodes, source)
        except ValueError as error:
            raise SystemExit(f"{sql}: {error}") from error
        if normalized != source:
            sql.write_bytes(normalized)
            count += 1
    print(f"Normalized qnodes scan names in {count} PostGIS core tests")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
