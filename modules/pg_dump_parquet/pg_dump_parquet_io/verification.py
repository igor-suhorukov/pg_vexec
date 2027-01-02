# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
"""Read and validate a database backup without executing SQL."""
import argparse
from itertools import chain
import json
from pathlib import Path

from .cluster_objects import read_globals, role_commands
from .database import open_backup, print_event, process_database, progress_option, restore_scripts
from .writer import catalog_options


def check_tables(manifest):
    tables = manifest["tables"]
    if not isinstance(tables, list):
        raise ValueError("invalid table list in manifest")
    objects = manifest.get("large_objects", {})
    if objects.get("layout") == "table":
        tables = [*tables, objects]
        if type(objects.get("bytes")) is not int or objects["bytes"] < 0:
            raise ValueError("invalid large object byte count")
    seen = set()
    for entry in tables:
        key = (entry["schema"], entry["table"])
        if key in seen and entry is not objects:
            raise ValueError(f"duplicate table in manifest: {key}")
        seen.add(key)
        names = entry["columns"]
        target = entry.get("target", list(key))
        if (not isinstance(names, list) or not names or len(names) != len(set(names))
                or not isinstance(target, list) or len(target) != 2
                or not all(isinstance(n, str) and n and "\0" not in n for n in (*key, *names, *target))
                or type(entry["rows"]) is not int or entry["rows"] < 0):
            raise ValueError(f"invalid table description in manifest: {key}")
        if manifest["format"] == "iceberg" and manifest["version"] == 5:
            if not entry.get("uuid") or not entry.get("snapshot_id"):
                raise ValueError(f"missing Iceberg snapshot or table identity: {key}")
        if "file" in entry and "files" in entry:
            raise ValueError(f"ambiguous data files for table: {key}")


def verify(path, *, progress=None, iceberg_catalog=None, catalog_uri=None,
           catalog_warehouse=None, catalog_namespace=None):
    """Verify a complete export and return its measured totals. Raise on any error."""
    storage, manifest, opts = open_backup(path, iceberg_catalog, catalog_uri, catalog_warehouse,
                                          catalog_namespace)
    check_tables(manifest)
    if "sha256" in manifest:
        if not isinstance(manifest["sha256"], dict):
            raise ValueError("invalid SHA-256 index")
        storage.checksums = manifest["sha256"].copy()
    scripts = restore_scripts(storage, manifest, opts)
    pre, loads, post = scripts
    if manifest["version"] == 5 and not pre:
        raise ValueError("empty pre-data script")
    for sql in chain((pre, post), chain.from_iterable(loads.values())):
        if sql is not None and (not isinstance(sql, str) or "\0" in sql):
            raise ValueError("invalid database SQL")
    if "globals" in manifest:
        script, index = read_globals(storage, manifest)
        script.decode("utf-8")
        entries = index.get("tablespaces", [])
        role_commands(script, index.get("roles", []), entries[0][2] if entries else len(script), set(), True)
    executable = Path(__file__).resolve().parents[1] / "pg_dump_parquet"
    result = process_database(None, storage, manifest, scripts, opts, executable, progress)
    if storage.checksums:
        raise ValueError("unreferenced file in SHA-256 index")
    return dict(result, verified=True, globals="globals" in manifest,
                checksums=len(manifest.get("sha256", {})))


def verify_cli(args):
    parser = argparse.ArgumentParser(prog="pg_dump_parquet --verify",
                                     description="Check a backup without a database and print JSON totals.")
    parser.add_argument("-f", "--file", dest="path", required=True, help="local path or s3://BUCKET/PREFIX")
    catalog_options(parser)
    progress_option(parser)
    options = vars(parser.parse_args(args))
    progress = options.pop("progress_json")
    result = verify(**options, progress=print_event if progress else None)
    if progress:
        print_event({"event": "complete", **result})
    else:
        print(json.dumps(result))
