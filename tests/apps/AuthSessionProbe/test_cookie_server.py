#!/usr/bin/env python3
"""Unit test for run-cookie-server.py using urllib + http.cookiejar."""
import http.cookiejar
import importlib.util
import os
import sys
import threading
import unittest
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("cookie_server", os.path.join(HERE, "run-cookie-server.py"))
cs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cs)


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *args, **kwargs):
        return None


class CookieServerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.srv = cs.make_server("127.0.0.1", 0)
        cls.base = "http://127.0.0.1:%d" % cls.srv.server_address[1]
        threading.Thread(target=cls.srv.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.srv.shutdown()
        cls.srv.server_close()

    def fetch(self, opener, path):
        try:
            opener.open(self.base + path)
        except urllib.error.HTTPError as e:
            self.assertEqual(e.code, 302)
            return e.headers["Location"]
        self.fail("expected redirect")

    def test_shared_then_ephemeral(self):
        jar = http.cookiejar.CookieJar()
        shared = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(jar), NoRedirect)
        loc = self.fetch(shared, "/login")
        self.assertTrue(loc.startswith(cs.CALLBACK + "?code="))
        code = loc.split("?code=")[1].split("&")[0]
        self.assertEqual(len(code), 2500)
        self.assertTrue(loc.endswith("&state=step1"))
        self.assertGreater(len(loc), 2048)
        self.assertLessEqual(len(loc), 8192)
        self.assertEqual([c.name + "=" + c.value for c in jar], ["ioswine_auth_user=fixture-user"])

        loc = self.fetch(shared, "/check?step=2")
        self.assertEqual(loc, cs.CALLBACK + "?cookie_memorized=1&user=fixture-user&state=step2")

        fresh = urllib.request.build_opener(
            urllib.request.HTTPCookieProcessor(http.cookiejar.CookieJar()), NoRedirect)
        loc = self.fetch(fresh, "/check?step=3")
        self.assertEqual(loc, cs.CALLBACK + "?cookie_memorized=0&state=step3")

    def test_wrong_cookie_and_404(self):
        req = urllib.request.Request(self.base + "/check?step=2",
                                     headers={"Cookie": "ioswine_auth_user=other"})
        opener = urllib.request.build_opener(NoRedirect)
        try:
            opener.open(req)
            self.fail("expected redirect")
        except urllib.error.HTTPError as e:
            self.assertIn("cookie_memorized=0", e.headers["Location"])
        with self.assertRaises(urllib.error.HTTPError) as cm:
            opener.open(self.base + "/nope")
        self.assertEqual(cm.exception.code, 404)


if __name__ == "__main__":
    unittest.main()
