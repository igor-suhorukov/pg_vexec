#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise mcp/dbhub.toml over stdio against a disposable pg_vexec image."""
import itertools
import json
import os
from pathlib import Path
import secrets
import select
import subprocess
import time
import unittest
from uuid import uuid4

CONFIG = Path(__file__).resolve().parents[2] / "mcp" / "dbhub.toml"
IMAGE = os.environ.get("PGVEXEC_IMAGE", "pg_vexec:19")
DBHUB = "bytebase/dbhub:2.3.0"
DIST_PREFIX = os.environ.get("PGVEXEC_DIST_PREFIX")
LOCAL_SEARCH = CONFIG.with_name("hybrid_search.sql")

# Text and vector winners on different owners. Include a bigint beyond JS's
# safe integer range, identical IDs in different tenants, and single-arm hits.
COLUMNS = "(tenant int, id bigint, embedding float8[], body text, lex tsvector)"
ROWS = [
    "(0,9007199254740993,ARRAY[1,0],NULL), (0,2,ARRAY[4,0],'cat cat')",
    "(1,1,ARRAY[2,0],'cat'), (1,2,ARRAY[3,0],'dog'), (1,3,NULL,'cat cat cat')",
]


class DBHubTest(unittest.TestCase):
    def rpc(self, method, params, notify=False):
        request = {"jsonrpc": "2.0", "method": method, "params": params}
        if not notify:
            request["id"] = next(self.ids)
        print(json.dumps(request), file=self.client.stdin, flush=True)
        if notify:
            return
        self.assertTrue(select.select([self.client.stdout], [], [], 45)[0], method)
        line = self.client.stdout.readline()
        self.assertTrue(line, "DBHub exited during " + method)
        response = json.loads(line)
        self.assertEqual(response.get("id"), request["id"], response)
        self.assertNotIn("error", response)
        return response["result"]

    def tool(self, name, **arguments):
        result = self.rpc("tools/call", {"name": name, "arguments": arguments})
        self.assertFalse(result.get("isError"), result)
        payload = json.loads(result["content"][0]["text"])
        self.assertTrue(payload["success"], payload)
        return payload["data"]

    def close_client(self):
        self.client.stdin.close()
        try:
            self.client.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.client.kill()
            self.client.wait()
        self.client.stdout.close()

    def start_database(self, peer=None, prefix=None):
        # The gateway, optional worker and DBHub share only a private loopback.
        network = "container:" + peer if peer else "none"
        port = "5433" if peer else "5432"
        image = IMAGE
        flags, settings = [], ["-c", "vexec.mode=auto"]
        if prefix:
            # Same relocatable PG19 installation as vexec_dist's Docker benchmarks.
            image = "postgres:19-trixie"
            root = Path(prefix).resolve(strict=True)
            lib = subprocess.check_output([root / "bin/pg_config", "--libdir"], text=True).strip()
            flags = ["-v", f"{root}:/pgsql:ro",
                     "-e", "PATH=/pgsql/bin:/usr/local/bin:/usr/bin:/bin",
                     "-e", f"LD_LIBRARY_PATH=/pgsql/{Path(lib).relative_to(root)}",
                     "-e", "POSTGRES_INITDB_ARGS=--auth-host=scram-sha-256"]
            settings += ["-c", "shared_preload_libraries=vexec,vexec_dist",
                         "-c", "max_prepared_transactions=32"]
        else:
            settings += ["-c", "shared_preload_libraries=vexec"]
        db = subprocess.check_output(
            ["docker", "run", "--pull=never", "--rm", "-d", "--network", network,
             "-e", "POSTGRES_PASSWORD", "-e", f"PGPORT={port}", *flags, image,
             "-c", f"port={port}", *settings],
            env=dict(os.environ, POSTGRES_PASSWORD=secrets.token_hex(24)), text=True
        ).strip()
        self.addCleanup(subprocess.run, ["docker", "stop", db], check=True, stdout=subprocess.DEVNULL)
        for _ in range(60):
            if subprocess.run(["docker", "exec", db, "pg_isready", "-q", "-h",
                               "127.0.0.1", "-U", "postgres"]).returncode == 0:
                return db
            time.sleep(1)
        self.fail("PostgreSQL did not start")

    def sql(self, db, query):
        return subprocess.check_output(
            ["docker", "exec", "-i", db, "psql", "-XqAt", "-U", "postgres",
             "-v", "ON_ERROR_STOP=1"], text=True, input=query).strip()

    def connect(self, db, password):
        dsn = f"postgres://reader:{password}@127.0.0.1:5432/postgres?sslmode=disable"
        self.client = subprocess.Popen(
            ["docker", "run", "--pull=never", "--rm", "-i", "--network", "container:" + db,
             "-e", "PGVEXEC_MCP_DSN", "-v", f"{CONFIG}:/dbhub.toml:ro", DBHUB,
             "--transport", "stdio", "--config", "/dbhub.toml"],
            env=dict(os.environ, PGVEXEC_MCP_DSN=dsn),
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.addCleanup(self.close_client)
        self.ids = itertools.count(1)
        self.rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                "clientInfo": {"name": "pgvexec-test", "version": "1"}})
        self.rpc("notifications/initialized", {}, notify=True)
        tools = self.rpc("tools/list", {})["tools"]
        self.assertEqual({t["name"] for t in tools}, {
            "execute_sql", "search_objects", "explain_sql", "vexec_status", "describe_dataset",
            "hybrid_search", "distributed_hybrid_search"})

        self.assertTrue(all(t["annotations"]["readOnlyHint"] for t in tools))
        schemas = {t["name"]: t["inputSchema"] for t in tools}
        for name in ("hybrid_search", "distributed_hybrid_search"):
            hybrid = schemas[name]
            self.assertEqual(set(hybrid["required"]), {"relation_name", "query_vector", "query_text"})
            for param in ("query_vector", "tenants"):
                self.assertEqual(hybrid["properties"][param]["type"], "array")
        self.assertEqual(set(schemas["hybrid_search"]["properties"]),
                         set(schemas["distributed_hybrid_search"]["properties"]))
        return self.tool("vexec_status")["statements"][0]["rows"][0]

    def test_stdio(self):
        db = self.start_database()
        password = secrets.token_hex(24)
        self.sql(db, f"""
            CREATE EXTENSION vexec;
            CREATE USER reader PASSWORD '{password}';
            ALTER ROLE reader SET default_transaction_read_only = on;
            CREATE TABLE public."Test data" (id int, embedding real[], private text);
            COMMENT ON COLUMN public."Test data".embedding IS 'Features';
            GRANT SELECT (id, embedding) ON public."Test data" TO reader;
        """)
        status = self.connect(db, password)
        self.assertEqual(status["role_name"], "reader")
        self.assertEqual(status["read_only"], "on")
        self.assertEqual(status["statement_timeout"], "30s")
        self.assertEqual(status["vexec_mode"], "auto")
        self.assertTrue(status["extensions"]["vexec"])
        self.assertEqual(status["search_tools"], [])

        tables = self.tool("search_objects", object_type="table", schema="public", pattern="Test data")
        self.assertEqual(tables["count"], 1)
        result = self.tool("describe_dataset", schema_name="public", relation_name="Test data")
        columns = result["statements"][0]["rows"]
        self.assertEqual([c["column_name"] for c in columns], ["id", "embedding"])
        self.assertEqual(columns[1]["data_type"], "real[]")
        self.assertEqual(columns[1]["column_comment"], "Features")
        self.assertEqual(columns[1]["access_method"], "heap")
        missing = self.tool("describe_dataset", schema_name="public", relation_name="test data")
        self.assertEqual(missing["statements"][0]["rows"], [])

        limited = self.tool("execute_sql", sql="SELECT generate_series(1,101) AS n")["statements"][0]
        self.assertEqual(len(limited["rows"]), 100)
        self.assertTrue(limited["truncated"])
        query = 'SELECT id FROM public."Test data"'
        self.assertTrue(self.tool("explain_sql", sql=query)["rows"])
        plan = self.tool("execute_sql", sql="EXPLAIN (VEXEC, FORMAT JSON) " + query)
        self.assertEqual(plan["statements"][0]["rows"][0]["QUERY PLAN"][0]["Vexec"]["Mode"], "auto")

        rejected = self.rpc("tools/call", {"name": "execute_sql", "arguments": {
            "sql": "CREATE TEMP TABLE should_fail (id integer)"}})
        self.assertTrue(rejected.get("isError"), rejected)

    def check_search(self, name):
        args = dict(relation_name="News feed", query_vector=[0, 0], query_text="cat")

        def hits(**options):
            return self.tool(name, **{**args, **options})["statements"][0]["rows"]

        default = hits()
        self.assertEqual(len(default), 5)
        self.assertEqual(default[0]["id"], "1")
        self.assertAlmostEqual(default[0]["score"], 1 / 62 + 1 / 63)
        ranked = hits(k=3, candidates=3, rrf_k=0)
        self.assertEqual([(r["tenant"], r["id"], r["vector_rank"], r["text_rank"])
                          for r in ranked], [(0, "9007199254740993", 1, None),
                                             (1, "3", None, 1), (1, "1", 2, 3)])
        self.assertAlmostEqual(ranked[-1]["score"], 1 / 2 + 1 / 3)
        scoped = hits(tenants=[1], k=3, candidates=3, rrf_k=0)
        self.assertEqual([r["tenant"] for r in scoped], [1, 1, 1])
        self.assertEqual(scoped[0]["score"], 1.5)
        self.assertEqual(hits(tenants=[]), [])
        self.assertEqual(hits(query_text="cats", text_column="lex", config="english"), default)
        for invalid in (dict(k=3, candidates=2), dict(query_vector=[0, None]),
                        dict(relation_name="News feed; SELECT 1"), dict(text_column="missing")):
            rejected = self.rpc("tools/call", {"name": name, "arguments": {**args, **invalid}})
            self.assertTrue(rejected.get("isError"), rejected)

    def test_local_search(self):
        db = self.start_database()
        password = secrets.token_hex(24)
        self.sql(db, "CREATE EXTENSION vexec")
        self.sql(db, LOCAL_SEARCH.read_text())
        self.sql(db, f"""
            CREATE USER reader PASSWORD '{password}';
            ALTER ROLE reader SET default_transaction_read_only = on;
            GRANT USAGE ON SCHEMA vexec_mcp TO reader;
            CREATE TABLE public."News feed" {COLUMNS};
            INSERT INTO public."News feed"(tenant,id,embedding,body) VALUES {','.join(ROWS)};
            UPDATE public."News feed" SET lex=to_tsvector('english',body);
            CREATE SCHEMA reports;
            CREATE VIEW reports.articles AS
                SELECT id, embedding::real[] AS "Features", body AS title
                  FROM public."News feed" WHERE tenant=1;
            GRANT USAGE ON SCHEMA reports TO reader;
            GRANT SELECT ON public."News feed", reports.articles TO reader;
        """)
        status = self.connect(db, password)
        self.assertEqual(status["search_tools"], ["hybrid_search"])
        self.check_search("hybrid_search")
        result = self.tool("hybrid_search", schema_name="reports", relation_name="articles",
                           vector_column="Features", text_column="title", query_vector=[0, 0],
                           query_text="cat", k=1)
        hit = result["statements"][0]["rows"][0]
        self.assertEqual((hit["tenant"], hit["id"]), (None, "1"))
        if self.sql(db, "SELECT 1 FROM pg_available_extensions WHERE name='vector'") == "1":
            self.sql(db, """
                CREATE SCHEMA embeddings;
                CREATE EXTENSION vector SCHEMA embeddings;
                GRANT USAGE ON SCHEMA embeddings TO reader;
                ALTER TABLE public."News feed" ADD COLUMN vec embeddings.vector(2),
                                               ADD COLUMN half embeddings.halfvec(2);
                UPDATE public."News feed" SET vec=ARRAY[embedding[1],1]::embeddings.vector,
                                              half=ARRAY[embedding[1],1]::embeddings.halfvec
                  WHERE embedding IS NOT NULL;
            """)
            for column in ("vec", "half"):
                for metric, winner in (("l2", "9007199254740993"), ("cosine", "9007199254740993"),
                                       ("inner", "2")):
                    data = self.tool("hybrid_search", relation_name="News feed",
                                     vector_column=column, metric=metric, k=1,
                                     query_vector=[1, 1], query_text="absent")
                    self.assertEqual(data["statements"][0]["rows"][0]["id"], winner)
        self.sql(db, 'REVOKE SELECT ON public."News feed" FROM reader')
        denied = self.rpc("tools/call", {"name": "hybrid_search", "arguments": {
            "relation_name": "News feed", "query_vector": [0, 0], "query_text": "cat"}})
        self.assertTrue(denied.get("isError"), denied)

    @unittest.skipUnless(DIST_PREFIX, "set PGVEXEC_DIST_PREFIX for two PostgreSQL 19 nodes")
    def test_distributed_search(self):
        gateway = self.start_database(prefix=DIST_PREFIX)
        worker = self.start_database(peer=gateway, prefix=DIST_PREFIX)
        cluster, alpha, beta = uuid4(), uuid4(), uuid4()
        password, remote = secrets.token_hex(24), secrets.token_hex(24)
        for i, (db, node, uid) in enumerate([(gateway, "alpha", alpha), (worker, "beta", beta)]):
            self.sql(db, f"""
                CREATE EXTENSION vexec;
                CREATE EXTENSION postgres_fdw;
                CREATE EXTENSION vexec_dist;
                INSERT INTO vexec_dist.identity VALUES (true,'{cluster}','{node}','{uid}','alpha','{alpha}');
                CREATE TABLE shard {COLUMNS};
                INSERT INTO shard(tenant,id,embedding,body) VALUES {ROWS[i]};
                UPDATE shard SET lex=to_tsvector('english',body);
                INSERT INTO vexec_dist.binding(source,bucket,epoch,rel) VALUES ('news',{i},1,'shard');
                CREATE USER mapped PASSWORD '{remote}';
                GRANT USAGE ON SCHEMA vexec_dist TO mapped;
                GRANT SELECT ON shard,vexec_dist.identity,vexec_dist.decisions,vexec_dist.worker,
                    vexec_dist.catalog,vexec_dist.routes,vexec_dist.binding,vexec_dist.pools,
                    vexec_dist.etcd_registry TO mapped;
                GRANT UPDATE(lock_token) ON vexec_dist.binding TO mapped;
                GRANT EXECUTE ON FUNCTION vexec_dist.plan(text,int),
                    vexec_dist.bind(text,int,bigint,boolean) TO mapped;
            """)
        self.sql(gateway, f"""
            CREATE USER reader PASSWORD '{password}';
            ALTER ROLE reader SET default_transaction_read_only = on;
            CREATE SERVER alpha FOREIGN DATA WRAPPER postgres_fdw
                OPTIONS(host '127.0.0.1',port '5432',dbname 'postgres');
            CREATE SERVER beta FOREIGN DATA WRAPPER postgres_fdw
                OPTIONS(host '127.0.0.1',port '5433',dbname 'postgres');
            CREATE USER MAPPING FOR reader SERVER alpha OPTIONS(user 'mapped',password '{remote}');
            CREATE USER MAPPING FOR reader SERVER beta OPTIONS(user 'mapped',password '{remote}');
            INSERT INTO vexec_dist.worker VALUES ('alpha','{alpha}'),('beta','{beta}');
            INSERT INTO vexec_dist.catalog VALUES ('news',2,false);
            INSERT INTO vexec_dist.routes VALUES ('news',0,'alpha',1),('news',1,'beta',1);
            CREATE FOREIGN TABLE public."News feed" {COLUMNS} SERVER vexec_cluster OPTIONS(source 'news');
            GRANT USAGE ON SCHEMA vexec_dist TO reader;
            GRANT USAGE ON FOREIGN SERVER alpha,beta,vexec_cluster TO reader;
            GRANT SELECT ON public."News feed",vexec_dist.identity,vexec_dist.worker TO reader;
        """)
        # EXPLAIN on the outer function hides the two nested Top-K plans.
        pg_config = Path(DIST_PREFIX) / "bin/pg_config"
        modules = subprocess.check_output([pg_config, "--pkglibdir"], text=True).strip()
        trace = (Path(modules) / "auto_explain.so").is_file()
        if trace:
            self.sql(gateway, """
                ALTER ROLE reader SET session_preload_libraries = 'auto_explain';
                ALTER ROLE reader SET auto_explain.log_nested_statements = on;
                ALTER ROLE reader SET auto_explain.log_analyze = on;
                ALTER ROLE reader SET auto_explain.log_min_duration = 0;
            """)
        status = self.connect(gateway, password)
        self.assertEqual(status["search_tools"], ["distributed_hybrid_search"])
        self.check_search("distributed_hybrid_search")
        if trace:
            log = subprocess.check_output(["docker", "logs", gateway], stderr=subprocess.STDOUT,
                                          text=True)
            for marker in ("Distributed Text Top-K", "Distributed Vector Top-K", "Owners: alpha, beta"):
                self.assertTrue(marker in log, f"missing {marker} in nested search plans")


if __name__ == "__main__":
    unittest.main()
