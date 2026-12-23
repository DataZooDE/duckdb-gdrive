#!/usr/bin/env python3
"""A TLS connection that breaks must not end the DuckDB process. Offline, Linux.

OpenSSL writes without MSG_NOSIGNAL (the request, close_notify), so writing to a connection that is gone raises
SIGPIPE, which the DuckDB CLI does not ignore: it ends without a word. That is every token request and every request
of the Drive and Sheets data path, including the connection kept open for the next request.

The peer here only breaks connections, or lets the query be stopped while it waits; it stands for no Drive behaviour and
nothing about Drive is asserted. A stock
DuckDB CLI loads the shipped extension. An LD_PRELOAD resolver shim sends every *.googleapis.com name to a loopback
port and refuses every other name and every non-loopback address, so nothing can leave the machine. Certificates, keys
and credentials are made up for the run. After each case the CLI must answer the next statement.

    scripts/test_broken_tls.py [extension path [duckdb CLI]]

Needs python3, openssl, a C compiler and a stock `duckdb` of the extension's version.
"""
import json
import os
import re
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
HOSTS = ["www.googleapis.com", "sheets.googleapis.com", "oauth2.googleapis.com", "sts.googleapis.com",
         "iamcredentials.googleapis.com"]

SHIM = r"""
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

/* Test-only resolver: *.googleapis.com -> 127.0.0.1, and there port 443 -> GDRIVE_TLS_TEST_PORT; every other name
   fails, and so does connect() to anything but loopback. */
int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
	static int (*real)(const char *, const char *, const struct addrinfo *, struct addrinfo **);
	if (!real) real = dlsym(RTLD_NEXT, "getaddrinfo");
	const char *port = getenv("GDRIVE_TLS_TEST_PORT");
	const char *suffix = ".googleapis.com";
	struct addrinfo h;
	memset(&h, 0, sizeof h);
	if (hints) h = *hints;
	if (node && port && strlen(node) > strlen(suffix) && strcmp(node + strlen(node) - strlen(suffix), suffix) == 0) {
		h.ai_family = AF_INET;
		h.ai_flags |= AI_NUMERICHOST | AI_NUMERICSERV;
		return real("127.0.0.1", port, &h, res);
	}
	h.ai_flags |= AI_NUMERICHOST;
	return real(node, service, &h, res);
}

int connect(int fd, const struct sockaddr *addr, socklen_t len) {
	static int (*real)(int, const struct sockaddr *, socklen_t);
	if (!real) real = dlsym(RTLD_NEXT, "connect");
	const char *port = getenv("GDRIVE_TLS_TEST_PORT");
	if (addr && addr->sa_family == AF_INET) {
		struct sockaddr_in in = *(const struct sockaddr_in *)addr;
		if ((ntohl(in.sin_addr.s_addr) >> 24) != 127) { errno = ECONNREFUSED; return -1; }
		if (port && ntohs(in.sin_port) == 443) in.sin_port = htons(atoi(port));
		return real(fd, (const struct sockaddr *)&in, sizeof in);
	} else if (addr && addr->sa_family == AF_INET6) {
		const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)addr;
		if (!IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr)) { errno = ECONNREFUSED; return -1; }
	}
	return real(fd, addr, len);
}
"""


def openssl(*args):
    subprocess.run(["openssl", *args], check=True, capture_output=True)


def make_files(tmp):
    """A throw-away certificate for the Google host names, a key for the made-up service account, the shim."""
    cert, key = os.path.join(tmp, "cert.pem"), os.path.join(tmp, "key.pem")
    openssl("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=gdrive test (throw-away)",
            "-addext", "subjectAltName=" + ",".join("DNS:" + h for h in HOSTS), "-keyout", key, "-out", cert)
    account_key = os.path.join(tmp, "account.pem")
    openssl("genrsa", "-out", account_key, "2048")
    src, shim = os.path.join(tmp, "shim.c"), os.path.join(tmp, "shim.so")
    with open(src, "w") as f:
        f.write(SHIM)
    subprocess.run([shutil.which("cc") or "gcc", "-shared", "-fPIC", "-O1", "-o", shim, src, "-ldl"], check=True)

    def write(name, doc):
        path = os.path.join(tmp, name)
        with open(path, "w") as f:
            json.dump(doc, f)
        return path

    with open(account_key) as f:
        account = write("sa.json", {"type": "service_account", "client_email": "x@invented.invalid",
                                    "private_key_id": "k", "private_key": f.read()})
    user = write("user.json", {"type": "authorized_user", "client_id": "invented", "client_secret": "invented",
                               "refresh_token": "invented", "quota_project_id": "invented"})
    subject = write("subject.txt", "invented")
    federated = write("federated.json", {
        "type": "external_account", "audience": "//invented", "subject_token_type": "urn:ietf:params:oauth:token-type:jwt",
        "token_url": "https://sts.googleapis.com/v1/token", "credential_source": {"file": subject},
        "service_account_impersonation_url":
            "https://iamcredentials.googleapis.com/v1/projects/-/serviceAccounts/x@invented.invalid:generateAccessToken"})
    return {"cert": cert, "key": key, "shim": shim, "account": account, "user": user, "federated": federated}


