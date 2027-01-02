#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Integration tests: installed PostgreSQL 19 + vexec + vexec_parquet required.

    python3 test/cli/test_cli.py /path/to/pgvexec

Parquet fixture tests run when pyarrow is available. No network is used.
"""
import csv
import fcntl
import glob
import io
import importlib.util
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest

CLI = str(Path(sys.argv.pop(1)).resolve()) if len(sys.argv) > 1 else "pgvexec"


class CliTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="pgvexec-test-")
        self.root = Path(self.temp.name)
        self.workspace = self.root / "workspace with ' spaces"
        self.before = set(glob.glob("/tmp/pgvexec-run-*") + glob.glob("/tmp/pgvexec-db-*"))

    def tearDown(self):
        self.assertEqual(self.before, set(glob.glob("/tmp/pgvexec-run-*") + glob.glob("/tmp/pgvexec-db-*")))
        self.temp.cleanup()

    def run_cli(self, *args, data=None, code=0):
        result = subprocess.run([CLI, "-no-init", *map(str, args)], input=data,
                                text=True, capture_output=True, timeout=45)
        self.assertEqual(result.returncode, code, result.stderr + result.stdout)
        return result

    def test_help_version_unknown(self):
        self.assertIn("PostgreSQL", self.run_cli("-help").stdout)
        version = self.run_cli("-version").stdout
        self.assertTrue(version.startswith("pgvexec "))
        self.assertIn("pg_vexec by Igor Suhorukov", version)
        self.assertIn("https://github.com/igor-suhorukov/pg_vexec", version)
        self.assertIn("unsupported", self.run_cli("-safe", code=2).stderr)
        self.assertIn("requires", self.run_cli("-c", code=2).stderr)

    def test_project_identity(self):
        version = self.run_cli("-c", ".version").stdout
        about, = json.loads(self.run_cli("-json", "-c", "SELECT * FROM vexec.about()").stdout)
        self.assertIn(f"{about['project']} by {about['author']}", version)
        self.assertIn(about["homepage"], version)
        self.assertEqual(about["license"], "Apache-2.0")

    def require_extensions(self, *names):
        if not hasattr(type(self), "available_extensions"):
            type(self).available_extensions = {x["name"] for x in json.loads(self.run_cli("-json", "--list-extensions").stdout)}
        missing = set(names) - type(self).available_extensions
        if missing:
            self.skipTest("optional extensions not installed: " + ", ".join(sorted(missing)))

    def test_extension_options_validation(self):
        for option, value in (("--extension", "../vector"), ("--extension", "vector,postgis"),
                              ("--extension", ""), ("--preload", "x';select 1"), ("--profile", "unknown")):
            with self.subTest(option=option, value=value):
                self.assertIn("pgvexec:", self.run_cli(option, value, code=2).stderr)

    def test_extension_missing_before_reading_stdin(self):
        for option in ("--extension", "--preload"):
            with self.subTest(option=option):
                proc = subprocess.Popen([CLI, "-no-init", "--read-csv", "records=-", option,
                                         "pgvexec_missing_extension_123", "-c", "SELECT * FROM records"],
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                try:
                    # Keep the producer open: missing dependencies must fail without
                    # waiting for EOF, consuming input, or starting a postmaster.
                    self.assertEqual(proc.wait(timeout=15), 1)
                    self.assertEqual(proc.stdout.read(), b"")
                    self.assertIn(b"not installed", proc.stderr.read())
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.wait()
                    proc.stdin.close()
                    proc.stdout.close()
                    proc.stderr.close()

    def test_extension_listing(self):
        listed = {x["name"]: x for x in json.loads(self.run_cli("-json", "--list-extensions").stdout)}
        for name in ("vexec", "vexec_parquet"):
            self.assertTrue(listed[name]["enabled"])
            self.assertEqual(listed[name]["available_version"], listed[name]["installed_version"])
        self.assertEqual(listed, {x["name"]: x for x in json.loads(self.run_cli("-json", "-c", ".extensions").stdout)})

    def test_extension_generic_and_persistence(self):
        self.require_extensions("hstore", "pg_trgm", "pgcrypto")
        result = self.run_cli(self.workspace, "--extension", "hstore", "--extension=hstore",
                              "--extension", "pg_trgm", "--extension", "pgcrypto", "-json", "-c",
                              "SELECT 'key=>value'::hstore->'key' AS value, similarity('hello','hello') AS similarity, length(digest('abc','sha256')) AS bytes")
        self.assertEqual(json.loads(result.stdout), [{"value": "value", "similarity": 1, "bytes": 32}])
        config = self.workspace / "pgvexec.conf"
        saved = config.read_bytes()
        self.assertEqual(saved.count(b"extension hstore\n"), 1)
        self.assertEqual(config.stat().st_mode & 0o777, 0o600)
        self.assertEqual(json.loads(self.run_cli(self.workspace, "-json", "-c", "SELECT 'key=>value'::hstore->'key' AS value").stdout), [{"value": "value"}])
        self.run_cli(self.workspace, "--extension", "pgvexec_missing_extension_123", "-c", "SELECT 1", code=1)
        self.assertEqual(config.read_bytes(), saved)
        self.run_cli(self.workspace, "-readonly", "-json", "-c", "SELECT 'key=>value'::hstore->'key' AS value")
        self.assertEqual(config.read_bytes(), saved)

    def test_extension_readonly_and_retry(self):
        self.require_extensions("hstore")
        self.run_cli(self.workspace, "-c", "SELECT 1")
        config = (self.workspace / "pgvexec.conf").read_bytes()
        result = self.run_cli(self.workspace, "-readonly", "--extension", "hstore", "-c", "SELECT 1", code=1)
        self.assertIn("read-only workspace", result.stderr)
        self.assertEqual((self.workspace / "pgvexec.conf").read_bytes(), config)
        retry = self.root / "retry"
        self.run_cli(retry, "--extension", "pgvexec_missing_extension_123", "-c", "SELECT 1", code=1)
        self.assertEqual(self.run_cli(retry, "-csv", "-noheader", "-c", "SELECT 42").stdout, "42\n")

    def test_extension_preload_persistence_and_config_validation(self):
        result = self.run_cli(self.workspace, "--preload", "auto_explain", "--preload", "auto_explain", "-csv", "-noheader", "-c", "SHOW shared_preload_libraries")
        self.assertEqual(result.stdout.strip(), '"vexec,vexec_parquet,auto_explain"')
        config = self.workspace / "pgvexec.conf"
        saved = config.read_bytes()
        self.assertEqual(saved.count(b"preload auto_explain\n"), 1)
        self.assertEqual(self.run_cli(self.workspace, "-csv", "-noheader", "-c", "SHOW shared_preload_libraries").stdout, result.stdout)
        config.write_text("pgvexec extensions 99\n")
        self.assertIn("invalid pgvexec.conf", self.run_cli(self.workspace, "-c", "SELECT 1", code=1).stderr)
        config.write_bytes(saved)
        config.chmod(0o644)
        self.assertIn("permissions 0600", self.run_cli(self.workspace, "-c", "SELECT 1", code=1).stderr)
        config.chmod(0o600)
        target = self.root / "external.conf"
        config.rename(target)
        config.symlink_to(target)
        self.assertIn("regular owned file", self.run_cli(self.workspace, "-c", "SELECT 1", code=1).stderr)
        self.assertEqual(target.read_bytes(), saved)

    def test_extension_open_uses_target_configuration(self):
        self.require_extensions("hstore", "pg_trgm")
        other = self.root / "other"
        self.run_cli(self.workspace, "--extension", "hstore", "-c", "SELECT 1")
        self.run_cli(other, "--extension", "pg_trgm", "-c", "SELECT 1")
        script = f".open \"{other}\"\nSELECT EXISTS(SELECT 1 FROM pg_extension WHERE extname='hstore') AS h, EXISTS(SELECT 1 FROM pg_extension WHERE extname='pg_trgm') AS t;\n.open :memory:\nSELECT EXISTS(SELECT 1 FROM pg_extension WHERE extname='pg_trgm') AS t;\n"
        results = self.run_cli(self.workspace, "-json", data=script).stdout.splitlines()
        self.assertEqual([json.loads(x) for x in results], [[{"h": False, "t": True}], [{"t": False}]])
        # Explicit invocation-wide selections follow .open to the target.
        result = self.run_cli("--extension", "hstore", "-json", "-c", f'.open "{other}"\nSELECT \'a=>b\'::hstore->\'a\' AS value')
        self.assertEqual(json.loads(result.stdout), [{"value": "b"}])

    def test_extension_gis_profile_and_reopen(self):
        self.require_extensions("postgis", "vexec_postgis")
        result = self.run_cli(self.workspace, "--profile", "gis", "--schema", "point geometry(Point)",
                              "--read-tsv", "records=-", "-json", "-c", "SELECT ST_AsText(point) AS point FROM records",
                              data="point\nPOINT(17 25)\n")
        self.assertEqual(json.loads(result.stdout), [{"point": "POINT(17 25)"}])
        listed = {x["name"]: x for x in json.loads(self.run_cli(self.workspace, "-readonly", "-json", "--list-extensions").stdout)}
        self.assertEqual(listed["postgis"]["integration"], "compatible pack loaded")
        self.assertTrue(listed["vexec_postgis"]["enabled"])

    def test_extension_vector_alias_and_global_order(self):
        self.require_extensions("vector", "vexec_pgvector")
        result = self.run_cli("--schema", "embedding vector(3)", "--read-csv", "records=-", "-json", "-c",
                              "SELECT embedding <-> '[1,2,4]'::vector AS distance FROM records",
                              "--extension", "pgvector", "--extension", "vector", data='embedding\n"[1,2,3]"\n')
        self.assertEqual(json.loads(result.stdout), [{"distance": 1}])
        listed = {x["name"]: x for x in json.loads(self.run_cli("--profile", "vector", "-json", "--list-extensions").stdout)}
        self.assertEqual(listed["vector"]["integration"], "compatible pack loaded")
        self.assertTrue(listed["vexec_pgvector"]["enabled"])

    def test_extension_full_profile(self):
        extensions = ("vector", "vexec_pgvector", "postgis", "vexec_postgis", "hstore", "pg_trgm", "pgcrypto", "vexec_cluster")
        self.require_extensions(*extensions)
        listed = {x["name"]: x for x in json.loads(self.run_cli("--profile", "base", "--profile", "full", "-json", "--list-extensions").stdout)}
        for name in extensions:
            self.assertTrue(listed[name]["enabled"])
        self.assertEqual(listed["vector"]["integration"], "compatible pack loaded")
        self.assertEqual(listed["postgis"]["integration"], "compatible pack loaded")

    def test_udf_parameters_validation_and_values(self):
        for spec in ("", "missing_equals", "=value", "1bad=x", "bad.key=x", "bad-key=x", "x"*64+"=x"):
            with self.subTest(spec=spec):
                self.assertIn("pgvexec:", self.run_cli("--param", spec, "-c", "SELECT 1", code=2).stderr)
        self.run_cli("--model", "unused", "-c", "SELECT 1", code=2)
        value = "Кавычки ' ; --\nline=two\\tail"
        result = self.run_cli("-json", "-c", """
            CREATE FUNCTION label(x text) RETURNS text LANGUAGE SQL STABLE
            RETURN current_setting('pgvexec.prefix') || x || current_setting('pgvexec.suffix');
            SELECT label('42') AS label, current_setting('pgvexec.limit_value')::int AS n,
                   current_setting('pgvexec.options')::jsonb AS options,
                   current_setting('pgvexec.empty') AS empty,
                   current_setting('pgvexec.absent',true) AS absent;
        """, "--param", "prefix="+value, "--param", "suffix=!", "--param", "Limit_Value=17",
                              "--param=limit_value=25", "--param", 'options={"fields":["x","y"]}', "--param", "empty=")
        self.assertEqual(json.loads(result.stdout), [{"label": value+"42!", "n": 25,
                                                     "options": {"fields": ["x","y"]}, "empty": "", "absent": None}])
        options = [item for i in range(257) for item in ("--param", f"key{i}=x")]
        self.assertIn("too many", self.run_cli(*options, "-c", "SELECT 1", code=2).stderr)
        self.assertIn("64 KiB", self.run_cli("--param", "large="+"x"*33000, "-c", "SELECT 1", code=1).stderr)

    def test_udf_parameters_before_init(self):
        init = self.root / "params-init.sql"
        init.write_text(".mode json\nSELECT current_setting('pgvexec.label') AS label;\n")
        result = subprocess.run([CLI, "-init", str(init), "-no-stdin", "--param", "label=ready"],
                                text=True, capture_output=True, timeout=45)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout), [{"label": "ready"}])

    def test_udf_parameters_persistence_and_readonly(self):
        value = "строка ' ; --\n"+"x"*5000+"=tail"
        query = "SELECT current_setting('pgvexec.label') AS label, current_setting('pgvexec.empty') AS empty"
        self.run_cli(self.workspace, "--param", "label="+value, "--param", "empty=", "-c", "SELECT 1")
        config = self.workspace / "pgvexec.conf"
        saved = config.read_bytes()
        self.assertTrue(saved.startswith(b"pgvexec extensions 3\n"))
        self.assertEqual(config.stat().st_mode & 0o777, 0o600)
        self.assertEqual(json.loads(self.run_cli(self.workspace, "-json", "-c", query).stdout), [{"label": value, "empty": ""}])
        readonly = self.run_cli(self.workspace, "-readonly", "--param", "label=temporary", "-json", "-c", query)
        self.assertEqual(json.loads(readonly.stdout), [{"label": "temporary", "empty": ""}])
        self.assertEqual(config.read_bytes(), saved)
        result = self.run_cli(self.workspace, "--param", "label=updated", "-json", "-c", query)
        self.assertEqual(json.loads(result.stdout), [{"label": "updated", "empty": ""}])
        self.assertEqual(config.read_text().count("param label "), 1)

    def test_udf_parameters_open_and_legacy_config(self):
        other = self.root / "other"
        self.run_cli(self.workspace, "--param", "label=first", "-c", "SELECT 1")
        self.run_cli(other, "--param", "label=second", "--param", "extra=kept", "-c", "SELECT 1")
        query = "SELECT current_setting('pgvexec.label',true) AS label;"
        result = self.run_cli(self.workspace, "-json", data=f'.open "{other}"\n{query}\n.open :memory:\n{query}\n')
        self.assertEqual([json.loads(x) for x in result.stdout.splitlines()], [[{"label": "second"}], [{"label": None}]])
        result = self.run_cli(self.workspace, "--param", "label=explicit", "-json", "-c", f'.open "{other}"\n{query}')
        self.assertEqual(json.loads(result.stdout), [{"label": "explicit"}])
        self.assertEqual(json.loads(self.run_cli(other, "-json", "-c", "SELECT current_setting('pgvexec.extra') AS extra").stdout), [{"extra": "kept"}])
        legacy = self.root / "legacy"
        self.run_cli(legacy, "-c", "SELECT 1")
        config = legacy / "pgvexec.conf"
        config.write_text(config.read_text().replace("pgvexec extensions 3\n", "pgvexec extensions 1\n"))
        self.run_cli(legacy, "-c", "SELECT 1")
        self.assertTrue(config.read_text().startswith("pgvexec extensions 3\n"))
        config.write_text("pgvexec extensions 2\nmodel /not-an-existing-file.joblib\n")
        migrated = self.run_cli(legacy, "-json", "-c", "SELECT current_setting('pgvexec.model_path') AS value")
        self.assertEqual(json.loads(migrated.stdout), [{"value": "/not-an-existing-file.joblib"}])
        saved = config.read_bytes()
        for record in ("param bad.key 61", "param key 0", "param key 00", "param key zz"):
            with self.subTest(record=record):
                config.write_text("pgvexec extensions 3\n"+record+"\n")
                self.assertIn("invalid pgvexec.conf", self.run_cli(legacy, "-c", "SELECT 1", code=1).stderr)
        config.write_bytes(saved)

    def test_ml_profile_and_saved_pipeline(self):
        self.require_extensions("plpython3u", "vexec_cluster")
        # Keep this optional in the base suite; the ML image supplies these modules.
        probe = self.run_cli("--profile", "ml", "-json", "-c", """
            CREATE FUNCTION ml_available() RETURNS bool LANGUAGE plpython3u AS $$
