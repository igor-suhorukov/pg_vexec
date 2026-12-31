# SPDX-License-Identifier: Apache-2.0
"""Single-database backup and recovery with pg_dump_parquet."""
from .database import restore_into

__all__ = ["restore_into"]
