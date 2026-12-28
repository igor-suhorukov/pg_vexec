# SPDX-License-Identifier: Apache-2.0
"""Exercise the installed extension against disposable registries and PostgreSQL."""
import base64
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import zipfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

BINARY = Path(sys.argv[1]).resolve()
PG_CONFIG = shutil.which(sys.argv[2])
PG_BIN = Path(subprocess.check_output([PG_CONFIG, "--bindir"], text=True).strip())
HEADERS = Path(subprocess.check_output([PG_CONFIG, "--includedir-server"], text=True).strip())
VECTOR_HEADER = (HEADERS / "extension/vexec/vexec_vector.h").is_file()
NATIVE = Path(__file__).resolve().parents[3] / "examples/batch_udf/native"
EXAMPLES = Path(__file__).resolve().parents[1] / "examples"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def run(*args, sql=None, error=None, env=None):
    p = subprocess.run(args, text=True, capture_output=True, input=sql, env=env, timeout=90)
    if (error is None and p.returncode) or (error is not None and
                                            (not p.returncode or error not in p.stderr)):
        raise AssertionError(f"{args} {sql or ''} expected {error!r}, got {p.returncode}\n"
                             f"{p.stdout}\n{p.stderr}")
    return p.stdout.strip()


# A wheel with no build system or dependency on PyPI.
def wheel(routes, name, code, requires=""):
    dist = name.replace("-", "_")
    meta = f"{dist}-1.0.dist-info"
    files = {
        f"{dist}.py": code,
        f"{meta}/WHEEL": "Wheel-Version: 1.0\nRoot-Is-Purelib: true\nTag: py3-none-any\n",
        f"{meta}/METADATA": f"Metadata-Version: 2.1\nName: {name}\nVersion: 1.0\n{requires}\n",
    }
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as z:
        record = ""
        for file, data in files.items():
            z.writestr(file, data)
            digest = base64.urlsafe_b64encode(hashlib.sha256(data.encode()).digest()).rstrip(b"=")
            record += f"{file},sha256={digest.decode()},{len(data)}\n"
        z.writestr(f"{meta}/RECORD", record + f"{meta}/RECORD,,\n")
    path = f"/files/{dist}-1.0-py3-none-any.whl"
    routes[path] = ("application/octet-stream", buf.getvalue())
    link = f'<a href="{path}#sha256={sha(buf.getvalue())}">{path.split("/")[-1]}</a>'
    routes[f"/simple/{name}/"] = ("text/html", link.encode())


