# SPDX-License-Identifier: Apache-2.0
"""Disposable OIDC discovery and JWKS on the isolated catalog test loopback."""
import base64
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import time

from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import padding, rsa


def encode(data):
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()


issuer = "http://127.0.0.1:9350"
key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
n = key.public_key().public_numbers().n
header = {"alg": "RS256", "kid": "test"}
jwks = {"keys": [{**header, "use": "sig", "kty": "RSA", "n": encode(n.to_bytes(256, "big")), "e": "AQAB"}]}
os.umask(0o077)
for subject in ("owner", "reader"):
    now = int(time.time())
    claims = {"iss": issuer, "sub": subject, "aud": "lakekeeper", "name": subject,
              "preferred_username": subject, "iat": now, "exp": now + 900}
    data = ".".join(encode(json.dumps(x).encode()) for x in (header, claims))
    signature = key.sign(data.encode(), padding.PKCS1v15(), hashes.SHA256())
    Path(f"/tmp/{subject}.jwt").write_text(data + "." + encode(signature))


class Issuer(BaseHTTPRequestHandler):
    def do_GET(self):
        doc = {"issuer": issuer, "jwks_uri": issuer + "/keys", "token_endpoint": issuer + "/token",
               "authorization_endpoint": issuer + "/auth", "response_types_supported": ["code"],
               "subject_types_supported": ["public"], "id_token_signing_alg_values_supported": ["RS256"]}
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(json.dumps(jwks if self.path == "/keys" else doc).encode())


HTTPServer(("127.0.0.1", 9350), Issuer).serve_forever()