class Peer:
    """Takes TLS connections and then breaks them as `kind` says:
    reset   reads the request, resets the connection while the client waits for the answer;
    early   resets right after the handshake;
    kept    answers "not found" on a connection it says it keeps, then resets it;
    second  answers the first request (a token), resets on the next connection's request;
    a function of the request line and the headers (the body is headers[""]): returns (status, headers, document or
            bytes) to answer, "reset", "silent" to say nothing until the client goes, or "cut" to break off within
            an answer that says 200."""

    def __init__(self, files, kind):
        self.kind = kind
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.context.load_cert_chain(files["cert"], files["key"])
        self.handshakes = 0
        self.requests = []
        self.seen = []  # (request line, headers with lower-case names)
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            try:
                raw, _ = self.listener.accept()
            except OSError:
                return
            threading.Thread(target=self._serve, args=(raw,), daemon=True).start()

    @staticmethod
    def _reset(tls):
        tls.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        tls.close()

    @staticmethod
    def _read_request(tls):
        data = b""
        while b"\r\n\r\n" not in data:
            chunk = tls.recv(65536)
            if not chunk:
                return data, b""
            data += chunk
        head, _, body = data.partition(b"\r\n\r\n")
        length = 0
        for line in head.split(b"\r\n"):
            if line.lower().startswith(b"content-length:"):
                length = int(line.split(b":")[1])
        while len(body) < length:
            chunk = tls.recv(65536)
            if not chunk:
                break
            body += chunk
        return head, body

    @staticmethod
    def _answer(tls, status, doc):
        body = json.dumps(doc).encode()
        tls.sendall(b"HTTP/1.1 %s\r\nContent-Type: application/json\r\nConnection: keep-alive\r\n"
                    b"Content-Length: %d\r\n\r\n" % (status, len(body)) + body)

    def _follow(self, tls):
        while True:
            head, sent = self._read_request(tls)
            lines = head.decode(errors="replace").split("\r\n")
            if not lines[0]:
                return
            headers = {k.lower(): v.strip() for k, _, v in (line.partition(":") for line in lines[1:])}
            headers[""] = sent
            self.requests.append(lines[0])
            self.seen.append((lines[0], headers))
            what = self.kind(lines[0], headers)
            if what == "reset":
                self._reset(tls)
                return
            if what == "silent":
                tls.recv(1)
                return
            if what == "cut":
                tls.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 500\r\n\r\n{"id":')
                return
            status, extra, doc = what
            body = doc if isinstance(doc, bytes) else json.dumps(doc).encode()
            tls.sendall(b"".join([f"HTTP/1.1 {status}\r\nContent-Length: {len(body)}\r\n".encode(),
                                  *(f"{k}: {v}\r\n".encode() for k, v in extra.items()), b"\r\n", body]))

    def _serve(self, raw):
        try:
            tls = self.context.wrap_socket(raw, server_side=True)
            self.handshakes += 1
            if self.kind == "early":
                self._reset(tls)
                return
            if callable(self.kind):
                self._follow(tls)
                return
            request, _ = self._read_request(tls)
            self.requests.append(request.split(b"\r\n")[0].decode(errors="replace"))
            if self.kind == "kept":
                self._answer(tls, b"404 Not Found", {"error": {"code": 404, "message": "File not found",
                                                               "errors": [{"reason": "notFound"}]}})
            elif self.kind == "second" and len(self.requests) == 1:
                self._answer(tls, b"200 OK", {"access_token": "invented", "expires_in": 3600})
            time.sleep(0.2)
            self._reset(tls)
        except OSError:
            pass

    def close(self):
        self.listener.close()


failures = []


def check(name, cond, detail=""):
    print(("PASS " if cond else "FAIL ") + name + ("" if cond else f": {detail}"), flush=True)
    if not cond:
        failures.append(name)


def run_case(tools, name, kind, secret, statements, expect, env_extra=None, reached=True, interrupt_after=None,
             interrupt_at=None, never=()):
    """The statements against a connection that breaks, then SELECT 'still here'. Returns the peer and the seconds.
    `reached`: must the server be reached (None: either way)? `interrupt_after`: Ctrl-C that many seconds after the
    first request; `interrupt_at`: when the first request arrives whose line it is true for, which is then answered a
    moment later. The CLI then ends, so the last statement is not expected. `never`: must not be in the output."""
    cli, ext, files, tmp = tools
    peer = Peer(files, kind)
    env = {"PATH": os.environ.get("PATH", "/usr/bin"), "HOME": tmp, "LD_PRELOAD": files["shim"],
           "GDRIVE_TLS_TEST_PORT": str(peer.port), "SSL_CERT_FILE": files["cert"],
           "DATAZOO_DISABLE_TELEMETRY": "1", "DUCKDB_AGENT_MODE": "0", **(env_extra or {})}
    sql = "\n".join([f"LOAD '{ext}';", f"CREATE TEMPORARY SECRET g (TYPE gdrive{secret});", *statements,
                     "SELECT 'still here';", ""])
    started = time.monotonic()
    if interrupt_at is not None:
        def stopping(line, headers):
            nonlocal started
            if not stopping.done and interrupt_at(line):
                stopping.done = True
                started = time.monotonic()
                p.send_signal(signal.SIGINT)
                time.sleep(0.5)
            return kind(line, headers)
        stopping.done = False
        peer.kind = stopping
    p = subprocess.Popen([cli, "-unsigned", "-no-init", "-csv"], stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env, cwd=tmp)
    if interrupt_after is not None:
        def interrupt():
            while not peer.requests and p.poll() is None:
                time.sleep(0.05)
            time.sleep(interrupt_after)
            nonlocal started
            started = time.monotonic()
            p.send_signal(signal.SIGINT)
        threading.Thread(target=interrupt, daemon=True).start()
    try:
        p.stdout_text, p.stderr_text = p.communicate(sql, timeout=120)
    except subprocess.TimeoutExpired:
        p.kill()
        p.communicate()
        check(f"{name}: DuckDB ends", False, "still running after 120 s")
        return peer, 120
    finally:
        peer.close()
    took = time.monotonic() - started
    text = p.stdout_text + p.stderr_text
    died = signal.Signals(-p.returncode).name if p.returncode < 0 else ""
    check(f"{name}: DuckDB is not ended by a signal", not died, f"killed by {died}; output: {text[-300:]!r}")
    if died:
        return peer, took
    if reached is not None:
        check(f"{name}: the server was {'' if reached else 'not '}reached", (peer.handshakes > 0) == reached, text[-500:])
    if interrupt_after is None and interrupt_at is None:
        check(f"{name}: the next statement is answered", "still here" in p.stdout_text, text[-500:])
    for fragment in expect:
        check(f"{name}: the output says {fragment!r}", fragment in text, text[-800:])
    for fragment in never:
        check(f"{name}: the output does not say {fragment!r}", fragment not in text, text[-800:])
    return peer, took


# Replies invented to get as far as the request that breaks. They prove nothing about Google.
ID = "invented0000000000000000000000000"
SESSION = "https://www.googleapis.com/upload/drive/v3/files?uploadType=resumable&upload_id=invented"


def until(breaks, how="reset"):
    """Answers what leads there, then breaks every request for which `breaks(line, headers)` is true."""
    def follow(line, headers):
        method, target = line.split(" ")[:2]
        if breaks(line, headers):
            return how
        if "/files/generateIds" in target:
            return "200 OK", {}, {"ids": [ID]}
        if "uploadType=resumable" in target and "upload_id" not in target:
            return "200 OK", {"Location": SESSION}, {}
        if method == "PUT":
            last = headers["content-range"].split(" ")[1].split("/")[0].split("-")[1]
            return "308 Resume Incomplete", {"Range": f"bytes=0-{last}"}, {}
        if method == "DELETE":
            return "204 No Content", {}, {}
        if target.startswith("/v4/spreadsheets/"):
            return "200 OK", {}, {"sheets": [{"properties": {
                "sheetId": 0, "title": "Tab", "gridProperties": {"rowCount": 100, "columnCount": 26}}}]}
        if target.startswith(f"/drive/v3/files/{ID}"):
            return "404 Not Found", {}, {"error": {"code": 404, "errors": [{"reason": "notFound"}]}}
        if target.startswith("/drive/v3/files?"):
            return "200 OK", {}, {"files": []}
        return "200 OK", {}, {"id": "abc", "name": "abc", "mimeType": "application/vnd.google-apps.spreadsheet"}
    return follow


class Remembers:
    """until(), but what was created is there afterwards and what was trashed is not: enough for a COPY to go on, and to
    count what it leaves behind."""

    def __init__(self, breaks=lambda *_: False, how="reset"):
        self.breaks, self.how = breaks, how
        self.other = until(lambda *_: False)
        self.files = {}  # id: name, None once trashed
        self.parents = {}
        self.ids = 0
        self.open = None  # of the upload session: id, name

    def add(self, name):
        self.ids += 1
        self.files[f"invented{self.ids:025d}"] = name
        self.parents[f"invented{self.ids:025d}"] = "root"

    def named(self, name):
        return sum(n == name for n in self.files.values())

    def like(self, pattern):
        return sorted(n for n in self.files.values() if n and re.fullmatch(pattern, n))

    def _meta(self, key):
        folder = "." not in self.files[key]
        return "200 OK", {}, {"id": key, "name": self.files[key], "headRevisionId": "1", "size": "1",
                              "mimeType": "application/vnd.google-apps.folder" if folder else "text/csv"}

    def __call__(self, line, headers):
        method, target = line.split(" ")[:2]
        path, _, query = target.partition("?")
        query = dict(urllib.parse.parse_qsl(query))
        body = headers[""]
        part = lambda key: (re.search(b'"%s":"([^"]*)"' % key, body[:2000]) or [b"", b""])[1].decode()
        parent = (re.search(rb'"parents":\["([^"]*)"', body[:2000]) or [b"", b"root"])[1].decode()
        last = headers.get("content-range", "/*").rpartition("/")[2] != "*"
        if method == "PUT" and last and self.open:
            self.files[self.open[0]] = self.open[1]
        elif query.get("uploadType") == "resumable" and "upload_id" not in query:
            self.open = part(b"id"), part(b"name")
            self.parents[self.open[0]] = parent
        elif method == "POST" and path.endswith("/drive/v3/files"):
            self.files[part(b"id")] = part(b"name")
            self.parents[part(b"id")] = parent
        key = path.rpartition("/")[2]
        if method == "PATCH" and key in self.files:
            self.files[key] = None if b'"trashed":true' in body else part(b"name") or self.files[key]
            self.parents[key] = query.get("addParents", self.parents[key])
        if self.breaks(line, headers):
            return self.how
        if path.endswith("/generateIds"):
            self.ids += int(query["count"])
            return "200 OK", {}, {"ids": [f"invented{self.ids - i:025d}" for i in range(int(query["count"]))]}
        if method == "PUT" and last and self.open:
            return self._meta(self.open[0])
        if method == "POST" and path.endswith("/drive/v3/files") and "upload_id" not in query and \
                query.get("uploadType") != "resumable":
            return self._meta(part(b"id"))
        if method == "GET" and path == "/drive/v3/files":
            name = re.search(r"name='([^']*)'", query["q"])
            within = re.search(r"'([^']*)' in parents", query["q"])
            return "200 OK", {}, {"files": [self._meta(k)[2] for k, n in self.files.items()
                                            if n and (not within or self.parents[k] == within[1]) and
                                            (not name or n == name[1])]}
        if self.files.get(key):
            return self._meta(key)
        if key == "root":
            return "200 OK", {}, {"id": key, "name": key, "mimeType": "application/vnd.google-apps.folder"}
        return self.other(line, headers)


def writes(tools, token):
    """What is sent again after a break, and what is not."""
    def count(peer, part):
        return sum(part in line for line in peer.requests)

    # a small file is one request and carries a reserved id, so it may be repeated
    name = "small upload: reset while the answer is awaited"
    peer, _ = run_case(tools, name, until(lambda line, _: "uploadType=multipart" in line), token,
                       ["COPY (SELECT 1) TO 'gdrive://x.csv';"], ["Nothing was written: the reserved id is unused"])
    # 5 attempts; a kept connection that turns out to be gone is replaced at once and not counted
    check(f"{name}: sent 5 or 6 times", count(peer, "uploadType=multipart") in (5, 6), str(peer.requests))

    # a chunk that broke is never sent again blindly: the session is asked first
    name = "large upload: reset while a chunk is sent"
    big = ["SET gdrive_upload_chunk_bytes = 262144;",
           "COPY (SELECT repeat('x', 1000) FROM range(2000)) TO 'gdrive://x.csv' (HEADER false);"]
    peer, _ = run_case(tools, name, until(lambda line, _: line.startswith("PUT")), token, big, ["Error"])
    puts = [h for line, h in peer.seen if line.startswith("PUT")]
    ranges = [h["content-range"] for h in puts]
    check(f"{name}: the chunk once, then questions", len(ranges) > 1 and ranges[0] == "bytes 0-262143/*" and
          set(ranges[1:]) == {"bytes */*"}, str(ranges))
    check(f"{name}: no login on the session", not any("authorization" in h for h in puts), str(puts)[:300])
    check(f"{name}: the session is cancelled", count(peer, "DELETE") == 1, str(peer.requests)[-600:])

    # rows that may have been appended are not appended again
    name = "Sheets append: reset while the answer is awaited"
    peer, _ = run_case(tools, name, until(lambda line, _: ":append" in line), token,
                       ["COPY (SELECT 1 a) TO 'gdrive://id:abc' (FORMAT sheet_range, RANGE 'Tab!A1', APPEND, "
                        "HEADER false);"], ["NOT retried automatically"])
    check(f"{name}: sent once", count(peer, ":append") == 1, str(peer.requests))

    # Ctrl-C during an upload leaves no session behind
    name = "large upload: Ctrl-C between two chunks"
    slow = ["SET threads = 1;", "SET gdrive_upload_chunk_bytes = 262144;",
            "COPY (SELECT repeat('x', 1000) FROM range(300000)) TO 'gdrive://x.csv' (HEADER false);"]
    peer, _ = run_case(tools, name, until(lambda *_: False), token, slow, [], interrupt_after=1)
    check(f"{name}: the session is cancelled", count(peer, "DELETE") == 1, str(peer.requests)[-600:])


def after_the_stop(tools, token):
    """A query that failed or was interrupted: DuckDB marks it as stopped, and what is needed to leave things in order
    goes out all the same."""
    many = ("COPY (SELECT md5(range::VARCHAR) a, CASE WHEN range = {} THEN error('boom') ELSE 1 END b "
            "FROM range(1200000)) TO 'gdrive://d' (FORMAT csv, FILE_SIZE_BYTES '1MB');")
    one = "SET threads = 1;"
    upload = lambda line: "uploadType=multipart" in line
    old = subprocess.run([tools[0], "--version"], capture_output=True, text=True).stdout.startswith("v1.")
    count = lambda peer, part: sum(part in line for line in peer.requests)

    # DuckDB 1.5 does not remove these
    for name, row, at in [] if old else [("a COPY into several files that fails", 1100000, None),
                                         ("a COPY into several files that is interrupted", -1, upload)]:
        kept = Remembers()
        peer, _ = run_case(tools, name, kept, token, [one, many.format(row)], [] if at else ["boom"], interrupt_at=at)
        check(f"{name}: its files are removed", count(peer, "uploadType=multipart") > (0 if at else 1) and
              not kept.like("data_.*"), f"{count(peer, 'uploadType=multipart')} sent, left: {kept.like('data_.*')}")

    renames = lambda line: line.startswith("PATCH") and "addParents" in line
    for name, sql in [("Ctrl-C while move_file replaces a file", "SELECT move_file('gdrive://a.csv', 'gdrive://b.csv');"),
                      ("Ctrl-C while COPY replaces a file", "COPY (SELECT 1) TO 'gdrive://b.csv';")]:
        for how in ["200 OK", "503 Service Unavailable"]:
            kept = Remembers()
            kept.add("a.csv")
            kept.add("b.csv")
            answered = []

            def once(line, headers, kept=kept, answered=answered, how=how):
                answer = kept(line, headers)
                if renames(line) and not answered and how != "200 OK":
                    answered.append(line)
                    return how, {}, {}
                return answer
            run_case(tools, f"{name}, answer {how[:3]}", once, token, [one, sql], [], interrupt_at=renames)
            check(f"{name}, answer {how[:3]}: one file has the name", kept.named("b.csv") == 1, str(kept.files))

    # a removal that the user asked for stops with the query
    name = "Ctrl-C while many files are removed"
    kept = Remembers()
    for i in range(20):
        kept.add(f"{i}.csv")
    run_case(tools, name, kept, token, [one, "SELECT count(remove_file('gdrive://' || i || '.csv')) FROM range(20) t(i);"],
             [], interrupt_at=lambda line: line.startswith("PATCH"))
    check(f"{name}: it stops", len(kept.like(".*csv")) >= 18, str(kept.like(".*csv")))

    # rows that are in the Sheet are there, and appending them again would double them
    def sheet(line, headers):
        if sheet.slow and sheet.slow in line:
            sheet.slow = None
            time.sleep(1.5)
        if ":append" in line:
            sheet.rows += len(json.loads(headers[""])["values"])
            return "200 OK", {}, {"updates": {"updatedRange": f"Tab!A1:B{sheet.rows}"}}
        return other(line, headers)
    other = until(lambda *_: False)
    sheet.rows, sheet.slow = 0, None
    limit = "SET max_execution_time = 1000;"  # a statement that runs out of time shows its error, Ctrl-C ends the CLI
    wide = "COPY (SELECT repeat('x', 30000) a FROM range(400)) TO 'gdrive://id:abc' (FORMAT sheet_range, RANGE 'Tab!A1'"
    for what, mode, at in [] if old else [("append", ", APPEND", ":append"), ("write", "", ":batchUpdate")]:  # 1.5 has no limit
        sheet.slow = at
        name = f"time-out between two parts of a Sheets {what}"
        peer, _ = run_case(tools, name, sheet, token, [limit, wide + mode + ", HEADER false);"],
                           ["was partially written", "of 400 rows landed", "maximum execution time"], never=[": 0 of 400"])
        check(f"{name}: one part was sent", count(peer, at) == 1, str(peer.requests))
    name = "Ctrl-C between two parts of a Sheets append"
    peer, _ = run_case(tools, name, sheet, token, [wide + ", APPEND, HEADER false);"], [],
                       interrupt_at=lambda line: ":append" in line)
    check(f"{name}: one part was sent", count(peer, ":append") == 1, str(peer.requests))
    name = "Ctrl-C while dates are appended"
    peer, _ = run_case(tools, name, sheet, token,
                       ["COPY (SELECT DATE '2026-01-01' a) TO 'gdrive://id:abc' (FORMAT sheet_range, RANGE 'Tab!A1', "
                        "APPEND, HEADER false);"], [], interrupt_at=lambda line: ":append" in line)
    check(f"{name}: they are shown as dates", count(peer, ":batchUpdate") == 1, str(peer.requests))

    # the site's pause is for work, not for the cancel that ends it
    name = "Ctrl-C while a chunk waits for a limit" # nothing is published, so nothing has to be removed

    def limited(line, headers):
        if line.startswith("PUT"):
            return "429 Too Many Requests", {"Retry-After": "30"}, {}
        return other(line, headers)
    peer, took = run_case(tools, name, limited, token,
                          [one, "SET gdrive_upload_chunk_bytes = 262144;",
                           "COPY (SELECT repeat('x', 1000) FROM range(2000)) TO 'gdrive://x.csv' (HEADER false);"], [],
                          interrupt_at=lambda line: line.startswith("PUT"))
    check(f"{name}: the session is cancelled at once", count(peer, "DELETE") == 1 and took < 4,
          f"{took:.1f} s, {peer.requests}")


def cut_answers(tools, token):
    """An answer that breaks off says nothing, whatever status it began with."""
    big = ["SET gdrive_upload_chunk_bytes = 262144;",
           "COPY (SELECT repeat('x', 1000) FROM range(300)) TO 'gdrive://x.csv' (HEADER false);"]
    kept = Remembers(lambda line, headers: line.startswith("PUT") and not headers["content-range"].endswith("/*"), "cut")
    name = "large upload: every answer to the last chunk is cut off"
    run_case(tools, name, kept, token, big, [], never=["Error"])
    check(f"{name}: one file", kept.named("x.csv") == 1, str(kept.files))


def tokens(tools, files, tmp):
    read = "SELECT * FROM read_text('gdrive://{}');"
    secret = ", PROVIDER service_account, KEY_FILE '{}'"

    def key_file(name, **change):
        with open(files["account"]) as f:
            doc = {**json.load(f), **change}
        with open(os.path.join(tmp, name), "w") as f:
            json.dump(doc, f)
        return f.name

    # one login has to wait, another has not
    asked = []

    def first_waits(line, headers):
        if line.startswith("POST /token"):
            asked.append(line)
            if len(asked) == 1:
                return "429 Too Many Requests", {"Retry-After": "50"}, {}
            return "200 OK", {}, {"access_token": "invented", "expires_in": 3600, "token_type": "Bearer"}
        return "404 Not Found", {}, {"error": {"code": 404, "errors": [{"reason": "notFound"}]}}
    other = key_file("second.json", client_email="y@invented.invalid")
    name = "a token limit of one login"
    _, took = run_case(tools, name, first_waits, secret.format(files["account"]) + ", SCOPE 'gdrive://a'",
                       [f"CREATE TEMPORARY SECRET h (TYPE gdrive{secret.format(other)}, SCOPE 'gdrive://b');",
                        read.format("a/x"), read.format("b/x")], ["returned HTTP 429"])
    check(f"{name}: does not hold back another", len(asked) == 2 and took < 15, f"{len(asked)} asked, {took:.1f} s")

    # a login goes to the address it was made for, and only there
    name = "a token endpoint that redirects"
    peer, _ = run_case(tools, name, lambda *_: ("302 Found", {"Location": "https://sts.googleapis.com/token"}, {}),
                       secret.format(files["account"]), [read.format("a")], ["returned HTTP 302"])
    check(f"{name}: is not followed", len(peer.requests) == 1, str(peer.requests))
    run_case(tools, "a token endpoint without TLS", "reset",
             secret.format(key_file("plain.json", token_uri="http://oauth2.googleapis.com/token")), [read.format("a")],
             ["https"], reached=False)


def log(tools, files):
    """The HTTP log has the requests, and nothing that lets a reader of it in."""
    kept = Remembers()

    def follow(line, headers):
        if line.startswith("POST /token"):
            return "200 OK", {}, {"access_token": "secret-access", "expires_in": 3600, "token_type": "Bearer"}
        return kept(line, headers)
    name = "the HTTP log"
    peer, _ = run_case(tools, name, follow, f", PROVIDER service_account, KEY_FILE '{files['account']}'",
                       ["CALL enable_logging('HTTP', storage = 'memory');", "SET gdrive_upload_chunk_bytes = 262144;",
                        "COPY (SELECT repeat('x', 1000) FROM range(300)) TO 'gdrive://x.csv' (HEADER false);",
                        ".mode line", "SELECT message FROM duckdb_logs;"],
                       ["upload_id=redacted"],
                       never=["secret-access", "upload_id=invented", "PRIVATE KEY", "assertion=ey", "Bearer"])
    check(f"{name}: there was a login to hide", any("authorization" in h for _, h in peer.seen))


def prepared(tools, token):
    """enable_external_access is switched off after PREPARE. What was read then may be shown, but nothing is sent."""
    kept = Remembers()
    kept.add("x.csv")
    for call in ["search_gdrive('x')", "gdrive_drives()", "read_gdrive_files('gdrive://*.csv')",
                 "gdrive_permissions('gdrive://x.csv')", "gdrive_versions('gdrive://x.csv')", "gdrive_changes('gdrive://x.csv')",
                 "read_sheet_range('gdrive://id:abc', 'Tab!A1:B2')", "read_text('gdrive://x.csv')"]:
        sent = []
        for run in [[], [f"EXECUTE q;"]]:
            peer, _ = run_case(tools, f"prepared before the switch: {call}{', executed' if run else ''}", kept, token,
                               [f"PREPARE q AS SELECT * FROM {call};", "SET enable_external_access = false;", *run], [])
            sent.append(len(peer.requests))
        check(f"prepared before the switch: {call} sends nothing more", sent[0] == sent[1], str(sent))


def attached(tools, token):
    """A database file on Drive is read by every connection. The one that attached it can fail, or go on to something
    else, without the others noticing. Two connections need DuckDB's test program, from the build of the extension."""
    cli, ext, files, tmp = tools
    program = os.path.join(os.path.dirname(ext), "../../test/unittest")
    if not os.path.exists(program):
        print(f"SKIP attached database: no {program}")
        return
    made = os.path.join(tmp, "made.duckdb")
    subprocess.run([cli, "-no-init", made, "CREATE TABLE t AS SELECT range i, md5(range::VARCHAR) s FROM range(200000);"],
                   check=True, capture_output=True, env={"HOME": tmp, "PATH": os.environ.get("PATH", "/usr/bin")})
    with open(made, "rb") as f:
        data = f.read()

    def follow(line, headers):
        if "alt=media" in line:
            first, last = (int(x) for x in headers["range"][6:].split("-"))
            piece = data[first:last + 1]
            return "206 Partial Content", {"Content-Range": f"bytes {first}-{first + len(piece) - 1}/{len(data)}"}, piece
        if ".wal" in line:
            return "404 Not Found", {}, {"error": {"code": 404, "errors": [{"reason": "notFound"}]}}
        return "200 OK", {}, {"id": "abc", "name": "a.duckdb", "mimeType": "application/octet-stream",
                              "size": str(len(data)), "headRevisionId": "1"}
    os.makedirs(os.path.join(tmp, "test/sql"))
    with open(os.path.join(tmp, "test/sql/attached.test"), "w") as f:
        f.write(f"""# name: test/sql/attached.test
# group: [sql]

require gdrive

statement ok one
CREATE TEMPORARY SECRET g (TYPE gdrive{token});

statement ok one
SET GLOBAL gdrive_block_size_bytes = 0;

statement ok one
SET GLOBAL enable_external_file_cache = false;

statement ok one
ATTACH 'gdrive://id:abc' AS z (READ_ONLY);

statement ok one
CALL enable_logging('HTTP', storage = 'memory');

statement error one
SELECT count(*) FROM range(10000000000) t(i) WHERE hash(i) = 1 OR (i = 500000 AND error('boom') IS NULL);
----
boom

query I two
SELECT sum(length(s)) FROM z.t;
----
6400000

query I two
SELECT count(*) > 0 FROM duckdb_logs WHERE type = 'HTTP';
----
true
""")
    peer = Peer(files, follow)
    env = {"PATH": os.environ.get("PATH", "/usr/bin"), "HOME": tmp, "LD_PRELOAD": files["shim"],
           "GDRIVE_TLS_TEST_PORT": str(peer.port), "SSL_CERT_FILE": files["cert"], "DATAZOO_DISABLE_TELEMETRY": "1"}
    done = subprocess.run([program, "--test-dir", tmp, "test/sql/attached.test"], capture_output=True, text=True, env=env,
                          timeout=120)
    peer.close()
    out = done.stdout + done.stderr
    check("attached database: a failed statement of one connection does not stop another",
          done.returncode == 0 and "All tests passed" in out, out[-1500:])


def ends_at_once(tools, token, files, account, adc):
    """What must not wait for, or not even reach, a server that says nothing."""
    read = "SELECT * FROM read_text('gdrive://id:abc');"
    silent = until(lambda *_: True, "silent")
    name = "Ctrl-C while the answer is awaited"
    _, took = run_case(tools, name, silent, token, [read], [], interrupt_after=0.5)
    check(f"{name}: at once", took < 3, f"{took:.1f} s")
    name = "Ctrl-C while a token is awaited"
    _, took = run_case(tools, name, silent, account, [read], [], interrupt_after=0.5)
    check(f"{name}: at once", took < 3, f"{took:.1f} s")

    # the token cannot be sent, so there is no answer to wait for
    name = "a token pasted with its line end"
    peer, took = run_case(tools, name, silent, token.replace("'invented'", "'invented\n'"), [read],
                          ["Invalid Input Error", "line break"], reached=None)
    check(f"{name}: at once", took < 3 and not peer.requests, f"{took:.1f} s, {peer.requests}")

    # not a broken connection but one that must not be used: trying again cannot help
    name = "a certificate that nobody trusts"
    _, took = run_case(tools, name, silent, token, [read], ["the certificate of www.googleapis.com is not trusted"],
                       {"SSL_CERT_FILE": "/etc/ssl/certs/ca-certificates.crt"})
    check(f"{name}: one try", took < 3, f"{took:.1f} s")


def external_access(tools, token, account):
    """enable_external_access = false: DuckDB's own rule, before anything is sent."""
    off = "SET enable_external_access = false;"
    for call in ["search_gdrive('x')", "gdrive_drives()", "read_gdrive_files('gdrive://a/*')",
                 "gdrive_permissions('gdrive://a')", "gdrive_versions('gdrive://a')", "gdrive_changes('gdrive://a')",
                 "read_sheet_range('gdrive://id:abc', 'Tab!A1:B2')", "read_text('gdrive://id:abc')"]:
        run_case(tools, f"no external access: {call}", "reset", account, [off, f"SELECT * FROM {call};"],
                 ["Permission Error", "enable_external_access" if call.startswith(("search", "gdrive_drives")) else
                  "disabled by configuration"], reached=False)
    run_case(tools, "no external access: COPY to a Sheet", "reset", account,
             [off, "COPY (SELECT 1 a) TO 'gdrive://id:abc' (FORMAT sheet_range, RANGE 'Tab!A1');"],
             ["Permission Error"], reached=False)
    allowed = "SET allowed_directories = ['gdrive://a/'];"
    for call in ["read_text('gdrive://a/x.txt')", "read_sheet_range('gdrive://a/x', 'Tab!A1:B2')",
                 "gdrive_versions('gdrive://a/x')"]:
        run_case(tools, f"an allowed directory: {call}", "reset", account, [allowed, off, f"SELECT * FROM {call};"], [])
    run_case(tools, "beside the allowed directory", "reset", account,
             [allowed, off, "SELECT * FROM gdrive_versions('gdrive://b/x');"], ["Permission Error"], reached=False)



def sign_in(tools):
    """PROVIDER authorization_code with a made-up browser that agrees at once. The refresh token must reach the secret:
    the second statement asks for no second consent.

    With ThreadSanitizer, set TSAN_OPTIONS=detect_deadlocks=0: the allocator of DuckDB takes more than 128 locks at a
    fork, which its deadlock detector cannot count (DuckDB without this extension ends in the same way)."""
    cli, ext, files, tmp = tools
    folder = os.path.join(tmp, "browser")
    os.mkdir(folder)
    with open(os.path.join(folder, "xdg-open"), "w") as f:
        f.write(f"""#!{sys.executable}
import os, sys, urllib.parse, urllib.request
query = dict(urllib.parse.parse_qsl(urllib.parse.urlsplit(sys.argv[1]).query))
with open({os.path.join(tmp, 'asked')!r}, "a") as f:
    f.write(sys.argv[1] + "\\n")
if os.fork():  # like the real one, it returns while the browser runs
    sys.exit(0)
back = urllib.parse.urlsplit(query["redirect_uri"])
address = f"http://127.0.0.1:{{back.port}}/?" + urllib.parse.urlencode({{"code": "invented", "state": query["state"]}})
urllib.request.urlopen(urllib.request.Request(address, headers={{"Host": back.netloc}})).read()
""")
    os.chmod(os.path.join(folder, "xdg-open"), 0o755)

    def answer(line, _):
        if line.startswith("POST /token"):
            return "200 OK", {}, {"access_token": "invented", "refresh_token": "invented", "expires_in": 3600,
                                  "token_type": "Bearer"}
        return "404 Not Found", {}, {"error": {"code": 404, "errors": [{"reason": "notFound"}]}}
    with socket.create_server(("127.0.0.1", 0)) as free:
        port = free.getsockname()[1]
    read = "SELECT * FROM read_text('gdrive://id:abc');"
    name = "sign-in in the browser"
    secret = f", PROVIDER authorization_code, CLIENT_ID 'invented', CLIENT_SECRET 'invented', REDIRECT_PORT '{port}'"
    peer, _ = run_case(tools, name, answer, secret, [read, read], [],
                       {"PATH": folder, "DISPLAY": ":invented", "SSH_CONNECTION": ""})
    with open(os.path.join(tmp, "asked")) as f:
        asked = f.read().splitlines()
    check(f"{name}: one consent", len(asked) == 1, str(asked))
    check(f"{name}: PKCE and offline access", all(p in asked[0] for p in (
        "code_challenge_method=S256", "access_type=offline", "prompt=consent")), asked[0])
    check(f"{name}: one token request", sum("POST /token" in r for r in peer.requests) == 1, str(peer.requests))


def main():
    ext = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        ROOT, "build/release/extension/gdrive/gdrive.duckdb_extension")
    cli = sys.argv[2] if len(sys.argv) > 2 else shutil.which("duckdb")
    if not sys.platform.startswith("linux"):
        print("SKIP broken-tls: the resolver shim needs Linux (glibc LD_PRELOAD)")
        return 0
    if not cli or not os.path.exists(ext):
        print(f"FAIL broken-tls: needs a stock duckdb ({cli}) and the built extension ({ext})")
        return 1
    tmp = tempfile.mkdtemp(prefix="gdrive-broken-tls-")
    try:
        files = make_files(tmp)
        tools = (os.path.abspath(cli), os.path.abspath(ext), files, tmp)
        token = ", PROVIDER config, ACCESS_TOKEN 'invented'"
        account = f", PROVIDER service_account, KEY_FILE '{files['account']}'"
        read = "SELECT * FROM read_text('gdrive://id:abc');"

        # the Drive and Sheets data path
        lost = ["network transport failure"]
        run_case(tools, "Drive: reset while the answer is awaited", "reset", token, [read], lost)
        run_case(tools, "Drive: reset right after the handshake", "early", token, [read], lost)
        # the pause lets the reset arrive before the CLI ends and closes the kept connection
        run_case(tools, "Drive: an answer, then the kept connection is reset", "kept", token,
                 [read, ".system sleep 1"], [])
        run_case(tools, "Drive: the next request after a kept connection was reset", "kept", token,
                 [read, ".system sleep 1", read, ".system sleep 1"], [])
        run_case(tools, "Sheets: reset while the answer is awaited", "reset", token,
                 ["SELECT * FROM read_sheet_range('gdrive://id:abc', 'Tab!A1:B2');"], lost)

        # token requests: service account, user refresh token, federated identity (STS, impersonation)
        no_token = ["no response from the Google token endpoint"]
        run_case(tools, "service account token: reset while the answer is awaited", "reset", account, [read], no_token)
        run_case(tools, "service account token: reset right after the handshake", "early", account, [read], no_token)
        adc = lambda f: {"GOOGLE_APPLICATION_CREDENTIALS": files[f]}
        run_case(tools, "refresh token: reset while the answer is awaited", "reset", "", [read], no_token, adc("user"))
        run_case(tools, "token exchange (STS): reset while the answer is awaited", "reset", "", [read],
                 ["no response from the STS endpoint"], adc("federated"))
        run_case(tools, "impersonation: reset while the answer is awaited", "second", "", [read],
                 ["no response from the service-account impersonation endpoint"], adc("federated"))
        writes(tools, token)
        after_the_stop(tools, token)
        cut_answers(tools, token)
        tokens(tools, files, tmp)
        log(tools, files)
        attached(tools, token)
        ends_at_once(tools, token, files, account, adc)
        external_access(tools, token, account)
        prepared(tools, token)
        sign_in(tools)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    if failures:
        print(f"FAIL test_broken_tls: {len(failures)} failed")
        return 1
    print("ok   test_broken_tls")
    return 0


if __name__ == "__main__":
    sys.exit(main())
