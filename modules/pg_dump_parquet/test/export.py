# SPDX-License-Identifier: Apache-2.0
"""Round trips against a disposable PostgreSQL instance and a loopback S3 server."""
from datetime import date, datetime, time, timezone
from decimal import Decimal
from hashlib import sha256
import json
import logging
import os
import subprocess
import sys
import unittest

import boto3
from moto.server import ThreadedMotoServer
import psycopg
import pyarrow as pa
import pyarrow.parquet as pq
from pyiceberg.table import StaticTable

from cluster import PROGRAM, cluster, exported_snapshot, sql

sys.path.insert(0, str(PROGRAM.parent))
from pg_dump_parquet_io import restore_into, verify


def dump(*args, error=None):
    run = subprocess.run([PROGRAM, *args], capture_output=True, text=True, timeout=60)
    if error:
        if run.returncode == 0 or error not in run.stderr:
            raise AssertionError((args, run.returncode, run.stderr))
    elif run.returncode or run.stdout:
        raise AssertionError((args, run.returncode, run.stderr, run.stdout))
    return run.stderr


class Export(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = cls.enterClassContext(cluster())
        os.environ.update(AWS_ACCESS_KEY_ID="testing", AWS_SECRET_ACCESS_KEY="testing",
                          AWS_REGION="us-east-1", AWS_EC2_METADATA_DISABLED="true")
        sql(r"""
            CREATE SCHEMA src;
            CREATE TABLE src.mixed (id bigint, dropped int, label text, price numeric(12,3),
                d date, ts timestamp(3), tz timestamptz, t time, flag boolean, raw bytea,
                unbounded numeric, a int[], j jsonb, small smallint, f real, g double precision,
                computed bigint GENERATED ALWAYS AS (id * 2) STORED);
            ALTER TABLE src.mixed DROP COLUMN dropped;
            INSERT INTO src.mixed VALUES (9007199254740993, E'abc" ,\t\n\rß☃', -87.021,
                '2026-10-01', '2026-10-01 11:22:33.456', '2026-10-01 11:22:33.456789+03',
                '01:02:03.000001', true, decode('0001feff','hex'), 1.2345678901234567890,
                '{1,NULL,3}', '{"key":7}', -12, 1.5, 'Infinity');
            INSERT INTO src.mixed (label,flag,raw) VALUES ('\N', false, ''), ('', NULL, NULL),
                (NULL, NULL, NULL), ('\.', NULL, NULL);
            CREATE TABLE src.empty ("c.name" int);
            CREATE UNLOGGED TABLE src.unlogged (i int);
            CREATE TABLE src.omit (i int);
            CREATE TABLE src.big AS SELECT i, 'value-' || i AS v FROM generate_series(1,150001) i;
            CREATE TABLE src.parent(i int) PARTITION BY LIST(i);
            CREATE TABLE src.leaf PARTITION OF src.parent FOR VALUES IN (1);
            INSERT INTO src.parent VALUES (1);
            CREATE VIEW src.view AS SELECT * FROM src.mixed;
            CREATE SCHEMA "..";
            CREATE TABLE ".."."../weird""name" ("str
col" text);
            INSERT INTO ".."."../weird""name" VALUES (U&'\FEFFabc'), (''), ('\N'), (NULL);
            CREATE TABLE public.mixed (key integer);
            INSERT INTO public.mixed VALUES (22);
            CREATE TABLE public.secure(i int);
            INSERT INTO public.secure VALUES (5),(10);
            CREATE ROLE limited;
            GRANT SELECT ON public.secure TO limited;
            ALTER TABLE public.secure ENABLE ROW LEVEL SECURITY;
            CREATE POLICY p ON public.secure FOR SELECT TO limited USING (i<10);
        """)

    def check_mixed(self, table):
        self.assertNotIn("computed", table.column_names)
        self.assertNotIn("dropped", table.column_names)
        self.assertEqual(table["label"].to_pylist(), ['abc" ,\t\n\rß☃', r"\N", "", None, r"\."])
        self.assertEqual(table["raw"].to_pylist(), [b"\x00\x01\xfe\xff", b"", None, None, None])
        self.assertEqual(table["flag"].to_pylist(), [True, False, None, None, None])
        self.assertEqual(table.to_pylist()[0], dict(
            id=9007199254740993, label='abc" ,\t\n\rß☃', price=Decimal("-87.021"),
            d=date(2026, 10, 1), ts=datetime(2026, 10, 1, 11, 22, 33, 456000),
            tz=datetime(2026, 10, 1, 8, 22, 33, 456789, tzinfo=timezone.utc),
            t=time(1, 2, 3, 1), flag=True, raw=b"\x00\x01\xfe\xff",
            unbounded="1.2345678901234567890", a="{1,NULL,3}", j='{"key": 7}',
            small=-12, f=1.5, g=float("inf")))

    def test_file(self):
        path = self.root / "mixed.parquet"
        dump("-Fparquet", "-t", "src.mixed", "--file", path, "-Zgzip:3", "postgres")
        self.check_mixed(pq.read_table(path))
        footer = pq.read_metadata(path)
        self.assertEqual(footer.row_group(0).column(0).compression, "GZIP")
        manifest = json.loads(footer.metadata[b"pg_dump"])
        self.assertNotIn("post_sql", manifest)
        self.assertNotIn("sql", manifest["tables"][0])
        self.assertNotIn("copy", manifest["tables"][0])
        self.assertIn("CREATE TABLE src.mixed", (self.root / "mixed.parquet.pre-data.sql").read_text())
        self.assertTrue((self.root / "mixed.parquet.post-data.sql").exists())
        self.assertEqual(verify(path)["rows"], 5)
        dump("--format=parquet", "-t", "src.mixed", "-f", path, error="already exists")
        self.check_mixed(pq.read_table(path))

    def test_parquet_layout(self):
        root = self.root / "parts"
        dump("-Fparquet", "-f", root, "-tsrc.big", "--compress=snappy", "--target-file-size=1MB",
             "--parquet-row-group-size=128KB", "--parquet-page-size=4KB",
             "--parquet-dictionary=on", "--parquet-bloom-filter=i")
        entry, = json.loads((root / "_pg_dump.json").read_text())["tables"]
        self.assertGreater(len(entry["files"]), 1)
        self.assertEqual(verify(root)["rows"], 150001)
        meta = pq.read_metadata(root / entry["files"][0])
        self.assertGreater(meta.num_row_groups, 3)
        col = meta.row_group(0).column(0)
        self.assertEqual(col.compression, "SNAPPY")
        self.assertTrue(col.has_dictionary_page)
        self.assertGreater(col.bloom_filter_length, 0)
        self.assertIsNone(meta.row_group(0).column(1).bloom_filter_offset)
        sql("CREATE TABLE parts_target (LIKE src.big)")
        dump("--restore", "-dpostgres", "-f", root, "-tparts_target")
        self.assertEqual(sql("SELECT count(*), count(DISTINCT i) FROM parts_target"), "150001|150001")

    def test_iceberg_layout(self):
        sql("""CREATE TABLE layout AS SELECT i, timestamp '2025-01-01' +
               (i%3) * interval '1 day' AS ts, 'hello' AS label FROM generate_series(1,5000) i;
               INSERT INTO layout DEFAULT VALUES""")
        root = self.root / "layout"
        dump("-Ficeberg", "-f", root, "-tlayout", "-Zbrotli:5", "--target-file-size=64KB",
             "--partition-by=days(ts),bucket(2,i)", "--sort-by=i desc,ts", "--iceberg-version=2",
             "--iceberg-property=owner=team=a", "--iceberg-property=second=two",
             "--parquet-bloom-filter=i", "--parquet-row-group-size=4KB")
        entry, = json.loads((root / "_pg_dump.json").read_text())["tables"]
        table = StaticTable.from_metadata(entry["metadata"])
        self.assertEqual(table.properties["owner"], "team=a")
        self.assertEqual(table.properties["second"], "two")
        self.assertEqual([str(f.transform) for f in table.spec().fields], ["day", "bucket[2]"])
        self.assertEqual(table.sort_order().fields[0].direction.value, "desc")
        self.assertEqual(table.scan().to_arrow().num_rows, 5001)
        tasks = list(table.scan().plan_files())
        self.assertGreater(len(tasks), 7)
        for task in tasks:
            self.assertEqual(task.file.sort_order_id, table.sort_order().order_id)
            with pq.ParquetFile(task.file.file_path) as part:
                group = part.metadata.row_group(0)
                self.assertTrue(group.sorting_columns[0].descending)
                self.assertEqual(group.column(0).compression, "BROTLI")
                self.assertGreater(group.column(0).bloom_filter_length, 0)
                data = part.read()
                self.assertEqual(len(set(data["ts"].to_pylist())), 1)
                self.assertEqual(data["i"].to_pylist(), sorted(data["i"].to_pylist(), reverse=True))
        sql("CREATE TABLE layout_target (LIKE layout)")
        dump("--restore", "-dpostgres", "-tlayout_target", "-f", root)
        self.assertEqual(sql("SELECT count(*) FROM layout_target"), "5001")

    def test_iceberg_writes(self):
        root = self.root / "history"
        args = ["-Ficeberg", "-f", root, "-thistory"]
        sql("CREATE TABLE history AS SELECT 1 i; CREATE TABLE history_target(i int)")
        dump(*args, "--iceberg-version=1", "--iceberg-tag=first", "--partition-by=i")
        path = root / "_pg_dump.json"
        original = path.read_bytes()
        scripts = {p: p.read_bytes() for p in root.glob("*.sql")}
        dump(*args, "--write-mode=append", "--iceberg-tag=first", error="already exists")
        dump(*args, "--write-mode=overwrite", "--iceberg-version=2", error="differs")
        self.assertEqual(path.read_bytes(), original)
        sql("UPDATE history SET i=2")
        dump(*args, "--write-mode=append", "--iceberg-branch=next", "--iceberg-tag=second")
        self.assertEqual(verify(root)["rows"], 2)
        sql("UPDATE history SET i=3")
        dump(*args, "--write-mode=overwrite", "--iceberg-branch=next", "--iceberg-property=owner=test")
        updated = json.loads(path.read_text())
        for name, contents in scripts.items():
            self.assertEqual(name.read_bytes(), contents)
        self.assertTrue((root / updated["pre_data"]).name.endswith("-pre-data.sql"))
        self.assertTrue((root / updated["post_data"]).name.endswith("-post-data.sql"))
        entry, = updated["tables"]
        table = StaticTable.from_metadata(entry["metadata"])
        self.assertEqual(table.metadata.format_version, 1)
        self.assertEqual(table.properties["owner"], "test")
        self.assertEqual(len(table.snapshots()), 3)
        self.assertEqual(table.scan().to_arrow().to_pylist(), [{"i": 1}])
        for opts, expected in [([], "3"), (["--iceberg-tag=first"], "1"),
                               (["--iceberg-branch=main"], "1"), (["--iceberg-tag=second"], "1\n2")]:
            sql("TRUNCATE history_target")
            dump("--restore", "-f", root, "-dpostgres", "-thistory_target", *opts)
            self.assertEqual(sql("SELECT i FROM history_target ORDER BY 1"), expected)
        dump("--restore", "-f", root, "-dpostgres", "-thistory_target", "--iceberg-branch=first",
             error="unknown Iceberg branch")

    def test_empty_partitions_and_failed_update(self):
        sql("CREATE TABLE partitioned_empty(i int, label text)")
        path = self.root / "empty-parts"
        args = ["-Ficeberg", "-f", path, "-tpartitioned_empty"]
        dump(*args, "--iceberg-branch=review", "--partition-by=truncate(3,label)")
        manifest = path / "_pg_dump.json"
        entry, = json.loads(manifest.read_text())["tables"]
        table = StaticTable.from_metadata(entry["metadata"])
        self.assertEqual(table.scan().to_arrow().num_rows, 0)
        self.assertEqual(table.metadata.refs["review"].snapshot_id, entry["snapshot_id"])
        sql("INSERT INTO partitioned_empty VALUES(1,'abc123'), (2,'abc234')")
        dump(*args, "--write-mode=overwrite")
        saved = manifest.read_bytes()
        sql("ALTER TABLE partitioned_empty ADD COLUMN extra int")
        dump(*args, "--write-mode=append", error="incompatible Iceberg schema")
        self.assertEqual(manifest.read_bytes(), saved)
        sql("CREATE TABLE parts_restored (i int, label text)")
        dump("--restore", "-dpostgres", "-f", path, "-tparts_restored")
        self.assertEqual(sql("SELECT count(*) FROM parts_restored"), "2")

    def test_invalid_options(self):
        path = self.root / "invalid-options"
        dump("--sort-by=i", error="require -F")
        for flag, error in [("-Zsnappy:3", "without a level"), ("-Zbrotli:12", "0 through 11"),
                            ("--parquet-bloom-filter=missing", "unknown Bloom filter"),
                            ("--target-file-size=0", "positive size"), ("--iceberg-version=3", "invalid choice"),
                            ("--iceberg-property=bad", "KEY=VALUE"), ("--iceberg-catalog=rest", "--catalog-uri"),
                            ("--partition-by=days(i)", "cannot partition")]:
            dump("-Ficeberg", "-f", path, "-tsecure", flag, error=error)
            self.assertFalse(path.exists())

    def test_plain_compatibility(self):
        with exported_snapshot() as snapshot:
            args = ["-t", "src.mixed", "--snapshot", snapshot, "--restrict-key=abc123"]
            for options in ([], ["--inserts"], ["--schema-only"]):
                self.assertEqual(subprocess.check_output(["pg_dump", *args, *options]),
                                 subprocess.check_output([PROGRAM, *args, *options]))

    def test_cluster_objects(self):
        with cluster() as source:
            old = source / "old path"
            old.mkdir()
            sql("""
                CREATE ROLE "tëam" NOLOGIN;
                CREATE ROLE author LOGIN PASSWORD 'temporary-test' IN ROLE "tëam";
                ALTER ROLE author SET work_mem = '16MB';
                COMMENT ON ROLE author IS E'CREATE ROLE author;\\nnot a command';
            """)
            sql(f"""CREATE TABLESPACE "fast data" OWNER author LOCATION '{old}'""")
            sql(f"""
                COMMENT ON TABLESPACE "fast data" IS 'stored at {old}';
                GRANT CREATE ON TABLESPACE "fast data" TO "tëam";
                CREATE SCHEMA docs AUTHORIZATION author;
                SET ROLE author;
                CREATE TABLE docs.files (id oid) TABLESPACE "fast data";
                INSERT INTO docs.files VALUES (lo_from_bytea(43100, decode('aa00bb','hex')));
            """)
            for fmt in ("parquet", "iceberg"):
                root = source / fmt
                dump("-F", fmt, "-f", root, "--include-globals", "-j2")
                script = (root / "globals.sql").read_text()
                self.assertIn("CREATE TABLESPACE", script)
                self.assertIn("SCRAM-SHA-256$", script)
                manifest = (root / "_pg_dump.json").read_text()
                self.assertNotIn("SCRAM-SHA-256$", manifest)
                self.assertNotIn("tëam", manifest)
                self.assertNotIn(str(old), manifest)
                self.assertEqual(set(json.loads(manifest)["globals"]), {"file", "size"})
                self.assertEqual((root / "globals.sql").stat().st_mode & 0o777, 0o600)
                with cluster() as target:
                    new = target / "relocated páth"
                    new.mkdir()
                    args = ["--restore", "-dpostgres", "-f", root, "--include-globals"]
                    dump(*args, "--tablespace-mapping=/missing=/new", error="unknown or duplicate")
                    dump(*args, f"--tablespace-mapping={old}={new}'", error="cannot contain single quotes")
                    self.assertEqual(sql("SELECT count(*) FROM pg_roles WHERE rolname='author'"), "0")
                    flags = ["--no-role-passwords"] if fmt == "iceberg" else []
                    dump(*args, *flags, "--tablespace-mapping", f"{old}={new}")
                    self.assertEqual(sql("SELECT pg_tablespace_location(oid) FROM pg_tablespace "
                                         "WHERE spcname='fast data'"), str(new))
                    self.assertEqual(sql("SELECT shobj_description(oid,'pg_tablespace') FROM pg_tablespace "
                                         "WHERE spcname='fast data'"), f"stored at {old}")
                    self.assertEqual(sql("SELECT pg_has_role('author','tëam','MEMBER'), "
                                         "has_tablespace_privilege('tëam','fast data','CREATE')"), "t|t")
                    self.assertEqual(sql("SELECT setconfig[1] FROM pg_db_role_setting s JOIN pg_roles r "
                                         "ON s.setrole = r.oid WHERE rolname='author'"), "work_mem=16MB")
                    self.assertEqual(sql("SELECT rolpassword IS NULL FROM pg_authid WHERE rolname='author'"),
                                     "t" if flags else "f")
                    self.assertEqual(sql("SELECT tableowner, tablespace FROM pg_tables "
                                         "WHERE schemaname='docs' AND tablename='files'"), "author|fast data")
                    self.assertEqual(sql("SELECT encode(lo_get(id),'hex') FROM docs.files"), "aa00bb")

    def test_cluster_selection(self):
        with cluster() as source:
            sql("CREATE ROLE reporter PASSWORD 'temporary-test'; CREATE TABLE example(i int)")
            path = source / "roles"
            dump("-Fparquet", "-f", path, "--include-roles", "--no-role-passwords")
            self.assertNotIn("PASSWORD", (path / "globals.sql").read_text())
            self.assertNotIn("tablespaces", json.loads((path / "_pg_dump.json").read_text())["globals"])
            tablespaces = source / "spaces"
            dump("-Ficeberg", "-f", tablespaces, "--include-tablespaces")
            self.assertNotIn("CREATE ROLE", (tablespaces / "globals.sql").read_text())
            dump("-Fparquet", "-f", source / "no", "--no-role-passwords", error="requires --include-roles")
            dump("-Fparquet", "-f", source / "globals.parquet", "--include-roles", error="require a directory")
            dump("-Fc", "-f", source / "native", "--include-globals", error="require -F")
            with cluster():
                dump("--restore", "-dpostgres", "-f", path, "--include-tablespaces", error="missing")
                dump("--restore", "-dpostgres", "-f", path)
                self.assertEqual(sql("SELECT count(*) FROM pg_roles WHERE rolname='reporter'"), "0")
                sql("CREATE DATABASE reports")
                dump("--restore", "-dreports", "-f", path, "--include-roles")
                self.assertEqual(sql("SELECT count(*) FROM pg_roles WHERE rolname='reporter'"), "1")

    def test_tablespace_selection(self):
        with cluster() as source:
            root = source / "dump"
            for name in ("fast", "slow"):
                path = source / name
                path.mkdir()
                sql(f"CREATE TABLESPACE {name} LOCATION '{path}'")
                sql(f"CREATE TABLE {name}(id int) TABLESPACE {name}")
            sql("CREATE ROLE excluded")
            dump("-Fparquet", "-f", root, "--include-globals", "--no-role-passwords")
            with cluster() as target:
                flags = []
                for name in ("fast", "slow"):
                    path = target / (name + "=storage")
                    path.mkdir()
                    flags.append(f"--tablespace-mapping={source / name}={path}")
                dump("--restore", "-dpostgres", "-f", root, "--include-tablespaces", *flags)
                self.assertEqual(sql("SELECT count(*) FROM pg_roles WHERE rolname='excluded'"), "0")
                self.assertEqual(sql("SELECT count(*) FROM pg_tables WHERE tablespace=tablename "
                                     "AND schemaname='public'"), "2")

    def test_large_object_table(self):
        sql("CREATE DATABASE binary_data")
        sql("""
            CREATE TABLE files(oid oid, note text);
            INSERT INTO files VALUES (lo_from_bytea(41238, decode('00ff', 'hex')), 'a'),
                                     (lo_create(41239), 'b'),
                                     (lo_from_bytea(4294967290, decode(repeat('00ff80', 3000000),'hex')), 'c');
            ALTER LARGE OBJECT 41238 OWNER TO limited;
            GRANT SELECT ON LARGE OBJECT 41238 TO PUBLIC;
            COMMENT ON LARGE OBJECT 41238 IS '☃';
        """, "binary_data")
        with exported_snapshot("binary_data") as snapshot:
            sql("SELECT lo_put(41238,0,decode('11','hex')); UPDATE files SET note='new'", "binary_data")
            for fmt in ("parquet", "iceberg"):
                db = "binary_" + fmt
                root = self.root / db
                flags = [] if fmt == "parquet" else [
                    "--iceberg-version=1", "--iceberg-property=owner=test", "--iceberg-tag=baseline",
                    "--partition-by=bucket(2,oid),note", "--sort-by=note,oid desc"]
                dump("-F", fmt, "-f", root, "--snapshot", snapshot, "-Zgzip:3", "--target-file-size=1MB",
                     "--parquet-row-group-size=1KB", "--parquet-page-size=1KB", "--parquet-dictionary=on",
                     "--parquet-bloom-filter=oid,note", *flags, "binary_data")
                manifest = json.loads((root / "_pg_dump.json").read_text())
                self.assertEqual(manifest["version"], 5)
                self.assertFalse((root / "large_objects.dump").exists())
                item = manifest["large_objects"]
                self.assertEqual((item["layout"], item["rows"], item["bytes"]), ("table", 3, 9000002))
                if fmt == "parquet":
                    paths = [root / f for f in item["files"]]
                    data = pq.read_table(paths)
                else:
                    table = StaticTable.from_metadata(item["metadata"])
                    self.assertEqual(table.metadata.format_version, 1)
                    self.assertEqual(table.properties["owner"], "test")
                    self.assertEqual(table.metadata.refs["baseline"].snapshot_id, item["snapshot_id"])
                    self.assertEqual([f.name for f in table.spec().fields], ["oid_bucket"])
                    self.assertEqual(table.sort_order().fields[0].direction.value, "desc")
                    paths = [task.file.file_path for task in table.scan().plan_files()]
                    data = table.scan().to_arrow()
                self.assertGreater(len(paths), 1)
                for path in paths:
                    group = pq.read_metadata(path).row_group(0)
                    self.assertGreater(group.column(0).bloom_filter_length, 0)
                    payload = group.column(group.num_columns - 1)
                    self.assertEqual(payload.path_in_schema, "payload")
                    self.assertEqual(payload.compression, "GZIP")
                    self.assertTrue(payload.has_dictionary_page)
                self.assertEqual(data.num_rows, 3)
                rows = {r["oid"]: r for r in data.to_pylist()}
                self.assertEqual(rows[41238]["owner"], "limited")
                self.assertIn("=r/limited", rows[41238]["acl"])
                self.assertEqual(rows[41238]["comment"], "☃")
                for oid, value in [(41238, b"\0\xff"), (41239, b""), (4294967290, b"\0\xff\x80"*3000000)]:
                    self.assertEqual(rows[oid]["payload"], value)
                    self.assertEqual(rows[oid]["size"], len(value))
                    self.assertEqual(rows[oid]["sha256"], sha256(value).hexdigest())
                sql(f"CREATE DATABASE {db}")
                dump("--restore", "-d", db, "-f", root)
                self.assertEqual(sql("SELECT note, encode(lo_get(oid,0,2),'hex'), length(lo_get(oid)) "
                                     "FROM files ORDER BY oid", db), "a|00ff|2\nb||0\nc|00ff|9000000")
                self.assertEqual(sql("SELECT lomowner::regrole, obj_description(oid,'pg_largeobject'), "
                                     "lomacl::text FROM pg_largeobject_metadata WHERE oid=41238", db),
                                 "limited|☃|" + rows[41238]["acl"])

        root = self.root / "bad-binary"
        dump("-Fparquet", "-f", root, "--large-object-layout=table", "binary_data")
        path = root / "large_objects.parquet"
        data = pq.read_table(path)
        values = data["payload"].to_pylist()
        i = values.index(b"\x11\xff")
        values[i] = b"xx"
        pq.write_table(data.set_column(len(data.schema) - 1, data.schema.field("payload"),
                                       pa.array(values, pa.binary())), path)
        sql("CREATE DATABASE binary_rollback")
        dump("--restore", "-dbinary_rollback", "-f", root, error="SHA-256")
        self.assertEqual(sql("SELECT count(*) FROM pg_largeobject_metadata", "binary_rollback"), "0")

        # A sparse object can exceed the length of a single Parquet value.
        sql("SELECT lo_put(41239, 2147483647, 'x')", "binary_data")
        root = self.root / "oversize"
        dump("-Fparquet", "-f", root, "binary_data", error="--large-object-layout=objects")
        self.assertFalse((root / "_pg_dump.json").exists())

    def test_large_object_history(self):
        sql("CREATE DATABASE versions")
        sql("CREATE TABLE docs AS SELECT lo_from_bytea(42100,'first') id", "versions")
        root = self.root / "versions"
        args = ["-Ficeberg", "-f", root, "versions"]
        dump(*args, "--large-object-layout=archive", "--sort-by=id")
        dump(*args, "--write-mode=overwrite", "--iceberg-tag=first", "--sort-by=id",
             "--parquet-bloom-filter=id")
        sql("SELECT lo_put(42100, 0, 'second'); SELECT lo_create(42101)", "versions")
        dump(*args, "--write-mode=append", "--iceberg-tag=second")
        sql("SELECT lo_unlink(oid) FROM pg_largeobject_metadata; TRUNCATE docs", "versions")
        dump(*args, "--write-mode=overwrite")
        item = json.loads((root / "_pg_dump.json").read_text())["large_objects"]
        self.assertEqual((item["rows"], item["bytes"]), (0, 0))
        table = StaticTable.from_metadata(item["metadata"])
        self.assertEqual(len(table.snapshots()), 3)
        for tag, count in [("first", 1), ("second", 2), ("latest", 0)]:
            db = "version_" + tag
            sql(f"CREATE DATABASE {db}")
            flags = ["--iceberg-tag", tag] if count else []
            dump("--restore", "-d", db, "-f", root, *flags)
            self.assertEqual(sql("SELECT count(*) FROM pg_largeobject_metadata", db), str(count))
            self.assertEqual(sql("SELECT count(*) FROM docs", db), str(count))
            if count:
                self.assertEqual(sql("SELECT convert_from(lo_get(42100),'UTF8')", db), tag)

    def test_large_objects(self):
        sql("CREATE DATABASE blob_source")
        sql("CREATE DATABASE native_lo")
        sql("""
            CREATE TABLE files AS SELECT lo_from_bytea(41234, decode('00ff', 'hex')) AS id;
            CREATE TABLE extra AS SELECT 1 i;
            SELECT lo_create(41235);
            SELECT lo_from_bytea(41236, decode(repeat('80ff00',500000),'hex'));
            ALTER LARGE OBJECT 41234 OWNER TO limited;
            GRANT SELECT ON LARGE OBJECT 41234 TO PUBLIC;
            COMMENT ON LARGE OBJECT 41234 IS E'first\\nCOMMIT;\\nlast';
        """, "blob_source")
        with exported_snapshot("blob_source") as snapshot:
            sql("SELECT lo_put(41234,0,decode('11','hex')); UPDATE files SET id=41235", "blob_source")
            for fmt in ("parquet", "iceberg"):
                db = "lo_" + fmt
                sql(f"CREATE DATABASE {db}")
                root = self.root / db
                dump("-dblob_source", "-F", fmt, "-f", root, "--snapshot", snapshot, "-j2",
                     "--large-object-layout=archive")
                manifest = json.loads((root / "_pg_dump.json").read_text())
                self.assertEqual(manifest["large_objects"]["file"], "large_objects.dump")
                dump("--restore", "-d", db, "-f", root)
                self.assertEqual(sql("SELECT id, encode(lo_get(id),'hex') FROM files", db), "41234|00ff")
                self.assertEqual(sql("SELECT octet_length(lo_get(41235)), length(lo_get(41236))", db),
                                 "0|1500000")
                self.assertEqual(sql("SELECT lomowner::regrole, lomacl IS NOT NULL, "
                                     "obj_description(oid,'pg_largeobject') FROM pg_largeobject_metadata "
                                     "WHERE oid=41234", db), "limited|t|first\nCOMMIT;\nlast")

        root = self.root / "lo_parquet"
        subprocess.run(["pg_restore", "-1", "-d", "native_lo", root / "large_objects.dump"], check=True)
        self.assertEqual(sql("SELECT encode(lo_get(41234),'hex')", "native_lo"), "00ff")
        sql("CREATE DATABASE lo_failure")
        (root / "public/files.parquet").write_bytes(b"broken")
        dump("--restore", "-dlo_failure", "-f", root, error="Parquet")
        self.assertEqual(sql("SELECT count(*) FROM pg_largeobject_metadata", "lo_failure"), "0")

    def test_large_object_selection(self):
        sql("CREATE DATABASE lo_selection")
        sql("SELECT lo_create(42010)", "lo_selection")
        path = self.root / "only_lo"
        dump("-Fparquet", "-f", path, "lo_selection")
        sql("CREATE DATABASE only_lo_copy")
        dump("--restore", "-donly_lo_copy", "-f", path)
        self.assertEqual(sql("SELECT oid FROM pg_largeobject_metadata", "only_lo_copy"), "42010")
        sql("CREATE TABLE test(i int)", "lo_selection")
        for flags, included in [(["-ttest"], False), (["-B"], False), (["-ttest", "-b"], True)]:
            root = self.root / ("selection" + "".join(flags))
            dump("-Fparquet", "-f", root, *flags, "lo_selection")
            self.assertEqual((root / "large_objects.parquet").exists(), included)
        dump("--restore", "-donly_lo_copy", "-f", root, "--no-large-objects")
        dump("-Fparquet", "-f", self.root / "lo.parquet", "lo_selection", error="require a directory")
        dump("-Ficeberg", "-f", self.root / "conflict", "-bB", "lo_selection", error="cannot specify both")

    def test_parallel_selection(self):
        filters = self.root / "filter"
        filters.write_text("include schema src\nexclude table_data src.omit\n")
        for fmt in ("parquet", "iceberg"):
            with self.subTest(fmt=fmt):
                root = self.root / fmt
                dump("--format", fmt, "-j2", "--filter", filters, "-f", root,
                     "--no-unlogged-table-data", "--serializable-deferrable", "-a")
                manifest = json.loads((root / "_pg_dump.json").read_text())
                self.assertEqual(manifest["format"], fmt)
                entries = {e["table"]: e for e in manifest["tables"]}
                self.assertEqual(set(entries), {"mixed", "empty", "big", "leaf"})
                for name, entry in entries.items():
                    self.assertEqual(entry["schema"], "src")
                    data_file = root / entry["file"]
                    if fmt == "iceberg":
                        table = StaticTable.from_metadata(entry["metadata"])
                        self.assertEqual(table.current_snapshot().snapshot_id, entry["snapshot_id"])
                        self.assertEqual(len(table.snapshots()), 1)
                        self.assertEqual(table.metadata.format_version, 2)
                        data = table.scan().to_arrow()
                    else:
                        data = pq.read_table(data_file)
                    self.assertEqual(data.num_rows, entry["rows"])
                    if name == "mixed":
                        self.check_mixed(data)
                    if name == "empty":
                        self.assertEqual(data.column_names, ["c.name"])
                        self.assertEqual(data.num_rows, 0)
                    if name == "big":
                        self.assertGreater(pq.read_metadata(data_file).num_row_groups, 1)
                        self.assertEqual(data.num_rows, 150001)
                        self.assertEqual(data["v"][-1].as_py(), "value-150001")
                    if name == "leaf":
                        self.assertEqual(data.to_pylist(), [{"i": 1}])

    def test_identifiers_and_namespaces(self):
        root = self.root / "names"
        dump("-F", "parquet", "-f", root, "-t", "*.mixed", "-t", '"..".*')
        entries = json.loads((root / "_pg_dump.json").read_text())["tables"]
        self.assertEqual({e["schema"] for e in entries}, {"..", "public", "src"})
        path = root / next(e["file"] for e in entries if e["schema"] == "..")
        self.assertTrue(path.resolve().is_relative_to(root))
        self.assertEqual(pq.read_table(path)["str\ncol"].to_pylist(), ["\ufeffabc", "", r"\N", None])

    def test_row_security(self):
        path = self.root / "secure.parquet"
        dump("-Fparquet", "-f", path, "-tsecure", "--role=limited", "--enable-row-security")
        self.assertEqual(pq.read_table(path).to_pylist(), [{"i": 5}])

    def test_restore_database(self):
        sql("CREATE DATABASE source")
        sql(r"""
            CREATE SCHEMA account;
            CREATE TYPE account.status AS ENUM ('new', 'paid');
            CREATE TABLE account.person(id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
                                        name text UNIQUE);
            CREATE TABLE account.invoice(id serial PRIMARY KEY, person bigint REFERENCES account.person,
                status account.status, price numeric(9,2), total numeric GENERATED ALWAYS AS (price*2) STORED);
            INSERT INTO account.person(name) VALUES ('Ada');
            INSERT INTO account.invoice(person,status,price) VALUES (1,'paid',3.21);
            CREATE VIEW account.bills AS SELECT name, total FROM account.person p
                JOIN account.invoice i ON i.person = p.id;
            CREATE TABLE logs(i int) PARTITION BY LIST(i);
            CREATE TABLE logs_one PARTITION OF logs FOR VALUES IN (1);
            INSERT INTO logs VALUES (1);
            CREATE TABLE audit(i int);
            CREATE FUNCTION audit_insert() RETURNS trigger AS $$
                BEGIN
                    -- COPY public.audit FROM stdin;
                    INSERT INTO audit VALUES (NEW.id);
                    RETURN NEW;
                END;
            $$ LANGUAGE plpgsql;
            CREATE TRIGGER track AFTER INSERT ON account.invoice FOR EACH ROW EXECUTE FUNCTION audit_insert();
            CREATE TABLE many AS SELECT i FROM generate_series(1,150001) i;
        """, "source")
        for fmt in ("parquet", "iceberg"):
            with self.subTest(fmt=fmt):
                db = "restore_" + fmt
                sql(f"CREATE DATABASE {db}")
                path = self.root / db
                dump("-dsource", "-F", fmt, "-j2", "-f", path, "--load-via-partition-root")
                manifest = json.loads((path / "_pg_dump.json").read_text())
                self.assertEqual(set(manifest), {"version", "format", "pre_data", "post_data", "tables", "sha256"})
                self.assertEqual(manifest["pre_data"], "pre-data.sql")
                self.assertEqual(manifest["post_data"], "post-data.sql")
                for entry in manifest["tables"]:
                    self.assertTrue({"sql", "copy"}.isdisjoint(entry))
                leaf, = [e for e in manifest["tables"] if e["table"] == "logs_one"]
                self.assertEqual(leaf["target"], ["public", "logs"])
                pre, post = path / "pre-data.sql", path / "post-data.sql"
                self.assertIn("CREATE TABLE account.invoice", pre.read_text())
                self.assertIn("-- COPY public.audit FROM stdin;", pre.read_text())
                self.assertNotIn("CREATE TRIGGER", pre.read_text())
                self.assertIn("CREATE TRIGGER track", post.read_text())
                self.assertIn("pg_catalog.setval", post.read_text())
                self.assertNotIn("COPY account.invoice", pre.read_text() + post.read_text())
                self.assertEqual(pre.stat().st_mode & 0o777, 0o600)
                # The scripts also work with psql and an independent data load.
                manual = db + "_manual"
                sql(f"CREATE DATABASE {manual}")
                for script in (pre, post):
                    subprocess.run(["psql", "-Xq", "-v", "ON_ERROR_STOP=1", "-d", manual, "-f", script],
                                   check=True, stdout=subprocess.DEVNULL)
                    if script == pre:
                        dump("--restore", "-a", "-d", manual, "-f", path)
                self.assertEqual(sql("SELECT * FROM account.bills", manual), "Ada|6.42")
                self.assertEqual(sql("SELECT count(*) FROM audit", manual), "0")
                dump("--restore", "-f", path, "-d", "dbname=" + db)
                self.assertEqual(sql("SELECT * FROM account.bills", db), "Ada|6.42")
                self.assertEqual(sql("SELECT * FROM logs", db), "1")
                self.assertEqual(sql("SELECT count(*) FROM audit", db), "0")
                self.assertEqual(sql("SELECT count(*) FROM many", db), "150001")
                self.assertEqual(sql("SELECT count(*) FROM pg_constraint WHERE conrelid="
                                     "'account.invoice'::regclass AND contype='f'", db), "1")
                self.assertEqual(sql("INSERT INTO account.person(name) VALUES ('Bob') RETURNING id", db), "2")
                sql("INSERT INTO account.invoice(person) VALUES (2)", db)
                self.assertEqual(sql("SELECT * FROM audit", db), "2")

    def test_sql_companions(self):
        sql("CREATE DATABASE scripts")
        path = self.root / "ddl"
        dump("-Fparquet", "-f", path, "-tpublic.mixed")
        post = path / "post-data.sql"
        original = post.read_text()
        post.write_text(original + "\nSELECT 1 / 0;\n")
        dump("--restore", "-dscripts", "-f", path, error="division by zero")
        self.assertEqual(sql("SELECT to_regclass('public.mixed') IS NULL", "scripts"), "t")
        post.write_text(original + "\nCREATE INDEX added ON public.mixed (key);\n")
        dump("--restore", "-dscripts", "-f", path)
        self.assertEqual(sql("SELECT to_regclass('public.added') IS NOT NULL", "scripts"), "t")
        post.rename(path / "missing.sql")
        dump("--restore", "-dscripts", "-f", path, error="post-data.sql")
        dump("--restore", "-dscripts", "-f", path, "-a")
        self.assertEqual(sql("SELECT count(*) FROM mixed", "scripts"), "2")
        manifest = path / "_pg_dump.json"
        info = json.loads(manifest.read_text())
        info["pre_data"] = "../pre-data.sql"
        manifest.write_text(json.dumps(info))
        dump("--restore", "-dscripts", "-f", path, error="unexpected pre-data.sql path")

    def test_interleaved_sql(self):
        sql("CREATE DATABASE gated")
        sql("CREATE DATABASE gated_target")
        for db in ("gated", "gated_target"):
            sql("CREATE TABLE a(n int); CREATE TABLE b(n int)", db)
        sql("INSERT INTO a VALUES (1); INSERT INTO b VALUES (2)", "gated")
        sql("""CREATE FUNCTION forbid() RETURNS trigger LANGUAGE plpgsql AS $$
                   BEGIN RAISE EXCEPTION 'trigger fired'; END $$;
               CREATE TRIGGER deny_a BEFORE INSERT ON a FOR EACH ROW EXECUTE FUNCTION forbid();
               CREATE TRIGGER deny_b BEFORE INSERT ON b FOR EACH ROW EXECUTE FUNCTION forbid()""", "gated_target")
        path = self.root / "gated"
        dump("-Fparquet", "-f", path, "-a", "--disable-triggers", "gated")
        self.assertEqual(verify(path)["tables"], 2)
        info = json.loads((path / "_pg_dump.json").read_text())
        for entry in info["tables"]:
            self.assertIn("DISABLE TRIGGER ALL", (path / entry["before"]).read_text())
        dump("--restore", "-dgated_target", "-f", path)
        self.assertEqual(sql("SELECT a.n, b.n FROM a,b", "gated_target"), "1|2")
        self.assertEqual(sql("SELECT count(*) FROM pg_trigger WHERE tgname LIKE 'deny_%' "
                             "AND tgenabled='O'", "gated_target"), "2")

    def test_embedded_sql_compatibility(self):
        path = self.root / "legacy"
        (path / "public").mkdir(parents=True)
        table = pa.table({"id": [1]})
        pq.write_table(table, path / "public/legacy.parquet")
        entry = dict(schema="public", table="legacy", columns=["id"], rows=1, file="public/legacy.parquet",
                     sql="CREATE TABLE public.legacy (id bigint);",
                     copy="COPY public.legacy (id) FROM stdin WITH (FORMAT csv);")
        plan = dict(version=1, format="parquet", tables=[entry],
                    post_sql="ALTER TABLE public.legacy ADD PRIMARY KEY (id);")
        encoded = json.dumps(plan)
        (path / "_pg_dump.json").write_text(encoded)
        file = self.root / "legacy.parquet"
        pq.write_table(table.replace_schema_metadata({"pg_dump": encoded}), file)
        for db, source in [("legacy_directory", path), ("legacy_file", file)]:
            self.assertEqual(verify(source)["checksums"], 0)
            sql(f"CREATE DATABASE {db}")
            dump("--restore", "-f", source, "-d", db)
            self.assertEqual(sql("SELECT id FROM legacy", db), "1")
            self.assertEqual(sql("SELECT count(*) FROM pg_constraint WHERE conrelid='legacy'::regclass "
                                 "AND contype='p'", db), "1")

    def test_restore_file_and_rollback(self):
        path = self.root / "copy.parquet"
        dump("-Fparquet", "-f", path, "-t", "src.mixed")
        sql("CREATE DATABASE onefile")
        sql("CREATE SCHEMA src", "onefile")
        dump("--restore", "-d", "onefile", "-f", path)
        query = "SELECT row_to_json(m) FROM src.mixed m ORDER BY id, label"
        self.assertEqual(sql(query), sql(query, "onefile"))
        dump("--restore", "-d", "onefile", "-f", path, "--data-only")
        self.assertEqual(sql("SELECT count(*) FROM src.mixed", "onefile"), "10")

        sql("CREATE SCHEMA fail; CREATE TABLE fail.a AS SELECT 10 i; CREATE TABLE fail.b AS SELECT 20 i")
        path = self.root / "bad"
        dump("-Fparquet", "-f", path, "-n", "fail")
        (path / "fail/b.parquet").write_bytes(b"truncated")
        dump("--restore", "-d", "onefile", "-f", path, error="Parquet")
        self.assertEqual(sql("SELECT to_regnamespace('fail') IS NULL", "onefile"), "t")

    def test_restore_external(self):
        path = self.root / "external.parquet"
        pq.write_table(pa.table({"key": [3, 11], "v": ["\\.", "a\n\\.\nb"]}), path)
        sql('CREATE TABLE "strange.name"(key bigint, v text)')
        dump("--restore", "-d", "postgres", "-f", path, error="requires -t")
        dump("--restore", "-d", "postgres", "-t", 'public."strange.name"', "-f", path)
        self.assertEqual(sql('SELECT * FROM "strange.name" ORDER BY key'), "3|\\.\n11|a\n\\.\nb")

    def test_snapshot(self):
        sql("""CREATE TABLE snap_a AS SELECT 1 AS i;
               CREATE TABLE snap_b AS SELECT 1 AS i;""")
        with exported_snapshot() as snapshot:
            self.assertTrue(snapshot)
            sql("BEGIN; UPDATE snap_a SET i=2; UPDATE snap_b SET i=2; COMMIT;")
            self.assertEqual(sql("SELECT * FROM snap_a"), "2")
            for fmt in ("parquet", "iceberg"):
                root = self.root / ("snap-" + fmt)
                dump("-F", fmt, "-f", root, "--snapshot", snapshot, "-t", "snap_*", "-j2")
                entries = json.loads((root / "_pg_dump.json").read_text())["tables"]
                self.assertEqual(len(entries), 2)
                for entry in entries:
                    self.assertEqual(pq.read_table(root / entry["file"]).to_pylist(), [{"i": 1}])
        dump("-Fparquet", "-f", self.root / "expired", "--snapshot", snapshot,
             error=f'snapshot "{snapshot}" does not exist')

    def test_progress_json(self):
        sql("CREATE DATABASE report_source")
        sql("CREATE DATABASE report_copy")
        sql("CREATE TABLE a AS SELECT 42 AS x; CREATE TABLE b AS SELECT 1 AS y; "
            "SELECT lo_from_bytea(6000, 'abc')", "report_source")
        path = self.root / "report"

        def events(*args, error=None):
            result = subprocess.run([PROGRAM, *args, "--progress-json", "-f", path],
                                    text=True, capture_output=True, timeout=60)
            messages = [json.loads(line) for line in result.stdout.splitlines()]
            if error:
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(error, result.stderr)
                self.assertNotIn("complete", [e["event"] for e in messages])
                return
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual([e["event"] for e in messages], ["large_objects", "table", "table", "complete"])
            self.assertEqual({tuple(e["relation"]) for e in messages[1:-1]}, {("public", "a"), ("public", "b")})
            self.assertEqual(messages[-1]["large_objects"], {"layout": "table", "count": 1, "bytes": 3})
            self.assertEqual((messages[-1]["tables"], messages[-1]["rows"]), (2, 2))
            return messages[-1]

        with exported_snapshot("report_source") as snapshot:
            sql("INSERT INTO a VALUES(17)", "report_source")
            saved = events("-Fparquet", "-j2", "--snapshot", snapshot, "-dreport_source")
        self.assertTrue(events("--verify")["verified"])
        self.assertEqual(events("--restore", "-dreport_copy"), saved)
        self.assertEqual(sql("SELECT x FROM a", "report_copy"), "42")
        with (path / "post-data.sql").open("a") as out:
            out.write("\nSELECT 1/0;\n")
        events("--verify", error="SHA-256")
        sql("CREATE DATABASE report_fail")
        events("--restore", "-dreport_fail", error="division by zero")
        self.assertEqual(sql("SELECT to_regclass('public.a') IS NULL", "report_fail"), "t")
        dump("-Fc", "--progress-json", error="require -F")

    def test_verify(self):
        sql("CREATE DATABASE verification")
        sql("CREATE TABLE a AS SELECT 42 AS x; CREATE TABLE b AS SELECT 1 AS y; "
            "SELECT lo_from_bytea(6000, 'abc')", "verification")
        for fmt, layout in (("parquet", "objects"), ("iceberg", "table"), ("parquet", "archive")):
            path = self.root / ("verify_" + layout)
            dump("-F", fmt, "-j2", "-f", path, "--include-globals", "--no-role-passwords",
                 "--large-object-layout", layout, "verification")
            events = []
            result = verify(path, progress=events.append)
            self.assertEqual((result["tables"], result["rows"]), (2, 2))
            self.assertEqual(result["large_objects"]["layout"], layout)
            self.assertTrue(result["verified"] and result["globals"])
            self.assertEqual([e["event"] for e in events], ["large_objects", "table", "table"])
            # Fail any attempt to connect, even to the default database.
            report = subprocess.check_output([PROGRAM, "--verify", "-f", path],
                                             env=dict(os.environ, PGHOST="/no-such-socket"))
            self.assertEqual(json.loads(report), result)
            manifest = path / "_pg_dump.json"
            plan = json.loads(manifest.read_text())
            first = plan["tables"][0]
            first["rows"] += 1
            manifest.write_text(json.dumps(plan))
            with self.assertRaisesRegex(ValueError, "row count mismatch"):
                verify(path)
            first["rows"] -= 1
            plan["tables"].append(first)
            manifest.write_text(json.dumps(plan))
            with self.assertRaisesRegex(ValueError, "duplicate table"):
                verify(path)
            plan["tables"].pop()
            manifest.write_text(json.dumps(plan))
            for filename in ["pre-data.sql", "post-data.sql", "globals.sql", first["file"],
                             {"archive": "large_objects.dump", "objects": "large_objects/6000.bin",
                              "table": plan["large_objects"].get("file")}[layout]]:
                file = path / filename
                data = file.read_bytes()
                file.write_bytes(bytes([data[0] ^ 1]) + data[1:])
                with self.assertRaisesRegex(ValueError, "SHA-256"):
                    verify(path)
                file.write_bytes(data)
            (path / "post-data.sql").unlink()
            dump("--verify", "-f", path, error="post-data.sql")

    def test_caller_transaction(self):
        sql("CREATE DATABASE caller_source")
        sql("CREATE TABLE tx_data(id int PRIMARY KEY); INSERT INTO tx_data VALUES (7), (8); "
            "SELECT lo_from_bytea(81234, 'abc')", "caller_source")
        for fmt, layout in (("parquet", "archive"), ("iceberg", "table"), ("parquet", "objects")):
            db = "caller_" + layout
            sql(f"CREATE DATABASE {db}")
            path = self.root / db
            with exported_snapshot("caller_source") as snapshot:
                dump("-F", fmt, "-f", path, "--snapshot", snapshot, "--include-roles",
                     "--large-object-layout", layout, "caller_source")
            events = []
            with psycopg.connect(dbname=db) as conn:
                conn.execute("CREATE TABLE marker(i integer)")
                info = restore_into(conn, path, progress=events.append)
                self.assertEqual((info["format"], info["tables"], info["rows"]), (fmt, 1, 2))
                self.assertEqual(info["large_objects"]["layout"], layout)
                self.assertEqual([e["event"] for e in events], ["large_objects", "table"])
                self.assertEqual(events[-1]["relation"], ["public", "tx_data"])
                self.assertEqual(conn.execute("SELECT lo_get(81234)").fetchone()[0], b"abc")
                self.assertEqual(sql("SELECT to_regclass('public.tx_data') IS NULL", db), "t")
                conn.rollback()
                self.assertEqual(sql("SELECT to_regclass('public.marker') IS NULL", db), "t")
                self.assertFalse(conn.autocommit)

                # The caller can still prepare the entire restore or discard it.
                for commit in (False, True):
                    conn.tpc_begin("restore_" + layout)
                    restore_into(conn, path)
                    conn.tpc_prepare()
                    self.assertEqual(sql("SELECT to_regclass('public.tx_data') IS NULL", db), "t")
                    if commit:
                        conn.tpc_commit()
                    else:
                        conn.tpc_rollback()
                self.assertEqual(sql("SELECT sum(id) FROM tx_data", db), "15")

    def test_prepare_cli(self):
        path = self.root / "prepare"
        sql("CREATE DATABASE prepare_cli")
        dump("-Fparquet", "-tpublic.mixed", "--include-roles", "-f", path)
        args = ["--restore", "-dprepare_cli", "-f", path]
        dump(*args, "--globals-only", "--include-roles")
        hook = self.root / "marker.sql"
        hook.write_text("CREATE TABLE public.loaded AS SELECT count(*) FROM public.mixed")
        for outcome in ("ROLLBACK", "COMMIT"):
            dump(*args, "--after-load-sql", hook, "--prepare-transaction=load1")
            self.assertEqual(sql("SELECT count(*) FROM pg_prepared_xacts WHERE gid='load1'"), "1")
            sql(outcome + " PREPARED 'load1'", "prepare_cli")
            if outcome == "ROLLBACK":
                self.assertEqual(sql("SELECT to_regclass('public.loaded') IS NULL", "prepare_cli"), "t")
        self.assertEqual(sql("SELECT count FROM public.loaded", "prepare_cli"), "1")
        dump(*args, "--include-globals", "--prepare-transaction=test", error="provision globals separately")

    def test_caller_errors(self):
        sql("CREATE DATABASE caller_errors")
        path = self.root / "caller_errors"
        dump("-Fparquet", "-tpublic.mixed", "-f", path)
        with psycopg.connect(dbname="caller_errors", autocommit=True) as conn:
            with self.assertRaisesRegex(ValueError, "active transaction"):
                restore_into(conn, path)
            with conn.transaction():
                restore_into(conn, path)
                self.assertEqual(conn.execute("SELECT key FROM public.mixed").fetchone()[0], 22)
        with psycopg.connect(dbname="caller_errors") as conn:
            with self.assertRaises(psycopg.errors.DuplicateTable):
                restore_into(conn, path)
            self.assertEqual(conn.info.transaction_status, psycopg.pq.TransactionStatus.INERROR)
            conn.rollback()

            def cancel(event):
                raise RuntimeError("stop load")

            with self.assertRaisesRegex(RuntimeError, "stop load"):
                restore_into(conn, path, data_only=True, progress=cancel)
            conn.rollback()
            self.assertEqual(conn.execute("SELECT count(*) FROM public.mixed").fetchone()[0], 1)

    def test_schema_only(self):
        sql("CREATE DATABASE definitions")
        for fmt in ("parquet", "iceberg"):
            db = "empty_" + fmt
            sql(f"CREATE DATABASE {db}")
            path = self.root / db
            dump("-F", fmt, "-j2", "-f", path, "definitions")
            manifest = json.loads((path / "_pg_dump.json").read_text())
            self.assertTrue(manifest["schema_only"])
            self.assertEqual(verify(path)["tables"], 0)
            self.assertEqual(manifest["tables"], [])
            dump("--restore", "-f", path, "-d", db)
            del manifest["schema_only"]
            (path / "_pg_dump.json").write_text(json.dumps(manifest))
            dump("--restore", "-f", path, "-d", db, error="empty dump manifest")

            path = self.root / ("schema_" + fmt)
            dump("-F", fmt, "-f", path, "--schema-only", "-n", "src")
            dump("--restore", "-f", path, "-d", db)
            self.assertEqual(sql("SELECT count(*) FROM src.view", db), "0")
            self.assertEqual(sql("SELECT count(*) FROM src.big", db), "0")

        dump("-Fparquet", "-f", self.root / "no_rows", "-a", "definitions", error="no table data")

    def test_invalid_exports(self):
        path = self.root / "invalid.parquet"
        dump("-Ficeberg", error="requires a destination")
        dump("-Fparquet", "-f", path, "--inserts", error="only table data")
        dump("-Fparquet", "-f", path, "-s", error="exactly one")
        dump("-Fparquet", "-f", path, "-E", "LATIN1", error="requires UTF8")
        dump("-Fparquet", "-f", path, "-t", "*.mixed", error="exactly one")
        dump("-Fparquet", "-f", path, "-t", "src.view", error="no table data")
        dump("-Fparquet", "-f", "s3://bucket", "-t", "src.mixed", error="expected s3://")
        self.assertFalse(path.exists())

    def test_failed_export(self):
        sql("CREATE TABLE bad_date AS SELECT 'infinity'::date AS d")
        for name in ("broken", "broken.parquet"):
            path = self.root / name
            tables = ["-tbad_date"] if name.endswith(".parquet") else ["-tbad_date", "-tsrc.big"]
            dump("-Fparquet", "-f", path, "-j2", *tables, error="infinity")
            self.assertFalse(path.exists())
            self.assertFalse(list(self.root.glob(name + ".*.sql")))

    def test_rest_catalog(self):
        from rest import catalog_server
        os.environ["PG_DUMP_PARQUET_CATALOG_TOKEN"] = "test-credential"
        self.addCleanup(os.environ.pop, "PG_DUMP_PARQUET_CATALOG_TOKEN")
        sql("CREATE TABLE remote AS SELECT 1 i; CREATE TABLE remote_target(i int)")
        path = self.root / "remote"
        with catalog_server(self.root) as (uri, catalog):
            args = ["-f", path, "--catalog-uri", uri, "--catalog-warehouse=project/analytics"]
            export = ["-Ficeberg", "-tremote", "--catalog-namespace=exported", *args]
            dump(*export, "--iceberg-catalog=lakekeeper", "--iceberg-tag=start")
            manifest = (path / "_pg_dump.json").read_text()
            self.assertNotIn("test-credential", manifest)
            self.assertEqual({f.name for f in path.iterdir()}, {"_pg_dump.json", "pre-data.sql", "post-data.sql"})
            sql("UPDATE remote SET i=2")
            dump(*export, "--iceberg-catalog=rest", "--write-mode=append")
            self.assertEqual(verify(path, iceberg_catalog="rest", catalog_uri=uri,
                                    catalog_warehouse="project/analytics")["rows"], 2)
            table = catalog.load_table(("exported", "remote"))
            self.assertEqual(sorted(table.scan().to_arrow()["i"].to_pylist()), [1, 2])
            dump("--restore", "-dpostgres", "-tremote_target", "--iceberg-catalog=lakekeeper",
                 "--iceberg-tag=start", *args)
            self.assertEqual(sql("SELECT i FROM remote_target"), "1")
            dump("--restore", "-dpostgres", "-tremote_target", "--iceberg-catalog=rest", *args)
            self.assertEqual(sql("SELECT count(*) FROM remote_target"), "3")

            sql("CREATE DATABASE catalog_source")
            sql("CREATE DATABASE catalog_copy")
            sql("CREATE TABLE docs AS SELECT lo_from_bytea(42789,'old') id", "catalog_source")
            path = self.root / "catalog-objects"
            catalog_args = ["-f", path, "--catalog-uri", uri, "--catalog-warehouse=project/analytics",
                            "--iceberg-catalog=rest", "--catalog-namespace=exported"]
            dump("-Ficeberg", *catalog_args, "--iceberg-tag=first", "catalog_source")
            sql("SELECT lo_put(42789,0,'new')", "catalog_source")
            catalog_args[1] = self.root / "catalog-objects-next"
            dump("-Ficeberg", *catalog_args, "--write-mode=overwrite", "catalog_source")
            objects = catalog.load_table(("exported", "large_objects"))
            self.assertEqual(objects.scan().to_arrow()["payload"].to_pylist(), [b"new"])
            dump("--restore", *catalog_args, "--iceberg-tag=first", "-dcatalog_copy")
            self.assertEqual(sql("SELECT convert_from(lo_get(id),'UTF8') FROM docs", "catalog_copy"), "old")
            sql("CREATE TABLE large_objects(id int)", "catalog_source")
            dump("-Ficeberg", *catalog_args, "catalog_source", error="conflicts with a selected catalog table")

    def s3_bucket(self):
        logging.getLogger("werkzeug").setLevel(logging.ERROR)
        server = ThreadedMotoServer(ip_address="127.0.0.1", port=0, verbose=False)
        server.start()
        self.addCleanup(server.stop)
        endpoint = "http://%s:%s" % server.get_host_and_port()
        os.environ["AWS_ENDPOINT_URL_S3"] = endpoint
        self.addCleanup(os.environ.pop, "AWS_ENDPOINT_URL_S3")
        s3 = boto3.client("s3", region_name="us-east-1", endpoint_url=endpoint)
        s3.create_bucket(Bucket="dump-test")
        return s3

    def test_s3_large_object_table(self):
        s3 = self.s3_bucket()
        sql("CREATE DATABASE object_table")
        sql("CREATE TABLE docs AS SELECT lo_from_bytea(41200,decode('0001ff','hex')) id; "
            "SELECT lo_create(41201)", "object_table")
        for fmt in ("parquet", "iceberg"):
            prefix = f"table-{fmt}/"
            path = "s3://dump-test/" + prefix
            dump("-F", fmt, "-f", path, "-Zsnappy", "object_table")

            def get(key):
                return s3.get_object(Bucket="dump-test", Key=prefix + key)["Body"].read()

            item = json.loads(get("_pg_dump.json"))["large_objects"]
            self.assertEqual(item["layout"], "table")
            if fmt == "parquet":
                self.assertEqual(item["file"], "large_objects.parquet")
            else:
                self.assertTrue(item["metadata"].startswith(path + "large_objects/metadata/"))
                self.assertTrue(item["file"].startswith("large_objects/data/"))
            with pq.ParquetFile(pa.BufferReader(get(item["file"]))) as objects:
                self.assertEqual(objects.read()["payload"].to_pylist(), [b"\0\1\xff", b""])
                group = objects.metadata.row_group(0)
                self.assertEqual(group.column(group.num_columns - 1).compression, "SNAPPY")
            db = "object_table_" + fmt
            sql(f"CREATE DATABASE {db}")
            dump("--restore", "-d", db, "-f", path)
            self.assertEqual(sql("SELECT encode(lo_get(id),'hex'), length(lo_get(41201)) FROM docs", db),
                             "0001ff|0")

    def test_s3_large_objects(self):
        s3 = self.s3_bucket()

        def get(key):
            return s3.get_object(Bucket="dump-test", Key=key)["Body"].read()

        sql("CREATE DATABASE items")
        sql("""
            CREATE TABLE files(id oid);
            INSERT INTO files VALUES (lo_from_bytea(41240, decode('0100ff','hex'))),
                                     (lo_create(41241)),
                                     (lo_from_bytea(4294967290, decode(repeat('aa55', 6000000),'hex')));
            CREATE TABLE aux AS SELECT 1 i;
            ALTER LARGE OBJECT 41240 OWNER TO limited;
            GRANT SELECT ON LARGE OBJECT 41240 TO PUBLIC;
            COMMENT ON LARGE OBJECT 41240 IS E'a "quoted" note\\nand a ☃';
        """, "items")
        with exported_snapshot("items") as snapshot:
            sql("SELECT lo_put(41240,0,decode('00','hex')); UPDATE aux SET i=2", "items")
            for fmt in ("parquet", "iceberg"):
                prefix = f"items-{fmt}/"
                path = "s3://dump-test/" + prefix
                dump("-F", fmt, "-f", path, "--snapshot", snapshot, "-j2",
                     "--large-object-layout=objects", "items")
                item = json.loads(get(prefix + "_pg_dump.json"))["large_objects"]
                self.assertEqual(item, dict(layout="objects", index="large_objects/metadata/index.parquet",
                                            count=3, bytes=12000003))
                index = pq.read_table(pa.BufferReader(get(prefix + item["index"])))
                self.assertEqual(index.schema.field("oid").type, pa.uint32())
                entries = {r["oid"]: r for r in index.to_pylist()}
                self.assertEqual(set(entries), {41240, 41241, 4294967290})
                self.assertEqual(entries[41240]["owner"], "limited")
                self.assertEqual(entries[41240]["comment"], 'a "quoted" note\nand a ☃')
                self.assertIn("=r/limited", entries[41240]["acl"])
                for oid, data in [(41240, b"\x01\x00\xff"), (41241, b""), (4294967290, b"\xaa\x55"*6000000)]:
                    record = entries[oid]
                    self.assertEqual(record["path"], f"large_objects/{oid}.bin")
                    self.assertEqual(record["sha256"], sha256(data).hexdigest())
                    self.assertEqual(record["size"], len(data))
                    self.assertEqual(get(prefix + record["path"]), data)
                db = "items_" + fmt
                sql(f"CREATE DATABASE {db}")
                dump("--restore", "-d", db, "-f", path)
                self.assertEqual(sql("SELECT i FROM aux", db), "1")
                self.assertEqual(sql("SELECT encode(lo_get(id),'hex') FROM files WHERE id=41240", db), "0100ff")
                self.assertEqual(sql("SELECT length(lo_get(41241)), length(lo_get(4294967290)), "
                                     "encode(lo_get(4294967290,11999998,2),'hex')", db), "0|12000000|aa55")
                self.assertEqual(sql("SELECT lomowner::regrole, obj_description(oid,'pg_largeobject'), "
                                     "lomacl::text FROM pg_largeobject_metadata WHERE oid=41240", db),
                                 "limited|" + entries[41240]["comment"] + "|" + entries[41240]["acl"])

        # Overwrites publish a different generation. Old manifests remain usable.
        dump("-Ficeberg", "-f", path, "--write-mode=overwrite", "--large-object-layout=objects", "items")
        latest = json.loads(get(prefix + "_pg_dump.json"))["large_objects"]
        self.assertNotEqual(item["index"], latest["index"])
        self.assertEqual(get(prefix + "large_objects/41240.bin"), b"\x01\x00\xff")
        updated = pq.read_table(pa.BufferReader(get(prefix + latest["index"]))).to_pylist()
        key = prefix + next(row["path"] for row in updated if row["oid"] == 41240)
        self.assertEqual(get(key), b"\x00\x00\xff")

        # The same size with different contents must still fail and roll back.
        s3.put_object(Bucket="dump-test", Key=key, Body=b"bad")
        sql("CREATE DATABASE items_failure")
        dump("--restore", "-ditems_failure", "-f", path, error="SHA-256")
        self.assertEqual(sql("SELECT count(*) FROM pg_largeobject_metadata", "items_failure"), "0")
        dump("--restore", "-ditems_failure", "-B", "-f", path)
        self.assertEqual(sql("SELECT count(*) FROM files", "items_failure"), "3")
        self.assertEqual(sql("SELECT count(*) FROM pg_largeobject_metadata", "items_failure"), "0")

    def test_object_layout_options(self):
        sql("CREATE DATABASE local_items")
        sql("""CREATE TABLE files AS SELECT lo_from_bytea(41340, decode('ffaa','hex')) id;
               SELECT lo_create(900000+i) FROM generate_series(1,1030) i;
               ALTER LARGE OBJECT 41340 OWNER TO limited;
               GRANT SELECT ON LARGE OBJECT 41340 TO PUBLIC;
               COMMENT ON LARGE OBJECT 41340 IS 'excluded'""", "local_items")
        path = self.root / "local-items"
        dump("-Fparquet", "-f", path, "--large-object-layout=objects", "-tfiles", "-b", "-O", "-x",
             "--no-comments", "--no-security-labels", "local_items")
        item = json.loads((path / "_pg_dump.json").read_text())["large_objects"]
        index = path / item["index"]
        self.assertEqual(pq.read_metadata(index).num_row_groups, 2)
        entry, = pq.read_table(index, filters=[("oid", "=", 41340)]).to_pylist()
        self.assertEqual((path / entry["path"]).stat().st_mode & 0o777, 0o600)
        self.assertIsNone(entry["owner"])
        self.assertIsNone(entry["acl"])
        self.assertIsNone(entry["acl_sql"])
        self.assertIsNone(entry["comment"])
        self.assertFalse(entry["security_labels"])
        sql("CREATE DATABASE local_items_copy")
        dump("--restore", "-dlocal_items_copy", "-f", path)
        self.assertEqual(sql("SELECT encode(lo_get(id),'hex') FROM files", "local_items_copy"), "ffaa")
        self.assertEqual(sql("SELECT count(*) FROM pg_largeobject_metadata", "local_items_copy"), "1031")
        table = self.root / "local-table"
        dump("-Fparquet", "-f", table, "--large-object-layout=auto", "-tfiles", "-b", "-O", "-x",
             "--no-comments", "--no-security-labels", "--parquet-row-group-size=4KB", "local_items")
        with pq.ParquetFile(table / "large_objects.parquet") as data:
            self.assertGreater(data.num_row_groups, 2)
            self.assertEqual(data.metadata.num_rows, 1031)
            record, = [r for r in data.read().to_pylist() if r["oid"] == 41340]
            self.assertEqual(record.pop("payload"), b"\xff\xaa")
            self.assertEqual(record, {k: v for k, v in entry.items() if k != "path"})
        sql("CREATE DATABASE local_table_copy")
        dump("--restore", "-dlocal_table_copy", "-f", table)
        self.assertEqual(sql("SELECT count(*) FROM pg_largeobject_metadata", "local_table_copy"), "1031")
        dump("-Ficeberg", "-f", path, "--large-object-layout=other", error="must be auto")

    def test_s3(self):
        s3 = self.s3_bucket()

        def get(key):
            return s3.get_object(Bucket="dump-test", Key=key)["Body"].read()

        sql("CREATE DATABASE lo_s3_source")
        sql("CREATE DATABASE lo_s3_copy")
        sql("CREATE TABLE files AS SELECT lo_from_bytea(0,decode('0102','hex')) AS id", "lo_s3_source")
        dump("-Ficeberg", "-f", "s3://dump-test/lo", "-b", "--include-roles",
             "--no-role-passwords", "--large-object-layout=archive", "lo_s3_source")
        self.assertIn(b"CREATE ROLE limited;", get("lo/globals.sql"))
        with cluster():
            dump("--restore", "-dpostgres", "-f", "s3://dump-test/lo", "--include-roles")
            self.assertEqual(sql("SELECT count(*) FROM pg_roles WHERE rolname='limited'"), "1")
        self.assertEqual(get("lo/large_objects.dump")[:5], b"PGDMP")
        dump("--restore", "-dlo_s3_copy", "-f", "s3://dump-test/lo")
        self.assertEqual(sql("SELECT encode(lo_get(id), 'hex') FROM files", "lo_s3_copy"), "0102")

        dump("-Fparquet", "-f", "s3://dump-test/file.parquet", "-t", "src.mixed")
        self.check_mixed(pq.read_table(pa.BufferReader(get("file.parquet"))))
        self.assertIn(b"CREATE TABLE src.mixed", get("file.parquet.pre-data.sql"))
        self.assertIn(b"dump complete", get("file.parquet.post-data.sql"))
        sql("CREATE DATABASE s3_single")
        sql("CREATE SCHEMA src", "s3_single")
        dump("--restore", "-ds3_single", "-f", "s3://dump-test/file.parquet")
        self.assertEqual(sql("SELECT count(*) FROM src.mixed", "s3_single"), "5")
        sql("CREATE TABLE s3_target (LIKE src.mixed INCLUDING GENERATED)")
        dump("--restore", "-dpostgres", "-f", "s3://dump-test/file.parquet", "-t", "s3_target")
        self.assertEqual(sql("SELECT count(*) FROM s3_target"), "5")
        for fmt in ("parquet", "iceberg"):
            with self.subTest(fmt=fmt):
                root = "s3://dump-test/" + fmt
                dump("-F", fmt, "-f", root, "-t", "src.mixed", "-t", "src.empty", "-j2")
                manifest = json.loads(get(fmt + "/_pg_dump.json"))
                self.assertEqual(len(manifest["tables"]), 2)
                self.assertEqual(verify(root)["rows"], 5)
                self.assertIn(b"CREATE TABLE src.mixed", get(fmt + "/pre-data.sql"))
                self.assertIn(b"dump complete", get(fmt + "/post-data.sql"))
                self.assertNotIn("post_sql", manifest)
                entry = next(e for e in manifest["tables"] if e["table"] == "mixed")
                if fmt == "iceberg":
                    self.assertTrue(entry["metadata"].startswith(root + "/"))
                    table = StaticTable.from_metadata(entry["metadata"], properties={
                        "s3.endpoint": s3.meta.endpoint_url, "s3.region": "us-east-1"})
                    self.check_mixed(table.scan().to_arrow())
                    dump("--restore", "-dpostgres", "-t", "s3_target", "-f", entry["metadata"],
                         "--snapshot-id", str(entry["snapshot_id"]))
                    self.assertEqual(sql("SELECT count(*) FROM s3_target"), "10")
                else:
                    self.check_mixed(pq.read_table(pa.BufferReader(get(fmt + "/" + entry["file"]))))
                db = "s3_" + fmt
                sql(f"CREATE DATABASE {db}")
                sql("CREATE SCHEMA src", db)
                dump("--restore", "-d", db, "-F", fmt, "-f", root)
                self.assertEqual(sql("SELECT count(*) FROM src.mixed", db), "5")
                dump("-F", fmt, "-f", root, "-t", "src.mixed", error="already exists")
                if fmt == "iceberg":
                    dump("-Ficeberg", "-f", root, "-tsrc.mixed", "-tsrc.empty", "--write-mode=append",
                         "--iceberg-tag=twice", "-j2")
                    dump("--restore", "-d", db, "-f", root, "-a", "--iceberg-tag=twice")
                    self.assertEqual(sql("SELECT count(*) FROM src.mixed", db), "15")


if __name__ == "__main__":
    unittest.main(verbosity=2)
