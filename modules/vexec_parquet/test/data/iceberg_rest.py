# SPDX-License-Identifier: Apache-2.0
"""Loopback LoadTable fixture, following pg_lake's prefix and auth tests."""
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
from pathlib import Path
import sys

root = Path(sys.argv[1]).resolve()


class Catalog(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.headers.get("Authorization") != "Bearer test-token":
            return self.send_error(401)
        if self.path != "/v1/warehouse/namespaces/org%1Fsales/tables/events":
            return self.send_error(404)
        # Move the catalog pointer after the first load. One transaction
        # must see a single version even when it executes a prepared plan.
        path = root / "iceberg/metadata" / self.server.version
        self.server.version = "v2.metadata.json"
        body = json.dumps({"metadata-location": path.as_uri(),
                           "metadata": json.loads(path.read_bytes())}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


with HTTPServer(("127.0.0.1", 0), Catalog) as server:
    server.version = "v1.metadata.json"
    (root / "rest.url").write_text(f"http://127.0.0.1:{server.server_port}/v1/warehouse")
    server.serve_forever()
