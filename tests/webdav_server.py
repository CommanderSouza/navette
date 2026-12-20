#!/usr/bin/env python3
"""A small WebDAV server for testing Navette by hand, standard library only.

    python3 tests/webdav_server.py ROOT [PORT] [PREFIX]

Serves ROOT at http://127.0.0.1:PORT/PREFIX/ with PROPFIND (Depth 0 and 1), GET, PUT (with
If-Match and If-None-Match), DELETE (with If-Match) and MKCOL. Folder ETags are computed from
everything inside them, the way Nextcloud's change whenever anything below changes, so the
listing cache can be tested too. No authentication: any user and password are accepted.
"""
import hashlib
import os
import shutil
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import quote, unquote
from xml.sax.saxutils import escape

ROOT = os.path.abspath(sys.argv[1])
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 18780
PREFIX = "/" + (sys.argv[3].strip("/") + "/" if len(sys.argv) > 3 and sys.argv[3].strip("/") else "")


def file_etag(path):
    stat = os.stat(path)
    return hashlib.sha1(f"{stat.st_size}-{stat.st_mtime_ns}".encode()).hexdigest()[:16]


def folder_etag(path):
    digest = hashlib.sha1()
    for base, folders, files in os.walk(path):
        folders.sort()
        for name in sorted(files):
            full = os.path.join(base, name)
            digest.update(os.path.relpath(full, path).encode() + file_etag(full).encode())
    return digest.hexdigest()[:16]


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def local(self):
        path = unquote(self.path.split("?")[0])
        if not path.startswith(PREFIX):
            return None
        relative = path[len(PREFIX):].strip("/")
        return os.path.join(ROOT, relative) if relative else ROOT

    def reply(self, code, body=b"", headers=None):
        self.send_response(code)
        for key, value in (headers or {}).items():
            self.send_header(key, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body and self.command != "HEAD":
            self.wfile.write(body)

    def body(self):
        length = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(length) if length else b""

    def entry(self, path):
        relative = os.path.relpath(path, ROOT)
        href = PREFIX + ("" if relative == "." else quote(relative))
        if os.path.isdir(path):
            href += "" if href.endswith("/") else "/"
            props = f"<d:resourcetype><d:collection/></d:resourcetype><d:getetag>\"{folder_etag(path)}\"</d:getetag>"
        else:
            props = (f"<d:resourcetype/><d:getetag>\"{file_etag(path)}\"</d:getetag>"
                     f"<d:getcontentlength>{os.path.getsize(path)}</d:getcontentlength>")
        return (f"<d:response><d:href>{escape(href)}</d:href><d:propstat><d:prop>{props}</d:prop>"
                f"<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>")

    def do_PROPFIND(self):
        self.body()
        path = self.local()
        if path is None or not os.path.exists(path):
            return self.reply(404)
        entries = [self.entry(path)]
        if os.path.isdir(path) and self.headers.get("Depth", "1") != "0":
            entries += [self.entry(os.path.join(path, name)) for name in sorted(os.listdir(path))]
        xml = '<?xml version="1.0"?><d:multistatus xmlns:d="DAV:">' + "".join(entries) + "</d:multistatus>"
        self.reply(207, xml.encode(), {"Content-Type": "application/xml; charset=utf-8"})

    def do_GET(self):
        path = self.local()
        if path is None or not os.path.isfile(path):
            return self.reply(404)
        size = os.path.getsize(path)
        self.send_response(200)
        self.send_header("Content-Length", str(size))
        self.send_header("ETag", f"\"{file_etag(path)}\"")
        self.end_headers()
        with open(path, "rb") as source:
            shutil.copyfileobj(source, self.wfile, 1 << 20)

    def do_PUT(self):
        path = self.local()
        if path is None:
            return self.reply(404)
        if not os.path.isdir(os.path.dirname(path)):
            self.body()
            return self.reply(409)
        exists = os.path.isfile(path)
        match = self.headers.get("If-Match")
        if (self.headers.get("If-None-Match") == "*" and exists) or (
                match and (not exists or match.strip('"') != file_etag(path))):
            self.body()
            return self.reply(412)
        remaining = int(self.headers.get("Content-Length") or 0)
        partial = path + ".uploading"
        with open(partial, "wb") as target:
            while remaining > 0:
                chunk = self.rfile.read(min(remaining, 1 << 20))
                if not chunk:
                    break
                target.write(chunk)
                remaining -= len(chunk)
        os.replace(partial, path)
        self.reply(204 if exists else 201, b"", {"ETag": f"\"{file_etag(path)}\""})

    def do_DELETE(self):
        path = self.local()
        if path is None or not os.path.exists(path):
            return self.reply(404)
        match = self.headers.get("If-Match")
        if match and match.strip('"') != (folder_etag(path) if os.path.isdir(path) else file_etag(path)):
            return self.reply(412)
        shutil.rmtree(path) if os.path.isdir(path) else os.remove(path)
        self.reply(204)

    def do_MKCOL(self):
        path = self.local()
        if path is None or os.path.exists(path):
            return self.reply(405)
        os.makedirs(path)
        self.reply(201)


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