import importlib.util
return all(importlib.util.find_spec(name) is not None for name in ('numpy','sklearn','joblib'))
$$;
            SELECT ml_available() AS available, vexec_cluster.hdbscan_backend() AS backend;
        """)
        capabilities = json.loads(probe.stdout)[0]
        self.assertIn(capabilities["backend"], ("cpu", "vulkan"))
        if not capabilities["available"]:
            self.skipTest("scikit-learn is not installed in the server Python environment")
        artifact = self.root / "pipeline ' v1.joblib"
        examples = Path(__file__).resolve().parents[2] / "examples" / "batch_udf"
        train = subprocess.run([sys.executable, str(examples / "sklearn_train.py"), str(artifact)],
                               text=True, capture_output=True, timeout=45)
        self.assertEqual(train.returncode, 0, train.stderr)
        script = self.root / "install.sql"
        script.write_text((examples / "sklearn.sql").read_text() + (examples / "sklearn_buffers.sql").read_text())
        # Install once in a workspace. Subsequent invocations restore ML + model.
        self.run_cli(self.workspace, "--profile", "ml", "--param", f"model_path={artifact}",
                     "-bail", "-c", f'.read "{script}"')
        query = "SELECT id, sklearn_predict(x,y) AS a, sklearn_predict_buffers(x,y) AS b FROM samples ORDER BY id"
        result = self.run_cli(self.workspace, "--schema", "id integer, x double precision, y double precision",
                              "--read-csv", "samples=-", "-json", "-c", query,
                              data="id,x,y\n1,3,1\n2,,4\n3,5,2\n")
        scores = json.loads(result.stdout)
        self.assertEqual([x["id"] for x in scores], [1, 2, 3])
        self.assertIsNone(scores[1]["a"])
        self.assertIsNone(scores[1]["b"])
        for row, expected in ((scores[0], 5), (scores[2], 8)):
            self.assertAlmostEqual(row["a"], expected)
            self.assertAlmostEqual(row["b"], expected)
        # A path change in one backend must refresh both workers' SD caches.
        replacement = self.root / "pipeline-v2.joblib"
        change = "import joblib, sys; m=joblib.load(sys.argv[1]); m.steps[-1][1].intercept_ += 10; joblib.dump(m,sys.argv[2])"
        trained = subprocess.run([sys.executable, "-c", change, str(artifact), str(replacement)],
                                 text=True, capture_output=True, timeout=45)
        self.assertEqual(trained.returncode, 0, trained.stderr)
        sql_path = str(replacement).replace("'", "''")
        result = self.run_cli(self.workspace, "-json", "-c",
                              "SELECT sklearn_predict(3.,1.) AS a, sklearn_predict_buffers(3.,1.) AS b; "
                              f"SET pgvexec.model_path='{sql_path}'; "
                              "SELECT sklearn_predict(3.,1.) AS a, sklearn_predict_buffers(3.,1.) AS b;")
        self.assertEqual(len(result.stdout.splitlines()), 2)
        for values, expected in zip(result.stdout.splitlines(), (5, 15)):
            row = json.loads(values)[0]
            self.assertAlmostEqual(row["a"], expected)
            self.assertAlmostEqual(row["b"], expected)

    def test_extension_integration_diagnostics(self):
        self.require_extensions("vector", "vexec_pgvector")
        result = self.run_cli("-json", "-cmd", "CREATE EXTENSION vector", "--list-extensions")
        listed = {x["name"]: x for x in json.loads(result.stdout)}
        self.assertEqual(listed["vector"]["integration"], "pack not enabled")
        result = self.run_cli("-json", "-cmd", "CREATE EXTENSION vexec_pgvector CASCADE", "--list-extensions")
        listed = {x["name"]: x for x in json.loads(result.stdout)}
        self.assertEqual(listed["vector"]["integration"], "pack not preloaded")
        # Simulate an unrecognized upstream version without installing unsafe
        # binary fixtures: diagnostics must consult the pack's version list.
        result = self.run_cli("--profile", "vector", "-json", "-cmd",
                              "UPDATE pg_extension SET extversion='999.0' WHERE extname='vector'", "--list-extensions")
        listed = {x["name"]: x for x in json.loads(result.stdout)}
        self.assertEqual(listed["vector"]["integration"], "unsupported version")

    def test_parameter_order_and_positional_sql(self):
        result = self.run_cli("-csv", "-c", "SELECT 42 AS hello", "-json", "-c", "SELECT 84 AS world")
        self.assertEqual(result.stdout, 'hello\n42\n[{"world":84}]\n')
        self.assertEqual(self.run_cli("-list", "-noheader", ":memory:", "SELECT 6*7").stdout, "42\n")

    def test_json_types_and_empty(self):
        result = self.run_cli("-json", "-c", "SELECT 42::bigint AS n, true AS b, NULL AS nil, 'a\"b'::text AS s, '{\"x\":1}'::jsonb AS j, 'NaN'::float8 AS nan")
        self.assertEqual(json.loads(result.stdout), [{"n": 42, "b": True, "nil": None, "s": 'a"b', "j": {"x": 1}, "nan": "NaN"}])
        self.assertEqual(self.run_cli("-json", "-c", "SELECT 1 WHERE false").stdout, "[]\n")

    def test_csv_escaping(self):
        result = self.run_cli("-csv", "-c", "SELECT 'a,b' AS a, E'one\\ntwo' AS b, 'a\"b' AS c, '' AS empty, NULL AS nil")
        self.assertEqual(list(csv.reader(io.StringIO(result.stdout))), [["a", "b", "c", "empty", "nil"], ["a,b", "one\ntwo", 'a"b', "", ""]])
        self.assertTrue(result.stdout.endswith(',"",\n'))

    def test_splitter_postgresql(self):
        script = """-- preface
