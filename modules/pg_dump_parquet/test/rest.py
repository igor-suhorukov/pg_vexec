# SPDX-License-Identifier: Apache-2.0
"""Loopback Iceberg REST endpoints backed by real SQLite catalog commits."""
from contextlib import contextmanager
import logging
from threading import Thread

from flask import Flask, request
from pyiceberg.catalog.rest import CommitTableRequest, CreateTableRequest, TableResponse
from pyiceberg.catalog.sql import SqlCatalog
from werkzeug.serving import make_server


@contextmanager
def catalog_server(root):
    logging.getLogger("werkzeug").setLevel(logging.ERROR)
    cat = SqlCatalog("test", uri=f"sqlite:///{root}/catalog.db", warehouse=(root / "warehouse").as_uri())
    app = Flask(__name__)
    staged = {}

    @app.before_request
    def authenticate():
        assert request.headers["Authorization"] == "Bearer test-credential"
        assert "vended-credentials" in request.headers["X-Iceberg-Access-Delegation"]

    @app.get("/catalog/v1/config")
    def config():
        assert request.args["warehouse"] == "project/analytics"
        return {"defaults": {}, "overrides": {"prefix": "warehouse-id"}}

    @app.post("/catalog/v1/warehouse-id/namespaces")
    def namespace():
        cat.create_namespace_if_not_exists(tuple(request.json["namespace"]))
        return request.json

    def response(table):
        return TableResponse(metadata=table.metadata, metadata_location=table.metadata_location).model_dump_json()

    @app.post("/catalog/v1/warehouse-id/namespaces/<ns>/tables")
    def stage(ns):
        data = CreateTableRequest.model_validate({"location": None, **request.json})
        assert data.stage_create and not data.location
        identifier = (ns, data.name)
        staged[identifier] = cat._create_staged_table(
            identifier, schema=data.table_schema, partition_spec=data.partition_spec,
            sort_order=data.write_order, properties=data.properties)
        return response(staged[identifier])

    @app.route("/catalog/v1/warehouse-id/namespaces/<ns>/tables/<name>", methods=["GET", "POST"])
    def table(ns, name):
        identifier = (ns, name)
        if request.method == "GET":
            return response(cat.load_table(identifier))
        data = CommitTableRequest.model_validate_json(request.data)
        current = staged.pop(identifier, None) or cat.load_table(identifier)
        return response(cat.commit_table(current, data.requirements, data.updates))

    server = make_server("127.0.0.1", 0, app)
    thread = Thread(target=server.serve_forever)
    thread.start()
    try:
        yield f"http://127.0.0.1:{server.server_port}/catalog", cat
    finally:
        server.shutdown()
        thread.join()
        server.server_close()
        cat.close()
