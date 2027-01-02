# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
"""Store pg_dumpall SQL separately and restore only requested cluster objects."""
from io import BytesIO
import json
import os
import re


INDEX_MARKER = b"\n-- pg_dump_parquet globals index "


def ranges(data, names):
    # PostgreSQL identifiers and paths can contain any character except NUL.
    # Positions are byte offsets in globals.sql, including for UTF-8 names.
    fields = data.decode("utf-8").split("\0")
    if fields.pop() != "" or len(fields) % 5:
        raise ValueError("invalid globals index")
    return [fields[i:i + names] + list(map(int, fields[i + names:i + 5]))
            for i in range(0, len(fields), 5)]


def save_globals(output, stream, block):
    roles = ranges(block(stream), 1)
    spaces = ranges(block(stream), 2)
    script = block(stream)
    index = {}
    if output.opts.globals in ("roles", "all"):
        index["roles"] = roles
    if output.opts.globals in ("tablespaces", "all"):
        index["tablespaces"] = spaces
    # Keep byte offsets with the exact script they index. A final SQL comment
    # works in psql and JSON escaping keeps arbitrary names on a single line.
    trailer = INDEX_MARKER + json.dumps(index, separators=(",", ":")).encode() + b"\n"
    output.extras["globals"] = output.save_sidecar("globals.sql", BytesIO(script + trailer))


def restore_options(parser):
    parser.add_argument("--include-globals", action="store_true", help="apply all saved roles and tablespaces")
    parser.add_argument("--include-roles", action="store_true", help="create or update saved roles and memberships")
    parser.add_argument("--include-tablespaces", action="store_true", help="create saved tablespaces")
    parser.add_argument("--no-role-passwords", action="store_true", help="skip saved password hashes")
    parser.add_argument("--tablespace-mapping", action="append", default=[], metavar="OLD=NEW",
                        help="relocate a tablespace on the destination server (repeatable)")


def mappings(options, spaces):
    paths = {space[1] for space in spaces}
    mapping = {}
    for value in options:
        pair = re.split(r"(?<!\\)=", value, maxsplit=1)
        if len(pair) != 2 or not all(os.path.isabs(p) for p in pair):
            raise ValueError("--tablespace-mapping expects absolute paths OLD=NEW")
        old, new = (p.replace(r"\=", "=") for p in pair)
        if "'" in new:
            raise ValueError("tablespace location cannot contain single quotes")
        if old not in paths or old in mapping:
            raise ValueError(f"unknown or duplicate tablespace mapping: {old}")
        mapping[old] = new
    if len({mapping.get(p, p) for p in paths}) != len(paths):
        raise ValueError("tablespace mappings have duplicate target paths")
    return mapping


def role_commands(script, roles, end, existing, skip_passwords):
    # Remove redundant CREATEs (particularly the bootstrap superuser).
    # Keep pg_dumpall's ALTERs, role settings, ACLs and membership grants.
    result = bytearray()
    pos = 0
    for name, start, create_end, password, password_end in roles:
        if not pos <= start < create_end <= password <= password_end <= end:
            raise ValueError("invalid role offsets in globals index")
        result.extend(script[pos:start if name in existing else create_end])
        pos = create_end
        if skip_passwords:
            result.extend(script[pos:password])
            pos = password_end
    result.extend(script[pos:end])
    return result.decode("utf-8")


def read_globals(storage, manifest):
    item = manifest["globals"]
    with storage.sidecar(item, "globals.sql") as source:
        script = source.read()
    if manifest["version"] == 5:
        script, marker, trailer = script.rpartition(INDEX_MARKER)
        if not marker:
            raise ValueError("missing globals index")
        item = json.loads(trailer)
    if "roles" not in item and "tablespaces" not in item:
        raise ValueError("empty globals index")
    entries = item.get("tablespaces", [])
    for i, (name, path, start, location, end) in enumerate(entries):
        next_start = entries[i + 1][2] if i + 1 < len(entries) else len(script)
        if not 0 <= start < location < end <= next_start <= len(script):
            raise ValueError("invalid tablespace offsets in globals index")
    return script, item


def restore_globals(conn, storage, manifest, opts):
    from psycopg import sql

    item = manifest.get("globals", {})
    if item and (opts.include_roles or opts.include_tablespaces or opts.include_globals):
        script, item = read_globals(storage, manifest)
    roles = opts.include_roles or (opts.include_globals and "roles" in item)
    spaces = opts.include_tablespaces or (opts.include_globals and "tablespaces" in item)
    if opts.no_role_passwords and not roles:
        raise ValueError("--no-role-passwords requires role recovery")
    if opts.tablespace_mapping and not spaces:
        raise ValueError("--tablespace-mapping requires --include-tablespaces or --include-globals")
    if (opts.include_globals and not item or roles and "roles" not in item
            or spaces and "tablespaces" not in item):
        raise ValueError("requested cluster objects are missing from this export")
    if not (roles or spaces):
        return

    entries = item.get("tablespaces", [])
    role_end = entries[0][2] if entries else len(script)
    mapping = mappings(opts.tablespace_mapping, entries)
    # CREATE TABLESPACE must be a top-level statement. Validate all mappings
    # and existing locations before making any changes to the cluster.
    conn.autocommit = True
    conn.execute("SET standard_conforming_strings = on")
    conn.execute("SET search_path = pg_catalog")
    creates = []
    if spaces:
        existing = dict(conn.execute("SELECT spcname, pg_tablespace_location(oid) FROM pg_tablespace"))
        for i, (name, path, start, location, end) in enumerate(entries):
            next_start = entries[i + 1][2] if i + 1 < len(entries) else len(script)
            command = None
            if name in existing:
                if existing[name] != mapping.get(path, path):
                    raise ValueError(f"existing tablespace {name} has a different location")
            elif path in mapping:
                command = sql.SQL(script[start:location].decode()) + sql.Literal(mapping[path])
            else:
                command = script[start:end].decode()
            creates.append((command, script[end:next_start].decode().strip()))
    if roles:
        existing = {row[0] for row in conn.execute("SELECT rolname FROM pg_roles")}
        commands = role_commands(script, item["roles"], role_end, existing, opts.no_role_passwords)
        with conn.transaction():
            conn.execute(commands, prepare=False)
    for command, extra in creates:
        if command:
            conn.execute(command)
        if extra:
            conn.execute(extra, prepare=False)
    conn.execute("RESET search_path")
    conn.autocommit = False
