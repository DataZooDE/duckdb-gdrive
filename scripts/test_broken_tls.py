#!/usr/bin/env python3
"""A TLS connection that breaks must not end the DuckDB process. Offline, Linux.

OpenSSL writes without MSG_NOSIGNAL (the request, close_notify), so writing to a connection that is gone raises
SIGPIPE, which the DuckDB CLI does not ignore: it ends without a word. That is every token request and every request
of the Drive and Sheets data path, including the connection kept open for the next request.

The peer here only breaks connections; it stands for no Drive behaviour and nothing about Drive is asserted. A stock
DuckDB CLI loads the shipped extension. An LD_PRELOAD resolver shim sends every *.googleapis.com name to a loopback
port and refuses every other name and every non-loopback address, so nothing can leave the machine. Certificates, keys
and credentials are made up for the run. After each case the CLI must answer the next statement.

    scripts/test_broken_tls.py [extension path [duckdb CLI]]

Needs python3, openssl, a C compiler and a stock `duckdb` of the extension's version.
"""
import json
import os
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

/* Test-only resolver: *.googleapis.com -> 127.0.0.1:GDRIVE_TLS_TEST_PORT; every other name fails, and so does
   connect() to anything but loopback. */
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
	if (addr && addr->sa_family == AF_INET) {
		const struct sockaddr_in *in = (const struct sockaddr_in *)addr;
		if ((ntohl(in->sin_addr.s_addr) >> 24) != 127) { errno = ECONNREFUSED; return -1; }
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
    second  answers the first request (a token), resets on the next connection's request."""

    def __init__(self, files, kind):
        self.kind = kind
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.context.load_cert_chain(files["cert"], files["key"])
        self.handshakes = 0
        self.requests = []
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
                return data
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
        return head

    @staticmethod
    def _answer(tls, status, doc):
        body = json.dumps(doc).encode()
        tls.sendall(b"HTTP/1.1 %s\r\nContent-Type: application/json\r\nConnection: keep-alive\r\n"
                    b"Content-Length: %d\r\n\r\n" % (status, len(body)) + body)

    def _serve(self, raw):
        try:
            tls = self.context.wrap_socket(raw, server_side=True)
            self.handshakes += 1
            if self.kind == "early":
                self._reset(tls)
                return
            request = self._read_request(tls)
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


def run_case(tools, name, kind, secret, statements, expect, env_extra=None):
    """The statements against a connection that breaks, then SELECT 'still here'."""
    cli, ext, files, tmp = tools
    peer = Peer(files, kind)
    env = {"PATH": os.environ.get("PATH", "/usr/bin"), "HOME": tmp, "LD_PRELOAD": files["shim"],
           "GDRIVE_TLS_TEST_PORT": str(peer.port), "SSL_CERT_FILE": files["cert"],
           "DATAZOO_DISABLE_TELEMETRY": "1", **(env_extra or {})}
    sql = "\n".join([f"LOAD '{ext}';", f"CREATE TEMPORARY SECRET g (TYPE gdrive{secret});", *statements,
                     "SELECT 'still here';", ""])
    try:
        p = subprocess.run([cli, "-unsigned", "-no-init", "-no-agent", "-csv"], input=sql, capture_output=True,
                           text=True, env=env, cwd=tmp, timeout=120)
    except subprocess.TimeoutExpired:
        check(f"{name}: DuckDB ends", False, "still running after 120 s")
        return
    finally:
        peer.close()
    text = p.stdout + p.stderr
    died = signal.Signals(-p.returncode).name if p.returncode < 0 else ""
    check(f"{name}: DuckDB is not ended by a signal", not died, f"killed by {died}; output: {text[-300:]!r}")
    if died:
        return
    check(f"{name}: the server was reached", peer.handshakes > 0, text[-500:])
    check(f"{name}: the next statement is answered", "still here" in p.stdout, text[-500:])
    for fragment in expect:
        check(f"{name}: the output says {fragment!r}", fragment in text, text[-800:])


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
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    if failures:
        print(f"FAIL test_broken_tls: {len(failures)} failed")
        return 1
    print("ok   test_broken_tls")
    return 0


if __name__ == "__main__":
    sys.exit(main())
