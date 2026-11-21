#!/usr/bin/env python3
"""Stand-in for Metered's TURN REST API, for shim/test/inet.sh.

    metered_mock.py PORT SECRET LOG

POST /api/v1/turn/credential?secretKey=SECRET  makes login N (u<N>/p<N>, key k<N>)
GET  /api/v1/turn/credentials?apiKey=k<N>      its ICE server list
Each creation is logged to LOG as "made u<N> expiry <seconds>".
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.parse import parse_qs, urlparse

PORT, SECRET, LOG = int(sys.argv[1]), sys.argv[2], sys.argv[3]
made = []


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def answer(self, code, body):
        data = json.dumps(body).encode()
        self.send_response(code)
        self.send_header("content-type", "application/json")
        self.send_header("content-length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        url = urlparse(self.path)
        q = parse_qs(url.query)
        body = json.loads(self.rfile.read(int(self.headers.get("content-length", 0))) or b"{}")
        if url.path != "/api/v1/turn/credential" or q.get("secretKey") != [SECRET]:
            return self.answer(401, {"message": "bad secret"})
        n = len(made) + 1
        made.append(n)
        with open(LOG, "a") as f:
            f.write(f"made u{n} expiry {body.get('expiryInSeconds')}\n")
        self.answer(200, {"username": f"u{n}", "password": f"p{n}", "apiKey": f"k{n}",
                          "expiryInSeconds": body.get("expiryInSeconds"), "label": body.get("label")})

    def do_GET(self):
        url = urlparse(self.path)
        key = parse_qs(url.query).get("apiKey", [""])[0]
        if url.path != "/api/v1/turn/credentials" or not key.startswith("k") or int(key[1:] or 0) not in made:
            return self.answer(401, {"error": "Invalid API Key"})
        n = key[1:]
        self.answer(200, [{"urls": "stun:relay.test:80"},
                          {"urls": "turn:relay.test:80", "username": f"u{n}", "credential": f"p{n}"},
                          {"urls": "turn:relay.test:443?transport=tcp", "username": f"u{n}", "credential": f"p{n}"}])


HTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