.mode json
DO $body$ BEGIN PERFORM 'a;b'; /* nested /* ; */ comment */ END $body$;
SELECT E'a\\';b' AS value;
SELECT ';' AS "semi;colon", $$dollar;quoted$$ AS value;
SELECT 'ordinary\\' AS value;
SELECT 42 AS answer -- final query without semicolon
"""
        lines = self.run_cli(data=script).stdout.splitlines()
        values = [json.loads(line) for line in lines]
        self.assertEqual(values, [[{"value": "a';b"}], [{"semi;colon": ";", "value": "dollar;quoted"}], [{"value": "ordinary\\"}], [{"answer": 42}]])

    def test_errors_continue_and_bail(self):
        result = self.run_cli("-json", "-c", "SELECT 1/0; SELECT 42 AS answer;", code=1)
        self.assertIn("division by zero", result.stderr)
        self.assertEqual(json.loads(result.stdout), [{"answer": 42}])
        result = self.run_cli("-bail", "-c", "SELECT 1/0; SELECT 42 AS answer;", code=1)
        self.assertEqual(result.stdout, "")

    def test_legacy_string_setting(self):
        # PostgreSQL 19 rejects the legacy setting; parsing must retain the
        # current setting and continue to handle E strings and ordinary strings.
        result = self.run_cli("-json", "-c", r"SET standard_conforming_strings=off; SELECT E'a\';b' AS value; SELECT 'a\' AS value;", code=1)
        self.assertIn("non-standard string literals", result.stderr)
        self.assertEqual([json.loads(line) for line in result.stdout.splitlines()], [[{"value": "a';b"}], [{"value": "a\\"}]])

    def test_cmd_reads_sql_stdin(self):
        result = self.run_cli("-json", "-cmd", "CREATE TEMP TABLE t(n int); INSERT INTO t VALUES (42)", data="SELECT * FROM t;")
        self.assertEqual(json.loads(result.stdout), [{"n": 42}])
        self.assertEqual(self.run_cli("-no-stdin", data="SELECT broken").stdout, "")

    def test_copy_stdin_and_script(self):
        result = self.run_cli("-json", "-cmd", "CREATE TEMP TABLE t(n int, s text)", "-c", "COPY t FROM STDIN WITH (FORMAT csv); SELECT * FROM t ORDER BY n", data='1,"a,b"\n2,hello\n')
        self.assertEqual(json.loads(result.stdout), [{"n": 1, "s": "a,b"}, {"n": 2, "s": "hello"}])
        script = "CREATE TEMP TABLE t(n int);\nCOPY t FROM STDIN;\n42\n\\.\nSELECT * FROM t;\n"
        self.assertEqual(json.loads(self.run_cli("-json", data=script).stdout), [{"n": 42}])

    def test_copy_stdout(self):
        result = self.run_cli("-json", "-c", "COPY (SELECT 42 AS answer) TO STDOUT WITH (FORMAT csv, HEADER)")
        self.assertEqual(result.stdout, "answer\n42\n")

    def test_persistence_and_readonly(self):
        self.run_cli(self.workspace, "-c", "CREATE TABLE t(n int); INSERT INTO t VALUES (42)")
        self.assertEqual(json.loads(self.run_cli(self.workspace, "-json", "-c", "SELECT * FROM t").stdout), [{"n": 42}])
        result = self.run_cli("-readonly", self.workspace, "-c", "INSERT INTO t VALUES (43)", code=1)
        self.assertIn("read-only", result.stderr)
        self.assertFalse((self.workspace / "data" / "postmaster.pid").exists())
        self.run_cli("-readonly", ":memory:", "-c", "SELECT 1", code=1)

    def test_refuse_unmanaged_directory(self):
        path = self.root / "foreign"
        path.mkdir(mode=0o700)
        keep = path / "data.txt"
        keep.write_text("keep me")
        result = self.run_cli(path, "-c", "SELECT 1", code=1)
        self.assertIn("not a pgvexec workspace", result.stderr)
        self.assertEqual(keep.read_text(), "keep me")

    def test_output_once_read_and_mode(self):
        out = self.root / "out.csv"
        once = self.root / "once.json"
        script = self.root / "script.sql"
        script.write_text(f".mode csv\n.output '{out}'\nSELECT 1 AS a;\n.once '{once}'\n.mode json\nSELECT 2 AS b;\nSELECT 3 AS c;\n.output stdout\nSELECT 4 AS d;\n")
        result = self.run_cli("-c", f".read '{script}'")
        self.assertEqual(out.read_text(), 'a\n1\n[{"c":3}]\n')
        self.assertEqual(json.loads(once.read_text()), [{"b": 2}])
        self.assertEqual(json.loads(result.stdout), [{"d": 4}])

    def test_init_before_cmd(self):
        init = self.root / "init.sql"
        init.write_text("CREATE TEMP TABLE t(n int); INSERT INTO t VALUES (42);\n")
        result = subprocess.run([CLI, "-json", "-cmd", "SELECT * FROM t", "-init", str(init), "-no-stdin"], capture_output=True, text=True, timeout=45)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout), [{"n": 42}])

    def test_import_csv_and_quoted_identifier(self):
        data = self.root / "values.csv"
        data.write_text('n,s\n42,"hello, world\n\\.\nend"\n')
        result = self.run_cli("-json", "-cmd", 'CREATE TABLE "odd table" (n int, s text)', "-cmd", f'.import "{data}" "odd table" --csv --skip 1', "-c", 'SELECT * FROM "odd table"')
        self.assertEqual(json.loads(result.stdout), [{"n": 42, "s": "hello, world\n\\.\nend"}])

    def test_modes_and_metadata(self):
        args = []
        for mode in ("table", "box", "duckbox", "column", "list", "tabs", "line", "markdown", "html", "latex", "quote", "ascii", "jsonlines"):
            args.extend(["-" + mode, "-c", "SELECT '<a&b>|' AS name, 42 AS value"])
        result = self.run_cli(*args)
        self.assertIn("&lt;a&amp;b&gt;|", result.stdout)
        self.assertIn("<a&b>\\|", result.stdout)
        self.assertIn("\\begin{tabular}", result.stdout)
        self.assertIn('{"name":"<a&b>|","value":42}', result.stdout)
        result = self.run_cli("-json", "-cmd", "CREATE TABLE demo(id bigint)", "-c", ".tables", "-c", ".schema", "-c", ".databases")
        self.assertIn("demo", result.stdout)
        self.assertIn("CREATE TABLE", result.stdout)

    def test_open(self):
        result = self.run_cli("-json", "-cmd", "CREATE TEMP TABLE t(n int)", "-cmd", f'.open "{self.workspace}"', "-cmd", "CREATE TABLE saved(n int); INSERT INTO saved VALUES (42)", "-c", "SELECT * FROM saved")
        self.assertEqual(json.loads(result.stdout), [{"n": 42}])
        result = self.run_cli(self.workspace, "-json", "-c", "SELECT * FROM saved")
        self.assertEqual(json.loads(result.stdout), [{"n": 42}])

    def test_streaming_many_rows(self):
        result = self.run_cli("-jsonlines", "-c", "SELECT n FROM generate_series(1,100000) AS t(n)")
        lines = result.stdout.splitlines()
        self.assertEqual(len(lines), 100000)
        self.assertEqual(json.loads(lines[-1]), {"n": 100000})

    def test_signal_and_workspace_lock(self):
        proc = subprocess.Popen([CLI, "-no-init", str(self.workspace), "-c", "SELECT pg_sleep(30)"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            pidfile = self.workspace / "data" / "postmaster.pid"
            deadline = time.monotonic() + 20
            while not pidfile.exists() and proc.poll() is None and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertTrue(pidfile.exists(), "PostgreSQL did not start")
            self.run_cli(self.workspace, "-c", "SELECT 1", code=1)
            proc.send_signal(signal.SIGTERM)
            stdout, stderr = proc.communicate(timeout=15)
            self.assertEqual(proc.returncode, 128 + signal.SIGTERM, stdout + stderr)
            self.assertFalse(pidfile.exists())
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate()

    def test_interrupt_running_query(self):
        proc = subprocess.Popen([CLI, "-no-init", str(self.workspace), "-c", "SELECT pg_sleep(30)"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            pidfile = self.workspace / "data" / "postmaster.pid"
            deadline = time.monotonic() + 20
            while not pidfile.exists() and proc.poll() is None and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertTrue(pidfile.exists())
            time.sleep(0.3)
            proc.send_signal(signal.SIGINT)
            stdout, stderr = proc.communicate(timeout=15)
            self.assertEqual(proc.returncode, 128 + signal.SIGINT, stdout + stderr)
            self.assertFalse(pidfile.exists())
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate()

    def test_closed_output_pipe(self):
        proc = subprocess.Popen([CLI, "-no-init", "-jsonlines", "-c", "SELECT n FROM generate_series(1,10000000) t(n)"], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            self.assertTrue(proc.stdout.read(1))
            proc.stdout.close()
            proc.wait(timeout=15)
            self.assertEqual(proc.returncode, 128 + signal.SIGPIPE, proc.stderr.read().decode())
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            proc.stderr.close()

    def test_startup_failure_cleans_workspaces(self):
        result = self.run_cli("--pg-bindir", str(self.root / "missing"), "-c", "SELECT 1", code=1)
        self.assertIn("cannot query", result.stderr)
        self.assertIn("pg_config", result.stderr)

    def test_extensions_and_vector_plan(self):
        result = self.run_cli("-list", "-noheader", "-c", "SHOW shared_preload_libraries", "-c", "SET vexec.mode=force; CREATE TABLE t(n int) USING vexec_parquet; INSERT INTO t SELECT generate_series(1,10000); EXPLAIN (COSTS OFF) SELECT sum(n) FROM t")
        self.assertIn("vexec,vexec_parquet", result.stdout)
        self.assertIn("Vec", result.stdout)

    def test_csv_auto_schema_and_types(self):
        data = '\ufeffid,amount,active,day,stamp,label\r\n1,2.50,true,2026-12-11,2026-12-11 12:30:00,north\r\n2,3.25,false,2026-12-12,2026-12-12 09:00:00,south\r\n'
        result = self.run_cli("--read-csv", "data=-", "-json", "-c", "SELECT *,pg_typeof(id)::text AS id_type,pg_typeof(amount)::text AS amount_type,pg_typeof(active)::text AS bool_type,pg_typeof(day)::text AS day_type,pg_typeof(stamp)::text AS stamp_type FROM data ORDER BY id", data=data)
        rows = json.loads(result.stdout)
        self.assertEqual(rows[0], {"id": 1, "amount": 2.5, "active": True, "day": "2026-12-11", "stamp": "2026-12-11 12:30:00", "label": "north", "id_type": "bigint", "amount_type": "numeric", "bool_type": "boolean", "day_type": "date", "stamp_type": "timestamp without time zone"})
        self.assertEqual(rows[1]["amount"], 3.25)

    def test_tsv_auto_and_csv_header_control(self):
        result = self.run_cli("--read-tsv", "data=-", "-json", "-c", "SELECT * FROM data ORDER BY id", data='id\tamount\tlabel\n1\t2.5\t"hello\tworld"\n2\t\t""')
        self.assertEqual(json.loads(result.stdout), [{"id": 1, "amount": 2.5, "label": "hello\tworld"}, {"id": 2, "amount": None, "label": ""}])
        result = self.run_cli("--input-header", "false", "--read-csv", "data=-", "-json", "-c", "SELECT * FROM data", data="alpha,beta\ngamma,delta\n")
        self.assertEqual(json.loads(result.stdout), [{"column0": "alpha", "column1": "beta"}, {"column0": "gamma", "column1": "delta"}])
        result = self.run_cli("--read-csv", "data=-", "-json", "-c", "SELECT * FROM data", data="1,2.5\n2,3.5\n")
        self.assertEqual(json.loads(result.stdout), [{"column0": 1, "column1": 2.5}, {"column0": 2, "column1": 3.5}])

    def test_csv_explicit_schema_and_persistent_import(self):
        result = self.run_cli("--schema", "id text, amount numeric(10,3)", "--read-csv", "data=-", "-json", "-c", "SELECT *,pg_typeof(id)::text AS kind FROM data", data="id,amount\n001,1.25\n")
        self.assertEqual(json.loads(result.stdout), [{"id": "001", "amount": 1.25, "kind": "text"}])
        path = self.root / "data.csv"
        path.write_text("id,amount\n1,17\n2,25\n")
        more = self.root / "more.tsv"
        more.write_text("id\tamount\n3\t8\n")
        result = self.run_cli(self.workspace, "-cmd", f'.import "{path}" data', "-cmd", f'.import "{more}" data', "-json", "-c", "SELECT sum(amount)::bigint AS total FROM data")
        self.assertEqual(json.loads(result.stdout), [{"total": 50}])
        result = self.run_cli(self.workspace, "-json", "-c", "SELECT count(*) AS n FROM data")
        self.assertEqual(json.loads(result.stdout), [{"n": 3}])

    def test_csv_null_roundtrip(self):
        source = self.run_cli("-csv", "-c", "SELECT n,s FROM (VALUES (NULL::bigint,''::text),(42,'NULL'),(NULL,'a,b'),(7,E'line\\nbreak')) AS t(n,s)").stdout
        result = self.run_cli("--read-csv", "data=-", "-json", "-c", "SELECT * FROM data", data=source)
        self.assertEqual(json.loads(result.stdout), [{"n": None, "s": ""}, {"n": 42, "s": "NULL"}, {"n": None, "s": "a,b"}, {"n": 7, "s": "line\nbreak"}])
        result = self.run_cli("-cmd", "CREATE TABLE data(n bigint,s text)", "-json", "-c", "COPY data FROM STDIN WITH (FORMAT csv, HEADER); SELECT * FROM data", data=source)
        self.assertEqual(json.loads(result.stdout)[0], {"n": None, "s": ""})

    def test_csv_custom_null_and_empty_records(self):
        source = self.run_cli("-csv", "-nullvalue", "\\N", "-c", "SELECT NULL::text AS value UNION ALL SELECT E'\\\\N' UNION ALL SELECT ''").stdout
        result = self.run_cli("--null", "\\N", "--read-csv", "data=-", "-json", "-c", "SELECT * FROM data", data=source)
        self.assertEqual(json.loads(result.stdout), [{"value": None}, {"value": "\\N"}, {"value": ""}])
        result = self.run_cli("--input-header", "false", "--read-csv", "data=-", "-json", "-c", "SELECT * FROM data", data='\n""\n')
        self.assertEqual(json.loads(result.stdout), [{"column0": None}, {"column0": ""}])
        self.run_cli("-csv", "-nullvalue", "a,b", "-c", "SELECT NULL", code=1)

    def test_csv_empty_input_and_late_type_changes(self):
        result = self.run_cli("--schema", "id integer", "--read-csv", "data=-", "-json", "-c", "SELECT count(*) AS n FROM data", data="")
        self.assertEqual(json.loads(result.stdout), [{"n": 0}])
        result = self.run_cli("--read-csv", "data=-", "-json", "-c", "SELECT count(*) AS n FROM data", data="id,label\n")
        self.assertEqual(json.loads(result.stdout), [{"n": 0}])
        result = self.run_cli("--read-csv", "data=-", "-json", "-c", "SELECT * FROM data", data="id\n001\n002\noops\n")
        self.assertEqual(json.loads(result.stdout), [{"id": "001"}, {"id": "002"}, {"id": "oops"}])
        self.run_cli("--read-csv", "data=-", "-c", "SELECT 1", data="", code=1)

    def test_csv_large_quoted_record_and_errors(self):
        text = 'line\n"quotes",\\path\tЖ' * 10000
        source = io.StringIO()
        writer = csv.writer(source)
        writer.writerow(["id", "label"])
        writer.writerow([1, text])
        result = self.run_cli("--read-csv", "data=-", "-json", "-c", "SELECT * FROM data", data=source.getvalue())
        self.assertEqual(json.loads(result.stdout), [{"id": 1, "label": text}])
        for bad in ('id,amount\n1,2,3\n', 'id,label\n1,"unfinished', 'id,id\n1,2\n', 'a'*64+'\n1\n'):
            with self.subTest(bad=bad[:40]):
                result = self.run_cli("--read-csv", "data=-", "-json", "-c", "SELECT to_regclass('data') IS NULL AS absent", data=bad, code=1)
                self.assertEqual(json.loads(result.stdout), [{"absent": True}])

    def test_csv_import_savepoint_and_input_options(self):
        path = self.root / "bad.csv"
        path.write_text("n\n42\nwrong\n")
        result = self.run_cli("-cmd", "CREATE TABLE data(n int); INSERT INTO data VALUES (17); BEGIN; INSERT INTO data VALUES (25)", "-cmd", f'.import "{path}" data', "-json", "-c", "SELECT sum(n) AS total FROM data; COMMIT", code=1)
        self.assertEqual(json.loads(result.stdout), [{"total": 42}])
        result = self.run_cli("-cmd", ".csv data -", "-json", "-c", "SELECT * FROM data", data="id,amount\n1,2\n")
        self.assertEqual(json.loads(result.stdout), [{"id": 1, "amount": 2}])

    @unittest.skipUnless(importlib.util.find_spec("pyarrow"), "pyarrow is required to verify Parquet export")
    def test_parquet_export_types_file_and_pipe(self):
        import pyarrow as pa
        import pyarrow.parquet as pq
        import datetime
        import decimal
        path = self.root / "export ' data.parquet"
        sql = """SELECT 42::bigint AS id, NULL::integer AS missing, ''::text AS empty,
            true AS active, 12.50::numeric(12,2) AS amount, DATE '2026-12-11' AS day,
            TIMESTAMP '2026-12-11 12:30:00' AS stamp, TIMESTAMPTZ '2026-12-11 12:30:00+00' AS utc,
            TIME '12:30:00.123456' AS clock, '{"a":[1,null]}'::jsonb AS payload,
            '12345678-1234-5678-1234-567812345678'::uuid AS identifier,
            decode('000102ff','hex') AS bytes, 12345678901234567890.123456789::numeric AS exact"""
        self.assertEqual(self.run_cli("--write-parquet", path, "-c", sql).stdout, "")
        table = pq.read_table(path)
        row = table.to_pylist()[0]
        self.assertEqual(row["id"], 42)
        self.assertIsNone(row["missing"])
        self.assertEqual(row["empty"], "")
        self.assertEqual(row["amount"], decimal.Decimal("12.50"))
        self.assertEqual(row["day"], datetime.date(2026,12,11))
        self.assertEqual(row["clock"], datetime.time(12,30,0,123456))
        self.assertEqual(row["bytes"], b"\x00\x01\x02\xff")
        self.assertEqual(json.loads(row["payload"]), {"a": [1,None]})
        self.assertEqual(str(row["identifier"]), "12345678-1234-5678-1234-567812345678")
        self.assertEqual(row["exact"], "12345678901234567890.123456789")
        self.assertEqual(table.schema.field("id").type, pa.int64())
        export = subprocess.run([CLI,"-no-init","--output-format","parquet","-c","SELECT 42::int AS n, NULL::text AS label"], capture_output=True, timeout=45)
        self.assertEqual(export.returncode,0,export.stderr.decode())
        self.assertEqual(pq.read_table(pa.BufferReader(export.stdout)).to_pylist(),[{"n":42,"label":None}])
        check = subprocess.run([CLI,"-no-init","--parquet","data=-","-json","-c","SELECT * FROM data"], input=export.stdout, capture_output=True, timeout=45)
        self.assertEqual(check.returncode,0,check.stderr.decode())
        self.assertEqual(json.loads(check.stdout),[{"n":42,"label":None}])

    @unittest.skipUnless(importlib.util.find_spec("pyarrow"), "pyarrow is required to verify Parquet export")
    def test_csv_to_parquet_pipeline(self):
        import pyarrow as pa
        import pyarrow.parquet as pq
        export = subprocess.run([CLI,"-no-init","--read-csv","data=-","--write-parquet","-","-c","SELECT * FROM data ORDER BY id"], input=b'id,amount,label\n1,2.50,""\n2,,NULL\n',capture_output=True,timeout=45)
        self.assertEqual(export.returncode,0,export.stderr.decode())
        table = pq.read_table(pa.BufferReader(export.stdout))
        self.assertEqual(table.schema.field("amount").type,pa.decimal128(3,2))
        self.assertEqual(table.column("label").to_pylist(),["","NULL"])
        self.assertEqual(table.column("amount").null_count,1)

    @unittest.skipUnless(importlib.util.find_spec("pyarrow"), "pyarrow is required to verify Parquet export")
    def test_parquet_empty_multiple_batches_and_atomic_failure(self):
        import pyarrow.parquet as pq
        path = self.root / "result.parquet"
        self.run_cli("--write-parquet",path,"-c","SELECT 42::int AS id WHERE false")
        self.assertEqual(pq.read_table(path).num_rows,0)
        self.run_cli("--write-parquet",path,"-c","SELECT n, 'hello'::text AS label FROM generate_series(1,100001) t(n)")
        table = pq.read_table(path)
        self.assertEqual(table.num_rows,100001)
        self.assertEqual(table.column("n")[-1].as_py(),100001)
        before=path.read_bytes()
        self.run_cli("--write-parquet",path,"-c","SELECT 10/(n-3) AS bad FROM generate_series(1,5) t(n)",code=1)
        self.assertEqual(path.read_bytes(),before)
        self.assertEqual(list(self.root.glob("*.pgvexec-*")),[])
        self.run_cli("--write-parquet",path,"-c","SELECT 1,2",code=1)
        self.assertEqual(path.read_bytes(),before)
        self.run_cli("--write-parquet",path,"-c","SELECT 1 AS a; SELECT 2 AS b",code=1)

    @unittest.skipUnless(importlib.util.find_spec("pyarrow"), "pyarrow is required to verify Parquet export")
    def test_parquet_decimal256_and_floating_point(self):
        import pyarrow.parquet as pq
        path=self.root/"numbers.parquet"
        self.run_cli("--write-parquet",path,"-c","SELECT 1234567890123456789012345678901234567890.12345::numeric(50,5) AS n, 'NaN'::float8 AS nan, 'Infinity'::float8 AS inf")
        values=pq.read_table(path).to_pylist()[0]
        self.assertEqual(str(values["n"]),"1234567890123456789012345678901234567890.12345")
        self.assertTrue(values["nan"] != values["nan"])
        self.assertEqual(values["inf"],float("inf"))

    @unittest.skipUnless(importlib.util.find_spec("pyarrow"), "Parquet output module is required")
    def test_parquet_closed_output_pipe(self):
        proc = subprocess.Popen([CLI,"-no-init","--output-format","parquet","-c","SELECT n FROM generate_series(1,1000000) t(n)"],stdout=subprocess.PIPE,stderr=subprocess.PIPE)
        try:
            self.assertTrue(proc.stdout.read(1))
            proc.stdout.close()
            proc.wait(timeout=15)
            self.assertEqual(proc.returncode,128+signal.SIGPIPE,proc.stderr.read().decode())
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            proc.stderr.close()

    def test_json_document_stdin(self):
        records = [{"id": 1, "label": 'Привет "world"\\path\n\\.\t', "active": True,
                    "amount": 2.5, "payload": {"x": [1, None, "a"]}},
                   {"id": 2, "label": "", "active": False, "amount": None}]
        result = self.run_cli("--read-json", "data=-", "-json", "-c", "SELECT * FROM data ORDER BY id",
                              data=json.dumps(records, ensure_ascii=False, indent=2))
        expected = [dict(record, payload=record.get("payload")) for record in records]
        self.assertEqual(json.loads(result.stdout), expected)
        result = self.run_cli("--read-json", "data=/dev/stdin", "-json", "-c", "SELECT * FROM data", data='{"n":42}')
        self.assertEqual(json.loads(result.stdout), [{"n": 42}])

    def test_jsonl_inference_and_missing_fields(self):
        data = '\r\n{"id":1,"n":1,"mixed":1,"nil":null}\r\n  \r\n{"id":2,"n":1.5,"mixed":"two","late":[1,2]}\r\n{"id":3,"n":null,"mixed":false}'
        result = self.run_cli("--read-jsonl", "data=-", "-json", "-c", "SELECT * FROM data ORDER BY id",
                              "-c", "SELECT pg_typeof(n)::text AS n, pg_typeof(mixed)::text AS mixed, pg_typeof(nil)::text AS nil FROM data LIMIT 1", data=data)
        decoder = json.JSONDecoder()
        rows, end = decoder.raw_decode(result.stdout)
        types = json.loads(result.stdout[end:])
        self.assertEqual(rows, [{"id": 1, "n": 1, "mixed": 1, "nil": None, "late": None},
                                {"id": 2, "n": 1.5, "mixed": "two", "nil": None, "late": [1, 2]},
                                {"id": 3, "n": None, "mixed": False, "nil": None, "late": None}])
        self.assertEqual(types, [{"n": "numeric", "mixed": "jsonb", "nil": "text"}])

    def test_json_file_import_persistence_and_dot_commands(self):
        document = self.root / "array ' data.json"
        document.write_text('[{"id":1,"amount":17},{"id":2,"amount":25}]')
        lines = self.root / "more.ndjson"
        lines.write_text('{"id":3,"amount":"8"}\n')
        result = self.run_cli(self.workspace, "-cmd", f'.import "{document}" sales',
                              "-cmd", f'.import "{lines}" sales', "-json", "-c", "SELECT sum(amount)::bigint AS total FROM sales")
        self.assertEqual(json.loads(result.stdout), [{"total": 50}])
        result = self.run_cli(self.workspace, "-json", "-c", "SELECT count(*) AS n FROM sales")
        self.assertEqual(json.loads(result.stdout), [{"n": 3}])
        result = self.run_cli("-cmd", f'.json one "{document}"', "-cmd", f'.jsonl two "{lines}"',
                              "-json", "-c", "SELECT (SELECT count(*) FROM one)+(SELECT count(*) FROM two) AS n")
        self.assertEqual(json.loads(result.stdout), [{"n": 3}])
        result = self.run_cli("-cmd", '.import - sales --jsonl', "-json", "-c", "SELECT * FROM sales", data='{"id":42}\n')
        self.assertEqual(json.loads(result.stdout), [{"id": 42}])

    def test_json_existing_postgresql_types(self):
        create = """CREATE TABLE data(id bigint GENERATED ALWAYS AS IDENTITY,
            day date, nums integer[], payload jsonb, label text, score numeric,
            doubled numeric GENERATED ALWAYS AS (score*2) STORED) USING vexec_parquet"""
        data = {"day": "2026-12-10", "nums": [1, 2], "payload": {"nested": True},
                "label": "hello", "score": "21.25", "ignored": "extra field"}
        result = self.run_cli("-cmd", create, "-cmd", ".import - data --json", "-json", "-c", "SELECT * FROM data",
                              data=json.dumps(data))
        self.assertEqual(json.loads(result.stdout), [{"id": 1, "day": "2026-12-10", "nums": "{1,2}",
                                                      "payload": {"nested": True}, "label": "hello", "score": 21.25, "doubled": 42.5}])

    def test_json_errors_are_atomic_inside_transaction(self):
        bad = self.root / "invalid.jsonl"
        bad.write_text('{"n":42}\n{"n":"wrong integer"}\n')
        result = self.run_cli("-cmd", "CREATE TABLE data(n int); INSERT INTO data VALUES (17); BEGIN; INSERT INTO data VALUES (25)",
                              "-cmd", f'.import "{bad}" data', "-json", "-c", "SELECT sum(n) AS total FROM data; COMMIT", code=1)
        self.assertIn("invalid input syntax", result.stderr)
        self.assertEqual(json.loads(result.stdout), [{"total": 42}])
        malformed = self.root / "syntax.jsonl"
        malformed.write_text('{"n":1}\n{"n":}\n')
        result = self.run_cli("-cmd", f'.import "{malformed}" failed', "-json", "-c",
                              "SELECT to_regclass('failed') IS NULL AS absent, (SELECT count(*) FROM pg_tables WHERE tablename LIKE '_pgvexec_json_%') AS stages", code=1)
        self.assertEqual(json.loads(result.stdout), [{"absent": True, "stages": 0}])

    def test_json_rejects_invalid_shapes(self):
        for data in ('null', '42', '"hello"', '[{"id":1},2]', '[null]', '{broken'):
            with self.subTest(data=data):
                self.run_cli("--read-json", "data=-", "-c", "SELECT 1", data=data, code=1)
        for data in ('[]\n', 'null\n', '42\n', '{\n"id":1\n}\n'):
            with self.subTest(jsonl=data):
                self.run_cli("--read-jsonl", "data=-", "-c", "SELECT 1", data=data, code=1)

    def test_json_empty_and_identifier_validation(self):
        result = self.run_cli("-cmd", "CREATE TABLE data(n int)", "-cmd", ".import - data --json",
                              "-json", "-c", "SELECT count(*) AS n FROM data", data="[]")
        self.assertEqual(json.loads(result.stdout), [{"n": 0}])
        for data in ('[]', '{}', '[{}]'):
            with self.subTest(data=data):
                result = self.run_cli("--read-json", "data=-", "-c", "SELECT 1", data=data, code=1)
                self.assertIn("cannot infer columns", result.stderr)
        for key in ("", "a" * 64, "Ж" * 32):
            with self.subTest(key=key):
                result = self.run_cli("--read-json", "data=-", "-c", "SELECT 1", data=json.dumps({key: 1}), code=1)
                self.assertIn("identifier length", result.stderr)

    def test_json_precise_numbers_and_quoted_keys(self):
        data = '{"n":9223372036854775808,"decimal":12345678901234567890.1234567890123456789,"select":true,"a\\\"; DROP TABLE data;--":"safe"}'
        result = self.run_cli("--read-json", "data=-", "-json", "-c", 'SELECT n::text AS n, decimal::text AS decimal, "select", to_jsonb(data) AS original FROM data', data=data)
        row = json.loads(result.stdout)[0]
        self.assertEqual(row["n"], "9223372036854775808")
        self.assertEqual(row["decimal"], "12345678901234567890.1234567890123456789")
        self.assertTrue(row["select"])
        self.assertEqual(row["original"]['a"; DROP TABLE data;--'], "safe")

    def test_json_import_preserves_once_and_large_strings(self):
        out = self.root / "once.json"
        text = '"\\\t\nЖ' * 20000
        result = self.run_cli("-json", "-cmd", f'.once "{out}"', "--read-jsonl", "data=-", "-c", "SELECT * FROM data",
                              "-c", "SELECT 42 AS answer", data=json.dumps({"text": text}, ensure_ascii=False) + "\n")
        self.assertEqual(json.loads(out.read_text()), [{"text": text}])
        self.assertEqual(json.loads(result.stdout), [{"answer": 42}])

    def test_jsonl_large_input_and_late_columns(self):
        data = "\n".join(json.dumps({"n": n}) for n in range(10000)) + '\n{"n":10000,"late":true}\n'
        result = self.run_cli("--read-jsonl", "data=-", "-json", "-c", "SELECT count(*) AS rows, sum(n) AS total, count(late) AS late FROM data", data=data)
        self.assertEqual(json.loads(result.stdout), [{"rows": 10001, "total": 50005000, "late": 1}])

    def test_json_rejects_csv_options(self):
        result = self.run_cli("-cmd", ".import - data --json --header true", "-no-stdin", data='{"n":1}', code=1)
        self.assertIn("do not apply to JSON", result.stderr)

    def test_import_interrupt_blocked_pipe(self):
        for reader,payload in (("--read-jsonl",'{"n":42}\n'),("--read-csv","n\n42\n"),("--read-tsv","n\n42\n")):
            with self.subTest(reader=reader):
                proc = subprocess.Popen([CLI, "-no-init", str(self.workspace), reader, "data=-",
                                         "-c", "SELECT count(*) FROM data"], stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                try:
                    proc.stdin.write(payload)
                    proc.stdin.flush()
                    pidfile = self.workspace / "data" / "postmaster.pid"
                    deadline = time.monotonic() + 20
                    # initdb's standalone backend also creates a pidfile. Wait for the
                    # actual postmaster to accept queries before testing a blocked pipe.
                    ready = False
                    while proc.poll() is None and time.monotonic() < deadline:
                        if pidfile.exists():
                            try:
                                ready = any(line.strip() == "ready" for line in pidfile.read_text().splitlines())
                            except FileNotFoundError:
                                pass
                        if ready:
                            break
                        time.sleep(0.05)
                    self.assertTrue(ready)
                    time.sleep(0.5)
                    proc.send_signal(signal.SIGTERM)
                    proc.wait(timeout=15)
                    self.assertEqual(proc.returncode, 128 + signal.SIGTERM, proc.stderr.read())
                    self.assertFalse(pidfile.exists())
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.wait()
                    proc.stdin.close()
                    proc.stdout.close()
                    proc.stderr.close()


    def test_parquet_files_globs_stdin_and_import(self):
        try:
            import pyarrow as pa
            import pyarrow.parquet as pq
        except ImportError:
            self.skipTest("pyarrow is needed to generate an independent Parquet fixture")
        path = self.root / "sales ' fixture.parquet"
        pq.write_table(pa.table({"region": ["north", "south", "north"], "amount": [10, 20, 30]}), path)
        expected = [{"region": "north", "total": 40}, {"region": "south", "total": 20}]
        query = "SELECT region, sum(amount)::bigint AS total FROM sales GROUP BY region ORDER BY region"
        result = self.run_cli("--parquet", f"sales={path}", "-json", "-c", query)
        self.assertEqual(json.loads(result.stdout), expected)
        result = self.run_cli("--parquet", f"sales={self.root}/*.parquet", "-json", "-c", query)
        self.assertEqual(json.loads(result.stdout), expected)
        proc = subprocess.run([CLI, "-no-init", "--parquet", "sales=-", "-json", "-c", query], input=path.read_bytes(), capture_output=True, timeout=45)
        self.assertEqual(proc.returncode, 0, proc.stderr.decode())
        self.assertEqual(json.loads(proc.stdout), expected)
        result = self.run_cli(self.workspace, "-json", "-cmd", f'.import "{path}" sales --parquet', "-c", query)
        self.assertEqual(json.loads(result.stdout), expected)
        result = self.run_cli(self.workspace, "-json", "-c", query)
        self.assertEqual(json.loads(result.stdout), expected)


if __name__ == "__main__":
    # Cleanup assertions inspect /tmp: serialize concurrent suite invocations.
    with open("/tmp/pgvexec-test-suite.lock", "a") as suite_lock:
        fcntl.flock(suite_lock, fcntl.LOCK_EX)
        unittest.main(verbosity=2)
