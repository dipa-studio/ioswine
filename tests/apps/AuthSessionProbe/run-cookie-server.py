#!/usr/bin/env python3
"""Loopback OAuth cookie fixture for AuthSessionProbe's "Cookie probe".

/login             sets ioswine_auth_user and redirects to the Google-style
                   custom-scheme callback with a 2500-byte code, state=step1.
/check?step=N      redirects with cookie_memorized=1&user=... when the browser
                   sent the cookie, else cookie_memorized=0; state=stepN.
Standard library only. Default 127.0.0.1:8765.
"""
import argparse
import http.cookies
import http.server
import sys
import urllib.parse

SCHEME = "com.googleusercontent.apps.1062961139910-tjdcpu6g9ocbglsuhqdn3qdlo0d382id"
CALLBACK = SCHEME + ":/oauth2redirect/google"
COOKIE_NAME = "ioswine_auth_user"
COOKIE_VALUE = "fixture-user"
CODE_LEN = 2500


def long_code():
    alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
    return "4/0A" + "".join(alphabet[i % len(alphabet)] for i in range(CODE_LEN - 4))


def callback_for(path, cookie_header):
    """Return (location, set_cookie) for a request path, or None for 404."""
    parsed = urllib.parse.urlsplit(path)
    query = urllib.parse.parse_qs(parsed.query)
    if parsed.path == "/login":
        loc = CALLBACK + "?code=" + long_code() + "&state=step1"
        return loc, "%s=%s; Path=/; Max-Age=3600" % (COOKIE_NAME, COOKIE_VALUE)
    if parsed.path == "/check":
        step = query.get("step", ["2"])[0]
        if not step.isdigit():
            step = "0"
        jar = http.cookies.SimpleCookie()
        try:
            jar.load(cookie_header or "")
        except http.cookies.CookieError:
            pass
        user = jar[COOKIE_NAME].value if COOKIE_NAME in jar else ""
        if user == COOKIE_VALUE:
            loc = CALLBACK + "?cookie_memorized=1&user=" + user + "&state=step" + step
        else:
            loc = CALLBACK + "?cookie_memorized=0&state=step" + step
        return loc, None
    return None


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        result = callback_for(self.path, self.headers.get("Cookie"))
        if result is None:
            self.send_error(404)
            return
        loc, set_cookie = result
        sys.stderr.write("cookie-server: %s cookie=%r -> %s (len=%d)\n" %
                         (self.path, self.headers.get("Cookie"), loc[:120], len(loc)))
        self.send_response(302)
        if set_cookie:
            self.send_header("Set-Cookie", set_cookie)
        self.send_header("Location", loc)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", "0")
        self.end_headers()


def make_server(host="127.0.0.1", port=8765):
    return http.server.ThreadingHTTPServer((host, port), Handler)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8765)
    args = ap.parse_args()
    srv = make_server(args.host, args.port)
    sys.stderr.write("cookie-server: listening on http://%s:%d\n" % srv.server_address[:2])
    srv.serve_forever()


if __name__ == "__main__":
    main()
