# SPDX-License-Identifier: Apache-2.0
"""Loopback LoadTable and CommitTable, following pg_lake's prefix and auth tests."""
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
from pathlib import Path
import sys

root = Path(sys.argv[1]).resolve()
meta = root / "iceberg/metadata"
prefix = "/v1/warehouse/namespaces/org%1Fsales/tables/"


class Catalog(BaseHTTPRequestHandler):
    def respond(self, path):
        body = json.dumps({"metadata-location": path.as_uri(),
                           "metadata": json.loads(path.read_bytes())}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.headers.get("Authorization") != "Bearer test-token":
            return self.send_error(401)
        if self.path in (prefix + "write", prefix + "conflict", prefix + "uncertain"):
            return self.respond(self.server.head)
        if self.path != prefix + "events":
            return self.send_error(404)
        # Move the catalog pointer after the first load. One transaction
        # must see a single version even when it executes a prepared plan.
        path = meta / self.server.version
        self.server.version = "v2.metadata.json"
        self.respond(path)

    def do_POST(self):
        if self.headers.get("Authorization") != "Bearer test-token":
            return self.send_error(401)
        if self.path == prefix + "conflict":
            return self.send_error(409)
        if self.path not in (prefix + "write", prefix + "uncertain") or self.headers.get_content_type() != "application/json":
            return self.send_error(400)
        change = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        assert change["identifier"] == {"namespace": ["org", "sales"], "name": self.path.split("/")[-1]}
        table = json.loads(self.server.head.read_text())
        current = table["current-snapshot-id"]
        expected = {"assert-table-uuid": {"uuid": table["table-uuid"]},
                    "assert-ref-snapshot-id": {"ref": "main", "snapshot-id": None if current < 0 else current},
                    "assert-current-schema-id": {"current-schema-id": table["current-schema-id"]},
                    "assert-last-assigned-field-id": {"last-assigned-field-id": table["last-column-id"]},
                    "assert-default-spec-id": {"default-spec-id": table["default-spec-id"]},
                    "assert-last-assigned-partition-id": {"last-assigned-partition-id": table["last-partition-id"]}}
        if {r.pop("type"): r for r in change["requirements"]} != expected:
            return self.send_error(409)
        for update in change["updates"]:
            if update["action"] == "add-snapshot":
                snapshot = update["snapshot"]
                assert snapshot.get("parent-snapshot-id", -1) == table["current-snapshot-id"]
                table["snapshots"].append(snapshot)
                table["last-sequence-number"] = snapshot["sequence-number"]
            else:
                assert update["action"] == "set-snapshot-ref" and update["ref-name"] == "main"
                assert update["snapshot-id"] == table["snapshots"][-1]["snapshot-id"]
                table["current-snapshot-id"] = update["snapshot-id"]
        self.server.head = meta / f"rest-{table['current-snapshot-id']}.metadata.json"
        self.server.head.write_text(json.dumps(table))
        if self.path == prefix + "uncertain":
            return self.send_error(503)  # catalog published, response lost at gateway
        self.respond(self.server.head)


with HTTPServer(("127.0.0.1", 0), Catalog) as server:
    server.version = "v1.metadata.json"
    server.head = meta / "empty.metadata.json"
    (root / "rest.url").write_text(f"http://127.0.0.1:{server.server_port}/v1/warehouse")
    server.serve_forever()
