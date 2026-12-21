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

CONFIG = Path(__file__).resolve().parents[2] / "mcp" / "dbhub.toml"
IMAGE = os.environ.get("PGVEXEC_IMAGE", "pg_vexec:19")
DBHUB = "bytebase/dbhub:2.3.0"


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

    def test_stdio(self):
        # Both containers share only a private loopback interface.
        db = subprocess.check_output(
            ["docker", "run", "--pull=never", "--rm", "-d", "--network", "none",
             "-e", "POSTGRES_PASSWORD", IMAGE, "-c", "vexec.mode=auto"],
            env=dict(os.environ, POSTGRES_PASSWORD=secrets.token_hex(24)), text=True
        ).strip()
        self.addCleanup(subprocess.run, ["docker", "stop", db], check=True, stdout=subprocess.DEVNULL)
        for _ in range(60):
            if subprocess.run(["docker", "exec", db, "pg_isready", "-q", "-h",
                               "127.0.0.1", "-U", "postgres"]).returncode == 0:
                break
            time.sleep(1)
        else:
            self.fail("PostgreSQL did not start")

        password = secrets.token_hex(24)
        subprocess.run(["docker", "exec", "-i", db, "psql", "-Xq", "-U", "postgres",
                        "-v", "ON_ERROR_STOP=1"], text=True, check=True, input=f"""
            CREATE EXTENSION vexec;
            CREATE USER reader PASSWORD '{password}';
            ALTER ROLE reader SET default_transaction_read_only = on;
            CREATE TABLE public."Test data" (id int, embedding real[], private text);
            COMMENT ON COLUMN public."Test data".embedding IS 'Features';
            GRANT SELECT (id, embedding) ON public."Test data" TO reader;
        """)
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
            "execute_sql", "search_objects", "explain_sql", "vexec_status", "describe_dataset"})

        self.assertTrue(all(t["annotations"]["readOnlyHint"] for t in tools))
        status = self.tool("vexec_status")["statements"][0]["rows"][0]
        self.assertEqual(status["role_name"], "reader")
        self.assertEqual(status["read_only"], "on")
        self.assertEqual(status["statement_timeout"], "30s")
        self.assertEqual(status["vexec_mode"], "auto")
        self.assertTrue(status["extensions"]["vexec"])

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


if __name__ == "__main__":
    unittest.main()
