# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
"""Entry point for the isolated Python interpreter started by pg_dump_parquet."""
from pathlib import Path
import sys

if not __package__:
    # Python -I <package-directory> puts that directory on the import path.
    # Import the same package as a caller using the installed Python API.
    sys.path[0] = str(Path(__file__).resolve().parents[1])

try:
    from pg_dump_parquet_io.database import export, restore

    if sys.argv[1] == "--verify":
        from pg_dump_parquet_io.verification import verify_cli
        verify_cli(sys.argv[3:])
    elif sys.argv[1] == "--restore":
        restore(sys.argv[2], sys.argv[3:])
    else:
        export(*sys.argv[1:])
except Exception as exc:
    sys.exit(f"pg_dump_parquet: error: {exc}")