class Endpoint(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_HEAD(self):
        self.serve(False)

    def do_GET(self):
        self.serve(True)

    def do_POST(self):
        self.serve(True)

    # Real smart HTTP server, isolated from the installer's empty PATH.
    def git_backend(self):
        if self.headers.get("Authorization") not in ("Bearer git-test-token", "Basic dXNlcjpwYXNz"):
            self.send_response(401)
            self.send_header("WWW-Authenticate", 'Basic realm="git"')
            self.end_headers()
            return
        path, _, query = self.path.partition("?")
        if self.headers.get("Transfer-Encoding") == "chunked":
            data = bytearray()
            while size := int(self.rfile.readline(), 16):
                data.extend(self.rfile.read(size))
                self.rfile.readline()
        else:
            data = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        env = dict(os.environ, GIT_PROJECT_ROOT=str(self.server.work), GIT_HTTP_EXPORT_ALL="1",
                   PATH_INFO=path, QUERY_STRING=query, REQUEST_METHOD=self.command,
                   GIT_PROTOCOL=self.headers.get("Git-Protocol", ""),
                   CONTENT_TYPE=self.headers.get("Content-Type", ""), CONTENT_LENGTH=str(len(data)))
        response = subprocess.check_output(["git", "http-backend"], input=data, env=env, timeout=15)
        headers, body = response.split(b"\r\n\r\n", 1)
        self.send_response(200)
        for line in headers.decode().splitlines():
            key, value = line.split(": ", 1)
            self.send_header(key, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def serve(self, send):
        if self.path.startswith("/source/"):
            return self.git_backend()
        if self.path.startswith("/repository/") and self.headers.get("Authorization") != "Bearer local":
            return self.send_error(401)
        if self.path.startswith("/simple/") and self.headers.get("Authorization") != "Basic dXNlcjpwYXNz":
            self.send_response(401)
            self.send_header("WWW-Authenticate", 'Basic realm="index"')
            self.end_headers()
            return
        if self.path not in self.server.routes:
            return self.send_error(404)
        media_type, data = self.server.routes[self.path]
        self.send_response(200)
        self.send_header("Content-Type", media_type)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if send:
            self.wfile.write(data)


def git_packages(work, server, cli, root, env):
    server.work = work
    repo = work / "source"
    repo.mkdir()

    def git(*args):
        return run("git", "-C", repo, "-c", "user.email=test@example.org",
                   "-c", "user.name=Fixture", "-c", "commit.gpgsign=false", *args)

    git("init", "-b", "main")
    body = b"""from git_offset import offset

def score(xs):
    return [x + offset if x is not None else None for x in xs]
"""
    (repo / "src").mkdir()
    (repo / "src/risk.py").write_bytes(body)
    (repo / "src/link.py").symlink_to("risk.py")
    (repo / "plain.py").write_text("def twice(x): return x*2\n")
    (repo / "plus.sql").write_text("SELECT coalesce($1, 0) + 3\n")
    (repo / "plus.plpgsql").write_text(
        "BEGIN RETURN ARRAY(SELECT x + 4 FROM unnest($1) AS t(x)); END;\n")
    (repo / "functions.sql").write_text("""
-- This is one reviewed script. Dollar quotes, comments and bodies can contain ';'.
CREATE OR REPLACE FUNCTION plus_one(x int DEFAULT 1) RETURNS int
  LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE RETURN x + 1;
CREATE FUNCTION plus_one(x bigint) RETURNS bigint
  LANGUAGE sql AS $$ SELECT $1 + 1; $$;
CREATE FUNCTION increment_twice(x int) RETURNS int
  LANGUAGE sql BEGIN ATOMIC SELECT plus_one(plus_one(x)); END;
CREATE FUNCTION "Quoted name"() RETURNS TABLE (s text)
  LANGUAGE sql AS $body$ SELECT 'x;y'::text; $body$;
""")
    (repo / "functions.plpgsql").write_text("""
CREATE FUNCTION named.describe_it(x text) RETURNS text
LANGUAGE plpgsql STABLE CALLED ON NULL INPUT SECURITY INVOKER AS $body$
BEGIN
    IF x IS NULL THEN RETURN 'missing'; END IF;
    RETURN 'value;' || x;
END;
$body$;
""")
    example = json.loads((EXAMPLES / "git-ddl.json").read_text())
    path = example["source"]["path"]
    (repo / path).parent.mkdir()
    shutil.copy(EXAMPLES / path, repo / path)
    deps = b"git-offset>=1,<2\n"
    (repo / "requirements.txt").write_bytes(deps)
    git("add", ".")
    git("commit", "-m", "initial")
    git("tag", "-a", "v1", "-m", "annotated")
    first = git("rev-parse", "HEAD")
    url = f"http://127.0.0.1:{server.server_port}"
    wheel(server.routes, "git-offset", "offset = 8\n")
    token = dict(env, VEXEC_GIT_TOKEN="git-test-token")
    basic = dict(env, VEXEC_GIT_USER="user", VEXEC_GIT_PASSWORD="pass")
    source = {"type": "git", "repository": url + "/source", "revision": "main",
              "path": "src/risk.py", "requirements": "requirements.txt", "index": url + "/simple/"}
    spec = work / "git.json"
    manifest = {"name": "risk", "version": "1.0", "source": source, "functions": [
        {"name": "score", "entry": "risk:score", "mode": "batch", "arguments": ["int4"], "returns": "int4"}
    ]}
    spec.write_text(json.dumps(manifest))
    pin = [*cli, "pin", spec]
    stage = [*cli, "stage", spec, "--root", root]
    run(*stage, env=token, error="Run pin first")
    run(*pin, env=env, error="Git fetch failed")
    pinned = json.loads(run(*pin, env=token))
    assert pinned["source"]["commit"] == first and pinned["source"]["sha256"] == sha(body)
    assert pinned["source"]["requirements_sha256"] == sha(deps)
    assert "git-test-token" not in json.dumps(pinned)

    # A moved branch cannot change the locked source or dependency file.
    (repo / "src/risk.py").write_text("def score(xs): return xs\n")
    (repo / "requirements.txt").write_text("different==1\n")
    git("commit", "-am", "second")
    assert json.loads(run(*pin, env=basic))["source"]["commit"] != first
    spec.write_text(json.dumps(pinned))
    pins = run(*cli, "lock", spec, env=token)
    assert "git-offset==1.0" in pins, pins
    lock = work / "git.lock"
    lock.write_text(pins + "\n")
    run(*stage, env=token, error="require --lock")
    for field in ("sha256", "requirements_sha256", "lock_sha256"):
        bad = dict(pinned, source=dict(pinned["source"], **{field: "0"*64}))
        spec.write_text(json.dumps(bad))
        run(*stage, "--lock", lock, env=token, error="SHA-256 mismatch")
    pinned["source"]["lock_sha256"] = sha(lock.read_bytes())
    spec.write_text(json.dumps(pinned))
    run(*stage, "--lock", lock, env=basic)
    dest = root / "risk/1.0"
    assert (dest / "site/risk.py").read_bytes() == body
    assert not (dest / ".git").exists()
    assert "git-test-token" not in (dest / "receipt.json").read_text()
    assert json.loads((dest / "receipt.json").read_text())["package"]["source"]["lock_sha256"] == sha(lock.read_bytes())

    for name, revision, path in [("plain", "v1", "plain.py"), ("gitsql", first, "plus.sql"),
                                 ("gitpl", "refs/tags/v1", "plus.plpgsql")]:
        src = {"type": "git", "repository": url + "/source", "revision": revision, "path": path}
        func = {"name": "f", "mode": "scalar", "arguments": ["int4"], "returns": "int4"}
        if name == "plain":
            func["entry"] = "plain:twice"
            func.update(volatility="volatile", parallel="unsafe")
        if name == "gitsql":
            func.update(volatility="immutable", strict=False, parallel="safe")
        if name == "gitpl":
            func["mode"] = "batch"
        spec.write_text(json.dumps(dict(manifest, name=name, source=src, functions=[func])))
        pinned = json.loads(run(*pin, env=basic))
        assert pinned["source"]["commit"] == first
        spec.write_text(json.dumps(pinned))
        run(*stage, env=token)
    source["path"] = "src/link.py"
    manifest["functions"][0]["entry"] = "link:score"
    spec.write_text(json.dumps(manifest))
    run(*pin, env=basic, error="regular file")
    for name, path in [("ddl", "functions.sql"), ("named", "functions.plpgsql")]:
        src = {"type": "git", "repository": url + "/source", "revision": first,
               "path": path, "format": "ddl"}
        spec.write_text(json.dumps({"name": name, "version": "1.0", "source": src}))
        pinned = json.loads(run(*pin, env=basic))
        assert "functions" not in pinned
        spec.write_text(json.dumps(pinned))
        run(*stage, env=token)
        assert (root / name / "1.0/functions.sql").read_bytes() == (repo / path).read_bytes()
    example["source"].update(repository=url + "/source", revision=first)
    spec.write_text(json.dumps(example))
    spec.write_text(run(*pin, env=token))
    run(*stage, env=basic)
    direct_git(work, root, cli, token, url + "/source", first, git("rev-parse", "HEAD"))
    print("Authenticated Git pins, moved branch, annotated tag, blob checks and wheel resolution passed")


def direct_git(work, root, cli, token, repository, first, latest):
    path = "udfs/finance.sql"
    link = f"git+{repository}@v1#{path}"
    digest = sha((EXAMPLES / path).read_bytes())
    bad = "0" * 64
    pinned = json.loads(run(*cli, "pin", link, "--expected-sha256", digest, env=token))
    assert (pinned["name"], pinned["version"]) == ("finance", "v1"), pinned
    assert pinned["source"]["commit"] == first and pinned["source"]["sha256"] == digest
    for revision, version in [("refs/tags/v1", "v1"), (first, first), ("main", latest),
                              ("refs/heads/main", latest), ("HEAD", latest)]:
        spec = json.loads(run(*cli, "pin", link.replace("@v1", "@" + revision), env=token))
        assert spec["version"] == version, spec
    run(*cli, "stage", link, "--root", root, "--expected-sha256", bad,
        env=token, error="SHA-256 mismatch")
    assert not (root / "finance/v1").exists()
    directory = run(*cli, "stage", link, "--root", root, env=token)
    assert json.loads((Path(directory) / "receipt.json").read_text())["package"] == pinned
    # A generated lock can be used exactly like an authored CI manifest.
    spec = work / "direct.json"
    pinned["source"]["expected_sha256"] = pinned["source"].pop("sha256")
    spec.write_text(json.dumps(pinned))
    run(*cli, "stage", spec, "--root", work / "ci", env=token)
    assert (work / "ci/finance/v1/functions.sql").read_bytes() == (EXAMPLES / path).read_bytes()

    def query(sql, error=None):
        return run(PG_BIN / "psql", "-XAtq", "-v", "ON_ERROR_STOP=1", "-h", work, "-d", "postgres",
                   sql="SET vexec_udf_registry.loopback_http = on; " + sql, error=error)

    data = work / "online"
    run(PG_BIN / "initdb", "-D", data, "-A", "trust", "--no-locale", "-E", "UTF8", "--no-sync")
    ctl = [PG_BIN / "pg_ctl", "-D", data, "-l", work / "online.log"]
    server_env = {k: v for k, v in os.environ.items() if not k.startswith("VEXEC_GIT_")}
    server_env.update(VEXEC_GIT_TOKEN="git-test-token")
    run(*ctl, "-o", f"-k {work} -c listen_addresses=", "start", env=server_env)
    try:
        query("CREATE EXTENSION vexec_udf_registry VERSION '1.4'; ALTER EXTENSION vexec_udf_registry UPDATE;")
        client = dict(token, PATH=str(PG_BIN), PGHOST=str(work), PGDATABASE="postgres")
        run(*cli, "install", link, "--expected-sha256", bad, env=client, error="SHA-256 mismatch")
        assert run(*cli, "install", link, "--expected-sha256", digest, env=client) == "2"
        assert query("SELECT finance.calculate_tax(1000);") == "200.00"
        assert query("SELECT package_name, package_version, sha256, source->>'commit' "
                     "FROM vexec_udf_registry.packages;") == f"finance|v1|{digest}|{first}"
        query("SELECT vexec_udf_registry.uninstall('finance');")
        query("CREATE ROLE guest; GRANT USAGE ON SCHEMA vexec_udf_registry TO guest; "
              "GRANT EXECUTE ON FUNCTION vexec_udf_registry.install_git(text,text,text) TO guest;")
        query(f"SET ROLE guest; SELECT vexec_udf_registry.install_git('{link}');", "requires superuser")
        query(f"SELECT vexec_udf_registry.install_git('{link}', 'wrong', '{bad}');", "SHA-256 mismatch")
        assert query("SELECT to_regnamespace('wrong') IS NULL;") == "t"
        assert query(f"SELECT vexec_udf_registry.install_git(repository => '{repository}', "
                     f"revision => 'v1', path => '{path}', target_schema => 'from_sql', "
                     f"expected_sha256 => '{digest.upper()}');") == "2"
        assert query("SELECT from_sql.customer_label(NULL);") == "Guest"
        assert query(f"SELECT vexec_udf_registry.install_git('git+{repository}@main#functions.sql');") == "4"
        assert query("SELECT functions.increment_twice(2);") == "4"
        assert query("SELECT callee = 'functions.plus_one(int4)'::regprocedure "
                     "FROM vexec_udf_registry.function_dependencies "
                     "WHERE caller='functions.increment_twice(integer)';") == "t"
        assert query("SELECT package_version FROM vexec_udf_registry.packages "
                     "WHERE target_schema='functions';") == latest
        print("Direct Git pin, stage, CLI and SQL installation, automatic metadata and expected SHA-256 passed")
    finally:
        run(*ctl, "-m", "fast", "stop")


def stage(work, server):
    shutil.copytree(NATIVE, work / "native", ignore=shutil.ignore_patterns("*.so", "*.o", "*.bc"))
    run("make", "-C", work / "native", f"PG_CONFIG={PG_CONFIG}")
    library = (work / "native/vexec_bits.so").read_bytes()
    digest = sha(library)
    addr = f"127.0.0.1:{server.server_port}"
    url = f"http://{addr}"
    media = "application/vnd.oci.image.manifest.v1+json"
    manifest = {"schemaVersion": 2, "mediaType": media,
                "config": {"mediaType": "application/vnd.oci.empty.v1+json",
                           "digest": "sha256:" + sha(b"{}"), "size": 2},
                "layers": [{"mediaType": "application/octet-stream",
                            "digest": "sha256:" + digest, "size": len(library)}]}
    server.routes = {
        "/v2/": ("application/json", b"{}"),
        "/v2/pg/bits/manifests/1.0": (media, json.dumps(manifest).encode()),
        "/v2/pg/bits/blobs/sha256:" + digest: ("application/octet-stream", library),
        "/repository/raw/bits.so": ("application/octet-stream", library),
    }
    wheel(server.routes, "udf-base", "offset = 4\n")
    wheel(server.routes, "udf-demo", """
from udf_base import offset

def scalar(x):
    return x + offset

def batch(xs, ys):
    return [None if x is None or y is None else x + y + offset for x, y in zip(xs, ys)]
""", "Requires-Dist: udf-base>=1,<2\n")

    # Exclude any installed uv and pip. Only the target interpreter is required.
    env = {k: v for k, v in os.environ.items() if not k.startswith(("UV_", "VEXEC_REGISTRY_", "VEXEC_GIT_", "PIP_"))}
    env.update(PATH=str(work), HOME=str(work), UV_CACHE_DIR=str(work / "cache"))
    cli = [BINARY, "--python", sys.executable, "--loopback-http"]
    root = work / "packages"
    spec = work / "package.json"
    cmd = [*cli, "stage", spec, "--root", root]
    bits = {"name": "bits", "version": "1.0",
            "source": {"type": "oci", "reference": f"{addr}/pg/bits:1.0", "sha256": digest},
            "functions": [{"name": "count_bits", "entry": "vector_bit_count", "mode": "vector",
                           "arguments": ["int4"], "returns": "int4"}]}
    if not VECTOR_HEADER:
        # This entry in the example library uses only PostgreSQL headers.
        bits["functions"][0].update(entry="bit_total_step", arguments=["int8", "int4"], returns="int8")
    bits["source"]["sha256"] = "0"*64
    spec.write_text(json.dumps(bits))
    run(*cmd, env=env, error="OCI layer does not match pinned SHA-256")
    assert not list((root / "bits").iterdir())
    bits["source"]["sha256"] = digest
    spec.write_text(json.dumps(bits))
    run(*cmd, env=env)
    run(*cmd, env=env, error="already exists")
    bits["name"] = "raw"
    bits["functions"][0]["mode"] = "scalar"
    bits["source"] = {"type": "nexus_raw", "url": url + "/repository/raw/bits.so", "sha256": "0"*64}
    spec.write_text(json.dumps(bits))
    run(*cmd, env=env, error="401")
    auth = dict(env, VEXEC_REGISTRY_TOKEN="local")
    run(*cmd, env=auth, error="SHA-256 mismatch")
    assert not list((root / "raw").iterdir())
    bits["source"]["sha256"] = digest
    spec.write_text(json.dumps(bits))
    run(*cmd, env=auth)
    assert "local" not in (root / "raw/1.0/receipt.json").read_text()

    spec.write_text(json.dumps({
        "name": "udf-demo", "version": "1.0",
        "source": {"type": "pip", "index": url + "/simple/"},
        "functions": [
            {"name": "plus", "mode": "scalar", "arguments": ["int4"],
             "returns": "int4", "entry": "udf_demo:scalar"},
            {"name": "add", "mode": "batch", "arguments": ["int4", "int4"],
             "returns": "int4", "entry": "udf_demo:batch"},
        ]}))
    env.update(UV_INDEX_VEXEC_USERNAME="user", UV_INDEX_VEXEC_PASSWORD="pass")
    pins = run(*cli, "lock", spec, env=env)
    assert "udf-base==1.0" in pins and "udf-demo==1.0" in pins, pins
    lock = work / "lock.txt"
    lock.write_text(re.sub("sha256:[0-9a-f]{64}", "sha256:" + "0"*64, pins, count=1))
    run(*cmd, "--lock", lock, env=env, error="Hash mismatch")
    assert not list((root / "udf-demo").iterdir())
    lock.write_text(pins + "\n")
    run(*cmd, "--lock", lock, env=env)
    assert (root / "udf-demo/1.0/site/udf_base.py").is_file()
    print("OCI, Nexus Raw and embedded uv with transitive wheels passed")
    git_packages(work, server, cli, root, env)


def ddl_scripts(work, stock, install):
    directory = work / "packages/ddl/1.0"
    file = directory / "functions.sql"
    receipt = directory / "receipt.json"
    original = file.read_bytes()
    metadata = receipt.read_text()
    file.write_bytes(b"SELECT 1")
    stock(install("ddl", "ddl"), "Git DDL SHA-256 mismatch")
    first = "CREATE FUNCTION one() RETURNS int LANGUAGE sql RETURN 1;"
    for script, expected in [
        ("-- no functions", "empty Git DDL"),
        (first + " DROP SCHEMA public CASCADE;", "only CREATE FUNCTION"),
        ("CREATE PROCEDURE p() LANGUAGE sql AS 'SELECT 1';", "only CREATE FUNCTION"),
        ("CREATE FUNCTION public.other() RETURNS int LANGUAGE sql RETURN 1;", "package schema"),
        ("CREATE FUNCTION f() RETURNS int LANGUAGE C AS 'library';", "LANGUAGE SQL"),
        ("CREATE FUNCTION f() RETURNS int LANGUAGE sql SECURITY DEFINER RETURN 1;", "SECURITY DEFINER"),
        (first + first.replace("CREATE", "CREATE OR REPLACE"), "already exists"),
    ]:
        file.write_text(script)
        edited = json.loads(metadata)
        edited["package"]["source"]["sha256"] = edited["sha256"] = sha(file.read_bytes())
        receipt.write_text(json.dumps(edited))
        stock(install("ddl", "ddl"), expected)
        assert stock("SELECT to_regnamespace('ddl') IS NULL AND to_regnamespace('public') IS NOT NULL;") == "t"
    file.write_bytes(original)
    receipt.write_text(metadata)
    assert stock(install("ddl", "ddl")) == "4"
    assert stock(install("named", "named")) == "1"
    assert stock('SELECT ddl.plus_one(), ddl.plus_one(4::bigint), ddl.increment_twice(5), '
                 's FROM ddl."Quoted name"();') == "2|5|7|x;y"
    assert stock("SELECT named.describe_it(NULL), named.describe_it('abc');") == "missing|value;abc"
    assert stock("SELECT provolatile, proisstrict, proparallel FROM pg_proc "
                 "WHERE oid='ddl.plus_one(integer)'::regprocedure;") == "i|t|s"
    stock("SET ROLE client; SELECT ddl.plus_one(2);", "permission denied")
    stock("GRANT USAGE ON SCHEMA ddl TO client;")
    stock("SET ROLE client; SELECT ddl.plus_one(2);", "permission denied")
    print("Verified complete Git SQL and PL/pgSQL scripts, signature tracking and DDL restrictions")


def database(work):
    def query(statement, error=None, db="postgres"):
        return run(PG_BIN / "psql", "-XAtq", "-v", "ON_ERROR_STOP=1", "-h", work,
                   "-d", db, sql=statement, error=error)

    def install(package, schema):
        return f"SELECT vexec_udf_registry.install('{work}/packages/{package}/1.0', '{schema}');"

    run(PG_BIN / "initdb", "-D", work / "data", "-A", "trust", "--no-locale", "-E", "UTF8", "--no-sync")
    pg_ctl = [PG_BIN / "pg_ctl", "-D", work / "data", "-l", work / "server.log"]
    opts = f"-k {work} -c listen_addresses="
    run(*pg_ctl, "-o", opts, "start")
    try:
        query("CREATE DATABASE standalone; CREATE ROLE client;")

        def stock(statement, error=None):
            return query(statement, error, db="standalone")

        # A newer receipt must never silently lose its attributes on an older server.
        query("CREATE EXTENSION vexec_udf_registry VERSION '1.2';")
        query(install("gitsql", "gitsql"), "invalid registry receipt")
        query("ALTER EXTENSION vexec_udf_registry UPDATE TO '1.3';")
        assert query(install("gitsql", "gitsql")) == "1"
        finance = f"SELECT vexec_udf_registry.install('{work}/packages/finance/2.0', 'finance_v2');"
        query(finance, "invalid registry receipt")
        query("ALTER EXTENSION vexec_udf_registry UPDATE;")
        assert query("SELECT gitsql.f(NULL);") == "3"
        assert query(finance) == "2"
        assert query("SELECT finance_v2.calculate_tax(1000), finance_v2.customer_label(NULL);") == "200.00|Guest"
        query("SELECT vexec_udf_registry.uninstall('finance_v2');"
              "SELECT vexec_udf_registry.uninstall('gitsql'); DROP EXTENSION vexec_udf_registry;")
        stock("CREATE EXTENSION vexec_udf_registry;")
        assert stock("SHOW shared_preload_libraries;") == ""
        assert stock("SELECT count(*) FROM pg_extension WHERE extname='vexec';") == "0"
        ddl_scripts(work, stock, install)
        assert stock(install("gitsql", "gitsql")) == "1"
        assert stock(install("gitpl", "gitpl")) == "1"
        assert stock(install("bits", "bits")) == "1"
        assert stock(install("raw", "raw")) == "1"
        attrs = ("SELECT provolatile, proisstrict, proparallel FROM pg_proc "
                 "WHERE oid='{}'::regproc;")
        assert stock(attrs.format("gitsql.f")) == "i|f|s"
        assert stock("SELECT gitsql.f(NULL);") == "3"
        assert stock(attrs.format("raw.count_bits")) == "s|t|r"
        receipt = work / "packages/gitsql/1.0/receipt.json"
        original_receipt = receipt.read_text()
        for field, value, error in [("parallel", "safe; SELECT 1", "invalid volatility"),
                                    ("strict", "false", "invalid scalar function attribute type")]:
            edited = json.loads(original_receipt)
            edited["package"]["functions"][0][field] = value
            receipt.write_text(json.dumps(edited))
            stock(install("gitsql", "bad_attrs"), error)
            assert stock("SELECT to_regnamespace('bad_attrs') IS NULL;") == "t"
        receipt.write_text(original_receipt)
        args = "7" if VECTOR_HEADER else "0, 7"
        assert stock(f"SELECT bits.count_bits({args}), raw.count_bits({args});") == "3|3"
        assert stock("SELECT prosupport::oid FROM pg_proc WHERE oid='bits.count_bits'::regproc;") == "0"
        assert stock("SELECT vexec_udf_registry.batch_value('[0:0]={42}'::int[]);") == "42"
        for value in ("ARRAY[]::int[]", "ARRAY[1,2]", "ARRAY[[1]]"):
            stock(f"SELECT vexec_udf_registry.batch_value({value});", "one-dimensional array")
        stock("GRANT USAGE ON SCHEMA gitpl, bits TO client;"
              "GRANT EXECUTE ON ALL FUNCTIONS IN SCHEMA gitpl, bits TO client;"
              "CREATE VIEW dependent AS SELECT gitpl.f(42) AS x;")
        assert stock("SET ROLE client; SELECT gitpl.f(6), gitpl.f(NULL) IS NULL;") == "10|t"
        stock("GRANT USAGE ON SCHEMA vexec_udf_registry TO client;"
              "GRANT EXECUTE ON FUNCTION vexec_udf_registry.enable_vexec(text) TO client;")
        stock("SET ROLE client; SELECT vexec_udf_registry.enable_vexec('bits');", "requires superuser")
        assert stock("SELECT gitsql.f(3), x FROM dependent;") == "6|46"
        assert stock("SELECT vexec_udf_registry.enable_vexec('bits');") == "0"
        stock("CREATE SCHEMA vexec; CREATE FUNCTION vexec.batch_value(anyarray) "
              "RETURNS anyelement LANGUAGE SQL AS 'SELECT $1[1]';")
        assert stock("SELECT vexec_udf_registry.enable_vexec('gitpl');") == "0"
        stock("DROP SCHEMA vexec CASCADE;")
        available = stock("SELECT name FROM pg_available_extensions;").splitlines()
        if "plpython3u" in available:
            stock("CREATE EXTENSION plpython3u;")
            assert stock(install("udf-demo", "py")) == "2"
            assert stock(install("risk", "risk")) == "1"
            assert stock("SELECT py.plus(1), py.add(2,3), risk.score(4);") == "5|9|12"
        dump = run(PG_BIN / "pg_dump", "-h", work, "-d", "standalone")
        query("CREATE DATABASE copy;")
        query(dump, db="copy")
        assert query("SELECT ddl.increment_twice(4), named.describe_it(NULL);", db="copy") == "6|missing"
        query("SELECT vexec_udf_registry.uninstall('ddl'); SELECT vexec_udf_registry.uninstall('named');",
              db="copy")
        assert query("SELECT to_regnamespace('ddl') IS NULL;", db="copy") == "t"
        assert query("SELECT gitsql.f(1), gitpl.f(2);", db="copy") == "4|6"
        assert query("SELECT count(*) FROM vexec_udf_registry.packages WHERE pending_vexec <> '{}';",
                     db="copy") == ("4" if "plpython3u" in available else "2")
        query("DROP VIEW dependent; SELECT vexec_udf_registry.uninstall('gitpl');", db="copy")
        print("Standalone PostgreSQL scalar, singleton batch, native fallback and dump/restore passed")
        if "vexec" not in available or not VECTOR_HEADER:
            print("Skipping acceleration tests without vexec and its vector headers")
            return

        # Add pg_vexec to a running installation. Preserve existing dependencies and grants.
        ids = "SELECT 'bits.count_bits'::regproc::oid, 'gitpl.f'::regproc::oid;"
        original = stock(ids)
        run(*pg_ctl, "-m", "fast", "-o", opts + " -c shared_preload_libraries=vexec", "restart")
        stock("CREATE EXTENSION vexec;")
        for schema in ("bits", "gitpl"):
            assert stock(f"SELECT vexec_udf_registry.enable_vexec('{schema}');") == "1"
            assert stock(f"SELECT vexec_udf_registry.enable_vexec('{schema}');") == "0"
        assert stock(ids) == original
        assert stock("SELECT * FROM dependent;") == "46"
        assert stock("SET ROLE client; SELECT bits.count_bits(7), gitpl.f(2);") == "3|6"
        stock("CREATE TABLE samples AS SELECT generate_series(1,5000) AS i; ANALYZE samples;")
        for function, key in [("bits.count_bits(i)", "Vector"), ("gitpl.f(i)", "Batch")]:
            plan = json.loads(stock("SET vexec.mode=force; EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) "
                                    f"SELECT {function} FROM samples;"))[0]["Plan"]
            assert plan.get(key + " UDF Rows", 0) > 4000, plan
        stock("DROP EXTENSION vexec;", "depend")
        stock("DROP VIEW dependent; SELECT vexec_udf_registry.uninstall('gitpl');"
              "SELECT vexec_udf_registry.uninstall('bits'); DROP EXTENSION vexec;")
        assert stock("SELECT gitsql.f(3), raw.count_bits(7);") == "6|3"
        print("In-place vexec activation, vector and batch execution and dependency removal passed")
        if "plpython3u" not in available:
            print("Skipping combined Python and vexec suite without PL/Python")
            return

        # The restored database includes a package with both scalar and batch entries.
        query("CREATE EXTENSION vexec;", db="copy")
        assert query("SELECT target_schema, vexec_udf_registry.enable_vexec(target_schema) "
                     "FROM vexec_udf_registry.packages WHERE pending_vexec <> '{}' ORDER BY 1;",
                     db="copy") == "bits|1\npy|1\nrisk|1"
        assert query("SELECT py.plus(1), py.add(2,3), risk.score(4);", db="copy") == "5|9|12"

        # Reproduce the original hard dependency through the old control file.
        # Subsequent psql sessions see the current installation again.
        legacy = work / "extension"
        legacy.mkdir()
        for version in ("1.0", "1.0--1.1"):
            shutil.copy(Path(__file__).resolve().parents[1] / f"vexec_udf_registry--{version}.sql", legacy)
        (legacy / "vexec_udf_registry.control").write_text(
            "default_version = '1.1'\nrequires = 'vexec'\nschema = vexec_udf_registry\n")
        query(f"SET extension_control_path='{work}:$system'; CREATE EXTENSION vexec_udf_registry "
              "VERSION '1.0' CASCADE; CREATE ROLE caller;")
        assert query(install("raw", "raw")) == "1"
        query(f"SET extension_control_path='{work}:$system'; ALTER EXTENSION vexec_udf_registry UPDATE;")
        query("DROP EXTENSION vexec;", "vexec_udf_registry depends on extension vexec")
        query("ALTER EXTENSION vexec_udf_registry UPDATE;")
        query("DROP EXTENSION vexec;")
        assert query("SELECT raw.count_bits(7);") == "3"
        query("CREATE EXTENSION vexec;")
        assert query(install("gitsql", "gitsql")) == "1"
        assert query(install("gitpl", "gitpl")) == "1"
        assert query("SELECT gitsql.f(12), gitpl.f(12);") == "15|16"
        query(install("risk", "risk"), "plpython3u")
        query(install("udf-demo", "py"), "plpython3u")
        query("CREATE EXTENSION plpython3u;")
        query("SET ROLE caller; " + install("bits", "bits"), "permission denied")
        query("GRANT USAGE ON SCHEMA vexec_udf_registry TO caller;"
              "GRANT EXECUTE ON FUNCTION vexec_udf_registry.install(text,text) TO caller;")
        query("SET ROLE caller; " + install("bits", "bits"), "requires superuser")
        query("BEGIN; " + install("bits", "bits") + " ROLLBACK;")
        assert query("SELECT count(*) FROM vexec_udf_registry.packages;") == "3"
        assert query(install("bits", "bits")) == "1"
        query(install("bits", "duplicate"), "duplicate key")
        assert query("SELECT to_regnamespace('duplicate') IS NULL;") == "t"
        assert query(install("risk", "risk")) == "1"
        assert query(install("plain", "plain")) == "1"
        assert query(attrs.format("plain.f")) == "v|t|u"
        assert query("SELECT plain.f(12), risk.score(1);") == "24|9"
        assert query("SELECT count(*) FROM vexec_udf_registry.packages "
                     "WHERE source->>'type' = 'git' AND length(source->>'commit') = 40;") == "4"
        assert query(install("udf-demo", "py")) == "2"
        query("""DO $py$
import types, sys
other = types.ModuleType("udf_base")
other.__file__ = "/other/udf_base.py"
sys.modules["udf_base"] = other
$py$ LANGUAGE plpython3u;
SELECT py.plus(0);""", "Conflicting Python module")
        query("SET ROLE caller; SELECT py.plus(1);", "permission denied")
        query("GRANT USAGE ON SCHEMA py, bits, raw, risk, gitpl TO caller;"
              "GRANT EXECUTE ON ALL FUNCTIONS IN SCHEMA py, bits, raw, risk, gitpl TO caller;")
        query("CREATE TABLE samples AS SELECT nullif(i%50,0) AS i FROM generate_series(1,5000) g(i);"
              "GRANT SELECT ON samples TO caller; ANALYZE samples;")
        for mode in ("off", "force"):
            for layout in ("arrow", "postgres"):
                setup = f"SET ROLE caller; SET vexec.mode={mode}; SET vexec.batch_format={layout};"
                assert query(setup + """
                    SELECT count(*) FROM samples WHERE
                        bits.count_bits(i) IS DISTINCT FROM bit_count(i::bit(32)) OR
                        raw.count_bits(i) IS DISTINCT FROM bit_count(i::bit(32)) OR
                        py.plus(i) IS DISTINCT FROM i+4 OR
                        gitpl.f(i) IS DISTINCT FROM i+4 OR
                        risk.score(i) IS DISTINCT FROM i+8 OR
                        py.add(i,2) IS DISTINCT FROM i+6;
                """) == "0"
                if mode == "force":
                    for function, key in [("bits.count_bits(i)", "Vector"), ("py.add(i,2)", "Batch"),
                                          ("risk.score(i)", "Batch"), ("gitpl.f(i)", "Batch")]:
                        plan = json.loads(query(setup + "EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) "
                                                f"SELECT {function} FROM samples;"))[0]["Plan"]
                        assert plan.get(key + " UDF Rows", 0) > 4000, plan
                        assert 0 < plan[key + " UDF Calls"] < 100, plan
        dump = run(PG_BIN / "pg_dump", "-h", work, "-d", "postgres")
        query("CREATE DATABASE restored;")
        query(dump, db="restored")
        assert query("SELECT count(*) FROM vexec_udf_registry.packages;", db="restored") == "7"
        assert query("SELECT gitsql.f(1), gitpl.f(1), risk.score(1);", db="restored") == "4|5|9"
        assert query("SELECT bits.count_bits(3), py.add(1, 2);", db="restored") == "2|7"
        query("SELECT vexec_udf_registry.uninstall('py');", db="restored")
        query("CREATE VIEW dependent AS SELECT py.add(1, 2);")
        query("SELECT vexec_udf_registry.uninstall('py');", "depend")
        assert query("SELECT * FROM dependent;") == "7"
        query("DROP VIEW dependent;")
        for schema in ("bits", "raw", "py", "risk", "plain", "gitsql", "gitpl"):
            query(f"SELECT vexec_udf_registry.uninstall('{schema}');")
        assert query("SELECT count(*) FROM vexec_udf_registry.packages;") == "0"
        (work / "packages/raw/1.0/udf.so").write_bytes(b"changed")
        query(install("raw", "raw"), "SHA-256 mismatch")
        (work / "packages/risk/1.0/requirements.txt").write_text("changed")
        query(install("risk", "risk"), "Git wheel lock SHA-256 mismatch")
        (work / "packages/plain/1.0/site/plain.py").write_text("changed")
        query(install("plain", "plain"), "SHA-256 mismatch")
        (work / "packages/gitsql/1.0/body.sql").write_text("SELECT 0")
        query(install("gitsql", "gitsql"), "SHA-256 mismatch")
        print("PostgreSQL scalar, vector and batch execution, ACLs, dependencies and integrity passed")
    finally:
        run(*pg_ctl, "-m", "fast", "stop")


with tempfile.TemporaryDirectory(prefix="udf-registry-") as tmp:
    work = Path(tmp)
    with ThreadingHTTPServer(("127.0.0.1", 0), Endpoint) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            stage(work, server)
        finally:
            server.shutdown()
    # Registration and execution must work offline.
    database(work)
