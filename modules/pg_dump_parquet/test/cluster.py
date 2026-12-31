# SPDX-License-Identifier: Apache-2.0
"""Private PostgreSQL cluster shared by the integration tests and benchmark."""
from contextlib import contextmanager
import os
from pathlib import Path
import subprocess
import tempfile
from unittest.mock import patch

import psycopg

PROGRAM = Path(__file__).resolve().parents[1] / "pg_dump_parquet"


def sql(text, database="postgres"):
    return subprocess.check_output(["psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-d", database],
                                   input=text, text=True).strip()


@contextmanager
def cluster():
    with patch.dict(os.environ), tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        db = root / "db"
        for key in ("PGHOSTADDR", "PGSERVICE", "PGOPTIONS"):
            os.environ.pop(key, None)
        os.environ.update(PGHOST=tmp, PGUSER="postgres", PGPORT="55437", PGDATABASE="postgres")
        subprocess.run(["initdb", "-D", db, "-U", "postgres", "-A", "trust", "--no-sync",
                        "--locale=C", "-E", "UTF8"], check=True, stdout=subprocess.DEVNULL)
        ctl = ["pg_ctl", "-D", db, "-s", "-w"]
        subprocess.run([*ctl, "-l", root / "pg.log", "-o",
                        f"-F -k '{tmp}' -p 55437 -c listen_addresses='' -c max_prepared_transactions=4",
                        "start"], check=True)
        try:
            yield root
        finally:
            subprocess.run([*ctl, "stop", "-m", "fast"], check=True)


@contextmanager
def exported_snapshot(database="postgres"):
    with psycopg.connect(dbname=database) as conn:
        conn.execute("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY")
        yield conn.execute("SELECT pg_export_snapshot()").fetchone()[0]
