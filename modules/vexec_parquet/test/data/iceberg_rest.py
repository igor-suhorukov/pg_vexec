# SPDX-License-Identifier: Apache-2.0
"""Loopback LoadTable and CommitTable, following pg_lake's prefix and auth tests."""
from http.server import BaseHTTPRequestHandler, HTTPServer
import gzip
import json
from pathlib import Path
import sys
import uuid
from urllib.parse import parse_qs

root = Path(sys.argv[1]).resolve()
meta = root / "iceberg/metadata"
prefix = "/v1/warehouse/namespaces/org%1Fsales/tables/"
lakekeeper = "/catalog/v1/00000000-0000-0000-0000-000000000001"
polaris = "/api/catalog/v1/team%20sales"
load = "GET /v1/{prefix}/namespaces/{namespace}/tables/{table}"
endpoints = [load, load.replace("GET", "POST"), "POST /v1/{prefix}/transactions/commit"]


def read_table(path):
    data = path.read_bytes()
    return json.loads(gzip.decompress(data) if data.startswith(b"\x1f\x8b") else data)


class Catalog(BaseHTTPRequestHandler):
    def respond(self, path, **extra):
        self.json_reply({"metadata-location": path.as_uri(), "metadata": read_table(path), **extra})

    def json_reply(self, content, status=200):
        body = json.dumps(content).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def route(self):
        if self.path.startswith("/api/catalog/"):
            if self.headers.get("Polaris-Realm") != "POLARIS":
                self.send_error(403)
                return False
            if self.path.startswith(polaris + "/"):
                self.path = self.path.replace(polaris, "/v1/warehouse", 1)
        for route in ("/iceberg/v1/reports", "/iceberg/v1"):
            if self.path.startswith(route + "/namespaces/"):
                self.path = self.path.replace(route, "/v1/warehouse", 1)
                break
        if self.path.startswith(lakekeeper + "/"):
            self.path = self.path.replace(lakekeeper, "/v1/warehouse", 1)
        return True

    def lakefs_get(self):
        if self.headers.get("Authorization") != "Bearer lakefs-test":
            return self.send_error(401)
        path = self.path.removeprefix("/api/v1/repositories/vpq-repo/")
        if path == "refs/main/diff/test?type=two_dot":
            return self.json_reply({"pagination": {"has_more": True, "next_offset": "events/1"},
                                    "results": [{"type": "added", "path": "events/1"}]})
        if path == "refs/main/diff/test?type=two_dot&after=events%2F1":
            return self.json_reply({"pagination": {"has_more": False}, "results": []})
        if path == "branches/deferred" and self.server.deferred:
            return self.json_reply({"id": "deferred", "commit_id": "b" * 64})
        if path == "branches/moving":
            self.server.reads += 1
            return self.json_reply({"id": "moving", "commit_id": ("a" if self.server.reads <= 2 else "b") * 64})
        if path == "branches/main":
            commit = self.server.branch
            self.server.branch = "b" * 64
            return self.json_reply({"id": "main", "commit_id": commit})
        if path == "tags/release":
            return self.json_reply({"id": "release", "commit_id": "a" * 64})
        if path == "branches/bad":
            return self.json_reply({"id": "bad", "commit_id": "../main"})
        return self.send_error(404)

    def do_GET(self):
        if self.path.startswith("/api/v1/repositories/"):
            return self.lakefs_get()
        if self.path == prefix + "personal":
            uuid.UUID(self.headers["X-Request-ID"])
            if self.headers.get("Authorization") != "Bearer personal-token":
                return self.send_error(403)
            return self.respond(meta / "refs.metadata.json")
        if self.path == prefix + "policy" and self.headers.get("Authorization") == "Bearer personal-token":
            return self.respond(meta / "table.metadata.json")
        if self.headers.get("Authorization") != "Bearer test-token":
            return self.send_error(401)
        if self.path.startswith(lakekeeper.replace("/catalog/", "/lakekeeper/") +
                                "/namespaces/org%1Fsales/generic-tables/"):
            if self.headers.get("X-Iceberg-Access-Delegation") != "vended-credentials":
                return self.send_error(403)
            name = self.path.rsplit("/", 1)[1]
            path = "s3://vpq-test/warehouse/export"
            config = {"s3.access-key-id": "delegated", "s3.secret-access-key": "secret",
                      "s3.session-token": "temporary"}
            return self.json_reply({
                "table": {"name": name, "format": name, "base-location": path},
                "storage-credentials": [{"prefix": path, "config": config}]})
        if self.path == "/catalog/v1/config?warehouse=project%2Fmy%20warehouse":
            return self.json_reply({"defaults": {"prefix": lakekeeper.split("/")[-1]},
                                    "overrides": {"uri": "https://ignored.invalid/catalog"},
                                    "endpoints": endpoints})
        if self.path == "/catalog/v1/config?warehouse=bad":
            return self.json_reply({"defaults": {"prefix": "../other"}, "overrides": {}})
        if not self.route():
            return
        if self.path == "/iceberg/v1/config":
            return self.json_reply({"defaults": {}, "overrides": {}, "endpoints": endpoints[:2]})
        if self.path == "/iceberg/v1/config?warehouse=reports":
            return self.json_reply({"defaults": {"prefix": "reports"}, "overrides": {},
                                    "endpoints": endpoints[:2]})
        if self.path == "/api/catalog/v1/config?warehouse=team%20sales":
            return self.json_reply({"defaults": {"prefix": "unused"},
                                    "overrides": {"prefix": "team%20sales", "namespace-separator": "%1F"},
                                    "endpoints": endpoints})
        if self.path == "/api/catalog/v1/config?warehouse=invalid":
            return self.json_reply({"overrides": {"prefix": "%2E%2e"}})
        if self.path.startswith(prefix + "vend"):
            if self.headers.get("X-Iceberg-Access-Delegation") != "vended-credentials":
                return self.send_error(400)
            table = "s3://vpq-test/warehouse/example"
            config = {"s3.access-key-id": "delegated", "s3.secret-access-key": "secret",
                      "s3.session-token": "temporary", "s3.endpoint": "https://ignored.invalid"}
            item = {"prefix": table, "config": config}
            reply = {"metadata-location": table + "/metadata/empty.metadata.json"}
            if self.path.endswith("wrong"):
                item["prefix"] += "-other"
            if self.path.endswith("expired"):
                config["s3.session-token-expires-at-ms"] = "1"
            if self.path.endswith("missing"):
                del config["s3.session-token"]
            if self.path.endswith("legacy"):
                reply["config"] = config
            else:
                reply["storage-credentials"] = [item]
            return self.json_reply(reply)
        if self.path == prefix + "versions":
            return self.respond(meta / "refs.metadata.json")
        if self.path == prefix + "restricted":
            return self.respond(self.server.other, **{"read-restrictions": {"unknown": True}})
        if self.path.startswith(prefix + "policy"):
            rules = {"required-row-filter": {
                "type": "and",
                "left": {"type": "lt", "left": {"type": "reference", "id": 9}, "right": 23},
                "right": {"type": "eq", "left": {"type": "reference", "id": 2},
                          "right": {"type": "literal", "value": "row-1"}}},
                "required-column-projections": [{"field-id": 2, "action": "mask-to-fixed-value"},
                                                {"field-id": 6, "action": "replace-with-null"}]}
            if self.path.endswith("none"):
                rules = {"required-row-filter": False}
            if self.path.endswith("duplicate"):
                rules["required-column-projections"].append({"field-id": 2, "action": "replace-with-null"})
            return self.respond(meta / "table.metadata.json", **{"read-restrictions": rules})
        if self.path == prefix + "discovered":
            return self.respond(self.server.discovered)
        if self.path == prefix + "other":
            return self.respond(self.server.other)
        if self.path in (prefix + "write", prefix + "conflict", prefix + "uncertain"):
            return self.respond(self.server.head)
        if self.path != prefix + "events":
            return self.send_error(404)
        # Move the catalog pointer after the first load. One transaction
        # must see a single version even when it executes a prepared plan.
        path = meta / self.server.version
        self.server.version = "latest.metadata.json"
        self.respond(path)

    def lakefs_post(self):
        if self.headers.get("Authorization") != "Bearer lakefs-test":
            return self.send_error(401)
        path = self.path.removeprefix("/api/v1/repositories/vpq-repo/")
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if path == "branches" and body == {"name": "deferred", "source": "main"}:
            if self.server.deferred:
                return self.send_error(409)
            self.server.deferred = True
            self.send_response(201)
            self.end_headers()
            return self.wfile.write(b"b" * 64)
        if path == "branches" and body == {"name": "test", "source": "main"}:
            self.send_response(201)
            self.end_headers()
            return self.wfile.write(b"b" * 64)
        if path == "tags" and body == {"id": "v1", "ref": "test"}:
            return self.json_reply({"id": "v1", "commit_id": "c" * 64}, 201)
        if path == "branches/test/commits" and body == {"message": "stage one"}:
            return self.json_reply({"id": "c" * 64}, 201)
        if path == "refs/test/merge/main" and body == {}:
            return self.json_reply({"reference": "d" * 64})
        if path == "branches/main/revert" and body == {"parent_number": 1, "ref": "v1"}:
            self.send_response(204)
            return self.end_headers()
        if path == "refs/conflict/merge/main":
            return self.send_error(409)
        if path == "refs/uncertain/merge/main":
            return self.send_error(503)
        return self.send_error(400)

    def do_POST(self):
        if self.path == "/token":
            if (self.headers.get_content_type() != "application/x-www-form-urlencoded"
                    or self.headers.get("Authorization") or self.headers.get("Polaris-Realm") != "POLARIS"):
                return self.send_error(400)
            form = parse_qs(self.rfile.read(int(self.headers["Content-Length"])).decode())
            if form.get("client_id") == ["invalid"]:
                return self.json_reply({"token_type": "Bearer", "access_token": "never-print-me", "expires_in": 0})
            if form != {"client_id": ["service+"], "client_secret": ["a&b=c%"], "scope": ["A B"],
                        "grant_type": ["client_credentials"]}:
                return self.send_error(401)
            return self.json_reply({"access_token": "test-token", "token_type": "bearer", "expires_in": 3600})
        if self.path.startswith("/api/v1/repositories/"):
            return self.lakefs_post()
        if self.headers.get("Authorization") != "Bearer test-token":
            return self.send_error(401)
        if self.headers.get_content_type() != "application/json":
            return self.send_error(400)
        if not self.route():
            return
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        batch = self.path == "/v1/warehouse/transactions/commit"
        changes = body["table-changes"] if batch else [body]
        if batch:
            assert len(changes) > 1
        heads = {}
        for change in changes:
            name = change["identifier"]["name"]
            assert batch or self.path == prefix + name
            assert name not in heads
            if name == "conflict":
                return self.send_error(409)
            path = (self.server.other if name == "other" else
                    self.server.discovered if name == "discovered" else self.server.head)
            candidate = self.apply(change, path, name)
            if candidate is None:
                return self.send_error(409)
            heads[name] = candidate
        for name, path in heads.items():
            if name == "other":
                self.server.other = path
            elif name == "discovered":
                self.server.discovered = path
            else:
                self.server.head = path
        if batch:
            self.send_response(200)
            self.end_headers()
        elif self.path == prefix + "uncertain":
            self.send_error(503)  # catalog published, response lost at gateway
        else:
            self.respond(path)

    def apply(self, change, path, name):
        assert change["identifier"] == {"namespace": ["org", "sales"], "name": name}
        table = read_table(path)
        current = table["current-snapshot-id"]
        expected = {"assert-table-uuid": {"uuid": table["table-uuid"]},
                    "assert-ref-snapshot-id": {"ref": "main", "snapshot-id": None if current < 0 else current},
                    "assert-current-schema-id": {"current-schema-id": table["current-schema-id"]},
                    "assert-last-assigned-field-id": {"last-assigned-field-id": table["last-column-id"]},
                    "assert-default-spec-id": {"default-spec-id": table["default-spec-id"]},
                    "assert-last-assigned-partition-id": {"last-assigned-partition-id": table["last-partition-id"]}}
        if {r.pop("type"): r for r in change["requirements"]} != expected:
            return None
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
        path = meta / f"rest-{table['current-snapshot-id']}.gz.metadata.json"
        path.write_bytes(gzip.compress(json.dumps(table).encode()))
        return path


with HTTPServer(("127.0.0.1", 0), Catalog) as server:
    server.reads = 0
    server.deferred = False
    server.branch = "a" * 64
    server.version = "v1.metadata.json"
    server.head = meta / "empty.metadata.json"
    server.discovered = meta / "compressed.metadata.json"
    server.other = meta / "other.metadata.json"
    other = json.loads(server.head.read_text())
    other["table-uuid"] = "809c63c5-9641-48f8-94a7-4e1c2f172f06"
    server.other.write_text(json.dumps(other))
    (root / "rest.url").write_text(f"http://127.0.0.1:{server.server_port}/v1/warehouse")
    server.serve_forever()
